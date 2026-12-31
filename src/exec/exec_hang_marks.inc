// exec_hang_marks.inc (included by exec_metal.m), XNATIVE_HANG_MARKS=1, for untimed games: marks around the twelve jobs of xn_hang_marks.h, readable while the ticket still runs.
// In front of such a job everything before it in the encoder ends, then a copy writes "began"; behind it a copy that waits for the job writes "ended". The stall line of a ticket
// that never ends then names the job. Nothing else changes: no other order, no shortcut of the encoder off, and nothing is ended, limited or skipped.
// 1: "began" waits for the jobs before it in the same encoder only, so a job named can also be one that still waits for an earlier pass; the line says so.
// 2: "began" waits for the earlier passes of the queue too. Then the job named has begun for certain, but passes that ran side by side no longer do.
// What it can hide: a fault that needs one of these jobs to overlap its neighbours, or a missing wait right beside one; the marks' own barriers stand there.
#include "xn_hang_marks.h"
static uint32_t g_xn_hang_marks;   // XNATIVE_HANG_MARKS, 0 to 2
static struct { id<MTLBuffer> marks; HmRow row[HM_ROWS]; } *g_hm;   // the encoding thread writes, the stall watcher reads
static const MTLStages kHmStages = MTLStageDispatch | MTLStageBlit | MTLStageAccelerationStructure;
static void hm_mark(id<MTL4ComputeCommandEncoder> e, uint64_t ticket, uint32_t job, uint32_t end) {
  [e barrierAfterEncoderStages:kHmStages beforeEncoderStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
  [e fillBuffer:g_hm->marks range:NSMakeRange(hmAt(ticket, job, end), HM_STEP) value:hmValue(ticket)];
  [e barrierAfterEncoderStages:MTLStageBlit beforeEncoderStages:kHmStages visibilityOptions:MTL4VisibilityOptionDevice];   // with it the byte leaves the GPU at once
}
// args: where the job takes its group counts from in the game's memory, else 0.
// In front of the job. Returns its place for hm_end, UINT32_MAX: no marks.
static __attribute__((noinline, cold)) uint32_t hm_begin(__unsafe_unretained ExecMetal *d, id<MTL4ComputeCommandEncoder> e, const HmJob *j, uint64_t args) {
  if (!g_hm) {
    if (!(g_hm = calloc(1, sizeof *g_hm))) return UINT32_MAX;
    g_hm->marks = [d->device newBufferWithLength:HM_BYTES options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
    g_hm->marks.label = @"hang marks";
    if (g_hm->marks) resident(d, g_hm->marks, XN_LEDGER_RAY_TRACING);
    fprintf(stderr, "[HANG_MARKS] on: %u shaders marked%s\n", HM_SHADERS - 1u, g_hm->marks ? "" : ", NO MEMORY FOR THE MARKS");
  }
  if (!g_hm->marks) return UINT32_MAX;
  const uint32_t at = hmNote(g_hm->row, d->f->ticket, j);
  if (at == UINT32_MAX) return at;
  if (g_xn_hang_marks > 1u) [e barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
  uint64_t from = 0;
  id<MTLBuffer> const counts = args ? buffer(d, args, HM_SIZE, &from) : nil;
  if (counts) {   // "began" comes behind it, so the copy stands there when the mark does
    [e barrierAfterEncoderStages:kHmStages beforeEncoderStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
    [e copyFromBuffer:counts sourceOffset:from toBuffer:g_hm->marks destinationOffset:hmSizeAt(d->f->ticket, at) size:HM_SIZE];
    [e barrierAfterEncoderStages:MTLStageBlit beforeEncoderStages:kHmStages visibilityOptions:MTL4VisibilityOptionDevice];
  }
  hm_mark(e, d->f->ticket, at, 0u);
  return at;
}
static size_t hm_say(uint64_t ticket, char *out, size_t max) { return g_xn_hang_marks && g_hm && g_hm->marks ? hmSay(out, max, g_hm->row, (const volatile uint8_t *)g_hm->marks.contents, ticket, g_xn_hang_marks > 1u) : 0; }
