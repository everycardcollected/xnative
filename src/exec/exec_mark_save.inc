// Part of exec_metal.m; measuring only, off by default. `set MARK_SAVE 1` writes two whole frames of the second drawing of people and
// damaged cars (one target of four integers) and of the two steps that read it (ProjDecalClassify 8f3cb57f, EntityFireClassify d3631435)
// into /tmp/xn-marks.bin: for every draw its user words and corners, for every step its user words, its tables, every buffer they name,
// the target, and what the step wrote. All bytes are copied on the GPU, in front of or behind the step. File: records of {char what[40];
// u32 order, frame; u64 va, bytes;} and the bytes, padded to 8.
uint32_t g_xn_mark_save;
enum { MS_RECS = 8192, MS_MAX = 24 << 20 };
typedef struct { char what[40]; uint32_t order, frame; uint64_t va, bytes; } MsHead;
_Static_assert(sizeof(MsHead) == 64, "MARK_SAVE file");
struct MarkSave { uint32_t n; struct { MsHead h; const void *cpu; int own; } r[MS_RECS]; };
static uint32_t g_ms_order; static uint64_t g_ms_from; static ExecHandle g_ms_target;
static int ms_now(__unsafe_unretained ExecMetal *d) {
  if (__builtin_expect(!__atomic_load_n(&g_xn_mark_save, __ATOMIC_RELAXED), 1)) return 0;
  const uint64_t f = xnProf3dFrame();
  if (!g_ms_from) { g_ms_from = f + 1u; g_ms_order = 0; }
  if (f < g_ms_from || !d->f) return 0;
  if (f >= g_ms_from + 2u) { g_ms_from = 0; __atomic_store_n(&g_xn_mark_save, 0u, __ATOMIC_RELAXED); return 0; }
  if (!d->f->save) d->f->save = calloc(1, sizeof *d->f->save);
  return d->f->save != NULL;
}
static int ms_on(__unsafe_unretained ExecMetal *d) {   // the same answer for a whole ticket: a pass must not change its mind between its start and its draws
  static uint64_t ticket; static int was, mode;
  if (__builtin_expect(!__atomic_load_n(&g_xn_mark_save, __ATOMIC_RELAXED) && !was, 1)) return 0;
  if (!d->f) return 0;
  if (d->f->ticket != ticket) { ticket = d->f->ticket; mode = (int)__atomic_load_n(&g_xn_mark_save, __ATOMIC_RELAXED); was = ms_now(d) ? mode : 0; }
  return was;
}
// `set MARK_SAVE 2`: in the two saved frames these draws run without the depth test (the picture of the marks is wrong for two frames) and the GPU counts the samples of each one.
// A draw that counts none is off the screen or too small for a pixel; one that counts some but is not in a file of MARK_SAVE 1 is behind something. Beside it: the corners LIVE_PARTS keeps.
static BOOL ms_counts(__unsafe_unretained ExecMetal *d, const ExecDraw *x) {
  if (__builtin_expect(ms_on(d) != 2, 1)) return NO;
  const ExecObject *o = execObject(x->pipeline);
  return o && o->marks && !x->query;
}
static void ms_rec(__unsafe_unretained ExecMetal *d, const char *what, uint64_t va, uint64_t bytes, const void *cpu, int own) {
  struct MarkSave *s = d->f->save;
  if (s->n == MS_RECS || !cpu) { if (own) free((void *)cpu); return; }
  __typeof__(&s->r[0]) r = &s->r[s->n++];
  r->h = (MsHead){.order = g_ms_order, .frame = (uint32_t)xnProf3dFrame(), .va = va, .bytes = bytes};
  snprintf(r->h.what, sizeof r->h.what, "%s", what); r->cpu = cpu; r->own = own;
}
static void ms_copy(__unsafe_unretained ExecMetal *d, const char *what, const void *p, uint64_t bytes) {   // the processor's own words
  void *q = malloc(bytes);
  if (q) { memcpy(q, p, bytes); ms_rec(d, what, 0, bytes, q, 1); }
}
static void ms_buf(__unsafe_unretained ExecMetal *d, id<MTL4ComputeCommandEncoder> c, const char *what, uint64_t va, uint64_t bytes) {
  uint64_t so = 0;
  bytes = MIN(bytes, (uint64_t)MS_MAX) & ~3ull;
  id<MTLBuffer> sb = bytes ? buffer(d, va, bytes, &so) : nil;
  if (!sb) { char t[40]; snprintf(t, sizeof t, "MISSING %s", what); ms_copy(d, t, &va, 8); return; }
  Piece p = take(d, d->f->upload, bytes);
  if (!p.cpu) return;
  [c copyFromBuffer:sb sourceOffset:so toBuffer:p.buffer destinationOffset:p.offset size:bytes];
  ms_rec(d, what, va, bytes, p.cpu, 0);
}
static id<MTL4ComputeCommandEncoder> ms_open(__unsafe_unretained ExecMetal *d) { d->pendingForBlit |= kAll; point(d); return need_stage(d, MTLStageBlit); }
static void ms_shut(__unsafe_unretained ExecMetal *d) { d->pendingForDisp |= kAll; d->pendingForBlit |= kAll; d->pendingForGeom |= kAll; d->pendingForFrag |= kAll; point(d); }
static void ms_tables(__unsafe_unretained ExecMetal *d, id<MTL4ComputeCommandEncoder> c, const char *step, uint64_t vh, uint64_t sm, uint32_t word, uint32_t user, const uint32_t *slot, uint32_t n, const char *when) {
  for (uint32_t i = 0; i < n; i++) {
    uint32_t w[4]; char t[40];
    const uint64_t at = execNbDescVa(vh, sm, user, slot[i]);
    if (!ml_read(d->mem, at, w, sizeof w)) continue;
    snprintf(t, sizeof t, "%s w%u+%x %s", step, word, slot[i], when);
    ms_buf(d, c, t, execNbCbGuestVa(w, vh, sm), execNbCbBytes(w));
  }
}
// The draws of a pass list, in front of it.
static void ms_draws(__unsafe_unretained ExecMetal *d, const ExecStream *s, uint32_t from, uint32_t to) {
  id<MTL4ComputeCommandEncoder> c = nil; uint32_t scene = 0;
  for (uint32_t i = from; i < to; i++) if (s->ops[i].op == EXEC_OP_PASS) {
    const ExecPass *p = &s->passes[s->ops[i].at];
    int seen = 0;
    for (uint32_t k = p->first_draw; k < p->first_draw + p->draws; k++) {
      const ExecDraw *x = &s->draws[k];
      const ExecObject *o = execObject(x->pipeline);
      if (!o || !o->marks) continue;
      const ExecBind *b = &s->binds[x->bind];
      struct { uint32_t key, corners, instances, first, flags, gw, pw, pad; uint64_t vh, sm; uint32_t g[20], p[20]; } r = {.key = o->key32, .corners = x->count[0], .instances = x->instances, .first = x->first, .flags = x->flags, .gw = b->geometry.user_words, .pw = b->pixel.user_words, .vh = b->view_heap, .sm = b->sampler_heap};
      if (s->upload && b->geometry.user_at <= s->upload_bytes) memcpy(r.g, (const uint8_t *)s->upload + b->geometry.user_at, MIN(MIN(sizeof r.g, (uint64_t)r.gw * 4u), s->upload_bytes - b->geometry.user_at));
      if (s->upload && b->pixel.user_at <= s->upload_bytes) memcpy(r.p, (const uint8_t *)s->upload + b->pixel.user_at, MIN(MIN(sizeof r.p, (uint64_t)r.pw * 4u), s->upload_bytes - b->pixel.user_at));
      if (!seen++) { g_ms_order++; g_ms_target = p->color[0].texture; }
      ms_copy(d, "draw", &r, sizeof r);
      if (r.pw >= 10u && r.gw >= 9u) {
        if (!c && !(c = ms_open(d))) return;
        uint32_t w[4];
        if (ml_read(d->mem, execNbDescVa(r.vh, r.sm, r.p[9], 0x40u), w, sizeof w)) ms_buf(d, c, "draw constant", execNbCbGuestVa(w, r.vh, r.sm), MIN(execNbCbBytes(w), 256ull));
        if (scene != r.g[8]) { scene = r.g[8]; ms_buf(d, c, "draw w8 table", execNbDescVa(r.vh, r.sm, scene, 0u), 0x1800u); }
      }
    }
  }
  if (c) ms_shut(d);
}
static void ms_step(__unsafe_unretained ExecMetal *d, const ExecStream *s, const ExecDispatch *x, const ExecObject *o, int after) {
  static const uint32_t own[] = {0x00, 0x20, 0x40, 0x60, 0x80, 0xa0}, scene[] = {0x200, 0x260, 0x3c0, 0x4c0, 0x560, 0xd80};
  const ExecBind *b = &s->binds[x->bind];
  const char *name = o->marks == 1u ? "decal" : "fire";
  uint32_t u[9] = {0};
  const uint32_t n = MIN(b->compute.user_words, 9u);
  if (n < 6u || !s->upload || b->compute.user_at + n * 4ull > s->upload_bytes) return;
  memcpy(u, (const uint8_t *)s->upload + b->compute.user_at, n * 4ull);
  id<MTL4ComputeCommandEncoder> c = ms_open(d);
  if (!c) return;
  char t[40];
  if (!after) {
    g_ms_order++;
    struct { uint32_t u[9], n, flags, count[3]; uint64_t vh, sm; uint32_t key, target; } r = {.n = n, .flags = x->flags, .count = {x->count[0], x->count[1], x->count[2]}, .vh = b->view_heap, .sm = b->sampler_heap, .key = o->key32, .target = g_ms_target};
    memcpy(r.u, u, sizeof u);
    snprintf(t, sizeof t, "%s step", name); ms_copy(d, t, &r, sizeof r);
    if (x->flags & EXEC_DRAW_INDIRECT) { snprintf(t, sizeof t, "%s arguments", name); ms_buf(d, c, t, x->args_va, 12u); }
    snprintf(t, sizeof t, "%s w4 table", name); ms_buf(d, c, t, execNbDescVa(r.vh, r.sm, u[4], 0u), 0x1800u);
    snprintf(t, sizeof t, "%s w5 table", name); ms_buf(d, c, t, execNbDescVa(r.vh, r.sm, u[5], 0u), 0x100u);
    ms_tables(d, c, name, r.vh, r.sm, 4u, u[4], scene, 6u, "before");
    id<MTLTexture> tx = g_ms_target ? texture_mat(d, g_ms_target) : nil;
    if (tx && tx.pixelFormat == MTLPixelFormatRGBA32Uint) {
      const uint64_t row = tx.width * 16ull, all = row * tx.height;
      Piece p = all <= MS_MAX ? take(d, d->f->upload, all) : (Piece){0};
      if (p.cpu) {
        [c copyFromTexture:tx sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(tx.width, tx.height, 1) toBuffer:p.buffer destinationOffset:p.offset destinationBytesPerRow:row destinationBytesPerImage:all];
        snprintf(t, sizeof t, "%s target %ux%u", name, (uint32_t)tx.width, (uint32_t)tx.height); ms_rec(d, t, 0, all, p.cpu, 0);
      }
    }
  }
  ms_tables(d, c, name, b->view_heap, b->sampler_heap, 5u, u[5], own, 6u, after ? "after" : "before");
  ms_shut(d);
}
static void ms_ticket(ExecFrame *f) {   // the GPU has ended it
  static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
  struct MarkSave *s = f->save;
  f->save = NULL;
  if (!s) return;
  const char *const path = "/tmp/xn-marks.bin";
  static int begun;
  pthread_mutex_lock(&mu);
  FILE *o = s->n ? fopen(path, begun ? "ab" : "wb") : NULL;
  uint64_t bytes = 0;
  int bad = 0;
  if (o) begun = 1;
  for (uint32_t i = 0; i < s->n; i++) {
    static const char zero[8];
    const uint64_t n = s->r[i].h.bytes, pad = -n & 7u;
    if (o) bad |= fwrite(&s->r[i].h, sizeof(MsHead), 1, o) != 1 || (n && fwrite(s->r[i].cpu, n, 1, o) != 1) || (pad && fwrite(zero, pad, 1, o) != 1);
    bytes += n;
    if (s->r[i].own) free((void *)s->r[i].cpu);
  }
  if (o) bad |= fclose(o) != 0;
  if (s->n) fprintf(stderr, "[MARK_SAVE] ticket %llu: %u records%s, %llu bytes into %s%s\n", (unsigned long long)f->ticket, s->n, s->n == MS_RECS ? " (FULL)" : "", (unsigned long long)bytes, path, !o || bad ? ": FAILED" : "");
  pthread_mutex_unlock(&mu);
  free(s);
}
