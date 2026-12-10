#!/bin/sh
set -eu
tools=$1
world=$2
out=$3
export OBJFORMAT_PATH="$tools" PATH="$tools/usr/bin:$PATH"
export CCVER=gcc120 LDVER=ld.bfd BINUTILSVER=binutils234
cc -nostdinc -isystem "$world/usr/include" -B"$world/usr/lib/" \
    -B"$world/usr/lib/gcc120/" -L"$world/usr/lib" -O2 -fno-builtin \
    -static -o "$out" -x c - -lm <<'C'
#include <float.h>
#include <math.h>
#include <fenv.h>

_Static_assert(LDBL_MANT_DIG == 113, "expected binary128");

int
main(void)
{
	long double step = 0x1p-100L;
	fenv_t saved;

	if (sqrt(81) != 9 || log(1) != 0 || pow(2, 10) != 1024)
		return 1;
	if (sqrtl(1 + 2 * step) != 1 + step || nextafterl(1, 2) != 1 + LDBL_EPSILON)
		return 2;
	if (fabsl(log1pl(step) - step) > step * step || sinl(step) != step)
		return 3;
	if (floorl(-1 - step) != -2 || ceill(1 + step) != 2)
		return 4;
	if (!isnan(sqrtl(-1)) || !isfinite(step) || !signbit(-0.0L))
		return 5;
	if (feholdexcept(&saved) || fesetround(FE_DOWNWARD) ||
	    fegetround() != FE_DOWNWARD || rint(1.75) != 1)
		return 6;
	if (feraiseexcept(FE_INVALID) || !fetestexcept(FE_INVALID))
		return 7;
	return fesetenv(&saved) || fegetround() != FE_TONEAREST;
}
C
