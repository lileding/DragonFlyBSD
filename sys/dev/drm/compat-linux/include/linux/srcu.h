/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 */

#ifndef _LINUX_SRCU_H
#define _LINUX_SRCU_H

#include <sys/lock.h>
#include <sys/spinlock.h>

/* Readers may sleep and nest. Only grace periods serialize with each other. */
struct srcu_struct {
	struct lock sync;
	struct spinlock guard;
	volatile unsigned int readers[2];
	int current_idx;
};

int init_srcu_struct(struct srcu_struct *);
void cleanup_srcu_struct(struct srcu_struct *);
int srcu_read_lock(struct srcu_struct *);
void srcu_read_unlock(struct srcu_struct *, int);
void synchronize_srcu_expedited(struct srcu_struct *);

#endif
