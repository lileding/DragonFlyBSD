#include <ieeefp.h>
#include <fenv.h>

fp_rnd_t
fpgetround(void)
{
	unsigned long value;
	__asm volatile("frrm %0" : "=r" (value));
	return value;
}

fp_rnd_t
fpsetround(fp_rnd_t mode)
{
	unsigned long old;
	__asm volatile("fsrm %0, %1" : "=r" (old) : "r" ((unsigned long)mode));
	return old;
}

/* RISC-V records accrued exceptions without enabling hardware traps. */
fp_except_t
fpgetmask(void)
{
	return 0;
}

fp_except_t
fpsetmask(fp_except_t mask __unused)
{
	return 0;
}

fp_except_t
fpgetsticky(void)
{
	unsigned long flags;
	__asm volatile("frflags %0" : "=r" (flags));
	return flags;
}

fp_except_t
fpsetsticky(fp_except_t flags)
{
	unsigned long old;
	__asm volatile("fsflags %0, %1" : "=r" (old) : "r" ((unsigned long)flags));
	return old;
}
