#!/bin/sh
# Run the DragonFly build with native make or the in-tree bootstrap.
set -eu
CDPATH= cd -P "$(dirname "$0")"
case ${1-} in
-h|--help)
	cat <<'EOF'
Usage: sh build.sh [make options] [NAME=value ...] [target ...]
       sh build.sh --check
DragonFly uses native make. TARGET_ARCH defaults to the host CPU.
  sh build.sh -j8 TARGET_ARCH=x86_64 buildcrossworld
  sh build.sh TARGET_ARCH=x86_64 DESTDIR=/usr/cross/x86_64 installcrossworld
  sh build.sh -j8 TARGET_ARCH=x86_64 crossworld
  sh build.sh -j8 TARGET_ARCH=x86_64 buildworld
  sh build.sh TARGET_ARCH=x86_64 world-image
crossworld installs to DESTDIR or the target-specific crossworld directory in obj.
On DragonFly, image targets use native install privileges.
Use a case-sensitive volume for sources, objects and image staging.
EOF
	exit 0 ;;
--check)
	[ "$#" -eq 1 ] || { echo "Usage: sh build.sh --check" >&2; exit 1; }
	exec sh tools/bootstrap/check.sh ;;
esac
case $(uname -s) in
DragonFly) make=make ;;
*) echo "Unsupported build host: $(uname -s)" >&2; exit 1 ;;
esac
for target do
	case $target in
	buildcrossworld|installcrossworld|crossworld)
		[ "$make" != make ] || set -- -m "$PWD/share/mk" "$@"
		exec "$make" -f tools/bootstrap/mk/crossworld.mk "$@" ;;
	world-image)
		[ "$make" != make ] || exec make -m "$PWD/share/mk" -f Makefile.inc1 -f tools/bootstrap/mk/image.mk "$@" ;;
	esac
done
exec "$make" "$@"
