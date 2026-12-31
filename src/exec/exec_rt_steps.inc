// Part of exec_metal.m, XNATIVE_STALL_LOOK=1: marks between the steps of the ray structure work, readable while the ticket still runs, to
// tell which step a ticket hangs in. Every barrier the ray code asks for also lets a copy wait for the stages before it; that copy writes
// one byte into shared memory, and what follows waits for the copy. A byte that is missing: something before that barrier has not ended.
enum { RS_ROWS = 256, RS_STEPS = 128, RS_BUILDS = 1024 };
typedef struct { uint32_t after, before, jobs, lanes, refits, builds; uint64_t tris; char last[40]; } RtStep;
typedef struct { uint64_t ticket; uint32_t n, over; RtStep s[RS_STEPS]; } RtStepRow;
typedef struct { uint64_t ticket, va, tris; uint32_t step; uint8_t refit, scene, in_place; } RtStepBuild;
static struct { id<MTLBuffer> marks; RtStepRow row[RS_ROWS]; RtStepBuild build[RS_BUILDS]; uint32_t at; uint64_t newest; RtStep open; } *g_rs;   // encoding thread writes, the look reads: a torn line is possible there, never a wrong mark
static uint8_t rs_value(uint64_t ticket) { return (uint8_t)(1u + (ticket / RS_ROWS) % 255u); }
static RtStepRow *rs_row(uint64_t ticket) {
  RtStepRow *r = &g_rs->row[ticket % RS_ROWS];
  if (r->ticket != ticket) { r->n = r->over = 0u; r->ticket = g_rs->newest = ticket; memset(&g_rs->open, 0, sizeof g_rs->open); }
  return r;
}
static bool rs_ready(__unsafe_unretained ExecMetal *d) {
  if (g_rs) return g_rs->marks != nil;
  if (!(g_rs = calloc(1, sizeof *g_rs))) return false;
  g_rs->marks = [d->device newBufferWithLength:RS_ROWS * RS_STEPS * 4u options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
  g_rs->marks.label = @"ray step marks";
  if (g_rs->marks) resident(d, g_rs->marks, XN_LEDGER_RAY_TRACING);
  return g_rs->marks != nil;
}
static void rs_kernel(__unsafe_unretained ExecMetal *d, id<MTLComputePipelineState> pso, MTLSize grid) {
  if (!rs_ready(d)) return;
  (void)rs_row(d->f->ticket);
  g_rs->open.jobs++; g_rs->open.lanes += (uint32_t)(grid.width * grid.height * grid.depth);
  snprintf(g_rs->open.last, sizeof g_rs->open.last, "%s", pso.label.UTF8String ?: "no name");
}
// Called from exec_rt.m for every build and update of a ray structure.
void execRtStepBuild(uint64_t ticket, uint64_t va, uint64_t tris, int refit, int scene, int in_place) {
  if (!g_xn_stall_look || !g_rs) return;
  RtStepRow *r = rs_row(ticket);
  g_rs->build[g_rs->at++ % RS_BUILDS] = (RtStepBuild){ticket, va, tris, r->n, refit != 0, scene != 0, in_place != 0};
  if (refit) g_rs->open.refits++; else g_rs->open.builds++;
  g_rs->open.tris += tris;
}
// The stages a barrier has to let wait, with the copy's own among them.
static MTLStages rs_before(__unsafe_unretained ExecMetal *d, MTLStages before) { return rs_ready(d) ? before | MTLStageBlit : before; }
static void rs_mark(__unsafe_unretained ExecMetal *d, id<MTL4ComputeCommandEncoder> c, MTLStages after, MTLStages before) {
  if (!rs_ready(d)) return;
  RtStepRow *r = rs_row(d->f->ticket);
  if (r->n >= RS_STEPS) { r->over++; return; }
  RtStep *s = &r->s[r->n];
  *s = g_rs->open; s->after = (uint32_t)after; s->before = (uint32_t)before;
  memset(&g_rs->open, 0, sizeof g_rs->open);
  [c fillBuffer:g_rs->marks range:NSMakeRange(((d->f->ticket % RS_ROWS) * RS_STEPS + r->n) * 4u, 4) value:rs_value(d->f->ticket)];
  [c barrierAfterEncoderStages:MTLStageBlit beforeEncoderStages:before | MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];   // without it the byte stays in the GPU until
                                                                                                                                       // the next barrier
  r->n++;
}
static const char *rs_stages(uint32_t s, char out[8]) {
  char *p = out;
  if (s & MTLStageDispatch) *p++ = 'D';
  if (s & MTLStageBlit) *p++ = 'B';
  if (s & MTLStageAccelerationStructure) *p++ = 'A';
  *p = 0; return out;
}
static void rs_say(uint64_t ticket) {
  if (!g_rs || !g_rs->marks) return;
  const RtStepRow *r = &g_rs->row[ticket % RS_ROWS];
  if (r->ticket != ticket) { fprintf(stderr, "[RT_STEPS] ticket %" PRIu64 " has no ray steps\n", ticket); return; }
  const volatile uint8_t *m = (const volatile uint8_t *)g_rs->marks.contents + (ticket % RS_ROWS) * RS_STEPS * 4u;
  uint32_t open = UINT32_MAX;
  fprintf(stderr, "[RT_STEPS] ticket %" PRIu64 ": %u steps, %u more without a mark. D jobs, B copies, A ray structures\n", ticket, r->n, r->over);
  for (uint32_t i = 0; i < r->n; i++) {
    const RtStep *s = &r->s[i]; char a[8], b[8];
    const bool done = m[i * 4u] == rs_value(ticket);
    if (!done && open == UINT32_MAX) open = i;
    fprintf(stderr, "[RT_STEPS]   %u %s: %s before %s | our jobs %u (%u lanes, last %s) | structures updated %u, built %u, %" PRIu64 " triangles or objects\n", i, done ? "ended" : "NOT ENDED",
            rs_stages(s->after, a), rs_stages(s->before, b), s->jobs, s->lanes, s->last[0] ? s->last : "none", s->refits, s->builds, s->tris);
  }
  if (open == UINT32_MAX) fprintf(stderr, "[RT_STEPS]   all marks are there: what hangs comes after the last of them\n");
  for (uint32_t i = 0; i < RS_BUILDS; i++) {
    const RtStepBuild *b = &g_rs->build[i];
    if (b->ticket == ticket && b->step >= open) fprintf(stderr, "[RT_STEPS]   step %u: %s of %s %" PRIx64 ", %" PRIu64 " %s%s\n", b->step, b->refit ? "update" : "build", b->scene ? "scene" : "object", b->va, b->tris, b->scene ? "objects" : "triangles", b->in_place ? ", in place" : "");
  }
}
