// See xn_direct_copy.h. Leaf routines: no stack, only registers a caller must save anyway, so the way out is a plain return.
#include "xn_direct_copy.h"
__asm__(
    ".text\n.p2align 6\n"
    "_xn_dc_begin:\n"
    ".globl _xnDirectMove\n_xnDirectMove:\n"
    "  dmb ishst\n"
    ".globl _xnDirectRead\n_xnDirectRead:\n"
    "  subs x2, x2, #64\n  b.lo 2f\n"
    "1: ldp q0, q1, [x1]\n  ldp q2, q3, [x1, #32]\n  add x1, x1, #64\n"
    "  stp q0, q1, [x0]\n  stp q2, q3, [x0, #32]\n  add x0, x0, #64\n"
    "  subs x2, x2, #64\n  b.hs 1b\n"
    "2: tbz x2, #5, 3f\n  ldp q0, q1, [x1], #32\n  stp q0, q1, [x0], #32\n"
    "3: tbz x2, #4, 4f\n  ldr q0, [x1], #16\n  str q0, [x0], #16\n"
    "4: tbz x2, #3, 5f\n  ldr x3, [x1], #8\n  str x3, [x0], #8\n"
    "5: tbz x2, #2, 6f\n  ldr w3, [x1], #4\n  str w3, [x0], #4\n"
    "6: tbz x2, #1, 7f\n  ldrh w3, [x1], #2\n  strh w3, [x0], #2\n"
    "7: tbz x2, #0, 8f\n  ldrb w3, [x1]\n  strb w3, [x0]\n"
    "8: dmb ishld\n  mov w0, #1\n  ret\n"
    ".p2align 4\n.globl _xnDirectFill\n_xnDirectFill:\n"
    "  dmb ishst\n  dup v0.16b, w1\n  umov x3, v0.d[0]\n"
    "  subs x2, x2, #64\n  b.lo 2f\n"
    "1: stp q0, q0, [x0]\n  stp q0, q0, [x0, #32]\n  add x0, x0, #64\n  subs x2, x2, #64\n  b.hs 1b\n"
    "2: tbz x2, #5, 3f\n  stp q0, q0, [x0], #32\n"
    "3: tbz x2, #4, 4f\n  str q0, [x0], #16\n"
    "4: tbz x2, #3, 5f\n  str x3, [x0], #8\n"
    "5: tbz x2, #2, 6f\n  str w3, [x0], #4\n"
    "6: tbz x2, #1, 7f\n  strh w3, [x0], #2\n"
    "7: tbz x2, #0, 8f\n  strb w3, [x0]\n"
    "8: mov w0, #1\n  ret\n"
    "_xn_dc_out:\n  mov w0, #0\n  ret\n"
    ".p2align 4\n_xn_dc_cmp:\n.globl _xnDirectCmp\n_xnDirectCmp:\n"
    "  subs x2, x2, #8\n  b.lo 2f\n"
    "1: ldr x3, [x0], #8\n  ldr x4, [x1], #8\n  cmp x3, x4\n  b.ne 5f\n  subs x2, x2, #8\n  b.hs 1b\n"
    "2: and x2, x2, #7\n  cbz x2, 4f\n"
    "3: ldrb w3, [x0], #1\n  ldrb w4, [x1], #1\n  cmp w3, w4\n  b.ne 6f\n  subs x2, x2, #1\n  b.ne 3b\n"
    "4: dmb ishld\n  mov w0, #0\n  ret\n"
    "5: rev x3, x3\n  rev x4, x4\n  cmp x3, x4\n"
    "6: dmb ishld\n  cset w0, hi\n  csinv w0, w0, wzr, hs\n  ret\n"
    "_xn_dc_cmp_out:\n  mov w0, #2\n  ret\n"
    "_xn_dc_end:\n");
extern const char dc_begin[] __asm__("_xn_dc_begin"), dc_out[] __asm__("_xn_dc_out"), dc_cmp[] __asm__("_xn_dc_cmp"),
    dc_cmp_out[] __asm__("_xn_dc_cmp_out");
uint64_t xnDirectLanding(uint64_t pc) {
  if (pc - (uint64_t)dc_begin < (uint64_t)(dc_out - dc_begin)) return (uint64_t)dc_out;
  if (pc - (uint64_t)dc_cmp < (uint64_t)(dc_cmp_out - dc_cmp)) return (uint64_t)dc_cmp_out;
  return 0;
}
