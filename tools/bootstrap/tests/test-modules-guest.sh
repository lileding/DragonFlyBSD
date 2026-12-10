#!/bin/sh
# Run only inside VKERNEL64 with the module disk mounted read-only on /mnt.
set -eu
for prog in /usr/bin/passwd /usr/bin/chpass; do
	test "$(stat -f '%u:%g:%p' "$prog")" = 0:0:104555
	ls -lo "$prog" | grep -q schg
done
sysctl -n kern.version | grep -q VKERNEL64
mount | grep -E '^/dev/vkd1 on /mnt .*read-only'
set -- /mnt/*.ko
echo "Modules on disk: $#"
for name in udf autofs libiconv; do
	kldload "/mnt/$name.ko"
	kldstat -n "$name.ko"
	kldunload "$name.ko"
	if kldstat -n "$name.ko" >/dev/null 2>&1; then
		echo "$name is still loaded" >&2
		exit 1
	fi
	echo "Unloaded $name"
done
