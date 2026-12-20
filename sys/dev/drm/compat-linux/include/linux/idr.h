/*
 * Copyright (c) 2013-2016 François Tigeot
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

#ifndef _LINUX_IDR_H_
#define _LINUX_IDR_H_

#include <linux/slab.h>

#include <sys/idr.h>

/*
 * Start the native free-index search above reserved handles. In particular,
 * handle zero must remain absent for idr_replace() as well as idr_find().
 * DRM tears these maps down with idr_destroy(); idr_remove_all() would
 * reset the native search cursor to zero.
 */
static inline void
idr_init_base(struct idr *idr, int base)
{
	idr_init(idr);
	idr->idr_freeindex = base;
}

struct ida {
	struct idr		idr;
};

#define DEFINE_IDA(name)		\
	struct ida name = {		\
		.idr = { .idr_token = LWKT_TOKEN_INITIALIZER("idrtok") }, \
	}				\

static inline void
ida_init(struct ida *ida)
{
	idr_init(&ida->idr);
}

static inline void
ida_simple_remove(struct ida *ida, unsigned int id)
{
	idr_remove(&ida->idr, id);
}

static inline void
ida_remove(struct ida *ida, int id)
{
	idr_remove(&ida->idr, id);
}

static inline void
ida_destroy(struct ida *ida)
{
	idr_destroy(&ida->idr);
}

static inline int
ida_alloc_range(struct ida *ida, unsigned int min, unsigned int max, gfp_t flags)
{
	if (min > max || min > INT_MAX)
		return -ENOSPC;
	return idr_alloc(&ida->idr, NULL, min, max >= INT_MAX ? 0 : max + 1, flags);
}

static inline int
ida_simple_get(struct ida *ida, unsigned int start, unsigned int end, gfp_t flags)
{
	/* The legacy end is exclusive, with zero meaning unbounded. */
	return ida_alloc_range(ida, start, end ? end - 1 : INT_MAX, flags);
}

static inline int
ida_alloc_max(struct ida *ida, unsigned int max, gfp_t flags)
{
	return ida_alloc_range(ida, 0, max, flags);
}

static inline int
ida_alloc_min(struct ida *ida, unsigned int min, gfp_t flags)
{
	return ida_alloc_range(ida, min, INT_MAX, flags);
}

static inline void
ida_free(struct ida *ida, unsigned int id)
{
	ida_remove(ida, id);
}

static inline void *
idr_get_next(struct idr *idp, int *nextid)
{
	void *res = NULL;

	lwkt_gettoken(&idp->idr_token);

	for (int id = *nextid; id < idp->idr_count; id++) {
		res = idr_find(idp, id);
		if (res == NULL)
			continue;
		*nextid = id;
		break;
	}

	lwkt_reltoken(&idp->idr_token);
	return res;
}

#define idr_for_each_entry(idp, entry, id)			\
	for (id = 0; ((entry) = idr_get_next(idp, &(id))) != NULL; ++id)

#endif	/* _LINUX_IDR_H_ */
