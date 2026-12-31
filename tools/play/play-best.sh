#!/bin/bash
# play-best.sh: the fastest version for playing, in a window, with sound and controller. Close the game's window to end it.
# The launcher and this script share the version settings and the selected save slot.
# PLAY_FG=1 enables frame generation at startup.
# PLAY_FRESH=1 requires a complete backup before replacing the current saves.
W=$(cd "$(git -C "$(dirname "$0")" rev-parse --path-format=absolute --git-common-dir)/.." && pwd); cd $W || exit 1
N=$W/runs/play/version-25/build; L=${PLAY_LOG:-$W/runs/play/$(date +%m%d-%H%M%S)}
# PLAY_STORY=2: that slot, by its number or its name in the launcher; without it the one chosen there last. PLAY_DRIVE: any other folder with saves
T=$PLAY_DRIVE; FILM=(); if [ -z "$T" ]; then
  if [ -n "$PLAY_KID" ]; then T=$W/runs/play/t_drive   # Kid Mode's own saves, below
  else ST=$($N/xnative_launcher --slot "$PLAY_STORY") || { echo "$ST"; echo "the game was not started"; exit 2; }
    { read -r T; read -r HOW; } <<< "$ST"; [ "$HOW" = fresh ] && [ -z "$PLAY_SKIP_INTRO" ] && FILM=(--env XNATIVE_SKIP_INTRO=0); fi; fi   # the opening film belongs to a new slot
GFX=${PLAY_GFX:-$W/runs/play/graphics.txt}; SMALL=()   # the menu's file; an old one can ask for a smaller picture
[ "$(sed -n 's/^faster_start = //p' "$GFX" 2>/dev/null | tail -1)" = "On, smaller picture" ] && SMALL=(--set render_scale=performance)
K=(); if [ -n "$PLAY_KID" ]; then K=(--set kid_mode=on --set kid_audio=${KID_AUDIO:-bleep}); T=${T}_kid; fi
B=; S=(); if [ ! -d $T ] || [ -n "$PLAY_FRESH" ]; then S=(--set save_dir=$W/data/saves/save_worst_spin_base); fi
FG=off; if [ "${PLAY_FG:-0}" = 1 ]; then FG=on; fi   # PLAY_FG=1: generated in-between pictures. Even when walking, switched off by itself at speed; adds about 26 ms of delay
A=(--run --profile play --version-file ${N%/build}/play.txt "${S[@]}" "${K[@]}" "${SMALL[@]}" "${FILM[@]}" --set frame_gen=$FG --set audio=${PLAY_AUDIO:-on}
  --set hdr=${PLAY_HDR:-off}   # PLAY_HDR=on: the HDR picture; how bright: PLAY_WHITE, 80 to 500, higher is darker
  ${PLAY_HYBRID:+--env XNATIVE_LOOK_S_GRAPHICS=$PLAY_HYBRID}   # only for checks: the game itself starts with its Series S graphics settings; for playing it is the profile "Faster" in the menu
  --env XNATIVE_FIRST_PLAY=${PLAY_FIRST-$W/runs/play/first-play.list}   # what earlier sessions needed at the first moment of play is loaded behind the loading screen; PLAY_FIRST= : off
  --env XNATIVE_MISSED_LIST=${PLAY_MISSED-$W/runs/play/missed.list}   # shaders whose objects were once left out of a picture are loaded ahead; PLAY_MISSED= : off
  --env XNATIVE_GFX_FILE=$GFX   # what was chosen in the menu (View + Menu on the controller, G on the keyboard)
  ${PLAY_CONTROL:+--env XNATIVE_CONTROL=$PLAY_CONTROL}   # only for checks
  --env XNATIVE_STOP_FILE=$L/stop)   # touch it to end the game cleanly from outside
[ -n "$PLAY_PRINT" ] && exec $N/xnative_launcher "${A[@]}" --print -- --temp $T   # only shows what would run
BAD=$($N/xnative_launcher "${A[@]}" --print -- --temp $T 2>&1 > /dev/null) || { echo "$BAD"; echo "the game was not started"; exit 2; }   # a faulty play.txt stops here, with its line, before anything is paused
if [ -n "$PLAY_FRESH" ] && [ -d "$T" ]; then
  mkdir -p runs/play/backups; B=runs/play/backups/${T##*/}-$(date +%Y-%m-%d-%H%M%S); while [ -e "$B" ]; do B=$B+; done
  P=$B-$$.part   # it gets the name of a whole backup only when it is one
  cp -cRp "$T" "$P" && diff -r "$T" "$P" > /dev/null && mv "$P" "$B" && chmod -R a-w "$B" || { echo "no complete backup of $T could be made: the game was not started"; exit 2; }
  echo "your progress so far: $B"
fi
runs/play/precompile.sh pause   # only one program may write the shader cache
[ ! -f "$N/build_shaders.py" ] || python3 -B "$N/build_shaders.py" stop || exit 2   # "Build All Shaders" stops for the game and keeps what it has
mkdir -p $L; echo "log: $L/log.txt"
# every GPU pass timed in 4 of 60 frames, about 0.5 GB an hour; PLAY_REC=0 leaves it out
[ "${PLAY_REC:-1}" = 1 ] && A+=(--env XNATIVE_PASS_TRACE=$L/passes.tsv --env XNATIVE_PASS_TRACE_FRAMES=1:0:4:56)
[ -n "$PLAY_TEST" ] || python3 tools/bench/xn_queue.py pause "the person is playing" > /dev/null   # PLAY_TEST=1: a check inside the queue
# every 10 seconds, for reading the session afterwards: the Mac's load, memory (pages of 16 KB) and heat warnings; ends with the game
( while kill -0 $$ 2>/dev/null; do echo "$(date +%T) $(sysctl -n vm.loadavg) | $(vm_stat | awk -F: '/free|compressor|Pageins|Swapouts/{gsub(/[ .]/,"",$2); printf "%s=%s ", $1, $2}')| $(pmset -g therm | grep -iE 'speed|warning level' | tr '\n' ' ')"; sleep 10; done > $L/mac.txt 2>&1 ) &
OVER=(); [ -n "$B" ] && [ -d "$T/saves" ] && OVER=(/usr/bin/env python3 -B $W/tools/play/start_over.py "$W/runs/play" "$T" "$B" $W/data/saves/save_worst_spin_base --)
exec python3 $W/runs/bin/xn_lock.py bench -- "${OVER[@]}" $N/xnative_launcher "${A[@]}" -- --temp $T --frames-tsv $L/frames.tsv > $L/log.txt 2>&1
