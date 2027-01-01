#!/bin/bash
# watched.sh PROGRAM ARGS...: one replay with its ending watched, for every script that starts one. Output goes on as it comes. Notes in runs/drawtape/watched.txt, once a second state and memory in watched.watch.
# A bad sign (not gone 20 s after its last line, a group over 1 s, a minute later 0.3 GB more in the driver or 0.5 GB more fixed) writes runs/queue/no_replays, so that no other replay starts, and gives exit code 9. WAIT=60: seconds until the last reading (5 is enough between replays of one job).
# While pipelines are prepared (xn_replays.py has the same list) it waits up to 3 minutes, then gives exit code 8 and starts nothing: a replay beside such a job stalled for 228 s on 31 December 2026. A stall like that is a bad sign too.
# It ends nothing by force. Without games beside it: a game's memory would be counted too; then READ=0 leaves the two memory rules out.
here=$(cd "$(dirname "$0")" && pwd); W=${XN_REPO:-$(dirname "$(git -C "$here" rev-parse --path-format=absolute --git-common-dir)")}; for d in drawtape queue lock; do mkdir -p $W/runs/$d; done; O=$W/runs/drawtape/watched.txt; H=$W/runs/drawtape/watched.watch; E=$(mktemp "$W/runs/drawtape/.err.XXXXXX")
say() { echo "$(date +'%F %T') $*" >> $O; sync; }
driver() { zprint 2>/dev/null | awk '/IOGPUFamily.API/{sub("K","",$NF); printf "%.3f", $NF/1048576}'; }
wired() { vm_stat | awk '/page size/{p=$8} /wired down/{sub("\\.","",$4); printf "%.2f", $4*p/2^30}'; }
more() { awk "BEGIN{exit !($1 > $2 + $3)}"; }
bad() { say "BAD: $*"; echo "a replay ended badly ($(date +%H:%M)): $*; see runs/drawtape/watched.txt" > $W/runs/queue/no_replays; echo "BAD ENDING: $*" >&2; rm -f $E; exit 9; }
making() { pgrep -f '^[^ ]*xnative_run --(precompile|compile-stage|stage-keys)|^[^ ]*[Pp]ython[^ ]* .*ahead\.py' >/dev/null; [ $? != 1 ]; }
n=0; while making; do [ $n -ge ${PATIENCE:-180} ] && { say "not started, pipelines are prepared: $*"; echo "replay not started: pipelines are prepared" >&2; rm -f $E; exit 8; }; sleep 5; n=$((n+5)); done
d0=$(driver) w0=$(wired); say "before: driver $d0, fixed $w0: $*"
"$@" 2> >(tee $E >&2) & p=$!
( while kill -0 $p 2>/dev/null; do echo "$(date +%T) $(ps -o state=,rss= -p $p) $(cat $W/runs/lock/replay)" >> $H; sync; sleep 1; done ) &
( while kill -0 $p 2>/dev/null; do echo "$(date +%T) driver $(driver), fixed $(wired)" >> $H; sleep 1; done ) &
n=0; while kill -0 $p 2>/dev/null; do sleep .5; if tail -1 $E | grep -q "^replay ends"; then n=$((n+1)); [ $n -gt 40 ] && bad "the program is not gone 20 s after its last line"; else n=0; fi; done   # a cut starts several in turn
wait $p; rc=$?; grep -E "^\[|groups in|allocations" $E >> $O; slow=$(awk '/the slowest/{for(i=1;i<NF;i++) if($i=="slowest" && $(i+1)>m) m=$(i+1)} END{print m+0}' $E)
stall=$(grep -c "^waiting for GPU memory mappings" $E); [ $stall -gt 1 ] && bad "the unmapping stood still, $stall notes of it"
more $slow 1000 0 && bad "one group took $slow ms"
sleep ${WAIT:-60}; d1=$(driver) w1=$(wired); say "exit $rc, slowest group $slow ms, ${WAIT:-60} s later: driver $d1, fixed $w1"
[ "${READ:-1}" = 0 ] || { more $d1 $d0 0.3 && bad "the driver keeps $d1 GB, before $d0"; more $w1 $w0 0.5 && bad "the Mac keeps $w1 GB fixed, before $w0"; }
rm -f $E; exit $rc
