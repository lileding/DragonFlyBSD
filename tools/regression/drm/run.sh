#!/bin/sh
# Build a fresh guest. Never load test modules on the host.
set -eu
testdir=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$testdir/../../.." && pwd)
: "${KERNBUILDDIR:?Set KERNBUILDDIR to the build directory matching the guest kernel}"
boot=${BOOTDIR:-/boot}
jobs=${JOBS:-8}
out=$(mktemp -d /tmp/drm-regression.XXXXXX)
echo "Artifacts in $out"
export KERNBUILDDIR MAKEOBJDIRPREFIX="$out" SYSDIR="$root/sys"
iso=$out/iso
mod=$root/sys/dev/drm/drm
mkdir -p "$out$mod" "$iso/boot/kernel" "$iso/boot/defaults" "$iso/bin" "$iso/sbin" \
    "$iso/dev" "$iso/root" "$iso/etc" "$iso/tmp" "$iso/var/run"
cd "$mod"
make -j"$jobs" depend >"$out/depend.log" 2>&1
make -j"$jobs" all >"$out/build.log" 2>&1
cp "$out$mod/drm.ko" "$out/"
nm -u "$out/drm.ko" | awk '{print $NF}' | sort -u >"$out/needs"
nm -g "$boot/kernel/kernel" | awk 'NF == 3 {print $NF}' | sort -u >"$out/provides"
comm -23 "$out/needs" "$out/provides" >"$out/unresolved"
if [ ! -s "$out/needs" ] || [ -s "$out/unresolved" ]; then
    echo "Kernel symbol check failed" >&2
    cat "$out/unresolved" >&2
    exit 1
fi
cp "$out/drm.ko" "$iso/boot/kernel/"
make -f "$testdir/probes.mk" OUT="$out" TESTDIR="$testdir" probes >"$out/probes.log" 2>&1
nm -g "$out/drm.ko" | awk 'NF == 3 {print $NF}' | sort -u >"$out/drm-provides"
nm -g "$boot/kernel/agp.ko" | awk 'NF == 3 {print $NF}' | sort -u >"$out/agp-provides"
cp "$boot/kernel/agp.ko" "$iso/boot/kernel/"
sort -u "$out/provides" "$out/drm-provides" >"$out/nvgpu-provides"
sort -u "$out/nvgpu-provides" "$out/agp-provides" >"$out/i915-provides"
for driver in nvgpu i915; do
    mod=$root/sys/dev/drm/$driver
    mkdir -p "$out$mod"
    cd "$mod"
    make -j"$jobs" depend >"$out/$driver-depend.log" 2>&1
    make -j"$jobs" all >"$out/$driver-build.log" 2>&1
    cp "$out$mod/$driver.ko" "$out/"
    nm -u "$out/$driver.ko" | awk 'NF == 2 {print $NF}' | sort -u >"$out/$driver-needs"
    comm -23 "$out/$driver-needs" "$out/$driver-provides" >"$out/$driver-unresolved"
    if [ ! -s "$out/$driver-needs" ] || [ -s "$out/$driver-unresolved" ]; then
        echo "$driver symbol check failed" >&2
        cat "$out/$driver-unresolved" >&2
        exit 1
    fi
    cp "$out/$driver.ko" "$iso/boot/kernel/"
done
cd "$testdir"
cc -static -O2 -I/usr/local/include/libdrm -o "$iso/bin/kmstest" kms.c
cc -static -O2 -o "$iso/bin/vmtest" vmtest.c
cc -static -O2 -DDEBUGSHELL -DSECURE -DLOGIN_CAP -DCOMPAT_SYSV_INIT \
    -o "$iso/sbin/init" "$root/sbin/init/init.c" -lutil -lcrypt
mkdir -p "$iso/usr/lib/firmware/drm-test"
printf 'DRM\000firmware\377' >"$iso/usr/lib/firmware/drm-test/test.bin"
cp rc "$iso/etc/"
cp loader.conf "$boot/cdboot" "$boot/loader" "$boot/dloader.rc" "$iso/boot/"
cp "$boot/defaults/"* "$iso/boot/defaults/"
for f in kernel acpi.ko ahci.ko xhci.ko ehci.ko; do
    cp "$boot/kernel/$f" "$iso/boot/kernel/"
done
for f in sh uname kldload kldstat sleep halt; do
    cp "/rescue/$f" "$iso/bin/"
done
cd "$iso"
makefs -t cd9660 -o rockridge -o label=DRMTEST -o 'bootimage=i386;boot/cdboot' \
    -o no-emul-boot "$out/drm.iso" . >"$out/iso.log" 2>&1
cd "$out"
timeout 120 qemu-system-x86_64 -accel tcg -cpu max -m 1024 -smp 2 -nic none -device edu,dma_mask=0xffffffff \
    -boot d -cdrom drm.iso -display none -serial file:serial.log -monitor none \
    -no-reboot >qemu.log 2>&1
sh "$testdir/check.sh" serial.log
