// Part of exec_metal.m; encoding thread only. The title draws a wrecked car's whole body for nearly every loose piece of it and hides the
// other parts with bones whose matrix is all zeros: every corner on such a bone lands on one point (about 78% of the triangles). Here the
// second drawing of these bodies (triangle and place on it, one target of four integers) starts only the triangles that have a corner on
// another bone. Nothing else changes: the same shaders, and the same number for every corner, which is why the ranges are drawn with a
// list of indices 0, 1, 2, ... (a plain draw's own start is taken off again by the shader). The draw's first triangle always runs: at its
// first corner the shader writes a record into memory.
// What the bones of a mesh's groups are is read once and compared with the title's bytes in every command buffer that draws the mesh. A
// draw that does not fit is drawn as always.
enum { LIVE_ROWS = 4096, LIVE_RUNS = 8, LIVE_GAP = 48, LIVE_IDS = 1 << 20, LIVE_BYTES = 192 << 20, LIVE_GROUPS = 2048, LIVE_BONES = 4096 };
typedef struct { uint32_t at, n, bone, bones; } LiveGroup;   // triangles; its bone numbers in LiveMesh.bone
typedef struct {
  uint64_t list, mesh, ticket; uint32_t tris, flag, groups; uint32_t head[9];   // key: list, mesh, tris, flag. head: the words of the mesh the shader decodes its corners with
  LiveGroup *group; uint16_t *bone; uint32_t bones, distinct; uint16_t *all;       // all: every bone number once
  struct { uint64_t va; uint32_t n; uint8_t *copy; } part[3];                     // the title's bytes this was made from
} LiveMesh;
static _Thread_local uint32_t t_live_force;   // xn_pass_twice.inc: 1 all triangles, 2 the live ranges (as 0)
static LiveMesh g_live[LIVE_ROWS];
static uint32_t g_live_n;
static uint64_t g_live_bytes;
static __strong id<MTLBuffer> g_live_ids;
enum { LV_CUT, LV_SHAPE, LV_USER, LV_DESC, LV_GPU, LV_UNREAD, LV_FORM, LV_ROOM, LV_ALL, LV_MADE, LV_AGAIN, LV_WHY };
static const char *const kLiveWhy[LV_WHY] = {"cut", "other shape", "user words", "descriptor", "under a GPU write", "unreadable", "other form", "no room", "nothing hidden", "meshes read", "read again"};
static uint64_t g_live_count[LV_WHY], g_live_tris[2], g_live_runs, g_live_ns, g_live_frames, g_live_frame;
static int live_no(unsigned why) { g_live_count[why]++; return 0; }

typedef struct { __unsafe_unretained ExecMetal *d; const ExecBind *b; uint64_t ended; int why; } LiveRead;
static int live_read(LiveRead *r, uint64_t va, void *out, uint64_t n) {
  if (va < 0x1000ull || va < MEM_LO || va > MEM_HI - n) { r->why = LV_UNREAD; return 0; }
  if (execNbRangeDirty(&r->d->nbDirty, r->ended, va, n)) { r->why = LV_GPU; return 0; }
  if (!ml_read(r->d->mem, va, out, n)) { r->why = LV_UNREAD; return 0; }
  return 1;
}
static int live_same(LiveRead *r, uint64_t va, const uint8_t *copy, uint32_t n) {
  uint8_t b[4096];
  if (execNbRangeDirty(&r->d->nbDirty, r->ended, va, n)) return 0;
  for (uint32_t k = 0; k < n; k += sizeof b) { const uint32_t c = n - k < sizeof b ? n - k : (uint32_t)sizeof b; if (!ml_read(r->d->mem, va + k, b, c) || memcmp(b, copy + k, c)) return 0; }
  return 1;
}
static int live_desc(LiveRead *r, uint32_t table, uint32_t at, uint64_t *va, uint64_t *bytes, uint32_t *stride) {
  uint32_t v[4];
  if (!live_read(r, execNbDescVa(r->b->view_heap, r->b->sampler_heap, table, at), v, sizeof v)) return 0;
  if (v[1] >> 31) { r->why = LV_DESC; return 0; }
  *va = execNbCbGuestVa(v, r->b->view_heap, r->b->sampler_heap); *bytes = execNbCbBytes(v); *stride = v[1] >> 16 & 0x3fffu;
  return 1;
}
static void live_free(LiveMesh *m) {
  free(m->group); free(m->bone); free(m->all);
  for (int i = 0; i < 3; i++) { free(m->part[i].copy); g_live_bytes -= m->part[i].n; m->part[i].copy = NULL; m->part[i].n = 0; }
  m->group = NULL; m->bone = NULL; m->all = NULL; m->groups = m->bones = m->distinct = 0; m->ticket = 0;
}
static uint8_t *live_part(LiveRead *r, LiveMesh *m, int i, uint64_t va, uint64_t n) {
  if (!n || n > 32u << 20 || g_live_bytes + n > LIVE_BYTES) { r->why = LV_ROOM; return NULL; }
  uint8_t *c = malloc((size_t)n);
  if (!c) { r->why = LV_ROOM; return NULL; }
  if (!live_read(r, va, c, n)) { free(c); return NULL; }
  m->part[i].va = va; m->part[i].n = (uint32_t)n; m->part[i].copy = c; g_live_bytes += n;
  return c;
}
// As the shaders do it: which bones the corners of each group take. Groups and corners it can't follow: 0.
static int live_make(LiveRead *r, LiveMesh *m, uint64_t size) {
  uint32_t h[2];
  if (!live_read(r, m->list, h, sizeof h)) return 0;
  const uint32_t count = h[0] & 0x1ffffu, base = 12u + 16u * count;
  const uint64_t bytes = (uint64_t)base + (uint64_t)m->tris * 4u, corners = (uint64_t)base + ((uint64_t)h[1] << 2);
  r->why = LV_FORM;
  if (!count || count > LIVE_GROUPS || bytes > size || corners >= size || size > 32u << 20) return 0;
  const uint8_t *const l = live_part(r, m, 0, m->list, size);   // the whole list: groups, triangle words, corner numbers
  if (!l) return 0;
  r->why = LV_FORM;
  const uint32_t *const word = (const uint32_t *)(l + base);
  m->group = calloc(count, sizeof *m->group);
  uint32_t *vert = malloc(count * 128ull * 4u), *first = calloc(count, 4), top = 0;
  int ok = m->group && vert && first;
  for (uint32_t t = 0, g = 0; ok && t < m->tris; t++) {                          // triangles of one group lie together, groups in their order
    const uint32_t k = word[t] >> 21;
    if (k >= count || (t && k < g) ) { ok = 0; break; }
    g = k;
    if (!m->group[k].n++) m->group[k].at = t;
  }
  for (uint32_t k = 0; ok && k < count; k++) {
    uint32_t s[2]; memcpy(s, l + 12u + 16u * k, 8);
    const uint32_t n = (s[0] & 127u) + 1u; const uint64_t at = corners + 2ull * ((s[0] << 2 & 0x10000u) | (s[1] & 0xffffu));
    if (at + n * 2ull > size) { ok = 0; break; }
    for (uint32_t t = m->group[k].at; t < m->group[k].at + m->group[k].n; t++) if ((word[t] & 127u) >= n || (word[t] >> 7 & 127u) >= n || (word[t] >> 14 & 127u) >= n) ok = 0;
    first[k] = n;
    for (uint32_t i = 0; i < n; i++) { uint16_t v; memcpy(&v, l + at + 2u * i, 2); vert[k * 128u + i] = v; if (v > top) top = v; }
  }
  const uint32_t over = m->flag ? h[0] >> 29 & 3u : 0u, sh = h[0] >> 17 & 31u, wide = (h[0] >> 17 & 0xfffu) != 0u;   // user word 15: 3: one bone for all, 2: a table with one bone a corner
  const uint32_t bf = m->head[8], wf = m->head[6], fmt = bf & 15u, bstep = bf >> 3 & 60u, wstep = wf >> 3 & 60u;
  const uint64_t boff = bf >> 7 & 0x1fffffcu, woff = wf >> 7 & 0x1fffffcu;
  const uint8_t *bb = NULL, *wb = NULL; uint32_t bw = 0;
  const BOOL weights = over != 3u && over != 2u;
  if (ok && over == 2u) { bb = live_part(r, m, 1, m->mesh + boff, (((uint64_t)top << sh) & ~3ull) + 4u); ok = bb != NULL; }
  if (ok && weights) {
    bw = fmt == 5u ? 1u : 2u;
    if (!bstep || !wstep) ok = 0;
    else { bb = live_part(r, m, 1, m->mesh + boff, (uint64_t)top * bstep + 4u * bw); wb = bb ? live_part(r, m, 2, m->mesh + woff, (uint64_t)top * wstep + 4u) : NULL; ok = wb != NULL; }
  }
  uint32_t room = 0; uint8_t *seen = calloc(65536, 1);
  ok = ok && seen;
  for (uint32_t k = 0; ok && k < count; k++) {
    m->group[k].bone = m->bones;
    for (uint32_t i = 0; ok && i < first[k]; i++) {
      const uint32_t v = vert[k * 128u + i]; uint32_t use[4], n = 0;
      if (over == 3u) use[n++] = h[0] >> 17 & 0xfffu;
      else if (over == 2u) { uint32_t w; const uint64_t a = (uint64_t)v << sh; memcpy(&w, bb + (a & ~3ull), 4); use[n++] = w >> (a & 3u) * 8u & (wide ? 0xffffu : 0xffu); }
      else for (uint32_t j = 0; j < 4u; j++) {                                   // the first counts always, the others where they weigh something
        uint32_t one = 0; memcpy(&one, bb + (uint64_t)v * bstep + j * bw, bw);
        if (!j || wb[(uint64_t)v * wstep + j]) use[n++] = one;
      }
      for (uint32_t j = 0; j < n; j++) {
        uint32_t q = m->group[k].bone;
        while (q < m->bones && m->bone[q] != use[j]) q++;
        if (q < m->bones) continue;
        if (m->bones == room) { uint16_t *b = realloc(m->bone, (room = room ? room * 2u : 512u) * 2ull); if (!b) { ok = 0; break; } m->bone = b; }
        m->bone[m->bones++] = (uint16_t)use[j];
        if (!seen[use[j]]) { seen[use[j]] = 1; m->distinct++; }
      }
    }
    m->group[k].bones = m->bones - m->group[k].bone;
  }
  if (ok && (m->distinct > LIVE_BONES || !(m->all = malloc(m->distinct * 2ull)))) ok = 0;
  if (ok) for (uint32_t i = 0, n = 0; i < 65536u; i++) if (seen[i]) m->all[n++] = (uint16_t)i;
  m->groups = count;
  free(vert); free(first); free(seen);
  return ok;
}
static LiveMesh *live_mesh(LiveRead *r, uint64_t list, uint64_t size, uint64_t mesh, uint32_t tris, uint32_t flag) {
  uint32_t head[9], i = (uint32_t)((list >> 2 ^ mesh << 7 ^ (uint64_t)tris * 0x9e3779b1u ^ flag) * 0x9e3779b97f4a7c15ull >> 52) % LIVE_ROWS;
  while (g_live[i].list && (g_live[i].list != list || g_live[i].mesh != mesh || g_live[i].tris != tris || g_live[i].flag != flag)) i = (i + 1u) % LIVE_ROWS;
  LiveMesh *const m = &g_live[i];
  const uint64_t ticket = r->d->f->ticket;
  if (m->list && m->ticket == ticket) { r->why = LV_FORM; return m->groups ? m : NULL; }
  if (!live_read(r, mesh, head, sizeof head)) return NULL;
  if (m->list && m->groups && !memcmp(head, m->head, sizeof head)) {
    int same = m->part[0].n == size;
    for (int k = 0; same && k < 3; k++) if (m->part[k].n) same = live_same(r, m->part[k].va, m->part[k].copy, m->part[k].n);
    if (same) { m->ticket = ticket; return m; }
  }
  if (!m->list && g_live_n >= LIVE_ROWS / 2u) { r->why = LV_ROOM; return NULL; }
  g_live_n += !m->list; g_live_count[m->list ? LV_AGAIN : LV_MADE]++;
  live_free(m);
  m->list = list; m->mesh = mesh; m->tris = tris; m->flag = flag; memcpy(m->head, head, sizeof head);
  const int ok = live_make(r, m, size);
  if (!ok) { const int why = r->why; live_free(m); r->why = why; }
  m->ticket = ticket;                                                            // one that does not fit is not tried again in this command buffer
  return ok ? m : NULL;
}
static void live_say(void) {
  char l[700]; const double f = g_live_frames ? (double)g_live_frames : 1.0;
  int n = snprintf(l, sizeof l, "[LIVE_PARTS] f3d=%llu %llu frames, a frame:", (unsigned long long)xnProf3dFrame(), (unsigned long long)g_live_frames);
  for (unsigned k = 0; k < LV_WHY; k++) { if (g_live_count[k]) n += snprintf(l + n, sizeof l - (size_t)n, " %s %.1f,", kLiveWhy[k], (double)g_live_count[k] / f); g_live_count[k] = 0; }
  fprintf(stderr, "%s triangles %.0f of %.0f, ranges %.1f, %.3f ms on this thread | %u meshes, %.1f MB\n", l, (double)g_live_tris[0] / f, (double)g_live_tris[1] / f,
          (double)g_live_runs / f, (double)g_live_ns * 1e-6 / f, g_live_n, (double)g_live_bytes / 1048576.0);
  memset(g_live_tris, 0, sizeof g_live_tris); g_live_runs = g_live_ns = g_live_frames = 0;
}
// The ranges of triangles to draw, or 0: draw all.
static uint32_t live_runs(__unsafe_unretained ExecMetal *d, const ExecStream *s, const ExecBind *b, uint32_t tris, uint32_t run[LIVE_RUNS + 1][2]) {
  LiveRead r = {.d = d, .b = b, .ended = d->e ? execEnded(d->e) : 0ull, .why = LV_UNREAD};
  uint32_t u[19], step, c[30];
  if (!s->upload || b->geometry.user_words < 19u || b->geometry.user_at > s->upload_bytes || s->upload_bytes - b->geometry.user_at < sizeof u) return live_no(LV_USER);
  memcpy(u, (const uint8_t *)s->upload + b->geometry.user_at, sizeof u);
  if (!(u[14] >> 31)) return live_no(LV_FORM);                                   // sign bit: the path with triangle words
  uint64_t list, size, cb, cbn, mats, matn, map, mapn; const uint32_t hdr[2] = {u[11], u[12] & 0xffffu};
  const uint32_t mv[4] = {hdr[0], hdr[1], 0u, 0u};
  const uint64_t mesh = execNbCbGuestVa(mv, b->view_heap, b->sampler_heap);
  if (!live_desc(&r, u[18], u[14] << 5, &list, &size, &step) || !live_desc(&r, u[9], 0u, &cb, &cbn, &step) || cbn < sizeof c || !live_read(&r, cb, c, sizeof c)) return live_no(r.why);
  if (!live_desc(&r, u[8], 0xa0u, &mats, &matn, &step)) return live_no(r.why);
  if (step != 48u) return live_no(LV_DESC);
  if (c[29] != UINT32_MAX && !live_desc(&r, u[8], 0xac0u, &map, &mapn, &step)) return live_no(r.why);
  const LiveMesh *const m = live_mesh(&r, list, size, mesh, tris, u[15] >> 31);
  if (!m) return live_no(r.why);
  static uint8_t zero[65536];                                                    // by bone number, valid for the bones of this mesh
  uint32_t hidden = 0;
  for (uint32_t i = 0; i < m->distinct; i++) {
    uint32_t q = m->all[i], w[12], any = 0;
    if (c[29] != UINT32_MAX) {
      q += c[21]; uint32_t e; const uint32_t bit = 1u << (q & 15u), hi = q & 0xfffff000u; const uint64_t at = (uint64_t)c[29] + (q >> 2 & 0x3fcu);
      if (at + 4u > mapn) return live_no(LV_DESC);
      if (!live_read(&r, map + at, &e, 4)) return live_no(r.why);
      q = e & bit ? hi | ((e >> 16) + (uint32_t)__builtin_popcount((bit - 1u) & e & 0xffffu) + 1u) : hi;
    }
    const uint64_t at = ((uint64_t)c[12] + (q & 0xfffu)) * 48u;
    if (at + 48u > matn) return live_no(LV_DESC);
    if (!live_read(&r, mats + at, w, sizeof w)) return live_no(r.why);
    for (int k = 0; k < 12; k++) any |= w[k] << 1;                               // both zeros count
    zero[m->all[i]] = !any; hidden += !any;
  }
  if (!hidden) return live_no(LV_ALL);
  uint32_t part[LIVE_GROUPS + 1][2], n = 1;
  part[0][0] = 0; part[0][1] = 1;                                                // the first triangle writes the draw's record
  for (uint32_t k = 0; k < m->groups; k++) {
    const LiveGroup *const g = &m->group[k]; uint32_t j = 0;
    if (!g->n) continue;
    while (j < g->bones && zero[m->bone[g->bone + j]]) j++;
    if (j == g->bones) continue;
    if (g->at <= part[n - 1u][1] + LIVE_GAP) { if (g->at + g->n > part[n - 1u][1]) part[n - 1u][1] = g->at + g->n; }
    else { part[n][0] = g->at; part[n++][1] = g->at + g->n; }
  }
  while (n > LIVE_RUNS) {                                                        // close the smallest gap
    uint32_t best = 1;
    for (uint32_t i = 2; i < n; i++) if (part[i][0] - part[i - 1u][1] < part[best][0] - part[best - 1u][1]) best = i;
    part[best - 1u][1] = part[best][1]; memmove(&part[best], &part[best + 1u], (n - best - 1u) * sizeof part[0]); n--;
  }
  uint32_t sum = 0;
  for (uint32_t i = 0; i < n; i++) sum += part[i][1] - part[i][0];
  if (sum + LIVE_GAP >= tris) return live_no(LV_ALL);
  memcpy(run, part, n * sizeof part[0]);
  g_live_count[LV_CUT]++; g_live_tris[0] += sum; g_live_tris[1] += tris; g_live_runs += n;
  return n;
}
static uint32_t live_parts(__unsafe_unretained ExecMetal *d, const ExecStream *s, const ExecBind *b, const ExecDraw *x, BOOL fits, uint32_t run[LIVE_RUNS + 1][2]) {
  if (t_live_force == 1u) return 0;
  const uint64_t frame = xnProf3dFrame();
  if (frame != g_live_frame) { g_live_frame = frame; g_live_frames++; if (g_live_frames >= 600u) live_say(); }
  if (!fits || x->count[0] < 3u || x->count[0] / 3u * 3u != x->count[0] || x->count[0] > LIVE_IDS || x->instances != 1u || x->first) return (uint32_t)live_no(LV_SHAPE);
  if (!g_live_ids) {
    id<MTLBuffer> ids = [d->device newBufferWithLength:LIVE_IDS * 4u options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
    if (!ids) return (uint32_t)live_no(LV_ROOM);
    uint32_t *const p = ids.contents;
    for (uint32_t i = 0; i < LIVE_IDS; i++) p[i] = i;
    resident_ensure(d, ids, XN_LEDGER_PIPELINE); g_live_ids = ids;
  }
  const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  const uint32_t n = live_runs(d, s, b, x->count[0] / 3u, run);
  g_live_ns += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0;
  return n;
}
