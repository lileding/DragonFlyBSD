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
	spin_init(&ww->interlock, ww_class->name);
	TAILQ_INIT(&ww->waiters);
}

void
ww_mutex_destroy(struct ww_mutex *ww)
{
	KKASSERT(TAILQ_EMPTY(&ww->waiters));
	spin_uninit(&ww->interlock);
	lockuninit(&ww->base);
}

struct ww_waiter {
	TAILQ_ENTRY(ww_waiter) link;
	int start;
};

/*
 * lockmgr wakes exclusive waiters to compete with new arrivals.  Queue
 * first acquisitions (including retries after backoff).  Allow short
 * bursts of reuse in the same tick to avoid a context switch on every
 * unlock, then reserve the next acquisition for the head of the queue.
 * The interlock protects both the queue and the owner's context.
 */
static bool
ww_handoff(struct ww_mutex *ww)
{
	struct ww_waiter *first = TAILQ_FIRST(&ww->waiters);

	return first && first->start != ticks;
}

/*
 * Called with the interlock held.
 */
static bool
ww_trylock(struct ww_mutex *ww, struct ww_acquire_ctx *ctx)
{
	if (!lockmgr_try(&ww->base, LK_EXCLUSIVE))
		return false;
	if (ctx) {
		ww->ctx = ctx;
		ctx->acquired++;
	}
	return true;
}

bool
ww_mutex_trylock_ctx(struct ww_mutex *ww, struct ww_acquire_ctx *ctx)
{
	bool locked;

	spin_lock(&ww->interlock);
	locked = !ww_handoff(ww) && !lockowned(&ww->base) &&
	    ww_trylock(ww, ctx);
	spin_unlock(&ww->interlock);
	return locked;
}

static int
__wwlock(struct ww_mutex *ww, struct ww_acquire_ctx *ctx, bool slow, bool intr)
{
	struct ww_waiter waiter;
	int flags = intr ? PCATCH : 0;
	int error = 0;

	if (ctx && lockowned(&ww->base))
		return -EALREADY;
	if (slow && ctx && ctx->acquired)
		return -EDEADLK;

	spin_lock(&ww->interlock);
	if (!ctx || !ctx->acquired) {
		if ((!ww_handoff(ww) || lockowned(&ww->base)) &&
		    ww_trylock(ww, ctx))
			goto out;
		waiter.start = ticks;
		TAILQ_INSERT_TAIL(&ww->waiters, &waiter, link);
		do {
			if (ssleep(&waiter, &ww->interlock, flags,
			    ww->base.lk_wmesg, 0)) {
				error = -EINTR;
				break;
			}
		} while (TAILQ_FIRST(&ww->waiters) != &waiter ||
		    !ww_trylock(ww, ctx));
		TAILQ_REMOVE(&ww->waiters, &waiter, link);
		if (error && !lockinuse(&ww->base) &&
		    !TAILQ_EMPTY(&ww->waiters))
			wakeup(TAILQ_FIRST(&ww->waiters));
	} else {
		/*
		 * Wait-die.  A transaction holding other locks must
		 * recheck the owner's age after every change of owner.
		 */
		while (ww_handoff(ww) || !ww_trylock(ww, ctx)) {
			if (!ww->ctx || ctx->stamp >= ww->ctx->stamp) {
				error = -EDEADLK;
				break;
			}
			if (ssleep(ww, &ww->interlock, flags,
			    ctx->ww_class->name, 0)) {
				error = -EINTR;
				break;
			}
		}
	}
out:
	spin_unlock(&ww->interlock);
	return error;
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

	spin_lock(&ww->interlock);
	/* A nested, contextless acquisition still belongs to the outer ctx. */
	if (!lockmgr_oneexcl(&ww->base)) {
		lockmgr(&ww->base, LK_RELEASE);
		spin_unlock(&ww->interlock);
		return;
	}
	ctx = ww->ctx;
	if (ctx) {
		KKASSERT(ctx->acquired > 0);
		--ctx->acquired;
		ww->ctx = NULL;
	}
	lockmgr(&ww->base, LK_RELEASE);
	if (!TAILQ_EMPTY(&ww->waiters))
		wakeup(TAILQ_FIRST(&ww->waiters));
	spin_unlock(&ww->interlock);
	wakeup(ww);
}
