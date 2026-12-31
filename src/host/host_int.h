// What the files of the host runtime share.
#ifndef HOST_INT_H
#define HOST_INT_H
#include "xn_waketrace.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "host_rt.h"

typedef struct { const char *dll, *name; HostFn fn; uint32_t flags; const char *milestone; } HostDef; // dll: the family
typedef struct { const char *dll, *name; uint32_t ordinal; } HostCensusRow;
#define D(dll, name, fn) {dll, name, fn, 0, NULL}

enum { HT_TLS = 1088, HT_BLOCK = 2048 };
// Offsets in a thread's title-memory block
enum { HB_ERRNO = 0, HB_EXC = 8, HB_CTX = 16, HB_TM = 32, HB_STRERROR = 96, HB_SMALL = 512 };
struct HostThread {
  HostRt *rt; HostThread *next;
  uint32_t tid, last_error, com; int uncaught;
  uint64_t block, strtok, stack_lo, stack_hi, rand, handle, thread_exit_cb;
  uint64_t tls[HT_TLS];
  void *scratch[4]; size_t scratch_n[4];
};
struct HostCall {
  HostRt *rt; HostThread *t; HostRegs *r; const HostThunkEntry *e;
  HostOutcome st; const uint64_t *spill; // spill: the arguments of a host-made call, instead of the title's stack
};
typedef struct { uint64_t key, val; } HostKV;
typedef struct { uint64_t base, bytes; uint32_t rights; int phys; } HostRegion;
typedef struct { int kind; _Atomic int refs; int manual, signaled, count, max; uint32_t owner; int rec, fd, alg, append; uint32_t tid, code; int started, suspended, prio; pthread_t th; HostRt *rt; uint64_t start, arg, stack; } HostObj;
typedef struct HostWaiter HostWaiter;
enum { HOST_SHARDS = 64, HOST_FILES = 512, HOST_HANDLES = 65536, HOST_FDS = 256, HOST_CLASSES = 40 };
typedef struct { uint64_t va; FILE *f; int used, text, owned; pthread_mutex_t mu; int cr; } HostFile;
typedef struct { uint64_t base, bytes; uint32_t cls, used, slots; uint8_t *live; } HostSpan;
struct HostRt {
  HostOptions o; HostRegistry *reg; pthread_key_t key; pthread_mutex_t mu; // mu: threads, handles, regions, files, misc
  HostThread *threads; _Atomic uint32_t next_tid;
  // heap
  pthread_mutex_t heap_mu; uint64_t arena, arena_end; HostSpan *span; uint32_t nspan, cspan; HostKV *spanmap; uint32_t cmap, nmap;
  uint64_t *freelist[HOST_CLASSES]; uint32_t nfree[HOST_CLASSES], cfree[HOST_CLASSES]; uint64_t *arenas; uint32_t narenas, carenas;
  // memory regions of VirtualAlloc and XMem
  HostRegion *region; uint32_t nregion, cregion; pthread_mutex_t region_mu; _Atomic uint64_t phys_pages;
  // waits
  pthread_mutex_t wait_mu; pthread_cond_t wait_cv; HostObj **obj; uint32_t nobj;
  struct { pthread_mutex_t mu; pthread_cond_t cv; HostWaiter *head; uint32_t nwait; uint64_t wk_va; XnWtWaker wk; } shard[HOST_SHARDS]; // nwait on: xn_waketrace.h
  pthread_mutex_t locale_mu[8];
  // crt
  HostFile file[HOST_FILES]; int fd[HOST_FDS]; uint8_t fd_text[HOST_FDS]; uint64_t fds_init;
  uint64_t *atexit; uint32_t natexit, catexit; uint64_t *quick; uint32_t nquick, cquick;
  uint64_t argc_va, argv_va, cmd_va, cmdw_va, commode_va, lconv_va, invalid_handler, math_handler, purecall; uint32_t fmode, app_type, new_mode;
  uint64_t unhandled_filter, veh[64]; uint32_t nveh; uint8_t tls_used[HT_TLS];
  // data exports and C++ objects
  uint64_t data, data_bytes, data_used; uint64_t global_locale, classic_locale; uint32_t disabled_thread_calls;
  uint64_t thrown[16]; uint64_t errmap[256];
  void *msvc;
  _Atomic int exiting;
};
extern const HostCensusRow host_census[]; extern const uint32_t host_census_n;
extern const HostDef host_xmem_defs[], host_xg_defs[], host_ucrt_defs[], host_stdio_defs[], host_vcrt_defs[], host_msvcp_defs[], host_win32_defs[], host_sync_defs[];
extern const struct HostTier { const char *family, *tier, *milestone; } host_tiers[];
const struct HostTier *hostTierOf(const char *dll);
const char *hostFamily(const char *dll, char lower[96]);
uint64_t hostThunk(HostRt *, const char *family, const char *name);

// The call. Arguments 0..3 are in registers, the rest in the caller's frame above the 32 shadow bytes.
uint64_t hostArg(HostCall *, int i);
static inline uint32_t argU(HostCall *c, int i) { return (uint32_t)hostArg(c, i); }
static inline int32_t argI(HostCall *c, int i) { return (int32_t)hostArg(c, i); }
double hostArgD(HostCall *, int i);
float hostArgF(HostCall *, int i);
static inline void ret(HostCall *c, uint64_t v) { c->r->gpr[0] = v; }
static inline void ret32(HostCall *c, uint32_t v) { c->r->gpr[0] = v; }
static inline void retD(HostCall *c, double v) { memcpy(&c->r->xmm[0][0], &v, 8); c->r->xmm[0][1] = 0; }
static inline void retF(HostCall *c, float v) { c->r->xmm[0][0] = 0; memcpy(&c->r->xmm[0][0], &v, 4); c->r->xmm[0][1] = 0; }
void hostTrap(HostCall *, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void hostFaultAt(HostCall *, uint64_t va, uint64_t bytes, int write);
void hostTrapFn(HostCall *);            // the fn of a TRAP_UNIMPL entry
void hostExit(HostCall *, const char *kind, int code, const char *detail);
uint64_t hostCallGuest(HostCall *, uint64_t va, const uint64_t *args, int n); // 0 if it stopped; then c->st is set
HostThread *hostSelf(HostRt *);
static inline bool ok(const HostCall *c) { return c->st == HOST_RET; }

// Title memory. A failed access faults the call, reads as zero, and writes nothing more.
bool gread(HostCall *, uint64_t va, void *, uint64_t n);
bool gwrite(HostCall *, uint64_t va, const void *, uint64_t n);
bool gcopy(HostCall *, uint64_t dst, uint64_t src, uint64_t n); // memmove
bool gfill(HostCall *, uint64_t va, uint8_t v, uint64_t n);
uint8_t g8(HostCall *, uint64_t); uint16_t g16(HostCall *, uint64_t); uint32_t g32(HostCall *, uint64_t); uint64_t g64(HostCall *, uint64_t);
void p8(HostCall *, uint64_t, uint8_t); void p16(HostCall *, uint64_t, uint16_t); void p32(HostCall *, uint64_t, uint32_t); void p64(HostCall *, uint64_t, uint64_t);
// Terminated strings, copied to a per-thread buffer (slot 0..3), terminated. *n: without the terminator. max: stop there if sooner.
const char *gstr(HostCall *, int slot, uint64_t va, uint64_t max, uint64_t *n);
const uint16_t *gwstr(HostCall *, int slot, uint64_t va, uint64_t max, uint64_t *n);
void *hostScratch(HostThread *, int slot, size_t bytes);
int hostAcc(HostRt *, uint64_t va, void *buf, uint64_t n, int write, uint64_t *bad);
uint64_t gdup(HostCall *, const void *, uint64_t n); // a copy on the title's heap
uint64_t hostRealloc(HostRt *, uint64_t va, uint64_t n);
int64_t hostSize(HostRt *, uint64_t va); // -1: not a block
int hostHeapInit(HostRt *); void hostHeapDone(HostRt *);
uint64_t hostData(HostRt *, uint64_t bytes, uint64_t align); // static title memory

// UTF
size_t utf8to16(const char *, size_t n, uint16_t *out, size_t cap, bool *bad); // units needed; stores up to cap
size_t utf16to8(const uint16_t *, size_t n, char *out, size_t cap, bool *bad);

// Shared pieces
void setErrno(HostCall *, int); int msErrno(int host_errno); void setWinErr(HostCall *, uint32_t); uint32_t winErr(int host_errno);
void invalidParam(HostCall *, int err);
char *hostPath(HostCall *, const char *utf8); // malloc'd host path, or NULL with the call trapped or errno ENOENT
char *hostPathW(HostCall *, uint64_t va); char *hostPathA(HostCall *, uint64_t va);
typedef struct { char *p; size_t n, cap; bool wide, failed; } HostOut; // formatted output, in the target's units
bool hostFormat(HostCall *, HostOut *, const uint16_t *fmt, size_t n, bool wide, uint64_t va_list);
HostFile *hostFileOf(HostCall *, uint64_t va); uint64_t hostFileAdd(HostCall *, FILE *, int text, int owned); int hostFputc(HostFile *, int ch);
uint64_t hostFopen(HostCall *, char *host_path, const char *mode); int hostFgetc(HostFile *);
void hostRunAtexit(HostCall *);
void hostRaise(HostCall *, uint32_t code, uint32_t flags, uint32_t n, const uint64_t *params);
enum { THROW_LENGTH, THROW_RANGE, THROW_INVALID_ARG, THROW_RUNTIME, THROW_BAD_ALLOC, THROW_BAD_FUNCTION, THROW_BAD_CAST, THROW_IOS_FAILURE, THROW_SYSTEM, THROW_RTTI, THROW_KINDS };
void hostThrow(HostCall *, int kind, const char *what, int code);
int hostMsvcInit(HostRt *); void hostMsvcDone(HostRt *);
int hostData_resolve(HostRt *, const char *name, uint64_t *va); // MSVCP140 data exports
void hostCrtInit(HostRt *); void hostCrtDone(HostRt *); void hostSyncInit(HostRt *); void hostSyncDone(HostRt *);
uint64_t hostQpc(void); uint64_t hostFiletime(void);
HostObj *hostObj(HostCall *, uint64_t h, int kind); uint64_t hostObjAdd(HostRt *, HostObj *); HostObj *hostObjNew(HostRt *, int kind); void hostObjPut(HostObj *); bool hostObjClose(HostRt *, uint64_t h);
enum { OBJ_EVENT = 1, OBJ_SEM, OBJ_MUTEX, OBJ_THREAD, OBJ_FILE, OBJ_ALG };
HostRegion *hostRegionAt(HostRt *, uint64_t va);      // region_mu held
bool hostRegionAdd(HostRt *, uint64_t base, uint64_t bytes, uint32_t rights, int phys);
uint64_t hostVirtualAlloc(HostCall *, uint64_t va, uint64_t n, uint32_t type, uint32_t prot);
bool hostVirtualFree(HostCall *, uint64_t va, uint64_t n, uint32_t type);
uint64_t hostVirtualQuery(HostCall *, uint64_t va, uint64_t out, uint64_t n);
void hostMtxLock(HostCall *, uint64_t va); void hostMtxUnlock(HostCall *, uint64_t va);
// xg_xs over tex.h
#endif
