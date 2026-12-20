/* Public domain. */

#ifndef _LINUX_MATH_H
#define _LINUX_MATH_H

#ifndef __DragonFly__
#define mult_frac(x, n, d) (((x) * (n)) / (d))
#endif

#include <linux/kernel.h>
#define DIV_ROUND_DOWN(x, y) ((x) / (y))

/* integer square root, Heron's method */
static inline unsigned long
int_sqrt(unsigned long x)
{
	unsigned long r;

	if (x <= 1)
		return x;

	r = x / 2;
	/*
	 * while next < current
	 * (r + (x / r)) / 2 < r
	 * r + (x / r) < 2r
	 * (x / r) < r
	 */
	while ((x / r) < r)
		r = (r + (x / r)) / 2;
	return r;
}

#endif
