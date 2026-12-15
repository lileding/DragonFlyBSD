# DragonFly DPorts cross-build from macOS

This is the macOS arm64 implementation for building DPorts on top of the
crossbuild work: compose DPorts from DeltaPorts, cross-compile a small set of
ports for DragonFly/aarch64, x86_64 and riscv64, then test the aarch64
binaries in the upstream arm64 kernel under QEMU, the x86_64 binaries in
dfly's VKERNEL64, and the riscv64 binaries in a riscv64 world chroot under
qemu-riscv64-static inside the x86_64 vkernel.

## Worktree and branches

- Worktree: `DragonFlyBSD/.agents/worktrees/aarch64-dports`, branch
  `aarch64-dports`, created from `origin/crossbuild` at `5f1762b3b9`.
- `origin/arm64` (`c0f7aa9e9e`) was merged in `aec62add64`.  The arm64 branch
  is the crossbuild tip plus the arm64 kernel, ELF loader, ARM64_GENERIC image
  rules and aarch64 machine-header changes.  The header changes also fix
  `machine/ucontext.h`: strict XSI builds (`_XOPEN_SOURCE=600`, used by Lua in
  pkg) now use `__register_t` instead of a BSD-visible-only `register_t`.
- Generated state stays in the ignored `obj/` and `.dports/` directories.
  The driver is `tools/bootstrap/dports.sh`.

## 1. Crossworld for aarch64, x86_64 and riscv64

```sh
MAKEOBJDIRPREFIX=$PWD/obj sh build.sh -j16 TARGET_ARCH=aarch64 buildcrossworld
MAKEOBJDIRPREFIX=$PWD/obj sh build.sh TARGET_ARCH=aarch64 installcrossworld
```

After merging the arm64 branch the same two commands were run again to
refresh the sysroot.  `obj$PWD/crossworld_aarch64/sysroot` contains the
target include tree and libraries; `bin/cc --sysroot ...` emits ELF 64-bit
ARM aarch64 for DragonFly.

`sh build.sh -j16 TARGET_ARCH=aarch64 buildworld` was also run after the
merge.  The UEFI image target performs its own installworld into
`obj$PWD/images/aarch64/uefi/root`.

The same commands with `TARGET_ARCH=x86_64` produced
`obj$PWD/crossworld_x86_64`; its `bin/cc -dumpmachine` is
`x86_64-pc-dragonflybsd`.  The crossbuild x86_64 commit supplies
VKERNEL64 support.  dfly already has a bootable VKERNEL64, so no local
kernel build is needed for the x86_64 DPorts test.

The same commands with `TARGET_ARCH=riscv64` produced
`obj$PWD/crossworld_riscv64`; its `bin/cc -dumpmachine` is
`riscv64-pc-dragonflybsd`, and pkg reports the ABI as
`dragonfly:6.6:riscv64`.

## 2. Compose DPorts from DeltaPorts

Shallow inputs used for this run:

| tree | commit |
| --- | --- |
| DeltaPorts | `f67ba09c780991a7f9b21448d5c2c5dba830d99b` |
| Polytropos | `c931e2f1a2c4b6f0c200bb0c36b6e7d6137eacd4` |
| freebsd-ports `main` | `31c342f687784031666dca27e4318383d43f676e` |
| lock root (existing DPorts checkout) | `/Volumes/Sources/DPorts` (`e2f31ebea3a`) |

```sh
git clone --depth 1 https://github.com/DragonFlyBSD/DeltaPorts.git .dports/DeltaPorts
git clone --depth 1 https://github.com/DragonFlyBSD/polytropos.git .dports/Polytropos
git clone --depth 1 --branch main https://github.com/freebsd/freebsd-ports.git .dports/freebsd-ports
cd .dports/Polytropos
sh bin/dportsv3 compose --target @main \
  --delta-root ../DeltaPorts --freebsd-root ../freebsd-ports \
  --lock-root /Volumes/Sources/DPorts --output ../DPorts-composed \
  --prune-stale-overlays --json > ../compose.json
```

Result: `.dports/DPorts-composed` has 31,475 origins (5,526 DeltaPorts
overlays).  The 2026-12-14 freebsd-ports main has drifted from the 2026-12-12
DeltaPorts tip: compose exits 2 with 70 pre-existing overlay errors across
29 origins, while `--prune-stale-overlays` handles 182 stale origins.  Those
are unrelated to the cross build; the ports built below have 0 compose
errors.  The JSON report is `.dports/compose.json` (summary: errors 70,
applied_ops 6921, total_ops 7644, port_total 31475).

## 3. Cross-build environment for ports

`sh tools/bootstrap/dports.sh setup` writes the toolchain file and host
helpers, then `dports.sh build ORIGIN...` runs the normal ports
`extract build stage package` targets.  `DPORTS_ARCH` selects the target and
defaults to `aarch64`; use `DPORTS_ARCH=x86_64` or `DPORTS_ARCH=riscv64`.
Non-default architectures get a `-$DPORTS_ARCH` suffix on their state paths
(`obj/dports-packages-x86_64`, `obj/dports-root-x86_64`,
`obj/dports-work-x86_64`, `.dports/localbase-x86_64`, and the matching
`-riscv64` paths), so all three builds coexist:

- `$LOCALBASE/share/toolchains/$DPORTS_ARCH.mk` sets XCC/XCXX/XCPP and
  CROSS_BINUTILS_PREFIX; bsd.port.mk's existing CROSS_TOOLCHAIN support sets
  `CC=... --sysroot=$SYSROOT` and the target binutils.
- `$LOCALBASE/bin/uname` answers DragonFly and the selected architecture for
  configure and make (otherwise configure detects Darwin and adds
  `-install_name` etc).  It is in the architecture-specific localbase so the
  builds cannot overwrite each other.
- `CPPFLAGS -I$SYSROOT/usr/include/priv` and
  `LIBRARY_PATH=$SYSROOT/usr/lib/priv:$SYSROOT/usr/lib` bridge DragonFly's
  /usr/include/priv and /usr/lib/priv private-SSL paths to the sysroot.
  The sysroot gets `libssl.so/.a -> libprivate_ssl.so/.a` and the matching
  crypto aliases.  LIBRARY_PATH is also placed in MAKE_ENV and CONFIGURE_ENV
  because do-build runs under `env -i`.
- `PKG_BIN=${HOSTTOOLS}/sbin/pkg-static`, `PKG_DBDIR=$TARGET_ROOT/var/db/pkg`,
  `INSTALL_AS_USER=1` and a target `ABI_FILE=$SYSROOT/bin/sh` keep port
  dependency records in the private `obj/dports-root`, never in host
  `/var/db/pkg` or `/usr/local`.
  `setup` compiles a tiny `$DPORTS_ARCH` ELF at `$SYSROOT/bin/sh` when it is
  missing: bsd.port.mk sets `PKG_ENV ABI_FILE=${CROSS_SYSROOT}/bin/sh` for
  CROSS_TOOLCHAIN, but installcrossworld installs libraries and headers only.
  pkg reads the probe to identify the ABI; it is never executed on the host.
- `OPTIONS_UNSET='NLS DOCS EXAMPLES LZ4 DTRACE'` avoids host-only
  documentation/NLS tools and liblz4.  DTRACE is an x86_64 default option, but
  the macOS host DTrace is not usable for the target.  `PKG_DEPENDS=` disables
  the implicit dependency on ports-mgmt/pkg (there is no pkg in a macOS host
  prefix).

Host programs were built for macOS from source: indexinfo 0.3.1,
GNU make 4.4.1 (host gmake for the gmake build dependency), and FreeBSD pkg
2.9.4 (configured against Homebrew libarchive and OpenSSL 3; its source
needed `ASN1_STRING_get_length` -> `ASN1_STRING_length` for OpenSSL 3.5).

Two source-level build shims are encoded for ports-mgmt/pkg in dports.sh:
its Makefile's `exists(/usr/include/sys/jail.h)` is evaluated on the macOS
host (use `EXTRA_PATCHES=`), and the generated pkg Makefile needs
`-Wl,--no-pie` removed for binutils 2.34 ld plus `-lprivate_zstd` after
libarchive (`@ZSTDLIB@`).  The helper applies these after `extract`/`patch`
and before `build`.  A clean `dports.sh clean pkg && dports.sh build pkg`
was rerun successfully.

`pkg create` on macOS also archives `com.apple.provenance` xattrs as
AppleDouble `._*` tar members.  DragonFly UFS cannot restore them and pkg
add rejects those members as not present in the manifest.
`filter_pkg_archive` drops those members after `pkg create` and rewrites the
archive as zstd.  The packages for all three architectures below have zero
`._*` members.

Results (`sh tools/bootstrap/dports.sh verify`):

| package | origin | ABI |
| --- | --- | --- |
| gmake-4.4.1_1 | devel/gmake | dragonfly:6.6:aarch64 |
| zstd-1.6.0_1 | archivers/zstd | dragonfly:6.6:aarch64 |
| pkg-2.9.4_1 | ports-mgmt/pkg | dragonfly:6.6:aarch64 |
| tcl86-8.6.18_2 | lang/tcl86 | dragonfly:6.6:aarch64 |

For x86_64 (`DPORTS_ARCH=x86_64 sh tools/bootstrap/dports.sh verify`):

| package | origin | ABI |
| --- | --- | --- |
| gmake-4.4.1_1 | devel/gmake | dragonfly:6.6:x86:64 |
| zstd-1.6.0_1 | archivers/zstd | dragonfly:6.6:x86:64 |
| pkg-2.9.4_1 | ports-mgmt/pkg | dragonfly:6.6:x86:64 |
| tcl86-8.6.18_2 | lang/tcl86 | dragonfly:6.6:x86:64 |
| indexinfo-0.3.1_1 | print/indexinfo | dragonfly:6.6:x86:64 |

For riscv64 (`DPORTS_ARCH=riscv64 sh tools/bootstrap/dports.sh verify`):

| package | origin | ABI |
| --- | --- | --- |
| gmake-4.4.1_1 | devel/gmake | dragonfly:6.6:riscv64 |
| zstd-1.6.0_1 | archivers/zstd | dragonfly:6.6:riscv64 |
| pkg-2.9.4_1 | ports-mgmt/pkg | dragonfly:6.6:riscv64 |
| tcl86-8.6.18_2 | lang/tcl86 | dragonfly:6.6:riscv64 |
| indexinfo-0.3.1_1 | print/indexinfo | dragonfly:6.6:riscv64 |

The packages are `obj/dports-packages/All/*.pkg` (aarch64),
`obj/dports-packages-x86_64/All/*.pkg` and
`obj/dports-packages-riscv64/All/*.pkg`, with SHA256 files beside them.
`obj/dports-root`, `obj/dports-root-x86_64` and `obj/dports-root-riscv64`
are the private installed roots (four, five and five packages registered,
respectively).  `pkg` spells the x86_64 ABI as `x86:64`; the riscv64 ABI is
`riscv64`.

## 4. Kernel, image and boot proofs

```sh
MAKEOBJDIRPREFIX=$PWD/obj sh build.sh -j16 TARGET_ARCH=aarch64 KERNCONF=ARM64_GENERIC buildkernel
MAKEOBJDIRPREFIX=$PWD/obj sh build.sh TARGET_ARCH=aarch64 uefi-image
sh tools/bootstrap/dports.sh image $PWD/obj$PWD/images/aarch64/uefi
python3 tools/bootstrap/dports-qemu.py $PWD/obj$PWD/images/aarch64/uefi.img obj/dports-qemu.log
sh tools/bootstrap/tests/test-aarch64-dports.sh obj/dports-qemu.log
```

`uefi-image` invokes installworld into the stage, installs the just-built
ARM64_GENERIC kernel, creates the ESP and GPT UFS disk.  One host-side fix
was needed in `tools/bootstrap/image/metalog.sh`: mtree's account database
lookup now uses `$root/etc` instead of the relative `etc`, because bmake
runs the recipe from the object directory while cross-building.

`dports.sh image`: pkg-adds the four packages into `uefi/root` (with the
target ABI and a root-local pkg database), appends mtree records for the new
paths to root.METALOG, regenerates image.spec with metalog.sh, and repacks
the UFS filesystem into the same UEFI GPT disk.  The current image is
`obj$PWD/images/aarch64/uefi.img`.

### QEMU proof

`tools/bootstrap/dports-qemu.py` starts QEMU (virt, GICv2, cortex-a72, TCG,
512 MB, edk2-aarch64 firmware, NVMe root, ramfb, serial stdio), logs in as
root, and runs the commands with exit-status markers:

```
uname -a
id -u
mount
/usr/local/bin/gmake --version
/usr/local/bin/zstd --version
/usr/local/sbin/pkg-static --version
/usr/local/sbin/pkg-static info
make a Makefile with gmake and run it
zstd compress/decompress round trip
run a Tcl script with tclsh8.6: version, arithmetic, file round trip, HTTP
```

Final transcript excerpt (`obj/dports-qemu.log`; all __DPORTS_* markers are 0):

```
DragonFly crossworld.localdomain 6.5-DEVELOPMENT DragonFly 6.5-DEVELOPMENT #0: ... arm64
/dev/nvme0s1a on / (ufs, local)
GNU Make 4.4.1
*** Zstandard CLI (64-bit) v1.6.0, by Yann Collet ***
2.9.4
gmake-4.4.1_1                  GNU version of 'make' utility
pkg-2.9.4_1                    Package manager
tcl86-8.6.18_2                 Tool Command Language
zstd-1.6.0_1                   Fast real-time compression algorithm
gmake-ok-42
hello-from-dports
tcl-version=8.6.18
tcl-ok-42
tcl-file=hello-from-tcl
tcl-http=2.9.9
tcl-library=/usr/local/lib/tcl8.6
```

`sh tools/bootstrap/tests/test-aarch64-dports.sh obj/dports-qemu.log` passes
and rejects any `panic:`.  The other arm64 image tests remain in
`tools/bootstrap/tests/test-arm64-*.sh`; the serial log also contains the
normal `Mounting root from ufs:nvme0s1a` and root login/`id -u` = 0 evidence.

### x86_64 vkernel proof (on dfly)

After building the x86_64 crossworld, setup and packages:

```sh
MAKEOBJDIRPREFIX=$PWD/obj sh build.sh -j16 TARGET_ARCH=x86_64 buildcrossworld
MAKEOBJDIRPREFIX=$PWD/obj sh build.sh TARGET_ARCH=x86_64 installcrossworld
DPORTS_ARCH=x86_64 sh tools/bootstrap/dports.sh setup
DPORTS_ARCH=x86_64 sh tools/bootstrap/dports.sh build \
    devel/gmake archivers/zstd ports-mgmt/pkg lang/tcl86 print/indexinfo
DPORTS_ARCH=x86_64 sh tools/bootstrap/dports.sh verify
```

The dfly test uses an isolated copy of the existing x86_64 vkernel root:
`~/dports-vkernel-x86_64/root.img` (copied from
`/var/tmp/arm-binutils.DHYbrcw2/root.img`), `swap.img` and the
`~/arm64/vkernel` binary.  A payload ISO has the five x86_64 packages plus
the crossworld's x86_64 `sysroot/bin/sh` as the pkg ABI probe.  The guest
script mounts the ISO, bootstraps `pkg-static` by extracting the pkg package
with `tar --no-xattrs`, sets `ABI_FILE` to the probe and `PATH` to include
`/usr/local`, then installs indexinfo first (so gmake's post-install script
finds it) and the other packages.  It runs the same tclsh file/HTTP proof.

The vkernel console tty drops a multi-kilobyte guest script written in one
go, so the copy of `vkernel_run.py` sends the script one line per write with
a 20 ms pause.  The transcript on dfly is
`~/dports-vkernel-x86_64/logs/dports-x64-tcl2.log` (local copy
`obj/dports-x64-vkernel.log`); `test-x86_64-dports.sh` checks the uname,
ABI, package list, Tcl output and the absence of POST-INSTALL failures:

```sh
sh tools/bootstrap/tests/test-x86_64-dports.sh obj/dports-x64-vkernel.log
```

### riscv64 proof via qemu-riscv64-static (on dfly)

After building the riscv64 crossworld, setup and packages:

```sh
MAKEOBJDIRPREFIX=$PWD/obj sh build.sh -j16 TARGET_ARCH=riscv64 buildcrossworld
MAKEOBJDIRPREFIX=$PWD/obj sh build.sh TARGET_ARCH=riscv64 installcrossworld
DPORTS_ARCH=riscv64 sh tools/bootstrap/dports.sh setup
DPORTS_ARCH=riscv64 sh tools/bootstrap/dports.sh build \
    devel/gmake archivers/zstd ports-mgmt/pkg lang/tcl86 print/indexinfo
DPORTS_ARCH=riscv64 sh tools/bootstrap/dports.sh verify
```

DragonFly's riscv64 userland is exercised in a chroot on the x86_64
vkernel, with binmisc invoking qemu-riscv64-static.  The test uses a copy
of the existing riscv64 world (`world-final.img` from
`/var/tmp/dfly-riscv64.H6pXVqD8`) in `~/dports-vkernel-riscv64/world.img`.
The world disk is attached with vkernel `-r`, not `-R`: writes to the latter
are discarded when the vkernel halts.  The guest registers riscv64 binmisc,
mounts the world read-write, mounts
tmpfs on /tmp and devfs on /dev, copies the packages and the riscv64
sysroot `/bin/sh` ABI probe into the chroot, bootstraps pkg-static by
extracting the pkg package with tar --no-xattrs, and installs indexinfo
first and then tcl86, gmake, zstd and pkg.  It runs the same tclsh
file/HTTP proof with `ABI_FILE` set to the probe (so pkg reports
`dragonfly:6.6:riscv64` rather than the x86_64 host kernel's ABI).

The transcript contains `rcng_ldconfig: Function not implemented` warnings
from pkg's ldconfig trigger inside the emulated chroot, but no
POST-INSTALL failure, and ends in `DPORTS_RISCV64_TCL_OK`.  The transcript
on dfly is `~/dports-vkernel-riscv64/logs/dports-rv64-tcl2.log`, copied
locally to `obj/dports-rv64-vkernel.log`.  A later boot of the same image
(read-only) still reports `tcl86-8.6.18_2` and runs tclsh successfully
(`DPORTS_RISCV64_PERSIST_OK`, log `dports-rv64-persist3.log`).

```sh
sh tools/bootstrap/tests/test-riscv64-dports.sh obj/dports-rv64-vkernel.log
```

