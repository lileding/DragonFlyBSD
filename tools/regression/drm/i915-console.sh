#!/bin/sh
# Manual DragonFly hardware test. Keep collecting even if kldload blocks.
set -eu
umask 077
if [ "$(id -u)" != 0 ] || kldstat -n i915.ko >/dev/null 2>&1 ||
    kldstat -n drm.ko >/dev/null 2>&1; then
    echo "Run as root on a fresh boot before loading drm or i915." >&2
    exit 1
fi
out=$(mktemp -d /var/tmp/i915-console.XXXXXXXX)
echo "Saving logs under $out. Allow at least 45 seconds for capture."
uname -a > "$out/system"
pciconf -lv > "$out/pci"
dmesg > "$out/before"
# Keep the first retry quiet. Verbose console output changes probe timing.
kenv drm.debug="${1:-0}" > "$out/debug"
kenv i915.console_trace="${2:-0}" >> "$out/debug"
kldload /boot/kernel/drm.ko
echo "drm loaded" > "$out/status"
delays="1 2 4 8 15"
touch "$out/load"
for delay in $delays; do
    touch "$out/dmesg.$delay" "$out/ps.$delay"
done
fsync "$out"/* "$out" /var/tmp
sync
(
    rc=0
    kldload /boot/kernel/i915.ko || rc=$?
    echo "i915 exit=$rc" >> "$out/status"
    fsync "$out/status" "$out/load"
) > "$out/load" 2>&1 &
for delay in $delays; do
    sleep "$delay"
    date >> "$out/status"
    fsync "$out/status"
    # A blocked sysctl in one collector must not stall the other or shutdown.
    (dmesg > "$out/dmesg.$delay" && fsync "$out/dmesg.$delay") &
    (ps -ax -o pid,stat,wchan,comm > "$out/ps.$delay" && fsync "$out/ps.$delay") &
done
sleep 3
echo "capture window ended" >> "$out/status"
fsync "$out/status"
sync
echo "Capture complete. Logs in $out"
