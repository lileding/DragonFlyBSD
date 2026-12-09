#include <float.h>

int
__flt_rounds(void)
{
	static const int rounds[] = { 1, 2, 3, 0 };
	unsigned long fpcr;

	__asm __volatile("mrs %0, fpcr" : "=r" (fpcr));
	return rounds[(fpcr >> 22) & 3];
}
