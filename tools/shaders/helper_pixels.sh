#!/bin/bash
# helper_pixels.sh BLOBS PACK: writes include/xn_helper_pixels.h's list again. PACK: pack_number.json of the shader pack in use. BLOBS: folder with every pixel program of the game as <guest hash>.p.bin. Needs build/libxnative_shader.a. About 2 minutes.
cd "$(dirname "$0")/../.." || exit 1; B=$(cd "$1" && pwd) || exit 1; [ -f "$2" ] || exit 1; T=$(mktemp -d); trap 'rm -rf $T' EXIT
clang -O1 -w -Iinclude -Isrc/gpuc -o $T/scan tools/shaders/helper_pixels.c build/libxnative_shader.a -lz -lpthread || exit 1
export XNATIVE_GPUC2=1 XNATIVE_MSC_PS=1 XNATIVE_NATIVE_BIND=1 XNATIVE_HW_RT_COMPILE=0 XNATIVE_HELPER_GAPS=1
for i in 0 1 2 3; do ls "$B"/*.p.bin | awk "NR%4==$i" > $T/l$i; $T/scan $T/l$i > $T/o$i 2>&1 & done; wait
cat $T/o? | python3 -B tools/shaders/helper_pixels.py include/xn_helper_pixels.h include/xn_short_pixels.h "$2"
