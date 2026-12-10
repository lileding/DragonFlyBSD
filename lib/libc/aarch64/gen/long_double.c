#include <math.h>

int
__isfinitel(long double x)
{
	return __builtin_isfinite(x);
}

int
__isnanl(long double x)
{
	return __builtin_isnan(x);
}

int
__isnormall(long double x)
{
	return __builtin_isnormal(x);
}

int
__signbitl(long double x)
{
	return __builtin_signbitl(x);
}
