// xn_pass_needs.h: what a pass needs of its depth picture, and which pictures a copy reads (render() and target_overwritten_before_read, exec_metal.m).
// Both decide what may be left out of memory: too few needs here is a wrong picture, never an error. No GPU, tests/unit/test_pass_needs.c.
#ifndef XN_PASS_NEEDS_H
#define XN_PASS_NEEDS_H
#include <stdint.h>
#include "exec.h"
// 0 to 1 lets everything pass: the same rule by which render_draws sets the bounds.
static inline int xnBoundsTest(const ExecRaster *r) { return r->depth_bounds[0] != 0 || r->depth_bounds[1] != 1; }
enum { XN_DEPTH_LOAD = 1, XN_DEPTH_KEEP = 2 };
// Of a pass that starts from what the depth picture holds (EXEC_LOAD). LOAD: a test reads it. KEEP: it has to be stored again. test,
// write: some draw has DepthEnable, and writes; ro: bound read-only; bounds: some draw has a bounds test, which needs no DepthEnable.
// Only the bounds test reads it: stored too, so that nothing rests on what "don't care" leaves behind. Not when bound read-only: a shader
// of the pass may be sampling it. A pass with a depth test that writes nothing is not stored.
static inline uint32_t xnDepthNeeds(int test, int write, int ro, int bounds) {
  if (write && !ro) return XN_DEPTH_LOAD | XN_DEPTH_KEEP;
  if (test || write) return XN_DEPTH_LOAD;
  if (bounds) return ro ? XN_DEPTH_LOAD : XN_DEPTH_LOAD | XN_DEPTH_KEEP;
  return 0u;
}
// Does this copy read the storage `base`? canon: a handle's storage. The upscaler's depth, motion and reactive pictures travel in the two addresses (gfxListScale).
static inline int xnCopyReads(const ExecCopy *c, ExecHandle base, ExecHandle (*canon)(ExecHandle)) {
  if (c->kind == EXEC_COPY_MEMORY || c->kind == EXEC_COPY_FILL) return 0;
  if (c->from_texture && canon(c->from_texture) == base) return 1;
  if (c->kind != EXEC_COPY_SCALE) return 0;
  const ExecHandle in[3] = {(ExecHandle)c->from_va, (ExecHandle)(c->from_va >> 32), (ExecHandle)c->to_va};   // to_va's upper half is a time
  for (int i = 0; i < 3; i++) if (in[i] && canon(in[i]) == base) return 1;
  return 0;
}
#endif
