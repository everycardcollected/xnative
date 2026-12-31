#!/bin/bash
# film.sh APP OUT.mov LOG COMMAND...: starts COMMAND (which starts the game) and films the game's window with APP, a built "Gauntlet Recorder.app". LOG: where the labels of the route appear; its folder must be new.
# Only a game that COMMAND itself started is ever filmed. A filmed run gives no numbers: recording takes time from the game.
A=$1 O=$2 L=$3; shift 3; [ -d "$A" ] && [ $# -gt 0 ] || { echo "usage: film.sh APP OUT.mov LOG COMMAND..."; exit 2; }
case "$O$L" in /*) ;; *) echo "full paths, please"; exit 2;; esac
[ -e "$O" ] && { echo "$O is there already"; exit 2; }
S=${O%.mov}.stop; rm -f "$S"; H=$(cd "$(dirname "$0")/.." && pwd)
[ -e "${L%/*}" ] && { echo "${L%/*} is there already: the game to film could not be told from an older one"; rm -f "$S"; exit 2; }
export GAUNTLET_FILMED=1; "$@" & C=$!
game() { python3 -B "$H/usage.py" --find "$L" | head -1; }   # by the run's own new folder, which no other game names; also under Wine, where the game is no child of COMMAND
until G=$(game); [ -n "$G" ]; do kill -0 $C 2>/dev/null || { wait $C; echo "no game was started, exit $?"; exit 1; }; sleep 1; done
open -n -g "$A" --args --pid $G --out "$O" --stop "$S" --log "$L" --max ${MAX:-900} --mbit ${MBIT:-100}
wait $C; r=$?; touch "$S"; for i in $(seq 60); do /usr/bin/grep -qE "^(done|FAILED)" "${O%.mov}.txt" 2>/dev/null && break; sleep 1; done
cp "${L%/*}/info.json" "${O%.mov}.info.json" 2>/dev/null || echo "careful: no details of the filmed run (info.json)"
rm -f "$S"; cat "${O%.mov}.txt"; exit $r
