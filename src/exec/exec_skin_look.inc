// Part of exec_metal.m (encoding thread); measuring only, off by default. `set SKIN_LOOK 1`: for every skinning job the title hands over:
// would it write what it wrote in the frame before? Five shaders. User words: 4 table read, 5 table written, 6 first record, 7 records, 8
// flags, 9 a number of its own, 10 descriptors by number. A record has 176 bytes and names streams, bones and targets by places that may
// move from frame to frame, so the content behind them is compared, in parts. A record counts as the same when the frame before had one
// with the same content in all parts; for a part that differs alone, all others were there. Nothing is left out here. Memory is read at
// hand-over; parts under a GPU write that hasn't ended are counted, bones and block are read once more when the GPU has ended the ticket.
uint32_t g_xn_skin_look;
enum { SK_REC, SK_SRC, SK_BONES, SK_BLOCK, SK_PREV, SK_MOVE, SK_GROUND, SK_CONST, SK_DENT, SK_PARTS, SK_ALL = SK_PARTS, SK_SHAPE, SK_ALL_TO, SK_SHAPE_TO, SK_WAYS, SK_TAB = 1 << 18, SK_SRCS = 4096, SK_IDX = 1024, SK_LATE = 8192 };
static const char *const kSkPart[SK_PARTS] = {"record", "source", "bones", "block", "bones before", "transforms", "ground", "constant", "dents"};
static const struct { uint32_t sh; const char *name; } kSkin[5] = {{0x0a7f019bu, "plain"}, {0xe1d81158u, "rigid"}, {0xe00f66beu, "dented rigid"}, {0x4aa62061u, "dented"}, {0x0a0590a0u, "dented with motion"}};
static uint8_t skin_kind(uint64_t guest) { for (uint8_t i = 0; i < 5u; i++) if (kSkin[i].sh == (uint32_t)(guest >> 32)) return (uint8_t)(i + 1u); return 0u; }
typedef struct { uint64_t key, hash, at; uint32_t n, bad; uint16_t idx[SK_IDX]; } SkSrc;
static struct {
  uint64_t *tab[2]; uint32_t cur, frames, nlate, late_at; uint64_t frame, last, ns, unread, many, full; SkSrc *src;
  struct { uint64_t ticket, va, hash; uint32_t len; } *late; uint64_t late_ok, late_bad, late_lost;
  struct { uint64_t disp, disp_same, disp_shape, recs, verts, same[SK_WAYS], alone[SK_PARTS], gpu[SK_PARTS], two[SK_PARTS][SK_PARTS], more, out, hverts, hid, hid_at, hid_recs, runs, hrecs; } n[5];
  uint64_t why[8];   // records not compared, by the reason in sk_src or 7 for the rest
} g_sk;
static uint64_t sk_hash(uint64_t h, const void *v, uint64_t n) {
  const uint8_t *p = v;
  for (; n >= 8u; p += 8, n -= 8u) { uint64_t w; memcpy(&w, p, 8); h = (h ^ w) * 0x9e3779b97f4a7c15ull; h ^= h >> 29; }
  for (; n; p++, n--) h = (h ^ *p) * 0x100000001b3ull;
  return h;
}
static uint32_t sk_u32(uint32_t bits) { float f; memcpy(&f, &bits, 4); return !(f > 0.0f) ? 0u : f >= 4294967296.0f ? UINT32_MAX : (uint32_t)f; }   // as the console converts
static int sk_has(const uint64_t *t, uint64_t h) { for (uint32_t i = (uint32_t)(h >> 40) & (SK_TAB - 1u), k = 0; k < 64u; k++, i = (i + 1u) & (SK_TAB - 1u)) { if (t[i] == h) return 1; if (!t[i]) return 0; } return 0; }
static void sk_put(uint64_t *t, uint64_t h) { for (uint32_t i = (uint32_t)(h >> 40) & (SK_TAB - 1u), k = 0; k < 64u; k++, i = (i + 1u) & (SK_TAB - 1u)) { if (t[i] == h) return; if (!t[i]) { t[i] = h; return; } } g_sk.full++; }
// content of [va, va + n) into *h; dirty: a GPU write to it hasn't ended
static int sk_take(__unsafe_unretained ExecMetal *d, uint64_t *h, uint64_t va, uint64_t n, int late, uint64_t *dirty) {
  static uint8_t buf[1u << 23];
  if (!n) return 1;
  if (n > sizeof buf) { g_sk.many++; return 0; }
  const uint64_t ended = d->e ? execEnded(d->e) : 0ull;
  if (execNbRangeDirty(&d->nbDirty, ended, va, n)) *dirty = 1u;
  if (!ml_read(d->mem, va, buf, n)) { g_sk.unread++; return 0; }
  *h = sk_hash(*h, buf, n);
  if (late && g_sk.nlate - g_sk.late_at < SK_LATE) {
    __typeof__(&g_sk.late[0]) l = &g_sk.late[g_sk.nlate++ % SK_LATE];
    l->ticket = d->f->ticket; l->va = va; l->len = (uint32_t)n; l->hash = sk_hash(1u, buf, n);
  }
  return 1;
}
static void sk_late(__unsafe_unretained ExecMetal *d) {
  static uint8_t buf[4096];
  const uint64_t ended = d->e ? execEnded(d->e) : 0ull;
  for (; g_sk.late_at < g_sk.nlate; g_sk.late_at++) {
    __typeof__(&g_sk.late[0]) l = &g_sk.late[g_sk.late_at % SK_LATE];
    if (l->ticket > ended) break;
    if (ended > l->ticket + 8u || l->len > sizeof buf || !ml_read(d->mem, l->va, buf, l->len)) g_sk.late_lost++;   // read too late: the title may have written the next frame there
    else if (sk_hash(1u, buf, l->len) == l->hash) g_sk.late_ok++; else g_sk.late_bad++;
  }
}
// the source of a record: its streams, and the bone numbers its corners carry (with weight), as the record sees them before the map
static const SkSrc *sk_src(__unsafe_unretained ExecMetal *d, const uint32_t *r, uint64_t va, uint64_t cap, uint64_t *dirty) {
  uint64_t key = sk_hash(3u, r, 56u); key = sk_hash(key, &r[17], 4u); key = sk_hash(key, &r[22], 8u); key = sk_hash(key, &r[29], 4u); key = sk_hash(key, &va, 8u) | 1u;
  SkSrc *s = &g_sk.src[(key >> 40) & (SK_SRCS - 1u)];
  const uint32_t n = r[17];
  if (s->key == key && g_sk.frames < s->at + 32u) { if (s->bad) g_sk.why[s->bad]++; return s->bad ? NULL : s; }   // looked at again every 32 frames
  s->key = key; s->at = g_sk.frames; s->n = 0u; s->hash = 5u;
#define SK_NO(w) do { s->bad = (w); g_sk.why[w]++; return NULL; } while (0)
  if (!n || n > 500000u) SK_NO(1u);
  const uint32_t dent = sk_u32(r[22]), dent_step = sk_u32(r[23]);
  const uint64_t st[7][2] = {{r[0], r[1]}, {r[2], r[3]}, {r[4], r[5]}, {r[6], r[7]}, {r[8], r[9]}, {r[10], r[11]}, {r[12], r[13]}};
  int ok = sk_take(d, &s->hash, va, 128u < cap ? 128u : cap, 0, dirty);
  for (int i = 0; i < 7 && ok; i++) if (st[i][1]) ok = st[i][1] <= 64u && st[i][0] + st[i][1] * (n - 1u) + 4u <= cap && sk_take(d, &s->hash, va + st[i][0], st[i][1] * (n - 1u) + 4u, 0, dirty);
  if (ok && dent_step && dent_step <= 64u && (uint64_t)dent + (uint64_t)dent_step * n <= cap) ok = sk_take(d, &s->hash, va + dent, (uint64_t)dent_step * n, 0, dirty);
  if (!ok) SK_NO(2u);
  static uint8_t seen[4096], ib[1u << 23], wb[1u << 22];
  memset(seen, 0, sizeof seen);
  for (int k = 0; k < 2; k++) {
    const uint32_t io = r[k ? 10 : 6], is = r[k ? 11 : 7], wo = r[k ? 12 : 8], ws = r[k ? 13 : 9];
    if (!is) continue;
    if (!ws && k) continue;   // without weights the first number counts alone, with weight 1; the second four not at all
    const uint32_t one = is == 16u ? 4u : is == 8u ? 2u : 1u;   // as the shaders read it: every other step is four bytes, also inside a longer row
    if ((uint64_t)is * n > sizeof ib || (uint64_t)ws * n > sizeof wb) SK_NO(4u);
    if (!ml_read(d->mem, va + io, ib, (uint64_t)is * (n - 1u) + 4u * one) || (ws && !ml_read(d->mem, va + wo, wb, (uint64_t)ws * (n - 1u) + 4u))) SK_NO(5u);
    for (uint32_t v = 0; v < n; v++) for (uint32_t c = 0; c < 4u; c++) {
      if (ws ? !wb[(uint64_t)ws * v + c] : c != 0u) continue;
      uint32_t b = 0;
      memcpy(&b, ib + (uint64_t)is * v + c * one, one);
      seen[(b + sk_u32(r[29])) & 4095u] = 1u;
    }
  }
  for (uint32_t i = 0; i < 4096u; i++) if (seen[i]) { if (s->n == SK_IDX) { g_sk.many++; SK_NO(6u); } s->idx[s->n++] = (uint16_t)i; }
  s->bad = 0u;
#undef SK_NO
  return s;
}
// Every 16th frame: the corners all of whose bones (with weight) have a matrix without size. The title hides the other parts of a wreck that way. dead: by bone number as the source has it, 1 = the matrix is all zeros, 2 = no size but a place.
static void sk_hidden(__unsafe_unretained ExecMetal *d, __typeof__(&g_sk.n[0]) h, const uint32_t *r, uint64_t va, const uint8_t *dead) {
  static uint8_t ib[2][1u << 23], wb[2][1u << 22];
  const uint32_t n = r[17], add = sk_u32(r[29]);
  for (int k = 0; k < 2; k++) {
    const uint64_t is = r[k ? 11 : 7], ws = r[k ? 13 : 9];
    if (is && (is * n > sizeof ib[k] || ws * n > sizeof wb[k] || !ml_read(d->mem, va + r[k ? 10 : 6], ib[k], is * (n - 1u) + (is == 16u ? 16u : is == 8u ? 8u : 4u)) || (ws && !ml_read(d->mem, va + r[k ? 12 : 8], wb[k], ws * (n - 1u) + 4u)))) return;
  }
  uint64_t hid = 0, at = 0, runs = 0; int before = 0;
  for (uint32_t v = 0; v < n; v++) {
    int any = 0, live = 0, place = 0;
    for (int k = 0; k < 2 && !live; k++) {
      const uint32_t is = r[k ? 11 : 7], ws = r[k ? 13 : 9];
      if (is) for (uint32_t c = 0; c < 4u && !live; c++) {
        if (ws ? !wb[k][(uint64_t)ws * v + c] : k || c) continue;
        uint32_t b = 0; memcpy(&b, ib[k] + (uint64_t)is * v + c * (is == 16u ? 4u : is == 8u ? 2u : 1u), is == 16u ? 4u : is == 8u ? 2u : 1u);
        const uint8_t z = dead[(b + add) & 4095u];
        any = 1; live = !z; place |= z == 2u;
      }
    }
    const int h0 = any && !live;
    hid += (uint64_t)h0; at += (uint64_t)(h0 && place); runs += (uint64_t)(h0 && !before); before = h0;
  }
  h->hverts += n; h->hid += hid; h->hid_at += at; h->runs += runs; h->hrecs++; if (hid == n) h->hid_recs += n;
}
static void sk_say(void) {
  if (!g_sk.frames) return;
  for (int i = 0; i < 5; i++) {
    __typeof__(&g_sk.n[0]) n = &g_sk.n[i];
    if (!n->recs) continue;
    char a[900]; size_t at = 0; a[0] = 0;
    for (int p = 0; p < SK_PARTS; p++) if (n->alone[p] || n->gpu[p]) at += (size_t)snprintf(a + at, sizeof a - at, " %s %.0f%%%s", kSkPart[p], 100.0 * (double)n->alone[p] / (double)n->verts, n->gpu[p] ? " (GPU)" : "");
    for (int o = 0; o < SK_PARTS; o++) for (int q = o + 1; q < SK_PARTS; q++) if (n->two[o][q] * 100u >= n->verts && at + 60u < sizeof a) at += (size_t)snprintf(a + at, sizeof a - at, " %s+%s %.0f%%", kSkPart[o], kSkPart[q], 100.0 * (double)n->two[o][q] / (double)n->verts);
    if (at + 60u < sizeof a) at += (size_t)snprintf(a + at, sizeof a - at, "; NOT COMPARED %.0f%%", 100.0 * (double)n->out / (double)n->verts);
    if (n->more && at + 60u < sizeof a) at += (size_t)snprintf(a + at, sizeof a - at, " three or more, or new %.0f%%", 100.0 * (double)n->more / (double)n->verts);
#define SK_P(w) (100.0 * (double)n->same[w] / (double)n->verts)
    fprintf(stderr, "[SKIN_LOOK] f3d=%llu %s: a frame %.1f jobs, %.1f records, %.0f corners; of the corners all the same %.0f%%, target too %.0f%%; positions the same %.0f%%, target too %.0f%%; whole jobs the same %.0f%%, positions %.0f%%; only this part differs:%s\n",
      (unsigned long long)g_sk.frame, kSkin[i].name, (double)n->disp / g_sk.frames, (double)n->recs / g_sk.frames, (double)n->verts / g_sk.frames, SK_P(SK_ALL), SK_P(SK_ALL_TO), SK_P(SK_SHAPE), SK_P(SK_SHAPE_TO),
      100.0 * (double)n->disp_same / (double)n->disp, 100.0 * (double)n->disp_shape / (double)n->disp, a);
#undef SK_P
    if (n->hverts) fprintf(stderr, "[SKIN_LOOK] f3d=%llu %s: hidden by bones without size: %.0f%% of %.0f corners a frame (%.0f%% keep a place, the others are all zeros); %.0f%% in records hidden as a whole; %.1f stretches of hidden corners a record\n", (unsigned long long)g_sk.frame, kSkin[i].name,
      100.0 * (double)n->hid / (double)n->hverts, (double)n->verts / g_sk.frames, 100.0 * (double)n->hid_at / (double)n->hverts, 100.0 * (double)n->hid_recs / (double)n->hverts, (double)n->runs / (double)n->hrecs);
  }
  fprintf(stderr, "[SKIN_LOOK] f3d=%llu frames %u, %.2f ms a frame for looking; bones and block read again after the GPU: %llu the same, %llu changed, %llu too late; not readable %llu, too much %llu, table full %llu\n", (unsigned long long)g_sk.frame, g_sk.frames,
    (double)g_sk.ns / 1e6 / g_sk.frames, (unsigned long long)g_sk.late_ok, (unsigned long long)g_sk.late_bad, (unsigned long long)g_sk.late_lost, (unsigned long long)g_sk.unread, (unsigned long long)g_sk.many, (unsigned long long)g_sk.full);
  fprintf(stderr, "[SKIN_LOOK] f3d=%llu records not compared a frame: corners %.1f, streams %.1f, index size %.1f, too large %.1f, not readable %.1f, too many bones %.1f, other %.1f\n", (unsigned long long)g_sk.frame,
    (double)g_sk.why[1] / g_sk.frames, (double)g_sk.why[2] / g_sk.frames, (double)g_sk.why[3] / g_sk.frames, (double)g_sk.why[4] / g_sk.frames, (double)g_sk.why[5] / g_sk.frames, (double)g_sk.why[6] / g_sk.frames, (double)g_sk.why[7] / g_sk.frames);
  memset(g_sk.why, 0, sizeof g_sk.why);
  memset(g_sk.n, 0, sizeof g_sk.n); g_sk.frames = 0u; g_sk.ns = g_sk.unread = g_sk.many = g_sk.full = g_sk.late_ok = g_sk.late_bad = g_sk.late_lost = 0u;
  for (uint32_t i = 0; i < SK_SRCS; i++) g_sk.src[i].key = 0u;   // their age counts these frames
}
static __attribute__((noinline, cold)) void sk_note(__unsafe_unretained ExecMetal *d, const ExecStream *s, const ExecDispatch *x, const ExecBind *b, uint8_t kind) {
  const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW), frame = xnProf3dFrame();
  if (!g_sk.src) {
    g_sk.tab[0] = calloc(SK_TAB, 8u); g_sk.tab[1] = calloc(SK_TAB, 8u); g_sk.late = calloc(SK_LATE, sizeof *g_sk.late); g_sk.src = calloc(SK_SRCS, sizeof *g_sk.src);
    if (!g_sk.tab[0] || !g_sk.tab[1] || !g_sk.late || !g_sk.src) { fprintf(stderr, "[SKIN_LOOK] no memory\n"); __atomic_store_n(&g_xn_skin_look, 0u, __ATOMIC_RELAXED); return; }
  }
  if (frame != g_sk.frame) {
    if (g_sk.frames >= 60u) sk_say();
    if (frame > g_sk.frame + 2u) { memset(g_sk.tab[g_sk.cur], 0, SK_TAB * 8u); g_sk.late_at = g_sk.nlate; }   // was off: nothing to compare with
    g_sk.frame = frame; g_sk.frames++; g_sk.cur ^= 1u; memset(g_sk.tab[g_sk.cur], 0, SK_TAB * 8u);
  }
  sk_late(d);
  __typeof__(&g_sk.n[0]) n = &g_sk.n[kind - 1u];
  uint32_t u[11], ta[0x310 / 4], tb[0x110 / 4], v[4];
  const uint64_t vh = b->view_heap, sm = b->sampler_heap;
  n->disp++;
  if (!s->upload || b->compute.user_at + sizeof u > s->upload_bytes) { g_sk.unread++; return; }
  memcpy(u, (const uint8_t *)s->upload + b->compute.user_at, sizeof u);
  if (!u[7] || u[7] > 4096u || !ml_read(d->mem, execNbDescVa(vh, sm, u[4], 0u), ta, sizeof ta) || !ml_read(d->mem, execNbDescVa(vh, sm, u[5], 0u), tb, sizeof tb)) { g_sk.unread++; return; }
#define SK_VA(t, at) execNbCbGuestVa((t) + (at) / 4u, vh, sm)
#define SK_STEP(t, at) ((t)[(at) / 4u + 1u] >> 16 & 0x3fffu)
  const uint64_t recs = SK_VA(ta, 0x1c0), bones = SK_VA(ta, 0x20), block = SK_VA(ta, 0x2e0), moves = SK_VA(tb, 0x40), to = SK_VA(tb, 0xe0), desc = execNbDescVa(vh, sm, u[10], 0u);
  const uint32_t bstep = SK_STEP(ta, 0x20), mstep = SK_STEP(tb, 0x40), tstep = SK_STEP(tb, 0xe0);
  int all = 1, shape = 1;
  uint64_t dents = 7u; int dents_done = 0, dents_ok = 1; uint64_t dents_gpu = 0;
  for (uint32_t i = 0; i < u[7]; i++) {
    uint32_t r[44];
    uint64_t h[SK_PARTS], gpu[SK_PARTS] = {0};
    for (int p = 0; p < SK_PARTS; p++) h[p] = 100u + (uint64_t)p;
    if (!ml_read(d->mem, recs + (uint64_t)(u[6] + i) * 176u, r, sizeof r)) { g_sk.unread++; g_sk.why[7]++; all = shape = 0; continue; }
    const uint32_t cnt = r[17];
    n->recs++; n->verts += cnt;
    if (execNbRangeDirty(&d->nbDirty, d->e ? execEnded(d->e) : 0ull, recs + (uint64_t)(u[6] + i) * 176u, 176u)) gpu[SK_REC] = 1u;
    int ok = 1;
    uint32_t c[44]; memcpy(c, r, sizeof c);   // without places and numbers of descriptors: what they lead to is compared
    c[14] = c[16] = c[18] = c[24] = c[31] = c[42] = c[43] = 0u; c[15] &= 0xff000000u; c[19] &= 0xff000000u;
    if (kind != 5u) c[27] = 0u;   // read by the shader with motion only
    const uint32_t flags = kind <= 2u ? u[8] & 2u : 0u;
    h[SK_REC] = sk_hash(sk_hash(h[SK_REC], c, sizeof c), &flags, 4u); h[SK_REC] = sk_hash(h[SK_REC], &kind, 1u);
    ok &= ml_read(d->mem, desc + (uint64_t)r[18] * 32u, v, sizeof v);
    const SkSrc *src = ok ? sk_src(d, r, execNbCbGuestVa(v, vh, sm), execNbCbBytes(v), &gpu[SK_SRC]) : NULL;
    if (!src) ok = 0;
    else {
      h[SK_SRC] ^= src->hash;
      uint32_t map[256]; const uint32_t mo = sk_u32(r[24]);
      if (mo != UINT32_MAX && !ml_read(d->mem, block + mo, map, sizeof map)) { ok = 0; g_sk.unread++; }
      const uint32_t before = sk_u32(r[43]);
      const int look = g_sk.frames % 16u == 1u;
      static uint8_t dead[4096]; if (look) memset(dead, 0, sizeof dead);
      for (uint32_t k = 0; ok && k < src->n; k++) {
        uint32_t bi = src->idx[k];
        if (mo != UINT32_MAX) { const uint32_t w = map[bi >> 4], bit = 1u << (bi & 15u); bi = w & bit ? ((w >> 16) + (uint32_t)__builtin_popcount(w & (bit - 1u)) + 1u) & 4095u : 0u; }
        ok &= sk_take(d, &h[SK_BONES], bones + (uint64_t)(r[14] + bi) * bstep, 48u, 1, &gpu[SK_BONES]);
        float f[12];
        if (look && ml_read(d->mem, bones + (uint64_t)(r[14] + bi) * bstep, f, sizeof f)) {
          int size = 0; for (int e = 0; e < 12; e++) size |= e % 4 != 3 && f[e] != 0.0f;
          dead[src->idx[k]] = size ? 0u : f[3] != 0.0f || f[7] != 0.0f || f[11] != 0.0f ? 2u : 1u;
        }
        if (kind == 2u) ok &= sk_take(d, &h[SK_PREV], bones + (uint64_t)(before + bi) * bstep, 48u, 0, &gpu[SK_PREV]);
      }
      if (look && ok) sk_hidden(d, n, r, execNbCbGuestVa(v, vh, sm), dead);
    }
    if (r[31] != UINT32_MAX) ok &= sk_take(d, &h[SK_BLOCK], block + r[31], 112u, 1, &gpu[SK_BLOCK]);
    if (kind == 5u) { if (sk_u32(r[26])) ok &= sk_take(d, &h[SK_BLOCK], block + sk_u32(r[27]), 80u, 1, &gpu[SK_BLOCK]); }   // its motion records are not followed: see the report
    if (kind <= 3u && (r[15] >> 25)) { const uint32_t mi = sk_u32(r[42]); ok &= sk_take(d, &h[SK_MOVE], moves + (uint64_t)mi * 2u * mstep, 60u, 0, &gpu[SK_MOVE]) && sk_take(d, &h[SK_MOVE], moves + (uint64_t)(mi * 2u + 1u) * mstep, 60u, 0, &gpu[SK_MOVE]); }
    if (flags && u[9] != UINT32_MAX) ok &= sk_take(d, &h[SK_GROUND], block + u[9], 84u, 0, &gpu[SK_GROUND]) && sk_take(d, &h[SK_CONST], SK_VA(tb, 0x100), 16u, 0, &gpu[SK_CONST]);
    if (kind >= 3u) {   // the dents: object -> its row -> where the header and the samples start; the samples the header's rows of eight 16-bit numbers name
      if (!dents_done) {
        dents_done = 1;
        uint32_t o1 = 0, pq[3] = {UINT32_MAX, 0, 0}, h0[4], h1[4];
        const uint64_t heads = SK_VA(ta, 0x160), samples = SK_VA(ta, 0x260);
        const uint32_t hs = SK_STEP(ta, 0x160), ss = SK_STEP(ta, 0x260);
        dents_ok = ml_read(d->mem, SK_VA(ta, 0x300) + (uint64_t)(u[9] & 0xffffffu) * 48u + 36u, &o1, 4u) && ml_read(d->mem, SK_VA(ta, 0x280) + (uint64_t)(o1 >> 16) * 1580u + 1540u, pq, sizeof pq);
        if (dents_ok && pq[0] != UINT32_MAX) {
          static uint16_t cell[8192][8]; uint32_t most = 0;
          dents_ok = hs == 16u && ss && ss <= 16u && ml_read(d->mem, heads + (uint64_t)pq[2] * hs, h0, 16u) && ml_read(d->mem, heads + (uint64_t)(pq[2] + 1u) * hs, h1, 16u) && h0[3] <= 8192u;
          if (dents_ok) dents_ok = ml_read(d->mem, heads + (uint64_t)(pq[2] + h1[1]) * hs, cell, 16ull * h0[3]);
          if (dents_ok) for (uint32_t k = 0; k < h0[3]; k++) for (int e = 0; e < 8; e++) if (cell[k][e] > most) most = cell[k][e];
          dents = dents_ok ? sk_hash(sk_hash(dents, h0, 16u), cell, 16ull * h0[3]) : dents;
          dents_ok = dents_ok && sk_take(d, &dents, samples + (uint64_t)pq[0] * ss, (uint64_t)(most + 1u) * ss, 0, &dents_gpu);
        }
        if (!dents_ok) g_sk.unread++;
      }
      h[SK_DENT] ^= dents; gpu[SK_DENT] = dents_gpu; ok &= dents_ok;
    }
    for (int p = 0; p < SK_PARTS; p++) if (gpu[p]) n->gpu[p] += cnt;
    if (!ok) { if (src) g_sk.why[7]++; n->out += cnt; all = shape = 0; continue; }
    const uint64_t t = to + (uint64_t)(r[16] + (r[19] & 0xffffffu)) * tstep;
    uint64_t w[SK_WAYS + SK_PARTS];   // all, shape, both with the target; then all but one
    w[SK_ALL] = w[SK_SHAPE] = 11u;
    for (int p = 0; p < SK_PARTS; p++) { w[SK_ALL] = sk_hash(w[SK_ALL], &h[p], 8u); if (p != SK_PREV && p != SK_MOVE) w[SK_SHAPE] = sk_hash(w[SK_SHAPE], &h[p], 8u); }
    w[SK_ALL_TO] = sk_hash(w[SK_ALL], &t, 8u); w[SK_SHAPE_TO] = sk_hash(w[SK_SHAPE], &t, 8u);
    for (int o = 0; o < SK_PARTS; o++) { w[o] = 13u + (uint64_t)o; for (int p = 0; p < SK_PARTS; p++) if (p != o) w[o] = sk_hash(w[o], &h[p], 8u); }
    const uint64_t *old = g_sk.tab[g_sk.cur ^ 1u]; uint64_t *now = g_sk.tab[g_sk.cur];
    int had[SK_WAYS];
    for (int o = 0; o < SK_WAYS; o++) { w[o] = sk_hash(17u + (uint64_t)o, &w[o], 8u) | 1u; had[o] = sk_has(old, w[o]); sk_put(now, w[o]); }
    for (int o = SK_ALL; o < SK_WAYS; o++) if (had[o]) n->same[o] += cnt;
    int one = had[SK_ALL], two = 0;
    if (!had[SK_ALL]) for (int o = 0; o < SK_PARTS; o++) if (had[o]) { n->alone[o] += cnt; one = 1; }
    for (int o = 0; o < SK_PARTS; o++) for (int q = o + 1; q < SK_PARTS; q++) {   // all but these two
      uint64_t z = 1000u + (uint64_t)(o * SK_PARTS + q);
      for (int p = 0; p < SK_PARTS; p++) if (p != o && p != q) z = sk_hash(z, &h[p], 8u);
      z |= 1u;
      if (!one && sk_has(old, z)) { n->two[o][q] += cnt; two = 1; }
      sk_put(now, z);
    }
    if (!one && !two) n->more += cnt;
    all &= had[SK_ALL_TO]; shape &= had[SK_SHAPE_TO];
  }
  (void)x;
  n->disp_same += (uint64_t)all; n->disp_shape += (uint64_t)shape;
  g_sk.ns += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0;
#undef SK_VA
#undef SK_STEP
}
