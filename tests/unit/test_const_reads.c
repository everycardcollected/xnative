// The program check shared by both emitters. A buffer write disqualifies even a shader with a picture store.
#include "../../src/gpuc/compile/gpuc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(void) {
  enum { store = 0xf0201108u, end = 0xbf810000u };
  static const struct { const char *name; uint32_t w; int yes; } tests[] = {
    {"image_store", store, 1}, {"image_atomic_add", 0xf0441108u, 1}, {"image_load", 0xf0001108u, 0},
    {"buffer_store_dword", 0xe0700000u, 0}, {"buffer_atomic_or", 0xe0e80000u, 0},
    {"buffer_store_format_x", 0xe0100000u, 0}, {"tbuffer_store_format_x", 0xe8040000u, 0},
    {"ds_append", 0xd8f80000u, 0}, {"global_store_dword", 0xdc708000u, 0}, {"global_atomic_or", 0xdce88000u, 0},
    {"flat_store_dword", 0xdc700000u, 0}, {"buffer_load_dword", 0xe0300000u, 1}
  };
  unsigned i;
  for (i = 0; i < sizeof tests / sizeof *tests; i++) {
    uint32_t code[] = {0xbf840001u, end, tests[i].w, 0, store, 0, end};
    if (i < 3) code[4] = end;
    gpuProgram p = {.code = code, .words = 7, .stage = GPU_PIXEL, .flags = GPU_F_CONST_READS};
    C *c = calloc(1, sizeof *c); c->p = &p;
    if (setjmp(c->fail)) { fprintf(stderr, "%s: %s\n", tests[i].name, c->why); return 1; }
    programRead(c);
    if (strcmp(c->op[2].i.row->name, tests[i].name) || gpuOnlyMark(c) != tests[i].yes) {
      fprintf(stderr, "%s decoded as %s, got %d\n", tests[i].name, c->op[2].i.row->name, gpuOnlyMark(c)); return 1;
    }
    p.stage = GPU_COMPUTE; if (gpuOnlyMark(c)) return 1;
    p.stage = GPU_PIXEL; p.flags = 0; if (gpuOnlyMark(c)) return 1;
    for (int b = 0; b < c->nblock; b++) free(c->block[b].prev);
    free(c->block); free(c->op); free(c);
  }
  printf("test_const_reads: %u shaders passed\n", i);
  return 0;
}
