// Part of exec_metal.m (encoding thread); on by default, XNATIVE_BOOM_LIST=0 turns it off. `set BOOM_LIST 1`, beside BOOM_SKIP 1: a row
// of particle jobs that differ only in their emitter and their mesh record becomes one dispatch, of just those thread groups whose 64
// triangles may touch a sphere (xn_boom_box.h). Every group takes its number, emitter and record from its entry in a list
// (include/xn_group_list.h), which needs the second form of the three shaders (made when the game starts, unless XNATIVE_BOOM_LIST=0
// without XNATIVE_GROUP_LIST=1). A job whose boxes are not known has all its groups in the list. A row is what stands side by side in the
// stream with no barrier between: the console may run those in any order too, and all they share are counters they add to.
// Checks:
// 2 the row runs from the list, its emitters' counters are kept and put back, then its jobs run one by one with nothing left out; both
// have to count the same for every emitter
// 3 as 2 with every eighth entry of the list left out, which has to be found
// 4 BOOM_SKIP alone in the same way: first the row's jobs without those the boxes leave out, then all of them
// 5 as 4 with every eighth of the kept jobs left out as well
// 6 the list with every group of the jobs in reach (the shader's list form by itself)
// 7 as 2, but the bytes behind the boxes are compared before every ticket's use (boxes that are out of date)
enum { BL_MAX = 65535, BL_JOBS = 8192, BL_CHK = 1024, BL_CNT = 4096 };
static uint32_t t_bl_to;      // the end of the ops this encoding run goes over
static struct {
  const ExecStream *s; uint64_t ticket; uint32_t from, to, single;   // the ops a list has taken over; single: of these, run one by one with nothing left out
  uint32_t (*e)[2]; uint64_t t_print, rows, jobs, all, listed, none, refused, worst, ok[8], bad[8], lost, hit[8], nocnt;
  struct { uint64_t ticket; const uint32_t *one, *two; uint32_t kind, on, mode; } chk[BL_CHK];
  uint64_t all_rows, all_jobs, all_refused, all_nolist;   // the whole session, for the last line
  id<MTLBuffer> mem; uint32_t why;   // mem: for each check the counters after the list, after the jobs one by one, and as they were before
} g_bl;
static void dispatch_one(__unsafe_unretained ExecMetal *d, const ExecStream *s, const ExecDispatch *x, uint32_t op, uint64_t clamped_args);
static uint32_t t_bl_check;   // a check runs a row's jobs one by one: neither a list nor the skip
static void bl_copy(__unsafe_unretained ExecMetal *d, __unsafe_unretained id<MTLBuffer> from, uint64_t fo, __unsafe_unretained id<MTLBuffer> to, uint64_t t) {   // checking only: waits for everything on both sides
  id<MTL4ComputeCommandEncoder> e = need_stage(d, MTLStageBlit);
  if (!e || !from || !to) { g_bl.lost++; return; }
  const MTLStages all = MTLStageDispatch | MTLStageBlit;
  [e barrierAfterQueueStages:all beforeStages:all visibilityOptions:VIS];
  [e barrierAfterEncoderStages:all beforeEncoderStages:all visibilityOptions:VIS];
  [e copyFromBuffer:from sourceOffset:fo toBuffer:to destinationOffset:t size:BL_CNT];
  [e barrierAfterEncoderStages:all beforeEncoderStages:all visibilityOptions:VIS];
}
static void bl_read(__unsafe_unretained ExecMetal *d) {
  const uint64_t ended = d->e ? execEnded(d->e) : 0ull;
  for (uint32_t i = 0; i < BL_CHK; i++) {
    if (!g_bl.chk[i].on || g_bl.chk[i].ticket > ended) continue;
    {
      const uint32_t md = g_bl.chk[i].mode & 7u;
      uint32_t bad = 0, at = 0;
      for (uint32_t k = 0; k < BL_CNT / 4u; k++) if (g_bl.chk[i].one[k] != g_bl.chk[i].two[k]) { if (!bad++) at = k; }
      const uint32_t *was = g_bl.chk[i].two + BL_CNT / 4u;
      for (uint32_t k = 0; k < BL_CNT / 4u; k++) g_bl.hit[md] += g_bl.chk[i].two[k] != was[k];
      if (bad && g_xn_boom_jobs == 99u) { __atomic_store_n(&g_xn_boom_jobs, 10u, __ATOMIC_RELAXED); fprintf(stderr, "[BOOM_JOBS] starts at a miss, ticket %llu\n", (unsigned long long)d->f->ticket); }
      if (bad && (md == 7u || md == 3u) && g_bl.chk[i].kind == 1u) bm_miss(d, g_bl.chk[i].ticket, at, g_bl.chk[i].one[at], g_bl.chk[i].two[at], md);
      if (!bad) g_bl.ok[md]++;
      else if (g_bl.bad[md]++ < 400u) fprintf(stderr, "[BOOM_LIST] WRONG: mode %u, ticket %llu, %s row, %u emitters, the first %u: %u from the list, %u one by one\n", md, (unsigned long long)g_bl.chk[i].ticket, g_bl.chk[i].kind == 1u ? "counting" : "emitting", bad, at, g_bl.chk[i].one[at], g_bl.chk[i].two[at]);
    }
    g_bl.chk[i].on = 0u;
  }
}
static int bl_same(const ExecStream *s, const ExecDispatch *a, const ExecDispatch *b) {   // the same but for user words 6 and 7
  if (b->pipeline != a->pipeline || b->flags != a->flags || b->count[1] != 1u || b->count[2] != 1u || !b->count[0] || b->count[0] > 65536u) return 0;
  const ExecBind *p = &s->binds[a->bind], *q = &s->binds[b->bind];
  if (p->view_heap != q->view_heap || p->sampler_heap != q->sampler_heap || p->compute.user_words != q->compute.user_words) return 0;
  const uint64_t n = p->compute.user_words;
  if (n < 9u || p->compute.user_at + n * 4u > s->upload_bytes || q->compute.user_at + n * 4u > s->upload_bytes) return 0;
  const uint32_t *u = (const uint32_t *)((const uint8_t *)s->upload + p->compute.user_at), *v = (const uint32_t *)((const uint8_t *)s->upload + q->compute.user_at);
  return !memcmp(u, v, 24) && !memcmp(u + 8, v + 8, (n - 8u) * 4u) && v[6] < 65536u;
}
// 1: this op is done, here or by a list before it
static __attribute__((noinline)) int bl_row(__unsafe_unretained ExecMetal *d, const ExecStream *s, const ExecDispatch *x, const ExecObject *o, uint32_t op, int *single) {
  const uint32_t mode = __atomic_load_n(&g_xn_boom_list, __ATOMIC_RELAXED);
  *single = 0;
  if (g_bl.s == s && g_bl.ticket == d->f->ticket && op >= g_bl.from && op < g_bl.to) {
    if (!g_bl.single) return 1;
    *single = 1;
    return 0;
  }
  if (op >= t_bl_to || s->ops[op].op != EXEC_OP_DISPATCH || &s->dispatches[s->ops[op].at] != x || o->wave_split > 1u || !s->upload || !bl_same(s, x, x)) return 0;
  if (!g_bl.e && !(g_bl.e = malloc(BL_MAX * sizeof *g_bl.e))) return 0;
  const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  static uint8_t out[BL_JOBS];
  uint32_t n = 0, jobs = 0, all = 0, i = op;
  uint64_t cnt = 0;
  for (; i < t_bl_to && jobs < BL_JOBS && s->ops[i].op == EXEC_OP_DISPATCH; i++) {
    const ExecDispatch *y = &s->dispatches[s->ops[i].at]; const ExecBind *b = &s->binds[y->bind];
    if (i != op && !bl_same(s, x, y)) break;
    if (n + y->count[0] > BL_MAX) break;
    const uint32_t *u = (const uint32_t *)((const uint8_t *)s->upload + b->compute.user_at), g = y->count[0];
    const uint16_t *run = NULL; int near = -1; uint64_t c = 0;
    const int empty = bs_job(d, s, y, o, b, mode == 4u || mode == 5u ? NULL : &run, &near, &c);   // 4: by the test BOOM_SKIP makes
    if (c) cnt = c;
    if (g_bj.f && o->boom == 1u) bj_put(d->mem, 16u, u[6], u[7], d->f->ticket, near > 0 ? (uint64_t)near * 2u : 0u, near > 0 ? (const void *)run : (const void *)"");   // no bytes: near groups 0 or all
    if (bm_on() && o->boom == 1u) bm_job(d, 1u, u[6], u[7], g, empty ? 0 : near, run);
    out[jobs++] = (uint8_t)empty; all += g;
    if (empty) continue;
    if (mode == 6u) near = -1;
    const uint32_t k = near < 0 ? g : (uint32_t)near;
    for (uint32_t j = 0; j < k; j++) { g_bl.e[n][0] = (near < 0 ? j : run[j]) << 16 | u[6]; g_bl.e[n++][1] = u[7]; }
  }
  if (!jobs) return 0;
  int ran = 1;
  const int check = mode >= 2u;
  __unsafe_unretained id<MTLBuffer> cb = nil; uint64_t co = 0; uint32_t slot = BL_CHK; const uint64_t N = BL_CNT;
  if (check) {
    bl_read(d);
    for (uint32_t k = 0; k < BL_CHK; k++) if (!g_bl.chk[k].on) { slot = k; break; }
    if (cnt) cb = buffer(d, cnt, BL_CNT, &co);
    if (!g_bl.mem) { g_bl.mem = [d->device newBufferWithLength:BL_CHK * 3ull * N options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked]; if (g_bl.mem) resident(d, g_bl.mem, XN_LEDGER_EXEC_MISC); }
    if (!cb || !g_bl.mem || slot == BL_CHK) { if (!cb) g_bl.nocnt++; else g_bl.lost++; g_bl.s = s; g_bl.ticket = d->f->ticket; g_bl.from = op; g_bl.to = i; g_bl.single = 1u; return 0; }
    uint8_t *m = (uint8_t *)g_bl.mem.contents + slot * 3ull * N;
    memset(m, 0xff, N); memset(m + N, 0xee, N);   // a copy that never came is a difference
    if (bm_on()) bm_encode(d);
    bl_copy(d, cb, co, g_bl.mem, slot * 3ull * N + 2u * N);
    if (mode == 3u) { uint32_t m = 0; for (uint32_t k = 0; k < n; k++) if (k & 7u) { g_bl.e[m][0] = g_bl.e[k][0]; g_bl.e[m++][1] = g_bl.e[k][1]; } n = m; }
  }
  if (mode == 4u || mode == 5u) {
    t_bl_check = 1u;
    for (uint32_t k = op, kept = 0; k < i; k++) if (!out[k - op] && (mode == 4u || kept++ & 7u)) dispatch_one(d, s, &s->dispatches[s->ops[k].at], k, 0ull);
    t_bl_check = 0u;
  } else if (n) {
    UpPiece p = take_up(d, (uint64_t)n * 8u, 16ull);
    memcpy(p.cpu, g_bl.e, (size_t)n * 8u);
    ExecDispatch y = *x;
    y.count[0] = n;
    t_bl = (BlNow){p.gpu, n * 8u, 0u};
    dispatch_one(d, s, &y, op, 0ull);
    ran = !t_bl.refused; if (!ran) g_bl.why = t_bl.refused;
    t_bl = (BlNow){0ull, 0u, 0u};
  }
  g_bl.s = s; g_bl.ticket = d->f->ticket; g_bl.from = op; g_bl.to = i; g_bl.single = check || !ran;
  if (check && ran) {
    bl_copy(d, cb, co, g_bl.mem, slot * 3ull * N);
    bl_copy(d, g_bl.mem, slot * 3ull * N + 2u * N, cb, co);
    g_bl.chk[slot].ticket = d->f->ticket; g_bl.chk[slot].one = (const uint32_t *)((uint8_t *)g_bl.mem.contents + slot * 3ull * N); g_bl.chk[slot].two = g_bl.chk[slot].one + N / 4u; g_bl.chk[slot].kind = o->boom; g_bl.chk[slot].mode = mode; g_bl.chk[slot].on = 1u;
    t_bl_check = 1u;
    for (uint32_t k = op; k < i; k++) dispatch_one(d, s, &s->dispatches[s->ops[k].at], k, 0ull);
    t_bl_check = 0u;
    bl_copy(d, cb, co, g_bl.mem, slot * 3ull * N + N);
    g_bl.from = op; g_bl.to = i; g_bl.single = 0u;
  }
  const uint64_t t1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  g_bl.all_rows++; g_bl.all_jobs += jobs; g_bl.all_refused += !ran;
  g_bl.rows++; g_bl.jobs += jobs; g_bl.all += all; g_bl.listed += n; g_bl.none += !n; g_bl.refused += !ran;
  if (t1 - t0 > g_bl.worst) g_bl.worst = t1 - t0;
  if (t1 - g_bl.t_print > 5000000000ull) {
    if (bm_on()) fprintf(stderr, "[BOOM_MISS] inputs the GPU sees as read / otherwise: record %llu / %llu, spheres %llu / %llu, emitter %llu / %llu, bones %llu / %llu, map %llu / %llu; no buffer %llu, no room %llu\n", (unsigned long long)g_bm.same[0], (unsigned long long)g_bm.other[0], (unsigned long long)g_bm.same[1], (unsigned long long)g_bm.other[1], (unsigned long long)g_bm.same[2], (unsigned long long)g_bm.other[2], (unsigned long long)g_bm.same[3], (unsigned long long)g_bm.other[3], (unsigned long long)g_bm.same[4], (unsigned long long)g_bm.other[4], (unsigned long long)g_bm.none, (unsigned long long)g_bm.full);
    if (g_bl.t_print) fprintf(stderr, "[BOOM_LIST] mode %u rows %llu, of %llu jobs with %llu groups: %llu groups in lists, %llu rows with none; refused %llu (why %x); longest row %.0f us | check: rows the same %llu, WRONG %llu, in them %llu emitters that counted; not checked: no room %llu, counter not known %llu; boxes out of date %llu; GPU copies the same %llu, other %llu, no buffer %llu; a bone left out by the map: %llu meshes, %llu jobs, %llu of them empty; the old rule dropped %llu more and kept %llu\n", mode,
      (unsigned long long)g_bl.rows, (unsigned long long)g_bl.jobs, (unsigned long long)g_bl.all, (unsigned long long)g_bl.listed, (unsigned long long)g_bl.none, (unsigned long long)g_bl.refused, g_bl.why, (double)g_bl.worst / 1e3,
      (unsigned long long)g_bl.ok[mode & 7u], (unsigned long long)g_bl.bad[mode & 7u], (unsigned long long)g_bl.hit[mode & 7u], (unsigned long long)g_bl.lost, (unsigned long long)g_bl.nocnt, (unsigned long long)g_bs.stale, (unsigned long long)g_gq_ok, (unsigned long long)g_gq_bad, (unsigned long long)g_gq_none, (unsigned long long)g_off.meshes, (unsigned long long)g_off.jobs, (unsigned long long)g_off.empty, (unsigned long long)g_off.lost, (unsigned long long)g_off.more);
    if (g_dice.near || g_dice.untold) fprintf(stderr, "[BOOM_DICE] groups in reach %llu, left %llu; jobs without the test %llu\n", (unsigned long long)g_dice.near, (unsigned long long)g_dice.left, (unsigned long long)g_dice.untold);
    memset(&g_dice, 0, sizeof g_dice);
    g_bl.t_print = t1; g_bl.rows = g_bl.jobs = g_bl.all = g_bl.listed = g_bl.none = g_bl.refused = g_bl.worst = 0u;
  }
  if (!ran) { *single = 0; return 0; }
  return 1;
}
// The last line of a session: 0 everywhere behind "faults" is how it should be. The checks count only while BOOM_LIST is 2 or more.
size_t execBoomLine(char *out, size_t cap) {
  uint64_t wrong = 0, same = 0, other = 0;
  for (uint32_t i = 0; i < 8u; i++) { if (i != 3u && i != 5u) wrong += g_bl.bad[i]; same += g_bl.ok[i]; }
  for (uint32_t i = 0; i < 5u; i++) other += g_bm.other[i];
  const int n = snprintf(out, cap, "[BOOM_LIST] skip %u, list %u, dice %u: %llu rows of %llu jobs joined | faults: list refused %llu (why %x), jobs without a second shader form %llu, no buffer %llu, no room %llu, GPU copies other %llu, rows different %llu (of %llu checked)", g_xn_boom_skip, g_xn_boom_list, g_xn_boom_dice,
    (unsigned long long)(g_bl.all_rows - g_bl.all_refused), (unsigned long long)g_bl.all_jobs, (unsigned long long)g_bl.all_refused, g_bl.why, (unsigned long long)g_bl.all_nolist, (unsigned long long)(g_bl.nocnt + g_gq_none + g_bm.none), (unsigned long long)(g_bl.lost + g_bm.full),
    (unsigned long long)(g_gq_bad + other), (unsigned long long)wrong, (unsigned long long)(same + wrong));
  return n < 0 ? 0u : (size_t)n;
}
