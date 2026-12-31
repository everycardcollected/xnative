// Part of exec_metal.m. "set GRID_LAYERS n" (2 to 16; 0, the start value, is off). The game sorts lamps and fog shapes into a grid by
// drawing every volume into a tiny pass without any target, one pixel a cell (35x20), and the pixel shader sets bits and smallest/largest
// A single core handles each tile, so spread the grid over layers to use more cores.
// The vertex shader chooses the layer by adding the triangle and instance numbers modulo the layer count.
// Every layer writes the same pixels using atomic OR, minimum, maximum or a constant, so the order does not matter.
// XNATIVE_GRID_LAYERS=n is the start value; the pipelines always get their layered form (gfx_pso.c gridLayersStage).
// Which pipeline a draw of such a pass takes (render_draws): the layered form of the pipeline it would draw with: the pipeline itself,
// the version of it made for one class of bindings, or its fallback. A changed copy of the match set or of SHADER_ALT is not asked for in
// a layered draw: a copy is made of the usual vertex library and names no layer, so no triangle would leave layer 0.
// A draw whose pipeline version has no layered form is drawn as always inside the layered pass: it lands in layer 0, with the same
// writes. The first such draw of each kind is named in the log with its reason, and all are counted at the end. xn_grid_check.inc checks
// that both ways leave the same memory.
uint32_t g_xn_grid_layers, g_xn_grid_check;
__attribute__((constructor)) static void grid_layers_env(void) {
  const char *v = getenv("XNATIVE_GRID_LAYERS");
  const long n = v && *v ? strtol(v, NULL, 10) : 0;
  if (n >= 2 && n <= 16) g_xn_grid_layers = (uint32_t)n;
}
static BOOL gridTiles(const ExecPass *p) { if (p->depth.texture || p->stencil.texture) return NO; for (int k = 0; k < 8; k++) if (p->color[k].texture) return NO; return YES; }   // a pass without any target
enum { kGlWhy = 8 };
static _Atomic uint64_t g_gl_passes, g_gl_draws[2], g_gl_volumes, g_gl_no[kGlWhy];   // passes drawn in layers; their draws: in layers, as always (layer 0); volumes in layers; passes kept as always, by reason
static _Atomic uint32_t g_gl_made, g_gl_failed;                                       // pipelines with a layered form, and those whose layered form Metal refused
enum { kGlStay = 5 };
static _Atomic uint64_t g_gl_stay[kGlStay], g_gl_volumes_stay;                        // draws of layered passes left in layer 0, by reason; their volumes
static const char *const kGlStayNames[kGlStay] = {"its pipeline has no layered form", "the version of its pipeline made for one class of bindings draws it, and that one has no layered form",
                                                  "the version of its pipeline with facts draws it, and that one has no layered form", "its fallback pipeline draws it, and that one has no layered form",
                                                  "a pipeline this file does not know draws it"};
static const char *const kGlNames[kGlWhy] = {"larger than 256x256", "a target or layers of its own", "mesh shaders", "not drawn by touch",
                                             "a pipeline without a layered form (not a grid shader)", "no depth image", "no draws",
                                             "a depth bounds test"};
static uint32_t gridLayersNo(unsigned why, uint32_t w, uint32_t h) {   // says each reason once: a switch that silently does nothing looks like "no gain"
  static _Atomic uint32_t said;
  atomic_fetch_add_explicit(&g_gl_no[why], 1, memory_order_relaxed);
  if (!(atomic_fetch_or(&said, 1u << why) >> why & 1u)) fprintf(stderr, "[GRID_LAYERS] not used for a pass of %ux%u: %s\n", w, h, kGlNames[why]);
  return 0u;
}
// How many layers the passes of [from, to) are drawn in: n, or 0 for the usual pass. Every pass without any target, every draw by touch with a pipeline that has a layered form.
static uint32_t gridLayersOf(const ExecStream *s, uint32_t from, uint32_t to, uint32_t w, uint32_t h, uint32_t n) {
  if (n < 2u || n > 16u) return 0u;
  if (!w || !h || w > 256u || h > 256u) return gridLayersNo(0, w, h);
  uint32_t draws = 0;
  for (uint32_t i = from; i < to; i++) {
    if (s->ops[i].op != EXEC_OP_PASS) continue;
    const ExecPass *p = &s->passes[s->ops[i].at]; if (!gridTiles(p) || p->layers > 1) return gridLayersNo(1, w, h);
    for (uint32_t k = p->first_draw; k < p->first_draw + p->draws; k++) {
      const ExecDraw *x = &s->draws[k]; const ExecObject *o = execObject(x->pipeline);
      if (x->flags & EXEC_DRAW_MESH) return gridLayersNo(2, w, h);
      if (!execTopoWide(s->rasters[x->raster].topology)) return gridLayersNo(3, w, h);
      if (!o || !o->grid_layers) return gridLayersNo(4, w, h);
      const ExecRaster *m = &s->rasters[x->raster];
      if (m->depth_bounds[0] != 0 || m->depth_bounds[1] != 1) return gridLayersNo(7, w, h);   // the depth image of the layers holds nothing a test could go by
      draws++;
    }
  }
  return draws ? n : gridLayersNo(6, w, h);
}
// Gives the pass its n layers. YES: with the depth image (the draws then take gridLayerState: every pixel passes, nothing is written, as without a depth image). An image for
// each n is made once and kept: a pass that is still on its way to the GPU may hold the one of another n.
static uint32_t gridLayersPass(__unsafe_unretained ExecMetal *d, MTL4RenderPassDescriptor *q, uint32_t n, uint32_t w, uint32_t h, BOOL *depth) {
  *depth = NO;
  {
    if (!d->gridLayerState) {
      MTLDepthStencilDescriptor *z = [MTLDepthStencilDescriptor new]; z.depthCompareFunction = MTLCompareFunctionAlways; z.depthWriteEnabled = NO;
      d->gridLayerState = [d->device newDepthStencilStateWithDescriptor:z];
    }
    if (!d->gridLayerTex[n] && d->gridLayerState) {
      MTLTextureDescriptor *t = [MTLTextureDescriptor new];
      t.textureType = MTLTextureType2DArray; t.pixelFormat = MTLPixelFormatDepth16Unorm; t.width = 256; t.height = 256; t.arrayLength = n; t.mipmapLevelCount = 1;
      t.usage = MTLTextureUsageRenderTarget; t.storageMode = MTLStorageModePrivate;
      d->gridLayerTex[n] = [d->device newTextureWithDescriptor:t];
      if (d->gridLayerTex[n]) resident_ensure(d, (id<MTLAllocation>)d->gridLayerTex[n], XN_LEDGER_PIPELINE);
    }
    if (!d->gridLayerTex[n] || !d->gridLayerState) return gridLayersNo(5, w, h);
    q.depthAttachment.texture = d->gridLayerTex[n]; q.depthAttachment.loadAction = MTLLoadActionDontCare; q.depthAttachment.storeAction = MTLStoreActionDontCare;
    *depth = YES;
  }
  q.renderTargetArrayLength = n;
  const uint64_t c = atomic_fetch_add_explicit(&g_gl_passes, 1, memory_order_relaxed) + 1u;
  if (c == 1u || c == 4096u) fprintf(stderr, "[GRID_LAYERS] a pass of %ux%u is drawn in %u layers, %s, %llu so far\n", w, h, n, *depth ? "with a depth image nobody writes" : "without any target", (unsigned long long)c);
  return n;
}
// Which version of pipeline o a draw took: 0 itself, 1 the one made for a class of bindings, 2 the one with facts, 3 the fallback, 4 none of these.
static unsigned gridLayersKind(const ExecObject *o, const ExecObject *draw_pipe) {
  if (draw_pipe == o) return 0u;
  ExecNbPipeState *const st = (ExecNbPipeState *)o->nb_state;
  ExecHandle h = o->fallback_pipe;
  if (h && execObject(h) == draw_pipe) return 3u;
  if (st) {
    if ((h = atomic_load_explicit(&st->fallback_pipe, memory_order_acquire)) && execObject(h) == draw_pipe) return 3u;
    if ((h = atomic_load_explicit(&st->text_pipe, memory_order_acquire)) && execObject(h) == draw_pipe) return 2u;
    if ((h = atomic_load_explicit(&st->spec_pipe, memory_order_acquire)) && execObject(h) == draw_pipe) return 1u;
  }
  return 4u;
}
// A draw of a pass with layers: counted; the first one in layers and the first one of each reason that stays in layer 0 are said, so that no game ends without the answer.
static void gridLayersNote(BOOL layered, uint32_t instances, const ExecObject *o, const ExecObject *draw_pipe, ExecHandle handle, uint32_t layers, uint32_t w, uint32_t h) {
  const unsigned kind = gridLayersKind(o, draw_pipe);
  if (layered) {
    atomic_fetch_add_explicit(&g_gl_volumes, instances, memory_order_relaxed);
    if (!atomic_fetch_add_explicit(&g_gl_draws[0], 1, memory_order_relaxed))
      fprintf(stderr, "[GRID_LAYERS] f3d=%llu the first draw in layers: pipeline %u (%08x, vertex shader %016llx)%s, %u volumes over %u layers of a pass of %ux%u\n", (unsigned long long)xnProf3dFrame(),
              handle, o->key32, (unsigned long long)o->guest_geom, kind == 1u ? ", its version for one class of bindings" : kind == 3u ? ", its fallback" : kind ? ", another version of it" : "", instances, layers, w, h);
    return;
  }
  atomic_fetch_add_explicit(&g_gl_draws[1], 1, memory_order_relaxed);
  atomic_fetch_add_explicit(&g_gl_volumes_stay, instances, memory_order_relaxed);
  if (!atomic_fetch_add_explicit(&g_gl_stay[kind], 1, memory_order_relaxed))
    fprintf(stderr, "[GRID_LAYERS] f3d=%llu a draw of a pass of %ux%u in %u layers STAYS IN LAYER 0: pipeline %u (%08x, vertex shader %016llx), drawn with %08x: %s\n", (unsigned long long)xnProf3dFrame(), w, h, layers,
            handle, o->key32, (unsigned long long)o->guest_geom, draw_pipe->key32, kGlStayNames[kind]);
}
// The second pipeline of one that sorts volumes into the grid: its own stages as it plays them (`base`), but the vertex program that names a layer for each triangle, and its
// topology stated, as Metal asks of a pipeline that draws into layers. Retained to the end of the program. NULL: Metal refused it, and the pipeline draws as always.
static void *gridLayersPipe(__unsafe_unretained ExecMetal *d, const CacheDesc *base, const ExecPipelineDesc *x, BOOL has_copy) {
  CacheDesc c = *base; char why[160] = ""; CacheOutcome co = CACHE_OUTCOME_FAIL;
  c.vertex = (CacheStage){x->layers_lib, x->layers_bytes, NULL}; c.topology = (uint32_t)MTLPrimitiveTopologyClassTriangle;
  void *const p = cachePipelineEx(d->cache, &c, &co, why);
  if (!p) {
    atomic_fetch_add(&g_gl_failed, 1);
    fprintf(stderr, "[GRID_LAYERS] NO layered form of pipeline %016llx pixel %016llx: %s\n", (unsigned long long)x->guest_hash[0], (unsigned long long)x->guest_hash[1], why);
    return NULL;
  }
  resident_ensure(d, (__bridge id<MTLAllocation>)p, XN_LEDGER_PIPELINE);
  if (atomic_fetch_add(&g_gl_made, 1) < 24u)
    fprintf(stderr, "[GRID_LAYERS] pipeline %016llx pixel %016llx has a layered form (%s)%s%s\n", (unsigned long long)x->guest_hash[0], (unsigned long long)x->guest_hash[1], co == CACHE_OUTCOME_COMPILED ? "compiled now" : "from the cache",
            x->nb_is_specialized ? ": the version for one class of bindings" : x->ngeom_bind_slots || x->npixel_bind_slots || x->msc_abi ? "" : ": a version without bind slots (the fallback)",
            has_copy ? "; a changed copy of it (match set, SHADER_ALT) is not used in a layered draw" : "");
  return (void *)CFRetain(p);
}
static void gc_summary(void);   // xn_grid_check.inc
static void gridLayersSummary(void) {
  uint64_t no = 0; for (unsigned k = 0; k < kGlWhy; k++) no += atomic_load(&g_gl_no[k]);
  if (!atomic_load(&g_gl_made) && !atomic_load(&g_gl_failed) && !no && !atomic_load(&g_gl_passes)) return;   // never asked for
  fprintf(stderr, "[GRID_LAYERS] passes drawn in layers %llu; their draws: in layers %llu (%llu volumes), as always in layer 0 %llu; pipelines with a layered form %u, refused by Metal %u\n",
          (unsigned long long)atomic_load(&g_gl_passes), (unsigned long long)atomic_load(&g_gl_draws[0]), (unsigned long long)atomic_load(&g_gl_volumes), (unsigned long long)atomic_load(&g_gl_draws[1]),
          atomic_load(&g_gl_made), atomic_load(&g_gl_failed));
  fprintf(stderr, "[GRID_LAYERS] volumes of those draws: in layers %llu, left in layer 0 %llu\n", (unsigned long long)atomic_load(&g_gl_volumes), (unsigned long long)atomic_load(&g_gl_volumes_stay));
  for (unsigned k = 0; k < kGlStay; k++)
    if (atomic_load(&g_gl_stay[k])) fprintf(stderr, "[GRID_LAYERS] draws left in layer 0: %llu, %s\n", (unsigned long long)atomic_load(&g_gl_stay[k]), kGlStayNames[k]);
  for (unsigned k = 0; k < kGlWhy; k++)
    if (atomic_load(&g_gl_no[k])) fprintf(stderr, "[GRID_LAYERS] passes without a target kept as always: %llu, %s\n", (unsigned long long)atomic_load(&g_gl_no[k]), kGlNames[k]);
  gc_summary();
}
