#!/bin/bash
# plant_join.sh N DIR: a copy of join.h with fault N, for test_join --neg. Fails if the line it should change is no longer there.
set -e; H=src/gpuc/compile; mkdir -p "$2/compile"; cp $H/join.h "$2/compile/"; sed -i '' 's|"\.\./gpu\.h"|"gpu.h"|; s|"\.\./decode\.h"|"decode.h"|' "$2/compile/join.h"
case $1 in
  1) e='s/joinS2(JOIN_AND, Y, m, A)/joinS2(JOIN_AND, Y, m, m)/' ;;                       # a yes of the others counts for the first set
  2) e='s/joinS2(JOIN_ANDN2, N, m, A)/joinS2(JOIN_AND, N, m, m)/' ;;                     # and the other way round
  3) e='s/c\[e++\] = joinS2(JOIN_ANDN2, N, N, A);/c[e++] = joinS2(JOIN_ANDN2, N, N, N);/' ;;   # the others never go on
  4) e='s/joinS2(JOIN_ANDN2, Y, sM, sS)/joinS2(JOIN_AND, Y, sM, sM)/' ;;                  # lanes the gate turned away come along
  5) e='s/joinS2(JOIN_OR, JOIN_EXEC, JOIN_EXEC, Y)/joinS2(JOIN_AND, JOIN_EXEC, JOIN_EXEC, JOIN_EXEC)/' ;;   # the others are left out
  6) e='s/p.ask\[p.asks++\] = at\[k\];/{}/' ;;                                           # one question for both sets
  7) e='s/if (!gotS || !gotM || gotM >= gotS || sS == sM)/if (0)/' ;;                                                # a mask that is overwritten
  8) e='s/(to >= p.first \&\& to < p.els \&\& !in1)/0/' ;;                               # a way into the first copy
  9) e='s/c\[last + 1u + k\] != 0xbf9f0000u/0/; s/last + 1u + k >= words/0/' ;;          # no look at the room behind the end
  10) e='s/if (p.regs + 6u > 104u)/if (0)/' ;;                                           # registers that aren't there
  11) e='s/p.regs = (sgprs + 1u) \& ~1u;/p.regs = 40u + sgprs * 0u;/' ;;                              # registers the program uses itself
  12) e='s/|| one > two + two \/ 4u || two > one + one \/ 4u//' ;;                       # two stretches that are no copies
  13) e='s/|| d2 != JOIN_EXEC || a2 >= 104u)/)/; s/|| !joinIsS1(c\[to\], JOIN_MOV, \&d2, \&a2) )/)/' ;;   # a question whose body ends otherwise
  *) echo "no fault $1"; exit 1 ;;
esac
sed -i '' "$e" "$2/compile/join.h"
if cmp -s <(sed 's|"\.\./gpu\.h"|"gpu.h"|; s|"\.\./decode\.h"|"decode.h"|' $H/join.h) "$2/compile/join.h"; then echo "fault $1 changes nothing"; exit 1; fi
