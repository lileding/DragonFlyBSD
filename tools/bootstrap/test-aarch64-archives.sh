#!/bin/sh
# Check the target binaries produced by a static world build.
set -eu
exec sh "$(dirname "$0")/test-aarch64-static.sh" "$1" "$2" \
    usr.bin/xz/xz usr.bin/xzdec/xzdec usr.bin/lzmainfo/lzmainfo \
    usr.bin/tar/bsdtar usr.bin/cpio/bsdcpio usr.bin/bsdcat/bsdcat \
    usr.bin/unzip/bsdunzip usr.bin/file/file usr.bin/zstd/zstd
