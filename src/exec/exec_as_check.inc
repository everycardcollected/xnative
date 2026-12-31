// Part of exec_metal.m; measuring only, off by default (`set AS_CHECK 1`). Where the bytes of a texture go home in front of a ray
// structure build that reads vertices there (AS_HOME 1, gfx_queue.c), the memory is copied just before and just after, in the same GPU
// work, and compared when the GPU has ended. Bytes that differ are either newer in the texture, or vertices a shader has written since,
// which the old texture bytes then destroy: the samples show both as the vertices the build would read.
uint32_t g_xn_as_check;
enum { AC_RING = 4096, AC_TICKET = 192, AC_BYTES = 16 << 20 };
static XnAsHomeJob g_ac_ring[AC_RING]; static uint32_t g_ac_n; static pthread_mutex_t g_ac_mu = PTHREAD_MUTEX_INITIALIZER;
static struct { uint64_t jobs, bytes, differ, bytes_differ, vjobs, vbytes_differ, was_good, now_good, vertices, lost, unread, frame, said, samples, was_zero; } g_ac;
void execAsHomeNote(const XnAsHomeJob *j, uint32_t n) {
  pthread_mutex_lock(&g_ac_mu);
  for (uint32_t i = 0; i < n; i++) g_ac_ring[g_ac_n++ % AC_RING] = j[i];
  pthread_mutex_unlock(&g_ac_mu);
}
static int ac_find(const ExecConvert *j, XnAsHomeJob *out) {
  int hit = 0;
  pthread_mutex_lock(&g_ac_mu);
  for (uint32_t k = g_ac_n; k-- > 0u && g_ac_n - k <= AC_RING && !hit;) {
    XnAsHomeJob *r = &g_ac_ring[k % AC_RING];
    if (r->texture == j->texture && r->va == j->va && r->bytes == j->bytes) { *out = *r; r->texture = 0; hit = 1; }
  }
  pthread_mutex_unlock(&g_ac_mu);
  return hit;
}
static void ac_copy(__unsafe_unretained ExecMetal *d, AsCheckRec *r, uint32_t n, int after) {
  d->pendingForBlit |= kAll;
  point(d);
  id<MTL4ComputeCommandEncoder> c = need_stage(d, MTLStageBlit);
  for (uint32_t i = 0; c && i < n; i++) {
    uint64_t so = 0;
    id<MTLBuffer> sb = buffer(d, r[i].j.va, r[i].j.bytes, &so);
    Piece p = take(d, d->f->upload, r[i].j.bytes);
    if (!sb || !p.cpu) { r[i].bad = 1; continue; }
    [c copyFromBuffer:sb sourceOffset:so toBuffer:p.buffer destinationOffset:p.offset size:r[i].j.bytes];
    *(after ? &r[i].after : &r[i].before) = p.cpu;
  }
  // what comes behind waits for these reads
  d->pendingForDisp |= kAll; d->pendingForBlit |= kAll; d->pendingForGeom |= kAll; d->pendingForFrag |= kAll;
  point(d);
}
static uint32_t ac_begin(__unsafe_unretained ExecMetal *d, const ExecConvert *j, uint32_t n) {   // the number of this ticket's records before
  ExecFrame *f = d->f;
  if (!f) return 0u;
  const uint32_t first = f->nAsCheck;
  uint64_t bytes = 0;
  for (uint32_t i = 0; i < first; i++) bytes += f->asCheck[i].j.bytes;
  if (!f->asCheck && !(f->asCheck = calloc(AC_TICKET, sizeof *f->asCheck))) return first;
  for (uint32_t i = 0; i < n; i++) {
    XnAsHomeJob x;
    if (!j[i].to_title || !ac_find(&j[i], &x)) continue;
    if (f->nAsCheck == AC_TICKET || bytes + x.bytes > AC_BYTES) { __atomic_fetch_add(&g_ac.lost, 1ull, __ATOMIC_RELAXED); continue; }
    bytes += x.bytes;
    f->asCheck[f->nAsCheck++] = (AsCheckRec){.j = x};
  }
  if (f->nAsCheck > first) ac_copy(d, f->asCheck + first, f->nAsCheck - first, 0);
  return first;
}
static void ac_end(__unsafe_unretained ExecMetal *d, uint32_t first) { if (d->f && d->f->nAsCheck > first) ac_copy(d, d->f->asCheck + first, d->f->nAsCheck - first, 1); }
// Three floats that could be a corner of a model: finite, not tiny, near its own origin.
static int ac_good(const uint8_t *v) {
  float p[3]; memcpy(p, v, sizeof p);
  int big = 0;
  for (int i = 0; i < 3; i++) { const float a = fabsf(p[i]); if (!(a <= 50.0f) || (a != 0.0f && a < 1e-9f)) return 0; big |= a > 1e-4f; }
  return big;
}
static void ac_hex(const uint8_t *v, uint32_t n) { for (uint32_t i = 0; i + 4u <= n; i += 4u) { uint32_t w; memcpy(&w, v + i, 4); fprintf(stderr, " %08x", w); } }
static void ac_ticket(const ExecFrame *f, uint64_t t) {   // the GPU has ended this ticket
  static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
  pthread_mutex_lock(&mu);
  for (uint32_t i = 0; i < f->nAsCheck; i++) {
    const AsCheckRec *r = &f->asCheck[i];
    const uint8_t *a = r->before, *b = r->after;
    if (r->bad || !a || !b) { g_ac.unread++; continue; }
    uint64_t diff = 0, vdiff = 0, first = UINT64_MAX;
    const uint64_t lo = MAX(r->j.vlo, r->j.va) - r->j.va, hi = MIN(r->j.vhi, r->j.va + r->j.bytes) - r->j.va;
    for (uint64_t k = 0; k < r->j.bytes; k++) if (a[k] != b[k]) { diff++; if (k >= lo && k < hi) { vdiff++; if (first == UINT64_MAX) first = k; } }
    g_ac.jobs++; g_ac.bytes += r->j.bytes; g_ac.differ += diff != 0; g_ac.bytes_differ += diff; g_ac.vjobs += vdiff != 0; g_ac.vbytes_differ += vdiff;
    if (!vdiff) continue;
    const uint32_t step = r->j.stride;
    uint64_t was = 0, now = 0, all = 0, zero = 0, at0 = UINT64_MAX;
    static const uint8_t none[256];
    for (uint64_t v = r->j.vlo + (r->j.va + lo - r->j.vlo + step - 1u) / step * step; step >= 12u && step <= 256u && v + step <= r->j.va + hi; v += step) {
      const uint64_t k = v - r->j.va;
      if (!memcmp(a + k, b + k, 12u)) continue;
      if (at0 == UINT64_MAX) at0 = k;
      all++; was += ac_good(a + k); now += ac_good(b + k); zero += !memcmp(a + k, none, 12u);
    }
    g_ac.vertices += all; g_ac.was_good += was; g_ac.now_good += now; g_ac.was_zero += zero;
    if (g_ac.samples < 40u) {
      const uint64_t k = at0 == UINT64_MAX ? first & ~3ull : at0;
      const uint32_t len = (uint32_t)MIN(32ull, r->j.bytes - k);
      g_ac.samples++;
      fprintf(stderr, "[AS_CHECK] sample t=%llu texture %u at %llx+%llx, vertices %llx..%llx step %u format %u: %llu bytes differ, %llu vertices, plausible before %llu, after %llu | before", (unsigned long long)t, r->j.texture,
              (unsigned long long)r->j.va, (unsigned long long)r->j.bytes, (unsigned long long)r->j.vlo, (unsigned long long)r->j.vhi, step, r->j.format, (unsigned long long)vdiff, (unsigned long long)all, (unsigned long long)was, (unsigned long long)now);
      ac_hex(a + k, len); fprintf(stderr, " | after"); ac_hex(b + k, len); fputc('\n', stderr);
    }
  }
  const uint64_t frame = xnProf3dFrame();
  if (frame > g_ac.said + 60u) {
    g_ac.said = frame;
    fprintf(stderr, "[AS_CHECK] f3d=%llu so far: pieces %llu (%llu KiB), pieces changed by the copy %llu (%llu bytes), changed inside the vertices %llu (%llu bytes) | vertices changed %llu: plausible before %llu, after %llu, all zero before %llu | not looked at %llu, unreadable %llu\n",
            (unsigned long long)frame, (unsigned long long)g_ac.jobs, (unsigned long long)(g_ac.bytes >> 10), (unsigned long long)g_ac.differ, (unsigned long long)g_ac.bytes_differ, (unsigned long long)g_ac.vjobs, (unsigned long long)g_ac.vbytes_differ,
            (unsigned long long)g_ac.vertices, (unsigned long long)g_ac.was_good, (unsigned long long)g_ac.now_good, (unsigned long long)g_ac.was_zero, (unsigned long long)g_ac.lost, (unsigned long long)g_ac.unread);
  }
  pthread_mutex_unlock(&mu);
}
