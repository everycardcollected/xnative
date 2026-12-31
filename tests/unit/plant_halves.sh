#!/bin/bash
# plant_halves.sh N DIR: a copy of halves2.c with fault N, for test_halves --neg. Fails if the line it should change is no longer there.
set -e; f=src/gpuc/v2/halves2.c; mkdir -p "$2"
case $1 in
  1) e='s/if (!hQuiet(h, q\[i\])) return 0;/if (0) return 0;/' ;;                         # skipped work that writes for everybody
  2) e='s/hVal(h, fn->args\[phi->arg_off + a\]) != d) return 0;/0) return 0;/' ;;         # skipped work that makes a value for everybody
  3) e='s/if (h->in\[b\] \&\& !hQuiet(h, b)) goto out;/if (0) goto out;/; s/if (!hQuiet(h, q\[i\])) goto out;/if (0) goto out;/' ;;   # a loop that writes for everybody
  4) e='s/F\[phi->dst\] = 0u; ch = 1; break;/break;/; s/      if (ch) break;//' ;;             # a lane that left a loop is taken to stay out
  5) e='s/in->kind != V2_OP_BRANCH) w = "an answer used as a value"/0) w = ""/' ;;        # an answer as a number
  6) e='s/if (i < fn->nval) h.lane/if (0) h.lane/; s/? 0u : 0xffffffffu;/? 0u : 0u;/' ;;  # a lane's own number taken for everybody's
  7) e='s/!(pair\[i\].now != l)//; s/end\[k\] != pair\[i\].now) goto out;/0) goto out;/; s/\&\& hVal(h, fn->args\[d->arg_off + a\]) != l) goto out;/\&\& 0) goto out;/; s/|| (int32_t)d->block != h->head) goto out;/|| 0) goto out;/' ;;   # what is read after the loop is not compared
esac
sed "$e" $f > "$2/halves2.c"; ! cmp -s $f "$2/halves2.c"
