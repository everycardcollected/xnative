#!/bin/bash
# plant_alone.sh N DIR: copies of dxil_alone.h and dxil_range.h with fault N, for test_dxil_alone --neg. Fails if the line it should change is no longer there.
set -e; H=src/gpuc/backend; mkdir -p "$2/backend"; cp $H/dxil_alone.h $H/dxil_range.h "$2/backend/"
case $1 in
  1) f=dxil_alone.h; e='s/return aloneNo(a, "write for others", b);/continue;/' ;;                      # a write for everybody inside an if
  2) f=dxil_alone.h; e='s/return aloneNo(a, "value for others", phi->dst);/continue;/' ;;               # a value for everybody
  3) f=dxil_alone.h; e='s/ok = aloneNo(&a, only ? "first lane" : "first lane, others look", i); break;/break;/' ;;
  4) f=dxil_alone.h; e='s/return aloneNo(a, "value used after the loop", e);/continue;/' ;;
  5) f=dxil_alone.h; e='s/ok = aloneNo(&a, "any as a number", i);/{}/' ;;
  6) f=dxil_range.h; e='s/i < in->nargs; i++) a = dxRangeJoin/i < in->nargs \&\& a.hi != UINT32_MAX; i++) a = dxRangeJoin/' ;;   # the fault this test found: a join looked at from one side only
  7) f=dxil_range.h; e='s/return (uint64_t)a.hi + b.hi > UINT32_MAX ? kAnyRange : /return /' ;;          # a sum that wraps
  8) f=dxil_alone.h; e='s/keep\[ask->id\] = level;/keep[ask->id] = level == 2u ? 0u : level;/; s/!a->four \&\& in->kind == V2_OP_DPP/0/' ;;   # the question about a neighbour read stays with the lane
  9) f=dxil_alone.h; e='s/ || f == a->from || (f < a->nb \&\& a->way\[f\]);/ || f == a->from;/' ;;       # a join in a shared tail: the arms from the if itself are left out
  10) f=dxil_alone.h; e='s/if (x == BDD_NONE || !bddDisjoint(\&fn->bdd, d, x)) return 0;/if (x == BDD_NONE) return 0;/' ;;   # who reads a value: a write counts as nobody
  11) f=dxil_alone.h; e='s/if (av\[1\] == v \&\& !aloneUnread(a, u->dst, bddAnd(/if (av[1] == v \&\& !aloneUnread(a, u->dst, bddAndNot(/' ;;   # the wrong side of a choice
  12) f=dxil_alone.h; e='s/return aloneEqualBdd(a, c, V2_VAL_NONE, BDD_TRUE) == 1;/return 1;/' ;;       # a question with two sides that is not the same in every lane
  13) f=dxil_alone.h; e='s/return who \&\& (!a->keep || !a->keep\[who->id\]);/return who != NULL;/' ;;   # a question that still goes to the group, taken for the lane's own answer
  14) f=dxil_alone.h; e='s/if (!bddImplies(\&fn->bdd, here, v)) {/if (0) {/' ;;                          # a mask at a loop's head, not looked at on the way back
  15) f=dxil_alone.h; e='s/if (y == BDD_NONE || !bddImplies(\&fn->bdd, y, was\[k\])) {/if (y == BDD_NONE) {/' ;;   # lanes of a loop taken for lanes from before it, without a look at the way back
  16) f=dxil_alone.h; e='s/if (steer\[(size_t)b \* nb + in->block\]) {/if (0) {/; s/else all = 1; break; }/else ok = same[av[1]] \&\& same[av[2]]; break; }/' ;;   # a choice by a mask of the lane's own
  17) f=dxil_alone.h; e='s/(a == x \&\& !again)/(a == x \&\& again < 9)/' ;;   # a barrier in a loop: the question at the end of its own block
  18) f=dxil_alone.h; e='s/if (aloneCrosses(in)) alone = 0;/(void)in;/' ;;   # dxOwnAsks: a lane walks past something all lanes must come to
  19) f=dxil_alone.h; e='s/ || shown\[b\] || use\[id\] != 1u) continue;/ || shown[b]) continue;/' ;;       # dxOwnAsks: the answer is also used as a number, or by a second branch
  20) f=dxil_alone.h; e='s/if (!alone || !(leaves ? aloneLeave.*continue;/if (!alone) continue; (void)aloneForked;/' ;;       # dxOwnAsks: what is skipped does something for the lanes that are not in the mask
  21) f=dxil_alone.h; e='s/while (h < t) { const V2Block \*u = \&fn->blocks\[a.q\[h++\]\];/while (h < t \&\& t < 1u) { const V2Block *u = \&fn->blocks[a.q[h++]];/' ;;   # dxOwnAsks: only the first block of the skipped part is looked at
  22) f=dxil_alone.h; e='s/ok = aloneNo(a, "group memory used twice without a barrier", b);/continue;/' ;;   # two writes to group memory, and nobody asks which one is the last
  23) f=dxil_alone.h; e='s/if (q == V2_VAL_NONE || a->body\[aloneDef(a, q)->block\]) { ok = 0; break; }/if (q == V2_VAL_NONE) { ok = 0; break; }/' ;;   # a mask each turn makes anew, taken for one from before the loop
  24) f=dxil_alone.h; e='s/bddOr(\&fn->bdd, bddAnd(\&fn->bdd, c, p), bddAndNot(\&fn->bdd, q, c)), on = /bddAnd(\&fn->bdd, c, p), on = /' ;;   # a chosen mask: the other choice is forgotten
  25) f=dxil_alone.h; e='s/if (d < a.len || g - d < b.len) return 0;/if (d == ~0u) return 0;/' ;;   # group memory: a lane's place met by another lane's
  26) f=dxil_alone.h; e='s/if (a1 < b0 || b1 < a0) continue;/if (a1 != b0 || b1 != a0) continue;/' ;;   # group memory: places that can meet, taken for places far apart
  27) f=dxil_alone.h; e='s/s->own = lanes \&\& step % lanes == 0u;/s->own = lanes != 0u;/' ;;   # group memory in a loop: a step that takes a lane to another lane's place
  28) f=dxil_alone.h; e='s/\*hi = bddImplies(\&fn->bdd, x, on) ? (uint32_t)most : .*;/*hi = (uint32_t)most;/' ;;   # group memory in a loop: the end of the last turn, also for lanes that are past it
  29) f=dxil_range.h; e='s/if (!after \&\& !(whole \&\& most < start.lo)) hi += k;//' ;;                  # a compare on the counter before its step: one step more
  30) f=dxil_range.h; e='s/if (!whole || (most - start.lo) % k) continue;//' ;;                          # "is not the end", and the counter jumps over it
  31) f=dxil_range.h; e='s/hi + k > (sgn ? (uint64_t)INT32_MAX : (uint64_t)UINT32_MAX - 1u)/0/; s/if (\*is_signed \&\& e.hi > INT32_MAX) return 0;//' ;;   # an end below zero
  32) f=dxil_range.h; e='s/ || ((uint32_t)bk->succ\[0\] != to \&\& (uint32_t)bk->succ\[1\] != to)//' ;;    # the fault this test found: a compare that only decides about a part of the turn
  33) f=dxil_range.h; e='s/if (!yes) op = .*$/(void)kNot;/' ;;                                          # the way out taken for the way back
  34) f=dxil_range.h; e='s/if (r == x \&\& op != V2_CMP_LG) op = kTurned\[op\];/(void)kTurned;/' ;;       # the end stands on the left
  35) f=dxil_range.h; e='s/\*most = e.hi - 1u/*most = e.lo ? e.lo - 1u : 0u/' ;;                         # an end that is not fixed: its smallest value
  36) f=dxil_range.h; e='s/const uint32_t low = k \& (0u - k);/const uint32_t low = 1u << (31 - __builtin_clz(k));/' ;;   # bits that stay as at the start: with step 6 only the lowest one
  37) f=dxil_range.h; e='s/if (hi < start.hi) hi = start.hi;//' ;;                                      # a start above the end
  38) f=dxil_alone.h; e='s/else if (who\[k\] \&\& who\[k\] != l + 1u) { ok = 0; break; }//' ;;                # aloneApartLanes: another lane was here, and nobody minds
  39) f=dxil_alone.h; e='s/const uint64_t from = (uint64_t)at + s->at\[i\]/const uint64_t from = (uint64_t)at/' ;;   # ... the offset in the instruction is forgotten
  40) f=dxil_alone.h; e='s/case 4: \*out = n\[0\] | n\[1\]; break;/case 4: *out = n[0] * 9u + n[1]; break;/' ;;    # ... one sum worked out wrongly
  41) f=dxil_alone.h; e='s/l % w, l \/ w, 8u, \&at/l % w, l \/ w, 8u, \&at) \&\& (l < 4u || !side/' ;;          # ... the second access looked at for four lanes only
  42) f=dxil_alone.h; e='s/if (all) { own\[id\] = 1u;/if (1) { own[id] = 1u;/' ;;                     # dxOwnAsks: one question before two ifs, shown at one of them only
  43) f=dxil_alone.h; e='s/if (!aloneOthers(a, phi->dst, fine)) return.*$/{}/' ;;                        # two sides: what comes out for the others
  44) f=dxil_alone.h; e='s/if (on == BDD_NONE || !aloneWrites(a, a->body, on, 0)) return.*$/if (on == BDD_NONE) return 0;/' ;;   # two sides: a write for the others
  45) f=dxil_alone.h; e='s/if (both == BDD_NONE || t->oom || !bddImplies(t, both, m).*$/if (both == BDD_NONE) return 0;/; s/a->same\[t->vars\[i\].val\] ? \&e : \&c;/a->same[t->vars[i].val] ? \&e : \&e;/' ;;   # two sides: the lanes themselves decide
esac
sed "$e" $H/$f > "$2/backend/$f"; ! cmp -s $H/$f "$2/backend/$f"
