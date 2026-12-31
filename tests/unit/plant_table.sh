#!/bin/bash
# plant_table.sh N DIR: dxil_table.h with fault N for test_dxil_table.c. Fails if the line it should change is no longer there
set -e; F=src/gpuc/backend/dxil_table.h; mkdir -p "$2/backend"
case $1 in
  1) e='s/const DxRange r = dxRange(fn, v);/DxRange r = dxRange(fn, v); if (r.hi < 64u) r.hi = 31u;/' ;;   # numbers up to 63 taken for up to 31
  2) e='s/(c != 0u) == (br->aux0 != 0u)/(c != 0u) != (br->aux0 != 0u)/' ;;                                # the other side of a branch
  3) e='s/ == from) ok = dxTableVal/ == head) ok = dxTableVal/' ;;                                       # what the join takes when nobody goes through the stretch
  4) e='s/a\[p ? 1 : 0\]/a[p ? 0 : 1]/' ;;                                                                 # the two sides of v_cndmask
  5) e='s/a\[p ? 1 : 2\]/a[p ? 2 : 1]/' ;;                                                                 # a write under a mask: new and old
  6) e='s/n <= hi \&\& x/n < hi \&\& x/' ;;                                                                # the last number is not worked out
  7) e='s/if (from != live || /if ((from != live \&\& !live) || /' ;;                                                                   # somebody jumps into the middle
  8) e='s/\&\& !t->in\[jb->preds\[k\]\]) return 0;/\&\& !t->in[jb->preds[k]]) break;/' ;;                  # somebody else comes to the join
  9) e='s/if (in->flags \& V2_F_SIDE_FX) return 0;//; s/        default: return 0;/        default: break;/' ;;   # a write in between
  10) e='s/type == .i. ? (int64_t)(int32_t)a : (int64_t)a/(int64_t)a/; s/type == .i. ? (int64_t)(int32_t)b : (int64_t)b/(int64_t)b/' ;;   # -1 is not the largest number
  11) e='s/case V2_CMP_LE: return l <= r;/case V2_CMP_LE: return l < r;/' ;;
  12) e='s/part\[k\].mask |= 1u << b;/part[k].mask = 1u << b;/' ;;                                         # two bits that are always alike
  13) e='s/|| (\*always >> b \& 1u)) continue;/) continue;/; s/\*always \&= row\[x\]/*always |= row[x]/' ;;
  14) e='s/case V2_OP_WQM: ok = dxTableVal(t, a\[0\], depth + 1u, \&p) \&\& p; r = 1u;/case V2_OP_WQM: ok = 1; r = 0u;/' ;;
  15) e='s/side = (come \& can\[j\]\[2\]) != 0u;/side = (come \& can[j][2]) == 0u;/' ;;                         # past the join the wrong way
  16) e='s/ || ((come \& can\[j\]\[1\]) \&\& (come \& can\[j\]\[2\]))//' ;;                         # a way with both answers
  17) e='s/if (fn->phi_blks\[d.arg_off + c\] == q) return/if (c == 0u || fn->phi_blks[d.arg_off + c] == q) return/' ;;                # another way's value
  18) e='s/if ((arg\[c\] = dxTableCarry(t, j, k, fn->args\[d.arg_off + c\], made, extra, n)) == V2_VAL_NONE) return V2_VAL_NONE;/arg[c] = fn->args[d.arg_off + c];/' ;;   # worked out at the end of a way from the join's own values
  19) e='s/else alike \&= v\[k\] == one;//' ;;                                                           # two ways, one value
  20) e='s/if ((in->flags \& V2_F_SIDE_FX) || in->dst >= fn->nval || t->keep\[in->id\]) return 0;//; s/      default: return 0;/      default: break;/' ;;   # a write at the join is lost
  *) exit 1 ;;
esac
sed "$e" $F > "$2/backend/dxil_table.h"; ! cmp -s $F "$2/backend/dxil_table.h"
