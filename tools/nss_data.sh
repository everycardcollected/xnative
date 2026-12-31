#!/bin/bash
# Puts what Arm's upscaler (src/exec/exec_nss.h) reads in data/nss: the built kernels and Arm's trained weights with their licence.
# usage: tools/nss_data.sh FOLDER_OF_nss-metal   (a clone of github.com/MaximKotliar/nss-metal)
# The weights are under the Arm AI Model Community License. They and the licence stay together, and neither goes into git.
set -euo pipefail
W="${1:?usage: tools/nss_data.sh FOLDER_OF_nss-metal}/Sources/NSSMetal/Weights"
R="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$R/data/nss"
mkdir -p "$OUT"
TMP="$(mktemp -d "$OUT/tmp.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT
xcrun metal -std=metal3.0 -O3 -mmacosx-version-min=26.4 -c "$R/src/nss/nss.metal" -o "$TMP/nss.air"
xcrun metallib "$TMP/nss.air" -o "$TMP/nss.metallib"
cp "$W"/* "$TMP/"
rm "$TMP/nss.air"
mv -f "$TMP"/* "$OUT/"
ls -l "$OUT"
