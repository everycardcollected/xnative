#!/bin/bash
# plant_once.sh N DIR: for test_dxil_once.c: the old way of a read, cut out of dxil_emit.c (once_old.inc), and dxil_once.h with fault N (0: none). Fails if the line it should change is no longer there.
set -e; H=src/gpuc/backend; mkdir -p "$2"; : > "$2/once_old.inc"
for f in dxGuestBandHandleEx dxGuestBandHandle dxGuestRawLoadAt dxGuestRawLoad dxDecodeBufDesc dxEmitDynBufDwordOld; do
  awk -v f="$f" '!on && $0 ~ "^static .*[ *]" f "\\(" && !/;$/ {on=1; n++} on {print} on && /^}/ {on=0} END {exit n != 1}' $H/dxil_emit.c >> "$2/once_old.inc"
done
case $1 in
  0) cp $H/dxil_once.h "$2/dxil_once.h"; exit 0 ;;
  1) e='s/SEL(is0, B32(ADD, stride, C(3))/SEL(is0, stride/' ;;                      # mode 0 rounds the rest up
  2) e='s/SEL(is3, stride, C(~0u))/C(~0u)/' ;;                                      # a swizzled buffer in mode 3 ends with its stride
  3) e='s/dxilSelect(m, DX_TY_I1, is2, IS(NE, w\[2\], c0), IS(ULT, idx, w\[2\]))/IS(ULT, idx, w[2])/' ;;   # mode 2 does not look at the index
  4) e='s/B1(XOR, B1(AND, swiz, IS(NE, stride, c0)), t)/B1(XOR, swiz, t)/' ;;       # swizzled, but no stride
  5) e='s/B1(OR, swiz, B1(OR, far, low4k))/B1(OR, far, low4k)/' ;;                  # a swizzled place taken for a plain one
  6) e='s/B1(OR, swiz, B1(OR, far, low4k))/B1(OR, swiz, low4k)/' ;;                 # over the edge of a 1 GB buffer
  7) e='s/B1(OR, IS(ULT, lo, C(0x1000)), meets)/meets/' ;;                          # below 4 KB
  8) e='s/B1(OR, IS(ULT, lo, C(0x1000)), meets)/IS(ULT, lo, C(0x1000))/' ;;         # the sampler window
  9) e='s/, IS(ULT, B32(SUB, slo, lo), g->e))/, dxilConstI1(m, false))/' ;;         # the window begins inside the buffer
  10) e='s/SEL(add_tid, B32(ADD, vidx, lane), vidx)/vidx/' ;;                       # the lane's number
  11) e='s/SEL(IS(UGE, w\[2\], soff), B32(SUB, w\[2\], soff), c0)/w[2]/' ;;         # the scalar offset counts for the size
  12) e='s/SEL(IS(UGE, g->e, off\[i\]), B32(SUB, g->e, off\[i\]), C(0))/B32(SUB, g->e, off[i])/' ;;   # below 0
  13) e='s/SEL(hi0, B32(AND, dxGetAddrHi0(e), C(0xff)), hi)/hi/' ;;                 # a 32-bit place gets its upper half
  14) e='s/if (up < 0 || (uint32_t)up == \*x) return UINT32_MAX;/if (up < 0 || (uint32_t)up == *x) return a;/; s/rpo > fn->blocks\[b\].rpo/rpo < fn->blocks[b].rpo/' ;;   # the wrong one of two blocks goes up
  15) e='s/C(0xffff)/C(0xff)/; s/IS(EQ, hi, c0), low4k/IS(EQ, B32(AND, hi, C(0x7f)), c0), low4k/' ;;   # which places are 32-bit ones
  16) e='s/if (i \&\& seen == i) odd = B1(OR, odd, g->odd);//' ;;                    # the second descriptor of a row is an odd one
  17) e='s/    default: return 0;/    default: return 1;/' ;;                       # a read moves up over a write or a barrier
  18) e='s/insts\[fn->def_inst\[v\]\].type == V2_T_U64) return 0;/insts[fn->def_inst[v]].type == V2_T_U64) { *out = dxilConstI32(e->m, 0u); return 1; }/' ;;   # an offset that is not worked out yet
  19) e='s/return !e->has_dyn_buf_atomic;/return 1;/' ;;                            # a read moves up over a coherent one
esac
sed "$e" $H/dxil_once.h > "$2/dxil_once.h"; ! cmp -s $H/dxil_once.h "$2/dxil_once.h"
