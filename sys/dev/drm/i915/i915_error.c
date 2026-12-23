/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 */

/* Keep the first i915 error without allocating memory on the reset path. */

#include <sys/bus.h>
#include <sys/caps.h>
#include <sys/sysctl.h>

#include "i915_drv.h"
#include "i915_reg.h"
#include "gt/intel_engine_regs.h"
#include "gt/intel_gt.h"
#include "gt/intel_gt_regs.h"

enum { SNAP_EMPTY, SNAP_BUSY, SNAP_READY };

static int
capture_engine(struct intel_engine_cs *engine, bool guc, char *buf, size_t size)
{
	struct intel_context *ce = NULL;
	struct i915_request *rq = NULL;
	int len;

	len = scnprintf(buf, size, "\n%s class_resets=%u", engine->name,
	    i915_reset_engine_count(&engine->i915->gpu_error, engine));
	/* GuC reports a reset after the live registers have changed. */
	if (!guc) {
		len += scnprintf(buf + len, size - len,
		    " HEAD=%08x TAIL=%08x ACTHD=%016llx",
		    ENGINE_READ(engine, RING_HEAD), ENGINE_READ(engine, RING_TAIL),
		    (unsigned long long)intel_engine_get_active_head(engine));
		if (GRAPHICS_VER(engine->i915) >= 4)
			len += scnprintf(buf + len, size - len,
			    " INSTDONE=%08x IPEHR=%08x ESR=%08x",
			    ENGINE_READ(engine, RING_INSTDONE),
			    ENGINE_READ(engine, RING_IPEHR),
			    ENGINE_READ(engine, RING_ESR));
	}

	intel_engine_get_hung_entity(engine, &ce, &rq);
	if (rq) {
		len += scnprintf(buf + len, size - len,
		    " fence=%llu:%llu head=%x tail=%x",
		    (unsigned long long)rq->fence.context,
		    (unsigned long long)rq->fence.seqno, rq->head, rq->tail);
		i915_request_put(rq);
	}
	return len;
}

void
i915_capture_error_state(struct intel_gt *gt, intel_engine_mask_t mask, u32 flags)
{
	struct drm_i915_private *i915 = gt->i915;
	struct i915_gpu_error *err = &i915->gpu_error;
	struct intel_engine_cs *engine;
	intel_engine_mask_t tmp;
	bool guc = flags & CORE_DUMP_FLAG_IS_GUC_CAPTURE;
	char *buf = err->snapshot;
	size_t size = sizeof(err->snapshot);
	int len;

	if (!i915->params.error_capture ||
	    atomic_cmpxchg(&err->snapshot_state, SNAP_EMPTY, SNAP_BUSY) != SNAP_EMPTY) {
		/* GuC and heartbeat paths can leave a borrowed hung context. */
		for_each_engine_masked(engine, gt, mask, tmp)
			intel_engine_clear_hung_context(engine);
		return;
	}

	len = scnprintf(buf, size, "time=%lld GT%u engines=%#x resets=%u source=%s",
	    (long long)time_second, gt->info.id, (unsigned)mask,
	    i915_reset_count(err), guc ? "GuC" : "driver");
	if (!guc)
		len += scnprintf(buf + len, size - len, " EIR=%08x",
		    intel_uncore_read(gt->uncore, EIR));
	for_each_engine_masked(engine, gt, mask, tmp)
		len += capture_engine(engine, guc, buf + len, size - len);
	drm_err(&i915->drm, "First GPU error saved: GT%u engines=%#x\n",
	    gt->info.id, (unsigned)mask);
	atomic_set_release(&err->snapshot_state, SNAP_READY);
}

static int
error_state(SYSCTL_HANDLER_ARGS)
{
	struct i915_gpu_error *err = arg1;
	int error;

	error = caps_priv_check_td(req->td, SYSCAP_NODEBUG_UNPRIV);
	if (error)
		return error;
	/* Pin the text across copyout. Capture never waits for a reader. */
	switch (atomic_cmpxchg(&err->snapshot_state, SNAP_READY, SNAP_BUSY)) {
	case SNAP_EMPTY:
		return SYSCTL_OUT_STR(req, "No error recorded");
	case SNAP_BUSY:
		return EBUSY;
	}
	error = SYSCTL_OUT_STR(req, err->snapshot);
	atomic_set_release(&err->snapshot_state, SNAP_READY);
	return error;
}

static int
error_clear(SYSCTL_HANDLER_ARGS)
{
	struct i915_gpu_error *err = arg1;
	int value = 0;
	int error;

	error = sysctl_handle_int(oidp, &value, 0, req);
	if (error || !req->newptr)
		return error;
	if (value != 1)
		return EINVAL;
	if (atomic_cmpxchg(&err->snapshot_state, SNAP_READY, SNAP_EMPTY) == SNAP_BUSY)
		return EBUSY;
	return 0;
}

static int
reset_count(SYSCTL_HANDLER_ARGS)
{
	int count = i915_reset_count(arg1);

	return sysctl_handle_int(oidp, &count, 0, req);
}

void
i915_error_sysctls(device_t dev, struct drm_i915_private *i915)
{
	struct sysctl_ctx_list *ctx = device_get_sysctl_ctx(dev);
	struct sysctl_oid *tree = device_get_sysctl_tree(dev);
	struct i915_gpu_error *err = &i915->gpu_error;

	SYSCTL_ADD_PROC(ctx, SYSCTL_CHILDREN(tree), OID_AUTO, "error_state",
	    CTLTYPE_STRING | CTLFLAG_RD, err, 0, error_state, "A",
	    "First GPU error since last clear");
	SYSCTL_ADD_PROC(ctx, SYSCTL_CHILDREN(tree), OID_AUTO, "error_clear",
	    CTLTYPE_INT | CTLFLAG_RW, err, 0, error_clear, "I",
	    "Write 1 to clear the first GPU error");
	SYSCTL_ADD_PROC(ctx, SYSCTL_CHILDREN(tree), OID_AUTO, "reset_count",
	    CTLTYPE_INT | CTLFLAG_RD, err, 0, reset_count, "I",
	    "Number of global GPU resets");
}
