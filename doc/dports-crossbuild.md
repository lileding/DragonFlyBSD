# aarch64 DPorts cross-build from macOS

This is the macOS arm64 implementation for building DPorts on top of the
crossbuild work: compose DPorts from DeltaPorts, cross-compile a small set of
ports for DragonFly/aarch64, then boot the upstream arm64 kernel in QEMU and
run the resulting binaries.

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

## 1. aarch64 crossworld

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
are unrelated to the cross build; all three ports built below have 0 compose
errors.  The JSON report is `.dports/compose.json` (summary: errors 70,
applied_ops 6921, total_ops 7644, port_total 31475).

## 3. Cross-build environment for ports

`sh tools/bootstrap/dports.sh setup` writes the aarch64 toolchain file and
host helpers, then `dports.sh build ORIGIN...` runs the normal ports
`extract build stage package` targets:

- `$WORK/localbase/share/toolchains/aarch64.mk` sets XCC/XCXX/XCPP and
  CROSS_BINUTILS_PREFIX; bsd.port.mk's existing CROSS_TOOLCHAIN support sets
  `CC=... --sysroot=$SYSROOT` and the target binutils.
- `$OBJ/hosttools/bin/uname` answers DragonFly/aarch64 for configure and make
  (otherwise configure detects Darwin and adds `-install_name` etc).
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
  `setup` compiles a tiny aarch64 ELF at `$SYSROOT/bin/sh` when it is
  missing: bsd.port.mk sets `PKG_ENV ABI_FILE=${CROSS_SYSROOT}/bin/sh` for
  CROSS_TOOLCHAIN, but installcrossworld installs libraries and headers only.
  pkg reads the probe to identify the ABI; it is never executed on the host.
- `OPTIONS_UNSET='NLS DOCS EXAMPLES LZ4'` avoids host-only documentation/NLS
  tools and liblz4; `PKG_DEPENDS=` disables the implicit dependency on
  ports-mgmt/pkg (there is no pkg in a macOS host prefix).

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

Results (`sh tools/bootstrap/dports.sh verify`):

| package | origin | ABI |
| --- | --- | --- |
| gmake-4.4.1_1 | devel/gmake | dragonfly:6.6:aarch64 |
| zstd-1.6.0_1 | archivers/zstd | dragonfly:6.6:aarch64 |
| pkg-2.9.4_1 | ports-mgmt/pkg | dragonfly:6.6:aarch64 |

The packages are `obj/dports-packages/All/*.pkg` with SHA256 in
`obj/dports-packages/SHA256`.  `obj/dports-root` is the private installed
root (three packages registered in its pkg database).

## 4. Kernel, image and QEMU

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

`dports.sh image`: pkg-adds the three packages into `uefi/root` (with the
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
zstd-1.6.0_1                   Fast real-time compression algorithm
gmake-ok-42
hello-from-dports
```

`sh tools/bootstrap/tests/test-aarch64-dports.sh obj/dports-qemu.log` passes
and rejects any `panic:`.  The other arm64 image tests remain in
`tools/bootstrap/tests/test-arm64-*.sh`; the serial log also contains the
normal `Mounting root from ufs:nvme0s1a` and root login/`id -u` = 0 evidence.

