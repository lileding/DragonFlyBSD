#!/bin/sh
# Build through the upstream stage targets, with no preinstalled BSD make.
set -eu
root=$(CDPATH= cd -P "$(dirname "$0")/../../.." && pwd)
work=$(mktemp -d "${TMPDIR:-/tmp}/dfbtools.XXXXXXXX")
trap 'rm -rf "$work"' EXIT
export MAKEOBJDIRPREFIX="$work/obj"
cd "$root"
make=$(tools/bootstrap/build.sh)
"$make" -j8 TARGET_ARCH=x86_64 _worldtmp _bootstrap-tools
tools=$("$make" TARGET_ARCH=x86_64 -v BTOOLSDEST)
test -f "$tools/.bootstrap_done"
test -s "$tools$root/bin/cpdup/.depend"
grep -q 'compat/.*h' "$tools$root/bin/cpdup/.depend"
sh tools/bootstrap/tests/test-host-commands.sh "$make"
sh tools/bootstrap/tests/test-stage-flags.sh "$make"
cd "$work"
bin=$tools/usr/bin
sbin=$tools/usr/sbin
sh "$root/tools/bootstrap/tests/test-stage-commands.sh" "$bin" "$make"
nm "$bin/crunchide" >symbols
grep -Eq ' _?hide_elf64$' symbols
test "$("$tools/bin/expr" 2 + 3)" = 5
"$bin/make" -r -f /dev/null -V .MAKE.DF.VERSION >version
grep -Eq '^[0-9]+$' version
mkdir tree database
"$sbin/mtree" -N "$root/etc" -WdeU -p tree -f "$root/etc/mtree/BSD.usr.dist" >log
test -d tree/obj
printf 'root:*:0:0::0:0:Test:/:/bin/sh\n' >database/input
"$sbin/pwd_mkdb" -p -d database database/input
printf 'root:*:0:0:Test:/:/bin/sh\n' >expected
cmp expected database/passwd
test -s database/pwd.db
test -s database/spwd.db
"$bin/cap_mkdb" -f database/termcap "$root/share/termcap/termcap.src"
test -s database/termcap.db
printf 'a b\nb c\n' | "$bin/tsort" -q >sorted
printf 'a\nb\nc\n' | cmp - sorted
printf 'DragonFly\000bootstrap\n' >payload
"$bin/uuencode" -m payload remote >encoded
"$bin/uudecode" -p encoded >decoded
cmp payload decoded
"$bin/install" -U -m 644 payload installed
cmp payload installed
M4="$bin/m4" "$bin/lex" -t "$root/usr.sbin/config/lang.l" >scanner.c
grep -q 'yylex' scanner.c
"$bin/localedef" -D -U -i "$root/share/colldef/en_US.UTF-8.src" \
    -f "$root/tools/tools/locale/etc/final-maps/map.UTF-8" en_US.UTF-8
test -s en_US.UTF-8.LC_COLLATE
