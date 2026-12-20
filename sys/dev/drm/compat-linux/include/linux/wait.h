/*
 * Copyright (c) 2014 Imre Vadász
 * Copyright (c) 2014-2020 François Tigeot <ftigeot@wolfpond.org>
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

#ifndef _LINUX_WAIT_H_
#define _LINUX_WAIT_H_

#include <linux/list.h>
#include <linux/stddef.h>
#include <linux/spinlock.h>
#include <asm/current.h>

typedef struct wait_queue_entry wait_queue_entry_t;

typedef int (*wait_queue_func_t)(wait_queue_entry_t *wait, unsigned mode, int flags, void *key);

#define WQ_FLAG_WOKEN (1U << 1)
int woken_wake_function(wait_queue_entry_t *, unsigned int, int, void *);
int default_wake_function(wait_queue_entry_t *wait, unsigned mode, int flags, void *key);
int autoremove_wake_function(wait_queue_entry_t *wait, unsigned mode, int sync, void *key);

/* Zero initialization gives an unlocked spinlock and TASK_RUNNING. */
struct linux_waiter {
	struct spinlock lock;
	int state;
};

void linux_waiter_set(struct linux_waiter *, int);
int linux_waiter_sleep(struct linux_waiter *, long);
long linux_waiter_timeout(struct linux_waiter *, long);
int wake_up_process(struct linux_waiter *);

struct wait_queue_entry {
	struct linux_waiter waiter;
	unsigned int flags;
	void *private;
	wait_queue_func_t func;
	struct list_head entry;
};

void init_wait_entry(struct wait_queue_entry *wq_entry, int flags);

typedef struct wait_queue_head {
	struct lock		lock;
	struct list_head	head;
} wait_queue_head_t;

void __init_waitqueue_head(wait_queue_head_t *q, const char *name, struct lock_class_key *);

static inline void
init_waitqueue_head(wait_queue_head_t *q)
{
	__init_waitqueue_head(q, "", NULL);
}

void __wake_up_core(wait_queue_head_t *q, int num_to_wake_up);

static inline void
wake_up(wait_queue_head_t *q)
{
	lockmgr(&q->lock, LK_EXCLUSIVE);
	__wake_up_core(q, 1);
	lockmgr(&q->lock, LK_RELEASE);
	wakeup_one(q);
}

static inline void
wake_up_all(wait_queue_head_t *q)
{
	lockmgr(&q->lock, LK_EXCLUSIVE);
	__wake_up_core(q, 0);
	lockmgr(&q->lock, LK_RELEASE);
	wakeup(q);
}

void wake_up_bit(void *, int);

static inline void
clear_and_wake_up_bit(int bit, unsigned long *word)
{
	clear_bit(bit, word);
	cpu_mfence();
	wakeup(word);
}

#define wake_up_all_locked(eq)		__wake_up_core(eq, 0)

#define wake_up_interruptible(eq)	wake_up(eq)
#define wake_up_interruptible_all(eq)	wake_up_all(eq)

void prepare_to_wait(wait_queue_head_t *q, wait_queue_entry_t *wait, int state);
void finish_wait(wait_queue_head_t *q, wait_queue_entry_t *wait);

/*
 * A wakeup removes the entry even if another waiter on the same queue
 * was the one whose condition became true.  Requeue before each check
 * and charge all retries to the original timeout.
 */
#define __wait_event_common(wq, condition, timeout, flags)		\
({									\
	DEFINE_WAIT(__wait);						\
	const int __state = ((flags) & PCATCH) ? TASK_INTERRUPTIBLE :	\
	    TASK_UNINTERRUPTIBLE;					\
	long __left = (timeout);					\
	int __error = 0;						\
									\
	for (;;) {							\
		u64 __start = get_jiffies_64();				\
									\
		prepare_to_wait(&(wq), &__wait, __state);		\
		if (condition) {					\
			if (!__left)					\
				__left = 1;				\
			break;						\
		}							\
		if (!__left)						\
			break;						\
		if (__error == EINTR || __error == ERESTART) {		\
			__left = -ERESTARTSYS;				\
			break;						\
		}							\
		__error = linux_waiter_sleep(&__wait.waiter, __left);	\
		if (__left != MAX_SCHEDULE_TIMEOUT)			\
			__left -= min_t(u64, __left,			\
			    get_jiffies_64() - __start);		\
	}								\
	finish_wait(&(wq), &__wait);					\
	__left;								\
})

/* Register the sleeper before dropping the condition's protecting lock. */
#define wait_event_lock_irq(wq, condition, lk) do {		\
	DEFINE_WAIT(__wait);					\
	while (!(condition)) {					\
		prepare_to_wait(&(wq), &__wait, TASK_UNINTERRUPTIBLE); \
		spin_unlock_irq(&(lk));				\
		linux_waiter_sleep(&__wait.waiter, MAX_SCHEDULE_TIMEOUT); \
		spin_lock_irq(&(lk));				\
	}							\
	finish_wait(&(wq), &__wait);				\
} while (0)

#define wait_event(wq, condition)					\
		__wait_event_common(wq, condition, MAX_SCHEDULE_TIMEOUT, 0)

#define wait_event_timeout(wq, condition, timeout)			\
		__wait_event_common(wq, condition, timeout, 0)

#define wait_event_interruptible(wq, condition)				\
({									\
	long __res = __wait_event_common(wq, condition,			\
	    MAX_SCHEDULE_TIMEOUT, PCATCH);				\
									\
	__res < 0 ? __res : 0;						\
})

#define wait_event_killable(wq, condition)				\
		wait_event_interruptible(wq, condition)

/* The caller holds the queue lock on entry, during checks and on return. */
#define wait_event_interruptible_locked(wq, condition)			\
({									\
	DEFINE_WAIT(__wait);						\
	int __error = 0;						\
									\
	while (!(condition)) {						\
		if (__error == EINTR || __error == ERESTART) {		\
			__error = -ERESTARTSYS;				\
			break;						\
		}							\
		if (list_empty(&__wait.entry))				\
			__add_wait_queue(&(wq), &__wait);		\
		linux_waiter_set(&__wait.waiter, TASK_INTERRUPTIBLE);	\
		spin_unlock(&(wq).lock);				\
		__error = linux_waiter_sleep(&__wait.waiter, MAX_SCHEDULE_TIMEOUT); \
		spin_lock(&(wq).lock);					\
	}								\
	linux_waiter_set(&__wait.waiter, TASK_RUNNING);			\
	list_del_init(&__wait.entry);					\
	__error == -ERESTARTSYS ? __error : 0;				\
})

#define wait_event_interruptible_timeout(wq, condition, timeout)	\
		__wait_event_common(wq, condition, timeout, PCATCH)

static inline int
waitqueue_active(wait_queue_head_t *q)
{
	return !list_empty(&q->head);
}

#define DEFINE_WAIT_FUNC(name, _function)			\
	wait_queue_entry_t name = {				\
		.entry = LIST_HEAD_INIT((name).entry),	\
		.func = _function,				\
	}

#define DEFINE_WAIT(name)	\
	DEFINE_WAIT_FUNC((name), autoremove_wake_function)

static inline void
__add_wait_queue(wait_queue_head_t *head, wait_queue_entry_t *new)
{
	list_add(&new->entry, &head->head);
}

static inline void
add_wait_queue(wait_queue_head_t *head, wait_queue_entry_t *wait)
{
	lockmgr(&head->lock, LK_EXCLUSIVE);
	__add_wait_queue(head, wait);
	lockmgr(&head->lock, LK_RELEASE);
}

#define DECLARE_WAIT_QUEUE_HEAD(name)					\
	wait_queue_head_t name = {					\
		.lock = LOCK_INITIALIZER("name", 0, LK_CANRECURSE),	\
		.head = { &(name).head, &(name).head }	\
	}

static inline void
__remove_wait_queue(wait_queue_head_t *head, wait_queue_entry_t *old)
{
	list_del(&old->entry);
}

static inline void
remove_wait_queue(wait_queue_head_t *head, wait_queue_entry_t *wq)
{
	lockmgr(&head->lock, LK_EXCLUSIVE);
	__remove_wait_queue(head, wq);
	lockmgr(&head->lock, LK_RELEASE);
}

static inline void
__add_wait_queue_entry_tail(wait_queue_head_t *wqh, wait_queue_entry_t *wq)
{
	list_add_tail(&wq->entry, &wqh->head);
}

#endif	/* _LINUX_WAIT_H_ */
