// Definitions shared by os_win32_io.c and os_win32_thread.c.
#ifndef OS_WIN32_INTERNAL_H
#define OS_WIN32_INTERNAL_H

#include "xn_waketrace.h"
#include "os_win32_io.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>

#define OS_WIN32_MAX_HANDLES   4096u
#define OS_WIN32_PATH_MAX      1024u
#define OS_STATUS_PENDING      0x00000103ull
#define OS_STATUS_CANCELLED    0xC0000120ull

static inline OsFileTime timespec_to_filetime(struct timespec ts) {
  uint64_t ticks = 116444736000000000ull + (uint64_t)ts.tv_sec * 10000000ull + (uint64_t)(ts.tv_nsec / 100);
  return (OsFileTime){(OS_DWORD)ticks, (OS_DWORD)(ticks >> 32)};
}

typedef enum {
  OS_HT_NONE = 0,
  OS_HT_FILE = 1,
  OS_HT_FIND = 2,
  OS_HT_EVENT = 3,
  OS_HT_MUTEX = 4,
  OS_HT_SEMAPHORE = 5,
  OS_HT_THREAD = 6,
  OS_HT_TIMER = 7
} OsHandleType;

typedef struct OsWaiter {
  pthread_cond_t cond;
  // What the call waits for, so that the thread that sets an object can take it for the sleeper at that moment. Protected by rt->wait_lock.
  struct OsKernelObj *const *objs;
  uint32_t count, tid;
  int all;
  int served;        // it has got what it waited for, and result says what: nothing that happens to the objects afterwards takes it back
  uint32_t result;
} OsWaiter;

typedef struct OsWaitLink {
  OsWaiter *waiter;
  struct OsWaitLink *prev;
  struct OsWaitLink *next;
} OsWaitLink;

typedef struct OsKernelObj {
  OsHandleType type;
  uint32_t refcount;
  void (*destroy)(OsWin32Runtime *rt, struct OsKernelObj *obj);
  OsWaitLink *waiters; // Protected by rt->wait_lock
  XnWtWaker wk;        // The same: who last made it ready while somebody waited (xn_waketrace.h). An event or semaphore: before the change of st
  _Alignas(8) _Atomic uint64_t st;   // Events and semaphores: value and sleepers ("Events and semaphores without a lock" in os_win32_thread.c)
} OsKernelObj;

typedef struct {
  OsKernelObj *obj;
  uint32_t gen;
} OsHandleSlot;

typedef struct {
  OsKernelObj base;
  int manual_reset;
  // For hang dumps, for reading only: how many times osSetEvent ran, when it last ran (osNowMonotonicNs), and the host return address of its caller
  // (dladdr names the producer subsystem).
  _Atomic uint64_t set_n, set_ns;
  void *_Atomic set_ra;
  uint64_t set_up_ns;  // XNATIVE_GAP_DIAG only: last osSetEvent on CLOCK_UPTIME_RAW (the PASS_PROF clock); else 0
} OsEventObj;

typedef struct {
  OsKernelObj base;
  uint32_t owner_tid;
  uint32_t recursion;
  int abandoned;
} OsMutexObj;

typedef struct {
  OsKernelObj base;
  int32_t max_count;
} OsSemObj;

typedef struct OsTimerObj {
  OsKernelObj base;
  int manual_reset;
  int signaled;
  int armed;
  uint64_t due_ns;
  uint32_t period_ms;
  struct OsTimerObj *t_next;
} OsTimerObj;

typedef struct OsThreadObj {
  OsKernelObj base;
  pthread_t pt;
  int pt_valid;
  int joined;
  uint32_t tid;
  int exited;
  int suspend_count;
  int started;
  int priority;
  uint64_t affinity_mask;
  OsGroupAffinity group_affinity;
  OsProcessorNumber ideal_proc;
  OsThreadStartFn start_fn;
  void *start_param;
  OsWin32Runtime *rt;
  OsTlsThreadState *tls_state;
  uint64_t guest_stack_va;
  uint64_t guest_stack_bytes;   // until the thread runs: the size asked for; then all of it, with the gap
  uint64_t guest_stack_low;     // the lowest address the thread may use
  bool stack_is_all;
  pthread_mutex_t susp_mtx;
  pthread_cond_t susp_cond;
  struct OsThreadObj *all_next;
} OsThreadObj;

typedef struct OsAsyncIoReq OsAsyncIoReq;

typedef struct {
  OsKernelObj base;
  int fd;
  uint32_t access;
  uint32_t flags;
  uint64_t pos;
  pthread_mutex_t io_lock;
  char host_path[OS_WIN32_PATH_MAX];
  int delete_on_close;
  int overlapped_mode;
  int io_signaled; // Protected by rt->wait_lock
} OsFileObj;

typedef struct {
  OsKernelObj base;
  char **entries;
  size_t count;
  size_t index;
  char dir_host[OS_WIN32_PATH_MAX];
} OsFindObj;

struct OsWin32Runtime {
  // VFS drive roots (NUL or resolved realpath strings)
  char drive_g[OS_WIN32_PATH_MAX];
  char drive_t[OS_WIN32_PATH_MAX];
  char drive_d[OS_WIN32_PATH_MAX];
  char drive_c[OS_WIN32_PATH_MAX];

  // Optional OsSpace & TLS registry for guest threads
  OsSpace *space;
  OsTlsRegistry *tls_reg;
  pthread_mutex_t space_lock;

  // Unified handle table
  pthread_mutex_t handle_lock;
  OsHandleSlot handles[OS_WIN32_MAX_HANDLES];
  uint32_t next_slot_hint;

  // Global wait coordinator (WaitForMultipleObjects without polling)
  pthread_mutex_t wait_lock;
  pthread_cond_t timer_cond;
  OsTimerObj *timer_list;
  pthread_t timer_thread;
  int timer_started;
  int timer_shutdown;

  // Live thread list (for OpenThread & cleanup)
  pthread_mutex_t thread_list_lock;
  pthread_cond_t live_threads_cv;
  OsThreadObj *thread_list;
  uint32_t live_guest_threads;
  int threads_closed;

  // Async OVERLAPPED I/O kqueue worker pool
  int aio_kq;
  pthread_mutex_t aio_lock;
  pthread_cond_t aio_done_cond;
  OsAsyncIoReq *aio_head;
  OsAsyncIoReq *aio_tail;
  uint32_t aio_nworkers;
  pthread_t *aio_workers;
  int aio_shutdown;

  // Default Win32 Threadpool
  OsTpPool *default_pool;
  uint32_t default_tp_workers;
};

// Handle table helpers (implemented in os_win32_io.c)
OS_HANDLE osHandleAlloc(OsWin32Runtime *rt, OsKernelObj *obj);
OsKernelObj *osHandleAcquire(OsWin32Runtime *rt, OS_HANDLE h, OsHandleType req_type);
int osObjTryRetain(OsWin32Runtime *rt, OsKernelObj *obj);   // for an object found in a list and not by a handle: 0 when its last reference is gone and somebody is taking it down
void osObjRelease(OsWin32Runtime *rt, OsKernelObj *obj);

// Wait coordinator helpers (implemented in os_win32_thread.c)
uint64_t osNowMonotonicNs(void);
void osWaitWakeAllLocked(OsKernelObj *obj);
void osWaitStampLocked(OsKernelObj *obj);   // before the change that makes obj ready
void osWin32ThreadSubsystemInit(OsWin32Runtime *rt);
void osWin32ThreadSubsystemShutdown(OsWin32Runtime *rt);
void osWin32CloseThreads(OsWin32Runtime *rt);
int osWin32DrainThreads(OsWin32Runtime *rt, uint64_t timeout_ms);

#endif
