// Part of exec_metal.m. "set TWICE <n>": in one frame, draws passes again with changed shaders and compares every pixel. For measuring
// only: nothing here acts without the switch. The game never draws the same frame twice: wind, fade patterns and the camera's shift go on
// even with the time stopped, so two frames cannot be compared bit for bit. Here the frame is the same one. A chosen pass runs as always;
// then its targets get back what they held before it, and it runs twice more from the same draws, arguments and memory: once with the
// changed shaders, once as always. Every target after the three runs is kept and compared on the processor:
// first against last: both as always; whatever differs there cannot be judged in this pass (the method's own check, in every frame)
// changed against last: the answer
// set TWICE_ARM 0..3   which set of XNATIVE_SHADER_ALT the changed run draws with, 0: none
// set TWICE_ARM 4      masked draws that write memory in two steps, depth first (needs MASK_FIRST 2 for a few frames before: both forms
// are then in the lists); 5: the same without its depth step, a planted fault
// set TWICE_ARM 6      hidden parts of damaged cars left out (xn_live_parts.inc)
// set TWICE_ARM 7      every pass, the changed run with tiles of the size TWICE_TILES (1 32x32, 2 32x16, 3 16x16, 5 16x16 for decals
// only)
// set TWICE_KIND 0..2  every pass that has a changed draw, 1 only those with colours, 2 only those without
// set TWICE_EVERY <n>  one of n such passes, the next one with each request
// set TWICE <n>        asks for it; the log has one line [TWICE] a target and a line of sums
// Not covered, and said so in the log: targets with several samples or in three dimensions, passes that find no room; and what a pixel
// shader writes into memory (it writes it three times).
uint32_t g_xn_twice_arm, g_xn_twice_kind, g_xn_twice_every = 1, g_xn_twice_auto, g_xn_twice_turns;
enum { kTwMax = 40, kTwLayers = 8, kTwKeep = 250, kTwBytes = 1600 };   // MiB of one request
typedef struct { void *buf; ExecHandle tex; uint32_t level, slice, plane; Region r; int slot; } TwPart;
static struct {   // the encoding thread's
  TwPart part[kTwMax]; uint32_t n, arm, layers, marked_draws; BOOL on;
} g_tw;
static _Atomic uint32_t g_tw_ask, g_tw_seen, g_tw_done, g_tw_uncovered;   // of the request that runs
static void tw_no(const char *why, uint32_t w, uint32_t h) {
  atomic_fetch_add(&g_tw_uncovered, 1);
  fprintf(stderr, "[TWICE] n=%u pass %u: NOT COVERED: %s (%ux%u)\n", atomic_load(&g_tw_ask), atomic_load(&g_tw_seen), why, w, h);
}
// Which shaders the changed draws of a chosen pass have: geometry, pixel, number of draws.
static void tw_names(const ExecStream *s, uint32_t from, uint32_t to, uint32_t arm);
static BOOL tw_changes(const ExecDraw *x, uint32_t arm) {
  const ExecObject *o = execObject(x->pipeline);
  if (arm == 6u) return o && o->parts;
  if (arm == 7u) return YES;
  if (arm >= 4u) return (x->flags & EXEC_DRAW_ARM_B) != 0;
  // Its own copies, and those of the pipeline that stood in for it when it was last drawn.
  const ShaderAltCell *const both[2] = {o ? o->shader_alt[0] : NULL, o ? atomic_load_explicit(&o->alt_drawn, memory_order_relaxed) : NULL};
  for (uint32_t j = 0; j < 2; j++) if (both[j])
    for (uint32_t k = 0; k < SHADER_ALT_ASKED; k++) if ((!arm || arm == k + 1u) && __atomic_load_n(&both[j]->want[k], __ATOMIC_RELAXED)) return YES;
  return NO;
}
static void tw_names(const ExecStream *s, uint32_t from, uint32_t to, uint32_t arm) {
  struct { uint64_t g[2]; uint32_t n; } name[32]; uint32_t names = 0, more = 0;
  for (uint32_t i = from; i < to; i++) if (s->ops[i].op == EXEC_OP_PASS) {
    const ExecPass *p = &s->passes[s->ops[i].at];
    for (uint32_t k = p->first_draw; k < p->first_draw + p->draws; k++) {
      if (!tw_changes(&s->draws[k], arm)) continue;
      const ExecObject *o = execObject(s->draws[k].pipeline);
      const ShaderAltCell *c = o ? o->shader_alt[0] : NULL;
      if (o && !c) c = atomic_load_explicit(&o->alt_drawn, memory_order_relaxed);
      const uint64_t g[2] = {c ? c->guest[0] : 0u, c ? c->guest[1] : o ? o->key32 : 0u};
      uint32_t j = 0;
      while (j < names && (name[j].g[0] != g[0] || name[j].g[1] != g[1])) j++;
      if (j == names) { if (names == 32u) { more++; continue; } name[names].g[0] = g[0]; name[names].g[1] = g[1]; name[names++].n = 0; }
      name[j].n++;
    }
  }
  char line[2400]; size_t at = 0;
  for (uint32_t j = 0; j < names && at + 80 < sizeof line; j++) at += (size_t)snprintf(line + at, sizeof line - at, " %016llx/%016llx:%u", (unsigned long long)name[j].g[0], (unsigned long long)name[j].g[1], name[j].n);
  fprintf(stderr, "[TWICE] n=%u pass %u: shaders%s%s\n", atomic_load(&g_tw_ask), atomic_load(&g_tw_seen), names ? line : " none", more ? " and more" : "");
  if (arm >= 4u) for (uint32_t j = 0; j < names; j++) { char kb[96]; keymap_fmt((uint32_t)name[j].g[1], kb, sizeof kb); fprintf(stderr, "[TWICE] n=%u pass %u: %08x is%s\n", atomic_load(&g_tw_ask), atomic_load(&g_tw_seen), (uint32_t)name[j].g[1], kb); }
}
// A buffer of the dump's store for one level and slice; its entry comes back at the end of the request.
static id<MTLBuffer> tw_buffer(ExecMetal *d, const ExecPassSnap *info) {
  id<MTLBuffer> buf = nil;
  pthread_mutex_lock(&g_pd_lock);
  if (g_pd_count < kPdMax && g_pd_bytes + info->image_bytes <= ((uint64_t)kTwBytes << 20)) {
    NSMutableArray<id<MTLBuffer>> *const spare = g_pd_free[@(info->image_bytes)];
    if (spare.count) { buf = spare.lastObject; [spare removeLastObject]; }
    else buf = [d->device newBufferWithLength:info->image_bytes options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
    if (buf) {
      g_pd_list[g_pd_count++] = (PdEntry){.info = *info, .buf = (void *)CFBridgingRetain(buf), .owner = (uintptr_t)d};
      g_pd_bytes += info->image_bytes;
    }
  }
  pthread_mutex_unlock(&g_pd_lock);
  if (buf) resident(d, buf, XN_LEDGER_UPLOAD_RING);
  return buf;
}
static BOOL tw_info(const ExecPass *a, int k, uint32_t layer, uint32_t run, ExecPassSnap *b, uint32_t *plane) {
  const ExecTarget *t = target(a, k);
  const ExecObject *o = execObject(t->texture);
  if (!o || o->kind != EXEC_TEXTURE || o->samples > 1 || o->type == MTLTextureType3D) return NO;
  *plane = k < 8 ? 0u : k == 8 ? (o->format == MTLPixelFormatDepth32Float_Stencil8 ? 1u : 0u) : o->format == MTLPixelFormatDepth32Float_Stencil8 ? 2u : 0u;
  uint32_t block = 0;
  const uint32_t n = execFormatBytes(o->format, *plane, &block);
  if (!n || block != 1u) return NO;
  *b = (ExecPassSnap){.pass_idx = atomic_load(&g_tw_seen), .slot = k, .tex = t->texture, .width = at(o->width, t->level), .height = at(o->height, t->level), .level = t->level,
                      .slice = t->slice + layer, .mtl_format = o->format, .bpp = n, .run = run, .draws = g_tw.marked_draws};
  b->row_bytes = (uint64_t)b->width * n; b->image_bytes = b->row_bytes * b->height;
  return YES;
}
// Before the pass: keeps what its targets hold. YES: the pass is chosen, tw_runs follows after it.
static BOOL tw_begin(ExecMetal *d, const ExecStream *s, const ExecPass *a, MTL4RenderPassDescriptor *q, uint32_t from, uint32_t to, uint32_t w, uint32_t h) {
  const uint32_t arm = __atomic_load_n(&g_xn_twice_arm, __ATOMIC_RELAXED), kind = __atomic_load_n(&g_xn_twice_kind, __ATOMIC_RELAXED), every = MAX(1u, __atomic_load_n(&g_xn_twice_every, __ATOMIC_RELAXED));
  uint32_t marked = 0, colours = 0, targets = 0;
  g_tw.on = NO; g_tw.n = 0; g_tw.arm = arm;
  for (uint32_t i = from; i < to; i++) if (s->ops[i].op == EXEC_OP_PASS) {
    const ExecPass *p = &s->passes[s->ops[i].at];
    for (uint32_t k = p->first_draw; k < p->first_draw + p->draws; k++) marked += tw_changes(&s->draws[k], arm);
  }
  for (int k = 0; k < 10; k++) if (target(a, k)->texture) { targets++; colours += k < 8; }
  if (arm == 7u && !tile_size([q copy], __atomic_load_n(&g_xn_twice_tiles, __ATOMIC_RELAXED))) return NO;
  if (!marked || !targets || (kind == 1u && !colours) || (kind == 2u && colours)) return NO;
  const uint32_t seen = atomic_fetch_add(&g_tw_seen, 1) + 1u;
  if ((seen + atomic_load(&g_tw_ask)) % every) return NO;
  g_tw.marked_draws = marked; g_tw.layers = MAX(1u, a->layers);
  if (g_tw.layers > kTwLayers) { tw_no("too many layers", w, h); return NO; }
  for (int k = 0; k < 10; k++) {
    const ExecTarget *t = target(a, k); if (!t->texture) continue;
    MTLRenderPassAttachmentDescriptor *x = k < 8 ? (MTLRenderPassAttachmentDescriptor *)q.colorAttachments[(NSUInteger)k] : k == 8 ? q.depthAttachment : q.stencilAttachment;
    for (uint32_t l = 0; l < g_tw.layers; l++) {
      ExecPassSnap b; uint32_t plane = 0;
      if (!tw_info(a, k, l, kTwKeep, &b, &plane)) { tw_no("a target of a kind that is not copied", w, h); return NO; }
      if (t->read_only || x.loadAction == MTLLoadActionClear) continue;
      if (g_tw.n == kTwMax) { tw_no("too many targets", w, h); return NO; }
      id<MTLBuffer> buf = tw_buffer(d, &b);
      if (!buf) { tw_no("no room", w, h); return NO; }
      TwPart *p = &g_tw.part[g_tw.n++];
      *p = (TwPart){.buf = (__bridge void *)buf, .tex = b.tex, .level = b.level, .slice = b.slice, .plane = plane, .slot = k,
                    .r = {b.row_bytes, b.image_bytes, MTLSizeMake(b.width, b.height, 1), MTLOriginMake(0, 0, 0)}};
      d->pendingForBlit |= kAll; point(d);
      to_buffer(d, execObject(b.tex), b.level, b.slice, plane, &p->r, buf, 0);
    }
  }
  shut(d);
  d->pendingForGeom |= kAll; d->pendingForFrag |= kAll;
  g_tw.on = YES;
  tw_names(s, from, to, arm);
  return YES;
}
static BOOL tw_keep_run(ExecMetal *d, const ExecPass *a, uint32_t run, uint32_t copies, uint32_t late) {
  for (int k = 0; k < 10; k++) {
    if (!target(a, k)->texture) continue;
    for (uint32_t l = 0; l < g_tw.layers; l++) {
      ExecPassSnap b; uint32_t plane = 0;
      if (!tw_info(a, k, l, run, &b, &plane)) return NO;
      b.copies = copies; b.late = late;
      id<MTLBuffer> buf = tw_buffer(d, &b);
      if (!buf) return NO;
      Region r = {b.row_bytes, b.image_bytes, MTLSizeMake(b.width, b.height, 1), MTLOriginMake(0, 0, 0)};
      d->pendingForBlit |= kAll; point(d);
      to_buffer(d, execObject(b.tex), b.level, b.slice, plane, &r, buf, 0);
    }
  }
  return YES;
}
// After the pass: the two further runs. The last one is as always, so the frame goes on with the picture it would have had.
static void tw_runs(ExecMetal *d, const ExecStream *s, const ExecPass *a, MTL4RenderPassDescriptor *q, uint32_t from, uint32_t to, uint32_t w, uint32_t h, BOOL use_direct_ind, uint64_t clamped_base) {
  if (!g_tw.on) return;
  g_tw.on = NO;
  BOOL ok = tw_keep_run(d, a, 0u, 0u, 0u);
  MTL4RenderPassDescriptor *q2 = [q copy];
  for (int k = 0; k < 10; k++) {
    if (!target(a, k)->texture) continue;
    MTLRenderPassAttachmentDescriptor *x = k < 8 ? (MTLRenderPassAttachmentDescriptor *)q2.colorAttachments[(NSUInteger)k] : k == 8 ? q2.depthAttachment : q2.stencilAttachment;
    if (x.loadAction != MTLLoadActionClear) x.loadAction = MTLLoadActionLoad;
    x.storeAction = MTLStoreActionStore;
  }
  for (uint32_t run = 1u; run <= 2u; run++) {
    for (uint32_t i = 0; i < g_tw.n; i++) {
      const TwPart *p = &g_tw.part[i];
      d->pendingForBlit |= kAll; point(d);
      to_texture(d, execObject(p->tex), p->level, p->slice, p->plane, &p->r, (__bridge id<MTLBuffer>)p->buf, 0);
    }
    shut(d);
    d->pendingForGeom |= kAll; d->pendingForFrag |= kAll;
    q2.tileWidth = q2.tileHeight = 0;
    if (run == 1u && g_tw.arm == 7u) (void)tile_size(q2, __atomic_load_n(&g_xn_twice_tiles, __ATOMIC_RELAXED));
    id<MTL4RenderCommandEncoder> r = (d->f && !d->f->encodeFailed) ? [d->f->commands renderCommandEncoderWithDescriptor:q2] : nil;
    if (!r) { note_encoder_fail(d, "render encoder, drawn again"); return; }
    (void)first_render(d, r, YES);
    d->rdBounded = NO;
    t_alt_copies = t_alt_late = 0u;
    if (run == 1u) { t_alt_force = g_tw.arm < 4u ? 1u + g_tw.arm : 1u; t_draw_arm = g_tw.arm == 4u ? EXEC_DRAW_ARM_B : g_tw.arm == 5u ? EXEC_DRAW_ARM_B | EXEC_DRAW_ARM_Z : 0u; }
    else t_alt_force = 1u;
    t_live_force = g_tw.arm != 6u ? 0u : run == 1u ? 2u : 1u;
    t_wa = t_tw_wires ? 1u : 0u;
    render_draws(d, r, s, from, to, w, h, use_direct_ind, clamped_base);
    t_wa = 0u;
    t_alt_force = 0u; t_draw_arm = 0u; t_live_force = 0u;
    [r endEncoding];
    ok = tw_keep_run(d, a, run, t_alt_copies, t_alt_late) && ok;
  }
  if (ok) atomic_fetch_add(&g_tw_done, 1); else tw_no("no room for all three runs", w, h);
}
static uint64_t tw_differ(const uint8_t *x, const uint8_t *y, const ExecPassSnap *b, uint32_t *at_x, uint32_t *at_y) {
  if (!memcmp(x, y, (size_t)b->image_bytes)) return 0;
  uint64_t n = 0;
  for (uint32_t j = 0; j < b->height; j++) {
    const uint8_t *p = x + j * b->row_bytes, *q = y + j * b->row_bytes;
    if (!memcmp(p, q, (size_t)b->row_bytes)) continue;
    for (uint32_t i = 0; i < b->width; i++) if (memcmp(p + (size_t)i * b->bpp, q + (size_t)i * b->bpp, b->bpp)) { if (!n++) { *at_x = i; *at_y = j; } }
  }
  return n;
}
// The answer of one request. `fn` gets the pictures of a target that differs, and only those.
static void tw_answer(const PdEntry *e, uint32_t n, ExecPassSnapFn fn, void *ctx) {
  uint32_t targets = 0, judged = 0, differ = 0, unjudged = 0, void_ = 0; uint64_t copies = 0, late = 0; uint32_t last_pass = 0;
  for (uint32_t i = 0; i < n; i++) {
    const ExecPassSnap *z = &e[i].info;
    if (z->run != 2u || !e[i].buf) continue;
    const PdEntry *f = NULL, *c = NULL;
    for (uint32_t j = 0; j < n; j++) {
      const ExecPassSnap *y = &e[j].info;
      if (!e[j].buf || y->pass_idx != z->pass_idx || y->slot != z->slot || y->slice != z->slice || y->image_bytes != z->image_bytes) continue;
      if (y->run == 0u) f = &e[j]; else if (y->run == 1u) c = &e[j];
    }
    if (!f || !c) continue;
    const uint8_t *Z = ((__bridge id<MTLBuffer>)e[i].buf).contents, *F = ((__bridge id<MTLBuffer>)f->buf).contents, *C = ((__bridge id<MTLBuffer>)c->buf).contents;
    uint32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    const uint64_t base = tw_differ(F, Z, z, &x0, &y0), diff = tw_differ(C, Z, z, &x1, &y1);
    targets++;
    if (c->info.late) void_++; else if (base) unjudged++; else { judged++; differ += diff != 0; }
    if (z->pass_idx != last_pass) { last_pass = z->pass_idx; copies += c->info.copies; late += c->info.late; }
    uint64_t was = 0, is = 0;
    if (diff) { memcpy(&was, Z + y1 * z->row_bytes + (size_t)x1 * z->bpp, MIN(8u, z->bpp)); memcpy(&is, C + y1 * z->row_bytes + (size_t)x1 * z->bpp, MIN(8u, z->bpp)); }
    fprintf(stderr, "[TWICE] n=%u arm=%u pass %u %s%d slice %u %ux%u format %u: changed draws %u, with copies %u, late %u: as always twice %llu differ, changed %llu differ",
            atomic_load(&g_tw_ask), g_tw.arm, z->pass_idx, z->slot < 8 ? "colour" : z->slot == 8 ? "depth" : "stencil", z->slot < 8 ? z->slot : 0, z->slice, z->width, z->height, z->mtl_format,
            z->draws, c->info.copies, c->info.late, (unsigned long long)base, (unsigned long long)diff);
    if (diff) fprintf(stderr, ", first at %u,%u: %llx for %llx", x1, y1, (unsigned long long)is, (unsigned long long)was);
    fputc('\n', stderr);
    if (fn && diff && !base) for (int k = 0; k < 2; k++) {
      ExecPassSnap b = k ? c->info : *z;
      snprintf(b.tag, sizeof b.tag, "p%03u_slot%d_s%u_%s", b.pass_idx, b.slot, b.slice, k ? "changed" : "usual");
      fn(ctx, &b, k ? C : Z);
    }
  }
  fprintf(stderr, "[TWICE] n=%u arm=%u SUM: passes with a changed draw %u, drawn again %u, not covered %u; targets %u, judged %u, DIFFERENT %u, not to be judged %u, void because a copy was late %u; draws with copies %llu, late %llu\n",
          atomic_load(&g_tw_ask), g_tw.arm, atomic_load(&g_tw_seen), atomic_load(&g_tw_done), atomic_load(&g_tw_uncovered), targets, judged, differ, unjudged, void_, (unsigned long long)copies, (unsigned long long)late);
}
int execPassTwiceBegin(Exec *e, uint32_t ask) {
  atomic_store(&g_tw_ask, ask); atomic_store(&g_tw_seen, 0); atomic_store(&g_tw_done, 0); atomic_store(&g_tw_uncovered, 0);
  atomic_store_explicit(&g_pd_twice, 1u, memory_order_release);
  if (execPassDumpBegin(e)) return 1;
  atomic_store_explicit(&g_pd_twice, 0u, memory_order_release);
  return 0;
}
void execPassTwiceEnd(Exec *e) { execPassDumpEnd(e, NULL, NULL); atomic_store_explicit(&g_pd_twice, 0u, memory_order_release); }
