#!/bin/sh
# Exercise the public entry point with the real bootstrap make.
set -eu
root=$(CDPATH= cd -P "$(dirname "$0")/../../.." && pwd)
work=$(mktemp -d "${TMPDIR:-/tmp}/dfentry.XXXXXXXX")
trap 'rm -rf "$work"' EXIT
cd "$work"
unset TARGET_ARCH MACHINE_ARCH MACHINE_PLATFORM MAKEFLAGS NO_ALTCOMPILER
export MAKEOBJDIRPREFIX="$work/obj"
arch=$(uname -m)
[ "$arch" != arm64 ] || arch=aarch64
sh "$root/build.sh" -j2 TARGET_ARCH=x86_64 'MESSAGE=two words' \
    -v MACHINE_ARCH -v TARGET_ARCH -v TARGET_PLATFORM -v MAKEOBJDIRPREFIX \
    -v MESSAGE -v _build_compilers >actual
printf '%s\n' "$arch" x86_64 pc64 "$MAKEOBJDIRPREFIX" 'two words' gcc120 >expected
diff -u expected actual

bin=$MAKEOBJDIRPREFIX/bootstrap$root/bin
ln "$bin/bmake" previous
sh "$root/build.sh" TARGET_PLATFORM=probe -v TARGET_ARCH >actual
test "$(cat actual)" = "$arch"
test "$bin/bmake" -ef previous
touch -t 200001010000 "$bin/bmake"
sh "$root/build.sh" TARGET_ARCH=x86_64 -v TARGET_ARCH >actual
test ! "$bin/bmake" -ef previous
test "$(cat actual)" = x86_64
if [ ! -d "$root/sys/cpu/$arch" ]; then
	if sh "$root/build.sh" buildworld >log 2>&1; then exit 1; fi
	grep -F "TARGET_ARCH=$arch" log
fi
if sh "$root/build.sh" TARGET_ARCH=x86_64 no-such-build-target >log 2>&1; then
	exit 1
fi
grep -q no-such-build-target log

# Native builds must not bootstrap a compiler or set cross-build defaults.
printf '#!/bin/sh\necho DragonFly\n' >uname
cat >make <<'EOF'
#!/bin/sh
test -z "${NO_ALTCOMPILER+x}" || exit 1
test "$#" = 2 && test "$1" = "-j2" && test "$2" = buildworld || exit 1
exit 42
EOF
chmod +x uname make
status=0
PATH="$work:$PATH" sh "$root/build.sh" -j2 buildworld || status=$?
test "$status" = 42
