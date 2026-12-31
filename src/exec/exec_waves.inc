// exec_waves.inc, measuring only (included by exec_metal.m; encoding thread, main queue). `set WAVES 1..3` in a control script, with XNATIVE_PASS_TRACE on in every frame.
// Time stamps inside a compute encoder give no time per job. So one frame is written down as the plan (every compute job in order, and whether a barrier stood in front of it),
// and each frame after it takes ONE group of the plan out: the encoder ends in front of it, the group gets an encoder of its own that waits for everything earlier, and what
// follows waits for the group. The rest of the frame stays as it is. The pass trace has the times; the lines here say which pass is which group.
//   1  waves: jobs with no barrier between them      2  every job of a wave of 2 to 40 jobs alone      3  both, one after the other
// A frame begins at the shader kWaveFirst, which runs once a frame. Every 16th item is an empty pass (a 16 byte fill): the fixed price to take off.
// Good for a view that stands still only: a group is found again by its first shader and how often that has run in the frame.
// The console does the same work either way; the picture may not change.
uint32_t g_xn_waves;
enum { WAVE_JOBS = 8192, WAVE_ITEMS = 6144 };
static const uint32_t kWaveFirst = 0x97880fcdu;   // CS_ComputeDerivedLightClusters, upper half of the guest hash
typedef struct { uint32_t key32, occ; uint8_t bar, ind; } WaveJob;
typedef struct { uint32_t at, n; uint8_t kind; } WaveItem;   // kind 0 wave, 1 single job, 2 empty
static struct {
  uint32_t mode, state;            // state 0 off, 1 waits for a frame to begin, 2 writes the plan, 3 tours
  uint32_t njobs, nitems, item, round, seq, left, done, sum, miss;
  uint64_t bars, first_ticket; uint32_t first_pass;
  WaveJob job[WAVE_JOBS]; WaveItem items[WAVE_ITEMS];
  uint32_t key[4096], cnt[4096], sums[WAVE_ITEMS];
} g_wv;
static uint32_t wave_occ(uint32_t key32) {   // which time this shader runs in the frame, from 0
  uint32_t i = (key32 * 2654435761u) >> 20;
  for (uint32_t k = 0; k < 4096u; k++, i = (i + 1u) & 4095u) {
    if (g_wv.cnt[i] && g_wv.key[i] != key32) continue;
    g_wv.key[i] = key32;
    return g_wv.cnt[i]++;
  }
  return UINT32_MAX;
}
static void wave_plan_done(void) {
  uint32_t n = g_wv.njobs, m = 0;
#define WAVE_ADD(a, c, k) do { if (m < WAVE_ITEMS) g_wv.items[m++] = (WaveItem){(a), (c), (k)}; if (m % 16u == 1u && m < WAVE_ITEMS) g_wv.items[m++] = (WaveItem){(a), 0u, 2u}; } while (0)
  for (uint32_t pass = 0; pass < 2u; pass++) {
    if (!(g_wv.mode & (1u << pass))) continue;
    for (uint32_t a = 0, b; a < n; a = b) {
      for (b = a + 1u; b < n && !g_wv.job[b].bar; b++) {}
      if (!pass) WAVE_ADD(a, b - a, 0u);
      else if (b - a >= 2u && b - a <= 40u) for (uint32_t i = a; i < b; i++) WAVE_ADD(i, 1u, 1u);
    }
  }
#undef WAVE_ADD
  g_wv.nitems = m;
  for (uint32_t i = 0; i < m; i++) {
    uint32_t s = 0;
    for (uint32_t k = 0; k < g_wv.items[i].n; k++) s = s * 31u + g_wv.job[g_wv.items[i].at + k].key32;
    g_wv.sums[i] = s;
    fprintf(stderr, "[WAVE_ITEM] %u kind=%u at=%u n=%u\n", i, g_wv.items[i].kind, g_wv.items[i].at, g_wv.items[i].n);
  }
  fprintf(stderr, "[WAVE_PLAN] jobs=%u items=%u%s\n", n, m, m >= WAVE_ITEMS || n >= WAVE_JOBS ? " FULL" : "");
}
static void wave_frame(void) {   // a frame begins
  if (g_wv.left) { fprintf(stderr, "[WAVE_CUT] item=%u missing=%u\n", g_wv.item, g_wv.left); g_wv.left = 0; g_wave_wait = YES; }
  if (g_wv.state == 1u) { g_wv.state = 2u; g_wv.njobs = 0; }
  else if (g_wv.state == 2u) { wave_plan_done(); g_wv.state = 3u; g_wv.item = 0; g_wv.round = 0; g_wv.done = 1; }
  else if (g_wv.state == 3u) {
    if (!g_wv.done) g_wv.miss++;
    if (!g_wv.done) fprintf(stderr, "[WAVE_MISS] item=%u\n", g_wv.item);
    if (++g_wv.item >= g_wv.nitems) { g_wv.item = 0; g_wv.round++; fprintf(stderr, "[WAVE_ROUND] %u missed=%u\n", g_wv.round, g_wv.miss); }
    g_wv.done = 0;
  }
  memset(g_wv.cnt, 0, sizeof g_wv.cnt);
  g_wv.seq = 0;
}
static void wave_ind_done(ExecFrame *f) {   // the GPU is done with the ticket: how many groups the indirect jobs really had
  for (uint32_t i = 0; i < f->nWaveInd; i++) {
    const uint32_t *c = f->waveInd[i].cpu;
    fprintf(stderr, "[WAVE_IND] item=%u job=%u %u %u %u\n", f->waveInd[i].item, f->waveInd[i].seq, c[0], c[1], c[2]);
  }
  f->nWaveInd = 0;
}
// set COPY_AGAIN 1..2047, measuring only: the light probes' copies from their old place to the new one run twice, right behind each other. One bit a shader, in the order of kCopy.
// Plain copies without atomics, so the picture stays the same, and what the second run adds is what the copies cost beside their neighbours.
// The bits above them repeat other steps of the lighting that write the same again: 32 final gather, 64 bent cones and the probes' resolve over time, 128 world cache shading,
// 256 hit shading without counters, 512 filters, 1024 light clusters and sorting. Left out because a second run changes something: 754f2461, 1a69ef39, 278109fa, 022d37ad, 15546cd6, 840af24a, 96fe4c00, 9b3b4265 and the rest of the hit shading.
enum { AGAIN = 11 };
static const uint32_t kCopy[5] = {0x5aa09342u, 0xac98cb2cu, 0xe33fa569u, 0xc45877c6u, 0x71b7ae83u};   // world cache: hits, light, values; near cache: hits, light
static const struct { uint32_t shader, bit; } kAgain[] = {{0x55d87af2u, 5}, {0xb9759034u, 5}, {0x0cddab16u, 6}, {0xaadfa55du, 6}, {0x58f54c27u, 7}, {0x794a572cu, 9}, {0xe81986f1u, 9}, {0x532c6c60u, 9}, {0xe619379au, 9}, {0x3b51c4f5u, 9}, {0x97880fcdu, 10}, {0x854f2916u, 10}};
static const uint32_t kAgainHits[] = {
#include "exec_again_hits.inc"
};
static uint32_t copy_again_kind(uint32_t key) {   // 0 none, else 1 + the bit. Encoding thread only
  static struct { uint32_t key, kind; } seen[8192];
  uint32_t i = (key * 2654435761u) >> 19;
  for (uint32_t k = 0; k < 8192u; k++, i = (i + 1u) & 8191u) {
    if (seen[i].key == key) return seen[i].kind;
    if (seen[i].key) continue;
    uint64_t gh[3] = {0}; if (!keymap_audit_get(key, gh)) return 0;   // not known yet: asked again
    const uint32_t h = (uint32_t)(gh[2] >> 32);
    seen[i].key = key;
    for (uint32_t c = 0; c < 5u; c++) if (h == kCopy[c]) seen[i].kind = c + 1u;
    for (uint32_t c = 0; c < sizeof kAgain / sizeof *kAgain; c++) if (h == kAgain[c].shader) seen[i].kind = kAgain[c].bit + 1u;
    for (uint32_t c = 0; c < sizeof kAgainHits / sizeof *kAgainHits; c++) if (h == kAgainHits[c]) seen[i].kind = 9u;
    return seen[i].kind;
  }
  return 0;
}
static __attribute__((noinline, cold)) void copy_again(ExecMetal *d, const ExecStream *s, const ExecDispatch *x, uint32_t op, uint64_t clamped_args, uint32_t which) {
  static uint64_t runs[AGAIN][4], bars, n;
  const uint32_t kind = copy_again_kind(execObject(x->pipeline)->key32);
  if (!kind) return;
  runs[kind - 1u][g_cs_form]++;   // the form the game's own run took, whether it is repeated or not
  if (which & (1u << (kind - 1u))) {
    const uint64_t b0 = g_wave_bars;
    dispatch_now(d, s, x, op, clamped_args);
    bars += g_wave_bars - b0;   // a wait between the two would be a price the copies don't have
  }
  if (!(++n & 4095u)) {
    fprintf(stderr, "[COPY_AGAIN] which=%u waits between=%llu ticket=%llu runs as pack/fixed/general/text:", which, (unsigned long long)bars, d->f ? (unsigned long long)d->f->ticket : 0ull);
    for (uint32_t c = 0; c < AGAIN; c++) fprintf(stderr, " %u: %llu/%llu/%llu/%llu", 1u << c, (unsigned long long)runs[c][0], (unsigned long long)runs[c][1], (unsigned long long)runs[c][2], (unsigned long long)runs[c][3]);
    fputc('\n', stderr);
  }
}
static void dispatch(ExecMetal *d, const ExecStream *s, const ExecDispatch *x, uint32_t op, uint64_t clamped_args) {
  const uint32_t mode = __atomic_load_n(&g_xn_waves, __ATOMIC_RELAXED);
  if (__builtin_expect((!mode && !g_wv.state) || d->curHw || !d->f, 1)) {
    dispatch_now(d, s, x, op, clamped_args);
    const uint32_t again = __atomic_load_n(&g_xn_copy_again, __ATOMIC_RELAXED);
    if (__builtin_expect(again != 0u, 0) && d->f) copy_again(d, s, x, op, clamped_args, again);
    return;
  }
  const ExecObject *o = execObject(x->pipeline);
  const uint32_t key = o->key32;
  if (mode != g_wv.mode) { g_wv.mode = mode; g_wv.state = mode ? 1u : 0u; g_wv.left = 0; g_wv.done = 1; }
  static uint32_t first_key;
  if (!first_key) { uint64_t gh[3] = {0}; if (keymap_audit_get(key, gh) && (uint32_t)(gh[2] >> 32) == kWaveFirst) first_key = key; }
  if (first_key && key == first_key) wave_frame();
  if (g_wv.state < 2u) { dispatch_now(d, s, x, op, clamped_args); return; }
  const uint32_t occ = wave_occ(key), seq = g_wv.seq++;
  const BOOL ind = (x->flags & EXEC_DRAW_INDIRECT) != 0;
  if (g_wv.state == 2u) {
    // An encoder that ended in front of this job counts as a barrier: the next one's opening waits come with the job.
    __unsafe_unretained id<MTL4ComputeCommandEncoder> before = d->w;
    const uint64_t b0 = g_wv.bars, tk = d->f->ticket; static uint64_t last_ticket;
    dispatch_now(d, s, x, op, clamped_args);
    if (seq < WAVE_JOBS) {
      g_wv.job[seq] = (WaveJob){key, occ, (uint8_t)(!before || g_wave_bars != b0 || tk != last_ticket), ind};
      g_wv.njobs = seq + 1u;
      uint64_t gh[3] = {0}; (void)keymap_audit_get(key, gh);
      fprintf(stderr, "[WAVE_JOB] %u key=%08x cs=%016llx occ=%u bar=%u ind=%u n=%ux%ux%u g=%ux%ux%u split=%u\n", seq, key, (unsigned long long)gh[2], occ, g_wv.job[seq].bar, ind,
              x->count[0], x->count[1], x->count[2], o->group[0], o->group[1], o->group[2], o->wave_split);
    }
    g_wv.bars = g_wave_bars; last_ticket = tk;
    return;
  }
  const WaveItem it = g_wv.items[g_wv.item];
  if (!g_wv.done && !g_wv.left && g_wv.nitems && g_wv.job[it.at].key32 == key && g_wv.job[it.at].occ == occ) {
    shut(d); g_wave_wait = YES;
    if (it.kind == 2u) {
      id<MTL4ComputeCommandEncoder> e = need_stage(d, MTLStageBlit);
      if (e) {
        Piece z = take(d, d->f->scratch, 16); [e fillBuffer:z.buffer range:NSMakeRange(z.offset, 16) value:0];
        fprintf(stderr, "[WAVE] item=%u round=%u ticket=%llu pass=%u n=0 same=1\n", g_wv.item, g_wv.round, (unsigned long long)d->f->ticket, d->obsWork.passIndex);
      }
      shut(d); g_wave_wait = YES; g_wv.done = 1;
    } else { g_wv.left = it.n; g_wv.sum = 0; g_wv.first_ticket = 0; }
  }
  if (__builtin_expect(!g_wv.left, 1)) { dispatch_now(d, s, x, op, clamped_args); return; }
  if (ind && d->f->nWaveInd < 256u && it.n <= 200u) {   // the job's real size, read by the processor once the GPU is done
    uint64_t so = 0; id<MTLBuffer> sb = buffer(d, x->args_va, 12, &so); id<MTL4ComputeCommandEncoder> e = sb ? work(d) : nil;
    if (e) { Piece hp = take(d, d->f->upload, 16ull); memset(hp.cpu, 0, 16); [e copyFromBuffer:sb sourceOffset:so toBuffer:hp.buffer destinationOffset:hp.offset size:12u];
      d->f->waveInd[d->f->nWaveInd].item = g_wv.item; d->f->waveInd[d->f->nWaveInd].seq = seq; d->f->waveInd[d->f->nWaveInd++].cpu = hp.cpu; }
  }
  dispatch_now(d, s, x, op, clamped_args);
  if (!g_wv.first_ticket) { g_wv.first_ticket = d->f->ticket; g_wv.first_pass = d->obsWork.passIndex; }
  g_wv.sum = g_wv.sum * 31u + key;
  if (!--g_wv.left) {
    // A group that ran on over an encoder's end shows two passes here, and the reader leaves it out.
    fprintf(stderr, "[WAVE] item=%u round=%u ticket=%llu pass=%u n=%u same=%d%s\n", g_wv.item, g_wv.round, (unsigned long long)d->f->ticket, d->obsWork.passIndex, it.n,
            g_wv.sum == g_wv.sums[g_wv.item], g_wv.first_ticket == d->f->ticket && g_wv.first_pass == d->obsWork.passIndex ? "" : " SPLIT");
    shut(d); g_wave_wait = YES; g_wv.done = 1;
  }
}
