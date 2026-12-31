// One thread has a batch open (execBatchBegin) and needs a lock before it can close it; another thread has
// that lock and waits for exec. ExecuteCommandLists and a descriptor write do this with gfxLock, when the descriptor's page has its
// newest bytes on the GPU. exec must run what the second thread waits for although the batch is open, or nobody moves again.
// CPU only: the mock device of test_exec_async_compute.c.
// test_exec_batch_lock every case must go through
// test_exec_batch_lock --neg linked with an exec that does not wake for such an item: every case must get stuck
// It ends by itself: after LIMIT_MS the batch is closed without the lock, which frees both threads; a watchdog ends the program.
#define main async_compute_main
#include "test_exec_async_compute.c"
#undef main
#include <signal.h>

enum { LIMIT_MS = 2000, WATCHDOG_S = 20 };
enum { K_READBACK, K_MAP, K_READ, K_TICKET, K_KINDS };
static const char *const k_name[K_KINDS] = {"readback (execConvertSync)", "page map (execMapSync)", "texture read (execReadTexture)",
  "open ticket (execWaitTicket)"};
typedef struct { Exec *e; int kind, failed; ExecHandle t; pthread_mutex_t lock; _Atomic int holds; _Atomic uint64_t open; } Two;
static void on_ops(void *c, uint64_t ticket, uint32_t q, uint64_t sub, uint32_t from, uint32_t to) { (void)q; (void)sub; (void)from; (void)to; atomic_store(&((Two *)c)->open, ticket); }

static void on_alarm(int s) {
  (void)s;
  static const char m[] = "FAIL test_exec_batch_lock: still stuck after the batch was closed, ended by the watchdog\n";
  (void)!write(1, m, sizeof m - 1);
  _exit(1);
}
static void *holder(void *a) {   // the descriptor write
  Two *x = a;
  const GpuConvertJob j = {.texture = x->t, .va = MEM_LO + 0x40000000ull, .bytes = 4096, .to_title = 1};
  const ExecMap m = {.va = MEM_LO + 0x42000000ull, .first_page = 0, .pages = 1};
  const uint32_t page = 9;
  pthread_mutex_lock(&x->lock);
  atomic_store(&x->holds, 1);
  if (x->kind == K_READBACK) (void)execConvertSync(x->e, &j, 1);
  else if (x->kind == K_MAP) (void)execMapSync(x->e, &m, 1, &page, 1);
  else if (x->kind == K_TICKET) execWaitTicket(x->e, atomic_load(&x->open));
  else {
    const uint32_t region[6] = {0, 0, 0, 4, 4, 1};
    uint8_t out[64];
    memset(out, 0xff, sizeof out);             // the mock device answers with zeros
    x->failed = !execReadTexture(x->e, x->t, 0, 0, region, out, sizeof out) || out[0] || out[63];
  }
  pthread_mutex_unlock(&x->lock);
  return NULL;
}
// lists: command lists that the batch's thread has queued before it needs the lock. 1: it got the lock with the batch open.
static int run(int kind, int lists) {
  alarm(WATCHDOG_S);                           // each case has its own
  static MockDev d;
  Two x = {.kind = kind, .lock = PTHREAD_MUTEX_INITIALIZER};
  Exec *e = x.e = make_exec(&d, EXEC_HW_QUEUES, 0);
  SimpleStream s, in[2];
  const ExecHandle pipe = make_compute_pipe(e);
  init_disp_stream(&s, pipe); init_disp_stream(&in[0], pipe); init_disp_stream(&in[1], pipe);
  x.t = make_tex(e);
  assert(execSubmit(e, 0, &s.s));
  execDrain(e);
  usleep(50000);                               // exec sleeps
  const uint64_t before = atomic_load(&x.open);   // 0: no hook yet
  d.on_ops_ctx = &x; d.on_ops_hook = on_ops;
  execBatchBegin(e);
  for (int k = 0; k < lists; k++) assert(execSubmit(e, 0, &in[k].s));
  uint64_t cell = 0;
  if (kind == K_TICKET) {                      // a wait that is met wakes exec: it encodes the lists and sleeps with their ticket open
    execWait(e, 0, execFence(e, &cell), 0);
    for (int ms = 0; ms < LIMIT_MS && atomic_load(&x.open) == before; ms++) usleep(1000);
    assert(atomic_load(&x.open) != before);
    usleep(20000);
  }
  pthread_t th;
  assert(!pthread_create(&th, NULL, holder, &x));
  while (!atomic_load(&x.holds)) usleep(100);
  int got = 0;
  for (int ms = 0; ms < LIMIT_MS && !got; ms++) {
    if (pthread_mutex_trylock(&x.lock)) { usleep(1000); continue; }
    pthread_mutex_unlock(&x.lock);
    got = 1;
  }
  execBatchEnd(e);
  pthread_join(th, NULL);
  execDrain(e);
  if (x.failed && got) { printf("FAIL %s: no answer from the read\n", k_name[kind]); exit(1); }
#ifndef NO_COUNTS                              // to build it with an exec.c that has no such flush
  const ExecCounts n = execCount(e);
  if (n.batch_wakes != (uint64_t)(kind <= K_READ && got) || n.batch_wakes_asleep > n.batch_wakes) {
    printf("FAIL %s: batch_wakes=%llu batch_wakes_asleep=%llu, wanted %d wake\n", k_name[kind], (unsigned long long)n.batch_wakes, (unsigned long long)n.batch_wakes_asleep, kind <= K_READ && got);
    exit(1);
  }
#endif

  execDestroy(e);
  return got;
}
int main(int argc, char **argv) {
  const int neg = argc > 1 && !strcmp(argv[1], "--neg");
  setvbuf(stdout, NULL, _IOLBF, 0);
  signal(SIGALRM, on_alarm);
  int bad = 0;
  for (int k = 0; k < K_KINDS; k++) for (int lists = k == K_TICKET; lists < 3; lists++) {
    const int got = run(k, lists), ok = got == !neg;
    printf("%s %s, %d lists queued: %s\n", ok ? (neg ? "caught" : "ok  ") : "FAIL", k_name[k], lists,
           got ? "goes through" : "DEADLOCK until the test's limit let go");
    bad |= !ok;
  }
  printf("test_exec_batch_lock%s: %s\n", neg ? " --neg" : "", bad ? "FAILED" : "ok");
  return bad;
}
