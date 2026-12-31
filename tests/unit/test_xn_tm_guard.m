// CPU-only test of memSetGuard and xn_tm_guard.c. A store to a protected page raises a real signal.
// The handler calls memFault and the texture owner records when it hears about the store.
//
//   test_xn_tm_guard              all cases
//   test_xn_tm_guard <case>       one case
//   test_xn_tm_guard --stress S   S seconds of threads (built with TSan as well)
//   test_xn_tm_guard --neg DIR COMPILE...
//       plants each fault of `mutants` into a copy of the source in DIR, builds this file with it and runs the case that must fail
#ifndef MEM_SRC
#define MEM_SRC "../../src/mem/mem.m"
#endif
#ifndef GUARD_SRC
#define GUARD_SRC "../../src/mem/xn_tm_guard.c"
#endif
#include MEM_SRC
#define touch xnGuardTouch_   // keeps the names of the two included files apart
#define fresh xnGuardFresh_
#define check xnGuardCheck_
#include GUARD_SRC
#undef touch
#undef fresh
#undef check
#include <signal.h>
#include <sys/ucontext.h>
#include <sys/wait.h>

static const char *g_case = "?";
#define CHECK(c, ...) do { if (!(c)) { fprintf(stderr, "FAIL %s line %d: %s: ", g_case, __LINE__, #c); fprintf(stderr, "" __VA_ARGS__); fputc('\n', stderr); _exit(1); } } while (0)

enum { W = MEM_W, R = MEM_R, RW = MEM_R | MEM_W, GRANULES = 64, PAGES = 64, EXT = 256 };
static Mem *M;
static uint64_t at(uint32_t g, uint32_t part) { return MEM_LO + g * MEM_PAGE + part * HP; }

// the stand-in for the texture memory owner, and an old owner (the touch hook)
struct XnTm {
  os_unfair_lock state;
  uint32_t told[PAGES][4], tells, wrote_calls, wrote_page, wrote_parts, wrote_by; uint64_t wrote_at;
  uint32_t answer;            // extra parts it gives up
  uint32_t order;             // g_order when told
  void (*during)(uint32_t page, uint32_t part);
  uint64_t ver[PAGES][4];     // stress: moves before a write lands
};
static struct XnTm T;
static struct { uint32_t calls, page, part, access, order; int ret; void (*during)(uint32_t page, uint32_t part); } Old;
static uint32_t g_order; static int g_stress;
static _Thread_local struct { uint64_t va; uint8_t val; int armed, landed_early, refused, faults; } Store;
static char *bytesOf(uint32_t page) { return M->ext[0].base + page * MEM_PAGE; }
static uint8_t peek(const char *p) { uint8_t v; __asm__ volatile("ldrb %w0, [%1]" : "=r"(v) : "r"(p) : "memory"); return v; }
static void noLanding(uint32_t page) { if (!g_stress && Store.armed && peek(bytesOf(page) + Store.va % MEM_PAGE) == Store.val) Store.landed_early = 1; }

uint32_t xnTmTouch(XnTm *t, uint32_t page, uint32_t part) {
  CHECK(t == &T && page < PAGES && part < 4, "page %u part %u", page, part);
  noLanding(page);
  os_unfair_lock_lock(&t->state);
  t->told[page][part]++; t->tells++; t->order = ++g_order; t->ver[page][part]++;
  for (uint32_t k = 0; k < 4; k++) if (k != part && t->answer >> k & 1) t->ver[page][k]++;
  void (*f)(uint32_t, uint32_t) = t->during; t->during = NULL;
  uint32_t a = t->answer;
  os_unfair_lock_unlock(&t->state);
  if (f) f(page, part);
  return a | 1u << part;
}
void xnTmWrote(XnTm *t, uint32_t page, uint32_t parts, uint32_t by, uint64_t pos) {
  CHECK(t == &T && page < PAGES);
  os_unfair_lock_lock(&t->state);
  t->wrote_calls++; t->wrote_page = page; t->wrote_parts = parts; t->wrote_by = by; t->wrote_at = pos;
  for (uint32_t k = 0; k < 4; k++) if (parts >> k & 1) t->ver[page][k]++;
  os_unfair_lock_unlock(&t->state);
}
static int oldTouch(void *ctx, uint32_t page, uint32_t part, uint32_t access) {
  (void)ctx; noLanding(page);
  Old.calls++; Old.page = page; Old.part = part; Old.access = access; Old.order = ++g_order;
  void (*f)(uint32_t, uint32_t) = Old.during; Old.during = NULL;
  if (f) f(page, part);
  return Old.ret;
}

// guest stores. One instruction, so the handler can carry it out itself and step over it.
static int g_no_hand;
static void onFault(int sig, siginfo_t *si, void *uc_) {
  (void)sig; ucontext_t *uc = uc_; uint64_t a = (uint64_t)si->si_addr;
  if (!M || !Store.armed || a != Store.va || !(uc->uc_mcontext->__es.__esr >> 6 & 1)) { fprintf(stderr, "FAIL %s: crash at %llx\n", g_case, a); _exit(1); }
  Store.faults++;
  MemVerdict v = g_no_hand ? memFaultNoHand(M, a, 1) : memFault(M, a, 1, W);
  if (v.what == MEM_FAULT_RETRY) return;
  if (v.what == MEM_FAULT_BY_HAND) { __atomic_store_n((uint8_t *)v.hand, Store.val, __ATOMIC_RELEASE); memFaultDone(M, a, 1); }
  else Store.refused = 1;
  uc->uc_mcontext->__ss.__pc += 4;
}
// 1: it landed. The value must differ from what is there.
static int put(uint64_t va, uint8_t v) {
  Store.va = va; Store.val = v; Store.landed_early = Store.refused = Store.faults = 0; Store.armed = 1;
  __asm__ volatile("strb %w0, [%1]" : : "r"(v), "r"(va) : "memory");
  Store.armed = 0;
  CHECK(!Store.landed_early, "an owner heard of a store at %llx after it had landed", va);
  return !Store.refused;
}
static uint8_t g_val;
// A store that must land, be seen on the page and be told to exactly these owners
static void store(uint32_t g, uint32_t page, uint32_t part, uint32_t off, int tm, int old, int line) {
  uint32_t t0 = T.tells, k0 = T.told[page][part], o0 = Old.calls; if (!++g_val) ++g_val;
  CHECK(put(at(g, part) + off, g_val), "line %d: refused", line);
  CHECK(peek(bytesOf(page) + part * HP + off) == g_val, "line %d: lost", line);
  CHECK(T.tells - t0 == (uint32_t)tm && T.told[page][part] - k0 == (uint32_t)tm, "line %d: the new owner was told %u times, not %d", line, T.tells - t0, tm);
  CHECK(Old.calls - o0 == (uint32_t)old, "line %d: the old owner was asked %u times, not %d", line, Old.calls - o0, old);
}
#define STORE(g, page, part, tm, old) store(g, page, part, 100, tm, old, __LINE__)

static void protect(uint32_t page, uint32_t parts) { XnTmArm a = {page, parts}; xnTmGuardProtect(M, &a, 1); }
static void mark(uint32_t page, uint32_t parts, uint32_t rights) { CHECK(memMark(M, &page, 1, parts, rights) == MEM_OK); }
static uint32_t newPage(void) { uint32_t p; CHECK(memPages(M, 1, 1, &p) == MEM_OK && p < PAGES); return p; }
static void mapAt(uint32_t g, uint32_t page) { CHECK(memMap(M, at(g, 0), page == MEM_NONE ? NULL : &page, 1, page == MEM_NONE ? 0 : RW) == MEM_OK); }
static int hostW(uint32_t g, uint32_t part) { return protAt(M, grain(at(g, 0)) * 4ull + part) & MEM_W; }

static void setUp(void) {
  Mem *m = calloc(1, sizeof *m); int ok = 1;
  m->low = 1; m->own = 4; m->ext_pages = EXT; m->lin.phys_pages = HOST;
#define T_(p, n) ok &= (m->p = table(n)) != NULL
  T_(flags, GRAINS); T_(prot, GRAINS); T_(unit, GRAINS * 16ull); T_(attr, GRAINS * 2ull); T_(cpu, GRAINS * 4ull); T_(gpu, GRAINS * 4ull); T_(next, GRAINS * 4ull); T_(prev, GRAINS * 4ull); T_(deferAt, GRAINS * sizeof *m->deferAt);
  T_(taken, POOL); T_(dirty, POOL); T_(head, POOL * 4ull); T_(lacks, HOST * 4ull); T_(rev, HOST * 16ull); T_(pageAttr, HOST * 2ull); T_(refs, HOST * 4ull); T_(moving, HOST * 4ull); T_(queued, HOST * 4ull); T_(hist, HOST * 4ull); T_(deferPin, HOST * 4ull); T_(since, HOST * 8ull); T_(editAt, HOST * 8ull);
  T_(ext, EXTENTS_MAX * sizeof *m->ext); T_(scratch, HANDS * 2 * HP); T_(lin.pin, HOST * 4ull); T_(lin.zombie, HOST); T_(grainGen, GRAINS * 8ull);
#undef T_
  ok &= (m->ext[0].base = table(EXT * MEM_PAGE)) != NULL;
  mach_vm_address_t a = MEM_LO;
  ok &= !mach_vm_map(me(), &a, GRANULES * MEM_PAGE, 0, VM_FLAGS_FIXED, MEMORY_OBJECT_NULL, 0, FALSE, VM_PROT_NONE, VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE);
  CHECK(ok, "no memory");
  memset(m->flags, F_RES, GRANULES);
  M = m;
  struct sigaction sa = {.sa_sigaction = onFault, .sa_flags = SA_SIGINFO}; sigaction(SIGBUS, &sa, NULL); sigaction(SIGSEGV, &sa, NULL);
  T.state = (os_unfair_lock)OS_UNFAIR_LOCK_INIT;
  CHECK(newPage() == 0);   // stays: the extent is never empty, so never given back
  Old.ret = 1;
  memSetTouch(M, oldTouch, NULL);
  xnTmGuardOn(M, &T);
}
// Two aliases of one new page, at granules 0 and 5
static uint32_t twoAliases(void) { uint32_t p = newPage(); mapAt(0, p); mapAt(5, p); return p; }

// A thread that does one thing while the main one looks
typedef struct { void (*f)(void); _Atomic int state; pthread_t th; } Bg;
static void *bgMain(void *a) { Bg *b = a; atomic_store(&b->state, 1); b->f(); atomic_store(&b->state, 2); return NULL; }
static Bg g_bg;
static void bgRun(void (*f)(void)) { g_bg.f = f; atomic_store(&g_bg.state, 0); CHECK(!pthread_create(&g_bg.th, NULL, bgMain, &g_bg)); while (!atomic_load(&g_bg.state)) usleep(10); }
static int bgDone(void) { return atomic_load(&g_bg.state) == 2; }
static void bgJoin(void) { CHECK(!pthread_join(g_bg.th, NULL)); }
static uint32_t P;         // the page of the case

// cases
static void basic(void) {
  P = twoAliases();
  STORE(0, P, 1, 0, 0);
  protect(P, 2);
  CHECK(!hostW(0, 1) && !hostW(5, 1) && hostW(0, 0) && hostW(5, 2));
  CHECK(peek((char *)at(5, 1) + 100) == g_val && !T.tells);             // reading tells nobody
  STORE(0, P, 0, 0, 0); STORE(5, P, 3, 0, 0);
  STORE(5, P, 1, 1, 0); STORE(5, P, 1, 0, 0); STORE(0, P, 1, 0, 0);     // the second alias, then neither
  CHECK(!Store.faults);
  protect(P, 15); g_no_hand = 1;
  STORE(0, P, 1, 1, 0); STORE(5, P, 2, 1, 0); g_no_hand = 0;
  STORE(0, P, 0, 1, 0);
}
static void uncovered(void) { // the old hook's lock-free answer for a page it has no texture on: all four parts
  P = twoAliases(); mark(P, 15, R); protect(P, 15); Old.ret = 0x1F;
  STORE(0, P, 0, 1, 1);
  STORE(5, P, 1, 1, 0); STORE(0, P, 2, 1, 0); STORE(5, P, 3, 1, 0);
  STORE(0, P, 3, 0, 0);
}
static void oldmark(void) {
  P = twoAliases(); protect(P, 4);
  mark(P, 15, W); STORE(0, P, 2, 1, 0);
  protect(P, 4); mark(P, 15, R); mark(P, 15, RW); STORE(5, P, 2, 1, 0);
  STORE(5, P, 1, 0, 0);
}
static void sibling(void) {
  P = twoAliases(); mark(P, 15, R); protect(P, 2); Old.ret = 0x10 | 3;
  STORE(0, P, 0, 0, 1);      // gives up part 1 for the old owner only
  STORE(0, P, 1, 1, 0);
  Old.ret = 1; STORE(0, P, 2, 0, 1);
}
static void byhand(void) {
  P = twoAliases(); mark(P, 1, R); protect(P, 1); Old.ret = 2;
  STORE(0, P, 0, 1, 1); CHECK(!hostW(0, 0) && !hostW(5, 0));            // the old protection stands
  STORE(5, P, 0, 0, 1);
  protect(P, 1); STORE(5, P, 0, 1, 1);
}
static void protectP(void) { protect(P, 1); }
static void inflight(void) { // a store by hand under the old protection is under way: the part lacks W already, and still protect waits
  P = twoAliases(); mark(P, 1, R); Old.ret = 2;
  MemVerdict v = memFault(M, at(0, 0), 1, W); CHECK(v.what == MEM_FAULT_BY_HAND);
  bgRun(protectP); usleep(50000);
  CHECK(!bgDone(), "protect returned while a store was under way");
  *(volatile uint8_t *)v.hand = 77; memFaultDone(M, at(0, 0), 1); bgJoin();
  STORE(0, P, 0, 1, 1);
}
static void markP(void) { mark(P, 1, R); }
static void markwait(void) { // the old owner's mark, while a store by hand under the new protection is under way
  P = twoAliases(); protect(P, 1); mark(P, 1, R); Old.ret = 2;
  MemVerdict v = memFault(M, at(0, 0), 1, W); CHECK(v.what == MEM_FAULT_BY_HAND);
  bgRun(markP); usleep(50000); CHECK(!bgDone(), "the mark returned while a store was under way");
  memFaultDone(M, at(0, 0), 1); bgJoin();
  Old.ret = 1; CHECK(memHostBegin(M, at(5, 0), 8, W, NULL)); bgRun(markP); usleep(50000); CHECK(!bgDone(), "the mark returned while a host bracket was open");
  memHostEnd(M, at(5, 0), 8); bgJoin();
}
static void reuse(void) {
  for (int round = 0; round < 3; round++) {
    uint32_t p = newPage(); mapAt(0, p); STORE(0, p, 2, 0, 0);
    if (round < 2) protect(p, 5);
    mapAt(0, MEM_NONE); CHECK(memFree(M, p, 1) == MEM_OK);
    if (round == 2) protect(p, 5);                                      // a free page: no wait, but it counts
    if (round == 1) M->dirty[p] = 0;                                    // as after its extent was made again
    uint32_t w0 = T.wrote_calls;
    CHECK(newPage() == p);
    CHECK(T.wrote_calls == w0 + 1 && T.wrote_page == p && T.wrote_parts == 5 && T.wrote_by == XN_TM_W_CPU && !T.wrote_at, "round %d: %u reports", round, T.wrote_calls - w0);
    if (round != 1) CHECK(!peek(bytesOf(p) + 2 * HP + 100));
    mapAt(0, p); STORE(0, p, 0, 0, 0); STORE(0, p, 2, 0, 0);
    mapAt(0, MEM_NONE); CHECK(memFree(M, p, 1) == MEM_OK);
    CHECK(newPage() == p && T.wrote_calls == w0 + 1); CHECK(memFree(M, p, 1) == MEM_OK);
  }
}
static void newalias(void) {
  uint32_t p[3]; for (int i = 0; i < 3; i++) p[i] = newPage();
  protect(p[1], 2);                                                     // before it has any alias
  CHECK(memMap(M, at(10, 0), p, 3, RW) == MEM_OK);
  CHECK(!hostW(11, 1) && hostW(11, 0));
  STORE(10, p[0], 1, 0, 0); STORE(12, p[2], 1, 0, 0);
  mapAt(20, p[1]); CHECK(!hostW(20, 1));
  STORE(20, p[1], 1, 1, 0); STORE(11, p[1], 1, 0, 0);
  protect(p[1], 2);                                                     // a change of the guest's own rights does not open it
  CHECK(memProtect(M, at(11, 0), MEM_PAGE, R, NULL) == MEM_OK && memProtect(M, at(11, 0), MEM_PAGE, RW, NULL) == MEM_OK);
  STORE(11, p[1], 1, 1, 0);
}
static void nullhook(void) {
  P = twoAliases(); memSetTouch(M, NULL, NULL); protect(P, 1);
  STORE(0, P, 0, 1, 0);
  mark(P, 2, R); protect(P, 2); uint32_t t = T.tells;
  CHECK(!put(at(0, 1), 9) && T.tells == t, "without a hook the old protection refuses, and nobody is told");
}
static void protectInBracket(void) { protect(P, 3); }
static void bracket(void) {
  P = twoAliases();
  for (int kind = 0; kind < 2; kind++) {
    uint32_t t = T.tells;
    uint8_t *p = kind ? memPageHostBegin(M, P, 0, 100) : memHostBegin(M, at(5, 0), 100, W, NULL); CHECK(p);
    bgRun(protectInBracket); usleep(50000);
    CHECK(!bgDone(), "protect returned while bracket %d was open", kind);
    p[5] = (uint8_t)(50 + kind); if (kind) memPageHostEnd(M, P); else memHostEnd(M, at(5, 0), 100);
    bgJoin(); CHECK(T.tells == t);
    STORE(0, P, 0, 1, 0); STORE(0, P, 1, 1, 0);
  }
  // another part's bracket does not hold it up
  uint8_t *q = memHostBegin(M, at(0, 3), 8, W, NULL); CHECK(q); bgRun(protectInBracket); bgJoin(); memHostEnd(M, at(0, 3), 8);
}
static void ownbracket(void) { // the caller's own bracket: the process must end, and say why
  P = twoAliases(); int fd[2]; CHECK(!pipe(fd)); fflush(NULL);
  pid_t c = fork();
  if (!c) { dup2(fd[1], 2); signal(SIGABRT, SIG_DFL); if (!memHostBegin(M, at(0, 0), 8, W, NULL)) _exit(3); protect(P, 1); _exit(0); }
  close(fd[1]); char b[1024] = {0}; size_t n = 0; ssize_t k; while (n < sizeof b - 1 && (k = read(fd[0], b + n, sizeof b - 1 - n)) > 0) n += (size_t)k;
  int st; CHECK(waitpid(c, &st, 0) == c);
  CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT && strstr(b, "holds a host bracket"), "status %x: %s", st, b);
}
static void armsBody(void) { XnTmArm a[2] = {{P, 1}, {P + 1, 1}}; xnTmGuardProtect(M, a, 2); }
static void manyarms(void) { // a wait at the second arm: the first is in force by then
  P = newPage(); CHECK(newPage() == P + 1); mapAt(0, P); mapAt(1, P + 1);
  CHECK(memHostBegin(M, at(1, 0), 8, W, NULL)); bgRun(armsBody); usleep(50000); CHECK(!bgDone());
  STORE(0, P, 0, 1, 0);
  memHostEnd(M, at(1, 0), 8); bgJoin();
  STORE(1, P + 1, 0, 1, 0); STORE(0, P, 0, 0, 0);
  mapAt(2, P); CHECK(memHostBegin(M, at(1, 0), 8, W, NULL)); bgRun(armsBody); usleep(50000);
  memHostEnd(M, at(1, 0), 8); bgJoin();
  STORE(2, P, 0, 1, 0);
}
static void reprotect(uint32_t page, uint32_t part) { protect(page, 1u << part); }
static void protectNext(uint32_t page, uint32_t part) { protect(page, 2u << part); }
static void duringhook(void) { // the part is protected again while an owner answers: that answer is void
  P = twoAliases();
  protect(P, 1); T.during = reprotect; STORE(0, P, 0, 2, 0); STORE(0, P, 0, 0, 0);
  mark(P, 1, R); protect(P, 1); Old.ret = 1; Old.during = reprotect; STORE(5, P, 0, 2, 2);
  mark(P, 1, R); protect(P, 1); Old.ret = 2; Old.during = reprotect; STORE(5, P, 0, 2, 2);
  mark(P, 1, R); Old.during = reprotect; STORE(5, P, 0, 1, 2);          // protected for the first time meanwhile
  mark(P, 15, RW); protect(P, 3); T.answer = 3; T.during = protectNext; // it gives up two parts, one was protected again
  uint32_t t = T.told[P][1]; STORE(0, P, 0, 1, 0); CHECK(T.told[P][1] == t); STORE(0, P, 1, 1, 0);
  protect(P, 3); STORE(0, P, 0, 1, 0); STORE(0, P, 1, 0, 0);            // and both when none was
}
static void both(void) {
  P = twoAliases(); mark(P, 3, R); protect(P, 6);
  STORE(0, P, 0, 0, 1); STORE(5, P, 1, 1, 1); CHECK(Old.order < T.order); STORE(0, P, 2, 1, 0); STORE(0, P, 3, 0, 0);
  CHECK(Old.page == P && Old.part == 1 && Old.access == W);
  mark(P, 1, 0); protect(P, 1); uint32_t t = T.tells, o = Old.calls; uint8_t b;
  CHECK(memHostRead(M, at(0, 0), &b, 1, NULL) && Old.calls == o + 1 && Old.access == R && T.tells == t, "a read is the old owner's business");
  STORE(0, P, 0, 1, 1);
  mark(P, 1, R); protect(P, 1); Old.ret = 0; t = T.tells;
  CHECK(!put(at(0, 0), 3) && T.tells == t, "refused: no write, so the new owner is not told");
  Old.ret = 1; STORE(0, P, 0, 1, 1);
}
static void setByte(void *arg, void *p) { *(uint8_t *)p = *(uint8_t *)arg; }
static uint32_t g_t, g_o;
#define TOLD(n) do { CHECK(T.tells - g_t == (n) && Old.calls == g_o, "told %u times", T.tells - g_t); g_t = T.tells; } while (0)
static void hostwrites(void) { // the writes that raise no fault
  P = twoAliases(); uint64_t v = 0x0102030405060708ull, a = at(0, 0); uint8_t b = 3; char buf[256] = {1}; g_t = T.tells; g_o = Old.calls;
  protect(P, 15); CHECK(memHostWrite(M, a, buf, 8, NULL)); TOLD(1u); CHECK(memHostWrite(M, a, buf, 8, NULL)); TOLD(0u);
  protect(P, 15); CHECK(memHostWrite(M, a + HP - 4, buf, 8, NULL)); TOLD(2u);
  protect(P, 15); CHECK(memTryStore64(M, a, v)); TOLD(1u);
  protect(P, 15); CHECK(memTryScalar(M, a, 1, W, setByte, &b)); TOLD(1u);
  protect(P, 15); CHECK(!memTryFill(M, a, 1, 64) && !memTryMove(M, a, a + HP, 64)); TOLD(0u);
  protect(P, 15); CHECK(memHostBegin(M, a, 3 * HP, W, NULL)); memHostEnd(M, a, 3 * HP); TOLD(3u);
  protect(P, 15); CHECK(memHostBegin(M, a, 8, RW, NULL)); memHostEnd(M, a, 8); TOLD(1u);
  protect(P, 15); CHECK(memHostBegin(M, a, 8, R, NULL)); memHostEnd(M, a, 8); TOLD(0u);
  protect(P, 15); CHECK(memPageHostBegin(M, P, HP - 4, 8)); memPageHostEnd(M, P); TOLD(2u);   // DirectStorage into physical pages
  protect(P, 15); memPageTouchWrite(M, P, 0, MEM_PAGE); TOLD(4u);
  protect(P, 15); MemPin *pin = memPinCreate(M, a, 8, W, NULL, NULL); CHECK(pin); memPinRelease(M, pin); TOLD(1u);
}
static _Atomic int g_in, g_go;
static void slowTouch(uint32_t page, uint32_t part) { (void)page; (void)part; atomic_store(&g_in, 1); while (!atomic_load(&g_go)) usleep(10); }
static void turnOff(void) { xnTmGuardOff(M); }
static void bgStore(void) { put(at(0, 0) + 7, 9); }
static void off(void) {
  P = twoAliases(); protect(P, 15); STORE(0, P, 0, 1, 0);
  xnTmGuardOff(M); CHECK(hostW(0, 1) && hostW(5, 3)); STORE(0, P, 1, 0, 0); CHECK(!Store.faults);
  XnTmArm a = {P, 1}; CHECK(memGuardProtect(M, (const uint32_t (*)[2])&a, 1) == MEM_NOT_RESERVED && hostW(0, 0));
  xnTmGuardOn(M, &T); protect(P, 1); T.during = slowTouch;
  bgRun(bgStore); while (!atomic_load(&g_in)) usleep(10);
  Bg st = g_bg; bgRun(turnOff); usleep(50000);
  CHECK(!bgDone(), "off returned while the owner was still being called");
  atomic_store(&g_go, 1); bgJoin(); CHECK(!pthread_join(st.th, NULL)); CHECK(!M->guard.busy && !M->touch_busy);
}
static void pageat(void) {
  uint32_t g = grain(at(30, 0));
  CHECK(xnTmGuardPageAt(M, at(30, 0)) == XN_TM_NO_PAGE && xnTmGuardPageAt(M, 0) == XN_TM_NO_PAGE);
  M->gpu[g] = 7 + 1; CHECK(xnTmGuardPageAt(M, at(30, 1)) == 7);
  M->gpu[g] = HOST + 3 + 1; CHECK(xnTmGuardPageAt(M, at(30, 0)) == XN_TM_NO_PAGE); M->gpu[g] = 0;
}

// The counters of xn_tm_cost.h hear of each protection call, and who made it; and no protection depends on them.
static struct { int who[4], depth; uint32_t calls[XN_COST_WHO], pages[XN_COST_WHO], armed[XN_COST_WHO], wrote[XN_COST_WHO]; } Cost;
static void costOpen(int who) { CHECK(Cost.depth < 4); Cost.who[Cost.depth++] = who; }
static void costClose(void) { CHECK(Cost.depth > 0); Cost.depth--; }
static void costCall(uint64_t va, uint64_t n, int want, uint64_t ns) {
  (void)want; (void)ns; const int who = Cost.depth ? Cost.who[Cost.depth - 1] : XN_COST_OTHER;
  CHECK((va >= at(0, 0) && va + n * HP <= at(1, 0)) || (va >= at(5, 0) && va + n * HP <= at(6, 0))); Cost.calls[who]++; Cost.pages[who] += (uint32_t)n;
}
static void costArmed(int who, uint32_t page, uint32_t parts) { CHECK(page == P); Cost.armed[who] |= parts; }
static void costWrote(int who, uint32_t page, uint32_t parts) { CHECK(page == P); Cost.wrote[who] |= parts; }
static void costIs(int line, int who, uint32_t calls, uint32_t pages) {
  CHECK(!Cost.depth && Cost.calls[who] == calls && Cost.pages[who] == pages, "line %d: %u calls, %u pages", line, Cost.calls[who], Cost.pages[who]);
}
static void counted(void) {
  static const XnTmCost cost = {costOpen, costClose, costCall, costArmed, costWrote, NULL};
  P = twoAliases(); __c11_atomic_store(&g_xn_tm_cost, &cost, __ATOMIC_RELEASE); memset(&Cost, 0, sizeof Cost);
  protect(P, 6); costIs(__LINE__, XN_COST_GUARD, 2, 4); CHECK(Cost.armed[XN_COST_GUARD] == 6);   // two pages next to each other, on two aliases
  protect(P, 6); costIs(__LINE__, XN_COST_GUARD, 2, 4);                                           // nothing changes: no call
  STORE(0, P, 1, 1, 0); costIs(__LINE__, XN_COST_GRANT, 2, 2); CHECK(Cost.wrote[XN_COST_GUARD] == 2);
  mark(P, 1, R); costIs(__LINE__, XN_COST_GRANT, 2, 2); costIs(__LINE__, XN_COST_GUARD, 2, 4);    // its own caller names it (tex_store.c)
  protect(P, 1); Old.ret = 2; STORE(5, P, 0, 1, 1); costIs(__LINE__, XN_COST_GRANT, 2, 2);        // by hand: the mark still stands
  CHECK(!hostW(0, 0) && hostW(0, 1) && !hostW(5, 2));
  __c11_atomic_store(&g_xn_tm_cost, NULL, __ATOMIC_RELEASE);
}

static const struct { const char *name; void (*f)(void); } cases[] = {
  {"basic", basic}, {"uncovered", uncovered}, {"oldmark", oldmark}, {"sibling", sibling}, {"byhand", byhand}, {"inflight", inflight}, {"markwait", markwait},
  {"reuse", reuse}, {"newalias", newalias}, {"nullhook", nullhook}, {"bracket", bracket}, {"ownbracket", ownbracket}, {"manyarms", manyarms},
  {"duringhook", duringhook}, {"both", both}, {"hostwrites", hostwrites}, {"off", off}, {"pageat", pageat}, {"counted", counted},
};
enum { NCASES = sizeof cases / sizeof cases[0] };

// planted faults: each must make its case fail
static const struct { const char *in, *name, *from, *to; } mutants[] = {
  {"mem", "basic", "gb[gn++] = a - 1;\n    }\n    i++;", "gb[gn++] = a - 1; break;\n    }\n    i++;"},                               // only one alias is protected
  {"mem", "basic", "r &= ~lacking(m, pg, (uint32_t)part);", "r &= ~m->lacks[pg * 4ull + (uint32_t)part];"},                           // no protection
  {"mem", "uncovered", "__atomic_store_n(&m->lacks[p * 4ull + k], m->lacks[p * 4ull + k] & keep, __ATOMIC_RELEASE);", "{ __atomic_store_n(&m->lacks[p * 4ull + k], m->lacks[p * 4ull + k] & keep, __ATOMIC_RELEASE); if (m->guard.took) m->guard.took[p] &= (uint8_t)~(1u << k); }"}, // an old grant opens the part
  {"mem", "sibling", "__atomic_store_n(&m->lacks[p * 4ull + k], m->lacks[p * 4ull + k] & keep, __ATOMIC_RELEASE);", "{ __atomic_store_n(&m->lacks[p * 4ull + k], m->lacks[p * 4ull + k] & keep, __ATOMIC_RELEASE); if (m->guard.took) m->guard.took[p] &= (uint8_t)~(1u << k); }"},
  {"mem", "oldmark", "__atomic_store_n(&m->lacks[pages[i] * 4ull + p], lacks, __ATOMIC_RELEASE);", "__atomic_store_n(&m->lacks[pages[i] * 4ull + p], lacks, __ATOMIC_RELEASE); if (m->guard.took && !lacks) m->guard.took[pages[i]] = 0;"},
  {"mem", "byhand", "if (o->asked) {", "if (o->asked && r.ok != 2) {"},                                                  // a store by hand is not told
  {"mem", "byhand", "guardGrant(m, p, &ans, revs);\n        if (own", "if (own"},                                              // told, never given up
  {"mem", "inflight", "&& page(m, p) ? inUse", "&& page(m, p) && !(m->lacks[p * 4ull] & MEM_W) ? inUse"},                             // no wait where W is gone already
  {"mem", "reuse", "|| !gd->took[b]) return;", "|| !gd->took[b] || !m->dirty[b]) return;"},
  {"mem", "reuse", "__atomic_store_n(&m->taken[b], 0, __ATOMIC_RELEASE); m->idle |=", "if (m->guard.took && b < HOST) m->guard.took[b] = 0; __atomic_store_n(&m->taken[b], 0, __ATOMIC_RELEASE); m->idle |="},
  {"mem", "newalias", "guardAny(m, b) || ", "0 * guardAny(m, b) || "},
  {"mem", "nullhook", ".ok = !o->hook ? 1 : o->touch", ".ok = o->touch"},
  {"mem", "bracket", "inUse(m, p, parts, 1, t0, &until, &ns) : 0;", "0 * inUse(m, p, parts, 1, t0, &until, &ns) : 0;"},
  {"guard", "ownbracket", "abort();", ""},
  {"mem", "manyarms", "(void)memRunsFlush(gb, gn, applyOut, m, MEM_RUNS_EXACT); gn = 0;\n      waitHoldFor", "gn = 0;\n      waitHoldFor"},
  {"mem", "duringhook", "m->rev[p * 4ull + k]++; // an answer", "{} // an answer"},
  {"mem", "duringhook", "m->rev[p * 4ull + k] == revs[k]) __atomic_and_fetch(&m->guard", "revs) __atomic_and_fetch(&m->guard"},
  {"mem", "both", ".ok = !o->hook ? 1 : o->touch", ".ok = !o->touch ? 1 : o->touch"},                                                // the old hook hears what is not its own
  {"mem", "both", "if (!r.ok) return r;", ""},
  {"mem", "hostwrites", "|| (guardTook(&m->guard, p, part) & access); }", "|| 0 * access; }"},                       // the paths that raise no fault
  {"mem", "hostwrites", "|| (guardTook(&m->guard, p, part) & access); }", "|| (access == MEM_W && guardTook(&m->guard, p, part)); }"},
  {"mem", "hostwrites", "      if (lacking(m, p, part) & MEM_W) {\n        uint32_t revs", "      if (m->lacks[p * 4ull + part] & MEM_W) {\n        uint32_t revs"},
  {"mem", "hostwrites", "    if (lacking(m, p, part) & MEM_W) {\n      uint32_t revs", "    if (m->lacks[p * 4ull + part] & MEM_W) {\n      uint32_t revs"},
  {"mem", "off", "while (gd->busy) {", "while (0) {"},
  {"mem", "off", "if (!gd->on && gd->took) for", "if (0) for"},
  {"guard", "pageat", "p < MEM_PHYS_PAGES ? p", "p != MEM_NONE ? p"},
  {"mem", "stress", "m->rev[p * 4ull + k]++; // an answer", "{} // an answer"},                                                       // the threads find these too
  {"mem", "stress", "&until, &ns) : 0;", "&until, &ns) * 0 : 0;"},
  {"mem", "markwait", "if (u) { waitHoldFor(m, ns); goto again; }", "if (u > 2) goto again;"},                                         // memMark, for the old owner
  {"mem", "counted", "\n  const XnTmCost *c = xnTmCost(); if (c) c->open(XN_COST_GRANT);", "\n  const XnTmCost *c = xnTmCost(); (void)c;"},
  {"mem", "counted", "if (c) c->call(MEM_LO + from * HP, count,", "if (c) c->call(MEM_LO + from * HP, 1,"},
  {"guard", "counted", "if (c) c->close();", ""},
};
enum { NMUT = sizeof mutants / sizeof mutants[0] };

static NSString *text(NSString *path) { NSString *s = [NSString stringWithContentsOfFile:path encoding:NSUTF8StringEncoding error:nil]; if (!s) { fprintf(stderr, "cannot read %s\n", path.UTF8String); exit(2); } return s; }
static int negOne(int i, const char *dir, const char *compile) {
  NSString *src = text(!strcmp(mutants[i].in, "mem") ? @"src/mem/mem.m" : @"src/mem/xn_tm_guard.c"), *from = @(mutants[i].from);
  if ([src componentsSeparatedByString:from].count != 2) { printf("NOT PLANTED  %2d %s: the text must be in the source once: %s\n", i, mutants[i].name, mutants[i].from); return 1; }
  NSString *base = [NSString stringWithFormat:@"%s/guard_mut%d", dir, i], *file = [base stringByAppendingString:!strcmp(mutants[i].in, "mem") ? @".m" : @".c"], *log = [base stringByAppendingString:@".log"];
  [[src stringByReplacingOccurrencesOfString:from withString:@(mutants[i].to)] writeToFile:file atomically:NO encoding:NSUTF8StringEncoding error:nil];
  NSString *cc = [NSString stringWithFormat:@"%s -D%s='\"%@\"' -o %@ >%@ 2>&1", compile, !strcmp(mutants[i].in, "mem") ? "MEM_SRC" : "GUARD_SRC", file, base, log];
  if (system(cc.UTF8String)) { printf("DID NOT BUILD %d %s, see %s\n", i, mutants[i].name, log.UTF8String); return 1; }
  int st = system([NSString stringWithFormat:@"%@ %s >%@ 2>&1", base, mutants[i].name, log].UTF8String);
  NSString *said = text(log), *want = [NSString stringWithFormat:@"FAIL %s", mutants[i].name]; NSRange at_ = [said rangeOfString:want];
  int caught = WIFEXITED(st) && WEXITSTATUS(st) == 1 && at_.location != NSNotFound;
  printf("%s %2d %s\n", caught ? "caught" : "MISSED", i, caught ? [[said substringFromIndex:at_.location + 5] componentsSeparatedByString:@"\n"][0].UTF8String : mutants[i].name);
  return !caught;
}
static int neg(const char *dir, const char *compile) { // four at a time
  pid_t kid[4]; int bad = 0; fflush(NULL);
  for (int k = 0; k < 4; k++) if (!(kid[k] = fork())) { @autoreleasepool { int b = 0; for (int i = k; i < NMUT; i += 4) b += negOne(i, dir, compile); fflush(NULL); _exit(b != 0); } }
  for (int k = 0; k < 4; k++) { int st; waitpid(kid[k], &st, 0); bad |= st != 0; }
  printf("test_xn_tm_guard --neg: %s\n", bad ? "FAILED" : "every planted fault was caught"); return bad;
}

// threads. Every owner keeps what it read of a part when it protected it. As long as nobody told it of a write since, the bytes
// must still be those: it reads them again first and looks at its version after.
enum { SLOTS_ = 8, WRITERS = 4, SPAGES = 6 };                            // each writer has its own byte in every part
static _Atomic int g_stop; static _Atomic uint64_t n_new, n_old, n_put, n_hit, n_fresh;
static uint64_t old_ver[PAGES][4]; static os_unfair_lock old_state = OS_UNFAIR_LOCK_INIT, turn = OS_UNFAIR_LOCK_INIT;
static uint32_t rnd(uint64_t *s) { *s ^= *s << 13; *s ^= *s >> 7; *s ^= *s << 17; return (uint32_t)(*s >> 32); }
static void grab(uint32_t page, uint32_t part, uint8_t out[SLOTS_]) { for (int i = 0; i < SLOTS_; i++) out[i] = peek(bytesOf(page) + part * HP + i * 64); }
static _Atomic uint32_t hook_seed;
static int stressTouch(void *ctx, uint32_t page, uint32_t part, uint32_t access) {
  (void)ctx; (void)access; uint32_t how = atomic_fetch_add(&hook_seed, 1) * 2654435761u >> 29;
  int hand = 0; memLastTouchRange(NULL, &hand);
  os_unfair_lock_lock(&old_state); for (uint32_t k = 0; k < 4; k++) if (k == part || how == 1) old_ver[page][k]++; os_unfair_lock_unlock(&old_state);
  return how == 1 ? 0x1F : how == 2 && hand ? 2 : 1;
}
static int hookHas(uint32_t page, uint32_t part) { lock(M); int h = M->lacks[page * 4 + part] & W; unlock(M); return h; }
static uint64_t verOf(int new_, uint32_t page, uint32_t part) { os_unfair_lock *l = new_ ? &T.state : &old_state; os_unfair_lock_lock(l); uint64_t v = new_ ? T.ver[page][part] : old_ver[page][part]; os_unfair_lock_unlock(l); return v; }
static void *ownerThread(void *a) {
  int new_ = (int)(intptr_t)a; uint64_t s = 77 + (uint64_t)new_;
  while (!atomic_load(&g_stop)) {
    XnTmArm arm[3]; uint64_t v[3][4]; uint8_t was[3][4][SLOTS_], now[SLOTS_]; uint32_t n = new_ ? 1 + rnd(&s) % 3 : 1, first = 1 + rnd(&s) % SPAGES;
    if (new_) os_unfair_lock_lock(&turn);
    for (uint32_t i = 0; i < n; i++) { arm[i] = (XnTmArm){1 + (first + i) % SPAGES, 1 + rnd(&s) % 15}; for (uint32_t k = 0; k < 4; k++) v[i][k] = verOf(new_, arm[i].page, k); }
    if (new_) xnTmGuardProtect(M, arm, n);
    else { MemErr e = memMark(M, &arm[0].page, 1, arm[0].parts, rnd(&s) % 4 ? R : RW); if (e == MEM_PAGES) continue; CHECK(e == MEM_OK); }   // the page may be free
    if (new_) os_unfair_lock_unlock(&turn);
    for (uint32_t i = 0; i < n; i++) for (uint32_t k = 0; k < 4; k++) if (arm[i].parts >> k & 1) grab(arm[i].page, k, was[i][k]);
    for (int again = 0; again < 3; again++) {
      if (again) usleep(rnd(&s) % 60);
      for (uint32_t i = 0; i < n; i++) for (uint32_t k = 0; k < 4; k++) if (arm[i].parts >> k & 1) {
        if (!new_ && (arm[i].page == SPAGES || !hookHas(arm[i].page, k))) continue;   // it gave the part up, or the page comes and goes
        grab(arm[i].page, k, now); __asm__ volatile("dmb ish" ::: "memory");
        if (verOf(new_, arm[i].page, k) != v[i][k]) continue;
        CHECK(!memcmp(now, was[i][k], SLOTS_), "the %s owner missed a write to page %u part %u", new_ ? "new" : "old", arm[i].page, k);
        atomic_fetch_add(new_ ? &n_new : &n_old, 1);
      }
    }
  }
  return NULL;
}
static void *writerThread(void *a) {
  uint32_t me_ = (uint32_t)(uintptr_t)a; uint64_t s = 1000 + me_; uint8_t v = 0;
  while (!atomic_load(&g_stop)) {
    uint32_t page = 1 + rnd(&s) % (SPAGES - 1), part = rnd(&s) % 4, g = page + 8 * (rnd(&s) % 3); uint64_t va = at(g, part) + me_ * 64; ++v;  // the third alias comes and goes
    switch (rnd(&s) % 8) {
      case 0: memHostWrite(M, va, &v, 1, NULL); break;
      case 1: { uint8_t *p = memHostBegin(M, va, 1, W, NULL); if (p) { *p = v; memHostEnd(M, va, 1); } break; }
      case 2: { uint8_t *p = memPageHostBegin(M, page, part * HP + me_ * 64, 1); if (p) { *p = v; memPageHostEnd(M, page); } break; }
      default: put(va, v); if (Store.faults) atomic_fetch_add(&n_hit, 1);
    }
    atomic_fetch_add(&n_put, 1);
    if (rnd(&s) % 4 == 0) usleep(rnd(&s) % 30);
  }
  return NULL;
}
static void *mapperThread(void *a) { // the third alias of every page, and page SPAGES is freed and used again
  (void)a; uint64_t s = 5; uint8_t v = 0;
  while (!atomic_load(&g_stop)) {
    uint32_t p = 1 + rnd(&s) % (SPAGES - 1); mapAt(p + 16, MEM_NONE); usleep(20); mapAt(p + 16, p);
    mapAt(40, SPAGES); for (uint32_t k = 0; k < 4; k++) put(at(40, k), ++v);
    mapAt(40, MEM_NONE); CHECK(memFree(M, SPAGES, 1) == MEM_OK); usleep(20); CHECK(newPage() == SPAGES); atomic_fetch_add(&n_fresh, 1);
  }
  return NULL;
}
static void stress(int seconds) {
  g_case = "stress"; g_stress = 1; alarm(seconds + 40u);
  for (uint32_t p = 1; p <= SPAGES; p++) { CHECK(newPage() == p); if (p < SPAGES) { mapAt(p, p); mapAt(p + 8, p); mapAt(p + 16, p); } }
  memSetTouch(M, stressTouch, NULL);
  pthread_t th[WRITERS + 4]; int n = 0;
  for (intptr_t i = 0; i < 2; i++) CHECK(!pthread_create(&th[n++], NULL, ownerThread, (void *)1));
  CHECK(!pthread_create(&th[n++], NULL, ownerThread, (void *)0)); CHECK(!pthread_create(&th[n++], NULL, mapperThread, NULL));
  for (uintptr_t i = 0; i < WRITERS; i++) CHECK(!pthread_create(&th[n++], NULL, writerThread, (void *)i));
  sleep((unsigned)seconds); atomic_store(&g_stop, 1); for (int i = 0; i < n; i++) CHECK(!pthread_join(th[i], NULL));
  CHECK(n_new > 1000 && n_old > 100 && n_hit > 1000 && n_fresh > 100 && T.wrote_calls, "too little happened");
  CHECK(!M->guard.busy && !M->touch_busy && !M->brackets && !M->askers && !M->hands);
  printf("test_xn_tm_guard --stress: %llu writes, %llu store faults, %llu + %llu parts found unchanged by the new + old owner, %llu page reuses (%u reported)\n",
         n_put, n_hit, n_new, n_old, n_fresh, T.wrote_calls);
}
static void tooLong(int s) { (void)s; static const char a[] = "FAIL ", b[] = ": stuck\n"; write(2, a, sizeof a - 1); write(2, g_case, strlen(g_case)); write(2, b, sizeof b - 1); _exit(1); }
int main(int argc, char **argv) {
  if (argc == 4 && !strcmp(argv[1], "--neg")) return neg(argv[2], argv[3]);
  signal(SIGALRM, tooLong); alarm(20);
  if (argc == 3 && !strcmp(argv[1], "--stress")) { setUp(); stress(atoi(argv[2])); return 0; }
  if (argc == 2 && !strcmp(argv[1], "stress")) { setUp(); stress(3); return 0; }
  int ran = 0;
  for (int i = 0; i < NCASES; i++) {
    if (argc == 2 && strcmp(argv[1], cases[i].name)) continue;
    ran++; if (argc == 2) { g_case = cases[i].name; setUp(); cases[i].f(); CHECK(!M->guard.busy && !M->touch_busy && !M->brackets && !M->askers); continue; }
    fflush(NULL); pid_t c = fork(); int st;                             // each case starts from nothing
    if (!c) { alarm(20); g_case = cases[i].name; setUp(); cases[i].f(); CHECK(!M->guard.busy && !M->touch_busy && !M->brackets && !M->askers); _exit(0); }
    CHECK(waitpid(c, &st, 0) == c); if (st) { fprintf(stderr, "FAIL %s: status %x\n", cases[i].name, st); return 1; }
  }
  if (!ran) { fprintf(stderr, "no case %s\n", argv[1]); return 2; }
  printf("test_xn_tm_guard: %d cases passed\n", ran); return 0;
}
