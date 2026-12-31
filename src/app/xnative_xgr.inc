// The console's game runtime (xgameruntime.dll QueryApiImpl), native providers:
// - IXThreadingImpl (XTaskQueue + XAsync)
// - IXUserImpl / IXUserGamertagImpl / IXUserDeviceImpl (offline signed-in local user "Player")
// - IXGameSaveImpl (save containers and blobs on disk under <temp_dir>/saves)
// - IXNetworkingImpl / IXDisplayImpl / IXPersistentLocalStorageImpl / IXSystemImpl / IXPackageImpl

#include <dirent.h>
#include <errno.h>
#include <time.h>
#define XN_GS_TOLD(what, path, tries, err, helped) \
  rt_log("[SAVE] a look %s after %u more tries: %s path=%s: %s", (helped) ? "worked" : "still failed", tries, what, path, strerror(err))
#include "xn_gamesave.h"
#include "xn_xasync.h"

#define XGR_USER_HANDLE       0x5553455200000001ull
#define XGR_USER_XUID         0x0009000000000001ull
#define XGR_USER_LOCAL_ID     1ull
#define XGR_ASYNC_MAGIC       0x584153594e433100ull
#define XGR_E_PENDING         0x8000000Au
#define XGR_E_ABORT           0x80004004u
#define XGR_E_INVALIDARG      0x80070057u
#define XGR_E_BUF_TOO_SMALL   0x8007007Au
#define XGR_E_USER_NOT_FOUND  0x89245104u
#define XGR_E_NO_TOKEN        0x89245111u
#define XGR_E_GS_BLOB_NOT_FND 0x80830008u
#define XGR_E_GS_BUF_SMALL    0x80830007u

#define XGR_TQ_MAX            64
#define XGR_TQ_MAX_TASKS      1024

typedef struct {
  uint64_t cb_va;      // guest callback RIP
  uint64_t arg0;       // context (or XAsyncBlock* for completion routine)
  uint64_t arg1;       // canceled (0/1) for XTaskQueueCallback
  int nargs;           // 1 for XAsyncBlock->callback(block), 2 for XTaskQueueCallback(ctx, canceled)
} XgrTaskItem;

typedef struct {
  uint32_t mode;       // 0=Manual, 1=ThreadPool, 2=SerializedThreadPool, 3=Immediate
  pthread_mutex_t mu;
  pthread_cond_t cv;
  XgrTaskItem items[XGR_TQ_MAX_TASKS];
  uint32_t head, tail, count;
  int terminated;
  int has_worker;
  XnRuntime *rt;
  pthread_t worker;
} XgrPort;

typedef struct {
  int in_use;
  uint64_t handle;
  XgrPort *work;
  XgrPort *comp;
  int owns_work;
  int owns_comp;
  int terminated;
} XgrQueue;

// Guest XAsyncBlock layout (56 bytes)
typedef struct {
  uint64_t queue;
  uint64_t context;
  uint64_t callback;
  uint64_t internal[4];
} XgrAsyncBlock;

static pthread_mutex_t g_xgr_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_xgr_async_cv = PTHREAD_COND_INITIALIZER;
static XgrQueue g_xgr_queues[XGR_TQ_MAX];
static uint64_t g_xgr_proc_q_handle = 0;
static XgrAsyncEntry g_xgr_asyncs[XGR_ASYNC_SLOTS];
static uint64_t g_xgr_async_done = 0;   // completions so far, under g_xgr_mu
static _Atomic uint64_t g_xgr_token = 1;

static uint64_t xgr_stack_u64(XnRuntime *rt, uint64_t rsp, int idx_1based) {
  uint64_t v = 0;
  // idx_1based: 5 => [rsp+0x28], 6 => [rsp+0x30], ...
  hostRead(m30GlueHostRt(rt->glue), rsp + 0x28ull + (uint64_t)(idx_1based - 5) * 8ull, &v, 8);
  return v;
}

static void xgr_worker_cleanup(void *arg) {
  XnRuntime *rt = (XnRuntime *)arg;
  if (rt && rt->glue) hostThreadDetach(m30GlueHostRt(rt->glue));
  if (rt) rt_bg_worker_leave(rt);
}

static void *xgr_port_worker(void *arg) {
  XgrPort *p = (XgrPort *)arg;
  pthread_cleanup_push(xgr_worker_cleanup, p->rt);
  for (;;) {
    pthread_mutex_lock(&p->mu);
    while (p->count == 0 && !p->terminated && (!g_rt || !atomic_load(&g_rt->stopping))) {
      struct timespec ts;
      clock_gettime(CLOCK_REALTIME, &ts);
      ts.tv_nsec += 50000000L; // 50 ms wakeup to check stopping
      if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
      pthread_cond_timedwait(&p->cv, &p->mu, &ts);
    }
    if ((p->terminated && p->count == 0) || !g_rt || atomic_load(&g_rt->stopping)) {
      pthread_mutex_unlock(&p->mu);
      break;
    }
    XgrTaskItem it = p->items[p->head];
    p->head = (p->head + 1u) % XGR_TQ_MAX_TASKS;
    p->count--;
    pthread_mutex_unlock(&p->mu);
    if (it.cb_va && g_rt && !atomic_load(&g_rt->stopping)) {
      uint64_t args[2] = {it.arg0, it.arg1};
      rt_cpu_call(g_rt, m30GlueHostRt(g_rt->glue), it.cb_va, args, it.nargs, NULL);
    }
  }
  pthread_cleanup_pop(1);
  return NULL;
}

static XgrPort *xgr_port_create(uint32_t mode) {
  XgrPort *p = calloc(1, sizeof *p);
  if (!p) return NULL;
  p->mode = mode;
  pthread_mutex_init(&p->mu, NULL);
  pthread_cond_init(&p->cv, NULL);
  if (mode == 1u || mode == 2u) { // ThreadPool or SerializedThreadPool
    if (rt_bg_worker_try_enter(g_rt)) {
      p->rt = g_rt;
      if (pthread_create(&p->worker, NULL, xgr_port_worker, p) == 0) {
        p->has_worker = 1;
        pthread_detach(p->worker);
      } else {
        rt_bg_worker_leave(g_rt);
        p->rt = NULL;
      }
    }
  }
  return p;
}

static void xgr_port_submit(XnRuntime *rt, XgrPort *p, XgrTaskItem it) {
  if (!p || !it.cb_va) return;
  if (p->mode == 3u) { // Immediate
    uint64_t args[2] = {it.arg0, it.arg1};
    rt_cpu_call(rt, m30GlueHostRt(rt->glue), it.cb_va, args, it.nargs, NULL);
    return;
  }
  pthread_mutex_lock(&p->mu);
  if (p->count < XGR_TQ_MAX_TASKS) {
    p->items[p->tail] = it;
    p->tail = (p->tail + 1u) % XGR_TQ_MAX_TASKS;
    p->count++;
    pthread_cond_signal(&p->cv);
  }
  pthread_mutex_unlock(&p->mu);
}

static XgrQueue *xgr_queue_alloc_locked(XnRuntime *rt, XgrPort *work, int owns_w, XgrPort *comp, int owns_c) {
  for (int i = 0; i < XGR_TQ_MAX; i++) {
    if (!g_xgr_queues[i].in_use) {
      XgrQueue *q = &g_xgr_queues[i];
      memset(q, 0, sizeof *q);
      q->in_use = 1;
      q->handle = 0x5451000000000001ull + atomic_fetch_add(&rt->next_tq_handle, 1);
      q->work = work;
      q->comp = comp;
      q->owns_work = owns_w;
      q->owns_comp = owns_c;
      return q;
    }
  }
  return NULL;
}

static XgrQueue *xgr_queue_ensure_proc_locked(XnRuntime *rt) {
  if (g_xgr_proc_q_handle) {
    for (int i = 0; i < XGR_TQ_MAX; i++)
      if (g_xgr_queues[i].in_use && g_xgr_queues[i].handle == g_xgr_proc_q_handle)
        return &g_xgr_queues[i];
  }
  XgrPort *w = xgr_port_create(1u); // ThreadPool
  XgrPort *c = xgr_port_create(1u); // ThreadPool
  XgrQueue *q = xgr_queue_alloc_locked(rt, w, 1, c, 1);
  if (q) g_xgr_proc_q_handle = q->handle;
  return q;
}

static XgrQueue *xgr_queue_find_locked(XnRuntime *rt, uint64_t handle) {
  if (!handle) return xgr_queue_ensure_proc_locked(rt);
  for (int i = 0; i < XGR_TQ_MAX; i++)
    if (g_xgr_queues[i].in_use && g_xgr_queues[i].handle == handle)
      return &g_xgr_queues[i];
  return xgr_queue_ensure_proc_locked(rt);
}

static XgrAsyncEntry *xgr_async_find_or_alloc_locked(uint64_t block_va, int create) {
  if (!create) return xgr_async_find(g_xgr_asyncs, XGR_ASYNC_SLOTS, block_va);
  XgrAsyncNote note;
  XgrAsyncEntry *ae = xgr_async_take(g_xgr_asyncs, XGR_ASYNC_SLOTS, block_va, &note);
  if (note.what != XGR_TAKE_PLAIN) {
    static uint32_t times[XGR_TAKE_KINDS];
    static const char *const text[XGR_TAKE_KINDS] = {
      [XGR_TAKE_RECYCLED] = "the table is full, old entries are used again from here on (told once)",
      [XGR_TAKE_KEPT]     = "an unfetched result would have been recycled, another entry was taken",
      [XGR_TAKE_DROPPED]  = "an unfetched result had to be thrown away, fetching it will be an error",
      [XGR_TAKE_REUSED]   = "the block of an unfetched result starts a new call",
      [XGR_TAKE_FULL]     = "no entry to be had, all calls are pending",
    };
    const uint32_t k = ++times[note.what];
    if (note.what == XGR_TAKE_RECYCLED ? k == 1u : k <= 64u || k % 256u == 0u)
      rt_log("[ASYNC_TABLE] %s: async=0x%llx unfetched=0x%llx bytes=%llu times=%u", text[note.what], (unsigned long long)block_va,
             (unsigned long long)note.block_va, (unsigned long long)note.bytes, k);
  }
  return ae;
}

// Complete an XAsyncBlock with result HRESULT, optional size/u64/buffer, and dispatch its callback on its queue's completion port.
// only_here: the call that fetches the result takes it from the table, not from the block.
static uint32_t xgr_async_finish_kept(XnRuntime *rt, uint64_t block_va, uint32_t hr,
                                      uint64_t res_size, uint64_t res_u64,
                                      const void *res_buf, size_t res_len, int only_here) {
  if (!block_va) return XGR_E_INVALIDARG;
  HostRt *hrt = m30GlueHostRt(rt->glue);
  XgrAsyncBlock blk = {0};
  if (hostRead(hrt, block_va, &blk, sizeof blk) != 0) return XGR_E_INVALIDARG;

  blk.internal[0] = XGR_ASYNC_MAGIC;
  blk.internal[1] = (uint64_t)hr;
  blk.internal[2] = res_size;
  blk.internal[3] = res_u64;

  pthread_mutex_lock(&g_xgr_mu);
  hostWrite(hrt, block_va, &blk, sizeof blk);   // under the lock: a thread that sees the block done finds the result too
  XgrAsyncEntry *ae = xgr_async_find_or_alloc_locked(block_va, 1);
  if (ae) {
    xgr_async_clear_result(ae);
    ae->hr = hr;
    ae->result_size = res_size;
    ae->result_u64 = res_u64;
    if (only_here || res_buf) ae->provider_va = 0;   // our own call; a provider belongs to an earlier one with this block
    if (res_buf && res_len > 0) {
      ae->result_buf = malloc(res_len);
      if (ae->result_buf) { memcpy(ae->result_buf, res_buf, res_len); ae->result_len = res_len; }
    }
    ae->unfetched = hr == 0 && res_size > 0 && (only_here || ae->provider_va);   // a provider hands its result out itself
    ae->done_nr = ++g_xgr_async_done;
    ae->completed = 1;
  }
  XgrQueue *q = xgr_queue_find_locked(rt, blk.queue);
  XgrPort *comp = q ? q->comp : NULL;
  pthread_cond_broadcast(&g_xgr_async_cv);
  pthread_mutex_unlock(&g_xgr_mu);

  if (blk.callback && comp) {
    XgrTaskItem it = {.cb_va = blk.callback, .arg0 = block_va, .arg1 = 0, .nargs = 1};
    xgr_port_submit(rt, comp, it);
  }
  return 0; // S_OK for the *Async initiation call itself
}

static uint32_t xgr_async_finish(XnRuntime *rt, uint64_t block_va, uint32_t hr,
                                 uint64_t res_size, uint64_t res_u64,
                                 const void *res_buf, size_t res_len) {
  return xgr_async_finish_kept(rt, block_va, hr, res_size, res_u64, res_buf, res_len, 0);
}

// For the calls that fetch a result: 0 when the call succeeded but the result is gone.
static int xgr_async_result_there_locked(XnRuntime *rt, uint64_t block_va, const XgrAsyncEntry *ae) {
  XgrAsyncBlock blk = {0};
  const int ours = !ae && hostRead(m30GlueHostRt(rt->glue), block_va, &blk, sizeof blk) == 0 && blk.internal[0] == XGR_ASYNC_MAGIC;
  return xgr_async_result_there(ae, ours, blk.internal[2]);
}

static uint32_t xgr_async_get_status(XnRuntime *rt, uint64_t block_va, int wait) {
  if (!block_va) return XGR_E_INVALIDARG;
  HostRt *hrt = m30GlueHostRt(rt->glue);
  pthread_mutex_lock(&g_xgr_mu);
  for (;;) {
    XgrAsyncEntry *ae = xgr_async_find_or_alloc_locked(block_va, 0);
    if (ae) {
      if (ae->completed) {
        uint32_t hr = ae->hr;
        pthread_mutex_unlock(&g_xgr_mu);
        return hr;
      }
      if (!wait) {
        pthread_mutex_unlock(&g_xgr_mu);
        return XGR_E_PENDING;
      }
      struct timespec ts;
      clock_gettime(CLOCK_REALTIME, &ts);
      ts.tv_nsec += 20000000L;
      if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
      pthread_cond_timedwait(&g_xgr_async_cv, &g_xgr_mu, &ts);
      if (atomic_load(&rt->stopping)) { pthread_mutex_unlock(&g_xgr_mu); return XGR_E_ABORT; }
      continue;
    }
    pthread_mutex_unlock(&g_xgr_mu);
    XgrAsyncBlock blk = {0};
    if (hostRead(hrt, block_va, &blk, sizeof blk) == 0 && blk.internal[0] == XGR_ASYNC_MAGIC)
      return (uint32_t)blk.internal[1];
    return 0;
  }
}

// Waits for the call and gives the guest the number it left (res_u64).
static uint32_t xgr_async_result_u64(XnRuntime *rt, uint64_t block_va, uint64_t out_va) {
  HostRt *hrt = m30GlueHostRt(rt->glue);
  const uint32_t hr = xgr_async_get_status(rt, block_va, 1);
  XgrAsyncBlock blk = {0};
  if (hr == 0 && out_va && hostRead(hrt, block_va, &blk, sizeof blk) == 0) hostWrite(hrt, out_va, &blk.internal[3], 8);
  return hr;
}

// Calls a provider of the game's own with its XAsyncProviderData {block, size of the buffer, buffer, context} on the guest stack.
// The stack pointer goes below the data for the call, as in the save callbacks, or the provider's own pushes overwrite it.
static uint32_t xgr_call_provider(XnRuntime *rt, uint64_t *g, uint64_t provider_va, uint64_t op,
                                  uint64_t block_va, uint64_t size, uint64_t buf_va, uint64_t ctx_va) {
  HostRt *hrt = m30GlueHostRt(rt->glue);
  const uint64_t old_rsp = g[CPU_RSP], pd_va = xgr_provider_data_at(old_rsp);
  const uint64_t pd[4] = {block_va, size, buf_va, ctx_va};
  uint64_t args[2] = {op, pd_va}, ret = 0;
  hostWrite(hrt, pd_va, pd, sizeof pd);
  g[CPU_RSP] = pd_va;
  rt_cpu_call(rt, hrt, provider_va, args, 2, &ret);
  g[CPU_RSP] = old_rsp;
  return (uint32_t)ret;
}

// IXThreadingImpl
static int xgr_handle_threading(XnRuntime *rt, uint32_t slot, uint64_t *g) {
  HostRt *hrt = m30GlueHostRt(rt->glue);
  switch (slot) {
    case 3: { // XAsyncGetStatus(this, block, wait)
      g[CPU_RAX] = (uint64_t)xgr_async_get_status(rt, g[CPU_RDX], (g[CPU_R8] & 0xffu) != 0);
      return 1;
    }
    case 4: { // XAsyncGetResultSize(this, block, *out)
      uint64_t block_va = g[CPU_RDX], out_va = g[CPU_R8];
      uint32_t hr = xgr_async_get_status(rt, block_va, 0);
      if (hr == 0 && out_va) {
        XgrAsyncBlock blk = {0};
        uint64_t sz = 0;
        if (hostRead(hrt, block_va, &blk, sizeof blk) == 0 && blk.internal[0] == XGR_ASYNC_MAGIC)
          sz = blk.internal[2];
        hostWrite(hrt, out_va, &sz, 8);
      }
      g[CPU_RAX] = (uint64_t)hr;
      return 1;
    }
    case 5: { // XAsyncCancel(this, block)
      g[CPU_RAX] = 0; return 1;
    }
    case 6: { // XAsyncRun(this, block, workFn)
      uint64_t block_va = g[CPU_RDX], work_va = g[CPU_R8];
      uint32_t hr = 0;
      if (work_va) {
        uint64_t ret = 0, args[1] = {block_va};
        rt_cpu_call(rt, hrt, work_va, args, 1, &ret);
        hr = (uint32_t)ret;
      }
      g[CPU_RAX] = (uint64_t)xgr_async_finish(rt, block_va, hr, 0, 0, NULL, 0);
      return 1;
    }
    case 7: { // XAsyncBegin(this, block, ctx, id, name, providerFn)
      uint64_t block_va = g[CPU_RDX], ctx_va = g[CPU_R8], id = g[CPU_R9];
      uint64_t provider_va = xgr_stack_u64(rt, g[CPU_RSP], 6);
      pthread_mutex_lock(&g_xgr_mu);
      XgrAsyncEntry *ae = xgr_async_find_or_alloc_locked(block_va, 1);
      if (ae) {
        xgr_async_clear_result(ae);
        ae->provider_va = provider_va; ae->ctx_va = ctx_va; ae->identity = id;
        ae->completed = 0; ae->hr = XGR_E_PENDING;
      }
      pthread_mutex_unlock(&g_xgr_mu);
      uint32_t hr = 0;
      if (provider_va) hr = xgr_call_provider(rt, g, provider_va, 0 /* XAsyncOp::Begin */, block_va, 0, 0, ctx_va);
      g[CPU_RAX] = (uint64_t)hr;
      return 1;
    }
    case 9: { // XAsyncSchedule(this, block, delayMs)
      uint64_t block_va = g[CPU_RDX];
      if ((uint32_t)g[CPU_R8]) xnHuntCase(XN_HUNT_A32, block_va, (uint32_t)g[CPU_R8]);
      pthread_mutex_lock(&g_xgr_mu);
      XgrAsyncEntry *ae = xgr_async_find_or_alloc_locked(block_va, 0);
      uint64_t prov = ae ? ae->provider_va : 0;
      uint64_t ctx_va = ae ? ae->ctx_va : 0;
      pthread_mutex_unlock(&g_xgr_mu);
      if (prov) {
        const uint32_t hr = xgr_call_provider(rt, g, prov, 1 /* XAsyncOp::DoWork */, block_va, 0, 0, ctx_va);
        if (hr != XGR_E_PENDING) {
          pthread_mutex_lock(&g_xgr_mu);
          XgrAsyncEntry *ae2 = xgr_async_find_or_alloc_locked(block_va, 0);
          int done = ae2 ? ae2->completed : 1;
          pthread_mutex_unlock(&g_xgr_mu);
          if (!done) xgr_async_finish(rt, block_va, hr, 0, 0, NULL, 0);
        }
      }
      g[CPU_RAX] = 0;
      return 1;
    }
    case 10: { // XAsyncComplete(this, block, hr, size)
      xgr_async_finish(rt, g[CPU_RDX], (uint32_t)g[CPU_R8], g[CPU_R9], 0, NULL, 0);
      g[CPU_RAX] = 0;
      return 1;
    }
    case 11: { // XAsyncGetResult(this, block, id, size, buf, *used)
      uint64_t block_va = g[CPU_RDX], size = g[CPU_R9];
      uint64_t buf_va = xgr_stack_u64(rt, g[CPU_RSP], 5);
      uint64_t used_va = xgr_stack_u64(rt, g[CPU_RSP], 6);
      uint32_t hr = xgr_async_get_status(rt, block_va, 1);
      if (hr == 0) {
        pthread_mutex_lock(&g_xgr_mu);
        XgrAsyncEntry *ae = xgr_async_find_or_alloc_locked(block_va, 0);
        uint64_t prov = ae ? ae->provider_va : 0;
        uint64_t ctx_va = ae ? ae->ctx_va : 0;
        uint64_t rsz = ae ? ae->result_size : 0;
        const uint64_t nr = ae ? ae->done_nr : 0;
        const int there = prov || xgr_async_result_there_locked(rt, block_va, ae);
        uint8_t *rbuf = NULL;
        size_t rlen = 0;
        if (ae && ae->result_buf && ae->result_len) {
          rlen = ae->result_len;
          rbuf = malloc(rlen);
          if (rbuf) memcpy(rbuf, ae->result_buf, rlen);
        }
        pthread_mutex_unlock(&g_xgr_mu);
        if (prov && buf_va) {
          hr = xgr_call_provider(rt, g, prov, 2 /* XAsyncOp::GetResult */, block_va, size, buf_va, ctx_va);
          if (hr == 0) {
            pthread_mutex_lock(&g_xgr_mu);
            ae = xgr_async_find_or_alloc_locked(block_va, 0);
            if (ae && ae->done_nr == nr) ae->unfetched = 0;
            pthread_mutex_unlock(&g_xgr_mu);
          }
        } else if (!there) {
          hr = XGR_E_FAIL;
          rt_log("[ASYNC_TABLE] XAsyncGetResult: the result is gone: async=0x%llx hr=0x%08x", (unsigned long long)block_va, hr);
        } else if (rlen && !rbuf) {
          hr = 0x8007000Eu;
        } else if (rbuf && buf_va) {
          if (size < rlen) { hr = XGR_E_BUF_TOO_SMALL; }
          else { hostWrite(hrt, buf_va, rbuf, rlen); }
        }
        free(rbuf);
        if (used_va) hostWrite(hrt, used_va, &rsz, 8);
      }
      g[CPU_RAX] = (uint64_t)hr;
      return 1;
    }
    case 12: { // XTaskQueueCreate(this, workMode, compMode, *outQueue)
      uint32_t wmode = (uint32_t)g[CPU_RDX], cmode = (uint32_t)g[CPU_R8];
      uint64_t out_va = g[CPU_R9];
      pthread_mutex_lock(&g_xgr_mu);
      XgrPort *wp = xgr_port_create(wmode);
      XgrPort *cp = xgr_port_create(cmode);
      XgrQueue *q = xgr_queue_alloc_locked(rt, wp, 1, cp, 1);
      uint64_t qh = q ? q->handle : 0;
      pthread_mutex_unlock(&g_xgr_mu);
      if (out_va) hostWrite(hrt, out_va, &qh, 8);
      rt_log("XGR IXThreadingImpl::XTaskQueueCreate(work=%u, comp=%u) -> S_OK handle=0x%llx",
             wmode, cmode, (unsigned long long)qh);
      g[CPU_RAX] = qh ? 0 : 0x8007000Eu;
      return 1;
    }
    case 13: { // XTaskQueueCreateComposite(this, workPort, compPort, *outQueue)
      XgrPort *wp = (XgrPort *)(uintptr_t)g[CPU_RDX];
      XgrPort *cp = (XgrPort *)(uintptr_t)g[CPU_R8];
      uint64_t out_va = g[CPU_R9];
      pthread_mutex_lock(&g_xgr_mu);
      XgrQueue *q = xgr_queue_alloc_locked(rt, wp, 0, cp, 0);
      uint64_t qh = q ? q->handle : 0;
      pthread_mutex_unlock(&g_xgr_mu);
      if (out_va) hostWrite(hrt, out_va, &qh, 8);
      g[CPU_RAX] = qh ? 0 : XGR_E_INVALIDARG;
      return 1;
    }
    case 14: { // XTaskQueueGetPort(this, q, port, *outPort)
      uint64_t qh = g[CPU_RDX], out_va = g[CPU_R9];
      uint32_t port = (uint32_t)g[CPU_R8];
      pthread_mutex_lock(&g_xgr_mu);
      XgrQueue *q = xgr_queue_find_locked(rt, qh);
      uint64_t p = (uint64_t)(uintptr_t)(q ? (port == 0 ? q->work : q->comp) : NULL);
      pthread_mutex_unlock(&g_xgr_mu);
      if (out_va) hostWrite(hrt, out_va, &p, 8);
      g[CPU_RAX] = p ? 0 : XGR_E_INVALIDARG;
      return 1;
    }
    case 15: { // XTaskQueueDuplicateHandle(this, q, *outQ)
      uint64_t qh = g[CPU_RDX], out_va = g[CPU_R8];
      pthread_mutex_lock(&g_xgr_mu);
      XgrQueue *q = xgr_queue_find_locked(rt, qh);
      uint64_t h = q ? q->handle : 0;
      pthread_mutex_unlock(&g_xgr_mu);
      if (out_va) hostWrite(hrt, out_va, &h, 8);
      g[CPU_RAX] = h ? 0 : XGR_E_INVALIDARG;
      return 1;
    }
    case 16: { // XTaskQueueDispatch(this, q, port, timeoutMs) -> BOOL
      uint64_t qh = g[CPU_RDX];
      uint32_t port = (uint32_t)g[CPU_R8];
      uint32_t timeout_ms = (uint32_t)g[CPU_R9];
      pthread_mutex_lock(&g_xgr_mu);
      XgrQueue *q = xgr_queue_find_locked(rt, qh);
      XgrPort *p = q ? (port == 0 ? q->work : q->comp) : NULL;
      pthread_mutex_unlock(&g_xgr_mu);
      if (!p) { g[CPU_RAX] = 0; return 1; }
      pthread_mutex_lock(&p->mu);
      if (p->count == 0 && timeout_ms > 0 && !p->terminated) {
        uint32_t wait_ms = timeout_ms > 100u ? 100u : timeout_ms;
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += wait_ms / 1000u;
        ts.tv_nsec += (long)(wait_ms % 1000u) * 1000000L;
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        pthread_cond_timedwait(&p->cv, &p->mu, &ts);
      }
      if (p->count == 0) {
        pthread_mutex_unlock(&p->mu);
        g[CPU_RAX] = 0;
        return 1;
      }
      XgrTaskItem it = p->items[p->head];
      p->head = (p->head + 1u) % XGR_TQ_MAX_TASKS;
      p->count--;
      pthread_mutex_unlock(&p->mu);
      if (it.cb_va) {
        uint64_t args[2] = {it.arg0, it.arg1};
        rt_cpu_call(rt, hrt, it.cb_va, args, it.nargs, NULL);
      }
      g[CPU_RAX] = 1;
      return 1;
    }
    case 17: { // XTaskQueueCloseHandle(this, q)
      g[CPU_RAX] = 0; return 1;
    }
    case 18: { // XTaskQueueSubmitCallback(this, q, port, ctx, cb)
      uint64_t qh = g[CPU_RDX], ctx_va = g[CPU_R9];
      uint32_t port = (uint32_t)g[CPU_R8];
      uint64_t cb_va = xgr_stack_u64(rt, g[CPU_RSP], 5);
      pthread_mutex_lock(&g_xgr_mu);
      XgrQueue *q = xgr_queue_find_locked(rt, qh);
      XgrPort *p = q ? (port == 0 ? q->work : q->comp) : NULL;
      pthread_mutex_unlock(&g_xgr_mu);
      if (p && cb_va) {
        XgrTaskItem it = {.cb_va = cb_va, .arg0 = ctx_va, .arg1 = 0, .nargs = 2};
        xgr_port_submit(rt, p, it);
      }
      g[CPU_RAX] = 0; return 1;
    }
    case 19: { // XTaskQueueSubmitDelayedCallback(this, q, port, delayMs, ctx, cb)
      uint64_t qh = g[CPU_RDX];
      uint32_t port = (uint32_t)g[CPU_R8];
      uint64_t ctx_va = xgr_stack_u64(rt, g[CPU_RSP], 5);
      uint64_t cb_va = xgr_stack_u64(rt, g[CPU_RSP], 6);
      if ((uint32_t)g[CPU_R9]) xnHuntCase(XN_HUNT_A32, cb_va, (uint32_t)g[CPU_R9]);
      pthread_mutex_lock(&g_xgr_mu);
      XgrQueue *q = xgr_queue_find_locked(rt, qh);
      XgrPort *p = q ? (port == 0 ? q->work : q->comp) : NULL;
      pthread_mutex_unlock(&g_xgr_mu);
      if (p && cb_va) {
        XgrTaskItem it = {.cb_va = cb_va, .arg0 = ctx_va, .arg1 = 0, .nargs = 2};
        xgr_port_submit(rt, p, it);
      }
      g[CPU_RAX] = 0; return 1;
    }
    case 22: { // XTaskQueueTerminate(this, q, wait, ctx, cb)
      uint64_t qh = g[CPU_RDX], ctx_va = g[CPU_R9];
      uint64_t cb_va = xgr_stack_u64(rt, g[CPU_RSP], 5);
      pthread_mutex_lock(&g_xgr_mu);
      XgrQueue *q = xgr_queue_find_locked(rt, qh);
      if (q) q->terminated = 1;
      pthread_mutex_unlock(&g_xgr_mu);
      if (cb_va) {
        uint64_t args[1] = {ctx_va};
        rt_cpu_call(rt, hrt, cb_va, args, 1, NULL);
      }
      g[CPU_RAX] = 0; return 1;
    }
    case 23: { // XTaskQueueRegisterMonitor(this, q, ctx, cb, *token)
      uint64_t tok_va = xgr_stack_u64(rt, g[CPU_RSP], 5);
      uint64_t tok = 0x544d000000000000ull + atomic_fetch_add(&g_xgr_token, 1);
      if (tok_va) hostWrite(hrt, tok_va, &tok, 8);
      g[CPU_RAX] = 0; return 1;
    }
    case 24: { // XTaskQueueUnregisterMonitor
      g[CPU_RAX] = 0; return 1;
    }
    case 25: { // XTaskQueueGetCurrentProcessTaskQueue(this, *outQueue) -> BOOL
      pthread_mutex_lock(&g_xgr_mu);
      XgrQueue *q = xgr_queue_ensure_proc_locked(rt);
      uint64_t qh = q ? q->handle : 0;
      pthread_mutex_unlock(&g_xgr_mu);
      if (g[CPU_RDX]) hostWrite(hrt, g[CPU_RDX], &qh, 8);
      g[CPU_RAX] = qh ? 1 : 0; return 1;
    }
    case 26: { // XTaskQueueSetCurrentProcessTaskQueue(this, q)
      pthread_mutex_lock(&g_xgr_mu);
      g_xgr_proc_q_handle = g[CPU_RDX];
      pthread_mutex_unlock(&g_xgr_mu);
      g[CPU_RAX] = 0; return 1;
    }
    case 29: { // check_thread
      g[CPU_RAX] = 0; return 1;
    }
    default: return 0;
  }
}

// IXUserImpl / IXUserGamertagImpl / IXUserDeviceImpl
static uint32_t xgr_write_gamertag(XnRuntime *rt, uint32_t comp, uint64_t size, uint64_t buf_va, uint64_t used_va) {
  HostRt *hrt = m30GlueHostRt(rt->glue);
  const char *s = (comp == 2u /* ModernSuffix */) ? "" : "Player";
  uint64_t need = (uint64_t)strlen(s) + 1ull;
  if (used_va) hostWrite(hrt, used_va, &need, 8);
  if (!buf_va || size < need) return XGR_E_BUF_TOO_SMALL;
  hostWrite(hrt, buf_va, s, (size_t)need);
  return 0;
}

static uint32_t xgr_find_user(HostRt *hrt, int known, uint64_t out_va) {
  const uint64_t uh = XGR_USER_HANDLE;
  if (!known) return XGR_E_USER_NOT_FOUND;
  if (out_va) hostWrite(hrt, out_va, &uh, 8);
  return 0;
}

static int xgr_handle_user(XnRuntime *rt, uint32_t slot, uint64_t *g) {
  HostRt *hrt = m30GlueHostRt(rt->glue);
  switch (slot) {
    case 3: { // DuplicateHandle(this, user, *out)
      uint64_t h = XGR_USER_HANDLE;
      if (g[CPU_R8]) hostWrite(hrt, g[CPU_R8], &h, 8);
      g[CPU_RAX] = 0; return 1;
    }
    case 4: // CloseHandle
      g[CPU_RAX] = 0; return 1;
    case 5: // Compare(this, a, b) -> 0 if equal
      g[CPU_RAX] = (g[CPU_RDX] == g[CPU_R8]) ? 0 : 1; return 1;
    case 6: { // GetMaxUsers(this, *out)
      uint32_t mx = 16;
      if (g[CPU_RDX]) hostWrite(hrt, g[CPU_RDX], &mx, 4);
      g[CPU_RAX] = 0; return 1;
    }
    case 7: { // AddAsync(this, options, *async)
      uint32_t opts = (uint32_t)g[CPU_RDX];
      uint64_t blk_va = g[CPU_R8];
      uint64_t uh = XGR_USER_HANDLE;
      rt_log("XGR IXUserImpl::AddAsync(options=0x%x, async=0x%llx) -> signed in 'Player' (0x%llx)",
             opts, (unsigned long long)blk_va, (unsigned long long)uh);
      g[CPU_RAX] = (uint64_t)xgr_async_finish(rt, blk_va, 0, 8, uh, &uh, 8);
      return 1;
    }
    case 8: { // AddResult(this, *async, *outUser)
      uint64_t blk_va = g[CPU_RDX], out_va = g[CPU_R8];
      uint32_t hr = xgr_async_get_status(rt, blk_va, 1);
      if (hr == 0 && out_va) {
        uint64_t uh = XGR_USER_HANDLE;
        hostWrite(hrt, out_va, &uh, 8);
      }
      rt_log("XGR IXUserImpl::AddResult(async=0x%llx) -> 0x%x (user=0x%llx)",
             (unsigned long long)blk_va, hr, (unsigned long long)XGR_USER_HANDLE);
      g[CPU_RAX] = (uint64_t)hr; return 1;
    }
    case 9: { // GetLocalId(this, user, *outId)
      uint64_t id = XGR_USER_LOCAL_ID;
      if (g[CPU_R8]) hostWrite(hrt, g[CPU_R8], &id, 8);
      g[CPU_RAX] = 0; return 1;
    }
    case 10: { // FindUserByLocalId(this, id, *outUser)
      g[CPU_RAX] = xgr_find_user(hrt, g[CPU_RDX] == XGR_USER_LOCAL_ID, g[CPU_R8]); return 1;
    }
    case 11: { // GetId(this, user, *outXuid)
      uint64_t xuid = XGR_USER_XUID;
      if (g[CPU_R8]) hostWrite(hrt, g[CPU_R8], &xuid, 8);
      g[CPU_RAX] = 0; return 1;
    }
    case 12: { // FindUserById(this, xuid, *outUser)
      g[CPU_RAX] = xgr_find_user(hrt, g[CPU_RDX] == XGR_USER_XUID, g[CPU_R8]); return 1;
    }
    case 13: { // GetIsGuest(this, user, *outBool)
      uint8_t guest = 0;
      if (g[CPU_R8]) hostWrite(hrt, g[CPU_R8], &guest, 1);
      g[CPU_RAX] = 0; return 1;
    }
    case 14: { // GetState(this, user, *outState) -> 0 (SignedIn)
      uint32_t st = 0;
      if (g[CPU_R8]) hostWrite(hrt, g[CPU_R8], &st, 4);
      g[CPU_RAX] = 0; return 1;
    }
    case 15: { // GetGamertag(this, user, comp, size, buf, *used)
      uint64_t buf_va = xgr_stack_u64(rt, g[CPU_RSP], 5);
      uint64_t used_va = xgr_stack_u64(rt, g[CPU_RSP], 6);
      g[CPU_RAX] = (uint64_t)xgr_write_gamertag(rt, (uint32_t)g[CPU_R8], g[CPU_R9], buf_va, used_va);
      return 1;
    }
    case 19: { // GetAgeGroup(this, user, *outAge) -> 3 (Adult)
      uint32_t age = 3;
      if (g[CPU_R8]) hostWrite(hrt, g[CPU_R8], &age, 4);
      g[CPU_RAX] = 0; return 1;
    }
    case 20: { // CheckPrivilege(this, user, opts, priv, *has, *reason)
      uint64_t has_va = xgr_stack_u64(rt, g[CPU_RSP], 5);
      uint64_t reason_va = xgr_stack_u64(rt, g[CPU_RSP], 6);
      uint8_t has = 1;
      uint32_t reason = 0;
      if (has_va) hostWrite(hrt, has_va, &has, 1);
      if (reason_va) hostWrite(hrt, reason_va, &reason, 4);
      g[CPU_RAX] = 0; return 1;
    }
    case 21: { // ResolvePrivilegeWithUiAsync(this, user, opts, priv, *async)
      uint64_t blk_va = xgr_stack_u64(rt, g[CPU_RSP], 5);
      g[CPU_RAX] = (uint64_t)xgr_async_finish(rt, blk_va, 0, 0, 0, NULL, 0);
      return 1;
    }
    case 22: { // ResolvePrivilegeWithUiResult(this, *async)
      g[CPU_RAX] = (uint64_t)xgr_async_get_status(rt, g[CPU_RDX], 1);
      return 1;
    }
    case 23: { // GetTokenAndSignatureAsync(this, user, opts, method, url, hdrCnt, hdrs, bodySz, body, *async)
      uint64_t blk_va = xgr_stack_u64(rt, g[CPU_RSP], 10);
      rt_log("XGR IXUserImpl::GetTokenAndSignatureAsync(async=0x%llx) -> offline (0x%x)",
             (unsigned long long)blk_va, XGR_E_NO_TOKEN);
      g[CPU_RAX] = (uint64_t)xgr_async_finish(rt, blk_va, XGR_E_NO_TOKEN, 0, 0, NULL, 0);
      return 1;
    }
    case 24: { // GetTokenAndSignatureResultSize(this, *async, *outSize)
      uint32_t hr = xgr_async_get_status(rt, g[CPU_RDX], 1);
      uint64_t z = 0;
      if (g[CPU_R8]) hostWrite(hrt, g[CPU_R8], &z, 8);
      g[CPU_RAX] = (uint64_t)hr; return 1;
    }
    case 25: { // GetTokenAndSignatureResult(this, *async, ...)
      g[CPU_RAX] = (uint64_t)xgr_async_get_status(rt, g[CPU_RDX], 1);
      return 1;
    }
    case 33: { // RegisterForChangeEvent(this, queue, ctx, cb, *token)
      uint64_t tok_va = xgr_stack_u64(rt, g[CPU_RSP], 5);
      uint64_t tok = 0x5553000000000000ull + atomic_fetch_add(&g_xgr_token, 1);
      if (tok_va) hostWrite(hrt, tok_va, &tok, 8);
      g[CPU_RAX] = 0; return 1;
    }
    case 34: // UnregisterForChangeEvent -> TRUE
      g[CPU_RAX] = 1; return 1;
    default: return 0;
  }
}

// IXGameSaveImpl (local disk-backed versioned save containers & blobs under <temp_dir>/saves)

typedef struct {
  int in_use;
  uint64_t handle;
  char root[512];
} XgrGsProvider;

typedef struct {
  int in_use;
  uint64_t handle;
  char dir[640];
  char name[128];
} XgrGsContainer;

static XgrGsProvider  g_gs_prov[16];
static XgrGsContainer g_gs_cont[XGR_GS_MAX];
static XgrGsUpdate    g_gs_upd[XGR_GS_MAX];

static void xgr_gs_sanitize(const char *in, char *out, size_t cap) {
  size_t j = 0;
  for (size_t i = 0; in && in[i] && j + 1 < cap; i++) {
    char c = in[i];
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-')
      out[j++] = c;
    else
      out[j++] = '_';
  }
  out[j] = '\0';
}

static XgrGsProvider *xgr_gs_find_prov(uint64_t h) {
  for (int i = 0; i < 16; i++) if (g_gs_prov[i].in_use && g_gs_prov[i].handle == h) return &g_gs_prov[i];
  return NULL;
}
static XgrGsContainer *xgr_gs_find_cont(uint64_t h) {
  for (int i = 0; i < XGR_GS_MAX; i++) if (g_gs_cont[i].in_use && g_gs_cont[i].handle == h) return &g_gs_cont[i];
  return NULL;
}
static XgrGsUpdate *xgr_gs_find_upd(uint64_t h) {
  for (int i = 0; i < XGR_GS_MAX; i++) if (g_gs_upd[i].in_use && g_gs_upd[i].handle == h) return &g_gs_upd[i];
  return NULL;
}

static int xgr_gs_call_container_cb(XnRuntime *rt, uint64_t *g, uint64_t cb_va, uint64_t ctx_va,
                                    const XgrGsManifest *m) {
  if (!cb_va) return 0;
  HostRt *hrt = m30GlueHostRt(rt->glue);
  uint64_t old_rsp = g[CPU_RSP];
  uint64_t base_va = (old_rsp - 0x400ull) & ~15ull;
  uint64_t name_va = base_va + 64ull;
  uint64_t disp_va = base_va + 256ull;
  struct {
    uint64_t name;
    uint64_t display_name;
    uint32_t blob_count;
    uint32_t pad0;
    uint64_t total_size;
    int64_t  last_modified;
    uint8_t  needs_sync;
    uint8_t  pad1[7];
  } info;
  memset(&info, 0, sizeof info);
  info.name = name_va;
  info.display_name = disp_va;
  info.blob_count = m->nblobs;
  info.total_size = m->total_size;
  info.last_modified = m->mtime;
  info.needs_sync = 0;
  hostWrite(hrt, base_va, &info, sizeof info);
  hostWrite(hrt, name_va, m->cname, strlen(m->cname) + 1);
  hostWrite(hrt, disp_va, m->display, strlen(m->display) + 1);
  g[CPU_RSP] = base_va;
  uint64_t args[2] = {base_va, ctx_va}, ret = 0;
  rt_cpu_call(rt, hrt, cb_va, args, 2, &ret);
  g[CPU_RSP] = old_rsp;
  return (ret & 0xffu) != 0;
}

static int xgr_gs_call_blob_cb(XnRuntime *rt, uint64_t *g, uint64_t cb_va, uint64_t ctx_va,
                               const char *bname, uint32_t bsize) {
  if (!cb_va) return 0;
  HostRt *hrt = m30GlueHostRt(rt->glue);
  uint64_t old_rsp = g[CPU_RSP];
  uint64_t base_va = (old_rsp - 0x200ull) & ~15ull;
  uint64_t name_va = base_va + 32ull;
  struct {
    uint64_t name;
    uint32_t size;
    uint32_t pad;
  } info = {name_va, bsize, 0};
  hostWrite(hrt, base_va, &info, sizeof info);
  hostWrite(hrt, name_va, bname, strlen(bname) + 1);
  g[CPU_RSP] = base_va;
  uint64_t args[2] = {base_va, ctx_va}, ret = 0;
  rt_cpu_call(rt, hrt, cb_va, args, 2, &ret);
  g[CPU_RSP] = old_rsp;
  return (ret & 0xffu) != 0;
}

static uint32_t xgr_gs_pack_blobs(XnRuntime *rt, const char *cont_dir, uint64_t names_va, uint32_t req_count,
                                  uint64_t base_va, uint8_t **out_buf, size_t *out_len, uint32_t *out_count) {
  *out_buf = NULL; *out_len = 0; *out_count = 0;
  char vdir[768];
  XgrGsManifest *mp = calloc(1, sizeof *mp);
  if (!mp) return 0x8007000Eu;
  const int is = xgr_gs_find_latest_wait(cont_dir, vdir, sizeof vdir, mp);
  if (is < 0) rt_log("[SAVE] could not read a save: folder=%s: %s hr=0x%08x", cont_dir, strerror(errno), XGR_E_FAIL);
  if (is <= 0) { free(mp); return is < 0 ? XGR_E_FAIL : XGR_E_GS_BLOB_NOT_FND; }
  XgrGsManifest m = *mp;
  free(mp);

  uint32_t idx_list[XGR_GS_MAX_BLOBS];
  uint32_t nsel = 0;
  HostRt *hrt = m30GlueHostRt(rt->glue);
  if (names_va && req_count > 0) {
    if (req_count > XGR_GS_MAX_BLOBS) return XGR_E_INVALIDARG;
    for (uint32_t i = 0; i < req_count; i++) {
      uint64_t ptr_va = 0;
      if (hostRead(hrt, names_va + (uint64_t)i * 8ull, &ptr_va, 8) != 0 || !ptr_va) return XGR_E_INVALIDARG;
      char want[128] = {0};
      read_guest_cstr(rt, ptr_va, want, sizeof want);
      int found = -1;
      for (uint32_t j = 0; j < m.nblobs; j++) {
        if (strcmp(m.bnames[j], want) == 0) { found = (int)j; break; }
      }
      if (found < 0) return XGR_E_GS_BLOB_NOT_FND;
      idx_list[nsel++] = (uint32_t)found;
    }
  } else {
    for (uint32_t j = 0; j < m.nblobs; j++) idx_list[nsel++] = j;
  }

  size_t total = (size_t)nsel * 24u;
  for (uint32_t i = 0; i < nsel; i++) {
    uint32_t bi = idx_list[i];
    total += strlen(m.bnames[bi]) + 1u + (size_t)m.bsizes[bi];
  }
  uint8_t *buf = calloc(1, total ? total : 1);
  if (!buf) return 0x8007000Eu;

  size_t cur = (size_t)nsel * 24u;
  for (uint32_t i = 0; i < nsel; i++) {
    uint32_t bi = idx_list[i];
    size_t nlen = strlen(m.bnames[bi]) + 1u;
    uint64_t name_ptr = base_va + cur;
    memcpy(buf + cur, m.bnames[bi], nlen);
    cur += nlen;
    uint64_t data_ptr = base_va + cur;
    uint32_t bsz = m.bsizes[bi];
    if (bsz > 0) {
      char bpath[768];
      snprintf(bpath, sizeof bpath, "%s/%u", vdir, bi);
      const int bad = xgr_gs_load_wait(bpath, buf + cur, bsz);
      if (bad) {   // it was there a moment ago: not "no such blob"
        rt_log("[SAVE] could not read a save: blob=%s file=%s: %s hr=0x%08x", m.bnames[bi], bpath, bad > 0 ? strerror(bad) : "too short", XGR_E_FAIL);
        free(buf);
        return XGR_E_FAIL;
      }
      cur += bsz;
    }
    memcpy(buf + (size_t)i * 24u + 0u,  &name_ptr, 8);
    memcpy(buf + (size_t)i * 24u + 8u,  &bsz,      4);
    memcpy(buf + (size_t)i * 24u + 16u, &data_ptr, 8);
  }
  *out_buf = buf;
  *out_len = total;
  *out_count = nsel;
  return 0;
}

// The game's saves go to a thread of their own (xn_gamesave.h): writing them so that they survive an interruption takes 10 to 40 ms,
// which a frame must not wait for. [SAVE] begin and end; ms is the writing. Every version stays on the disk.
static void xgr_gs_told(XgrGsJob *j) {
  const XgrGsResult *r = &j->r;
  rt_log("[SAVE] end f3d=%llu name=%s version=%d bytes=%llu ms=%.1f failed=%d%s%s%s%s hr=0x%08x", (unsigned long long)xnProf3dFrame(), j->u.name,
         r->version, (unsigned long long)r->bytes, j->ms, j->hr != 0, j->hr ? " step=" : "", j->hr && r->step ? r->step : "", j->hr && r->err ? ": " : "",
         j->hr && r->err ? strerror(r->err) : "", j->hr);
  if (j->arg) xgr_async_finish((XnRuntime *)j->ctx, j->arg, j->hr, 0, 0, NULL, 0);
}

static void *xgr_gs_writer(void *arg) {
  pthread_cleanup_push(xgr_worker_cleanup, arg);
  xgr_gs_queue_run();
  pthread_cleanup_pop(1);
  return NULL;
}

static void rt_saves_finish(uint32_t ms) {   // every exit comes through here
  if (!xgr_gs_queue_finish(ms)) rt_log("[SAVE] not complete after %u ms at the end of the program: the save before stays the newest", ms);
}

// block_va 0: the blocking call, returns the save's result. Otherwise returns at once and the block gets the result.
static uint32_t xgr_gs_submit(XnRuntime *rt, uint64_t handle, uint64_t block_va, int async) {
  XgrAsyncBlock blk;
  if (async && (!block_va || hostRead(m30GlueHostRt(rt->glue), block_va, &blk, sizeof blk) != 0)) return XGR_E_INVALIDARG;
  const uint64_t f3d = xnProf3dFrame();
  int wait = !async;
  pthread_mutex_lock(&g_xgr_mu);
  const XgrGsUpdate *u = xgr_gs_find_upd(handle);
  XgrGsJob *j = u ? xgr_gs_job_new(u) : NULL;
  if (j && async) {
    XgrAsyncEntry *ae = xgr_async_find_or_alloc_locked(block_va, 1);
    if (ae) {
      xgr_async_clear_result(ae);
      ae->hr = XGR_E_PENDING;
      ae->completed = 0;
    } else {
      wait = 1;   // no room to say "pending"
    }
  }
  pthread_mutex_unlock(&g_xgr_mu);
  rt_log("[SAVE] begin f3d=%llu name=%s changes=%u%s", (unsigned long long)f3d, j ? j->u.name : "", j ? j->u.nchanges : 0, wait ? " waits" : "");
  if (!j) {
    const uint32_t hr = u ? 0x8007000Eu : XGR_E_INVALIDARG;
    rt_log("[SAVE] end f3d=%llu failed=1 step=%s hr=0x%08x", (unsigned long long)f3d, u ? "memory" : "no such update", hr);
    return async ? xgr_async_finish(rt, block_va, hr, 0, 0, NULL, 0) : hr;
  }
  j->told = xgr_gs_told;
  j->ctx = rt;
  j->arg = async ? block_va : 0;
  j->waited_for = wait;
  if (xgr_gs_queue_put(j)) {
    pthread_t t;
    int own = rt_bg_worker_try_enter(rt);
    if (own && pthread_create(&t, NULL, xgr_gs_writer, rt) != 0) { rt_bg_worker_leave(rt); own = 0; }
    if (own) pthread_detach(t);
    else xgr_gs_queue_run();   // no thread to be had, or the program is ending: here
  }
  const uint32_t hr = wait ? xgr_gs_queue_wait(j) : 0;
  return async ? 0 : hr;
}

static int xgr_handle_gamesave(XnRuntime *rt, uint32_t slot, uint64_t *g) {
  HostRt *hrt = m30GlueHostRt(rt->glue);
  switch (slot) {
    case 4: { // XGameSaveInitializeProviderAsync(this, user, configId, syncOnDemand, *async)
      uint64_t blk_va = xgr_stack_u64(rt, g[CPU_RSP], 5);
      uint64_t ph = 0;
      char root_path[512];
      snprintf(root_path, sizeof root_path, "%s/saves",
               rt->temp_dir ? rt->temp_dir : "data/t_drive");
      mkdir(root_path, 0755);
      pthread_mutex_lock(&g_xgr_mu);
      for (int i = 0; i < 16; i++) {
        if (!g_gs_prov[i].in_use) {
          g_gs_prov[i].in_use = 1;
          ph = g_gs_prov[i].handle = 0x4753500000000000ull + atomic_fetch_add(&g_xgr_token, 1);
          snprintf(g_gs_prov[i].root, sizeof g_gs_prov[i].root, "%s", root_path);
          break;
        }
      }
      pthread_mutex_unlock(&g_xgr_mu);
      rt_log("XGR IXGameSaveImpl::InitializeProviderAsync(async=0x%llx root='%s') -> handle=0x%llx",
             (unsigned long long)blk_va, root_path, (unsigned long long)ph);
      g[CPU_RAX] = (uint64_t)xgr_async_finish(rt, blk_va, ph ? 0 : 0x8007000Eu, 8, ph, &ph, 8);
      return 1;
    }
    case 5: { // XGameSaveInitializeProviderResult(this, *async, *outProv)
      g[CPU_RAX] = (uint64_t)xgr_async_result_u64(rt, g[CPU_RDX], g[CPU_R8]); return 1;
    }
    case 6: { // CloseProvider(this, prov)
      pthread_mutex_lock(&g_xgr_mu);
      XgrGsProvider *p = xgr_gs_find_prov(g[CPU_RDX]);
      if (p) p->in_use = 0;
      pthread_mutex_unlock(&g_xgr_mu);
      g[CPU_RAX] = 0; return 1;
    }
    case 8: { // GetRemainingQuotaAsync(this, prov, *async)
      uint64_t q = 256ull * 1024ull * 1024ull;
      g[CPU_RAX] = (uint64_t)xgr_async_finish(rt, g[CPU_R8], 0, 8, q, &q, 8);
      return 1;
    }
    case 9: { // GetRemainingQuotaResult(this, *async, *outQuota)
      uint64_t blk_va = g[CPU_RDX], out_va = g[CPU_R8];
      uint32_t hr = xgr_async_get_status(rt, blk_va, 1);
      if (hr == 0 && out_va) {
        int64_t q = 256ll * 1024ll * 1024ll;
        hostWrite(hrt, out_va, &q, 8);
      }
      g[CPU_RAX] = (uint64_t)hr; return 1;
    }
    case 11: { // DeleteContainerAsync(this, prov, name, *async)
      g[CPU_RAX] = (uint64_t)xgr_async_finish(rt, g[CPU_R9], 0, 0, 0, NULL, 0);
      return 1;
    }
    case 12: { // DeleteContainerResult(this, *async)
      g[CPU_RAX] = (uint64_t)xgr_async_get_status(rt, g[CPU_RDX], 1);
      return 1;
    }
    case 13:   // GetContainerInfo(this, prov, name, ctx, cb@stack5)
    case 14:   // EnumerateContainerInfo(this, prov, ctx, cb)
    case 15: { // EnumerateContainerInfoByName(this, prov, prefix, ctx, cb@stack5)
      char root[512] = {0};
      pthread_mutex_lock(&g_xgr_mu);
      XgrGsProvider *p = xgr_gs_find_prov(g[CPU_RDX]);
      if (p) snprintf(root, sizeof root, "%s", p->root);
      pthread_mutex_unlock(&g_xgr_mu);
      if (!root[0]) { g[CPU_RAX] = XGR_E_INVALIDARG; return 1; }
      char filter[128] = {0};
      uint64_t ctx_va = 0, cb_va = 0;
      if (slot == 14) {
        ctx_va = g[CPU_R8];
        cb_va  = g[CPU_R9];
      } else {
        if (g[CPU_R8]) read_guest_cstr(rt, g[CPU_R8], filter, sizeof filter);
        ctx_va = g[CPU_R9];
        cb_va  = xgr_stack_u64(rt, g[CPU_RSP], 5);
      }
      XgrGsManifest *found = calloc(XGR_GS_MAX, sizeof *found);
      uint32_t nfound = 0;
      const int bad = found ? xgr_gs_list_wait(root, filter, slot == 13, found, XGR_GS_MAX, &nfound) : ENOMEM;
      rt_log("XGR IXGameSaveImpl::%s(filter='%s') -> %u container(s)",
             slot == 13 ? "GetContainerInfo" : (slot == 14 ? "EnumerateContainerInfo" : "EnumerateContainerInfoByName"),
             filter, nfound);
      if (bad) {   // a list that may lack a save is not handed out as the whole one
        rt_log("[SAVE] could not list the saves: folder=%s: %s hr=0x%08x", root, strerror(bad), XGR_E_FAIL);
        free(found);
        g[CPU_RAX] = XGR_E_FAIL; return 1;
      }
      for (uint32_t i = 0; i < nfound; i++) {
        if (!xgr_gs_call_container_cb(rt, g, cb_va, ctx_va, &found[i])) break;
      }
      free(found);
      g[CPU_RAX] = 0; return 1;
    }
    case 16: { // CreateContainer(this, prov, name, *outCont)
      char cname[128] = {0}, safe[128] = {0};
      read_guest_cstr(rt, g[CPU_R8], cname, sizeof cname);
      xgr_gs_sanitize(cname, safe, sizeof safe);
      uint64_t ch = 0;
      char root[512] = {0}, dir[640] = {0};
      pthread_mutex_lock(&g_xgr_mu);
      XgrGsProvider *p = xgr_gs_find_prov(g[CPU_RDX]);
      if (p) snprintf(root, sizeof root, "%s", p->root);
      pthread_mutex_unlock(&g_xgr_mu);
      // Looked up without the lock: it may wait. Without an answer no container: a second folder for one that has saves would hide them.
      const int is = root[0] ? xgr_gs_find_container_dir_wait(root, cname, dir, sizeof dir) : 0;
      const int unread = is < 0 ? errno : 0;
      if (!is) snprintf(dir, sizeof dir, "%s/%s", root, safe[0] ? safe : "default");
      pthread_mutex_lock(&g_xgr_mu);
      if (!unread && xgr_gs_find_prov(g[CPU_RDX])) {   // the provider may have been closed meanwhile
        for (int i = 0; i < XGR_GS_MAX; i++) {
          if (!g_gs_cont[i].in_use) {
            g_gs_cont[i].in_use = 1;
            ch = g_gs_cont[i].handle = 0x4753430000000000ull + atomic_fetch_add(&g_xgr_token, 1);
            snprintf(g_gs_cont[i].name, sizeof g_gs_cont[i].name, "%s", cname);
            snprintf(g_gs_cont[i].dir, sizeof g_gs_cont[i].dir, "%s", dir);
            break;
          }
        }
      }
      pthread_mutex_unlock(&g_xgr_mu);
      if (unread) rt_log("[SAVE] could not look for the container: name=%s: %s hr=0x%08x", cname, strerror(unread), XGR_E_FAIL);
      if (g[CPU_R9]) hostWrite(hrt, g[CPU_R9], &ch, 8);
      g[CPU_RAX] = ch ? 0 : unread ? XGR_E_FAIL : XGR_E_INVALIDARG; return 1;
    }
    case 17: { // CloseContainer(this, cont)
      pthread_mutex_lock(&g_xgr_mu);
      XgrGsContainer *c = xgr_gs_find_cont(g[CPU_RDX]);
      if (c) c->in_use = 0;
      pthread_mutex_unlock(&g_xgr_mu);
      g[CPU_RAX] = 0; return 1;
    }
    case 18:   // EnumerateBlobInfo(this, cont, ctx, cb)
    case 19: { // EnumerateBlobInfoByName(this, cont, prefix, ctx, cb@stack5)
      char cdir[640] = {0};
      pthread_mutex_lock(&g_xgr_mu);
      XgrGsContainer *c = xgr_gs_find_cont(g[CPU_RDX]);
      if (c) snprintf(cdir, sizeof cdir, "%s", c->dir);
      pthread_mutex_unlock(&g_xgr_mu);
      if (!cdir[0]) { g[CPU_RAX] = XGR_E_INVALIDARG; return 1; }
      char prefix[128] = {0};
      uint64_t ctx_va = 0, cb_va = 0;
      if (slot == 18) {
        ctx_va = g[CPU_R8];
        cb_va  = g[CPU_R9];
      } else {
        if (g[CPU_R8]) read_guest_cstr(rt, g[CPU_R8], prefix, sizeof prefix);
        ctx_va = g[CPU_R9];
        cb_va  = xgr_stack_u64(rt, g[CPU_RSP], 5);
      }
      XgrGsManifest *m = calloc(1, sizeof *m);
      if (!m) errno = ENOMEM;
      const int is = m ? xgr_gs_find_latest_wait(cdir, NULL, 0, m) : -1;
      if (is < 0) rt_log("[SAVE] could not list the blobs: folder=%s: %s hr=0x%08x", cdir, strerror(errno), XGR_E_FAIL);
      if (is > 0) {
        for (uint32_t i = 0; i < m->nblobs; i++) {
          if (prefix[0] && strncmp(m->bnames[i], prefix, strlen(prefix)) != 0) continue;
          if (!xgr_gs_call_blob_cb(rt, g, cb_va, ctx_va, m->bnames[i], m->bsizes[i])) break;
        }
      }
      free(m);
      g[CPU_RAX] = is < 0 ? XGR_E_FAIL : 0; return 1;
    }
    case 20: { // ReadBlobData(this, cont, names, *count, bufSz@stack5, buf@stack6)
      char cdir[640] = {0}, cname[128] = {0};
      pthread_mutex_lock(&g_xgr_mu);
      XgrGsContainer *c = xgr_gs_find_cont(g[CPU_RDX]);
      if (c) { snprintf(cdir, sizeof cdir, "%s", c->dir); snprintf(cname, sizeof cname, "%s", c->name); }
      pthread_mutex_unlock(&g_xgr_mu);
      if (!cdir[0]) { g[CPU_RAX] = XGR_E_INVALIDARG; return 1; }
      uint32_t wanted = 0;
      if (g[CPU_R9]) hostRead(hrt, g[CPU_R9], &wanted, 4);
      uint64_t buf_sz = xgr_stack_u64(rt, g[CPU_RSP], 5);
      uint64_t buf_va = xgr_stack_u64(rt, g[CPU_RSP], 6);
      uint8_t *packed = NULL; size_t plen = 0; uint32_t pcnt = 0;
      uint32_t hr = xgr_gs_pack_blobs(rt, cdir, g[CPU_R8], wanted, buf_va, &packed, &plen, &pcnt);
      if (hr == 0) {
        if (!buf_va || buf_sz < plen) hr = XGR_E_GS_BUF_SMALL;
        else {
          if (plen) hostWrite(hrt, buf_va, packed, plen);
          if (g[CPU_R9]) hostWrite(hrt, g[CPU_R9], &pcnt, 4);
        }
        rt_log("XGR IXGameSaveImpl::ReadBlobData('%s', count=%u, bytes=%zu) -> 0x%08x", cname, pcnt, plen, hr);
      }
      free(packed);
      g[CPU_RAX] = (uint64_t)hr; return 1;
    }
    case 21: { // ReadBlobDataAsync(this, cont, names, count, *async@stack5)
      char cdir[640] = {0}, cname[128] = {0};
      pthread_mutex_lock(&g_xgr_mu);
      XgrGsContainer *c = xgr_gs_find_cont(g[CPU_RDX]);
      if (c) { snprintf(cdir, sizeof cdir, "%s", c->dir); snprintf(cname, sizeof cname, "%s", c->name); }
      pthread_mutex_unlock(&g_xgr_mu);
      uint64_t blk_va = xgr_stack_u64(rt, g[CPU_RSP], 5);
      if (!cdir[0]) {
        g[CPU_RAX] = (uint64_t)xgr_async_finish(rt, blk_va, XGR_E_INVALIDARG, 0, 0, NULL, 0);
        return 1;
      }
      uint8_t *packed = NULL; size_t plen = 0; uint32_t pcnt = 0;
      uint32_t hr = xgr_gs_pack_blobs(rt, cdir, g[CPU_R8], (uint32_t)g[CPU_R9], 0, &packed, &plen, &pcnt);
      rt_log("XGR IXGameSaveImpl::ReadBlobDataAsync('%s', count=%u, bytes=%zu) -> 0x%08x", cname, pcnt, plen, hr);
      g[CPU_RAX] = (uint64_t)xgr_async_finish_kept(rt, blk_va, hr, plen, (uint64_t)pcnt, packed, plen, 1);
      free(packed);
      return 1;
    }
    case 22: { // ReadBlobDataResult(this, *async, size, buf, *count@stack5)
      uint64_t blk_va = g[CPU_RDX], buf_sz = g[CPU_R8], buf_va = g[CPU_R9];
      uint64_t cnt_va = xgr_stack_u64(rt, g[CPU_RSP], 5);
      uint32_t hr = xgr_async_get_status(rt, blk_va, 1);
      if (hr == 0) {
        pthread_mutex_lock(&g_xgr_mu);
        XgrAsyncEntry *ae = xgr_async_find_or_alloc_locked(blk_va, 0);
        size_t rlen = ae ? ae->result_len : 0;
        uint32_t pcnt = ae ? (uint32_t)ae->result_u64 : 0;
        const int there = xgr_async_result_there_locked(rt, blk_va, ae);
        uint8_t *copy = NULL;
        if (ae && there && rlen > 0 && ae->result_buf && buf_va && buf_sz >= rlen) {
          copy = malloc(rlen);
          if (copy) { memcpy(copy, ae->result_buf, rlen); ae->unfetched = 0; }   // the bytes stay for a second fetch
        }
        pthread_mutex_unlock(&g_xgr_mu);
        if (!there) {   // never "success, 0 blobs": the game would take the save for empty
          hr = XGR_E_FAIL;
          rt_log("[SAVE] a read result was gone before it was fetched: async=0x%llx hr=0x%08x", (unsigned long long)blk_va, hr);
        } else if (rlen > 0 && (!buf_va || buf_sz < rlen)) {
          hr = XGR_E_GS_BUF_SMALL;
        } else if (rlen > 0 && !copy) {
          hr = 0x8007000Eu;
          rt_log("[SAVE] no memory to hand over a read result: bytes=%zu hr=0x%08x", rlen, hr);
        } else {
          if (copy) {
            for (uint32_t i = 0; i < pcnt; i++) {
              uint64_t p0 = 0, p1 = 0;
              memcpy(&p0, copy + (size_t)i * 24u + 0u,  8);
              memcpy(&p1, copy + (size_t)i * 24u + 16u, 8);
              p0 += buf_va;
              p1 += buf_va;
              memcpy(copy + (size_t)i * 24u + 0u,  &p0, 8);
              memcpy(copy + (size_t)i * 24u + 16u, &p1, 8);
            }
            hostWrite(hrt, buf_va, copy, rlen);
            free(copy);
          }
          if (cnt_va) hostWrite(hrt, cnt_va, &pcnt, 4);
        }
      }
      g[CPU_RAX] = (uint64_t)hr; return 1;
    }
    case 23: { // CreateUpdate(this, cont, displayName, *outUpd)
      char disp[128] = {0};
      if (g[CPU_R8]) read_guest_cstr(rt, g[CPU_R8], disp, sizeof disp);
      uint64_t uh = 0;
      pthread_mutex_lock(&g_xgr_mu);
      XgrGsContainer *c = xgr_gs_find_cont(g[CPU_RDX]);
      if (c) {
        for (int i = 0; i < XGR_GS_MAX; i++) {
          if (!g_gs_upd[i].in_use) {
            memset(&g_gs_upd[i], 0, sizeof g_gs_upd[i]);
            g_gs_upd[i].in_use = 1;
            uh = g_gs_upd[i].handle = 0x4753550000000000ull + atomic_fetch_add(&g_xgr_token, 1);
            snprintf(g_gs_upd[i].dir, sizeof g_gs_upd[i].dir, "%s", c->dir);
            snprintf(g_gs_upd[i].name, sizeof g_gs_upd[i].name, "%s", c->name);
            snprintf(g_gs_upd[i].display, sizeof g_gs_upd[i].display, "%s", disp);
            break;
          }
        }
      }
      pthread_mutex_unlock(&g_xgr_mu);
      if (g[CPU_R9]) hostWrite(hrt, g[CPU_R9], &uh, 8);
      g[CPU_RAX] = uh ? 0 : XGR_E_INVALIDARG; return 1;
    }
    case 24: { // CloseUpdate(this, upd)
      pthread_mutex_lock(&g_xgr_mu);
      XgrGsUpdate *u = xgr_gs_find_upd(g[CPU_RDX]);
      if (u) {
        for (uint32_t i = 0; i < u->nchanges; i++) free(u->changes[i].data);
        memset(u, 0, sizeof *u);
      }
      pthread_mutex_unlock(&g_xgr_mu);
      g[CPU_RAX] = 0; return 1;
    }
    case 25: { // SubmitBlobWrite(this, upd, name, data, size@stack5)
      char bname[128] = {0};
      read_guest_cstr(rt, g[CPU_R8], bname, sizeof bname);
      uint64_t data_va = g[CPU_R9];
      uint64_t sz = xgr_stack_u64(rt, g[CPU_RSP], 5);
      const int big = sz > 16ull * 1024ull * 1024ull;
      uint8_t *tmp = (sz > 0 && !big) ? malloc((size_t)sz) : NULL;
      int ok = (sz == 0) || (tmp && data_va && hostRead(hrt, data_va, tmp, (size_t)sz) == 0);
      uint32_t hr = XGR_E_INVALIDARG;
      pthread_mutex_lock(&g_xgr_mu);
      XgrGsUpdate *u = xgr_gs_find_upd(g[CPU_RDX]);
      if (u && ok && bname[0] && u->nchanges < XGR_GS_MAX_BLOBS) {
        XgrGsChange *ch = &u->changes[u->nchanges++];
        snprintf(ch->name, sizeof ch->name, "%s", bname);
        ch->data = tmp;
        ch->size = (size_t)sz;
        ch->is_delete = 0;
        tmp = NULL;
        hr = 0;
      } else if (u) {   // the save would lack this blob: the update must not be written
        const int full = ok && bname[0];
        u->bad = big || full ? EFBIG : EINVAL;
        if (big || full) hr = XGR_E_GS_TOO_BIG;
      }
      pthread_mutex_unlock(&g_xgr_mu);
      free(tmp);
      if (hr) rt_log("[SAVE] a write was refused: blob=%s bytes=%llu hr=0x%08x", bname, (unsigned long long)sz, hr);
      g[CPU_RAX] = (uint64_t)hr; return 1;
    }
    case 26: { // SubmitBlobDelete(this, upd, name)
      char bname[128] = {0};
      read_guest_cstr(rt, g[CPU_R8], bname, sizeof bname);
      uint32_t hr = XGR_E_INVALIDARG;
      pthread_mutex_lock(&g_xgr_mu);
      XgrGsUpdate *u = xgr_gs_find_upd(g[CPU_RDX]);
      if (u && bname[0] && u->nchanges < XGR_GS_MAX_BLOBS) {
        XgrGsChange *ch = &u->changes[u->nchanges++];
        snprintf(ch->name, sizeof ch->name, "%s", bname);
        ch->data = NULL;
        ch->size = 0;
        ch->is_delete = 1;
        hr = 0;
      } else if (u) {
        u->bad = bname[0] ? EFBIG : EINVAL;
        if (bname[0]) hr = XGR_E_GS_TOO_BIG;
      }
      pthread_mutex_unlock(&g_xgr_mu);
      if (hr) rt_log("[SAVE] a delete was refused: blob=%s hr=0x%08x", bname, hr);
      g[CPU_RAX] = (uint64_t)hr; return 1;
    }
    case 27: // SubmitUpdate (blocking)
      g[CPU_RAX] = (uint64_t)xgr_gs_submit(rt, g[CPU_RDX], 0, 0); return 1;
    case 28: // SubmitUpdateAsync(this, upd, *async)
      g[CPU_RAX] = (uint64_t)xgr_gs_submit(rt, g[CPU_RDX], g[CPU_R8], 1);
      return 1;
    case 29: { // SubmitUpdateResult(this, *async)
      g[CPU_RAX] = (uint64_t)xgr_async_get_status(rt, g[CPU_RDX], 1);
      return 1;
    }
    default: return 0;
  }
}

// IXPackageImpl (af406016-... / 0b9d556e-...)
#define XGR_PKG_ID       "00000001"
#define XGR_PKG_MON      0x504b4d0000000001ull
#define XGR_E_NO_PACKAGE 0x89245208u

static int xgr_handle_package(XnRuntime *rt, uint32_t slot, uint64_t *g) {
  HostRt *hrt = m30GlueHostRt(rt->glue);
  switch (slot) {
    case 3: { // GetCurrentProcessPackageIdentifier(this, size, buf)
      size_t need = strlen(XGR_PKG_ID) + 1;
      if (!g[CPU_R8] || g[CPU_RDX] < need) { g[CPU_RAX] = XGR_E_BUF_TOO_SMALL; return 1; }
      hostWrite(hrt, g[CPU_R8], XGR_PKG_ID, need);
      g[CPU_RAX] = 0; return 1;
    }
    case 4: // IsPackagedProcess -> TRUE
      g[CPU_RAX] = 1; return 1;
    case 5: { // CreateInstallationMonitor(this, id, selCnt, sels, interval, q, *outMon)
      uint64_t out_va = xgr_stack_u64(rt, g[CPU_RSP], 7);
      uint64_t mh = XGR_PKG_MON;
      if (out_va) hostWrite(hrt, out_va, &mh, 8);
      g[CPU_RAX] = 0; return 1;
    }
    case 6: // CloseInstallationMonitor
      g[CPU_RAX] = 0; return 1;
    case 7: { // GetInstallationProgress(this, mon, *outProgress)
      struct { uint64_t total, installed, launch; uint8_t launchable, completed, pad[6]; } prog = {
        .total = 100ull * 1024ull * 1024ull * 1024ull,
        .installed = 100ull * 1024ull * 1024ull * 1024ull,
        .launch = 100ull * 1024ull * 1024ull * 1024ull,
        .launchable = 1, .completed = 1,
      };
      if (g[CPU_R8]) hostWrite(hrt, g[CPU_R8], &prog, sizeof prog);
      g[CPU_RAX] = 0; return 1;
    }
    case 9: { // RegisterInstallationProgressChanged(this, mon, ctx, cb, *token@stack5)
      uint64_t tok_va = xgr_stack_u64(rt, g[CPU_RSP], 5);
      uint64_t tok = 0x504b000000000000ull + atomic_fetch_add(&g_xgr_token, 1);
      if (tok_va) hostWrite(hrt, tok_va, &tok, 8);
      g[CPU_RAX] = 0; return 1;
    }
    case 10: // UnregisterInstallationProgressChanged -> TRUE
      g[CPU_RAX] = 1; return 1;
    case 12: { // FindChunkAvailability(this, id, selCnt, sels, *outAvail@stack5) -> 0 (Ready)
      uint64_t out_va = xgr_stack_u64(rt, g[CPU_RSP], 5);
      uint32_t avail = 0;
      if (out_va) hostWrite(hrt, out_va, &avail, 4);
      g[CPU_RAX] = 0; return 1;
    }
    case 14: // ChangeChunkInstallOrder -> S_OK
      g[CPU_RAX] = 0; return 1;
    case 16: { // InstallChunksAsync(this, id, cnt, sels, interval, suppress, *async@stack7)
      uint64_t blk_va = xgr_stack_u64(rt, g[CPU_RSP], 7);
      uint64_t mh = XGR_PKG_MON;
      g[CPU_RAX] = (uint64_t)xgr_async_finish(rt, blk_va, 0, 8, mh, &mh, 8);
      return 1;
    }
    case 17: { // InstallChunksResult(this, *async, *outMon)
      uint64_t blk_va = g[CPU_RDX], out_va = g[CPU_R8];
      uint32_t hr = xgr_async_get_status(rt, blk_va, 1);
      if (hr == 0 && out_va) {
        uint64_t mh = XGR_PKG_MON;
        hostWrite(hrt, out_va, &mh, 8);
      }
      g[CPU_RAX] = (uint64_t)hr; return 1;
    }
    case 37: { // MountWithUiAsync(this, id, *async)
      g[CPU_RAX] = (uint64_t)xgr_async_finish(rt, g[CPU_R8], XGR_E_NO_PACKAGE, 0, 0, NULL, 0);
      return 1;
    }
    case 38: { // MountWithUiResult(this, *async, *outMount)
      g[CPU_RAX] = (uint64_t)xgr_async_get_status(rt, g[CPU_RDX], 1);
      return 1;
    }
    case 39: // EnumeratePackages -> S_OK (0 DLCs)
      g[CPU_RAX] = 0; return 1;
    default: return 0;
  }
}

// IXStoreImpl (0dd112ac-... / b09d803c-... / 2d42fea5-...)
#define XGR_STORE_CTX     0x5354430000000001ull
#define XGR_STORE_QUERY   0x5354510000000001ull
#define XGR_STORE_VALID   0x53544c0000000001ull
#define XGR_STORE_INVALID 0x53544c0000000002ull
#define XGR_E_STORE_NET   0x89245301u

typedef struct {
  char sku_store_id[18];
  uint8_t is_active;
  uint8_t is_trial_owned_by_this_user;
  uint8_t is_disc_license;
  uint8_t is_trial;
  uint32_t trial_seconds_remaining;
  char trial_unique_id[64];
  int64_t expiration;
} XgrStoreGameLicense;

static int xgr_handle_store(XnRuntime *rt, uint32_t slot, uint64_t *g) {
  HostRt *hrt = m30GlueHostRt(rt->glue);
  switch (slot) {
    case 3: { // XStoreCreateContext(this, user, *outCtx)
      uint64_t ctx_h = XGR_STORE_CTX;
      if (g[CPU_R8]) hostWrite(hrt, g[CPU_R8], &ctx_h, 8);
      rt_log("XGR IXStoreImpl::CreateContext -> S_OK ctx=0x%llx", (unsigned long long)ctx_h);
      g[CPU_RAX] = 0; return 1;
    }
    case 4:  // CloseContext
    case 19: // CloseProductsQueryHandle
    case 23: // CloseLicenseHandle
      g[CPU_RAX] = 0; return 1;
    case 5: { // QueryAssociatedProductsAsync(this, ctx, kinds, maxPerPage, *async)
      uint64_t blk_va = xgr_stack_u64(rt, g[CPU_RSP], 5);
      g[CPU_RAX] = (uint64_t)xgr_async_finish(rt, blk_va, XGR_E_STORE_NET, 0, 0, NULL, 0);
      return 1;
    }
    case 9: { // QueryEntitledProductsAsync(this, ctx, kinds, maxPerPage, *async) -> empty query
      uint64_t blk_va = xgr_stack_u64(rt, g[CPU_RSP], 5);
      uint64_t qh = XGR_STORE_QUERY;
      g[CPU_RAX] = (uint64_t)xgr_async_finish(rt, blk_va, 0, 8, qh, &qh, 8);
      return 1;
    }
    case 6: case 10: case 18: { // QueryProductsResult(this, *async, *outQuery)
      uint64_t blk_va = g[CPU_RDX], out_va = g[CPU_R8];
      uint32_t hr = xgr_async_get_status(rt, blk_va, 1);
      if (hr == 0 && out_va) {
        uint64_t qh = XGR_STORE_QUERY;
        hostWrite(hrt, out_va, &qh, 8);
      }
      g[CPU_RAX] = (uint64_t)hr; return 1;
    }
    case 15: // EnumerateProductsQuery -> S_OK (empty)
      g[CPU_RAX] = 0; return 1;
    case 16: // ProductsQueryHasMorePages -> FALSE
      g[CPU_RAX] = 0; return 1;
    case 17: { // ProductsQueryNextPageAsync(this, query, *async)
      g[CPU_RAX] = (uint64_t)xgr_async_finish(rt, g[CPU_R8], 0x8000000Eu, 0, 0, NULL, 0);
      return 1;
    }
    case 20: { // AcquireLicenseForPackageAsync(this, ctx, pkgId, *async)
      char pkg[64] = {0};
      read_guest_cstr(rt, g[CPU_R8], pkg, sizeof pkg);
      uint64_t lh = (strcmp(pkg, XGR_PKG_ID) == 0) ? XGR_STORE_VALID : XGR_STORE_INVALID;
      g[CPU_RAX] = (uint64_t)xgr_async_finish(rt, g[CPU_R9], 0, 8, lh, &lh, 8);
      return 1;
    }
    case 71: { // AcquireLicenseForDurablesAsync(this, ctx, storeId, *async)
      uint64_t lh = XGR_STORE_INVALID;
      g[CPU_RAX] = (uint64_t)xgr_async_finish(rt, g[CPU_R9], 0, 8, lh, &lh, 8);
      return 1;
    }
    case 21: case 72: { // AcquireLicenseResult(this, *async, *outLic)
      g[CPU_RAX] = (uint64_t)xgr_async_result_u64(rt, g[CPU_RDX], g[CPU_R8]); return 1;
    }
    case 22: // IsLicenseValid(this, lic) -> BOOL
      g[CPU_RAX] = (g[CPU_RDX] == XGR_STORE_VALID) ? 1 : 0; return 1;
    case 28: { // QueryGameLicenseAsync(this, ctx, *async) -> active full game license
      XgrStoreGameLicense lic;
      memset(&lic, 0, sizeof lic);
      snprintf(lic.sku_store_id, sizeof lic.sku_store_id, "9N0000000000/0010");
      lic.is_active = 1;
      rt_log("XGR IXStoreImpl::QueryGameLicenseAsync(async=0x%llx) -> active full license",
             (unsigned long long)g[CPU_R8]);
      g[CPU_RAX] = (uint64_t)xgr_async_finish(rt, g[CPU_R8], 0, sizeof lic, 0, &lic, sizeof lic);
      return 1;
    }
    case 29: { // QueryGameLicenseResult(this, *async, *outLic)
      uint64_t blk_va = g[CPU_RDX], out_va = g[CPU_R8];
      uint32_t hr = xgr_async_get_status(rt, blk_va, 1);
      if (hr == 0 && out_va) {
        XgrStoreGameLicense lic;
        memset(&lic, 0, sizeof lic);
        snprintf(lic.sku_store_id, sizeof lic.sku_store_id, "9N0000000000/0010");
        lic.is_active = 1;
        hostWrite(hrt, out_va, &lic, sizeof lic);
      }
      g[CPU_RAX] = (uint64_t)hr; return 1;
    }
    case 66: // RegisterGameLicenseChanged(this, ctx, q, cbCtx, cb, *token)
    case 68: { // RegisterPackageLicenseLost(this, lic, q, cbCtx, cb, *token)
      uint64_t tok_va = xgr_stack_u64(rt, g[CPU_RSP], 6);
      uint64_t tok = 0x5354000000000000ull + atomic_fetch_add(&g_xgr_token, 1);
      if (tok_va) hostWrite(hrt, tok_va, &tok, 8);
      g[CPU_RAX] = 0; return 1;
    }
    case 67: // UnregisterGameLicenseChanged -> TRUE
    case 69: // UnregisterPackageLicenseLost -> TRUE
      g[CPU_RAX] = 1; return 1;
    default: return 0;
  }
}
