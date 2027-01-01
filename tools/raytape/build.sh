#!/bin/bash
# build.sh OUT: builds the replay
cd "$(dirname "$0")/../.." || exit 1; export DEVELOPER_DIR=/Applications/Xcode-27.1.0.app/Contents/Developer
xcrun clang++ -std=c++20 -O2 -fobjc-arc -Wall -mmacosx-version-min=26.4 -Iinclude tools/raytape/raytape.mm -framework Foundation -framework Metal -framework QuartzCore -o "$1"
