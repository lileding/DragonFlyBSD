/*
 * drm_irq.c IRQ and vblank support
 *
 * \author Rickard E. (Rik) Faith <faith@valinux.com>
 * \author Gareth Hughes <gareth@valinux.com>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * VA LINUX SYSTEMS AND/OR ITS SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */

/*
 * DragonFly native hrtimer backend for DRM software vblank timers.
 */

#include <linux/export.h>
#include <linux/hrtimer.h>
#include <linux/ktime.h>

#include <drm/drm_crtc.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_print.h>
#include <drm/drm_vblank.h>

static enum hrtimer_restart
drm_vblank_timer_function(struct hrtimer *timer)
{
	struct drm_vblank_crtc_timer *vtimer =
	    container_of(timer, struct drm_vblank_crtc_timer, timer);
	struct drm_crtc *crtc = vtimer->crtc;
	const struct drm_crtc_helper_funcs *crtc_funcs = crtc->helper_private;
	struct drm_device *dev = crtc->dev;
	unsigned long flags;
	ktime_t interval, now;
	u64 ret_overrun;
	bool succ;

	spin_lock_irqsave(&vtimer->interval_lock, flags);
	interval = vtimer->interval;
	if (!interval) {
		spin_unlock_irqrestore(&vtimer->interval_lock, flags);
		return HRTIMER_NORESTART;
	}
	now = ktime_get();
	/* A queued tick may predate a disable/enable and its new expiry. */
	ret_overrun = now < vtimer->expires ? 0 :
	    (now - vtimer->expires) / interval + 1;
	vtimer->expires += ret_overrun * interval;
	lwkt_gettoken(&timer->timer_token);
	if (!timer->rearm)
		timer->timeout_us = max_t(s64, 500, (vtimer->expires - now) / 1000);
	lwkt_reltoken(&timer->timer_token);
	spin_unlock_irqrestore(&vtimer->interval_lock, flags);
	if (!ret_overrun)
		return HRTIMER_RESTART;
	if (ret_overrun > 1)
		drm_dbg_vbl(dev, "vblank timer overrun\n");

	if (crtc_funcs && crtc_funcs->handle_vblank_timeout)
		succ = crtc_funcs->handle_vblank_timeout(crtc);
	else
		succ = drm_crtc_handle_vblank(crtc);
	return succ ? HRTIMER_RESTART : HRTIMER_NORESTART;
}

int
drm_crtc_vblank_start_timer(struct drm_crtc *crtc)
{
	struct drm_vblank_crtc *vblank = drm_crtc_vblank_crtc(crtc);
	struct drm_vblank_crtc_timer *vtimer = &vblank->vblank_timer;
	unsigned long flags;

	if (!vtimer->crtc) {
		vtimer->crtc = crtc;
		lockinit(&vtimer->interval_lock, "vbltimer", 0, 0);
		hrtimer_init(&vtimer->timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
		vtimer->timer.function = drm_vblank_timer_function;
	}

	drm_calc_timestamping_constants(crtc, &crtc->mode);

	spin_lock_irqsave(&vtimer->interval_lock, flags);
	vtimer->interval = ns_to_ktime(vblank->framedur_ns);
	vtimer->expires = ktime_get() + vtimer->interval;
	drm_hrtimer_ensure_running(&vtimer->timer, vtimer->interval);
	spin_unlock_irqrestore(&vtimer->interval_lock, flags);

	return 0;
}
EXPORT_SYMBOL(drm_crtc_vblank_start_timer);

void
drm_crtc_vblank_cancel_timer(struct drm_crtc *crtc)
{
	struct drm_vblank_crtc *vblank = drm_crtc_vblank_crtc(crtc);
	struct drm_vblank_crtc_timer *vtimer = &vblank->vblank_timer;
	unsigned long flags;

	if (!vtimer->crtc)
		return;
	spin_lock_irqsave(&vtimer->interval_lock, flags);
	vtimer->interval = 0;
	spin_unlock_irqrestore(&vtimer->interval_lock, flags);

	/* The pending callback observes interval == 0. Teardown drains it. */
}
EXPORT_SYMBOL(drm_crtc_vblank_cancel_timer);

void
drm_crtc_vblank_get_vblank_timeout(struct drm_crtc *crtc, ktime_t *vblank_time)
{
	struct drm_vblank_crtc *vblank = drm_crtc_vblank_crtc(crtc);
	struct drm_vblank_crtc_timer *vtimer = &vblank->vblank_timer;
	u64 cur_count;
	ktime_t cur_time;

	if (!READ_ONCE(vblank->enabled)) {
		*vblank_time = ktime_get();
		return;
	}

	do {
		cur_count = drm_crtc_vblank_count_and_time(crtc, &cur_time);
		*vblank_time = READ_ONCE(vtimer->expires);
	} while (cur_count != drm_crtc_vblank_count_and_time(crtc, &cur_time));

	if (drm_WARN_ON(crtc->dev, *vblank_time == cur_time))
		return;

	*vblank_time = ktime_sub(*vblank_time, vtimer->interval);
}
EXPORT_SYMBOL(drm_crtc_vblank_get_vblank_timeout);
