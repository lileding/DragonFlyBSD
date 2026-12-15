#!/bin/sh
# Cross-build and inspect DragonFly DPorts from a macOS arm64 host.
# DPORTS_ARCH selects the target architecture (default aarch64).
#
# The source and object layout follows tools/bootstrap/mk/crossworld.mk.
# The crossworld is the sysroot for the target compilers; host
# helpers (GNU make, indexinfo and pkg) are runnable macOS programs.
#
# Typical use:
#   sh tools/bootstrap/dports.sh setup
#   sh tools/bootstrap/dports.sh build devel/gmake archivers/zstd ports-mgmt/pkg
#   sh tools/bootstrap/dports.sh verify
#
# See doc/dports-crossbuild.md for the compose and QEMU workflow.
set -eu

ROOT=$(CDPATH= cd -P "$(dirname "$0")/../.." && pwd)
DPORTS_ARCH=${DPORTS_ARCH:-aarch64}
# Keep the original aarch64 state paths and use a suffix for other targets.
arch_suffix=
[ "$DPORTS_ARCH" = aarch64 ] || arch_suffix=-$DPORTS_ARCH
OBJ=${DPORTS_OBJ:-$ROOT/obj}
WORK=${DPORTS_WORK:-$ROOT/.dports}
CROSSWORLD=${CROSSWORLD:-$OBJ$ROOT/crossworld_$DPORTS_ARCH}
SYSROOT=$CROSSWORLD/sysroot
HOSTTOOLS=${DPORTS_HOSTTOOLS:-$OBJ/hosttools}
LOCALBASE=${DPORTS_LOCALBASE:-$WORK/localbase$arch_suffix}
DPORTS_TREE=${DPORTS_TREE:-$WORK/DPorts-composed}
DISTDIR=${DPORTS_DISTDIR:-$WORK/distfiles}
PKGDIR=${DPORTS_PACKAGES:-$OBJ/dports-packages$arch_suffix}
TARGET_ROOT=${DPORTS_DESTDIR:-$OBJ/dports-root$arch_suffix}
WRKDIRPREFIX=${DPORTS_WRKDIRPREFIX:-$OBJ/dports-work$arch_suffix}
BMAKE=$OBJ/bootstrap$ROOT/bin/bmake
JOBS=${JOBS:-16}

usage() {
	cat <<'EOF'
Usage: sh tools/bootstrap/dports.sh COMMAND [ARGS]

Commands:
  setup        Check the host tools and write the target ports make.conf data
  env          Print shell exports for a manual ports build shell
  build PORT.. extract, build, stage and package the named origin directories
  clean PORT.. run the clean target for the named origin directories
  install      register all built packages in DPORTS_DESTDIR
  verify       check the ABI and origin metadata of every built package
  image DIR    install built packages in a staged IMAGE and repack its disk

Environment: DPORTS_ARCH (aarch64, x86_64 or riscv64), DPORTS_OBJ, DPORTS_WORK,
CROSSWORLD, DPORTS_HOSTTOOLS, DPORTS_TREE, DPORTS_PACKAGES, DPORTS_DESTDIR,
DPORTS_DISTDIR, DPORTS_LOCALBASE, DPORTS_WRKDIRPREFIX, JOBS.
EOF
}

die() { echo "dports: $*" >&2; exit 1; }

check_host() {
	[ -x "$BMAKE" ] || die "missing bootstrap bmake: $BMAKE (run build.sh buildcrossworld first)"
	[ -x "$CROSSWORLD/bin/cc" ] || die "missing $DPORTS_ARCH crossworld: $CROSSWORLD (run installcrossworld)"
	[ -f "$SYSROOT/usr/include/sys/param.h" ] || die "the crossworld has no sysroot: $SYSROOT"
	[ -x "$HOSTTOOLS/bin/gmake" ] || die "missing host gmake in $HOSTTOOLS/bin"
	[ -x "$HOSTTOOLS/bin/indexinfo" ] || die "missing host indexinfo in $HOSTTOOLS/bin"
	[ -x "$HOSTTOOLS/sbin/pkg-static" ] || die "missing host pkg in $HOSTTOOLS/sbin"
	[ -d "$DPORTS_TREE/Mk" ] || die "no composed DPorts tree: $DPORTS_TREE"
}

check_setup() {
	check_host
	[ -f "$LOCALBASE/share/toolchains/$DPORTS_ARCH.mk" ] || die "missing $DPORTS_ARCH toolchain file; run dports.sh setup"
	[ -e "$SYSROOT/bin/sh" ] || die "missing target ABI probe $SYSROOT/bin/sh; run dports.sh setup"
}

# Export the target compiler and the host-side helpers used by the ports build.
# bsd.port.mk takes ARCH and OPSYS from here, in preference to running uname.
dports_env() {
	check_setup
	export PORTSDIR="$DPORTS_TREE"
	export WRKDIRPREFIX="$WRKDIRPREFIX"
	export DISTDIR="$DISTDIR" PACKAGES="$PKGDIR"
	export BATCH=yes PKG_DEPENDS=
	export OPSYS=DragonFly OSVERSION=9999999 ARCH="$DPORTS_ARCH" HOSTARCH="$DPORTS_ARCH"
	export CROSS_TOOLCHAIN="$DPORTS_ARCH" CROSS_SYSROOT="$SYSROOT"
	export LOCALBASE="$LOCALBASE" PREFIX=/usr/local
	export BINMODE=555 NOBINMODE=444 SHAREMODE=444 MANMODE=444 LIBMODE=444
	export SYSCTL="$OBJ/bootstrap$ROOT/bin/sysctl"
	export MAKE_JOBS_NUMBER="$JOBS"
	export PATH="$LOCALBASE/bin:$CROSSWORLD/bin:$OBJ/bootstrap$ROOT/bin:$HOSTTOOLS/bin:$PATH"
	export MAKESYSPATH="$DPORTS_TREE/Mk:$ROOT/share/mk:$ROOT/tools/bootstrap/mk"
	export OPTIONS_UNSET='NLS DOCS EXAMPLES LZ4 DTRACE'
	unset CPPFLAGS LDFLAGS PKG_CONFIG_PATH
	# DPorts patches use DragonFly's private SSL paths.  They need the
	# target copies when the compiler runs on the host.
	export CPPFLAGS="-I$SYSROOT/usr/include/priv"
	export LIBRARY_PATH="$SYSROOT/usr/lib/priv:$SYSROOT/usr/lib"
	export LDFLAGS="-L$SYSROOT/usr/lib/priv"
	# do-build uses env -i; MAKE_ENV/CONFIGURE_ENV carry the path that GCC
	# needs to resolve DragonFly private SSL libraries.
	export MAKE_ENV="LIBRARY_PATH=$LIBRARY_PATH" CONFIGURE_ENV="LIBRARY_PATH=$LIBRARY_PATH"
	export PKG_BIN="$HOSTTOOLS/sbin/pkg-static"
	export PKG_DBDIR="$TARGET_ROOT/var/db/pkg"
	export ABI_FILE="$SYSROOT/bin/sh"
	export INSTALL_AS_USER=1
}

setup() {
	check_host
	mkdir -p "$LOCALBASE/share/toolchains" "$LOCALBASE/bin"
	mkdir -p "$PKGDIR/All" "$DISTDIR" "$TARGET_ROOT/var/db/pkg"
	cat > "$LOCALBASE/share/toolchains/$DPORTS_ARCH.mk" <<EOF
XCC=$CROSSWORLD/bin/cc
XCXX=$CROSSWORLD/bin/c++
XCPP=$CROSSWORLD/bin/cpp
CROSS_BINUTILS_PREFIX=$CROSSWORLD/bin/
EOF
	if [ ! -e "$SYSROOT/bin/sh" ]; then
		# bsd.port.mk sets PKG_ENV ABI_FILE=$CROSS_SYSROOT/bin/sh for
		# CROSS_TOOLCHAIN.  installcrossworld installs libraries and headers
		# only, so provide a target ELF for pkg's ABI check (never executed).
		mkdir -p "$SYSROOT/bin"
		printf 'int main(void) { return 0; }\n' | \
		    "$CROSSWORLD/bin/cc" --sysroot="$SYSROOT" -x c - -o "$SYSROOT/bin/sh"
	fi
	ln -sf "$HOSTTOOLS/bin/gmake" "$LOCALBASE/bin/gmake"
	ln -sf "$HOSTTOOLS/bin/indexinfo" "$LOCALBASE/bin/indexinfo"
	# DPorts links OpenSSL as -lssl/-lcrypto; DragonFly keeps those
	# libraries in /usr/lib/priv under private names.  The aliases let
	# the --sysroot linker find them through LIBRARY_PATH.
	for lib in ssl crypto; do
		ln -sf "libprivate_$lib.so" "$SYSROOT/usr/lib/priv/lib$lib.so"
		ln -sf "libprivate_$lib.a" "$SYSROOT/usr/lib/priv/lib$lib.a"
	done
	# configure and make expect the target uname, not the macOS host's.
	cat > "$LOCALBASE/bin/uname" <<EOF
#!/bin/sh
case "\${1-}" in
-s) echo DragonFly ;;
-m|-p) echo $DPORTS_ARCH ;;
-r) echo 6.5-DPORTS ;;
-a) echo "DragonFly localhost 6.5-DPORTS DragonFly 6.5-DPORTS $DPORTS_ARCH" ;;
''|-n) if [ -n "\${1-}" ]; then exec /usr/bin/uname "$@"; else echo "DragonFly localhost 6.5-DPORTS DragonFly 6.5-DPORTS $DPORTS_ARCH"; fi ;;
*) exec /usr/bin/uname "$@";;
esac
EOF
	chmod +x "$LOCALBASE/bin/uname"
	# The shell has to find the target pkg database without a host install.
	cat > "$WORK/pkg-root-wrapper-$DPORTS_ARCH.sh" <<EOF
#!/bin/sh
exec "$HOSTTOOLS/sbin/pkg-static" --rootdir="$TARGET_ROOT" "\$@"
EOF
	chmod +x "$WORK/pkg-root-wrapper-$DPORTS_ARCH.sh"
	cat <<EOF
setup: $CROSSWORLD
setup: $DPORTS_TREE
setup: write $LOCALBASE/share/toolchains/$DPORTS_ARCH.mk
EOF
}

print_env() {
	cat <<EOF
export PORTSDIR='$DPORTS_TREE'
export WRKDIRPREFIX='$WRKDIRPREFIX' DISTDIR='$DISTDIR' PACKAGES='$PKGDIR'
export BATCH=yes PKG_DEPENDS=
export DPORTS_ARCH='$DPORTS_ARCH'
export OPSYS=DragonFly OSVERSION=9999999 ARCH='$DPORTS_ARCH' HOSTARCH='$DPORTS_ARCH'
export CROSS_TOOLCHAIN='$DPORTS_ARCH' CROSS_SYSROOT='$SYSROOT'
export LOCALBASE='$LOCALBASE' PREFIX=/usr/local
export BINMODE=555 NOBINMODE=444 SHAREMODE=444 MANMODE=444 LIBMODE=444
export SYSCTL='$OBJ/bootstrap$ROOT/bin/sysctl' MAKE_JOBS_NUMBER='$JOBS'
export PATH='$LOCALBASE/bin:$CROSSWORLD/bin:$OBJ/bootstrap$ROOT/bin:$HOSTTOOLS/bin':\$PATH
export MAKESYSPATH='$DPORTS_TREE/Mk:$ROOT/share/mk:$ROOT/tools/bootstrap/mk'
export OPTIONS_UNSET='NLS DOCS EXAMPLES LZ4 DTRACE'
unset CPPFLAGS LDFLAGS PKG_CONFIG_PATH
export CPPFLAGS='-I$SYSROOT/usr/include/priv' LDFLAGS='-L$SYSROOT/usr/lib/priv'
export LIBRARY_PATH='$SYSROOT/usr/lib/priv:$SYSROOT/usr/lib'
export MAKE_ENV="LIBRARY_PATH=$SYSROOT/usr/lib/priv:$SYSROOT/usr/lib" CONFIGURE_ENV="LIBRARY_PATH=$SYSROOT/usr/lib/priv:$SYSROOT/usr/lib"
export PKG_BIN='$HOSTTOOLS/sbin/pkg-static' PKG_DBDIR='$TARGET_ROOT/var/db/pkg'
export ABI_FILE='$SYSROOT/bin/sh' INSTALL_AS_USER=1
BM='$BMAKE'
EOF
}

package_for_port() {
	port=$1
	pkgname=$(cd "$ROOT" && $BMAKE -C "$DPORTS_TREE/$port" -V PKGNAME | tail -1)
	echo "$PKGDIR/All/$pkgname.pkg"
}

register_package() {
	pkgfile=$1
	[ -r "$pkgfile" ] || die "missing package file: $pkgfile"
	# The package records libc.so.8 from DragonFly base; that base is not
	# registered in this database, so accept missing shared-library deps.
	ABI_FILE="$SYSROOT/bin/sh" INSTALL_AS_USER=1 \
	    "$HOSTTOOLS/sbin/pkg-static" --rootdir="$TARGET_ROOT" add -f -M "$pkgfile"
}

# On macOS pkg create may archive file xattrs as AppleDouble (._*) entries.
# DragonFly UFS cannot restore them and pkg add rejects those members as
# files missing from the manifest.  Drop those archive-only metadata entries
# without touching the package manifest.
filter_pkg_archive() {
	python3 - "$1" <<'PY'
import os, tarfile, sys

path = sys.argv[1]
with tarfile.open(path, "r:*") as src:
    if not any("/._" in name for name in src.getnames()):
        raise SystemExit(0)
    tmp = path + ".dports-tmp"
    with tarfile.open(tmp, "w:zst") as dst:
        for member in src:
            if "/._" in member.name:
                continue
            data = src.extractfile(member) if member.isfile() else None
            dst.addfile(member, data)
    os.replace(tmp, path)
PY
}

build() {
	[ $# -gt 0 ] || die "build needs at least one origin directory"
	dports_env
	for port in "$@"; do
		[ -d "$DPORTS_TREE/$port" ] || die "no such port: $port"
		echo ">>> $port"
		# pkg's docs patch is conditional on a header that is only present
		# in the DragonFly sysroot; the host's /usr/include judge is wrong.
		if [ "$port" = ports-mgmt/pkg ]; then
			"$BMAKE" -C "$DPORTS_TREE/$port" EXTRA_PATCHES= extract
			"$BMAKE" -C "$DPORTS_TREE/$port" EXTRA_PATCHES= patch
			wrksrc=$("$BMAKE" -C "$DPORTS_TREE/$port" -V WRKSRC | tail -1)
			# binutils 2.34 ld does not know --no-pie, and configure
			# does not see sysroot-private zstd through env -i.
			sed -e 's/ -Wl,--no-pie//' -e 's/@ZSTDLIB@/-lprivate_zstd/' \
			    "$wrksrc/src/Makefile.in" > "$wrksrc/src/Makefile.in.dports"
			mv "$wrksrc/src/Makefile.in.dports" "$wrksrc/src/Makefile.in"
			"$BMAKE" -C "$DPORTS_TREE/$port" EXTRA_PATCHES= build stage package
		else
			"$BMAKE" -C "$DPORTS_TREE/$port" extract build stage package
		fi
		set -- $(package_for_port "$port")
		filter_pkg_archive "$1"
		register_package "$1"
	done
}

clean_ports() {
	dports_env
	for port in "$@"; do
		"$BMAKE" -C "$DPORTS_TREE/$port" clean
	done
}

image() {
	dports_env
	stage=${1:?usage: dports.sh image IMAGEDIR/uefi}
	[ -d "$stage/root" ] || die "no staged image root under $stage"
	[ -f "$stage/world.spec" ] || die "missing $stage/world.spec"
	unset PKG_DBDIR
	for pkgfile in "$PKGDIR"/All/*.pkg; do
		[ -e "$pkgfile" ] || continue
		echo "image: install $(basename "$pkgfile")"
		ABI_FILE="$SYSROOT/bin/sh" INSTALL_AS_USER=1 "$PKG_BIN" \
		    --rootdir="$stage/root" add -f -M "$pkgfile"
	done
	mtree="$OBJ/bootstrap$ROOT/bin/mtree"
	tmp=$(mktemp -d)
	"$mtree" -cn -k type,uid,gid,mode,link -p "$stage/root" > "$tmp/tree"
	"$mtree" -C -k type,uid,gid,mode,link -f "$tmp/tree" > "$tmp/flat"
	# pkg does not write install metalog; add records for paths not in it.
	awk 'FNR==NR { have[$1]=1; next } !($1 in have) { print }' \
	    "$stage/root.METALOG" "$tmp/flat" > "$tmp/new"
	sed -E 's/ uid=[0-9]+ gid=[0-9]+/ uid=0 gid=0/' "$tmp/new" >> "$stage/root.METALOG"
	(cd "$ROOT" && sh tools/bootstrap/image/metalog.sh "$mtree" "$stage/root" \
	    "$stage/root.METALOG" . "$stage/world.spec" > "$stage/image.spec")
	rm -rf "$tmp"
	# Repack exactly as the arm64 uefi-image rule does.
	umask 077
	rm -f "$stage.img"
	"$OBJ/bootstrap$ROOT/bin/makefs" -F "$stage/image.spec" -t ffs -o version=1 \
	    -O 66m -M 2g -b 25% "$stage.img" "$stage/root"
	dd if="$stage/esp.img" of="$stage.img" bs=1048576 seek=1 conv=notrunc
	"$OBJ/bootstrap$ROOT/bin/uefi-boot.nx" "$stage.img"
}

install_all() {
	dports_env
	set -- "$PKGDIR"/All/*.pkg
	[ -e "$1" ] || die "no packages in $PKGDIR/All"
	for pkgfile in "$@"; do
		register_package "$pkgfile"
	done
}

verify() {
	dports_env
	abi=$($PKG_BIN -vv 2>/dev/null | sed -n 's/^ABI = "\(.*\)";$/\1/p' | head -1)
	[ -n "$abi" ] || die "could not determine target ABI from $SYSROOT/bin/sh"
	status=0
	for pkgfile in "$PKGDIR"/All/*.pkg; do
		[ -e "$pkgfile" ] || continue
		line=$($PKG_BIN query -F "$pkgfile" '%n %v %q %o' || true)
		echo "$line"
		case "$line" in
		*" $abi "*) ;;
		*) echo "dports: not $abi: $pkgfile" >&2; status=1 ;;
		esac
	done
	exit $status
}

cmd=${1:-help}
[ $# -gt 0 ] && shift
case $cmd in
setup) setup ;;
check-setup) check_setup ;;
env) print_env ;;
build) build "$@" ;;
clean) clean_ports "$@" ;;
install) install_all ;;
verify) verify ;;
run) dports_env; exec "$@" ;;
image) image "$@" ;;
help|-h|--help) usage ;;
*) usage >&2; exit 2 ;;
esac
