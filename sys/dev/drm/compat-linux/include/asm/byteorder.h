/* Public domain. */
#ifndef _ASM_BYTEORDER_H
#define _ASM_BYTEORDER_H

#include <linux/kernel.h>
#include <linux/byteorder/generic.h>
#include <asm/unaligned.h>

#define le64_to_cpu(x) le64toh(x)
#define be64_to_cpu(x) be64toh(x)
#define cpu_to_be64(x) htobe64(x)
#define le16_to_cpup(p) le16dec(p)
#define le64_to_cpup(p) le64dec(p)
#define be16_to_cpup(p) be16dec(p)
#define be64_to_cpup(p) be64dec(p)

static inline void
le16_add_cpu(uint16_t *p, uint16_t n)
{
	le16enc(p, le16dec(p) + n);
}

#endif
