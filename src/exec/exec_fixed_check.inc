// Part of exec_metal.m: is a compute shader with fixed formats equal to the general one, bit for bit, on the game's own data? `set
// FIXED_CHECK 1` in a control script, off by default; needs XNATIVE_BIND_MEMO=0, so that every bind names its writes. A dispatch that
// runs a fixed version is done three times: fixed, general, general, each time from the same contents of everything it may write (known
// from the binder's access list; a dispatch whose writes aren't known exactly is left out and counted). The processor compares the
// results: fixed against general, and general against itself, because some shaders aren't repeatable. The game goes on with the general
// result.
// FIXED_CHECK 2 plants a fault: the first general run is left out, so every shader that changes anything must be reported as different.
// FIXED_WRONG 1 makes the bind check expect other types: every fixed version must then be refused (class misses rise).
enum { FC_JOBS = 3, FC_PARTS = 48, FC_PER_SHADER = 3, FC_SHADERS = 1024 };
#define FC_ROOM (256ull << 20)   // four copies of what one dispatch writes
typedef struct { uint64_t at, n, va; ExecHandle tex; uint32_t slice, level, w, h, d, row; } FcPart;
typedef struct { id<MTLBuffer> buf; _Atomic int done; uint64_t ticket, plan, bytes; uint32_t key32, nparts, count[3], mode; BOOL busy, pack; FcPart part[FC_PARTS]; } FcJob;
static struct {
  FcJob job[FC_JOBS]; uint64_t bw[64][2]; uint32_t nbw, ovf;
  uint64_t plan[FC_SHADERS]; uint8_t runs[FC_SHADERS]; uint32_t nplan;
  uint8_t told[FC_SHADERS];
  uint32_t same, order, pack_differs, fixed_differs, unrepeatable, idle, skip_unknown, skip_big, skip_format;
} g_fc;
static void fcNoteWrite(uint64_t lo, uint64_t hi) {
  for (uint32_t i = 0; i < g_fc.nbw; i++) if (g_fc.bw[i][0] <= lo && g_fc.bw[i][1] >= hi) return;
  if (g_fc.nbw == 64u) { g_fc.ovf = 1; return; }
  g_fc.bw[g_fc.nbw][0] = lo; g_fc.bw[g_fc.nbw++][1] = hi;
}
static uint32_t fcTexel(MTLPixelFormat f) {
  switch (f) {
    case MTLPixelFormatR8Unorm: case MTLPixelFormatR8Snorm: case MTLPixelFormatR8Uint: case MTLPixelFormatR8Sint: case MTLPixelFormatA8Unorm: return 1;
    case MTLPixelFormatR16Unorm: case MTLPixelFormatR16Snorm: case MTLPixelFormatR16Uint: case MTLPixelFormatR16Sint: case MTLPixelFormatR16Float:
    case MTLPixelFormatRG8Unorm: case MTLPixelFormatRG8Snorm: case MTLPixelFormatRG8Uint: case MTLPixelFormatRG8Sint: return 2;
    case MTLPixelFormatR32Uint: case MTLPixelFormatR32Sint: case MTLPixelFormatR32Float: case MTLPixelFormatRG16Unorm: case MTLPixelFormatRG16Snorm: case MTLPixelFormatRG16Uint:
    case MTLPixelFormatRG16Sint: case MTLPixelFormatRG16Float: case MTLPixelFormatRGBA8Unorm: case MTLPixelFormatRGBA8Unorm_sRGB: case MTLPixelFormatRGBA8Snorm: case MTLPixelFormatRGBA8Uint:
    case MTLPixelFormatRGBA8Sint: case MTLPixelFormatBGRA8Unorm: case MTLPixelFormatBGRA8Unorm_sRGB: case MTLPixelFormatRGB10A2Unorm: case MTLPixelFormatRGB10A2Uint: case MTLPixelFormatRG11B10Float:
    case MTLPixelFormatRGB9E5Float: case MTLPixelFormatBGR10A2Unorm: return 4;
    case MTLPixelFormatRG32Uint: case MTLPixelFormatRG32Sint: case MTLPixelFormatRG32Float: case MTLPixelFormatRGBA16Unorm: case MTLPixelFormatRGBA16Snorm: case MTLPixelFormatRGBA16Uint:
    case MTLPixelFormatRGBA16Sint: case MTLPixelFormatRGBA16Float: return 8;
    case MTLPixelFormatRGBA32Uint: case MTLPixelFormatRGBA32Sint: case MTLPixelFormatRGBA32Float: return 16;
    default: return 0;
  }
}
static int fcByWord(const void *a, const void *b) { const uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b; return (x > y) - (x < y); }
// The same words in another order (lists filled with atomics)
static int fcSameWords(const uint8_t *a, const uint8_t *b, uint64_t n) {
  uint32_t *x = malloc(n), *y = malloc(n); int same = 0;
  if (x && y) { memcpy(x, a, n); memcpy(y, b, n); qsort(x, n / 4, 4, fcByWord); qsort(y, n / 4, 4, fcByWord); same = memcmp(x, y, n & ~3ull) == 0; }
  free(x); free(y); return same;
}
// How far apart: parts of a texel as whole numbers, so 1 is the last bit of a float or one step of a normalized format
static void fcHowFar(const FcPart *p, const uint8_t *a, const uint8_t *b) {
  const id<MTLTexture> t = p->tex ? (__bridge id<MTLTexture>)execObject(p->tex)->object : nil; const NSUInteger f = t ? t.pixelFormat : 0;
  const uint32_t px = t ? fcTexel((MTLPixelFormat)f) : 4u;
  const uint32_t c = !t ? 4u : f >= MTLPixelFormatRGBA8Unorm && f <= MTLPixelFormatBGRA8Unorm_sRGB ? 1u : px == 16u || f == MTLPixelFormatR32Float || f == MTLPixelFormatRG32Float ? 4u : f == MTLPixelFormatRG11B10Float ? 4u : px == 1u ? 1u : 2u;
  uint64_t n[4] = {0}; uint32_t shown = 0; char line[400]; int len = 0;
  for (uint64_t x = 0; x + c <= p->n; x += c) {
    uint32_t u = 0, v = 0; memcpy(&u, a + x, c); memcpy(&v, b + x, c); if (u == v) continue;
    uint32_t far = u > v ? u - v : v - u;
    if (f == MTLPixelFormatRG11B10Float) { const uint32_t e[3] = {abs((int)(u & 0x7ff) - (int)(v & 0x7ff)), abs((int)(u >> 11 & 0x7ff) - (int)(v >> 11 & 0x7ff)), abs((int)(u >> 22) - (int)(v >> 22))}; far = MAX(MAX(e[0], e[1]), e[2]); }
    n[far <= 1u ? 0 : far <= 4u ? 1 : far <= 64u ? 2 : 3]++;
    if (shown < 6u && (x * 7919u % 13u) == 0u) { shown++; len += snprintf(line + len, sizeof line - (size_t)len, " @%llu %x/%x", (unsigned long long)x, u, v); }
  }
  fprintf(stderr, "[FIXED_CHECK_FAR] format=%lu step=%u apart by 1: %llu, 2 to 4: %llu, 5 to 64: %llu, more: %llu;%s\n", (unsigned long)f, c, (unsigned long long)n[0], (unsigned long long)n[1], (unsigned long long)n[2], (unsigned long long)n[3], shown ? line : "");
}
static void fcRead(void) {   // results of jobs the GPU has finished
  for (int k = 0; k < FC_JOBS; k++) {
    FcJob *j = &g_fc.job[k];
    if (!j->busy || !atomic_load_explicit(&j->done, memory_order_acquire)) continue;
    const uint8_t *c = j->buf.contents;
    uint64_t wrote = 0, fixed = 0, again = 0; uint32_t bad = UINT32_MAX;
    for (uint32_t i = 0; i < j->nparts; i++) {
      const FcPart *p = &j->part[i]; const uint8_t *s = c + p->at, *a = s + j->bytes, *b = a + j->bytes, *z = b + j->bytes;
      if (memcmp(s, b, p->n) == 0 && memcmp(a, b, p->n) == 0 && memcmp(b, z, p->n) == 0) continue;
      for (uint64_t x = 0; x < p->n; x++) { wrote += s[x] != z[x]; again += b[x] != z[x]; if (a[x] != b[x]) { fixed++; if (bad == UINT32_MAX) bad = i; } }
    }
    int order = again != 0;   // general against general: only another order, and the fixed one too?
    for (uint32_t i = 0; i < j->nparts && order; i++) {
      const FcPart *p = &j->part[i]; const uint8_t *a = c + p->at + j->bytes, *b = a + j->bytes, *z = b + j->bytes;
      if (memcmp(b, z, p->n) || memcmp(a, b, p->n)) order = !p->tex && fcSameWords(b, z, p->n) && fcSameWords(a, b, p->n);
    }
    const char *say = order ? (g_fc.order++, "same but for the order") : again && j->mode == 1u ? (g_fc.unrepeatable++, "NOT REPEATABLE") : fixed && j->pack ? (g_fc.pack_differs++, "PACK VERSION DIFFERS") : fixed ? (g_fc.fixed_differs++, "DIFFERENT") : !wrote ? (g_fc.idle++, "same, changed nothing") : (g_fc.same++, "same");
    fprintf(stderr, "[FIXED_CHECK] plan=%016llx key=%08x groups=%u,%u,%u parts=%u bytes=%llu changed=%llu fixed_other=%llu general_other=%llu mode=%u: %s", (unsigned long long)j->plan, j->key32,
            j->count[0], j->count[1], j->count[2], j->nparts, (unsigned long long)j->bytes, (unsigned long long)wrote, (unsigned long long)fixed, (unsigned long long)again, j->mode, say);
    if (bad != UINT32_MAX) fprintf(stderr, " first in part %u (%s %ux%ux%u)", bad, j->part[bad].tex ? "image" : "buffer", j->part[bad].w, j->part[bad].h, j->part[bad].d);
    fprintf(stderr, " | so far same %u, same but for the order %u, pack differs %u, different %u, not repeatable %u, idle %u; left out: writes unknown %u, too big %u, format %u; shaders %u\n", g_fc.same, g_fc.order, g_fc.pack_differs, g_fc.fixed_differs, g_fc.unrepeatable, g_fc.idle,
            g_fc.skip_unknown, g_fc.skip_big, g_fc.skip_format, g_fc.nplan);
    if (fixed && !order && bad != UINT32_MAX) fcHowFar(&j->part[bad], c + j->part[bad].at + j->bytes, c + j->part[bad].at + 2u * j->bytes);
    j->busy = NO;
  }
}
static void fcRetired(uint64_t ticket) {   // the GPU has finished this ticket
  for (int k = 0; k < FC_JOBS; k++) if (g_fc.job[k].busy && g_fc.job[k].ticket == ticket) atomic_store_explicit(&g_fc.job[k].done, 1, memory_order_release);
}
static void fcBar(id<MTL4ComputeCommandEncoder> e) {
  const MTLStages w = MTLStageDispatch | MTLStageBlit;
  [e barrierAfterEncoderStages:w beforeEncoderStages:w visibilityOptions:MTL4VisibilityOptionDevice | MTL4VisibilityOptionResourceAlias];
}
static void fcCopy(ExecMetal *d, id<MTL4ComputeCommandEncoder> e, const FcJob *j, uint32_t which, BOOL back) {
  fcBar(e);
  for (uint32_t i = 0; i < j->nparts; i++) {
    const FcPart *p = &j->part[i]; const uint64_t at = p->at + which * j->bytes;
    if (p->tex) {
      id<MTLTexture> t = (__bridge id<MTLTexture>)execObject(p->tex)->object; const MTLSize z = MTLSizeMake(p->w, p->h, p->d); const MTLOrigin o = MTLOriginMake(0, 0, 0);
      if (back) [e copyFromBuffer:j->buf sourceOffset:at sourceBytesPerRow:p->row sourceBytesPerImage:(NSUInteger)p->row * p->h sourceSize:z toTexture:t destinationSlice:p->slice destinationLevel:p->level destinationOrigin:o];
      else [e copyFromTexture:t sourceSlice:p->slice sourceLevel:p->level sourceOrigin:o sourceSize:z toBuffer:j->buf destinationOffset:at destinationBytesPerRow:p->row destinationBytesPerImage:(NSUInteger)p->row * p->h];
    } else {
      uint64_t off = 0; id<MTLBuffer> b = buffer(d, p->va, p->n, &off);
      if (back) [e copyFromBuffer:j->buf sourceOffset:at toBuffer:b destinationOffset:off size:p->n];
      else [e copyFromBuffer:b sourceOffset:off toBuffer:j->buf destinationOffset:at size:p->n];
    }
  }
  fcBar(e);
}
static void fcTell(uint32_t k, const char *why) { if (!g_fc.told[k]) { g_fc.told[k] = 1; fprintf(stderr, "[FIXED_CHECK_OUT] plan=%016llx %s\n", (unsigned long long)g_fc.plan[k], why); } }
// Before the fixed version runs: a job with the old contents saved, or NULL (not checked)
static FcJob *fcBegin(ExecMetal *d, id<MTL4ComputeCommandEncoder> e, const ExecObject *o, const uint32_t *count, const XnBdAcc *a, BOOL pack) {
  fcRead();
  uint32_t k = 0; while (k < g_fc.nplan && g_fc.plan[k] != o->bind_plan_hash) k++;
  if (k == g_fc.nplan) { if (k == FC_SHADERS) return NULL; g_fc.plan[g_fc.nplan++] = o->bind_plan_hash; }
  if (g_fc.runs[k] >= FC_PER_SHADER) return NULL;
  FcJob *j = NULL; for (int i = 0; i < FC_JOBS && !j; i++) if (!g_fc.job[i].busy) j = &g_fc.job[i];
  if (!j) return NULL;
  if (!a || a->inexact || a->buf_w_all || a->tex_w_all || g_fc.ovf || (a->why & XN_BD_WHY(XN_BD_WHY_D1_BOUND))) { g_fc.skip_unknown++; fcTell(k, "writes unknown"); return NULL; }
  uint64_t at = 0; j->nparts = 0;
  for (uint32_t i = 0; i < g_fc.nbw; i++) {
    const uint64_t lo = g_fc.bw[i][0] & ~3ull, n = ((g_fc.bw[i][1] + 3ull) & ~3ull) - lo; uint64_t off = 0;
    if (at + n > FC_ROOM / 4u || j->nparts == FC_PARTS) { g_fc.skip_big++; fcTell(k, "too big"); return NULL; }
    if (!buffer(d, lo, n, &off)) { g_fc.skip_unknown++; fcTell(k, "writes unknown"); return NULL; }
    j->part[j->nparts++] = (FcPart){.at = at, .n = n, .va = lo}; at = (at + n + 255ull) & ~255ull;
  }
  for (uint32_t i = 0; i < a->ntw; i++) {
    if (a->tw[i] >> 62) continue;   // a heap's key; the image itself is in the list too
    const ExecObject *to = execObject((ExecHandle)a->tw[i]); id<MTLTexture> t = to ? (__bridge id<MTLTexture>)to->object : nil;
    const uint32_t px = t ? fcTexel(t.pixelFormat) : 0u;
    if (!px || t.sampleCount > 1 || t.textureType == MTLTextureType1D || t.textureType == MTLTextureType1DArray || t.textureType == MTLTextureTypeTextureBuffer) { g_fc.skip_format++; fcTell(k, "format"); return NULL; }
    const uint32_t cube = t.textureType == MTLTextureTypeCube || t.textureType == MTLTextureTypeCubeArray ? 6u : 1u, slices = (uint32_t)t.arrayLength * cube, levels = (uint32_t)t.mipmapLevelCount;
    const uint64_t x = a->twb[i]; const BOOL deep = t.textureType == MTLTextureType3D;
    for (uint32_t l = (uint32_t)(x & 0xffu); l < levels && l < ((x >> 8) & 0xffu); l++)
      for (uint32_t s = deep ? 0u : (uint32_t)((x >> 16) & 0xffffu); s < slices && (deep || s < ((x >> 32) & 0xffffu)); s++) {
        FcPart p = {.at = at, .tex = (ExecHandle)a->tw[i], .slice = s, .level = l, .w = MAX((uint32_t)t.width >> l, 1u), .h = MAX((uint32_t)t.height >> l, 1u), .d = deep ? MAX((uint32_t)t.depth >> l, 1u) : 1u};
        p.row = p.w * px; p.n = (uint64_t)p.row * p.h * p.d;
        if (at + p.n > FC_ROOM / 4u || j->nparts == FC_PARTS) { g_fc.skip_big++; fcTell(k, "too big"); return NULL; }
        j->part[j->nparts++] = p; at = (at + p.n + 255ull) & ~255ull;
      }
  }
  if (!j->nparts || !at) { g_fc.skip_unknown++; fcTell(k, "writes unknown"); return NULL; }
  if (!j->buf) {
    j->buf = [d->device newBufferWithLength:FC_ROOM options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
    if (!j->buf) return NULL;
    resident(d, j->buf, XN_LEDGER_EXEC_MISC);
  }
  j->bytes = at; j->plan = o->bind_plan_hash; j->key32 = o->key32; memcpy(j->count, count, 12); j->mode = g_xn_fixed_check; j->pack = pack; g_fc.runs[k]++; j->ticket = d->f->ticket; atomic_store_explicit(&j->done, 0, memory_order_relaxed); j->busy = YES;
  [e barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageDispatch | MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice | MTL4VisibilityOptionResourceAlias];
  fcCopy(d, e, j, 0u, NO);
  return j;
}
