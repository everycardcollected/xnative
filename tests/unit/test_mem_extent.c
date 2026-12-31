// A memory block is given back while memPagePin backs out of one of its old pages (src/mem/mem_extent.h). The steps of the two threads, in the one
// order that matters. `old` empties the record too early: it must fail.
#include "mem_extent.h"

#include <stdio.h>

static void old(Extent *x) { *x = (Extent){0}; }

// The pins left after: the page is freed, a reader pins, the block is given back, the reader takes its pin back.
static uint32_t run(void (*clear)(Extent *), int *emptied) {
  static char bytes[16];
  Extent x = {.heap = bytes, .dense = bytes, .base = bytes, .used = 0, .resident = 1, .edit = 7};
  const int may_go = !x.used && !atomic_load(&x.pins);          // reap_body: lists the block
  atomic_fetch_add(&x.pins, 1);                                 // memPagePin: the pin, then "the page is not taken"
  clear(&x);                                                    // reap_body: gives it back
  atomic_fetch_sub(&x.pins, 1);                                 // memPagePin: the pin back, NULL to the caller
  *emptied = may_go && !x.heap && !x.dense && !x.base && !x.used && !x.resident && !x.edit;
  return atomic_load(&x.pins);
}

int main(void) {
  int emptied = 0;
  const uint32_t before = run(old, &emptied);
  if (before != UINT32_MAX) { fprintf(stderr, "FAIL: the old rule leaves %u pins, this test proves nothing\n", before); return 1; }
  const uint32_t now = run(extentClear, &emptied);
  if (now) { fprintf(stderr, "FAIL: %u pins are left on a block nobody holds\n", now); return 1; }
  if (!emptied) { fprintf(stderr, "FAIL: something of the old block is left in its record\n"); return 1; }
  puts("PASS test_mem_extent");
  return 0;
}
