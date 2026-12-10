#!/bin/sh
# Run as root in a disposable QEMU guest booted from bios.img.
set -eu
for prog in /usr/bin/passwd /usr/bin/chpass; do
	test "$(stat -f '%u:%g:%p' "$prog")" = 0:0:104555
	ls -lo "$prog" | grep -q schg
done
sysctl -n kern.version | grep X86_64_GENERIC
mount | grep '^/dev/ad0s1a on / (ufs'
set -- /boot/kernel/*.ko
echo "Installed modules: $#"
for name in udf autofs libiconv; do
    kldload "/boot/kernel/$name.ko"
    kldstat -n "$name.ko"
    kldunload "$name.ko"
    if kldstat -n "$name.ko" >/dev/null 2>&1; then
        exit 1
    fi
    echo "Unloaded $name"
done
cc --version | head -1
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cat >"$tmp/check.c" <<'EOF'
#include <stdio.h>
#if !defined(__DragonFly__) || !defined(__x86_64__) || __GNUC__ != 12
#error Unexpected compiler
#endif
int main(void) { puts("DragonFly GCC 12 OK"); return 0; }
EOF
cc "$tmp/check.c" -o "$tmp/check"
"$tmp/check"
gzip -t /boot/kernel/initrd.img.gz
