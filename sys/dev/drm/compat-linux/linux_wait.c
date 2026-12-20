/*
 * Copyright (c) 2019-2020 François Tigeot <ftigeot@wolfpond.org>
 * All rights reserved.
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

#include <linux/wait.h>
#include <linux/wait_bit.h>
#include <linux/jiffies.h>
#include <linux/sched.h>

DECLARE_WAIT_QUEUE_HEAD(linux_var_waitq);

int
default_wake_function(wait_queue_entry_t *q, unsigned mode, int wake_flags, void *key)
{
	return wake_up_process(&q->waiter);
}

int
woken_wake_function(wait_queue_entry_t *wait, unsigned int mode, int sync,
    void *key)
{
	smp_mb();
	atomic_set_int(&wait->flags, WQ_FLAG_WOKEN);
	return default_wake_function(wait, mode, sync, key);
}

int
autoremove_wake_function(wait_queue_entry_t *wait, unsigned mode, int sync, void *key)
{
	int ret = default_wake_function(wait, mode, sync, key);

	/* Was the process woken up ? */
	if (ret)
		list_del_init(&wait->entry);

	return ret;
}

void
__wake_up_core(wait_queue_head_t *q, int num_to_wake_up)
{
	wait_queue_entry_t *curr, *next;
	int mode = TASK_NORMAL;

	list_for_each_entry_safe(curr, next, &q->head, entry) {
		/* Zero means broadcast, including past already running tasks. */
		if (curr->func(curr, mode, 0, NULL) && num_to_wake_up > 0 &&
		    --num_to_wake_up == 0)
			break;
	}
}

/*
 * Publish the wait before checking the condition.  A concurrent wakeup
 * either clears the state before ssleep() or finds us on the sleep queue.
 */
void
linux_waiter_set(struct linux_waiter *w, int state)
{
	spin_lock(&w->lock);
	w->state = state;
	spin_unlock(&w->lock);
	mb();
}

int
wake_up_process(struct linux_waiter *w)
{
	int state;

	smp_wmb();
	spin_lock(&w->lock);
	state = w->state;
	w->state = TASK_RUNNING;
	spin_unlock(&w->lock);
	if (state != TASK_RUNNING)
		wakeup(w);
	return state != TASK_RUNNING;
}

/* Wait events recheck the condition and account for elapsed time themselves. */
int
linux_waiter_sleep(struct linux_waiter *w, long timeout)
{
	int error = 0;

	spin_lock(&w->lock);
	if (w->state != TASK_RUNNING) {
		int flags = w->state == TASK_INTERRUPTIBLE ? PCATCH : 0;

		error = ssleep(w, &w->lock, flags, "lwe",
		    linux_timeout_slice(timeout));
		if (error == EWOULDBLOCK && w->state == TASK_RUNNING)
			error = 0;
	}
	spin_unlock(&w->lock);
	return error;
}

/* Return remaining jiffies, including one for a wakeup at the deadline. */
long
linux_waiter_timeout(struct linux_waiter *w, long timeout)
{
	while (timeout > 0) {
		u64 start = get_jiffies_64();
		int error = linux_waiter_sleep(w, timeout);

		if (timeout == MAX_SCHEDULE_TIMEOUT)
			break;
		timeout -= min((u64)timeout, get_jiffies_64() - start);
		if (error != EWOULDBLOCK) {
			if (!timeout)
				timeout = 1;
			break;
		}
	}
	linux_waiter_set(w, TASK_RUNNING);
	return max(timeout, 0L);
}

void
prepare_to_wait(wait_queue_head_t *q, wait_queue_entry_t *wait, int state)
{
	lockmgr(&q->lock, LK_EXCLUSIVE);
	if (list_empty(&wait->entry))
		__add_wait_queue(q, wait);
	linux_waiter_set(&wait->waiter, state);
	lockmgr(&q->lock, LK_RELEASE);
}

void
finish_wait(wait_queue_head_t *q, wait_queue_entry_t *wait)
{
	linux_waiter_set(&wait->waiter, TASK_RUNNING);

	lockmgr(&q->lock, LK_EXCLUSIVE);
	if (!list_empty(&wait->entry))
		list_del_init(&wait->entry);
	lockmgr(&q->lock, LK_RELEASE);
}

void
wake_up_bit(void *addr, int bit)
{
	wakeup(addr);
}

/* Wait for a bit to be cleared or a timeout to expire */
int
wait_on_bit_timeout(unsigned long *word, int bit, unsigned mode,
		    unsigned long timeout)
{
	unsigned long start = jiffies;
	int flags = (mode & TASK_INTERRUPTIBLE) ? PCATCH : 0;
	int error, timo;

	while (test_bit(bit, word)) {
		if (timeout == MAX_SCHEDULE_TIMEOUT) {
			timo = 0;
		} else {
			unsigned long elapsed = jiffies - start;

			if (elapsed >= timeout)
				return -EAGAIN;
			timo = min_t(unsigned long, timeout - elapsed, INT_MAX);
		}
		/* Pair the recheck with clear_and_wake_up_bit(). */
		tsleep_interlock(word, flags);
		if (!test_bit(bit, word))
			break;
		error = tsleep(word, flags | PINTERLOCKED, "lwobt", timo);
		if (error && error != EWOULDBLOCK)
			return -EINTR;
	}
	return 0;
}

void __init_waitqueue_head(wait_queue_head_t *q,
			   const char *name, struct lock_class_key *key)
{
	lockinit(&q->lock, "lwq", 0, 0);
	INIT_LIST_HEAD(&q->head);
}

int
wait_on_bit(unsigned long *word, int bit, unsigned mode)
{
	return wait_on_bit_timeout(word, bit, mode, MAX_SCHEDULE_TIMEOUT);
}

void
init_wait_entry(struct wait_queue_entry *wq_entry, int flags)
{
	INIT_LIST_HEAD(&wq_entry->entry);
	wq_entry->flags = flags;
	wq_entry->private = NULL;
	spin_init(&wq_entry->waiter.lock, "wait");
	wq_entry->waiter.state = TASK_RUNNING;
	wq_entry->func = autoremove_wake_function;
}
