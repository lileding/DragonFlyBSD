#!/bin/sh
# Check host linking and dependency generation in a private Darwin build.
set -eu
root=$1
make=$2
export MAKEOBJDIRPREFIX="$PWD/objects"
export CC=${HOST_CC:-cc}
unset MACHINE_PLATFORM HOST_BINUTILSVER TARGET TARGET_PLATFORM
stage() {
	"$make" -C "$root" -f Makefile.inc1 TARGET_ARCH=x86_64 "$@"
}
stage _mtreetmp
dirs=$(stage -v BSTRAPDIRS1)
case " $dirs " in *" bin/dd "*|*" bin/hostname "*) exit 1 ;; esac
case "$dirs" in *usr.bin/yacc*bin/expr*) ;; *) exit 1 ;; esac
tools=$(stage -v BTOOLSDEST)
world=$(stage -v WORLDDEST)
test -d "$world/usr/include/sys"
test -d "$tools/usr/obj"
stage -v BMAKE -v XMAKE >commands
if [ "$(grep -c 'NOSHARED=no' commands)" -ne 2 ]; then
	echo "Host tools must not require static linking" >&2
	exit 1
fi
# GCC 12 exposes the flex varargs bug at -O but can hide it at -O2.
export CFLAGS=-O
stage BSTRAPDIRS1="bin/chmod bin/cp bin/cpdup bin/test bin/kill \
    usr.bin/yacc bin/expr usr.bin/m4" \
    BSTRAPDIRS2="usr.bin/gzip usr.bin/flex usr.bin/uuencode usr.bin/uudecode \
    usr.bin/localedef usr.bin/xinstall" _bootstrap-tools
stage -v NXLDFLAGS >flags
if grep -q -- '-static' flags; then
	echo "Host generators must not require static linking" >&2
	exit 1
fi
test -s "$tools$root/bin/chmod/.depend"
test -x "$tools/bin/chmod"
test -x "$tools/bin/cpdup"
test -x "$tools/usr/bin/gzip"
grep -q 'compat/darwin.h' "$tools$root/bin/cpdup/.depend"
stage -v WMAKE >world-command
if grep -q 'compat/darwin.h' world-command; then
	echo "Darwin compatibility header leaked into world" >&2
	exit 1
fi
M4="$tools/usr/bin/m4" "$tools/usr/bin/lex" -t \
    "$root/usr.sbin/config/lang.l" >scanner.c
grep -q 'yylex' scanner.c
sh "$root/tools/bootstrap/test-darwin.sh" "$tools" "$root"
