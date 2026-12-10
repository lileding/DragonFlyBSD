#include <float.h>

int
__flt_rounds(void)
{
	static const int rounds[] = { 1, 0, 3, 2, -1, -1, -1, -1 };
	unsigned long mode;

	__asm __volatile("frrm %0" : "=r" (mode));
	return rounds[mode & 7];
}
