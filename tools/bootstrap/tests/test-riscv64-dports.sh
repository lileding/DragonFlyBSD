#!/bin/sh
# Validate the serial transcript of the riscv64 vkernel/chroot DPorts proof.
set -eu
log=${1:?usage: test-riscv64-dports.sh SERIAL_LOG}
tmp=$(mktemp)
trap 'rm -f "$tmp"' EXIT
tr -d '\r' < "$log" > "$tmp"
! grep -q 'panic:' "$tmp"
grep -qx 'RV_MOUNTS_OK' "$tmp"
grep -qx 'BINFMT_REGISTERED' "$tmp"
grep -qx 'RISCV64_DYNAMIC_SH_OK' "$tmp"
grep -qx 'riscv64-pc-dragonflybsd' "$tmp"
grep -qx 'BOOTSTRAPPING_PKG' "$tmp"
grep -qx 'ABI = "dragonfly:6.6:riscv64";' "$tmp"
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
grep -qx 'DPORTS_RISCV64_TCL_OK' "$tmp"
! grep -q 'POST-INSTALL script failed' "$tmp"
! grep -q 'Failed to install the following' "$tmp"
! grep -q 'DPORTS_RISCV64_VKERNEL_FAILED' "$tmp"
echo 'riscv64 DPorts vkernel proof: ok'
