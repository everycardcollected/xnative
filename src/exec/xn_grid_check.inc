// Part of exec_metal.m, called by render(). "set GRID_CHECK n": does a grid pass leave the same memory drawn in layers
// (xn_grid_layers.inc) as drawn as always? Answered inside one frame, because two frames of the game are never the same. The pass runs
// twice in the same frame, into the same memory: one way, then the other. What the pixel shaders of its draws can write is listed from
// their binding tables (buffers by guest address, images by the view they write through), copied on the GPU after each run, and compared
// on the processor when the GPU has finished the ticket. The writes are atomic ORs, smallest, largest and one constant, so a second run
// in the same way changes nothing (GRID_CHECK 3 shows it: the method's own control). Then
// one time the pass runs in layers first and as always second: equal copies mean that the usual way adds nothing the layers missed;
// the next time as always first and in layers second: equal copies mean that the layers add nothing the usual way does not write.
// Each grid pass (lamps, fog shapes; known by the pipeline of its first draw) takes its own turns.
// set GRID_CHECK 1   the check. The layered run has GRID_LAYERS layers, or 8 while that switch is 0 (the pictures are then drawn as
// always, apart from the second run).
// set GRID_CHECK 2   a planted fault: the first run leaves out the last draw of the pass, the second has it. Must be noticed wherever
// that draw sets anything of its own.
// set GRID_CHECK 3   the control: twice as always.
// set GRID_CHECK 0   off (the start value).
// One check at a time: the next pass is taken when the copies of the last one have been read (about every third frame). A pass whose
// writes cannot be listed is named once and counted as NOT COVERED. The log has a line for every check that differs and for the first 16
// of each kind, and the sums at the end. Costs the pass twice, copies of a few MB and full waits around them: for measuring only.
// A check only says something if its layered run really drew in layers: every check counts the draws of that run that went into layers,
// and the sums name the checks where none did.
// "As always" is what the game draws without layers at that moment: possibly the match set's changed copy of a volume's vertex shader
// (xn_shader_alt.inc), while a layered draw runs our own vertex text. With "set SHADER_ALT 0" the usual run takes our own text too: then
// only the layers differ between the two runs. Those checks are counted once more, apart: a difference that shows only with the copies is
// the copies', not the layers'.
enum { kGcParts = 24, kGcWhy = 8 };
static const uint64_t kGcPartBytes = 32ull << 20, kGcAllBytes = 96ull << 20;
typedef struct { uint64_t va, bytes; ExecHandle tex; uint32_t slice, w, h, depth, bpp; } GcPart;   // a buffer (va), or slice `slice` of the image written through view `tex` (all planes of a 3D one)
static struct {
  GcPart part[kGcParts]; uint32_t n, w, h, mode, draws, last_draw, kind; BOOL listed, busy, layers_first, second_layers, plain; uint32_t layers, lay_draws; uint64_t ticket, f3d, bytes, lay_mark;
} g_gc;   // the encoding thread's
static id<MTLBuffer> g_gc_buf[kGcParts][2];   // the copies after the first and the second run; kept and used again
static NSMutableArray<id<MTLBuffer>> *g_gc_old;   // smaller ones that were replaced: the residency ledger still names them
static _Atomic uint64_t g_gc_read[4], g_gc_differ[4], g_gc_bytes_differ, g_gc_first[2], g_gc_no[kGcWhy], g_gc_taken;   // by mode: checks read, and those that differ; by order: layers first, as always first
static _Atomic uint64_t g_gc_flat;                              // checks (mode 1, with or without target) whose layered run drew nothing in layers: they prove nothing
static _Atomic uint64_t g_gc_plain[2];                          // checks (mode 1) made while SHADER_ALT was 0, and those of them that differ: the usual run without changed copies
enum { kGcKinds = 4 };
static struct { ExecHandle pipe; uint32_t key32, turn; uint64_t first[2], differ; } g_gc_kind[kGcKinds];   // the encoding thread's: the grid passes, each by the pipeline of its first draw
static uint32_t g_gc_kinds;
static const char *const kGcNames[kGcWhy] = {"a draw without a binding table for its pixel shader", "a pixel shader that finds views or buffers by itself", "a descriptor that could not be read",
                                             "an image of a kind that is not copied", "more than 24 buffers and images", "more than 96 MB", "no memory for the copies", "a buffer outside the mapped memory"};
static BOOL gc_no(unsigned why, uint32_t w, uint32_t h) {
  static _Atomic uint32_t said;
  atomic_fetch_add_explicit(&g_gc_no[why], 1, memory_order_relaxed);
  if (!(atomic_fetch_or(&said, 1u << why) >> why & 1u)) fprintf(stderr, "[GRID_CHECK] NOT COVERED: a pass of %ux%u has %s\n", w, h, kGcNames[why]);
  return NO;
}
// The guest range a buffer descriptor names: xn_co_vsharp_range_ex (exec_cull_ovl.h) without its refusal of descriptors that leave checks at the end to the shader. What the shader may write
// lies inside the buffer the game gave it; that range is what is compared. 1 with *bytes 0: a null descriptor.
static int gc_vsharp(const uint32_t w[4], uint64_t *va, uint64_t *bytes) {
  *va = 0ull; *bytes = 0ull;
  if ((w[0] | w[1] | w[2] | w[3]) == 0u || w[2] == 0u) return 1;
  const uint64_t bva = (uint64_t)w[0] | ((uint64_t)(w[1] & 0xffffu) << 32), m = bva & 0xffffffffffull;
  const uint32_t stride = (w[1] >> 16) & 0x3fffu, band = (uint32_t)(m >> 30);
  if ((w[1] >> 31) || ((w[3] >> 23) & 1u) || (bva & 3ull) || ((bva >> 40) & 0xffull) == 0xc5ull || (band - 512u) >= 508u) return 0;
  const uint64_t total = stride ? (uint64_t)w[2] * (uint64_t)stride : (uint64_t)w[2];
  if (total == 0ull || total > 0x7fffff00ull || total > 0xff00000000ull - m) return 0;
  *va = m; *bytes = (total + 3ull) & ~3ull;
  return 1;
}
static int gc_add_buf(uint64_t va, uint64_t bytes) {   // 0: fine, else the reason + 1
  if (!bytes) return 0;   // a null descriptor: the shader writes nothing there
  if (bytes > kGcPartBytes) return 5 + 1;
  for (uint32_t i = 0; i < g_gc.n; i++) if (!g_gc.part[i].tex && g_gc.part[i].va == va) { if (bytes > g_gc.part[i].bytes) { g_gc.bytes += bytes - g_gc.part[i].bytes; g_gc.part[i].bytes = bytes; } return 0; }
  if (g_gc.n == kGcParts) return 4 + 1;
  g_gc.part[g_gc.n++] = (GcPart){.va = va, .bytes = bytes}; g_gc.bytes += bytes;
  return 0;
}
static int gc_add_tex(__unsafe_unretained ExecMetal *d, uint32_t row) {
  if (!row) return 0;   // a null descriptor
  if (row >= d->c.view_rows || !d->rowMeta) return 2 + 1;
  const ExecHandle wh = d->rowMeta[row].write_h;
  if (!wh) return 2 + 1;
  for (uint32_t i = 0; i < g_gc.n; i++) if (g_gc.part[i].tex == wh) return 0;
  id<MTLTexture> t = texture_mat(d, wh);
  if (!t || t.sampleCount > 1 || (t.textureType != MTLTextureType2D && t.textureType != MTLTextureType2DArray && t.textureType != MTLTextureType3D)) return 3 + 1;
  uint32_t block = 0;
  const uint32_t bpp = execFormatBytes((uint32_t)t.pixelFormat, 0u, &block), slices = t.textureType == MTLTextureType2DArray ? (uint32_t)t.arrayLength : 1u;
  if (!bpp || block != 1u || !t.width || !t.height) return 3 + 1;
  const uint64_t bytes = (uint64_t)t.width * t.height * t.depth * bpp;
  if (bytes > kGcPartBytes) return 5 + 1;
  if (g_gc.n + slices > kGcParts) return 4 + 1;
  for (uint32_t sl = 0; sl < slices; sl++) { g_gc.part[g_gc.n++] = (GcPart){.bytes = bytes, .tex = wh, .slice = sl, .w = (uint32_t)t.width, .h = (uint32_t)t.height, .depth = (uint32_t)t.depth, .bpp = bpp}; g_gc.bytes += bytes; }
  return 0;
}
// What the pixel shader of draw x can write, from the pipeline's own tables: the converter route's list of resources (the pack's shaders have the same one), else the slots of our own text.
static int gc_list_draw(__unsafe_unretained ExecMetal *d, const ExecStream *s, const ExecDraw *x) {
  const ExecObject *po = execObject(x->pipeline);
  const ExecBind *b = x->bind < s->nbinds ? &s->binds[x->bind] : NULL;
  if (!po || po->kind != EXEC_PIPE_GRAPHICS || !b) return 0 + 1;
  if (po->ps_absent) return 0;
  const ExecStageData *sb = &b->pixel;
  const ExecNbCtx nbc = {
    .mem = d->mem, .view_shadow = d->viewShadow, .views_live = d->mscLiveViews, .view_rows = d->c.view_rows,
    .samplers = d->mscLiveSamplers, .sampler_rows = d->c.sampler_rows, .alloc_upload = NULL, .alloc_ud = NULL,
    .ended_ticket = execEnded(d->e), .dirty = &d->nbDirty, .pipe_handle = 0u, .plan_hash = 0u, .variant_id = 0u,
    .epoch = d->nbEpoch,
  };
  const DxilAbi *abi = (po->msc_abi && po->msc_abi_bytes == sizeof(DxilAbi)) ? (const DxilAbi *)po->msc_abi : NULL;
  const ExecBindSlot *slots = (const ExecBindSlot *)po->pixel_bind_slots; const uint32_t nslots = po->npixel_bind_slots;
  if (po->msc_abi && !abi) return 0 + 1;
  if (abi) {
    if (abi->n_res_heap > DXIL_MAX_RES_HEAP || ((abi->flags & DXIL_ABI_F_GLOBAL_HEAP) && xn_abi_global_may_write(abi->flags))) return 1 + 1;
    for (uint32_t i = 0; i < abi->n_res_heap; i++) {
      const DxilResEntry *re = &abi->res_heap[i];
      const BOOL buf = re->kind == DX_BIND_RAW_UAV || re->kind == DX_BIND_TYPED_UAV;
      if (!buf && re->kind != DX_BIND_UAV) continue;
      uint16_t uw = 0; uint32_t fb = 0; BOOL have = NO;
      if (re->bp_slot == 0xfffeu) { uw = re->user_word; fb = re->first_byte; have = YES; }
      else if (slots && re->bp_slot < nslots && slots[re->bp_slot].opcode_class == (buf ? BIND_OP_BUFFER : BIND_OP_VIEW)) { uw = slots[re->bp_slot].user_word; fb = slots[re->bp_slot].first_byte; have = YES; }
      if (!have) return 2 + 1;
      uint32_t w[8] = {0, 0, 0, 0, 0, 0, 0, 0}; int bad = 0;
      if (buf) {
        uint64_t va = 0, bytes = 0;
        if (!execNbReadGuestDesc(&nbc, b, sb, s, uw, fb, w, 4u) || !gc_vsharp(w, &va, &bytes)) return 2 + 1;
        bad = gc_add_buf(va, bytes);
      } else {
        uint32_t row = 0u;
        const int rd = execNbReadGuestDesc(&nbc, b, sb, s, uw, fb, w, 8u);
        if (xnLsUavDesc(rd, w, d->c.view_rows, UINT32_MAX, &row) != XN_LSF_OK) return 2 + 1;
        bad = gc_add_tex(d, row);
      }
      if (bad) return bad;
    }
    return 0;
  }
  if (!slots || !nslots) return 0 + 1;
  for (uint32_t k = 0; k < nslots; k++) {
    const ExecBindSlot *bs = &slots[k];
    if (!(bs->flags & (BIND_F_WRITE | BIND_F_ATOMIC))) continue;
    if (!(bs->flags & BIND_F_STATIC) || (bs->flags & (BIND_F_DYNAMIC | BIND_F_ESCAPED))) return 1 + 1;
    uint32_t w[8] = {0, 0, 0, 0, 0, 0, 0, 0}; int bad = 0;
    if (bs->opcode_class == BIND_OP_BUFFER) {
      uint64_t va = 0, bytes = 0;
      if (!execNbReadGuestDesc(&nbc, b, sb, s, bs->user_word, bs->first_byte, w, 4u) || !gc_vsharp(w, &va, &bytes)) return 2 + 1;
      bad = gc_add_buf(va, bytes);
    } else if (bs->opcode_class == BIND_OP_VIEW) {
      uint32_t row = 0u;
      const int rd = execNbReadGuestDesc(&nbc, b, sb, s, bs->user_word, bs->first_byte, w, 8u);
      if (xnLsUavDesc(rd, w, d->c.view_rows, UINT32_MAX, &row) != XN_LSF_OK) return 2 + 1;
      bad = gc_add_tex(d, row);
    } else return 1 + 1;
    if (bad) return bad;
  }
  return 0;
}
static void gc_read(__unsafe_unretained ExecMetal *d);
// Before the pass: lists what it writes and says which way runs first. NO: not checked this time (the copies of the check before are not read yet), or not covered.
static BOOL gc_begin(__unsafe_unretained ExecMetal *d, const ExecStream *s, uint32_t from, uint32_t to, uint32_t w, uint32_t h, uint32_t mode, BOOL *layers_first) {
  *layers_first = NO;
  gc_read(d);
  if (mode < 1u || mode > 3u || !d->f) return NO;
  // Two grid passes a frame (lamps, fog shapes) and one check at a time: the pass that was not checked last goes first. A pass is known by the pipeline of its first draw.
  static ExecHandle last_pipe; static BOOL other_waits;
  ExecHandle pipe0 = 0;
  for (uint32_t i = from; i < to && !pipe0; i++) if (s->ops[i].op == EXEC_OP_PASS && s->passes[s->ops[i].at].draws) pipe0 = s->draws[s->passes[s->ops[i].at].first_draw].pipeline;
  if (g_gc.busy) { if (pipe0 != last_pipe) other_waits = YES; return NO; }
  if (pipe0 == last_pipe && other_waits) { other_waits = NO; return NO; }   // once: if the other pass cannot be checked, this one goes on
  g_gc.n = 0; g_gc.bytes = 0; g_gc.draws = 0; g_gc.last_draw = UINT32_MAX; g_gc.listed = NO;
  for (uint32_t i = from; i < to; i++) {
    if (s->ops[i].op != EXEC_OP_PASS) continue;
    const ExecPass *p = &s->passes[s->ops[i].at];
    for (uint32_t k = p->first_draw; k < p->first_draw + p->draws; k++) {
      const int bad = gc_list_draw(d, s, &s->draws[k]);
      if (bad) return gc_no((unsigned)bad - 1u, w, h);
      g_gc.draws++; g_gc.last_draw = k;
    }
  }
  if (!g_gc.n || g_gc.bytes > kGcAllBytes) return g_gc.n ? gc_no(5, w, h) : NO;   // nothing written: nothing to compare
  for (uint32_t i = 0; i < g_gc.n; i++) for (int run = 0; run < 2; run++) {
    if (g_gc_buf[i][run] && g_gc_buf[i][run].length >= g_gc.part[i].bytes) continue;
    uint64_t cap = 1u << 16; while (cap < g_gc.part[i].bytes) cap <<= 1;
    id<MTLBuffer> nb = [d->device newBufferWithLength:cap options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
    if (!nb) return gc_no(6, w, h);
    if (g_gc_buf[i][run]) { if (!g_gc_old) g_gc_old = [NSMutableArray new]; [g_gc_old addObject:g_gc_buf[i][run]]; }
    g_gc_buf[i][run] = nb;
    resident_ensure(d, (id<MTLAllocation>)nb, XN_LEDGER_UPLOAD_RING);
  }
  for (uint32_t i = 0; i < g_gc.n; i++) if (!g_gc.part[i].tex) { uint64_t at0 = 0; if (!buffer(d, g_gc.part[i].va, g_gc.part[i].bytes, &at0)) return gc_no(7, w, h); }
  g_gc.w = w; g_gc.h = h; g_gc.mode = mode; g_gc.f3d = xnProf3dFrame();
  uint32_t kind = 0; while (kind < kGcKinds && g_gc_kind[kind].pipe != pipe0) kind++;
  if (kind == kGcKinds) { const ExecObject *o0 = pipe0 ? execObject(pipe0) : NULL; kind = g_gc_kinds++ % kGcKinds; g_gc_kind[kind] = (__typeof__(g_gc_kind[0])){.pipe = pipe0, .key32 = o0 ? o0->key32 : 0u}; }
  g_gc.kind = kind; g_gc.plain = __atomic_load_n(&g_xn_shader_alt, __ATOMIC_RELAXED) == 0u;
  g_gc.layers_first = mode != 3u && (g_gc_kind[kind].turn++ & 1u) == 0u; g_gc.second_layers = mode != 3u && !g_gc.layers_first;
  g_gc.listed = YES; last_pipe = pipe0; other_waits = NO;
  g_gc.lay_draws = 0u; g_gc.lay_mark = atomic_load_explicit(&g_gl_draws[0], memory_order_relaxed);   // xn_grid_layers.inc: draws in layers so far; only this thread draws
  *layers_first = g_gc.layers_first;
  return YES;
}
static uint32_t gc_plant(const ExecStream *s, uint32_t from, uint32_t to) { (void)s; (void)from; (void)to; return g_gc.listed && g_gc.mode == 2u && g_gc.draws ? g_gc.last_draw : UINT32_MAX; }
// The listed memory as it is now, into the copies of `run`, behind everything encoded so far.
static void gc_copy(__unsafe_unretained ExecMetal *d, int run) {
  d->pendingForBlit |= kAll; point(d);
  for (uint32_t i = 0; i < g_gc.n; i++) {
    const GcPart *p = &g_gc.part[i]; id<MTLBuffer> to = g_gc_buf[i][run];
    if (p->tex) {
      id<MTLTexture> t = texture_mat(d, p->tex); if (!t) continue;
      const uint64_t row = (uint64_t)p->w * p->bpp;
      [need_stage(d, MTLStageBlit) copyFromTexture:t sourceSlice:p->slice sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(p->w, p->h, p->depth)
                                          toBuffer:to destinationOffset:0 destinationBytesPerRow:row destinationBytesPerImage:row * p->h];
    } else {
      uint64_t at0 = 0; id<MTLBuffer> b0 = buffer(d, p->va, p->bytes, &at0); if (!b0) continue;
      [need_stage(d, MTLStageBlit) copyFromBuffer:b0 sourceOffset:at0 toBuffer:to destinationOffset:0 size:p->bytes];
    }
  }
}
// After the pass: its memory copied, the pass once more the other way, its memory copied again. render() has ended the first encoder (a pass without a target is never kept open).
static void gc_runs(__unsafe_unretained ExecMetal *d, const ExecStream *s, MTL4RenderPassDescriptor *q, uint32_t from, uint32_t to, uint32_t w, uint32_t h, BOOL use_direct_ind, uint64_t clamped_base, uint32_t n, BOOL layers_first) {
  if (!g_gc.listed || !d->f || d->f->encodeFailed) { g_gc.listed = NO; return; }
  g_gc.listed = NO; g_gc.layers = n;
  (void)layers_first;
  const uint64_t lay_first = atomic_load_explicit(&g_gl_draws[0], memory_order_relaxed);
  if (g_gc.layers_first) g_gc.lay_draws = (uint32_t)(lay_first - g_gc.lay_mark);   // the first run was the layered one
  gc_copy(d, 0);
  shut(d);
  d->pendingForGeom |= kAll; d->pendingForFrag |= kAll;
  MTL4RenderPassDescriptor *q2 = [q copy];
  q2.depthAttachment.texture = nil; q2.renderTargetArrayLength = 0;   // what the first run's way put there
  BOOL depth = NO; uint32_t n2 = 0u;
  if (g_gc.second_layers && !(n2 = gridLayersPass(d, q2, n, w, h, &depth))) return;   // no depth image for the layers: no second run, nothing to compare
  id<MTL4RenderCommandEncoder> r = [d->f->commands renderCommandEncoderWithDescriptor:q2];
  if (!r) { note_encoder_fail(d, "render encoder, the grid pass once more"); return; }
  (void)first_render(d, r, YES);
  d->rdBounded = NO;
  d->gridLayerEnc = n2 ? (id)r : nil; d->gridLayerN = n2; d->gridLayerDepth = depth;
  render_draws(d, r, s, from, to, w, h, use_direct_ind, clamped_base);
  d->gridLayerEnc = nil; d->gridLayerN = 0u; d->gridLayerDepth = NO;
  if (g_gc.second_layers) g_gc.lay_draws = (uint32_t)(atomic_load_explicit(&g_gl_draws[0], memory_order_relaxed) - lay_first);
  [r endEncoding];
  gc_copy(d, 1);
  shut(d);
  d->pendingForGeom |= kAll; d->pendingForFrag |= kAll; d->pendingForDisp |= kAll; d->pendingForBlit |= kAll;   // whatever comes next waits for all of this
  g_gc.ticket = d->f->ticket; g_gc.busy = YES;
  atomic_fetch_add_explicit(&g_gc_taken, 1, memory_order_relaxed);
}
// The copies of a finished check, compared. Called before the next pass is looked at.
static void gc_read(__unsafe_unretained ExecMetal *d) {
  if (!g_gc.busy || execEnded(d->e) < g_gc.ticket) return;
  g_gc.busy = NO;
  uint64_t differ = 0, first_at = 0; uint32_t first_part = UINT32_MAX, bufs = 0, imgs = 0; unsigned was = 0, is = 0;
  for (uint32_t i = 0; i < g_gc.n; i++) {
    const GcPart *p = &g_gc.part[i]; const uint8_t *a = g_gc_buf[i][0].contents, *b = g_gc_buf[i][1].contents;
    if (p->tex) imgs++; else bufs++;
    if (!memcmp(a, b, (size_t)p->bytes)) continue;
    for (uint64_t k = 0; k < p->bytes; k++) if (a[k] != b[k]) { if (!differ++) { first_part = i; first_at = k; was = a[k]; is = b[k]; } }
  }
  const uint32_t m = g_gc.mode & 3u;
  const BOOL flat = m == 1u && !g_gc.lay_draws;
  if (flat) atomic_fetch_add_explicit(&g_gc_flat, 1, memory_order_relaxed);
  if (m == 1u && g_gc.plain) { atomic_fetch_add_explicit(&g_gc_plain[0], 1, memory_order_relaxed); if (differ) atomic_fetch_add_explicit(&g_gc_plain[1], 1, memory_order_relaxed); }
  const uint64_t done = atomic_fetch_add_explicit(&g_gc_read[m], 1, memory_order_relaxed) + 1u;
  if (m == 1u) { atomic_fetch_add_explicit(&g_gc_first[g_gc.layers_first ? 0 : 1], 1, memory_order_relaxed); g_gc_kind[g_gc.kind].first[g_gc.layers_first ? 0 : 1]++; g_gc_kind[g_gc.kind].differ += differ != 0; }
  if (differ) { atomic_fetch_add_explicit(&g_gc_differ[m], 1, memory_order_relaxed); if (m == 1u) atomic_fetch_add_explicit(&g_gc_bytes_differ, differ, memory_order_relaxed); }
  static _Atomic uint32_t flat_said;
  if (!differ && done > 16u && !(flat && atomic_fetch_add(&flat_said, 1) < 4u)) return;
  static _Atomic uint32_t lines;
  if (differ && atomic_fetch_add(&lines, 1) >= 200u) return;
  const char *const first = g_gc.layers_first ? "in layers" : "as always", *const second = g_gc.second_layers ? "in layers" : "as always";
  fprintf(stderr, "[GRID_CHECK] f3d=%llu mode %u pass %ux%u (first pipeline %08x), %u draws, %u layers: first %s%s, then %s: %u buffers and %u images, %llu bytes: the second run changed %llu bytes%s",
          (unsigned long long)g_gc.f3d, m, g_gc.w, g_gc.h, g_gc_kind[g_gc.kind].key32, g_gc.draws, g_gc.layers, first, m == 2u ? " without its last draw (planted)" : "", second, bufs, imgs,
          (unsigned long long)g_gc.bytes, (unsigned long long)differ, differ ? (m == 2u ? ", noticed" : ": DIFFERENT") : ", the same");
  if (m != 3u) fprintf(stderr, "; %u draws of the layered run went into layers%s%s", g_gc.lay_draws, flat ? ": NONE, THIS CHECK PROVES NOTHING" : "", g_gc.plain ? "; SHADER_ALT 0" : "");
  if (differ && first_part < g_gc.n) {
    const GcPart *p = &g_gc.part[first_part];
    if (p->tex) fprintf(stderr, "; first in image %u slice %u (%ux%ux%u, %u bytes a pixel) at byte %llu: %02x became %02x", p->tex, p->slice, p->w, p->h, p->depth, p->bpp, (unsigned long long)first_at, was, is);
    else fprintf(stderr, "; first in the buffer at 0x%llx (%llu bytes) at byte %llu: %02x became %02x", (unsigned long long)p->va, (unsigned long long)p->bytes, (unsigned long long)first_at, was, is);
  }
  fputc('\n', stderr);
}
static void gc_summary(void) {
  uint64_t no = 0; for (unsigned k = 0; k < kGcWhy; k++) no += atomic_load(&g_gc_no[k]);
  const uint64_t taken = atomic_load(&g_gc_taken);
  if (!taken && !no) return;
  const uint64_t r1 = atomic_load(&g_gc_read[1]), r2 = atomic_load(&g_gc_read[2]), r3 = atomic_load(&g_gc_read[3]);
  fprintf(stderr, "[GRID_CHECK] SUM: passes drawn both ways %llu, read %llu (layers first %llu, as always first %llu), DIFFERENT %llu (%llu bytes); planted fault: %llu, noticed %llu; "
                  "control, twice as always: %llu, different %llu; not read before the end %llu; not covered %llu\n",
          (unsigned long long)taken, (unsigned long long)r1, (unsigned long long)atomic_load(&g_gc_first[0]), (unsigned long long)atomic_load(&g_gc_first[1]),
          (unsigned long long)atomic_load(&g_gc_differ[1]), (unsigned long long)atomic_load(&g_gc_bytes_differ), (unsigned long long)r2, (unsigned long long)atomic_load(&g_gc_differ[2]),
          (unsigned long long)r3, (unsigned long long)atomic_load(&g_gc_differ[3]),
          (unsigned long long)(taken - r1 - r2 - r3), (unsigned long long)no);
  fprintf(stderr, "[GRID_CHECK] checks whose layered run had no draw in layers: %llu of %llu%s\n", (unsigned long long)atomic_load(&g_gc_flat), (unsigned long long)r1,
          atomic_load(&g_gc_flat) ? ": THOSE PROVE NOTHING" : "");
  fprintf(stderr, "[GRID_CHECK] of them with SHADER_ALT 0 (the usual run without changed copies): read %llu, DIFFERENT %llu\n", (unsigned long long)atomic_load(&g_gc_plain[0]), (unsigned long long)atomic_load(&g_gc_plain[1]));
  for (unsigned k = 0; k < kGcKinds; k++) if (g_gc_kind[k].first[0] + g_gc_kind[k].first[1])
    fprintf(stderr, "[GRID_CHECK] the pass whose first pipeline is %08x: layers first %llu, as always first %llu, DIFFERENT %llu\n", g_gc_kind[k].key32, (unsigned long long)g_gc_kind[k].first[0],
            (unsigned long long)g_gc_kind[k].first[1], (unsigned long long)g_gc_kind[k].differ);
  for (unsigned k = 0; k < kGcWhy; k++) if (atomic_load(&g_gc_no[k])) fprintf(stderr, "[GRID_CHECK] not covered %llu times: %s\n", (unsigned long long)atomic_load(&g_gc_no[k]), kGcNames[k]);
}
