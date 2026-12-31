#!/bin/bash
# Puts what the second kind of frame generation (src/exec/exec_anr.h) reads in data/anr, from the maker's own add-on.
# usage: tools/anr_data.sh anr-fg-V.B20-addon.zip   (github.com/apex-compute/ANR, release FG-V.B20)
# No licence was found for it, so nothing of it goes into git or is passed on.
set -euo pipefail
ZIP="$(cd "$(dirname "${1:?usage: tools/anr_data.sh anr-fg-V.B20-addon.zip}")" && pwd)/$(basename "$1")"
R="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$R/data/anr"
[ "$(shasum -a 256 "$ZIP" | cut -d' ' -f1)" = 750885d982b0e58e815004da698999f3b85f20c84a28c33cc15ae54e555f70ae ] || { echo "not the FG-V.B20 add-on"; exit 1; }
mkdir -p "$OUT/build"
[ -d "$OUT/runtime_v20" ] || python3 -B "$R/data/fsr4/tools/anr/prepare.py" --addon "$ZIP" --output "$OUT/runtime_v20"
xcrun metal -std=metal3.0 -O2 -c "$R/data/fsr4/src/anr/anr_helpers.metal" -o "$OUT/build/anr_helpers_ui_v2.air"
xcrun metallib "$OUT/build/anr_helpers_ui_v2.air" -o "$OUT/build/anr_helpers_ui_v2.metallib"
rm "$OUT/build/anr_helpers_ui_v2.air"
ls -l "$OUT" "$OUT/runtime_v20" "$OUT/build"
