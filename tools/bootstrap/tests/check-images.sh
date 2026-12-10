#!/bin/sh
# Check all four images without touching the staging trees.
set -eu
make=$1
out=$2
tests=tools/bootstrap/tests
sh "$tests/test-modules.sh" "$make" "$out"
sh "$tests/test-raw-image.sh" "$out"
sh "$tests/test-pc-image.sh" "$make" "$out"
sh "$tests/test-uefi-image.sh" "$make" "$out"
