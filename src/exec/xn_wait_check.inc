// Part of exec_metal.m, called by render() on the encoding thread. "set WAIT_CHECK n": does a drawing pass start before something it
// needs is finished, or does later work overwrite what it still reads? For measuring only, off by default. "set TWICE"
// (xn_pass_twice.inc) cannot see that: while it compares, every pass of the frame waits for everything. Here the frame runs as in play,
// kept encoders, tails and all. Of one pass at a time three pictures are made from the same draws, arguments and memory:
// N  the pass as in play, with the waits it has in play
// R  twice more with a full wait in front
// R equal to R and N different: the pass showed something else because of when it ran. R different from R: nothing can be said (counted
// apart).
// set WAIT_CHECK 1   N first, then R and R: finds a pass that starts too early. Only passes whose written targets are all cleared:
// anything else would have to be saved before N, and that is a wait.
// set WAIT_CHECK 2   R and R first, then N, whatever follows comes as in play: finds later work that overwrites what N still reads.
// Targets that are loaded are saved and put back.
// set WAIT_CHECK 3   both by turns (the setting for a check game)
// set WAIT_CHECK 4   a planted fault: as 2, but N leaves out its last draw (shows that the comparison works, not that 2 sees every
// overlap). The game goes on with N: single wrong pictures are shown.
// Not covered, and counted by reason: passes that write memory or images beside their targets, count samples, have several samples, 3D or
// more than 4 layers; compute and ray work of any kind; page changes. A race that is won this time is not seen: the answer is a count
// over many passes. With all waits of a pass taken away on purpose, 124 of 954 passes showed it, nearly all with draw arguments from the
// GPU (and the GPU hung once, so that fault is not planted); with only the waits of its pixels gone, or in passes without such arguments,
// 0 of 3095.
// The pass is drawn three times and copied; nothing waits on the processor.
// A version of a pipeline that becomes ready between N and R also makes other pixels, and that is no missing wait: each of the three keeps what every draw was drawn with
// (exec_ready_at_frame.h). Other pixels with another pipeline for the same draw: not to be judged, counted apart, "versions changed". Other pixels with a draw that only one of them has: a fault
// of its own, "A DRAW WAS LEFT OUT". With READY_AT_FRAME 1 the first should not come any more.
uint32_t g_xn_wait_check;
enum { kWcParts = 24, kWcWhy = 8, kWcPasses = 256 };
static const uint64_t kWcBytes = 96ull << 20;   // one run
typedef struct { ExecHandle tex; uint32_t level, slice, plane, w, h, bpp; int slot; BOOL load; Region r; } WcPart;
static struct { WcPart part[kWcParts]; uint32_t n, mode, w, h, key32, draws, last_draw, wait; BOOL busy; uint64_t ticket, f3d; } g_wc;   // the encoding thread's
static id<MTLBuffer> g_wc_buf[kWcParts][4];      // N, R, R, what a loaded target held before
static NSMutableArray<id<MTLBuffer>> *g_wc_old;  // smaller ones that were replaced: the residency ledger still names them
static uint64_t g_wc_seen, g_wc_no[kWcWhy], g_wc_taken[8], g_wc_read[8], g_wc_differ[8], g_wc_unjudged[8], g_wc_versions[8], g_wc_left[8], g_wc_other_same;   // the last: another pipeline somewhere, the same pixels
static XnDrawLog *g_wc_log[3];                   // N, R, R
static void wc_log(int run) { if ((g_draw_log = g_wc_log[run])) g_draw_log->n = 0u; }
static struct { uint32_t key32, w, h; uint64_t read, differ; } g_wc_pass[kWcPasses]; static uint32_t g_wc_passes;
static const char *const kWcNames[kWcWhy] = {"writes memory or images beside its targets", "counts samples", "a target of a kind that is not copied", "a target that is neither loaded nor cleared",
                                             "more targets or bytes than there is room for", "no memory for the copies", "mode 1: a written target is loaded", "drawn in another special way"};
static int wc_no(unsigned why) { g_wc_no[why]++; return 0; }
static uint32_t wc_last_draw(void) { return g_wc.last_draw; }
// Does this pass draw into a target whose copy may still be running? Its usual waits name only the drawing before it, not our copy:
// without this the copy would show what the next pass drew.
static BOOL wc_copied(const ExecPass *a) {
  if (g_wc.busy) for (int k = 0; k < 10; k++) { const ExecTarget *t = target(a, k); if (t->texture) for (uint32_t i = 0; i < g_wc.n; i++) if (canon_base(g_wc.part[i].tex) == canon_base(t->texture)) return YES; }
  return NO;
}
static void wc_read(__unsafe_unretained ExecMetal *d);
// Before the pass is encoded. 0: as always; else the mode (1, 2 or 4) it is checked in.
static int wc_begin(__unsafe_unretained ExecMetal *d, const ExecStream *s, const ExecPass *a, MTL4RenderPassDescriptor *q, uint32_t from, uint32_t to, uint32_t w, uint32_t h,
                    uint16_t no_write_mask, BOOL stores, BOOL queried, BOOL other) {
  const uint32_t ask = __atomic_load_n(&g_xn_wait_check, __ATOMIC_RELAXED);
  wc_read(d);
  if (!ask || g_wc.busy || !d->f || d->f->encodeFailed) return 0;
  if (g_wc.wait) { g_wc.wait--; return 0; }
  g_wc_seen++;
  if (other) return wc_no(7);
  if (stores) return wc_no(0);
  if (queried) return wc_no(1);
  static uint32_t turn; const uint32_t mode = ask == 3u ? 1u + (turn & 1u) : ask; const BOOL first = mode == 1u;
  g_wc.n = 0; uint64_t bytes = 0; const uint32_t layers = MAX(1u, a->layers);
  if (layers > 4u) return wc_no(2);
  for (int k = 0; k < 10; k++) {
    const ExecTarget *t = target(a, k); if (!t->texture) continue;
    MTLRenderPassAttachmentDescriptor *x = k < 8 ? (MTLRenderPassAttachmentDescriptor *)q.colorAttachments[(NSUInteger)k] : k == 8 ? q.depthAttachment : q.stencilAttachment;
    const BOOL written = !t->read_only && !(no_write_mask >> k & 1u);
    const ExecObject *o = execObject(t->texture);
    if (!o || o->kind != EXEC_TEXTURE || o->samples > 1 || o->type == MTLTextureType3D || x.texture.storageMode == MTLStorageModeMemoryless) return wc_no(2);
    if (!written && x.loadAction != MTLLoadActionClear) continue;   // only read: it stays as it is through all three runs
    if (x.loadAction == MTLLoadActionDontCare) return wc_no(3);
    if (first && x.loadAction == MTLLoadActionLoad) return wc_no(6);
    const uint32_t plane = k < 8 ? 0u : k == 8 ? (o->format == MTLPixelFormatDepth32Float_Stencil8 ? 1u : 0u) : o->format == MTLPixelFormatDepth32Float_Stencil8 ? 2u : 0u;
    uint32_t block = 0; const uint32_t bpp = execFormatBytes(o->format, plane, &block);
    if (!bpp || block != 1u) return wc_no(2);
    for (uint32_t l = 0; l < layers; l++) {
      if (g_wc.n == kWcParts) return wc_no(4);
      const uint32_t tw = at(o->width, t->level), th = at(o->height, t->level); const uint64_t row = (uint64_t)tw * bpp;
      g_wc.part[g_wc.n++] = (WcPart){.tex = t->texture, .level = t->level, .slice = t->slice + l, .plane = plane, .w = tw, .h = th, .bpp = bpp, .slot = k, .load = x.loadAction == MTLLoadActionLoad,
                                     .r = {row, row * th, MTLSizeMake(tw, th, 1), MTLOriginMake(0, 0, 0)}};
      bytes += row * th;
    }
  }
  if (!g_wc.n || bytes > kWcBytes) return wc_no(4);
  for (uint32_t i = 0; i < g_wc.n; i++) for (int run = 0; run < (g_wc.part[i].load ? 4 : 3); run++) {
    const uint64_t need = g_wc.part[i].r.image;
    if (g_wc_buf[i][run] && g_wc_buf[i][run].length >= need) continue;
    uint64_t cap = 1u << 16; while (cap < need) cap <<= 1;
    id<MTLBuffer> nb = [d->device newBufferWithLength:cap options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
    if (!nb) return wc_no(5);
    if (g_wc_buf[i][run]) { if (!g_wc_old) g_wc_old = [NSMutableArray new]; [g_wc_old addObject:g_wc_buf[i][run]]; }
    g_wc_buf[i][run] = nb; resident_ensure(d, (id<MTLAllocation>)nb, XN_LEDGER_UPLOAD_RING);
  }
  g_wc.draws = 0; g_wc.last_draw = UINT32_MAX; g_wc.key32 = 0;
  for (uint32_t i = from; i < to; i++) if (s->ops[i].op == EXEC_OP_PASS) {
    const ExecPass *p = &s->passes[s->ops[i].at];
    if (p->draws) { if (!g_wc.key32) { const ExecObject *o = execObject(s->draws[p->first_draw].pipeline); g_wc.key32 = o ? o->key32 : 0u; } g_wc.last_draw = p->first_draw + p->draws - 1u; g_wc.draws += p->draws; }
  }
  if (!g_wc.draws) return 0;
  for (int run = 0; run < 3; run++) if (!g_wc_log[run] && !(g_wc_log[run] = calloc(1, sizeof *g_wc_log[run]))) return wc_no(5);
  for (int k = 0; k < 10; k++) if (target(a, k)->texture) {   // N keeps what it drew
    MTLRenderPassAttachmentDescriptor *x = k < 8 ? (MTLRenderPassAttachmentDescriptor *)q.colorAttachments[(NSUInteger)k] : k == 8 ? q.depthAttachment : q.stencilAttachment;
    if (x.loadAction == MTLLoadActionDontCare) x.loadAction = MTLLoadActionLoad;
    x.storeAction = MTLStoreActionStore;
  }
  turn++; g_wc.mode = mode; g_wc.w = w; g_wc.h = h; g_wc.f3d = xnProf3dFrame();
  return (int)mode;
}
static void wc_copy(__unsafe_unretained ExecMetal *d, int run, BOOL loaded_only) {
  d->pendingForBlit |= kAll; point(d);
  for (uint32_t i = 0; i < g_wc.n; i++) { const WcPart *p = &g_wc.part[i]; if (!loaded_only || p->load) to_buffer(d, execObject(p->tex), p->level, p->slice, p->plane, &p->r, g_wc_buf[i][run], 0); }
}
static void wc_back(__unsafe_unretained ExecMetal *d) {   // loaded targets as they were before the pass
  for (uint32_t i = 0; i < g_wc.n; i++) { const WcPart *p = &g_wc.part[i]; if (!p->load) continue; d->pendingForBlit |= kAll; point(d); to_texture(d, execObject(p->tex), p->level, p->slice, p->plane, &p->r, g_wc_buf[i][3], 0); }
}
// The two runs with a full wait, their pictures in the copies 1 and 2.
static BOOL wc_runs(__unsafe_unretained ExecMetal *d, const ExecStream *s, MTL4RenderPassDescriptor *q, uint32_t from, uint32_t to, uint32_t w, uint32_t h, BOOL use_direct_ind, uint64_t clamped_base) {
  for (int run = 1; run <= 2; run++) {
    if (run == 2) wc_back(d);
    shut(d); d->pendingForGeom |= kAll; d->pendingForFrag |= kAll;
    id<MTL4RenderCommandEncoder> r = d->f && !d->f->encodeFailed ? [d->f->commands renderCommandEncoderWithDescriptor:q] : nil;
    if (!r) { note_encoder_fail(d, "render encoder, wait check"); return NO; }
    (void)first_render(d, r, YES); d->rdBounded = NO;
    wc_log(run);
    render_draws(d, r, s, from, to, w, h, use_direct_ind, clamped_base);
    g_draw_log = NULL;
    [r endEncoding];
    wc_copy(d, run, NO);
  }
  shut(d); return YES;
}
static void wc_done(__unsafe_unretained ExecMetal *d) { static uint32_t rnd = 1u; rnd = rnd * 1664525u + 1013904223u; g_wc.wait = (rnd >> 16) % 61u; g_wc.ticket = d->f->ticket; g_wc.busy = YES; g_wc_taken[g_wc.mode]++; }   // the next one some passes on, so that every pass has its turn
// Mode 2, before the pass: what loaded targets hold, the two runs, everything back. The pass itself then comes as in play; at its end wc_after.
static BOOL wc_before(__unsafe_unretained ExecMetal *d, const ExecStream *s, MTL4RenderPassDescriptor *q, uint32_t from, uint32_t to, uint32_t w, uint32_t h, BOOL use_direct_ind, uint64_t clamped_base) {
  wc_copy(d, 3, YES);
  if (!wc_runs(d, s, q, from, to, w, h, use_direct_ind, clamped_base)) return NO;
  wc_back(d); shut(d); d->pendingForGeom |= kAll; d->pendingForFrag |= kAll;
  return YES;
}
static void wc_after(__unsafe_unretained ExecMetal *d, const ExecStream *s, MTL4RenderPassDescriptor *q, uint32_t from, uint32_t to, uint32_t w, uint32_t h, BOOL use_direct_ind, uint64_t clamped_base) {
  if (!d->f || d->f->encodeFailed) return;
  wc_copy(d, 0, NO);
  if (g_wc.mode == 1u) { if (!wc_runs(d, s, q, from, to, w, h, use_direct_ind, clamped_base)) return; }
  else shut(d);
  wc_done(d);
}
// steps: the largest distance of two depths, for a target of 32 bit depth.
static uint64_t wc_differ(const WcPart *p, const uint8_t *x, const uint8_t *y, uint32_t *at_x, uint32_t *at_y, uint32_t *steps) {
  if (!memcmp(x, y, (size_t)p->r.image)) return 0;
  uint64_t n = 0;
  for (uint32_t j = 0; j < p->h; j++) {
    const uint8_t *u = x + j * p->r.rows, *v = y + j * p->r.rows; if (!memcmp(u, v, (size_t)p->r.rows)) continue;
    for (uint32_t i = 0; i < p->w; i++) {
      const uint8_t *const a = u + (size_t)i * p->bpp, *const b = v + (size_t)i * p->bpp;
      if (!memcmp(a, b, p->bpp)) continue;
      if (!n++) { *at_x = i; *at_y = j; }
      if (p->slot == 8 && p->bpp == 4u) { uint32_t f[2]; memcpy(&f[0], a, 4); memcpy(&f[1], b, 4); *steps = MAX(*steps, xnDepthSteps(f[0], f[1])); }
    }
  }
  return n;
}
static void wc_draw_line(const char *what, uint32_t i, const XnDrawLog *a, const XnDrawLog *b) {   // as gridLayersKind says it
  static const char *const kind[8] = {"itself", "fixed formats", "facts", "fallback", "another"};
  const uint8_t p = a->kind[i], q = b->kind[i];
  fprintf(stderr, "; %s: draw %u, pipeline %08x: %s%s, then %s%s", what, i, a->key[i], a->with[i] ? kind[p & 7u] : "LEFT OUT", p & 8u ? " as a copy" : "", b->with[i] ? kind[q & 7u] : "LEFT OUT", q & 8u ? " as a copy" : "");
}
static void wc_read(__unsafe_unretained ExecMetal *d) {
  if (!g_wc.busy || execEnded(d->e) < g_wc.ticket) return;
  g_wc.busy = NO;
  const uint32_t m = g_wc.mode & 7u; uint64_t unsure = 0, diff = 0, per[10] = {0}; uint32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0, steps = 0, steps_r = 0; int slot = -1; uint64_t was = 0, is = 0;
  for (uint32_t i = 0; i < g_wc.n; i++) {
    const WcPart *p = &g_wc.part[i]; const uint8_t *const N = g_wc_buf[i][0].contents, *const R = g_wc_buf[i][1].contents, *const Z = g_wc_buf[i][2].contents;
    unsure += wc_differ(p, R, Z, &x1, &y1, &steps_r);
    const uint64_t c = wc_differ(p, N, Z, &x1, &y1, &steps);
    if (c && !diff) { slot = p->slot; x0 = x1; y0 = y1; memcpy(&was, Z + y1 * p->r.rows + (size_t)x1 * p->bpp, MIN(8u, p->bpp)); memcpy(&is, N + y1 * p->r.rows + (size_t)x1 * p->bpp, MIN(8u, p->bpp)); }
    diff += c; per[p->slot] += c;
  }
  const XnDrawDiff nz = xnDrawCompare(g_wc_log[0], g_wc_log[2]), rz = xnDrawCompare(g_wc_log[1], g_wc_log[2]);
  const int verdict = m == 4u ? unsure ? XN_WC_UNSURE : diff ? XN_WC_FAULT : XN_WC_SAME   // its last draw is left out on purpose
                              : xnWaitVerdict(diff != 0, unsure != 0, &nz, &rz);
  g_wc_read[m]++;
  uint32_t j = 0; while (j < g_wc_passes && !(g_wc_pass[j].key32 == g_wc.key32 && g_wc_pass[j].w == g_wc.w && g_wc_pass[j].h == g_wc.h)) j++;
  if (j == g_wc_passes && j < kWcPasses) { g_wc_pass[j].key32 = g_wc.key32; g_wc_pass[j].w = g_wc.w; g_wc_pass[j].h = g_wc.h; g_wc_passes++; }
  switch (verdict) {
    case XN_WC_SAME: g_wc_other_same += nz.other != 0u; break;
    case XN_WC_FAULT: g_wc_differ[m]++; break;
    case XN_WC_LEFT_OUT: g_wc_left[m]++; break;
    case XN_WC_VERSIONS: g_wc_versions[m]++; break;
    default: g_wc_unjudged[m]++; break;
  }
  if (j < kWcPasses && (verdict == XN_WC_SAME || verdict == XN_WC_FAULT) && m <= 2u) { g_wc_pass[j].read++; g_wc_pass[j].differ += verdict == XN_WC_FAULT; }
  static uint32_t lines[8];
  if (verdict != XN_WC_SAME && verdict != XN_WC_UNSURE && lines[m]++ < 100u) {
    fprintf(stderr, "[WAIT_CHECK] f3d=%llu mode %u pass %ux%u, first pipeline %08x, %u draws: %s: %llu pixels differ, first in target %d at %u,%u: %llx in place of %llx;", (unsigned long long)g_wc.f3d, m, g_wc.w, g_wc.h,
            g_wc.key32, g_wc.draws, verdict == XN_WC_VERSIONS ? "not to be judged, versions changed" : verdict == XN_WC_LEFT_OUT ? "A DRAW WAS LEFT OUT" : m == 1u ? "STARTED TOO EARLY" :
            m == 2u ? "SOMETHING BEHIND IT CHANGED WHAT IT READS" : "planted fault, noticed", (unsigned long long)diff, slot, x0, y0, (unsigned long long)is, (unsigned long long)was);
    for (int k = 0; k < 10; k++) if (per[k]) fprintf(stderr, " target %d %llu,", k, (unsigned long long)per[k]);
    fprintf(stderr, " depth at most %u steps apart; the two repeats differ in %llu pixels; drawn with another pipeline %u, only once %u%s", steps, (unsigned long long)unsure, nz.other + rz.other, nz.left + rz.left, nz.known && rz.known ? "" : ", NOT KNOWN");
    if (nz.other) wc_draw_line("first other", nz.at_other, g_wc_log[0], g_wc_log[2]); else if (rz.other) wc_draw_line("first other, in the repeats", rz.at_other, g_wc_log[1], g_wc_log[2]);
    if (nz.left) wc_draw_line("first left out", nz.at_left, g_wc_log[0], g_wc_log[2]); else if (rz.left) wc_draw_line("first left out, in the repeats", rz.at_left, g_wc_log[1], g_wc_log[2]);
    fputc('\n', stderr);
  }
  uint64_t all = 0; for (int k = 1; k < 5; k++) all += g_wc_read[k];
  if (all % 500u) return;
  uint64_t no = 0; for (int k = 0; k < kWcWhy; k++) no += g_wc_no[k];
  fprintf(stderr, "[WAIT_CHECK] SUM f3d=%llu: starts read %llu, DIFFERENT %llu, not to be judged %llu; ends read %llu, DIFFERENT %llu, not to be judged %llu; planted without a draw %llu, noticed %llu; "
                  "versions changed and other pixels: starts %llu, ends %llu; versions changed, same pixels %llu; a draw left out: starts %llu, ends %llu; READY_AT_FRAME %u; "
                  "kinds of pass %u; looked at %llu, not covered %llu:", (unsigned long long)g_wc.f3d, (unsigned long long)g_wc_read[1], (unsigned long long)g_wc_differ[1], (unsigned long long)g_wc_unjudged[1], (unsigned long long)g_wc_read[2],
          (unsigned long long)g_wc_differ[2], (unsigned long long)g_wc_unjudged[2], (unsigned long long)g_wc_read[4], (unsigned long long)g_wc_differ[4],
          (unsigned long long)g_wc_versions[1], (unsigned long long)g_wc_versions[2], (unsigned long long)g_wc_other_same, (unsigned long long)g_wc_left[1], (unsigned long long)g_wc_left[2], g_ready_pic != 0u,
          g_wc_passes, (unsigned long long)g_wc_seen, (unsigned long long)no);
  for (int k = 0; k < kWcWhy; k++) if (g_wc_no[k]) fprintf(stderr, " %s %llu;", kWcNames[k], (unsigned long long)g_wc_no[k]);
  fputc('\n', stderr);
}
