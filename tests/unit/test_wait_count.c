// [WAIT_HIDDEN]: the waits that only uploads into hidden levels asked for are known wherever they are inherited (HwSync.less), and the time
// they cost queue 0 is counted along the chain (xn_wait_count.h). CPU only, mock device. XN_FAULT=1..3 plants a fault in the numbers handed on.
#define main async_compute_main
#include "test_exec_async_compute.c"
#undef main
#include "xn_wait_count.h"

static ExecHandle g_hidden, g_shown;
static uint64_t g_want[8][EXEC_HW_QUEUES], g_less[8][EXEC_HW_QUEUES], g_up[3];
static uint32_t g_n;
static int seen(void *self, const ExecConvert *j, uint32_t n) {
  (void)self;
  for (uint32_t i = 0; i < n; i++) if (j[i].texture != g_hidden) return j[i].texture == g_shown ? 1 : 2;
  return 0;
}
static void at_commit(void *ctx, uint64_t t) {
  MockDev *d = ctx; (void)t;
  assert(g_n < 8);
  memcpy(g_want[g_n], d->cur_wait_ev, sizeof g_want[0]);
  execOpenWaitLess(d->e, d->cur_wait_ev, g_less[g_n], g_up);
  g_n++;
}
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "test_wait_count:%d: %s\n", __LINE__, #x); return 1; } } while (0)

// how 0: hidden; 1: shown; 2: hidden, but the texture itself was used by the running work; 3: hidden, without XNATIVE_MEMGATE;
// 4: hidden, and an upload into a shown level joins its ticket.
static int exec_case(int how) {
  if (how == 3) unsetenv("XNATIVE_MEMGATE"); else setenv("XNATIVE_MEMGATE", "1", 1);
  UpEnv u; up_env(&u, 0);
  const uint64_t c = u.t_hw1;
  ExecHandle a = up_tex(u.e), b = up_tex(u.e);
  execMarkRowPublished(u.e, a); execMarkRowPublished(u.e, b);
  g_hidden = how == 1 ? 0 : a; g_shown = how == 1 ? a : b;
  if (how == 2) atomic_store(&execObject(a)->last_used_ticket, c);
  g_n = 0; memset(g_up, 0, sizeof g_up);
  pthread_mutex_lock(&u.d->mu); u.d->before_commit_try_ctx = u.d; u.d->before_commit_try_hook = at_commit; pthread_mutex_unlock(&u.d->mu);
  const uint32_t at = up_nlog(&u);
  ExecConvert j = {.texture = a, .va = 0x8000700000ull, .bytes = 4096}, k = {.texture = b, .va = 0x8000710000ull, .bytes = 4096};
  if (how == 4) execBatchBegin(u.e);
  execConvertMaintUpload(u.e, &j, 1);
  if (how == 4) { execConvertMaintUpload(u.e, &k, 1); execBatchEnd(u.e); }
  assert(wait_log_count_timeout(u.d, at + 1u, 2000));
  SimpleStream *s = up_stream(&u); init_disp_stream(s, u.pipe);
  assert(execSubmit(u.e, 0, &s->s) != 0);          // queue 0 waits for the upload, and for what that waited for
  assert(wait_log_count_timeout(u.d, at + 2u, 2000));
  for (uint32_t i = 0; i < g_n; i++) if (g_n != 2 || g_want[i][1] != c || (i && g_want[i][2] <= c))
    fprintf(stderr, "ticket %u of %u waits for %llu %llu %llu; the shaders are %llu\n", i, g_n, (unsigned long long)g_want[i][0], (unsigned long long)g_want[i][1], (unsigned long long)g_want[i][2], (unsigned long long)c);
  CHECK(g_n == 2 && g_want[0][1] == c && g_want[1][1] == c && g_want[1][2] > c);
  const uint64_t left = how == 0 ? 0 : c;
  CHECK(how ? g_less[0][1] == left && g_less[1][1] == left : g_less[0][1] < c && g_less[1][1] < c);
  CHECK(g_less[1][2] == g_want[1][2]);             // the upload itself is still waited for
  CHECK(g_up[0] == (how == 0 || how == 4) && g_up[1] == (how == 1 || how == 4) && !g_up[2]);
  up_done(&u);
  return 0;
}
static int near(double a, double b) { return a - b < 1e-9 && b - a < 1e-9; }
// Times from 100 on, since 0 stands for none. Shaders on queue 1 until 10, an upload on queue 2
// behind them until 11, queue 0 behind both until 15. Without the upload's wait for the shaders it ends at 1.5, and queue 0, which had work until 1, stands for 0.5 and not for 10.
static int chain_case(int fault) {
  static XnWaitCount w;
  memset(&w, 0, sizeof w);
  const uint64_t none[3] = {0}, shaders[3] = {0, 2, 0}, both[3] = {0, 2, 3}, upload[3] = {0, 0, 3};
  xnWcCommit(&w, 1, 0, 7, 100.0, none, none);
  xnWcCommit(&w, 2, 1, 7, 100.0, none, none);
  xnWcCommit(&w, 3, 2, 7, 100.5, shaders, fault == 1 ? shaders : none);
  xnWcCommit(&w, 4, 0, 7, 100.6, both, fault == 2 ? both : upload);
  xnWcCommit(&w, 6, 0, 8, 100.7, none, none);         // 5 was never handed over
  xnWcEnded(&w, 6, 115.0, 116.0);                     // the ends come in any order
  xnWcEnded(&w, 4, 111.0, 115.0);
  xnWcEnded(&w, 3, 110.0, fault == 3 ? 110.0 : 111.0);
  CHECK(!w.sum.tickets);
  xnWcEnded(&w, 2, 100.0, 110.0);
  xnWcEnded(&w, 1, 100.0, 101.0);
  CHECK(w.sum.tickets == 3 && near(w.sum.stood[0], 10.0) && near(w.sum.stood[1], 0.5) && near(w.end[1][2], 101.5) && near(w.ahead, 9.5));
  CHECK(w.sum.frames == 2 && near(w.sum.sooner, 9.5));
  for (uint64_t t = 7; t < 7 + 2000; t++) xnWcCommit(&w, t, 0, 9, 120.0, none, none);   // none of them ever ends: the count goes on
  CHECK(w.sum.lost == 2000 - XN_WC_TICKETS / 2);
  xnWcCommit(&w, 1, 0, 1, 0.0, none, none);         // another device
  CHECK(!w.sum.lost && w.next == 1);
  const double t0 = (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  for (uint64_t t = 2; t < 200002; t++) { const uint64_t f[3] = {t - 1, t - 2, t - 3}; xnWcCommit(&w, t, t % 3, t / 30, (double)t, f, f); if (t > 30) xnWcEnded(&w, t - 30, (double)t, (double)t + 1.0); }
  printf("test_wait_count: %.0f ns a ticket\n", ((double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 2e5);
  return 0;
}
int main(void) {
  const int fault = getenv("XN_FAULT") ? atoi(getenv("XN_FAULT")) : 0;
  setenv("XNATIVE_UP_HW2", "1", 1); setenv("XNATIVE_UP_HW2_MIN_BYTES", "0", 1); setenv("XNATIVE_UP_ROWPUB", "0", 1);
  g_mock_levels_seen = seen;
  if (chain_case(fault)) return 1;
  for (int how = 0; how < 5; how++) if (exec_case(how)) { fprintf(stderr, "case %d\n", how); return 1; }
  printf("test_wait_count: ok\n");
  return 0;
}
