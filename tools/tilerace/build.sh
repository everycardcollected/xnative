#!/bin/sh
set -eu
cd "$(dirname "$0")"
D=/Applications/Xcode-27.1.0.app/Contents/Developer
TMPDIR="$PWD" "$D/Toolchains/XcodeDefault.xctoolchain/usr/bin/clang++" -isysroot "$D/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk" \
  -x objective-c -std=gnu17 -mmacosx-version-min=26.0 -O2 -Wall -Wextra -fobjc-arc -nostdlib++ \
  tilerace.m -framework Foundation -framework Metal -o tilerace
