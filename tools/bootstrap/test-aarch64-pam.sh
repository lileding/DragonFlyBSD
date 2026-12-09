#!/bin/sh
set -eu
tools=$1
world=$2
out=$3
export OBJFORMAT_PATH="$tools" PATH="$tools/usr/bin:$PATH"
export CCVER=gcc120 LDVER=ld.bfd BINUTILSVER=binutils234
cc -nostdinc -isystem "$world/usr/include" -B"$world/usr/lib/" \
    -B"$world/usr/lib/gcc120/" -L"$world/usr/lib" -O2 -fno-builtin \
    -static -o "$out" -x c - -lpam -lypclnt -lcrypt -lutil <<'C'
#include <stddef.h>

/* Verify the static linker set without consulting host PAM policy. */
struct pam_module;
struct pam_module *openpam_static(const char *);

int
main(void)
{
	if (openpam_static("pam_deny.so") == NULL ||
	    openpam_static("pam_passwdqc.so") == NULL ||
	    openpam_static("pam_unix.so") == NULL)
		return 1;
	return openpam_static("missing_module.so") != NULL;
}
C
obj=$world$PWD
symbols=$(nm "$world/usr/lib/libpam.a")
if printf "%s\n" "$symbols" | grep -q ' T MD4_'; then
	echo "Static PAM exports private MD4 symbols" >&2
	exit 1
fi
exec sh "$(dirname "$0")/test-aarch64-static.sh" "$tools" "$obj" \
    usr.bin/login/login usr.bin/passwd/passwd usr.bin/su/su usr.bin/telnet/telnet
