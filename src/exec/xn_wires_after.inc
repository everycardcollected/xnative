// Part of exec_metal.m, included in two parts. "set WIRES 3": the game's overhead wires left out of the picture that goes into the
// upscaler, and laid over what comes out of it, at the output's size. Why: a wire is thinner than a drawn pixel, so in the drawn picture
// it is a row of dots, and the upscaler smears those as the camera moves.
// 1. render(): the wire draws of the main view are left out of their pass. When that pass has ended they are drawn from the same stream,
//    arguments and memory into an image of our own, as large as the output: how much of a pixel the wire covers (worked out from the
//    distance to its middle, with a soft edge of a pixel) and the depth of the nearest wire.
//    The wire shader removes the shift recorded in the camera constants for this picture.
// 2. After the upscaler: one pass over the output that darkens it by the covered share, less where the drawn depth is in front. Darkness
//    is a share of what is behind, so light and night follow by themselves.
// While something is missing (pipelines still being made, no upscaler yet, another size) the game's own wires are drawn as always.
#ifndef XN_WIRES_AFTER_HEAD
#define XN_WIRES_AFTER_HEAD
enum { WA_JOBS = 4 };
#define WA_GEOM 0xfbaaa546233fbd52ull
#define WA_PIXEL 0xb62eddf5a86df7e7ull
#include <simd/simd.h>
typedef struct { const ExecStream *s; uint32_t from, to; BOOL direct; uint64_t args; } WaJob;
static struct {   // the encoding thread's, but for `state`
  _Atomic int state;                        // 0 not asked for, 1 being made, 2 ready, 3 does not work here
  id<MTLRenderPipelineState> draw, over[4]; MTLPixelFormat over_fmt[4]; id<MTLFunction> vs, fs[4];   // over: by kind of depth, 2 and 3 count (WIRES_COUNT)
  id<MTLComputePipelineState> guide; XnFgCamMat cam; uint64_t cam_seq;   // the camera of the last picture frame generation got
  dispatch_data_t own; uint64_t own_plan;   // our translator's library, and the table of bindings it reads (execWireShader)
  id<MTLDepthStencilState> depth; id<MTLTexture> cover;     // x how much of the pixel is covered, y the depth of the nearest wire
  uint32_t rw, rh, ow, oh;                  // the last upscale: from, to
  WaJob job[WA_JOBS]; uint32_t n; BOOL drawn;   // drawn: the image holds wires of the picture being made
  uint64_t guided, passes, draws, unbound, laid, not_laid, kept;
} g_wa;
static _Thread_local uint32_t t_wa;         // render_draws: 1 leaves the wires out, 2 draws nothing else
static void wa_flush(__unsafe_unretained ExecMetal *d);
static BOOL wa_wants(__unsafe_unretained ExecMetal *d, const ExecStream *s, uint32_t from, uint32_t to);
static void wa_note(const ExecStream *s, uint32_t from, uint32_t to, BOOL direct, uint64_t args);
#else
uint32_t g_xn_wires_dark = 150u, g_xn_wires_left = 15u;   // 150: at 100 far wires are paler than in the game's own picture; "set
                                                          // WIRES_DARK", "set WIRES_LEFT", in percent: the covered share times this; what
                                                          // is left of the light behind a wire that covers all of a pixel
uint32_t g_xn_wires_guide = 1u;   // "set WIRES_GUIDE": 1 tells frame generation where the wires are and how they move
// "set WIRES_COUNT 1" or XNATIVE_WIRES_COUNT=1, for the picture check of a version (tools/picture): how many pixels of each picture the wires really darken, for a pass that
// runs and lays over the picture may still show nothing. The GPU counts into a place of its own for each picture, which is read WA_BEHIND pictures later.
uint32_t g_xn_wires_count;
__attribute__((constructor)) static void wires_count_env(void) { const char *v = getenv("XNATIVE_WIRES_COUNT"); if (v && !strcmp(v, "1")) g_xn_wires_count = 1u; }
enum { WA_RING = 64, WA_BEHIND = 48, WA_SEEN = 200 };   // WA_SEEN: pixels from which wires count as visible
typedef struct { uint64_t judged, seen, covered, pixels; uint32_t most; } WaCount;
static struct { id<MTLBuffer> buf; uint64_t at, blind, draws; uint32_t width[WA_RING]; WaCount all, last; } g_wac;   // blind: pictures whose top row was not counted in full
static void wa_count_line(void) {
  const WaCount *const a = &g_wac.all, *const b = &g_wac.last; const uint64_t n = MAX(b->judged, 1u);
  fprintf(stderr, "[WIRES] 3: COUNT f3d=%llu: wires visible in %llu of %llu pictures, %llu pixels each, %u at most; counter wrong in %llu; the last %llu: visible in %llu, each %llu draws, %llu pixels covered, %llu darkened\n", (unsigned long long)xnProf3dFrame(),
          (unsigned long long)a->seen, (unsigned long long)a->judged, (unsigned long long)(a->judged ? a->pixels / a->judged : 0), a->most, (unsigned long long)g_wac.blind, (unsigned long long)b->judged, (unsigned long long)b->seen,
          (unsigned long long)((g_wa.draws - g_wac.draws) / n), (unsigned long long)(b->covered / n), (unsigned long long)(b->pixels / n));
  g_wac.draws = g_wa.draws; g_wac.last = (WaCount){0};
}
// The place for this picture's three counts (wire_count); 0: none.
static uint64_t wa_count(__unsafe_unretained ExecMetal *d, uint32_t width) {
  if (!g_wac.buf) {
    g_wac.buf = [d->device newBufferWithLength:WA_RING * 16u options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
    if (!g_wac.buf) return 0;
    memset(g_wac.buf.contents, 0, WA_RING * 16u); resident(d, g_wac.buf, XN_LEDGER_EXEC_MISC);
  }
  if (g_wac.at >= WA_BEHIND) {
    const uint32_t k = (uint32_t)((g_wac.at - WA_BEHIND) % WA_RING); uint32_t *const n = (uint32_t *)g_wac.buf.contents + 4u * k;
    const uint32_t covered = n[0], dark = n[1]; g_wac.blind += n[2] != g_wac.width[k]; memset(n, 0, 16);
    WaCount *const c[2] = {&g_wac.all, &g_wac.last};
    for (int i = 0; i < 2; i++) { c[i]->judged++; c[i]->seen += dark >= WA_SEEN; c[i]->covered += covered; c[i]->pixels += dark; c[i]->most = MAX(c[i]->most, dark); }
    if (g_wac.last.judged == 100u) wa_count_line();
  }
  const uint32_t k = (uint32_t)(g_wac.at++ % WA_RING);
  g_wac.width[k] = width;
  return g_wac.buf.gpuAddress + 16u * k;
}
static inline BOOL wa_own(const ExecObject *o) { const uint64_t plan = __atomic_load_n(&g_wa.own_plan, __ATOMIC_ACQUIRE); return o->wire && plan && o->geom_bind_plan_hash == plan; }   // our translator's program reads its arguments as this pipeline does
static inline BOOL wa_is(const ExecObject *o) {
  if (__builtin_expect(!o || o->guest_geom != WA_GEOM, 1)) return NO;
  if (wa_own(o)) return YES;
  const ShaderAltCell *const c = o->shader_alt[0];   // the row's thin form was made for these very bytes: so does ours fit
  return c && c->guest[1] == WA_PIXEL && __atomic_load_n(&c->want[SHADER_ALT_WIRES], __ATOMIC_RELAXED);
}
// Wires of the main view drawn the game's way although WIRES 3 is on: such a picture flashes between two that have ours. Counted for each pipeline change, not each draw.
static struct { uint64_t now, seen, unknown, early, pictures, said; } g_wo;   // now: in the picture being made; unknown: another pixel program than the one we know; early: pictures before the first of ours
static void wa_old(const ExecObject *o, uint32_t w, uint32_t h) {
  if (__atomic_load_n(&g_xn_wires, __ATOMIC_RELAXED) != 3u || w != g_wa.rw || h != g_wa.rh) return;
  const BOOL known = wa_is(o);
  if (known && t_wa == 1u) return;   // left out, drawn beside the picture
  g_wo.now++; g_wo.seen++; g_wo.unknown += !known;
}
static void wa_old_picture(void) {   // an upscaler runs: the picture is complete
  if (!g_wo.now) return;
  g_wo.now = 0;
  if (!g_wa.laid) { g_wo.early++; return; }
  g_wo.pictures++;
  if (g_wo.said++ < 20u) fprintf(stderr, "[WIRES] 3: OLD WAY in one picture, after %llu with ours\n", (unsigned long long)g_wa.laid);
}
static void wa_make(__unsafe_unretained ExecMetal *d) {
  char dir[1024] = "";
  dispatch_data_t const made = g_wa.own;
  if ((!made && !xnWireShaders(dir, sizeof dir)) || !d->execLib) { atomic_store(&g_wa.state, 3); fprintf(stderr, "[WIRES] 3: no folder with its shader, nothing changes\n"); return; }
  atomic_store(&g_wa.state, 1);
  NSString *const path = [@(dir) stringByAppendingString:@"/after/ef40bf5104dfec9c.metallib"];
  id<MTLLibrary> const own = d->execLib; id<MTLDevice> const dev = d->device; ExecMetal *const keep = d;
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ @autoreleasepool {
    NSError *err = nil; id<MTLRenderPipelineState> p = nil;
    id<MTLLibrary> const lib = made ? [dev newLibraryWithData:made error:&err] : [dev newLibraryWithURL:[NSURL fileURLWithPath:path] error:&err];
    id<MTLFunction> const ms = [lib newFunctionWithName:@"main0"], fs = [own newFunctionWithName:@"wire_cover_fs"];
    if (ms && fs) {
      MTLMeshRenderPipelineDescriptor *const q = [MTLMeshRenderPipelineDescriptor new];
      q.meshFunction = ms; q.fragmentFunction = fs; q.maxTotalThreadsPerMeshThreadgroup = 128;
      MTLRenderPipelineColorAttachmentDescriptor *const c = q.colorAttachments[0];   // the most covered and the nearest wire of a pixel (depth is 1 near, 0 far)
      c.pixelFormat = MTLPixelFormatRG16Float; c.blendingEnabled = YES; c.rgbBlendOperation = c.alphaBlendOperation = MTLBlendOperationMax;
      c.sourceRGBBlendFactor = c.destinationRGBBlendFactor = c.sourceAlphaBlendFactor = c.destinationAlphaBlendFactor = MTLBlendFactorOne;
      p = [dev newRenderPipelineStateWithMeshDescriptor:q options:MTLPipelineOptionNone reflection:nil error:&err];
    }
    if (p) resident_ensure(keep, (id<MTLAllocation>)p, XN_LEDGER_PIPELINE);
    g_wa.draw = p; g_wa.vs = [own newFunctionWithName:@"blit2d_vs"]; g_wa.fs[0] = [own newFunctionWithName:@"wire_over_fs_depth"]; g_wa.fs[1] = [own newFunctionWithName:@"wire_over_fs_float"];
    g_wa.fs[2] = [own newFunctionWithName:@"wire_count_fs_depth"]; g_wa.fs[3] = [own newFunctionWithName:@"wire_count_fs_float"];
    g_wa.depth = [dev newDepthStencilStateWithDescriptor:[MTLDepthStencilDescriptor new]];
    id<MTLFunction> const gf = [own newFunctionWithName:@"wire_guide"];
    g_wa.guide = gf ? [dev newComputePipelineStateWithFunction:gf error:&err] : nil;
    if (g_wa.guide) resident_ensure(keep, (id<MTLAllocation>)g_wa.guide, XN_LEDGER_PIPELINE);
    const BOOL ok = p && g_wa.guide && g_wa.vs && g_wa.fs[0] && g_wa.fs[1] && g_wa.fs[2] && g_wa.fs[3] && g_wa.depth;
    fprintf(stderr, "[WIRES] 3: %s%s%s\n", ok ? made ? "ready, with our translator's program" : "ready" : "DOES NOTHING, its pipeline could not be made: ", ok || !err ? "" : err.localizedDescription.UTF8String, ok ? "" : path.UTF8String);
    atomic_store_explicit(&g_wa.state, ok ? 2 : 3, memory_order_release);
  } });
}
// Before a pass is encoded. YES: its wires are to be left out and drawn by wa_after.
static BOOL wa_wants(__unsafe_unretained ExecMetal *d, const ExecStream *s, uint32_t from, uint32_t to) {
  BOOL found = NO;
  for (uint32_t i = from; i < to && !found; i++) if (s->ops[i].op == EXEC_OP_PASS) {
    const ExecPass *p = &s->passes[s->ops[i].at];
    if (!p->color[0].texture || p->layers > 1) continue;
    for (uint32_t k = p->first_draw; k < p->first_draw + p->draws && !found; k++) found = wa_is(execObject(s->draws[k].pipeline));
    if (found) {
      const ExecObject *t = execObject(p->color[0].texture);
      if (!t || at(t->width, p->color[0].level) != g_wa.rw || at(t->height, p->color[0].level) != g_wa.rh) { g_wa.kept++; return NO; }   // another view, or no upscaler ran yet
    }
  }
  if (!found) return NO;
  if (atomic_load_explicit(&g_wa.state, memory_order_acquire) == 0) wa_make(d);
  if (atomic_load_explicit(&g_wa.state, memory_order_acquire) != 2 || d->curHw != 0 || g_wa.n >= WA_JOBS || !g_wa.ow) { g_wa.kept++; return NO; }
  const MTLTextureUsage use = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
  if (!fg_ensure_tex(d, &g_wa.cover, MTLPixelFormatRG16Float, g_wa.ow, g_wa.oh, use, XN_LEDGER_METALFX)) { g_wa.kept++; return NO; }
  return YES;
}
static void wa_note(const ExecStream *s, uint32_t from, uint32_t to, BOOL direct, uint64_t args) { g_wa.job[g_wa.n++] = (WaJob){s, from, to, direct, args}; }
static void wa_times(__unsafe_unretained ExecMetal *d, id<MTL4RenderCommandEncoder> r, uint32_t key, uint32_t t[3], uint32_t w, uint32_t h, BOOL end) {   // the pass's line in the traces, as blit2d_render
  if (__builtin_expect(!(d->obsActive && d->f && d->f->obsAdmitted), 1)) return;
  if (!end) {
    t[0] = t[1] = UINT32_MAX; t[2] = d->f->obsNpasses++;
    if (d->obsWantTs) (void)obs_alloc_ts_pair(d, &t[0], &t[1]);
    XnObsPassBegin b; memset(&b, 0, sizeof b);
    b.struct_size = (uint32_t)sizeof b; b.flags = XN_OBS_PASS_BACKEND_GENERATED; b.ticket = d->f->ticket; b.queue = UINT32_MAX; b.pass_index = t[2]; b.kind = XN_OBS_PASS_KIND_BLIT; b.first_op = UINT32_MAX; b.width = w; b.height = h; b.rt_count = 1u;
    xnObserverHubPassBegin(execObserverHub(d->e), &d->f->obsTok, &b);
    if (t[0] != UINT32_MAX) [r writeTimestampWithGranularity:MTL4TimestampGranularityRelaxed afterStage:MTLRenderStageVertex intoHeap:cur_heap(d) atIndex:t[0]];
    return;
  }
  if (t[1] != UINT32_MAX) [r writeTimestampWithGranularity:MTL4TimestampGranularityRelaxed afterStage:MTLRenderStageFragment intoHeap:cur_heap(d) atIndex:t[1]];
  if (d->obsWantTs) obs_push_ts(d, t[2], t[0], t[1], t[0] == UINT32_MAX);
  XnObsPassEnd e; memset(&e, 0, sizeof e);
  e.struct_size = (uint32_t)sizeof e; e.flags = XN_OBS_PASS_BACKEND_GENERATED | (t[0] == UINT32_MAX ? XN_OBS_PASS_TS_DROPPED : 0u); e.ticket = d->f->ticket; e.queue = UINT32_MAX; e.pass_index = t[2];
  e.kind = XN_OBS_PASS_KIND_BLIT; e.kind_mask = 1u << XN_OBS_PASS_KIND_BLIT; e.first_op = UINT32_MAX; e.op_count = 1u; e.pipe_key32 = key; e.draws_or_disps = 1u; e.width = w; e.height = h; e.rt_count = 1u;
  e.start_ts_index = t[0] != UINT32_MAX ? (uint64_t)t[0] : UINT64_MAX; e.end_ts_index = t[1] != UINT32_MAX ? (uint64_t)t[1] : UINT64_MAX;
  xnObserverHubPassEnd(execObserverHub(d->e), &d->f->obsTok, &e);
}
static void wa_ended(__unsafe_unretained ExecMetal *d) {
  d->ticketNpasses++;
  d->pendingForGeom |= MTLStageFragment; d->pendingForFrag |= MTLStageFragment; d->pendingForDisp |= MTLStageFragment; d->pendingForBlit |= MTLStageFragment;
}
// No encoder is open: the wires noted so far go into the image. Called when their pass has ended, before anything else is encoded.
static void wa_flush(__unsafe_unretained ExecMetal *d) {
  const uint32_t n = g_wa.n;
  if (!n) return;
  g_wa.n = 0;
  if (!d->f || d->f->encodeFailed) return;
  MTL4RenderPassDescriptor *const q = [MTL4RenderPassDescriptor new];
  q.colorAttachments[0].texture = g_wa.cover; q.colorAttachments[0].loadAction = g_wa.drawn ? MTLLoadActionLoad : MTLLoadActionClear; q.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0); q.colorAttachments[0].storeAction = MTLStoreActionStore;
  q.renderTargetWidth = g_wa.ow; q.renderTargetHeight = g_wa.oh;
  // What a draw of the pass had to wait for has been waited for: the same queue, behind that pass. Only our own image, which the picture before may still be read from.
  d->pendingForFrag |= MTLStageFragment;
  id<MTL4RenderCommandEncoder> const r = [d->f->commands renderCommandEncoderWithDescriptor:q];
  if (!r) { note_encoder_fail(d, "wires after the upscaler"); return; }
  (void)first_render(d, r, YES);
  uint32_t t[3]; wa_times(d, r, 0x57495231u, t, g_wa.ow, g_wa.oh, NO);
  d->rdBounded = NO; t_wa = 2u;
  for (uint32_t i = 0; i < n; i++) { const WaJob *j = &g_wa.job[i]; render_draws(d, r, j->s, j->from, j->to, g_wa.ow, g_wa.oh, j->direct, j->args); }
  t_wa = 0u; d->rdBounded = NO;
  wa_times(d, r, 0x57495231u, t, g_wa.ow, g_wa.oh, YES);
  [r endEncoding];
  wa_ended(d); g_wa.drawn = YES; g_wa.passes++;
}
// Before the upscaler runs: its target must be one we can draw onto, and asking for that may make it anew.
static void wa_before_scale(__unsafe_unretained ExecMetal *d, const ExecCopy *x) {
  wa_old_picture();
  g_wa.rw = x->size[0]; g_wa.rh = x->size[1]; g_wa.ow = x->to_origin[0]; g_wa.oh = x->to_origin[1];
  if (!g_wa.drawn) return;
  id<MTLTexture> const t = texture_mat(d, x->to_texture);
  if (t && !(t.usage & MTLTextureUsageRenderTarget) && execTextureEnsureUsage(d->e, x->to_texture, MTLTextureUsageRenderTarget)) flush_pending_tex_upgrades(d, YES);
}
// The upscaler declined: these wires are lost, but they must not come on top of the next picture's, and until it works again wires stay in their pass.
static void wa_not_scaled(void) { g_wa.drawn = NO; g_wa.ow = 0; }
static void wa_after_scale(__unsafe_unretained ExecMetal *d, const ExecCopy *x) {
  if (!g_wa.drawn) return;
  g_wa.drawn = NO; g_wa.not_laid++;
  id<MTLTexture> const t = texture_mat(d, x->to_texture), z = texture_mat(d, (uint32_t)x->from_va);
  if (!t || !z || !(t.usage & MTLTextureUsageRenderTarget) || !(x->fill & 4) || g_wa.cover.width != x->to_origin[0] || g_wa.cover.height != x->to_origin[1] || t.width != x->to_origin[0] || t.height != x->to_origin[1]) return;
  const uint64_t count = __builtin_expect(__atomic_load_n(&g_xn_wires_count, __ATOMIC_RELAXED) != 0u, 0) ? wa_count(d, (uint32_t)t.width) : 0;
  const int kind = (z.pixelFormat == MTLPixelFormatDepth32Float || z.pixelFormat == MTLPixelFormatDepth32Float_Stencil8 || z.pixelFormat == MTLPixelFormatDepth16Unorm ? 0 : 1) + (count ? 2 : 0);
  if (!g_wa.over[kind] || g_wa.over_fmt[kind] != t.pixelFormat) {
    MTLRenderPipelineDescriptor *const q = [MTLRenderPipelineDescriptor new];
    q.vertexFunction = g_wa.vs; q.fragmentFunction = g_wa.fs[kind];
    MTLRenderPipelineColorAttachmentDescriptor *const c = q.colorAttachments[0];
    c.pixelFormat = t.pixelFormat; c.blendingEnabled = YES; c.sourceRGBBlendFactor = MTLBlendFactorZero; c.destinationRGBBlendFactor = MTLBlendFactorSourceColor;   // the picture times the program's answer
    c.sourceAlphaBlendFactor = MTLBlendFactorZero; c.destinationAlphaBlendFactor = MTLBlendFactorOne;
    id<MTLRenderPipelineState> const p = [d->device newRenderPipelineStateWithDescriptor:q error:nil];
    if (!p) return;
    resident(d, (id<MTLAllocation>)p, XN_LEDGER_PIPELINE); g_wa.over[kind] = p; g_wa.over_fmt[kind] = t.pixelFormat;
  }
  flush_pending_clears(d); shut(d);
  float jit[2]; memcpy(jit, &x->bytes, 8);
  Piece a = put(d, (float[8]){(float)x->to_origin[0], (float)x->to_origin[1], (float)x->size[0], (float)x->size[1], jit[0], jit[1], (float)g_xn_wires_dark * 0.01f, (float)g_xn_wires_left * 0.01f}, 32);
  MTL4RenderPassDescriptor *const q = [MTL4RenderPassDescriptor new];
  q.colorAttachments[0].texture = t; q.colorAttachments[0].loadAction = MTLLoadActionLoad; q.colorAttachments[0].storeAction = MTLStoreActionStore;
  q.renderTargetWidth = t.width; q.renderTargetHeight = t.height;
  d->pendingForFrag |= kWorkNoAs | MTLStageFragment;
  id<MTL4RenderCommandEncoder> const r = (d->f && !d->f->encodeFailed) ? [d->f->commands renderCommandEncoderWithDescriptor:q] : nil;
  if (!r) { note_encoder_fail(d, "wires over the picture"); return; }
  (void)first_render(d, r, YES);
  uint32_t s[3]; wa_times(d, r, 0x57495232u, s, (uint32_t)t.width, (uint32_t)t.height, NO);
  [r setRenderPipelineState:g_wa.over[kind]];
  [r setViewport:(MTLViewport){0.0, 0.0, (double)t.width, (double)t.height, 0.0, 1.0}];
  id<MTL4ArgumentTable> const ft = d->f->tables[1];
  [ft setAddress:a.gpu atIndex:0]; [ft setTexture:g_wa.cover.gpuResourceID atIndex:0]; [ft setTexture:z.gpuResourceID atIndex:1];
  if (count) [ft setAddress:count atIndex:1];
  [r setArgumentTable:ft atStages:MTLRenderStageFragment];
  [r drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
  wa_times(d, r, 0x57495232u, s, (uint32_t)t.width, (uint32_t)t.height, YES);
  [r endEncoding];
  wa_ended(d); g_wa.laid++; g_wa.not_laid--;
}
// Frame generation moves each part of the picture by the motion and depth the game drew, and there the wires are missing: near ones break
// up when driving fast. Wires hang still, so their motion is the camera's: it follows from their depth and the cameras of this picture
// and the last one. Called when this picture's guides and camera are written. cut: nothing is made from the last picture.
static void wa_guide(__unsafe_unretained ExecMetal *d, BOOL cut) {
  const uint32_t w = d->fgGuideWriteIdx & 1u;
  const XnFgCamMat was = g_wa.cam, now = d->fgCam[w];
  const BOOL next = was.valid && now.valid && !cut && g_wa.cam_seq + 1u == d->fgGuideSeq;
  g_wa.cam = now; g_wa.cam_seq = d->fgGuideSeq;
  id<MTLTexture> const z = d->fgDepth[w], m = d->fgMotion[w];
  if (!next || !g_wa.drawn || !g_xn_wires_guide || !d->fgDepthReversed[w] || !z || !m || !(d->fgMvScale[w][0] != 0.0f) || !(d->fgMvScale[w][1] != 0.0f)) return;
  simd_double4x4 v[2], p[2];
  for (int i = 0; i < 2; i++) { const XnFgCamMat *c = i ? &now : &was; for (int k = 0; k < 16; k++) { v[i].columns[k / 4][k % 4] = c->world_to_view[k]; p[i].columns[k / 4][k % 4] = c->view_to_clip[k]; } }
  simd_double4x4 move = matrix_identity_double4x4;
  for (int k = 0; k < 3; k++) move.columns[3][k] = now.anchor[k] - was.anchor[k];   // both cameras count from their own anchor
  const simd_double4x4 back = simd_mul(p[0], simd_mul(v[0], simd_mul(move, simd_inverse(v[1]))));   // from this picture's view to the last one's screen
  struct { float back[16], x, y, a, b, far, pad, mv[2]; } g;
  for (int k = 0; k < 16; k++) g.back[k] = (float)back.columns[k / 4][k % 4];
  g.x = now.view_to_clip[0]; g.y = now.view_to_clip[5]; g.a = now.view_to_clip[10]; g.b = now.view_to_clip[14]; g.far = now.view_to_clip[11]; g.pad = 0; g.mv[0] = d->fgMvScale[w][0]; g.mv[1] = d->fgMvScale[w][1];
  point(d);
  Piece a = put(d, &g, sizeof g);
  id<MTL4ComputeCommandEncoder> const e = need_stage(d, MTLStageDispatch);
  if (!e) return;
  id<MTL4ArgumentTable> const t = d->f->tables[2];
  [t setAddress:a.gpu atIndex:0]; [t setTexture:g_wa.cover.gpuResourceID atIndex:0]; [t setTexture:z.gpuResourceID atIndex:1]; [t setTexture:m.gpuResourceID atIndex:2];
  set_compute_pipe(d, e, g_wa.guide);
  [e dispatchThreadgroups:MTLSizeMake((z.width + 7) / 8, (z.height + 7) / 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
  point(d); g_wa.guided++;
}
static void wa_summary(void) {
  if (!atomic_load(&g_wa.state)) return;
  if (g_wac.all.judged) wa_count_line();
  fprintf(stderr, "[WIRES] 3: pictures with wires drawn the OLD WAY: %llu (before the first of ours %llu; draws %llu, of an unknown kind %llu)\n", (unsigned long long)g_wo.pictures, (unsigned long long)g_wo.early, (unsigned long long)g_wo.seen, (unsigned long long)g_wo.unknown);
  fprintf(stderr, "[WIRES] 3: %llu passes with %llu draws beside the picture (%llu more had no arguments), %llu laid over the output, %llu NOT laid over, %llu told to frame generation; passes that kept the game's wires %llu\n", (unsigned long long)g_wa.passes,
          (unsigned long long)g_wa.draws, (unsigned long long)g_wa.unbound, (unsigned long long)g_wa.laid, (unsigned long long)g_wa.not_laid, (unsigned long long)g_wa.guided, (unsigned long long)g_wa.kept);
}
#endif
