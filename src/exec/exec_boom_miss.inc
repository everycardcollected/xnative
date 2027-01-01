// Part of exec_boom_skip.inc (encoding thread); checks only. With `set BOOM_LIST 7` or 3 the inputs the boxes are held against (mesh
// record, spheres, emitter, bones, bone map) are kept for each ticket twice, as the processor read them while encoding and as the GPU
// sees them when the row runs, and compared once the ticket has ended. When a row's counters differ, the emitter's jobs of that ticket go
// to boom_miss.bin beside the control script, with the GPU's copies, in the form of boom_jobs.bin.
enum { BM_SLOTS = 12, BM_BYTES = 16u << 20, BM_IN = 32768, BM_HASH = 65536, BM_JOBS = 32768, BM_RUN = 1u << 19 };
typedef struct { uint32_t em, rec, counts, g, in[5]; int32_t near; uint32_t run, vbn, ibn; uint64_t ib, vb; } BmJob;   // in: record, spheres, emitter, bones, map (entry + 1, 0 none)
typedef struct { uint64_t ticket; uint32_t n, enc, used, jobs, nrun, hash[BM_HASH]; struct { uint64_t va; uint32_t at, n, kind, none; } e[BM_IN]; BmJob j[BM_JOBS]; uint16_t run[BM_RUN]; } BmSlot;
static struct { BmSlot *s; uint8_t *cpu; id<MTLBuffer> gpu; uint64_t same[5], other[5], none, full; uint32_t files; FILE *f; } g_bm;
static BmJob g_bm_now;
static int bm_on(void) { const uint32_t m = __atomic_load_n(&g_xn_boom_list, __ATOMIC_RELAXED); return m == 7u || m == 3u; }
static void bm_close(BmSlot *s, uint32_t i) {
  static const char *const name[5] = {"record", "spheres", "emitter", "bones", "map"};
  const uint8_t *g = (const uint8_t *)g_bm.gpu.contents + i * (uint64_t)BM_BYTES, *c = g_bm.cpu + i * (uint64_t)BM_BYTES;
  for (uint32_t k = 0; k < s->enc; k++) {
    const uint32_t at = s->e[k].at, n = s->e[k].n, w = s->e[k].kind;
    if (s->e[k].none) { g_bm.none++; continue; }
    if (!memcmp(g + at, c + at, n)) { g_bm.same[w]++; continue; }
    uint32_t bad = 0, first = 0;
    for (uint32_t b = 0; b < n; b += 4u) if (memcmp(g + at + b, c + at + b, 4)) { if (!bad++) first = b; }
    if (g_bm.other[w]++ < 40u) { uint32_t x, y; memcpy(&x, c + at + first, 4); memcpy(&y, g + at + first, 4); fprintf(stderr, "[BOOM_MISS] ticket %llu: the GPU sees another %s at %llx, %u of %u words from +%x: read %08x, GPU %08x\n", (unsigned long long)s->ticket, name[w], (unsigned long long)s->e[k].va, bad, n / 4u, first, x, y); }
  }
  s->ticket = 0u;
}
static BmSlot *bm_slot(ExecMetal *d) {
  if (!g_bm.s) {
    g_bm.s = calloc(BM_SLOTS, sizeof *g_bm.s); g_bm.cpu = malloc(BM_SLOTS * (size_t)BM_BYTES);
    g_bm.gpu = [d->device newBufferWithLength:BM_SLOTS * (uint64_t)BM_BYTES options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
    if (!g_bm.s || !g_bm.cpu || !g_bm.gpu) { fprintf(stderr, "[BOOM_MISS] no memory\n"); abort(); }
    resident(d, g_bm.gpu, XN_LEDGER_EXEC_MISC);
  }
  const uint64_t t = d->f->ticket, ended = d->e ? execEnded(d->e) : 0ull; const uint32_t i = (uint32_t)(t % BM_SLOTS); BmSlot *s = &g_bm.s[i];
  if (s->ticket == t) return s;
  if (s->ticket > ended) return NULL;
  if (s->ticket) bm_close(s, i);
  s->n = s->enc = s->used = s->jobs = s->nrun = 0u; memset(s->hash, 0, sizeof s->hash); s->ticket = t;
  return s;
}
static uint32_t bm_in(ExecMetal *d, uint32_t kind, uint64_t va, uint32_t n) {
  BmSlot *s = bm_slot(d);
  if (!s) { g_bm.full++; return 0u; }
  uint32_t h = (uint32_t)((va * 0x9e3779b97f4a7c15ull) >> 48);
  for (;; h = (h + 1u) & (BM_HASH - 1u)) { const uint32_t e = s->hash[h]; if (!e) break; if (s->e[e - 1u].va == va && s->e[e - 1u].kind == kind) return e; }
  if (s->n == BM_IN || s->used + n > BM_BYTES) { g_bm.full++; return 0u; }
  uint8_t *c = g_bm.cpu + (s->ticket % BM_SLOTS) * (uint64_t)BM_BYTES + s->used;
  if (!ml_read(d->mem, va, c, n)) return 0u;
  s->e[s->n].va = va; s->e[s->n].at = s->used; s->e[s->n].n = n; s->e[s->n].kind = kind; s->e[s->n].none = 0u; s->used += (n + 15u) & ~15u; s->hash[h] = ++s->n;
  return s->n;
}
static void bm_job(ExecMetal *d, uint32_t counts, uint32_t em, uint32_t rec, uint32_t g, int near, const uint16_t *run) {   // after bs_look, which left what it read in g_bm_now
  BmSlot *s = bm_slot(d);
  if (!s || s->jobs == BM_JOBS || !g_bm_now.in[0]) return;
  BmJob *j = &s->j[s->jobs];
  *j = g_bm_now; j->counts = counts; j->em = em; j->rec = rec; j->g = g; j->near = near; j->run = s->nrun;
  if (near > 0) { if (s->nrun + (uint32_t)near > BM_RUN) return; memcpy(s->run + s->nrun, run, (size_t)near * 2u); s->nrun += (uint32_t)near; }
  s->jobs++;
}
static void bm_encode(__unsafe_unretained ExecMetal *d) {   // before the row: the inputs as the GPU sees them
  BmSlot *s = bm_slot(d);
  if (!s || s->enc == s->n) return;
  id<MTL4ComputeCommandEncoder> e = need_stage(d, MTLStageBlit);
  if (!e) return;
  const MTLStages all = MTLStageDispatch | MTLStageBlit;
  [e barrierAfterQueueStages:all beforeStages:all visibilityOptions:VIS];
  [e barrierAfterEncoderStages:all beforeEncoderStages:all visibilityOptions:VIS];
  for (; s->enc < s->n; s->enc++) {
    uint64_t o = 0; id<MTLBuffer> b = buffer(d, s->e[s->enc].va, s->e[s->enc].n, &o);
    if (!b || o & 3u) { s->e[s->enc].none = 1u; continue; }
    [e copyFromBuffer:b sourceOffset:o toBuffer:g_bm.gpu destinationOffset:(s->ticket % BM_SLOTS) * (uint64_t)BM_BYTES + s->e[s->enc].at size:s->e[s->enc].n];
  }
  [e barrierAfterEncoderStages:all beforeEncoderStages:all visibilityOptions:VIS];
}
static void bm_put(uint32_t kind, uint32_t a, uint32_t b, uint64_t va, uint64_t bytes, const void *data) {
  const uint32_t h[4] = {kind, a, b, (uint32_t)bytes};
  fwrite(h, 1, sizeof h, g_bm.f); fwrite(&va, 1, 8, g_bm.f); fwrite(data, 1, (size_t)bytes, g_bm.f);
}
static void bm_miss(ExecMetal *d, uint64_t ticket, uint32_t em, uint32_t list, uint32_t one, uint32_t mode) {   // a counting row differed; its ticket has ended
  BmSlot *s = g_bm.s ? &g_bm.s[ticket % BM_SLOTS] : NULL;
  if (!s || s->ticket != ticket) { fprintf(stderr, "[BOOM_MISS] ticket %llu is gone\n", (unsigned long long)ticket); return; }
  static uint32_t planted;
  if (mode == 3u ? planted++ >= 3u : g_bm.files++ >= 40u) return;
  if (!g_bm.f) {
    const char *c = getenv("XNATIVE_CONTROL"), *sl = c ? strrchr(c, '/') : NULL; char path[1024];
    if (!sl || (size_t)(sl - c) > sizeof path - 32u) return;
    snprintf(path, sizeof path, "%.*s/boom_miss.bin", (int)(sl - c), c);
    if (!(g_bm.f = fopen(path, "wb"))) return;
  }
  static uint32_t id; uint32_t n = 0;
  const uint8_t *g = (const uint8_t *)g_bm.gpu.contents + (ticket % BM_SLOTS) * (uint64_t)BM_BYTES;
  for (uint32_t k = 0; k < s->jobs; k++) {
    const BmJob *j = &s->j[k];
    if (!j->counts || j->em != em) continue;
    uint32_t w[26] = {0}; w[6] = em; w[7] = j->rec; w[16] = j->g; w[17] = w[18] = 1u; memcpy(w + 20, &ticket, 8); w[22] = list; w[23] = one; w[24] = mode;
    const uint32_t a = id++; n++;
    bm_put(1u, 0xf378d3d0u, a, 0u, sizeof w, w);
    static const uint32_t kind[5] = {5u, 4u, 3u, 10u, 11u};
    for (uint32_t i = 0; i < 5u; i++) if (j->in[i]) bm_put(kind[i], a, 0u, s->e[j->in[i] - 1u].va, s->e[j->in[i] - 1u].n, g + s->e[j->in[i] - 1u].at);
    for (uint32_t i = 0; i < 2u; i++) {
      const uint64_t va = i ? j->vb : j->ib; const uint32_t z = i ? j->vbn : j->ibn; const uint32_t none[4] = {0};
      uint8_t *b = malloc(z ? z : 1u);
      bm_put(8u, a, i, va, sizeof none, none);
      if (b && ml_read(d->mem, va, b, z)) bm_put(6u + i, a, 0u, va, z, b);
      free(b);
    }
    bm_put(16u, a, (uint32_t)j->near, ticket, j->near > 0 ? (uint64_t)j->near * 2u : 0u, s->run + j->run);
  }
  fflush(g_bm.f);
  fprintf(stderr, "[BOOM_MISS] mode %u ticket %llu emitter %u: %u from the list, %u one by one; %u jobs saved\n", mode, (unsigned long long)ticket, em, list, one, n);
}
