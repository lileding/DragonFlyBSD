#!/bin/sh
# Bootstrap the in-tree bmake with the host C compiler.
set -eu

if [ "$#" -ne 1 ] || [ -z "$1" ]; then
	echo "usage: $0 objdir" >&2
	exit 1
fi
root=$(CDPATH= cd -P "$(dirname "$0")/../.." && pwd)
mkdir -p "$1"
objdir=$(CDPATH= cd -P "$1" && pwd)
cd "$root/contrib/bmake"
. ./VERSION

version=$(awk '$1 == "#define" && $2 == "__DragonFly_version" {
	print $3
	exit
}' "$root/sys/sys/param.h")
: "${version:?Missing __DragonFly_version}"
release=$((version / 100000)).$((version % 100000 / 100))
arch=$(uname -m)
case "$arch" in
arm64) arch=aarch64 ;;
esac

# Darwin deprecates vfork and lacks DragonFly's hw.machine_arch.
set -- -DMAKE_NATIVE "-DMAKE_MACHINE_ARCH=\"$arch\""
case "$(uname -s)" in
Darwin) set -- "$@" -DFORK_FUNCTION=fork ;;
esac

# Keep the source list in sync with usr.bin/bmake/Makefile.
exec "${HOST_CC:-cc}" "$@" -I. -I"$root/usr.bin/bmake" \
    -DHAVE_CONFIG_H -DNO_PWD_OVERRIDE -DUSE_META \
    "-DMAKE_VERSION=\"$_MAKE_VERSION\"" \
    "-D_PATH_DEFSYSPATH=\"$root/share/mk\"" \
    "-DDFVER=\"$version\"" "-DOSREL=\"$release\"" \
    -o "$objdir/bmake" \
    arch.c buf.c compat.c cond.c dir.c for.c hash.c job.c lst.c main.c \
    make.c make_malloc.c meta.c metachar.c parse.c str.c stresep.c suff.c \
    targ.c trace.c util.c var.c
