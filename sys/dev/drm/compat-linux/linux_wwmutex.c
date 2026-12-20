/*-
 * Copyright (c) 2003-2011 The DragonFly Project.  All rights reserved.
 * Copyright (c) 2015 Michael Neumann <mneumann@ntecs.de>.  All rights reserved.
 *
 * This code is derived from software contributed to The DragonFly Project
 * by Matthew Dillon <dillon@backplane.com> and
 *    Michael Neumann <mneumann@ntecs.de>
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice unmodified, this list of conditions, and the following
 *    disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
 * IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 * IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT
 * NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF
 * THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include <sys/types.h>
#include <sys/errno.h>
#include <sys/kernel.h>
#include <sys/spinlock.h>
#include <sys/spinlock2.h>

#include <machine/atomic.h>

#include <linux/ww_mutex.h>

void
ww_acquire_init(struct ww_acquire_ctx *ctx, struct ww_class *ww_class)
{
	ctx->stamp = atomic_fetchadd_long(&ww_class->stamp, 1);
	ctx->acquired = 0;
	ctx->ww_class = ww_class;
	ctx->owner = curthread;
}

void
ww_acquire_done(struct ww_acquire_ctx *ctx __unused)
{
}

void
ww_acquire_fini(struct ww_acquire_ctx *ctx)
{
	ctx->owner = NULL;
}

void
ww_mutex_init(struct ww_mutex *ww, struct ww_class *ww_class)
{
	lockinit(&ww->base, ww_class->name, 0, LK_CANRECURSE);
	ww->ctx = NULL;
	ww->stamp = 0;
}

void
ww_mutex_destroy(struct ww_mutex *ww)
{
	lockuninit(&ww->base);
}

/*
 * Wait-die: a younger transaction backs off when it already holds a
 * different lock. Publish the stamp before a contender can decide to sleep.
 * An owner in transition is treated as older, forcing a safe retry.
 */
static int
__wwlock(struct ww_mutex *ww, struct ww_acquire_ctx *ctx, bool slow, bool intr)
{
	int flags = LK_EXCLUSIVE | (intr ? LK_PCATCH : 0);
	int error;

	if (ctx && lockowned(&ww->base))
		return -EALREADY;
	if (slow && ctx && ctx->acquired)
		return -EDEADLK;
	if (!ctx || !ctx->acquired) {
		error = lockmgr(&ww->base, flags);
		if (error)
			return -EINTR;
	} else {
		for (;;) {
			tsleep_interlock(ww, intr ? PCATCH : 0);
			error = lockmgr(&ww->base, flags | LK_NOWAIT);
			if (!error)
				break;
			if (error != EBUSY)
				return -EINTR;
			if (ctx->stamp >= atomic_load_acq_long(&ww->stamp))
				return -EDEADLK;
			error = tsleep(ww, PINTERLOCKED | (intr ? PCATCH : 0),
			    ctx->ww_class->name, 0);
			if (error && intr)
				return -EINTR;
		}
	}
	if (ctx) {
		ww->ctx = ctx;
		atomic_store_rel_long(&ww->stamp, ctx->stamp);
		ctx->acquired++;
	}
	return 0;
}

int
ww_mutex_lock(struct ww_mutex *ww, struct ww_acquire_ctx *ctx)
{
	return __wwlock(ww, ctx, 0, 0);
}

int
ww_mutex_lock_slow(struct ww_mutex *ww, struct ww_acquire_ctx *ctx)
{
	return __wwlock(ww, ctx, 1, 0);
}

int
ww_mutex_lock_interruptible(struct ww_mutex *ww, struct ww_acquire_ctx *ctx)
{
	return __wwlock(ww, ctx, 0, 1);
}

int
ww_mutex_lock_slow_interruptible(struct ww_mutex *ww,
				 struct ww_acquire_ctx *ctx)
{
	return __wwlock(ww, ctx, 1, 1);
}

void
ww_mutex_unlock(struct ww_mutex *ww)
{
	struct ww_acquire_ctx *ctx;

	ctx = ww->ctx;
	if (ctx) {
		KKASSERT(ctx->acquired > 0);
		--ctx->acquired;
		ww->ctx = NULL;
		atomic_store_rel_long(&ww->stamp, 0);
	}
	lockmgr(&ww->base, LK_RELEASE);
	wakeup(ww);
}
