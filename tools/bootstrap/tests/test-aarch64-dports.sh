#!/bin/sh
# Validate the serial transcript of tools/bootstrap/dports-qemu.py.
set -eu
log=${1:?usage: test-aarch64-dports.sh SERIAL_LOG}
tmp=$(mktemp)
trap 'rm -f "$tmp"' EXIT
tr -d '\r' < "$log" > "$tmp"
! grep -q 'panic:' "$tmp"
grep -q 'DragonFly 6.5-DEVELOPMENT (ARM64_GENERIC)' "$tmp"
grep -q 'DragonFly .* 6.5-DEVELOPMENT .* arm64$' "$tmp"
grep -qx '0' "$tmp"
grep -q '^/dev/nvme0s1a on / (ufs, local)$' "$tmp"
grep -qx 'GNU Make 4.4.1' "$tmp"
grep -q '^\*\*\* Zstandard CLI (64-bit) v1.6.0' "$tmp"
grep -qx '2\.9\.4' "$tmp"
grep -q '^gmake-4.4.1_1 ' "$tmp"
grep -q '^pkg-2.9.4_1 ' "$tmp"
grep -q '^zstd-1.6.0_1 ' "$tmp"
grep -qx 'gmake-ok-42' "$tmp"
grep -qx 'hello-from-dports' "$tmp"
grep -qx '__DPORTS_DONE__' "$tmp"
for s in uname id mount gmake zstd pkgver pkginfo gmaketest zstdtest; do
	grep -qx "__DPORTS_$s=0" "$tmp"
done
echo 'aarch64 DPorts QEMU proof: ok'
