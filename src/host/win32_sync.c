// Win32 synchronization, threads, TLS. The state of SRW locks and critical sections is in the title's own words, changed under a host lock
// chosen by address; waiters of condition variables are host-side. Waitable objects share one lock and one condition.
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include "host_int.h"
struct HostWaiter { HostWaiter *next; uint64_t va; bool signaled; XnWtWaker wk; };
enum { INFINITE = -1, WAIT_TIMEOUT_ = 258 };
static unsigned shard(uint64_t va) { return (unsigned)((va >> 3) * 0x9e3779b97f4a7c15ull >> 58) % HOST_SHARDS; }
#define LOCK(c, va) pthread_mutex_lock(&(c)->rt->shard[shard(va)].mu)
#define UNLOCK(c, va) pthread_mutex_unlock(&(c)->rt->shard[shard(va)].mu)
#define WAIT(c, va) pthread_cond_wait(&(c)->rt->shard[shard(va)].cv, &(c)->rt->shard[shard(va)].mu)
#define WAKE(c, va) pthread_cond_broadcast(&(c)->rt->shard[shard(va)].cv)
// xn_waketrace.h: a lock's waiters leave a count, and whoever frees the lock stamps the shard only when there are some.
#define WAIT_LOCK(c, kind, va, wt) do { if (!(wt)) (wt) = xnWtBegin(kind, va); (c)->rt->shard[shard(va)].nwait++; WAIT(c, va); (c)->rt->shard[shard(va)].nwait--; } while (0)
static void freed(HostCall *c, uint32_t kind, uint64_t va) { // shard lock held
  __typeof__(c->rt->shard[0]) *s = &c->rt->shard[shard(va)];
  if (s->nwait && xnWtOn()) { s->wk_va = va; xnWtSignal(kind, va, &s->wk); }
}
static void waited(HostCall *c, uint64_t wt, uint32_t kind, uint64_t va) { // shard lock held; wt 0: it did not block
  if (wt) xnWtEnd(wt, kind, va, c->rt->shard[shard(va)].wk_va == va ? &c->rt->shard[shard(va)].wk : NULL, false);
}
static struct timespec deadline(uint32_t ms) { struct timespec t; clock_gettime(CLOCK_REALTIME, &t); t.tv_sec += ms / 1000; t.tv_nsec += (long)(ms % 1000) * 1000000; if (t.tv_nsec >= 1000000000) t.tv_sec++, t.tv_nsec -= 1000000000; return t; }

// SRW: bit 0 exclusive, bits 4.. shared owners
static bool srwTake(HostCall *c, uint64_t va, bool shared, bool try_) {
  bool got = false; uint64_t wt = 0; LOCK(c, va);
  for (;;) {
    uint64_t w = g64(c, va);
    if (!ok(c)) break;
    if (shared ? !(w & 1) : !w) { p64(c, va, shared ? w + 16 : 1); got = ok(c); break; }
    if (try_) break;
    WAIT_LOCK(c, XN_WT_SRW, va, wt);
  }
  waited(c, wt, XN_WT_SRW, va); UNLOCK(c, va); return got;
}
static void srwDrop(HostCall *c, uint64_t va, bool shared) {
  LOCK(c, va);
  uint64_t w = g64(c, va); const bool good = shared ? w >= 16 && !(w & 1) : w == 1;
  if (ok(c) && good) { p64(c, va, shared ? w - 16 : 0); if (!shared || w == 16) freed(c, XN_WT_SRW, va); WAKE(c, va); }
  UNLOCK(c, va);
  if (ok(c) && !good) hostTrap(c, "SRW lock 0x%llx is not held that way", (unsigned long long)va);
}
static void srwInit(HostCall *c) { p64(c, hostArg(c, 0), 0); }
static void srwAX(HostCall *c) { srwTake(c, hostArg(c, 0), false, false); }
static void srwAS(HostCall *c) { srwTake(c, hostArg(c, 0), true, false); }
static void srwTX(HostCall *c) { ret32(c, srwTake(c, hostArg(c, 0), false, true)); }
static void srwTS(HostCall *c) { ret32(c, srwTake(c, hostArg(c, 0), true, true)); }
static void srwRX(HostCall *c) { srwDrop(c, hostArg(c, 0), false); }
static void srwRS(HostCall *c) { srwDrop(c, hostArg(c, 0), true); }

// CRITICAL_SECTION, 40 bytes: LockCount 8, RecursionCount 12, OwningThread 16, LockSemaphore 24, SpinCount 32
enum { CS_LOCK = 8, CS_REC = 12, CS_OWNER = 16, CS_SPIN = 32 };
static void csInitAt(HostCall *c, uint64_t va, uint64_t spin) { uint8_t z[40] = {0}; int32_t m = -1; memcpy(z + CS_LOCK, &m, 4); memcpy(z + CS_SPIN, &spin, 8); gwrite(c, va, z, 40); }
static bool csTake(HostCall *c, uint64_t va, bool try_) {
  bool got = false; uint64_t wt = 0; LOCK(c, va);
  for (;;) {
    uint64_t o = g64(c, va + CS_OWNER);
    if (!ok(c)) break;
    if (!o || o == c->t->tid) { uint32_t rec = o ? g32(c, va + CS_REC) : 0; p64(c, va + CS_OWNER, c->t->tid); p32(c, va + CS_REC, rec + 1); p32(c, va + CS_LOCK, rec); got = ok(c); break; }
    if (try_) break;
    WAIT_LOCK(c, XN_WT_CS, va, wt);
  }
  waited(c, wt, XN_WT_CS, va); UNLOCK(c, va); return got;
}
static void csDrop(HostCall *c, uint64_t va) {
  LOCK(c, va);
  const bool mine = g64(c, va + CS_OWNER) == c->t->tid;
  if (ok(c) && mine) {
    uint32_t r = g32(c, va + CS_REC) - 1; p32(c, va + CS_REC, r); p32(c, va + CS_LOCK, r - 1);
    if (!r) { p64(c, va + CS_OWNER, 0); freed(c, XN_WT_CS, va); WAKE(c, va); }
  }
  UNLOCK(c, va);
  if (ok(c) && !mine) hostTrap(c, "critical section 0x%llx is not owned by this thread", (unsigned long long)va);
}
static void csInit(HostCall *c) { csInitAt(c, hostArg(c, 0), 0); }
static void csInitSpin(HostCall *c) { csInitAt(c, hostArg(c, 0), argU(c, 1)); ret32(c, 1); }
static void csDelete(HostCall *c) { gfill(c, hostArg(c, 0), 0, 40); }
static void csEnter(HostCall *c) { csTake(c, hostArg(c, 0), false); }
static void csTry(HostCall *c) { ret32(c, csTake(c, hostArg(c, 0), true)); }
static void csLeave(HostCall *c) { csDrop(c, hostArg(c, 0)); }

// Condition variables
static bool cvWait(HostCall *c, uint64_t cv, uint32_t ms, void (*drop)(HostCall *, uint64_t), void (*take)(HostCall *, uint64_t), uint64_t lock) {
  HostWaiter w = {.va = cv}; unsigned s = shard(cv); struct timespec t = deadline(ms); uint64_t wt = 0;
  pthread_mutex_lock(&c->rt->shard[s].mu);
  HostWaiter **l = &c->rt->shard[s].head; while (*l) l = &(*l)->next; // in order of arrival
  *l = &w;
  pthread_mutex_unlock(&c->rt->shard[s].mu);
  drop(c, lock); // after enqueuing: a wake between here and the wait is not lost
  pthread_mutex_lock(&c->rt->shard[s].mu);
  while (ok(c) && !w.signaled) {
    if (!wt) wt = xnWtBegin(XN_WT_CV, cv);
    if (ms == (uint32_t)INFINITE) pthread_cond_wait(&c->rt->shard[s].cv, &c->rt->shard[s].mu);
    else if (pthread_cond_timedwait(&c->rt->shard[s].cv, &c->rt->shard[s].mu, &t) == ETIMEDOUT) break;
  }
  for (l = &c->rt->shard[s].head; *l && *l != &w;) l = &(*l)->next;
  if (*l) *l = w.next;
  xnWtEnd(wt, XN_WT_CV, cv, &w.wk, !w.signaled);
  pthread_mutex_unlock(&c->rt->shard[s].mu);
  if (ok(c)) take(c, lock);
  return w.signaled;
}
static void cvWake(HostCall *c, uint64_t cv, bool all) {
  unsigned s = shard(cv); pthread_mutex_lock(&c->rt->shard[s].mu);
  for (HostWaiter *w = c->rt->shard[s].head; w; w = w->next) if (w->va == cv && !w->signaled) { w->signaled = true; if (xnWtOn()) xnWtSignal(XN_WT_CV, cv, &w->wk); if (!all) break; }
  pthread_cond_broadcast(&c->rt->shard[s].cv); pthread_mutex_unlock(&c->rt->shard[s].mu);
}
static void dropX(HostCall *c, uint64_t v) { srwDrop(c, v, false); } static void takeX(HostCall *c, uint64_t v) { srwTake(c, v, false, false); }
static void dropS(HostCall *c, uint64_t v) { srwDrop(c, v, true); } static void takeS(HostCall *c, uint64_t v) { srwTake(c, v, true, false); }
static void takeCs(HostCall *c, uint64_t v) { csTake(c, v, false); }
static void cvInit(HostCall *c) { p64(c, hostArg(c, 0), 0); }
static void cvRet(HostCall *c, bool got) { if (!got) setWinErr(c, 1460); ret32(c, got); }
static void cvCs(HostCall *c) { cvRet(c, cvWait(c, hostArg(c, 0), argU(c, 2), csDrop, takeCs, hostArg(c, 1))); }
static void cvSrw(HostCall *c) { bool sh = argU(c, 3) & 1; cvRet(c, cvWait(c, hostArg(c, 0), argU(c, 2), sh ? dropS : dropX, sh ? takeS : takeX, hostArg(c, 1))); }
static void cvOne(HostCall *c) { cvWake(c, hostArg(c, 0), false); }
static void cvAll(HostCall *c) { cvWake(c, hostArg(c, 0), true); }

// MSVCP140 _Mtx (80 bytes: type 0, owner 72, count 76) and _Cnd (72 bytes)
enum { MTX_OWNER = 72, MTX_COUNT = 76, MTX_RECURSIVE = 0x100 };
_Static_assert(MTX_COUNT + 4 == 80, "_Mtx_t is 80 bytes");
static int mtxTake(HostCall *c, uint64_t v, bool try_) { // thrd_success 0, thrd_busy 3
  int out = 3; uint64_t wt = 0; LOCK(c, v);
  for (;;) {
    uint32_t o = g32(c, v + MTX_OWNER), n = g32(c, v + MTX_COUNT);
    if (!ok(c)) break;
    if (!n) { p32(c, v + MTX_OWNER, c->t->tid); p32(c, v + MTX_COUNT, 1); out = 0; break; }
    if (o == c->t->tid) { if (g32(c, v) & MTX_RECURSIVE) { p32(c, v + MTX_COUNT, n + 1); out = 0; } break; } // again by its owner: busy
    if (try_) break;
    WAIT_LOCK(c, XN_WT_MTX, v, wt);
  }
  waited(c, wt, XN_WT_MTX, v); UNLOCK(c, v); return out;
}
static void mtxDrop(HostCall *c, uint64_t v) {
  LOCK(c, v);
  uint32_t n = g32(c, v + MTX_COUNT); const bool mine = n && g32(c, v + MTX_OWNER) == c->t->tid;
  if (ok(c) && mine) { p32(c, v + MTX_COUNT, n - 1); if (n == 1) { p32(c, v + MTX_OWNER, 0); freed(c, XN_WT_MTX, v); WAKE(c, v); } }
  UNLOCK(c, v);
  if (ok(c) && !mine) hostTrap(c, "mutex 0x%llx is not owned by this thread", (unsigned long long)v);
}
static void mtxTake0(HostCall *c, uint64_t v) { mtxTake(c, v, false); }
static void mtxInit(HostCall *c) { uint64_t v = hostArg(c, 0); uint32_t type = argU(c, 1); if (gfill(c, v, 0, 80)) p32(c, v, type); }
static void mtxDestroy(HostCall *c) { if (g32(c, hostArg(c, 0) + MTX_COUNT)) hostTrap(c, "a locked mutex is destroyed"); }
static void mtxLock(HostCall *c) { ret32(c, (uint32_t)mtxTake(c, hostArg(c, 0), false)); }
static void mtxTry(HostCall *c) { ret32(c, (uint32_t)mtxTake(c, hostArg(c, 0), true)); }
static void mtxUnlock(HostCall *c) { mtxDrop(c, hostArg(c, 0)); ret32(c, 0); }
static void cndInit(HostCall *c) { gfill(c, hostArg(c, 0), 0, 72); }
static void cndDestroy(HostCall *c) { gfill(c, hostArg(c, 0), 0, 72); }
static void cndWait(HostCall *c) { cvWait(c, hostArg(c, 0), (uint32_t)INFINITE, mtxDrop, mtxTake0, hostArg(c, 1)); ret32(c, 0); }
static void cndSignal(HostCall *c) { cvWake(c, hostArg(c, 0), false); ret32(c, 0); }
static void cndAll(HostCall *c) { cvWake(c, hostArg(c, 0), true); ret32(c, 0); }

// SLIST_HEADER, 16 bytes: Depth:16 Sequence:48; Reserved:4 NextEntry:60. The title only touches it through these.
static void slInit(HostCall *c) { uint64_t z[2] = {0, 0}, v = hostArg(c, 0); if (v & 15) { hostTrap(c, "unaligned list header"); return; } gwrite(c, v, z, 16); }
static void slPush(HostCall *c) {
  uint64_t v = hostArg(c, 0), e = hostArg(c, 1), h[2] = {0, 0}; if ((v | e) & 15) { hostTrap(c, "unaligned list entry"); return; }
  LOCK(c, v); gread(c, v, h, 16); uint64_t first = h[1] & ~15ull; p64(c, e, first); h[0] = ((h[0] >> 16) + 1) << 16 | ((h[0] + 1) & 0xffff); h[1] = e; gwrite(c, v, h, 16); UNLOCK(c, v); ret(c, first);
}
static void slPop(HostCall *c) {
  uint64_t v = hostArg(c, 0), h[2] = {0, 0}, e; LOCK(c, v); gread(c, v, h, 16); e = h[1] & ~15ull;
  if (e) { h[1] = g64(c, e); h[0] = ((h[0] >> 16) + 1) << 16 | ((h[0] - 1) & 0xffff); gwrite(c, v, h, 16); } UNLOCK(c, v); ret(c, e);
}
static void slFlush(HostCall *c) { uint64_t v = hostArg(c, 0), h[2] = {0, 0}, e; LOCK(c, v); gread(c, v, h, 16); e = h[1] & ~15ull; h[0] = ((h[0] >> 16) + 1) << 16; h[1] = 0; gwrite(c, v, h, 16); UNLOCK(c, v); ret(c, e); }

// Waitable objects. A handle is 4 * (index + 1).
HostObj *hostObjNew(HostRt *rt, int kind) { HostObj *o = calloc(1, sizeof *o); o->kind = kind; o->rt = rt; o->refs = 1; o->fd = -1; return o; }
void hostObjPut(HostObj *o) { if (atomic_fetch_sub(&o->refs, 1) == 1) { if (o->fd >= 0) close(o->fd); free(o); } }
uint64_t hostObjAdd(HostRt *rt, HostObj *o) {
  uint64_t h = 0; pthread_mutex_lock(&rt->wait_mu);
  uint32_t i = 0; while (i < rt->nobj && rt->obj[i]) i++;
  if (i < HOST_HANDLES) { if (i == rt->nobj) rt->nobj++; rt->obj[i] = o; h = 4ull * (i + 1); }
  pthread_mutex_unlock(&rt->wait_mu);
  return h;
}
static HostObj *at(HostRt *rt, uint64_t h) { return h && h % 4 == 0 && h / 4 <= rt->nobj ? rt->obj[h / 4 - 1] : NULL; } // wait_mu held
HostObj *hostObj(HostCall *c, uint64_t h, int kind) { // with a reference; NULL: the last error is set
  pthread_mutex_lock(&c->rt->wait_mu);
  HostObj *o = at(c->rt, h);
  if (o && (!kind || o->kind == kind)) atomic_fetch_add(&o->refs, 1); else o = NULL;
  pthread_mutex_unlock(&c->rt->wait_mu);
  if (!o) setWinErr(c, 6);
  return o;
}
bool hostObjClose(HostRt *rt, uint64_t h) {
  pthread_mutex_lock(&rt->wait_mu);
  HostObj *o = at(rt, h); if (o) rt->obj[h / 4 - 1] = NULL;
  pthread_mutex_unlock(&rt->wait_mu);
  if (o) hostObjPut(o);
  return o;
}
static bool ready(const HostCall *c, const HostObj *o) {
  switch (o->kind) {
    case OBJ_EVENT: case OBJ_THREAD: return o->signaled;
    case OBJ_SEM: return o->count > 0;
    case OBJ_MUTEX: return !o->owner || o->owner == c->t->tid;
  }
  return false;
}
static bool consume(HostCall *c, HostObj *o) { // true: the mutex was abandoned
  if (o->kind == OBJ_EVENT && !o->manual) o->signaled = 0;
  if (o->kind == OBJ_SEM) o->count--;
  if (o->kind == OBJ_MUTEX) { bool a = o->max; o->owner = c->t->tid; o->rec++; o->max = 0; return a; }
  return false;
}
static void waitFor(HostCall *c, uint32_t n, const uint64_t *h, bool all, uint32_t ms) {
  HostObj *o[64]; HostRt *rt = c->rt; struct timespec t = deadline(ms); uint32_t got = 0, out = WAIT_TIMEOUT_;
  for (; got < n; got++) {
    if (h[got] >= ~1ull) { hostTrap(c, "waits for a pseudo handle"); break; }
    if (!(o[got] = hostObj(c, h[got], 0))) break;
    if (o[got]->kind == OBJ_FILE || o[got]->kind == OBJ_ALG) { hostObjPut(o[got]); setWinErr(c, 6); break; }
  }
  if (got < n) { while (got) hostObjPut(o[--got]); ret32(c, 0xffffffffu); return; }
  pthread_mutex_lock(&rt->wait_mu);
  for (int late = 0;;) {
    uint32_t i, k = 0, first = n;
    for (i = 0; i < n; i++) if (ready(c, o[i])) { k++; if (first == n) first = i; }
    if (all ? k == n : k) {
      out = all ? 0 : first;
      for (i = 0; i < n; i++) if (all || i == first) if (consume(c, o[i])) out = 0x80 + (all ? 0 : i);
      break;
    }
    if (late || !ms) break;
    if (ms == (uint32_t)INFINITE) pthread_cond_wait(&rt->wait_cv, &rt->wait_mu);
    else late = pthread_cond_timedwait(&rt->wait_cv, &rt->wait_mu, &t) == ETIMEDOUT;
  }
  pthread_mutex_unlock(&rt->wait_mu);
  while (got) hostObjPut(o[--got]);
  ret32(c, out);
}
static void waitOne(HostCall *c) { uint64_t h = hostArg(c, 0); waitFor(c, 1, &h, true, argU(c, 1)); }
static void waitMany(HostCall *c) {
  uint64_t h[64]; uint32_t n = argU(c, 0);
  if (!n || n > 64) { setWinErr(c, 87); ret32(c, 0xffffffffu); return; }
  if (gread(c, hostArg(c, 1), h, 8ull * n)) waitFor(c, n, h, argU(c, 2) != 0, argU(c, 3));
}
static void give(HostCall *c, HostObj *o, uint64_t name) {
  if (name) { free(o); hostTrap(c, "named kernel objects"); return; }
  uint64_t h = hostObjAdd(c->rt, o); if (!h) { free(o); setWinErr(c, 4); } else setWinErr(c, 0);
  ret(c, h);
}
static void eventNew(HostCall *c) { HostObj *o = hostObjNew(c->rt, OBJ_EVENT); o->manual = argU(c, 1) != 0; o->signaled = argU(c, 2) != 0; give(c, o, hostArg(c, 3)); }
static void semNew(HostCall *c) { int n = argI(c, 1), m = argI(c, 2); if (n < 0 || m <= 0 || n > m) { setWinErr(c, 87); ret(c, 0); return; } HostObj *o = hostObjNew(c->rt, OBJ_SEM); o->count = n; o->max = m; give(c, o, hostArg(c, 3)); }
static void mutexNew(HostCall *c) { HostObj *o = hostObjNew(c->rt, OBJ_MUTEX); if (argU(c, 1)) o->owner = c->t->tid, o->rec = 1; give(c, o, hostArg(c, 2)); }
static void set(HostCall *c, int to) {
  HostObj *o = hostObj(c, hostArg(c, 0), OBJ_EVENT); ret32(c, o != NULL); if (!o) return;
  pthread_mutex_lock(&c->rt->wait_mu); o->signaled = to; if (to) pthread_cond_broadcast(&c->rt->wait_cv); pthread_mutex_unlock(&c->rt->wait_mu); hostObjPut(o);
}
static void eventSet(HostCall *c) { set(c, 1); }
static void eventReset(HostCall *c) { set(c, 0); }
static void semRelease(HostCall *c) {
  HostObj *o = hostObj(c, hostArg(c, 0), OBJ_SEM); int by = argI(c, 1), old; uint64_t out = hostArg(c, 2); if (!o) { ret32(c, 0); return; }
  pthread_mutex_lock(&c->rt->wait_mu); old = o->count;
  const uint32_t err = by <= 0 ? 87 : by > o->max - old ? 298 : 0;
  if (!err) { o->count += by; pthread_cond_broadcast(&c->rt->wait_cv); }
  pthread_mutex_unlock(&c->rt->wait_mu); hostObjPut(o);
  if (err) { setWinErr(c, err); ret32(c, 0); return; }
  if (out) p32(c, out, (uint32_t)old);
  ret32(c, 1);
}
static void mutexRelease(HostCall *c) {
  HostObj *o = hostObj(c, hostArg(c, 0), OBJ_MUTEX); if (!o) { ret32(c, 0); return; }
  pthread_mutex_lock(&c->rt->wait_mu); const bool mine = o->owner == c->t->tid;
  if (mine && !--o->rec) { o->owner = 0; pthread_cond_broadcast(&c->rt->wait_cv); }
  pthread_mutex_unlock(&c->rt->wait_mu); hostObjPut(o);
  if (!mine) setWinErr(c, 288);
  ret32(c, mine);
}
static void closeHandle(HostCall *c) { uint64_t h = hostArg(c, 0); bool good = h >= ~1ull || hostObjClose(c->rt, h); if (!good) setWinErr(c, 6); ret32(c, good); }
static void sleepMs(HostCall *c) {
  uint32_t ms = argU(c, 0);
  const bool poll = ms <= 1 && xnWtOn() && xnWtPoll(c->r->gpr, ms);   // wake trace: the title watching a fence
  if (!ms) { struct timespec t = {0, 20000}; nanosleep(&t, NULL); if (poll) xnWtPolled(); }
  else if (poll) { struct timespec t = {0, 1000000}; while (nanosleep(&t, &t) && errno == EINTR) {} xnWtPolled(); }
  else if (ms == (uint32_t)INFINITE) for (;;) pause();
  else { XN_WT_SCOPE(XN_WT_SLEEP, ms, NULL); struct timespec t = {ms / 1000, (long)(ms % 1000) * 1000000}; while (nanosleep(&t, &t) && errno == EINTR) {} }
}

// Threads
static void *threadMain(void *p) {
  pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
  HostObj *o = p; HostRt *rt = o->rt; HostThread *t = hostSelf(rt); uint64_t code = 1;
  t->tid = o->tid;
  pthread_mutex_lock(&rt->wait_mu); while (o->suspended) pthread_cond_wait(&rt->wait_cv, &rt->wait_mu); pthread_mutex_unlock(&rt->wait_mu);
  const HostCpuOps *u = &rt->o.cpu;
  if (u->thread_enter && u->thread_enter(u->ctx, rt, t->tid)) fprintf(stderr, "host_rt: thread %u: no title thread state\n", t->tid);
  else {
    if (u->call(u->ctx, rt, o->start, &o->arg, 1, &code)) fprintf(stderr, "host_rt: thread %u: the title code stopped\n", t->tid);
    if (t->thread_exit_cb) { uint64_t r, a[3] = {0, 3, 0}; u->call(u->ctx, rt, t->thread_exit_cb, a, 3, &r); }
    if (u->thread_exit) u->thread_exit(u->ctx, rt, t->tid);
  }
  hostThreadDetach(rt); // the title block is given back before anyone can see the thread as ended
  pthread_mutex_lock(&rt->wait_mu);
  for (uint32_t i = 0; i < rt->nobj; i++) { HostObj *m = rt->obj[i]; if (m && m->kind == OBJ_MUTEX && m->owner == o->tid) m->owner = 0, m->rec = 0, m->max = 1; }
  o->code = (uint32_t)code; o->signaled = 1; pthread_cond_broadcast(&rt->wait_cv);
  pthread_mutex_unlock(&rt->wait_mu);
  hostObjPut(o);
  return NULL;
}
static void threadNew(HostCall *c) {
  uint64_t start = hostArg(c, 2), out; uint32_t flags = argU(c, 4); out = hostArg(c, 5);
  if (!ok(c)) return;
  if (!c->rt->o.cpu.call) { hostTrap(c, "HostCpuOps.call is not set"); return; }
  if (flags & ~0x10004u) { hostTrap(c, "thread flags 0x%x", flags); return; }
  HostObj *o = hostObjNew(c->rt, OBJ_THREAD);
  o->start = start; o->arg = hostArg(c, 3); o->tid = 4 * (atomic_fetch_add(&c->rt->next_tid, 1) + 1); o->suspended = flags & 4 ? 1 : 0; o->refs = 2;
  uint64_t h = hostObjAdd(c->rt, o); pthread_attr_t a; pthread_attr_init(&a); pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED); pthread_attr_setstacksize(&a, 8 << 20);
  if (out) p32(c, out, o->tid);
  int e = h && ok(c) ? pthread_create(&o->th, &a, threadMain, o) : 1; pthread_attr_destroy(&a);
  if (e) { if (h) hostObjClose(c->rt, h); else hostObjPut(o); hostObjPut(o); setWinErr(c, 8); ret(c, 0); return; }
  ret(c, h);
}
static void threadResume(HostCall *c) {
  HostObj *o = hostObj(c, hostArg(c, 0), OBJ_THREAD); if (!o) { ret32(c, 0xffffffffu); return; }
  pthread_mutex_lock(&c->rt->wait_mu); int was = o->suspended; o->suspended = 0; pthread_cond_broadcast(&c->rt->wait_cv); pthread_mutex_unlock(&c->rt->wait_mu); hostObjPut(o); ret32(c, (uint32_t)was);
}
static void tid(HostCall *c) { ret32(c, c->t->tid); }
static void pseudoThread(HostCall *c) { ret(c, ~1ull); }
static void pseudoProcess(HostCall *c) { ret(c, ~0ull); }
static void limits(HostCall *c) { if (!c->t->stack_hi) { hostTrap(c, "hostThreadSetStack was not called on this thread"); return; } p64(c, hostArg(c, 0), c->t->stack_lo); p64(c, hostArg(c, 1), c->t->stack_hi); }

// TLS and the last error
static void tlsAlloc(HostCall *c) {
  uint32_t i = 0; pthread_mutex_lock(&c->rt->mu); while (i < HT_TLS && c->rt->tls_used[i]) i++;
  if (i < HT_TLS) { c->rt->tls_used[i] = 1; for (HostThread *t = c->rt->threads; t; t = t->next) t->tls[i] = 0; }
  pthread_mutex_unlock(&c->rt->mu);
  if (i == HT_TLS) { setWinErr(c, 259); i = 0xffffffffu; }
  ret32(c, i);
}
static bool tlsGood(HostCall *c, uint32_t i) { bool g = i < HT_TLS && c->rt->tls_used[i]; if (!g) setWinErr(c, 87); return g; }
static void tlsGet(HostCall *c) { uint32_t i = argU(c, 0); if (tlsGood(c, i)) { setWinErr(c, 0); ret(c, c->t->tls[i]); } else ret(c, 0); }
static void tlsSet(HostCall *c) { uint32_t i = argU(c, 0); bool g = tlsGood(c, i); if (g) c->t->tls[i] = hostArg(c, 1); ret32(c, g); }
static void tlsFree(HostCall *c) { uint32_t i = argU(c, 0); pthread_mutex_lock(&c->rt->mu); bool g = i < HT_TLS && c->rt->tls_used[i]; if (g) c->rt->tls_used[i] = 0; pthread_mutex_unlock(&c->rt->mu); if (!g) setWinErr(c, 87); ret32(c, g); }
static void lastErr(HostCall *c) { ret32(c, c->t->last_error); }
static void setLastErr(HostCall *c) { c->t->last_error = argU(c, 0); }
void hostSetLastError(HostRt *rt, uint32_t err) { hostSelf(rt)->last_error = err; }

void hostMtxLock(HostCall *c, uint64_t i) { pthread_mutex_lock(&c->rt->locale_mu[i]); }
void hostMtxUnlock(HostCall *c, uint64_t i) { pthread_mutex_unlock(&c->rt->locale_mu[i]); }
void hostSyncInit(HostRt *rt) {
  pthread_mutex_init(&rt->wait_mu, NULL); pthread_cond_init(&rt->wait_cv, NULL); rt->obj = calloc(HOST_HANDLES, sizeof *rt->obj);
  for (int i = 0; i < HOST_SHARDS; i++) { pthread_mutex_init(&rt->shard[i].mu, NULL); pthread_cond_init(&rt->shard[i].cv, NULL); }
  pthread_mutexattr_t a; pthread_mutexattr_init(&a); pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
  for (int i = 0; i < 8; i++) pthread_mutex_init(&rt->locale_mu[i], &a);
}
void hostSyncDone(HostRt *rt) { for (uint32_t i = 0; i < rt->nobj; i++) if (rt->obj[i]) hostObjPut(rt->obj[i]); free(rt->obj); }
#define K(n, f) D("kernel32", n, f)
#define M(n, f) D("msvcp", n, f)
const HostDef host_sync_defs[] = {
  K("InitializeSRWLock", srwInit), K("AcquireSRWLockExclusive", srwAX), K("AcquireSRWLockShared", srwAS), K("TryAcquireSRWLockExclusive", srwTX), K("TryAcquireSRWLockShared", srwTS),
  K("ReleaseSRWLockExclusive", srwRX), K("ReleaseSRWLockShared", srwRS), K("InitializeCriticalSection", csInit), K("InitializeCriticalSectionAndSpinCount", csInitSpin), K("InitializeCriticalSectionEx", csInitSpin),
  K("DeleteCriticalSection", csDelete), K("EnterCriticalSection", csEnter), K("TryEnterCriticalSection", csTry), K("LeaveCriticalSection", csLeave),
  K("InitializeConditionVariable", cvInit), K("SleepConditionVariableCS", cvCs), K("SleepConditionVariableSRW", cvSrw), K("WakeConditionVariable", cvOne), K("WakeAllConditionVariable", cvAll),
  K("InitializeSListHead", slInit), K("InterlockedPushEntrySList", slPush), K("InterlockedPopEntrySList", slPop), K("InterlockedFlushSList", slFlush),
  K("CreateEventA", eventNew), K("CreateEventW", eventNew), K("SetEvent", eventSet), K("ResetEvent", eventReset), K("CreateSemaphoreW", semNew), K("CreateSemaphoreExW", semNew), K("ReleaseSemaphore", semRelease),
  K("CreateMutexA", mutexNew), K("ReleaseMutex", mutexRelease), K("WaitForSingleObject", waitOne), K("WaitForSingleObjectEx", waitOne), K("WaitForMultipleObjects", waitMany), K("CloseHandle", closeHandle), K("Sleep", sleepMs),
  K("CreateThread", threadNew), K("ResumeThread", threadResume), K("GetCurrentThreadId", tid), K("GetCurrentThread", pseudoThread), K("GetCurrentProcess", pseudoProcess), K("GetCurrentThreadStackLimits", limits),
  K("TlsAlloc", tlsAlloc), K("TlsGetValue", tlsGet), K("TlsSetValue", tlsSet), K("TlsFree", tlsFree), K("FlsAlloc", tlsAlloc), K("FlsGetValue", tlsGet), K("FlsSetValue", tlsSet), K("FlsFree", tlsFree), K("GetLastError", lastErr), K("SetLastError", setLastErr),
  M("_Mtx_init_in_situ", mtxInit), M("_Mtx_destroy_in_situ", mtxDestroy), M("_Mtx_lock", mtxLock), M("_Mtx_trylock", mtxTry), M("_Mtx_unlock", mtxUnlock),
  M("_Cnd_init_in_situ", cndInit), M("_Cnd_destroy_in_situ", cndDestroy), M("_Cnd_wait", cndWait), M("_Cnd_signal", cndSignal), M("_Cnd_broadcast", cndAll), {0}};
