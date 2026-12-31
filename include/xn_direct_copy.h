#pragma once
// Copies on the title's own addresses, without a lock, the way the title's translated loads and stores work: the host page
// protection stops an access that needs us. A fault inside one of these routines does not go to the fault callback. The
// fault server moves the thread to the routine's way out, it returns 0, and the caller does the same bytes again on the
// path that takes the locks. So the operands of xnDirectMove must not overlap: a part may already be copied.
// Order: like the x86 loads and stores they stand for, no store of the copy passes an earlier store of the thread, and no
// later load passes a load of the copy.
#include <stdint.h>
int xnDirectMove(uint64_t dst, uint64_t src, uint64_t n);                 // 1 done, 0 faulted
int xnDirectRead(uint64_t dst, uint64_t src, uint64_t n);                 // the same into memory of ours: needs no order of its stores
int xnDirectFill(uint64_t dst, uint8_t v, uint64_t n);                    // 1 done, 0 faulted
int xnDirectCmp(uint64_t a, uint64_t b, uint64_t n);                      // -1 / 0 / 1 as memcmp, 2 faulted
uint64_t xnDirectLanding(uint64_t pc);                                    // where a thread that faulted at pc goes on, 0: not one of ours
