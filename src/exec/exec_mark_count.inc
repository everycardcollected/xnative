// Part of exec_metal.m, behind xn_live_parts.inc: `set MARK_SAVE 2`, see exec_mark_save.inc. Measuring only.
enum { MS_SAMPLES = 8192 };
static __strong id<MTLBuffer> g_ms_samples; static __strong id<MTLDepthStencilState> g_ms_always; static uint32_t g_ms_sample_n;
static id<MTLBuffer> ms_samples(ExecMetal *d) {
  if (!g_ms_samples) {
    g_ms_samples = [d->device newBufferWithLength:MS_SAMPLES * 8u options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
    MTLDepthStencilDescriptor *z = [MTLDepthStencilDescriptor new];
    z.depthCompareFunction = MTLCompareFunctionAlways; z.depthWriteEnabled = NO;
    g_ms_always = [d->device newDepthStencilStateWithDescriptor:z];
    if (!g_ms_samples || !g_ms_always) { execFault(d->e, "device-lost", "no memory for MARK_SAVE 2"); abort(); }
    memset(g_ms_samples.contents, 0, MS_SAMPLES * 8u);
    resident_ensure(d, g_ms_samples, XN_LEDGER_PIPELINE);
  }
  return g_ms_samples;
}
// The corners of one draw and what LIVE_PARTS keeps of them.
static void ms_live(__unsafe_unretained ExecMetal *d, const ExecStream *s, const ExecBind *b, const ExecDraw *x, const ExecObject *o, BOOL fits) {
  struct { uint32_t number, key, corners, live, runs, fits, stencil, pad; } w = {.key = o->key32, .corners = x->count[0] * x->instances, .live = x->count[0] * x->instances, .fits = fits, .stencil = o->stencil_test};
  if (s->upload && b->pixel.user_words >= 14u && b->pixel.user_at + 56u <= s->upload_bytes) memcpy(&w.number, (const uint8_t *)s->upload + b->pixel.user_at + 52u, 4);
  if (o->parts) {
    uint32_t run[LIVE_RUNS + 1][2]; const uint32_t was = t_live_force;
    t_live_force = 2u;   // the live ranges, whatever was asked for
    w.runs = live_parts(d, s, b, x, fits, run);
    t_live_force = was;
    if (w.runs) { w.live = 0; for (uint32_t k = 0; k < w.runs; k++) w.live += (run[k][1] - run[k][0]) * 3u; }
  }
  ms_copy(d, "live", &w, sizeof w);
}
static const void *ms_draw(__unsafe_unretained ExecMetal *d, const ExecStream *s, const ExecBind *b, const ExecDraw *x, const ExecObject *o, id<MTL4RenderCommandEncoder> r, BOOL fits) {
  (void)ms_samples(d);
  [r setDepthStencilState:g_ms_always];
  if (g_ms_sample_n >= MS_SAMPLES) { [r setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0]; return (__bridge const void *)g_ms_always; }
  const uint32_t at = g_ms_sample_n++;   // each place is used once a session: nothing has to be cleared
  [r setVisibilityResultMode:MTLVisibilityResultModeCounting offset:8ull * at];
  ms_live(d, s, b, x, o, fits);
  ms_rec(d, "samples", at, 8u, (const uint8_t *)g_ms_samples.contents + 8ull * at, 0);
  return (__bridge const void *)g_ms_always;
}
