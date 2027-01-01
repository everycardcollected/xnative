#!/bin/bash
# plant_join_many.sh N DIR: a copy of join_many.h with fault N, for test_join_many --neg. Fails if the line it should change is no longer there.
set -e; H=src/gpuc/compile; mkdir -p "$2/compile"; f="$2/compile/join_many.h"; sed 's|"\.\./decode\.h"|"decode.h"|' $H/join_many.h > "$f"
case $1 in
  1) e='s/jmPut(\&o, joinS2(JM_OR, ent, ent, JM_EXEC));/jmPut(\&o, joinS1(JM_MOV, ent, JM_EXEC));/' ;;        # only the last copy's lanes are remembered
  2) e='s/jmPut(\&o, joinS2(JM_OR, set, set, tmp));/jmPut(\&o, joinS1(JM_MOV, set, tmp));/' ;;                  # and only their kind
  3) e='s/q->how \& JM_SWAP ? r->second : r->first, JM_EXEC/r->first, JM_EXEC/' ;;                          # one kind for all
  4) e='s/if (q->how \& JM_SWAP) {/if (0) {/' ;;                                                           # the two numbers are not exchanged
  5) e='s/if (q->how \& JM_OFF) jmPut/if (0) jmPut/' ;;                                                    # a second list where there is none
  6) e='s/if (q->how \& JM_OWN) jmPut/if (0) jmPut/' ;;                                                    # another register's word for the second list
  7) e='s/if (q->back) jmPut/if (0) jmPut/' ;;                                                             # the lanes that came to a copy are not kept for the code behind it
  8) e='s/jmPut(\&o, 0xf4000000u.*$//' ;;                                                                  # the table is not loaded again
  9) e='s/jmPut(\&o, joinS1(JM_MOV, r->first, set));//' ;;                                                   # the kept copy never hears of the kinds
  10) e='s/jmPut(\&o, joinS1(JM_MOV, ent, JM_ZERO)); jmPut(\&o, joinS1(JM_MOV, set, JM_ZERO));//' ;;           # masks that begin with anything
  11) e='s/if (p == UINT32_MAX || d < -32768 || d > 32767) {/if (0) {/' ;;                                   # a jump without a place
  12) e='s/|| !len\[q->from\] || !len\[q->to\]//; s/w += len\[w\])/w += len[w] ? len[w] : 1u)/' ;;                                                       # a copy that begins or ends inside an instruction
  13) e='s/q->from < from || //' ;;                                                                        # copies in the wrong order
  *) echo "no fault $1"; exit 1 ;;
esac
sed -i '' "$e" "$f"
if cmp -s <(sed 's|"\.\./decode\.h"|"decode.h"|' $H/join_many.h) "$f"; then echo "fault $1 changes nothing"; exit 1; fi
