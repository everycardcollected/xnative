# play_of.sh, sourced: play_of SCRIPT NAME: reads program, pack, cache and switches from a play script and clones its cache to caches/NAME-VERSION. Sets V S PACK CACHE PLACES
play_of() {
  local P=$1 C K x; [ -f "$P" ] || { echo "no play script $P"; return 2; }
  V=$(sed -nE 's#^N=\$W/runs/play/(version-[0-9]+)/build.*#\1#p' $P)
  # everything the script really passes (its own print, which starts nothing), whether it stands in the script or in the version's play.txt
  local O X; O=$(PLAY_PRINT=1 PLAY_HYBRID=${PLAY_HYBRID:-0} bash $P 2>&1) || { echo "$P can't be printed: $O"; return 2; }
  C=$(echo "$O" | sed -nE "s#^setting: cache_dir=$PWD/caches/([^/ ]+) \\[.*#\\1#p"); K=$(echo "$O" | sed -nE "s#^setting: shader_pack=$PWD/data/shader-packs/([^/ ]+) \\(.*#\\1#p")
  [ -n "$K" ] || ! echo "$O" | /usr/bin/grep -q '^setting: shader_pack=-* *(none' || K=none   # a version without a pack
  [ -n "$V" ] && [ -n "$C" ] && [ -n "$K" ] && [ -x runs/play/$V/build/xnative_launcher ] && [ -d caches/$C ] || { echo "can't read $P: version '$V' cache '$C' pack '$K'"; return 2; }
  for x in "" -number -own; do [ -d caches/$C$x ] || continue; [ -d caches/$2-$V$x ] || cp -c -R caches/$C$x caches/$2-$V$x || return 1; done
  # left out below: what the test script sets to the same values, and files of the user's session
  X=$(echo "$O" | sed -nE 's/^env: (XNATIVE_[A-Z_0-9]+=[^ ]*)$/\1/p'); [ -n "$X" ] || { echo "$P prints no switches"; return 2; }
  S=$(echo "$X" | /usr/bin/grep -vE "^XNATIVE_(HDR|RT_PLACES|SKIP_UNREADY|MATCH_WINMAC|SKIP_INTRO|CONSOLE_MODE|STOP_FILE|PASS_TRACE|SHOWN_TSV|GFX_FILE|FIRST_PLAY|MISSED_LIST)" | sed 's/^/--env /' | tr '\n' ' ')
  # the menu's choices: a file of its own that does not exist yet, so the game starts as for a new player (Automatic) and the user's file is neither read nor written
  if echo "$X" | /usr/bin/grep -q "^XNATIVE_GFX_FILE="; then G=$PWD/runs/research/playable/yard/gfx-$2-$V.txt; mkdir -p ${G%/*}; rm -f "$G"; S="$S--env XNATIVE_GFX_FILE=$G "; fi
  # the first moment's list: a copy, because every session adds to its list and the user's must hold only their own play
  local L; L=$(echo "$X" | sed -n 's/^XNATIVE_FIRST_PLAY=//p'); if [ -f "$L" ]; then G=$PWD/runs/research/playable/yard/first-$2-$V.list; mkdir -p ${G%/*}; cp "$L" "$G"; S="$S--env XNATIVE_FIRST_PLAY=$G "; fi
  L=$(echo "$X" | sed -n 's/^XNATIVE_MISSED_LIST=//p'); if [ -n "$L" ]; then G=$PWD/runs/research/playable/yard/missed-$2-$V.list; mkdir -p ${G%/*}; if [ -f "$L" ]; then cp "$L" "$G"; else : > "$G"; fi; S="$S--env XNATIVE_MISSED_LIST=$G "; fi
  export PACK=$K CACHE=$2-$V PLACES=1; echo "program $V ($(cat runs/play/$V/COMMIT)), pack $K, cache $CACHE from $C; switches: $S"
}
