#!/bin/sh
# Manual test on the X1. Keep the console available after the test.
set -eu
umask 077
test "$(id -u)" = 0 || { echo "Run as root"; exit 1; }
base=/root/i915-test
out=$(mktemp -d /var/tmp/i915-render.XXXXXXXX)
echo "Logs: $out"
trap 'dmesg > "$out/dmesg"; fsync "$out/dmesg" "$out" /var/tmp; sync' EXIT
touch "$out"/gles "$out"/context "$out"/status "$out"/vulkan "$out"/filesystems "$out"/dmesg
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
cat "$out/nodes"
set -- /dev/dri/renderD*
test -c "$1" || { echo "No DRM render node"; exit 1; }
export LD_LIBRARY_PATH="$base/lib"
export __EGL_VENDOR_LIBRARY_FILENAMES="$base/mesa.json"
export LIBGL_DRIVERS_PATH="$base/lib" GBM_BACKENDS_PATH="$base/lib"
export VK_DRIVER_FILES="$base/intel.json" VK_ICD_FILENAMES="$base/intel.json"
export MESA_SHADER_CACHE_DISABLE=true
unset LIBGL_ALWAYS_SOFTWARE MESA_LOADER_DRIVER_OVERRIDE
dmesg > "$out/before"
sync
gl=0
timeout -k 5 30 "$base/triangle" "$1" > "$out/gles" 2>&1 || gl=$?
cat "$out/gles"
echo "GLES exit=$gl" > "$out/status"
fsync "$out/gles" "$out/status"
ctx=0
timeout -k 5 30 "$base/context" "$1" > "$out/context" 2>&1 || ctx=$?
cat "$out/context"
echo "Context exit=$ctx" >> "$out/status"
fsync "$out/context" "$out/status"
# DragonFly tmpfs charges each ANV state table its full 1 GiB length.
# The private log directory is on UFS, which supports sparse files.
df -k /tmp "$out" > "$out/filesystems"
fsync "$out/filesystems"
vk=0
XDG_RUNTIME_DIR="$out" timeout -k 5 30 "$base/vulkaninfo" --summary > "$out/vulkan" 2>&1 || vk=$?
fsync "$out/vulkan"
grep -E 'deviceName|deviceID|driverName|ERROR' "$out/vulkan" || :
echo "Vulkan enumeration exit=$vk" >> "$out/status"
fsync "$out/status" "$out"
cat "$out/status"
test "$gl" = 0 && test "$ctx" = 0 && test "$vk" = 0 && grep -qi 'deviceName.*Intel' "$out/vulkan"
