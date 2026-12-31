// RT_LATE (src/exec/exec_rt_late.h): the builds of a stream wait for the sun shadow map, and nobody who needs them goes first.
// CPU only, exec.c with the mock device.
// test_exec_rt_late directed cases, then random queues against an oracle
// test_exec_rt_late --mut DIR CC SRC plants faults in copies of exec.c; each must be caught
#define main async_compute_main
#include "test_exec_async_compute.c"
#undef main
#include "exec_rt_late.h"
#include <sys/stat.h>

static const char *g_case = "";
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s, line %d: ", g_case, __LINE__); printf(__VA_ARGS__); printf("\n"); fflush(stdout); _exit(1); } } while (0)
// Its own time limit, in ticks of the running process: a build job stands still while a game flies.
static _Atomic int g_left = 1200;
static void *watch(void *x) {
  (void)x;
  for (;;) { usleep(100000); if (atomic_fetch_sub(&g_left, 1) <= 1) { printf("FAIL %s: it hangs\n", g_case); fflush(stdout); _exit(1); } }
}
// One letter an op. J a job, X a job that may write a texture, R a job that reads a ray structure, W a wait, B a build, L the stream's label, M a page edit,
// P a shadow pass, C a small depth pass, D a job on queue 0.
#define DST_VA 0x8000010000ull
typedef struct { ExecOp ops[24]; ExecDispatch disp[24]; ExecBind bind; ExecBarrier bar; ExecBuildAS build; ExecLabel label; ExecPass pass[2]; ExecDraw draw; ExecRaster raster; ExecMap map; uint32_t page; ExecStream s; } St;
typedef struct { uint64_t ticket; uint32_t q, from, to; uint64_t sub; } Call;
static int g_manual;   // tickets stay in flight until finish()
typedef struct { uint64_t seed; MockDev *d; Exec *e; ExecHandle plain, tex, ray, gfx, big, small; St st[64]; uint32_t nst; Call call[256]; _Atomic uint32_t ncall; SimpleStream s0; } Env;
static uint64_t label_va(uint32_t k) { return 0x8000100000ull + 0x1000ull * k; }
static void hook(void *ctx, uint64_t ticket, uint32_t q, uint64_t sub, uint32_t from, uint32_t to) {
  Env *u = ctx;
  const uint32_t n = atomic_load(&u->ncall);
  if (n < 256u) { u->call[n] = (Call){ticket, q, from, to, sub}; atomic_store(&u->ncall, n + 1u); }
}
static St *stream(Env *u, const char *shape, uint64_t lva) {
  assert(u->nst < 64u);
  St *t = &u->st[u->nst++]; memset(t, 0, sizeof *t);
  uint32_t n = 0, nd = 0; int has_p = 0, has_b = 0, has_m = 0;
  for (; shape[n]; n++) {
    const char c = shape[n];
    if (strchr("JXRD", c)) { t->disp[nd] = (ExecDispatch){.pipeline = c == 'X' ? u->tex : c == 'R' ? u->ray : u->plain, .count = {1, 1, 1}}; t->ops[n] = (ExecOp){EXEC_OP_DISPATCH, nd++}; }
    else if (c == 'W') t->ops[n] = (ExecOp){EXEC_OP_BARRIER, 0};
    else if (c == 'B') t->ops[n] = (ExecOp){EXEC_OP_BUILD_AS, 0}, has_b = 1;
    else if (c == 'L') t->ops[n] = (ExecOp){EXEC_OP_LABEL, 0};
    else if (c == 'M') t->ops[n] = (ExecOp){EXEC_OP_MAP, 0}, has_m = 1;
    else { assert(c == 'P' || c == 'C'); t->ops[n] = (ExecOp){EXEC_OP_PASS, 0}; has_p = c == 'C' ? 2 : 1; }
  }
  t->bar = (ExecBarrier){.after = EXEC_STAGE_COMPUTE, .before = EXEC_STAGE_COMPUTE};
  t->build = (ExecBuildAS){.type = EXEC_RT_TYPE_TLAS, .dst_va = DST_VA, .instances_va = 0x8000020000ull, .instance_count = 1};
  t->label = (ExecLabel){.va = lva ? lva : label_va(63), .value = 1, .bytes = 8};
  t->pass[0] = (ExecPass){.depth = {.texture = u->big, .load = EXEC_LOAD}, .width = 2048, .height = 2048, .layers = 1, .draws = 1};
  t->pass[1] = (ExecPass){.depth = {.texture = u->small, .load = EXEC_LOAD}, .width = 512, .height = 512, .layers = 1, .draws = 1};
  t->raster.shading_rate[0] = t->raster.shading_rate[1] = 1; t->raster.topology = 4;
  t->draw = (ExecDraw){.pipeline = u->gfx, .count = {3}, .instances = 1};
  t->map = (ExecMap){.va = R86_LIVE_VA, .pages = 1}; t->page = 5;
  t->s = (ExecStream){.version = EXEC_VERSION, .nops = n, .ndispatches = nd, .nbinds = 1, .nbarriers = 1, .nbuild_as = has_b, .nlabels = strchr(shape, 'L') != NULL, .npasses = has_p != 0,
                      .ndraws = has_p != 0, .nrasters = has_p != 0, .nmaps = has_m, .npage_list = has_m, .ops = t->ops, .dispatches = t->disp, .binds = &t->bind, .barriers = &t->bar, .build_as = &t->build,
                      .labels = &t->label, .passes = &t->pass[has_p == 2], .draws = &t->draw, .rasters = &t->raster, .maps = &t->map, .page_list = &t->page};
  return t;
}
static uint64_t put_q(Env *u, uint32_t q, const char *shape, uint64_t lva) { const uint64_t n = execSubmit(u->e, q, &stream(u, shape, lva)->s); assert(n); return n; }
static ExecHandle depth(Exec *e, uint32_t size) {
  ExecObject o = {.kind = EXEC_TEXTURE, .format = 250, .type = 2, .width = size, .height = size, .depth = 1, .levels = 1, .slices = 1, .samples = 1, .usage = 5};
  const ExecHandle h = execAdd(e, &o); execObject(h)->self_handle = h; return h;
}
static void begin(Env *u, const char *name, uint32_t on) {   // the switch is on, a shadow map was seen, queue 0 is busy, there is no time limit; the gate is shut
  g_case = name; atomic_store(&g_left, 600);
  memset(u, 0, sizeof *u);
  u->d = calloc(1, sizeof *u->d); assert(u->d);
  g_mock_hw_out_on = 1; g_rt_only = 1; g_xn_rt_late = on; g_xn_rt_late_limit_ns = 100000000000ull;
  u->e = make_exec(u->d, EXEC_HW_QUEUES, 0);
  g_rt_only = 0; g_mock_hw_out_on = 0;
  atomic_store(&u->d->fake_hw_out[0], 2u);
  execSetQueueType(u->e, 3, EXEC_QUEUE_COMPUTE);
  u->plain = texw_pipe(u->e, EXEC_PIPE_COMPUTE, XN_STAGE_STORES_KNOWN | XN_STAGE_STORES_MEM);
  u->tex = texw_pipe(u->e, EXEC_PIPE_COMPUTE, XN_STAGE_STORES_KNOWN | XN_STAGE_STORES_IMG);
  u->ray = texw_pipe(u->e, EXEC_PIPE_COMPUTE, XN_STAGE_STORES_KNOWN); execObject(u->ray)->rt_shader = 1;
  ExecObject g = {.kind = EXEC_PIPE_GRAPHICS}; u->gfx = execAdd(u->e, &g); execObject(u->gfx)->self_handle = u->gfx;
  u->big = depth(u->e, 2048); u->small = depth(u->e, 512);
  init_disp_stream(&u->s0, u->plain); assert(execSubmit(u->e, 0, &u->s0.s));
  put_q(u, 0, "P", 0);
  execDrain(u->e);
  pthread_mutex_lock(&u->d->mu); u->d->on_ops_ctx = u; u->d->on_ops_hook = hook; u->seed = u->d->cur_ticket; u->d->manual_complete = g_manual; pthread_mutex_unlock(&u->d->mu);
  execGate(u->e, 1);
}
static XnRlStats stats(Env *u) { XnRlStats s; execRtLateStats(u->e, &s); return s; }
static int calls(Env *u, uint32_t want) {   // the device saw `want` calls, and no more a moment later
  for (int k = 0; k < 3000 && atomic_load(&u->ncall) < want; k++) usleep(1000);
  usleep(5000);
  const uint32_t n = atomic_load(&u->ncall);
  if (n != want) for (uint32_t k = 0; k < n && k < 256u; k++) printf("  call %u: queue %u [%u, %u) ticket %llu\n", k, u->call[k].q, u->call[k].from, u->call[k].to, (unsigned long long)u->call[k].ticket);
  if (n != want) execRtLateReport(u->e, "test");
  return n == want;
}
static TicketRec rec(Env *u, uint64_t ticket) {
  TicketRec r; memset(&r, 0, sizeof r);
  pthread_mutex_lock(&u->d->mu); for (uint32_t k = 0; k < u->d->nlog; k++) if (u->d->log[k].ticket == ticket) r = u->d->log[k]; pthread_mutex_unlock(&u->d->mu);
  return r;
}
static int after(Env *u, uint64_t later, uint64_t earlier) {   // on the GPU `later` begins behind the end of `earlier`, or in its order on the same queue
  const TicketRec a = rec(u, later), b = rec(u, earlier);
  return a.hw == b.hw ? later >= earlier : a.wait_ev[b.hw] >= earlier;
}
static uint32_t g_early;   // how many the check must find
static void finish(Env *u) {
  if (g_manual) {
    uint64_t tk[64]; uint32_t n = 0;
    pthread_mutex_lock(&u->d->mu); u->d->manual_complete = 0; for (uint32_t k = 0; k < u->d->nlog; k++) if (u->d->log[k].ticket > u->seed && n < 64u) tk[n++] = u->d->log[k].ticket; pthread_mutex_unlock(&u->d->mu);
    for (uint32_t k = 0; k < n; k++) execTicketEnded(u->e, tk[k], 0, NULL, 0, 0);
    g_manual = 0;
  }
  execGate(u->e, 0);
  execDrain(u->e);
  const XnRlStats s = stats(u);
  uint64_t ends = 0; for (uint32_t k = 0; k < XN_RL_ENDS; k++) ends += s.ends[k];
  CHECK(s.cuts == s.seconds + s.at_exit && !s.open && ends == s.cuts, "cuts %llu, seconds %llu, at the exit %llu, open %llu, ends %llu", (unsigned long long)s.cuts, (unsigned long long)s.seconds,
        (unsigned long long)s.at_exit, (unsigned long long)s.open, (unsigned long long)ends);
  CHECK(s.early == g_early, "%llu streams passed a wait too early, not %u", (unsigned long long)s.early, g_early);
  CHECK(!u->d->dag_violation && !u->d->monotonic_violation, "a ticket waits for one that is not committed");
  execDestroy(u->e); free(u->d); g_xn_rt_late = 0;
}
static void ended_by(Env *u, uint32_t why) {
  const XnRlStats s = stats(u);
  uint64_t ends = 0; for (uint32_t k = 0; k < XN_RL_ENDS; k++) ends += s.ends[k];
  CHECK(s.cuts == 1u && ends == 1u && s.ends[why] == 1u, "cuts %llu, ends %llu, by reason %u: %llu", (unsigned long long)s.cuts, (unsigned long long)ends, why, (unsigned long long)s.ends[why]);
}
static void is_call(Env *u, uint32_t at, uint32_t q, uint32_t from, uint32_t to) {
  const Call c = u->call[at];
  CHECK(c.q == q && c.from == from && c.to == to, "call %u is queue %u [%u, %u), not queue %u [%u, %u)", at, c.q, c.from, c.to, q, from, to);
}
#define L1 label_va(1)
#define L2 label_va(2)
static void whole(const char *name, const char *shape, uint32_t on, uint32_t why, int seen) {   // goes out in one piece
  static Env u; begin(&u, name, on);
  if (!seen) { execGate(u.e, 0); put_q(&u, 1, "JWBJL", L2); execDrain(u.e); atomic_store(&u.ncall, 0u); execGate(u.e, 1); }   // these builds had the shadow map
  put_q(&u, 1, shape, L1); put_q(&u, 0, "D", 0); put_q(&u, 0, "P", 0);
  execGate(u.e, 0);
  CHECK(calls(&u, 3u), "%u calls, not 3", atomic_load(&u.ncall));
  is_call(&u, 0, 1, 0, (uint32_t)strlen(shape)); is_call(&u, 1, 0, 0, 1);
  const XnRlStats s = stats(&u);
  CHECK(s.cuts == (seen ? 0u : 1u) && (on ? s.refs[why] == 1u : !s.seen), "cuts %llu, refused for %u: %llu", (unsigned long long)s.cuts, why, (unsigned long long)s.refs[why]);
  finish(&u);
}
static void shadow_case(void) {
  static Env u; g_manual = 1; begin(&u, "the builds go with the shadow map", 1);
  put_q(&u, 1, "JJWBBJL", L1); put_q(&u, 0, "D", 0); put_q(&u, 0, "C", 0); put_q(&u, 0, "P", 0); execWaitLabel(u.e, 0, L1, 8, 1); put_q(&u, 0, "R", 0);
  execGate(u.e, 0);
  CHECK(calls(&u, 6u), "%u calls, not 6", atomic_load(&u.ncall));
  is_call(&u, 0, 1, 0, 2); is_call(&u, 1, 0, 0, 1); is_call(&u, 2, 0, 0, 1); is_call(&u, 3, 1, 2, 7); is_call(&u, 4, 0, 0, 1); is_call(&u, 5, 0, 0, 1);
  ended_by(&u, XN_RL_SHADOW);
  CHECK(rec(&u, u.call[3].ticket).hw == 1u && after(&u, u.call[3].ticket, u.call[2].ticket) && after(&u, u.call[3].ticket, u.call[0].ticket), "the rest does not wait for the last main ticket or for its first part");
  CHECK(!after(&u, u.call[4].ticket, u.call[3].ticket), "the shadow map waits for the builds");
  CHECK(after(&u, u.call[5].ticket, u.call[3].ticket), "the rays do not wait for the builds");
  finish(&u);
}
// One thing in between that ends the hold: the rest must come before the call `at`, which is made by what the case queues behind the builds.
enum { T_LABEL, T_FENCE, T_CHAIN, T_RAYS, T_BUILDS, T_BYTES, T_HOME, T_EDIT, T_PRESENT, T_N };
// Does a page edit of queue 0 wait for a ticket of the compute queue with the switch off? The case below asks for no more than that.
static int edit_waits_today(void) {
  static int said = -1;
  if (said >= 0) return said;
  const char *const was = g_case; const int manual = g_manual;
  static Env u; g_manual = 1; begin(&u, "a page edit, switch off", 0);
  put_q(&u, 1, "JWBJL", L1); put_q(&u, 0, "D", 0); put_q(&u, 0, "M", 0);
  execGate(u.e, 0);
  CHECK(calls(&u, 2u), "%u calls, not 2", atomic_load(&u.ncall));
  wait_log_count_timeout(u.d, 4u, 2000);
  pthread_mutex_lock(&u.d->mu); const uint64_t last = u.d->log[u.d->nlog - 1u].ticket, joined = u.d->last_sync_wait[1]; pthread_mutex_unlock(&u.d->mu);
  said = after(&u, last, u.call[0].ticket) || joined >= u.call[0].ticket;
  printf("a page edit of queue 0 %s the compute queue today\n", said ? "waits for" : "does not wait for");
  finish(&u); g_case = was; g_manual = manual; g_xn_rt_late = 1;
  return said;
}
static void between(int t) {
  static const char *const name[T_N] = {"queue 0 waits for the label", "queue 0 waits for a fence", "queue 0 waits for a queue that waits for the label", "rays without a wait", "a second stream with builds",
                                        "an upload of bytes the rest writes", "a conversion to guest memory", "a page edit", "a present"};
  static const uint32_t why[T_N] = {XN_RL_WAIT, XN_RL_WAIT, XN_RL_WAIT, XN_RL_RAYS, XN_RL_BUILDS, XN_RL_BYTES, XN_RL_HOME, XN_RL_EDIT, XN_RL_PRESENT};
  static Env u; g_manual = 1; begin(&u, name[t], 1);
  uint64_t cell = 0; ExecFence *const f = execFence(u.e, &cell);
  const ExecHandle tx = up_tex(u.e);
  put_q(&u, 1, "JWBJL", L1); put_q(&u, 0, "D", 0);
  uint32_t n = 3;   // calls: the first part, D, the rest
  switch (t) {
  case T_LABEL: execWaitLabel(u.e, 0, L1, 8, 1); put_q(&u, 0, "R", 0); n = 4; break;
  case T_FENCE: execSignal(u.e, 1, f, 1); execWait(u.e, 0, f, 1); put_q(&u, 0, "R", 0); n = 4; break;
  case T_CHAIN: execWaitLabel(u.e, 3, L1, 8, 1); put_q(&u, 3, "RL", L2); execWaitLabel(u.e, 0, L2, 8, 1); put_q(&u, 0, "D", 0); n = 5; break;
  case T_RAYS: put_q(&u, 3, "R", 0); n = 4; break;
  case T_BUILDS: put_q(&u, 3, "BL", L2); n = 4; break;
  case T_BYTES: { const ExecConvert j = {.texture = tx, .va = DST_VA, .bytes = 4096}; execConvertMaintUpload(u.e, &j, 1); break; }
  case T_HOME: { const ExecConvert j = {.texture = tx, .va = 0x8000900000ull, .bytes = 4096, .to_title = 1}; execConvertAsync(u.e, &j, 1, NULL, NULL); break; }
  case T_EDIT: put_q(&u, 0, "M", 0); break;
  case T_PRESENT: { static const int32_t r[4] = {0, 0, 64, 64}; execPresent(u.e, 0, make_tex(u.e), r, 0, 1); break; }
  default: assert(0);
  }
  execGate(u.e, 0);
  CHECK(calls(&u, n), "%u calls, not %u", atomic_load(&u.ncall), n);
  is_call(&u, 0, 1, 0, 1); is_call(&u, 1, 0, 0, 1); is_call(&u, 2, 1, 1, 5);
  ended_by(&u, why[t]);
  const uint64_t rest = u.call[2].ticket;
  if (t == T_LABEL || t == T_FENCE || t == T_CHAIN) CHECK(after(&u, u.call[3].ticket, rest), "who waited for the builds does not wait for their ticket");
  if (t >= T_BYTES) { pthread_mutex_lock(&u.d->mu); const uint64_t last = u.d->log[u.d->nlog - 1u].ticket, joined = u.d->last_sync_wait[1]; pthread_mutex_unlock(&u.d->mu); if (t != T_PRESENT) CHECK(last > rest && (after(&u, last, rest) || (t == T_EDIT && joined >= rest) || (t == T_EDIT && !edit_waits_today())), "ticket %llu is not behind the builds", (unsigned long long)last); }
  finish(&u);
}
static void quiet(void) {   // what does not end it: a compute queue that waits for the builds, an upload of other bytes, other work
  static Env u; begin(&u, "work that does not need the builds passes", 1);
  const ExecHandle tx = up_tex(u.e); const ExecConvert j = {.texture = tx, .va = 0x8000900000ull, .bytes = 4096};
  put_q(&u, 1, "JWBJL", L1); put_q(&u, 3, "JL", L2); execWaitLabel(u.e, 3, L1, 8, 1); put_q(&u, 3, "R", 0); put_q(&u, 0, "D", 0); execConvertMaintUpload(u.e, &j, 1);
  execWaitLabel(u.e, 0, L2, 8, 1); put_q(&u, 0, "D", 0);
  execGate(u.e, 0);
  CHECK(calls(&u, 4u), "%u calls, not 4: something ended the hold", atomic_load(&u.ncall));
  usleep(30000);
  XnRlStats s = stats(&u);
  CHECK(s.open == 1u && s.uploads == 1u && !s.seconds && atomic_load(&u.ncall) == 4u, "open %llu, uploads %llu", (unsigned long long)s.open, (unsigned long long)s.uploads);
  put_q(&u, 0, "P", 0);
  CHECK(calls(&u, 7u), "%u calls, not 7", atomic_load(&u.ncall));
  is_call(&u, 4, 1, 1, 5);
  ended_by(&u, XN_RL_SHADOW);
  finish(&u);
}
static void *reads(void *x) { Env *u = x; uint8_t out[64 * 64 * 4]; const uint32_t r[6] = {0, 0, 0, 64, 64, 1}; (void)execReadTexture(u->e, up_tex(u->e), 0, 0, r, out, sizeof out); return NULL; }
enum { H_DRY, H_LIMIT, H_OFF, H_GATE, H_DRAIN, H_READ, H_EXIT, H_DESTROY, H_N };
static void nothing_else(int t) {   // nothing is queued behind the builds
  static const char *const name[H_N] = {"queue 0 runs dry", "the time limit", "the switch goes off", "the gate shuts", "a thread waits for all", "a read-back", "the exit begins", "exec is destroyed"};
  static const uint32_t why[H_N] = {XN_RL_DRY, XN_RL_LIMIT, XN_RL_OFF, XN_RL_OFF, XN_RL_CPU, XN_RL_READ, XN_RL_ENDS, XN_RL_ENDS};
  static Env u; begin(&u, name[t], 1);
  put_q(&u, 1, "JWBJL", L1); put_q(&u, 0, "D", 0);
  execGate(u.e, 0);
  CHECK(calls(&u, 2u) && stats(&u).open == 1u, "%u calls, not 2", atomic_load(&u.ncall));
  pthread_t th;
  if (t == H_DRY) atomic_store(&u.d->fake_hw_out[0], 0u);
  else if (t == H_LIMIT) __atomic_store_n(&g_xn_rt_late_limit_ns, 1000000ull, __ATOMIC_RELAXED);
  else if (t == H_OFF) __atomic_store_n(&g_xn_rt_late, 0u, __ATOMIC_RELAXED);
  else if (t == H_GATE) { execGate(u.e, 1); execDrain(u.e); CHECK(atomic_load(&u.ncall) == 3u, "a drain behind a shut gate left a half stream"); }
  else if (t == H_DRAIN) execDrain(u.e);
  else if (t == H_READ) { assert(!pthread_create(&th, NULL, reads, &u)); pthread_join(th, NULL); }
  else if (t == H_EXIT) {
    (void)execHaltSubmitsForExit(u.e, 1000000000ull); usleep(5000);
    CHECK(atomic_load(&u.ncall) == 2u, "a ticket after the exit began");
    CHECK(stats(&u).cuts == 1u && !stats(&u).seconds, "a second part after the exit began");
    g_xn_rt_late = 0; return;   // as at the exit of the game: nobody waits for what is queued
  } else { execDestroy(u.e); CHECK(atomic_load(&u.ncall) == 3u, "destroyed with a half stream"); free(u.d); g_xn_rt_late = 0; return; }
  CHECK(calls(&u, 3u), "%u calls, not 3: the hold did not end", atomic_load(&u.ncall));
  is_call(&u, 2, 1, 1, 5); ended_by(&u, why[t]);
  finish(&u);
}
static void all_queues(void) {   // the device joins all queues while it encodes the first part: whoever waits for all waits for the builds too
  static Env u; g_manual = 1; begin(&u, "the first part is published to all queues", 1);
  atomic_store(&u.d->mid_ticket_global_sync_flag, 1);
  put_q(&u, 1, "JWBJL", L1); put_q(&u, 0, "D", 0);
  execGate(u.e, 0);
  CHECK(calls(&u, 3u), "%u calls, not 3", atomic_load(&u.ncall));
  is_call(&u, 1, 1, 1, 5); ended_by(&u, XN_RL_ALL);
  CHECK(after(&u, u.call[2].ticket, u.call[1].ticket), "queue 0 waits for the first part alone");
  finish(&u);
}
#define FAR 0x8000400000ull
static void early_wait(void) {   // the label the rest writes had the same value before: the reader's wait is met by that one, and the check must say so
  static Env u; g_manual = 1; begin(&u, "a wait that an older label meets", 1);
  put_q(&u, 0, "DL", L1); put_q(&u, 1, "JWBJL", L1); execWaitLabel(u.e, 3, L1, 8, 1); put_q(&u, 3, "J", 0); put_q(&u, 0, "P", 0);
  execGate(u.e, 0);
  CHECK(calls(&u, 5u), "%u calls, not 5", atomic_load(&u.ncall));
  g_early = 1; finish(&u); g_early = 0;
}
static Env *g_shut;
static uint32_t g_shut_at;
static void shut(const ExecConvert *j, uint32_t n) { (void)j; (void)n; if (g_shut) { g_shut_at = atomic_load(&g_shut->ncall); execGate(g_shut->e, 1); } }
static void released_then_shut(void) {   // the hold has ended, a revive upload goes first, and the gate shuts before the rest is taken
  static Env u; begin(&u, "the gate shuts behind the end of the hold", 1);
  const ExecConvert j = {.texture = up_tex(u.e), .va = FAR, .bytes = 4096};   // blocked until "DL" has written there
  put_q(&u, 1, "JWBJL", L1); put_q(&u, 0, "DL", FAR); put_q(&u, 0, "P", 0); execConvertMaintRevive(u.e, &j, 1);
  g_shut = &u; g_mock_jobs_hook = shut;
  execGate(u.e, 0);
  CHECK(calls(&u, 3u), "%u calls, not 3", atomic_load(&u.ncall));
  is_call(&u, 1, 0, 0, 2); is_call(&u, 2, 1, 1, 5);
  g_shut = NULL; g_mock_jobs_hook = NULL;
  CHECK(g_shut_at == 2u, "the upload ran behind call %u, not between the end of the hold and the rest", g_shut_at);
  ended_by(&u, XN_RL_SHADOW);
  finish(&u);
}
// Random queues of a few pictures; the switch changes while they run. Every op reaches the device once and in the order of its queue, every reader of a label is
// behind its writer, on the GPU too, and everything ends.
static uint64_t rnd(uint64_t *s) { uint64_t x = *s; x ^= x << 13; x ^= x >> 7; x ^= x << 17; return *s = x; }
static uint32_t g_rand_cuts, g_rand_ends[XN_RL_ENDS];
static void random_run(uint64_t seed) {
  static Env u; static char name[64]; snprintf(name, sizeof name, "random run %llu", (unsigned long long)seed);
  uint64_t r = seed * 0x9e3779b97f4a7c15ull + 1u;
  g_manual = 1;   // a label of an ended ticket is read from memory, which the mock device never writes
  begin(&u, name, 1);
  g_xn_rt_late_limit_ns = rnd(&r) % 3u ? 100000000000ull : 300000ull;
  atomic_store(&u.d->fake_hw_out[0], rnd(&r) % 2u ? 2u : 0u);
  if (rnd(&r) % 2u) execGate(u.e, 0);   // the queues fill while exec runs
  struct { uint64_t w, rd; uint32_t wq, rq; } dep[40]; uint32_t nd = 0, lab = 3;
  struct { uint32_t q, nops; uint64_t sub; } sent[64]; uint32_t ns = 0;
#define SEND(q_, sh, va) (sent[ns].q = (q_), sent[ns].nops = (uint32_t)strlen(sh), sent[ns].sub = put_q(&u, (q_), (sh), (va)), sent[ns++].sub)
  for (uint32_t pic = 0; pic < 3u; pic++) {
    const uint64_t la = label_va(lab++), lb = label_va(lab++);
    const char *const shape = rnd(&r) % 4u ? "JJWBBJL" : "JWBL";
    const uint64_t b = SEND(1, shape, la);
    if (rnd(&r) % 8u == 0u) __atomic_store_n(&g_xn_rt_late, (uint32_t)(rnd(&r) % 2u), __ATOMIC_RELAXED);
    const uint32_t steps = (uint32_t)(rnd(&r) % 8u);
    int c = 0;
    for (uint32_t k = 0; k < steps; k++) {
      const ExecConvert j = {.texture = up_tex(u.e), .va = rnd(&r) % 2u ? 0x8000900000ull : DST_VA, .bytes = 4096};
      switch (rnd(&r) % 8u) {
      case 0: (void)SEND(0, "D", 0); break;
      case 1: (void)SEND(0, "C", 0); break;
      case 2: (void)SEND(0, "P", 0); break;
      case 3: if (!c) { execWaitLabel(u.e, 3, la, 8, 1); const uint64_t x = SEND(3, "RL", lb); dep[nd++] = (__typeof__(dep[0])){b, x, 1, 3}; c = 1; } break;
      case 4: (void)SEND(3, "J", 0); break;
      case 5: execConvertMaintUpload(u.e, &j, 1); break;
      case 6: (void)SEND(1, "J", 0); break;
      default: usleep((useconds_t)(rnd(&r) % 400u)); break;
      }
    }
    if (c && rnd(&r) % 2u) execWaitLabel(u.e, 0, lb, 8, 1);
    execWaitLabel(u.e, 0, la, 8, 1);
    const uint64_t x = SEND(0, "R", 0); dep[nd++] = (__typeof__(dep[0])){b, x, 1, 0};
  }
#undef SEND
  execGate(u.e, 0);
  uint32_t want = 0, got = 0, n = 0;
  for (uint32_t k = 0; k < ns; k++) want += sent[k].nops;
  for (int k = 0; k < 5000 && got < want; k++) { n = atomic_load(&u.ncall); got = 0; for (uint32_t c = 0; c < n; c++) got += u.call[c].to - u.call[c].from; if (got < want) usleep(1000); }
  for (int k = 0; k < 1000 && rec(&u, u.call[n - 1u].ticket).ticket == 0; k++) usleep(1000);   // and the last ticket is committed
  if (getenv("RL_SAY")) for (uint32_t c = 0; c < n; c++) printf("  call %u: queue %u sub %llu [%u, %u) ticket %llu\n", c, u.call[c].q, (unsigned long long)u.call[c].sub, u.call[c].from, u.call[c].to, (unsigned long long)u.call[c].ticket);
  uint32_t first[64], last[64];
  for (uint32_t k = 0; k < ns; k++) {
    uint32_t at = 0; first[k] = last[k] = UINT32_MAX;
    for (uint32_t c = 0; c < n; c++) if (u.call[c].q == sent[k].q && u.call[c].sub == sent[k].sub) { CHECK(u.call[c].from == at, "queue %u: an op twice or left out", sent[k].q); at = u.call[c].to; if (first[k] == UINT32_MAX) first[k] = c; last[k] = c; }
    CHECK(at == sent[k].nops, "queue %u: %u of %u ops", sent[k].q, at, sent[k].nops);
    for (uint32_t j = 0; j < k; j++) if (sent[j].q == sent[k].q) CHECK(last[j] < first[k], "queue %u runs out of order", sent[k].q);
  }
  for (uint32_t k = 0; k < nd; k++) {
    uint32_t w = 0, x = 0;
    for (uint32_t j = 0; j < ns; j++) { if (sent[j].q == dep[k].wq && sent[j].sub == dep[k].w) w = last[j]; if (sent[j].q == dep[k].rq && sent[j].sub == dep[k].rd) x = first[j]; }
    CHECK(w < x && after(&u, u.call[x].ticket, u.call[w].ticket), "a reader of the builds is not behind them");
  }
  const XnRlStats s = stats(&u);
  g_rand_cuts += (uint32_t)s.cuts; for (uint32_t k = 0; k < XN_RL_ENDS; k++) g_rand_ends[k] += (uint32_t)s.ends[k];
  finish(&u);
}
static const struct { const char *what, *from, *to; } mut[] = {
  {"the cut is made with the switch off", "return __atomic_load_n(&g_xn_rt_late, __ATOMIC_RELAXED) != 0u; }", "return 1; }"},
  {"the shadow map does not end the hold", "rl_shadow(s) ? XN_RL_SHADOW : XN_RL_ENDS;", "rl_shadow(s) ? XN_RL_ENDS : XN_RL_ENDS;"},
  {"a small depth pass counts as the shadow map", "|| p->width < XN_RL_SHADOW_MIN || p->height < XN_RL_SHADOW_MIN) continue;", ") continue;"},
  {"queue 0's wait for the builds is not seen", "return XN_RL_WAIT;", "(void)0;"},
  {"a fence behind the builds is not seen", "i->fence == w->fence && i->value >= w->value) return 1;", "i->fence == w->fence && i->value >= w->value) return 0;"},
  {"a queue that waits for the builds itself is not followed", "stuck |= 1u << q; again = 1;", "stuck |= 1u << q; again = 0;"},
  {"rays go first", "if (o && o->rt_shader) return XN_RL_RAYS;", "(void)o;"},
  {"a second stream with builds goes first", "if (s->nbuild_as || s->ncopy_as) return XN_RL_BUILDS;", ""},
  {"an upload reads bytes too early", "return stream_writes_reads(e, l->stream, &r) ? XN_RL_BYTES : XN_RL_ENDS;", "(void)r; return XN_RL_ENDS;"},
  {"a conversion home goes first", "if (n->jobs[k].to_title) return XN_RL_HOME;", "(void)0;"},
  {"a page edit goes first", "return XN_RL_EDIT;", "(void)0;"},
  {"a present goes first", "return XN_RL_PRESENT;", "break;"},
  {"a read-back goes first", "return XN_RL_READ;", "break;"},
  {"an empty GPU does not end the hold", "!hw_outstanding_count(e, 0u) ? XN_RL_DRY", "!hw_outstanding_count(e, 0u) ? XN_RL_ENDS"},
  {"there is no time limit", ">= g_xn_rt_late_limit_ns) return XN_RL_LIMIT;", ">= g_xn_rt_late_limit_ns) (void)0;"},
  {"exec sleeps on a held rest", "if ((held_label || e->rl_item) && !dead_load(e)", "if (held_label && !dead_load(e)"},
  {"a thread that waits does not end it", "return XN_RL_CPU;", "(void)0;"},
  {"the switch goes off and the rest stays", "if (!rl_on() || e->gate) return XN_RL_OFF;", "if (e->gate) return XN_RL_OFF;"},
  {"a shut gate keeps the rest", "if (__builtin_expect(e->gate && !i->ahead && !i->rt_late, 0)) continue;", "if (__builtin_expect(e->gate && !i->ahead, 0)) continue;"},
  {"behind a shut gate a half stream counts as idle", "if (h && (!e->gate || h->ahead || h->rt_late)) return 0;", "if (h && (!e->gate || h->ahead)) return 0;"},
  {"a lost hold: nobody knows of the rest", "  e->rl_item = i; e->rl_since", "  e->rl_since"},
  {"the rest does not wait for the main ticket", "hwsync_set(req, 0, e->hw_committed.ev[0]);", "(void)req;"},
  {"a circle: the rest waits for the ticket of the shadow map, which is not made yet", "hwsync_set(req, 0, e->hw_committed.ev[0]);", "hwsync_set(req, 0, e->committed + 2u);"},
  {"the rest starts from the front again", "const uint32_t first_op = i->rt_late ? i->resume_op : 0u;", "const uint32_t first_op = 0u;"},
  {"the waits in front of the builds stay in the first part", "    if (op == EXEC_OP_BARRIER) continue;\n    at = build + 1u;", "    at = build + 1u;\n    if (op == EXEC_OP_BARRIER) continue;"},
  {"the labels are told with the first part: a reader comes before the hold ended", "  b->ops += at;\n  const uint64_t t = flush_batch(e, b, i->arrival, FLUSH_OTHER);\n",
   "  b->ops += at;\n  const uint64_t t = flush_batch(e, b, i->arrival, FLUSH_OTHER);\n  pthread_mutex_lock(&e->lock); for (uint32_t k = 0; k < s->nlabels; k++) apply_label_locked(e, &s->labels[k], t, &e->queue[i->queue].sync); pthread_mutex_unlock(&e->lock);\n"},
  {"an orphan: the rest is not told as committed", "rl_second_over(e, submitted); }", "rl_second_over(e, 0); }"},
  {"the join of all queues ends with the first part", "if (i->rl_all) { b->touched_pub = 1; e->open_pub_global = 1; }", ""},
  {"a night without a shadow map is held", "else if (!shadows) why = XN_RL_NO_SHADOW;", "else if (0) why = shadows;"},
  {"a job that may write a texture is held", "else if (ops_may_write_tex(s, at, s->nops)) why = XN_RL_TEX;", ""},
  {"an early wait is not counted", "if (early) RL_INC(e, early);", "(void)0;"},
  {"every passing stream counts as early", "if (early) RL_INC(e, early);", "RL_INC(e, early);"},
  {"a label in front does not refuse the cut", "if (op == EXEC_OP_DISPATCH) jobs++; else other++;", "if (op == EXEC_OP_DISPATCH) jobs++; (void)other;"},
};
static int plant(const char *dir, const char *cc, const char *src) {
  int bad = 0; char *exec = slurp("src/exec/exec.c"); assert(exec);
  for (uint32_t i = 0; i < sizeof mut / sizeof *mut; i++) {
    const char *p = strstr(exec, mut[i].from);
    char base[512], cmd[8192];
    if (!p || strstr(p + 1, mut[i].from)) { printf("NOT PLANTED %u %s: the text must be there once\n", i, mut[i].what); bad = 1; continue; }
    snprintf(base, sizeof base, "%s/exec_rt_late_mut", dir); snprintf(cmd, sizeof cmd, "%s.c", base);
    FILE *f = fopen(cmd, "wb"); assert(f);
    fwrite(exec, 1, (size_t)(p - exec), f); fputs(mut[i].to, f); fputs(p + strlen(mut[i].from), f); fclose(f);
    snprintf(cmd, sizeof cmd, "%s -w %s.c %s -o %s >%s.log 2>&1", cc, base, src, base, base);
    if (system(cmd)) { printf("DID NOT BUILD %u %s, see %s.log\n", i, mut[i].what, base); return 1; }
    snprintf(cmd, sizeof cmd, "%s >%s.log 2>&1", base, base);
    const int st = system(cmd);
    snprintf(cmd, sizeof cmd, "%s.log", base);
    char *said = slurp(cmd), *fail = said ? strstr(said, "FAIL ") : NULL;
    const int caught = WIFEXITED(st) && WEXITSTATUS(st) == 1 && fail;
    if (fail) fail[strcspn(fail, "\n")] = 0;
    printf("%s %u %s: %.200s\n", caught ? "caught" : "MISSED", i, mut[i].what, fail ? fail + 5 : "");
    bad |= !caught; free(said);
  }
  free(exec);
  printf("test_exec_rt_late --mut: %s\n", bad ? "FAILED" : "every planted fault was caught");
  return bad;
}
int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  if (argc == 5 && !strcmp(argv[1], "--mut")) return plant(argv[2], argv[3], argv[4]);
  pthread_t th; assert(!pthread_create(&th, NULL, watch, NULL));
  whole("the switch is off", "JJWBBJL", 0, 0, 1);
  shadow_case(); (void)edit_waits_today();
  for (int t = 0; t < T_N; t++) between(t);
  quiet();
  for (int t = 0; t < H_N; t++) nothing_else(t);
  all_queues();
  released_then_shut();
  early_wait();
  whole("no shadow map since the last builds", "JWBJL", 1, XN_RL_NO_SHADOW, 0);
  whole("no job in front", "WBJL", 1, XN_RL_NO_JOB, 1);
  whole("a label in front", "JLWBJ", 1, XN_RL_OP, 1);
  whole("a job behind the builds may write a texture", "JWBXL", 1, XN_RL_TEX, 1);
  for (uint64_t k = 1; k <= 400u; k++) random_run(k);
  printf("400 random runs, %u cuts; ended by", g_rand_cuts);
  for (uint32_t k = 0; k < XN_RL_ENDS; k++) printf(" %u", g_rand_ends[k]);
  printf("\ntest_exec_rt_late: ok\n");
  return 0;
}
