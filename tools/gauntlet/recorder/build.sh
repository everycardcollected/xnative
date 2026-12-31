#!/bin/bash
# build.sh FOLDER: builds "Gauntlet Recorder.app" there. macOS ties its permission to this very build: a new build has to be allowed again, so an existing one is left alone.
set -e; H=$(cd "$(dirname "$0")" && pwd); A="${1:?folder}/Gauntlet Recorder.app"; [ -e "$A" ] && { echo "$A is there already"; exit 2; }
mkdir -p "$A/Contents/MacOS"
swiftc -O -swift-version 5 "$H/recorder.swift" -o "$A/Contents/MacOS/recorder"
cat > "$A/Contents/Info.plist" <<'P'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict><key>CFBundleIdentifier</key><string>local.gauntlet.recorder</string><key>CFBundleName</key><string>Gauntlet Recorder</string>
<key>CFBundleExecutable</key><string>recorder</string><key>CFBundlePackageType</key><string>APPL</string><key>CFBundleVersion</key><string>1</string><key>LSUIElement</key><true/><key>LSMinimumSystemVersion</key><string>14.2</string></dict></plist>
P
codesign -s - -f "$A" 2>&1; echo "$A"
