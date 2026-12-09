#!/bin/sh
# Run under the arm64 kernel. Exercise both crt1 and the rtld handoff
# with different argument counts and environment sizes.
set -eu
for shell in /bin/sh /rescue/sh; do
	n=0
	while [ "$n" -lt 16 ]; do
		ENTRY_TEST="value $n" "$shell" -c '
			test "$0" = entry && test "$#" = 3 &&
			test "$1" = "two words" && test -z "$2" &&
			test "$ENTRY_TEST" = "value $3"
		' entry 'two words' '' "$n"
		ENTRY_TEST="another value $n" "$shell" -c '
			test "$#" = 2 && test "$1" = one &&
			test "$ENTRY_TEST" = "another value $2"
		' entry one "$n"
		n=$((n + 1))
	done
	echo "$shell: 32 entry checks passed"
done
