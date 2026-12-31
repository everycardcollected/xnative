#!/bin/bash
# plant_nest.sh N OUT: src/gpuc/v2/nest.h with fault N (0: none) for test_nest.c. Fails if the line it should change is no longer there
set -e; F=src/gpuc/v2/nest.h
case $1 in
  0) cp $F "$2"; exit 0 ;;
  1) e='s/const int guard = x->skips > before;/const int guard = 0;/' ;;                 # nothing is passed over
  2) e='s/const int guard = x->skips > before;/const int guard = x->skips > before + 1;/' ;;   # one jump over a block goes unseen
  3) e='s/i + 1 < nm ? ms\[i + 1\] : next, depth/next, depth/' ;;                         # falls through to the wrong block
  4) e='s/const int32_t first = nm ? ms\[0\] : next;/const int32_t first = next;/' ;;
  5) e='s/== %uu) {\\n_dg%d = 0xfffffffeu;/== %uu) {\\n_dg%d = 0xffffffffu;/' ;;             # the mark is not taken back
  6) e='s/t->aux0 ? "!" : ""/""/' ;;                                                       # the branch the wrong way round
  7) e='s/to == x->end ? 0xffffffffu : (uint32_t)to/0xffffffffu/' ;;                       # a jump forward leaves the piece
  8) e='s/else if (to == x->lexit) textAdd(e->out, "break/else if (to == x->lexit) textAdd(e->out, "continue/' ;;
esac
sed "$e" $F > "$2"; ! cmp -s $F "$2"
