/* Public domain. */

#ifndef _LINUX_BITFIELD_H
#define _LINUX_BITFIELD_H

#include <linux/kernel.h>
#include <linux/bug.h>

#define __bf_shf(x) (__builtin_ffsll(x) - 1)

#define FIELD_GET(_m, _v) \
    ((typeof(_m))(((_v) & (_m)) >> __bf_shf(_m)))

#define FIELD_MAX(_m) \
    ((typeof(_m))((_m) >> __bf_shf(_m)))

#define FIELD_FIT(_m, _v) \
    (((_v) & ~(unsigned long long)FIELD_MAX(_m)) == 0)

#define FIELD_PREP(_m, _v) \
    (((typeof(_m))(_v) << __bf_shf(_m)) & (_m))

#define FIELD_PREP_CONST(_m, _v)	FIELD_PREP((_m), (_v))

#endif
