// Parts of the texture memory that can be switched off one by one, by a word behind XNATIVE_TEXMEM (src/app/xn_config.c):
// XNATIVE_TEXMEM=shared-all-nomaps-nogiveback. So a part that goes wrong can be turned off without a new build.
#ifndef XN_TEXMEM_PARTS_H
#define XN_TEXMEM_PARTS_H

#include <stdint.h>

enum {
  XN_TEXMEM_DEPTH = 1,
  XN_TEXMEM_OWN_ROWS = 4,      // -ownrow: a slot can have a row of its own (gfxOwnRows)
  XN_TEXMEM_GIVE_BACK = 32,    // -giveback: above 512 MiB, command memory that was idle for a second goes back to Metal
  XN_TEXMEM_MAPS = 64,         // -maps: the cheaper path for page edits
  XN_TEXMEM_SKIP_ZERO = 256,   // -skipzero: no zero fill for a level that the same call fills completely
  XN_TEXMEM_SAME_STAGED = 512, // -samestaged: a slot goes to another row of the texture it waits for without a wait (xn_same_staged.h)
};
// What is on when XNATIVE_TEXMEM does not say. MAPS is off because it was not shown to be safe. SKIP_ZERO: test_skip_zero_gpu reads every byte back.
enum { XN_TEXMEM_PARTS = XN_TEXMEM_OWN_ROWS | XN_TEXMEM_GIVE_BACK | XN_TEXMEM_SKIP_ZERO | XN_TEXMEM_SAME_STAGED };

// The parts that are on. Fixed once the configuration is loaded, so read it once at the start. Programs without xn_config.c get XN_TEXMEM_PARTS
// (weak, src/exec/exec.c); a test can define its own.
uint32_t xnTexmemParts(void);

#endif
