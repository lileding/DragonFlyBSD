/*
 * Live kernels and vkernels provide their own address translation.
 * Offline translation requires a machine-specific dump reader.
 */
#include <sys/types.h>
#include <kvm.h>
#include <limits.h>

#include "kvm_private.h"

int
_kvm_initvtop(kvm_t *kd)
{
	_kvm_err(kd, kd->program, "offline crash dumps are not supported");
	return (-1);
}

void
_kvm_freevtop(kvm_t *kd __unused)
{
}

int
_kvm_kvatop(kvm_t *kd, u_long va __unused, off_t *pa __unused)
{
	_kvm_err(kd, kd->program, "offline crash dumps are not supported");
	return (0);
}
