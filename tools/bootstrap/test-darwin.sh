#!/bin/sh
# Verify host interfaces used by test, kill, mv, tr and the Citrus generators.
set -eu
tools=$1
root=$2
test -x "$tools/bin/cp"
test -x "$tools/usr/bin/m4"
test "$("$tools/bin/expr" 2 + 3)" = 5
"$tools/bin/test" -r scanner.c
"$tools/bin/test" -x "$tools/bin/test"
"$tools/bin/test" ! -e missing
"$tools/bin/kill" -l >signals
grep -iqw INT signals
"$CC" -std=gnu11 -Werror -include "$root/tools/bootstrap/compat/darwin.h" \
    -x c -o check-darwin - <<'C'
#include <string.h>
_Static_assert(roundup2(9, 8) == 16, "Citrus entry rounding");
struct entry {
	char tag;
	int value;
} __packed;
_Static_assert(sizeof(struct entry) == 1 + sizeof(int), "packed entry");
static __always_inline int
check_path(void)
{
	return strcmp(_PATH_CP, "/bin/cp");
}
int
main(void)
{
	return check_path();
}
C
./check-darwin
# Do not pull in gnulib wrappers before grep's config.h.
"$CC" -I"$root/gnu/usr.bin/grep/libgreputils" -x c -E \
    -include "$root/tools/bootstrap/compat/darwin.h" /dev/null >/dev/null
