#!/bin/sh
# Check bootstrap order and the actual sources of the staged commands.
set -eu
make=$1
stage() {
	"$make" TARGET_ARCH=x86_64 -v "$1"
}
tools=$(stage BTOOLSDEST)
test -x "$tools/bin/sh"
test -x "$tools/usr/bin/crunchgen"
serial=$(stage _host_serial)
parallel=$(stage _host_parallel)
case $(uname -s) in
Darwin)
	bin='dd hostname'
	commands='uname chflags xargs tail grep sort'
	early='usr.bin/yacc'
	test -x "$tools/usr/sbin/tzsetup" ;;
Linux)
	bin='hostname rm sh kill mv test'
	commands='uname xargs tail grep sort m4 awk find tr gzip env'
	early='usr.bin/sed usr.bin/mktemp usr.bin/join usr.bin/lorder usr.bin/tsort usr.bin/yacc'
	test ! -e "$tools/usr/sbin/tzsetup"
	test "$(PATH=$(stage STRICTTMPPATH) command -v chflags)" = "$PWD/tools/bootstrap/linux/chflags" ;;
esac
case "$serial" in
"$early "*) ;;
*) echo "Unexpected bootstrap order: $serial" >&2; exit 1 ;;
esac
for dir in $serial; do
	case " $parallel " in
	*" $dir "*) echo "Duplicate bootstrap tool: $dir" >&2; exit 1 ;;
	esac
done
test "$(stage _host_bin)" = "$bin"
test "$(stage _host_commands)" = "$commands"
for cmd in $bin; do
	test "$(readlink "$tools/bin/$cmd")" = "/bin/$cmd"
done
for cmd in $commands egrep fgrep; do
	test "$(readlink "$tools/usr/bin/$cmd")" = "/usr/bin/$cmd"
done
for cmd in make install crunchide; do
	test "$(readlink "$tools/usr/bin/$cmd")" = "${make%/*}/$cmd"
done
test "$(readlink "$tools/usr/sbin/mtree")" = "${make%/*}/mtree"
