#!/bin/sh
# Validate the serial transcript of the x86_64 vkernel DPorts proof.
set -eu
log=${1:?usage: test-x86_64-dports.sh SERIAL_LOG}
tmp=$(mktemp)
trap 'rm -f "$tmp"' EXIT
tr -d '\r' < "$log" > "$tmp"
! grep -q 'panic:' "$tmp"
grep -Eq 'DragonFly.* x86_64$' "$tmp"
grep -qx 'VK_MOUNTS_OK' "$tmp"
grep -qx 'ABI = "dragonfly:6.6:x86:64";' "$tmp"
grep -q '^gmake-4.4.1_1 ' "$tmp"
grep -q '^indexinfo-0.3.1_1 ' "$tmp"
grep -q '^pkg-2.9.4_1 ' "$tmp"
grep -q '^tcl86-8.6.18_2 ' "$tmp"
grep -q '^zstd-1.6.0_1 ' "$tmp"
grep -qx 'tcl-version=8.6.18' "$tmp"
grep -qx 'tcl-ok-42' "$tmp"
grep -qx 'tcl-file=hello-from-tcl' "$tmp"
grep -qx 'tcl-http=2.9.9' "$tmp"
grep -qx 'tcl-library=/usr/local/lib/tcl8.6' "$tmp"
grep -qx 'DPORTS_X86_TCL_OK' "$tmp"
! grep -q 'POST-INSTALL script failed' "$tmp"
! grep -q 'Failed to install the following' "$tmp"
! grep -q 'DPORTS_X64_VKERNEL_FAILED' "$tmp"
echo 'x86_64 DPorts vkernel proof: ok'
