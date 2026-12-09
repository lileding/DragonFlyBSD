# Shared by the Darwin test image builders.
test "$(uname -s)" = Darwin
make=$1
out=$(cd "$2" && pwd)
test ! -e "$out/world.ufs"
export DESTDIR="$out/root" DFLY_INSTALL_META=1
mkdir -m 755 "$DESTDIR"
arch=${3:-x86_64}
set -- -f Makefile.inc1 -DNO_ALTCOMPILER TARGET_ARCH="$arch"
if [ "$arch" = aarch64 ]; then
    set -- "$@" -DNOPROFILE
fi
tools=$("$make" "$@" -V '${BTOOLSDEST}')
STRIPBIN=$("$make" "$@" -V '${CTOOLSDEST}/usr/libexec/${WORLD_BINUTILSVER}/elf/strip')
export STRIPBIN
test -x "$STRIPBIN"
set -- "$@" -DNO_BACKUP -DNOFSCHG MTREE_FSCHG=-W ZIC_UG_FLAGS= \
    INSTALL="$tools/usr/bin/install -U -N $PWD/etc"
"$make" "$@" installworld
sh tools/bootstrap/test-initrd.sh
"$make" "$@" -f - host-distribution <<'MAKE'
host-distribution:
	cd ${.CURDIR}/etc; ${IMAKEENV} make distribution
MAKE
cd "$DESTDIR/etc"
printf '%s\n' 'hostname="crossworld.localdomain"' 'sshd_enable="NO"' \
    'sendmail_enable="NONE"' 'dumpdev="NO"' 'blanktime="NO"' >rc.conf
if [ "$arch" = x86_64 ]; then
    awk '/^console[[:space:]]/ {print "console\t\"/usr/libexec/getty Pc\"\tcons25\ton secure"; next}
        !/^#/ {sub(/[[:space:]]on[[:space:]]/, " off ")} {print}' ttys >ttys.new
    mv ttys.new ttys
fi
cd - >/dev/null
awk -f tools/bootstrap/world-spec.awk >"$out/world.spec"
