#!/bin/bash
# play-here.sh <build folder> <settings file>: what the launcher's Play button does on this Mac. It starts the same game as the window alone would (`--run --play`),
# but first stops the shader build and the test queue, waits for the machine, and keeps the log, as play-best.sh does.
W=$(cd "$(git -C "$(dirname "$0")" rev-parse --path-format=absolute --git-common-dir)/.." && pwd); cd $W || exit 1
L=$W/runs/play/$(date +%m%d-%H%M%S); A=(--run --play --settings "$2")
"$1/xnative_launcher" "${A[@]}" --print > /dev/null || { echo "the game was not started"; exit 2; }
runs/play/precompile.sh pause   # only one program may write the shader cache
[ ! -f "$1/build_shaders.py" ] || python3 -B "$1/build_shaders.py" stop || exit 2   # "Build All Shaders" stops for the game and keeps what it has
mkdir -p "$L"; echo "log: $L/log.txt"
python3 tools/bench/xn_queue.py pause "the person is playing" > /dev/null
exec python3 $W/runs/bin/xn_lock.py bench -- "$1/xnative_launcher" "${A[@]}" > "$L/log.txt" 2>&1
