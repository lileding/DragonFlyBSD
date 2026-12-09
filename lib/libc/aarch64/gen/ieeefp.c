#include <ieeefp.h>
#include <fenv.h>

fp_rnd_t
fpgetround(void)
{
	unsigned long value;

	__asm volatile("mrs %0, fpcr" : "=r" (value));
	return (value >> 22) & 3U;
}

fp_rnd_t
fpsetround(fp_rnd_t bits)
{
	unsigned long value, old;

	__asm volatile("mrs %0, fpcr" : "=r" (old));
	value = (old & ~(3U << 22)) | ((bits & 3U) << 22);
	__asm volatile("msr fpcr, %0" : : "r" (value));
	return (old >> 22) & 3U;
}

fp_except_t
fpgetmask(void)
{
	unsigned long value;

	__asm volatile("mrs %0, fpcr" : "=r" (value));
	return (value >> 8) & FE_ALL_EXCEPT;
}

fp_except_t
fpsetmask(fp_except_t bits)
{
	unsigned long value, old;

	__asm volatile("mrs %0, fpcr" : "=r" (old));
	value = (old & ~(FE_ALL_EXCEPT << 8)) | ((bits & FE_ALL_EXCEPT) << 8);
	__asm volatile("msr fpcr, %0" : : "r" (value));
	return (old >> 8) & FE_ALL_EXCEPT;
}

fp_except_t
fpgetsticky(void)
{
	unsigned long value;

	__asm volatile("mrs %0, fpsr" : "=r" (value));
	return (value) & FE_ALL_EXCEPT;
}

fp_except_t
fpsetsticky(fp_except_t bits)
{
	unsigned long value, old;

	__asm volatile("mrs %0, fpsr" : "=r" (old));
	value = (old & ~(FE_ALL_EXCEPT)) | ((bits & FE_ALL_EXCEPT));
	__asm volatile("msr fpsr, %0" : : "r" (value));
	return (old) & FE_ALL_EXCEPT;
}
