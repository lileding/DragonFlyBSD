#!/bin/sh
set -eu
src=$(cd "$(dirname "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -f "$tmp/vert.h" "$tmp/frag.h" "$tmp/comp.h"; rmdir "$tmp"' EXIT
for file in triangle.vert triangle.frag sequence.comp; do
    glslc -O -mfmt=c "$src/$file" -o "$tmp/${file##*.}.h"
done
cc -O2 -Wall -Wextra -Werror -I"$tmp" -I/usr/local/include "$src/test.c" \
    -L/usr/local/lib -lvulkan -o "${1:-vk-test}"
