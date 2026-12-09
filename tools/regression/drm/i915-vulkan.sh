#!/bin/sh
# Run manually on the X1. No display server or modeset required.
set -eu
umask 077
seconds=${1:-60}
case "$seconds" in
    *[!0-9]*|0?*|????*) echo "Expected 0..600 seconds" >&2; exit 2 ;;
esac
if [ "$#" -gt 1 ] || [ "$seconds" -gt 600 ]; then
    echo "Usage: sh /root/i915-vulkan.sh [0..600]" >&2
    exit 2
fi
test "$(id -u)" = 0 || { echo "Run as root"; exit 1; }
base=/root/i915-test
out=$(mktemp -d /var/tmp/i915-vulkan.XXXXXXXX)
echo "Logs: $out"
echo "Offscreen draw, compute and ${seconds}s stress. The console stays active."
touch "$out/before" "$out/dmesg" "$out/vulkan" "$out/status"
trap 'dmesg > "$out/dmesg"; fsync "$out/dmesg" "$out/status" "$out/vulkan" "$out" /var/tmp; sync' EXIT
echo "Preparing, seconds=$seconds" > "$out/status"
fsync "$out"/* "$out" /var/tmp
kenv drm.debug=0 > "$out/settings"
kenv i915.console_trace=0 >> "$out/settings"
for m in drm i915; do
    if ! kldstat -n "$m.ko" >/dev/null 2>&1; then
        kldload "/boot/kernel/$m.ko"
    fi
done
sleep 2
ls -l /dev/dri > "$out/nodes"
test -c /dev/dri/renderD128 || { echo "Missing renderD128"; exit 1; }
df -k /tmp "$out" > "$out/filesystems"
dmesg > "$out/before"
echo "Vulkan started" >> "$out/status"
fsync "$out"/* "$out"
# Keep ANV's sparse state tables off tmpfs and use only the bundled Intel ICD.
rc=0
XDG_RUNTIME_DIR="$out" LD_LIBRARY_PATH="$base/lib" MESA_SHADER_CACHE_DISABLE=true \
    VK_DRIVER_FILES="$base/intel.json" VK_ICD_FILENAMES="$base/intel.json" \
    timeout -k 5 "$((seconds + 60))" "$base/vk-test" intel "$seconds" \
    > "$out/vulkan" 2>&1 || rc=$?
echo "Vulkan exit=$rc" >> "$out/status"
fsync "$out/vulkan" "$out/status"
cat "$out/vulkan" "$out/status"
exit "$rc"
