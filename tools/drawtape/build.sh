#!/bin/bash
# build.sh OUT, with OUT relative to the caller.
set -eu
D=/Applications/Xcode-27.1.0.app/Contents/Developer
here=$(cd "$(dirname "$0")" && pwd)
export TMPDIR="$here"
"$D/Toolchains/XcodeDefault.xctoolchain/usr/bin/clang++" -isysroot "$D/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk" \
  -std=c++20 -O2 -fobjc-arc -Wall -mmacosx-version-min=26.4 -I"$here/../../include" "$here/drawtape.mm" \
  -framework Foundation -framework Metal -framework QuartzCore -o "${1:?give the output path}"
