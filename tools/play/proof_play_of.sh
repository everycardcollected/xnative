#!/bin/bash
# proof_play_of.sh OLD NEW: both play_of.sh must read versions 19, 20 and 21 the same (V, S, PACK, CACHE and what they say). Copies nothing: cp, mkdir and rm do nothing here.
cd "$(git -C "$(dirname "$0")" rev-parse --path-format=absolute --git-common-dir)/.." || exit 1; bad=0
cp() { :; }; mkdir() { :; }; rm() { :; }
one() ( . "$1"; unset V S PACK CACHE PLACES; play_of runs/play/play-best-version$2.sh proof; echo "code $?"; echo "V=$V"; echo "S=$S"; echo "PACK=$PACK"; echo "CACHE=$CACHE"; echo "PLACES=$PLACES" )
for v in 19 20 21; do for h in "" 1; do
  export PLAY_HYBRID=$h; [ -n "$h" ] || unset PLAY_HYBRID
  a=$(one "$1" $v); b=$(one "$2" $v)
  if [ "$a" = "$b" ] && [ "${a#*code 0}" != "$a" ]; then echo "version $v, PLAY_HYBRID='$h': the same, $(echo "$a" | wc -c | tr -d ' ') bytes, $(echo "$a" | /usr/bin/grep -E '^(V|PACK|CACHE)=' | tr '\n' ' ')$(echo "$a" | sed -n 's/^S=//p' | tr ' ' '\n' | /usr/bin/grep -c =) switches"
  else echo "version $v, PLAY_HYBRID='$h': DIFFERENT"; /usr/bin/diff <(echo "$a") <(echo "$b"); bad=1; fi
done; done; exit $bad
