#!/bin/bash
# open-launcher.sh [version folder]: opens the launcher window of a version; its Play button starts the game through play-here.sh.
W=$(cd "$(git -C "$(dirname "$0")" rev-parse --path-format=absolute --git-common-dir)/.." && pwd); V=${1:-$W/runs/play/version-22}
[ -x "$V/build/xnative_launcher" ] || { echo "no launcher in $V/build"; exit 2; }
XN_PLAY_WITH=$(cd "$(dirname "$0")" && pwd)/play-here.sh exec "$V/build/xnative_launcher"
