#!/bin/bash
# game.sh VERSION TAG: queue job, kind gpu, about 6 min: the picture check's game with the version's own play command, a copy of the user's menu choices and nothing of theirs touched. No pass trace: it changes how passes are encoded.
# TREE=.worktrees/X: that program, if its shader ids are the version's. KEEP=N: also keep the first N small pictures (215 KB each) to try another rule on.
W=$(cd "$(git -C "$(dirname "$0")" rev-parse --path-format=absolute --git-common-dir)/.." && pwd); H=$(cd "$(dirname "$0")" && pwd); cd $W || exit 1; v=$1 t=$2; [ -n "$t" ] || exit 2; [ -e runs/bench/$t ] && { echo "tag $t was used"; exit 2; }
D=$W/runs/research/picture-check/$t; mkdir -p $D/libs || exit 1; P=runs/play/play-best.sh; /usr/bin/grep -q "^N=.*version-$v/build" $P || P=runs/play/play-best-version$v.sh
. runs/research/playable/play_of.sh; play_of $P wmfair || exit 2; [ "$V" = version-$v ] || { echo "$P starts $V"; exit 2; }
G=$D/gfx.txt; cp ${GFXFROM:-$W/runs/research/night27/whole/gfx-play-lite.txt} $G || exit 2
S=$(echo "$S" | sed -E "s#--env XNATIVE_GFX_FILE=[^ ]+#--env XNATIVE_GFX_FILE=$G#"); case "$S" in *"$G"*) ;; *) echo "no menu file in the switches"; exit 2;; esac
PROG=$W/runs/play/$V/build
if [ -n "$TREE" ]; then cmp -s $TREE/build/gpuc_build_id.h $PROG/gpuc_build_id.h && [ -x $TREE/build/xnative_launcher ] || { echo "$TREE is not built or has other shader ids"; exit 2; }; PROG=$W/$TREE/build; fi
strings -a $PROG/xnative_run | /usr/bin/grep -q XNATIVE_FLASH_WATCH || { echo "$PROG has no flash watch"; exit 2; }
[ -n "$SCENE" ] || export XN_SAY="${XN_SAY:-the first night scene flickers on purpose}"   # for the sign over the window: WAIT_CHECK 4 shows its planted faults
SC=${SCENE:-picture-$v}; [ -n "$SCENE" ] || python3 -B $H/scene.py $W/runs/winmac-gap/$SC.txt || exit 2
case "$S ${MORE:-}" in *XNATIVE_HOME_ASYNC=*) ;; *) strings -a $PROG/xnative_run | /usr/bin/grep -q "HOME_ASYNC\] compared" && MORE="$MORE --env XNATIVE_HOME_ASYNC=2";; esac   # not set by the version: compares bytes, waits like the old way
echo "program: $PROG" | tee $D/program.txt; export SCENE_CHECK=$W/runs/research/playable/pair_check.sh MODE=--untimed
EXTRA="$S --env XNATIVE_FLASH_WATCH=6 --env XNATIVE_FLASH_WATCH_DIR=$D/flash --env XNATIVE_DARK_WATCH=80 --env XNATIVE_DARK_WATCH_DIR=$D/dark --env XNATIVE_FLASH_KEEP=${KEEP:-0} --env XNATIVE_WIRES_COUNT=1 --env XNATIVE_SHADER_ALT_DUMP=$D/libs ${MORE:-}" bash runs/research/torture/fly.sh $t $SC $PROG/xnative_launcher > $D/long.txt 2>&1; r=$?
/usr/bin/grep -aE "\[FLASH\]|\[DARK\]|\[WAIT_CHECK\]|\[WIRES\] 3|\[CONTROL\] f3d=[0-9]+ line=[0-9]+ label" runs/bench/$t/log.txt | cut -c1-400 > $D/lines.txt
/usr/bin/grep -aq "label done" runs/bench/$t/log.txt || { echo "did not reach its end, exit $r"; tail -5 $D/long.txt | cut -c1-220; exit 1; }
python3 -B $H/picture_check.py judge $t
