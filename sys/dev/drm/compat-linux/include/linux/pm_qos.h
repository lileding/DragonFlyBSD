/*
 * Copyright (c) 2015 François Tigeot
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

#ifndef _LINUX_PM_QOS_H_
#define _LINUX_PM_QOS_H_

struct pm_qos_request {
	int active;
	int inhibited;
};

#define PM_QOS_DEFAULT_VALUE 1

#define pm_qos_add_request(a,b,c)
#define pm_qos_remove_request(a)

void pm_qos_update_request(struct pm_qos_request *handle, int target_value);

static inline void
cpu_latency_qos_update_request(struct pm_qos_request *req, int value)
{
	int inhibit = value == 0;

	if (__atomic_exchange_n(&req->inhibited, inhibit, __ATOMIC_SEQ_CST) != inhibit)
		pm_qos_update_request(req, value);
}

static inline void
cpu_latency_qos_add_request(struct pm_qos_request *req, int value)
{
	req->active = 1;
	cpu_latency_qos_update_request(req, value);
}

static inline int
cpu_latency_qos_request_active(struct pm_qos_request *req)
{
	return req->active;
}

static inline void
cpu_latency_qos_remove_request(struct pm_qos_request *req)
{
	cpu_latency_qos_update_request(req, PM_QOS_DEFAULT_VALUE);
	req->active = 0;
}

#endif	/* _LINUX_PM_QOS_H_ */
