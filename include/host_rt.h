// The host runtime of a title: registry of thunks, guest memory access, CRT, Win32, console services. Written from public CRT/Win32/C++ ABI
// documents. No SDK headers.
#ifndef HOST_RT_H
#define HOST_RT_H
#include <stdint.h>
#include <stddef.h>
#include "os_pe.h"
#ifdef __cplusplus
extern "C" {
#endif

// Addresses. [MEM_HI, 1 TiB) holds nothing but thunks and host module handles; data exports live in title memory.
#define HOST_VA_LO    OS_MEM_HI
#define HOST_VA_HI    0x10000000000ull
#define HOST_THUNK_VA (HOST_VA_LO + 0x10000)
#define HOST_STRIDE   16ull
#define HOST_MODULE_VA (HOST_VA_LO + 0x80000000ull)

typedef enum { HOST_IMPL = 1, HOST_TRAP_UNIMPL = 2 } HostStatus;
enum {
  HOST_F_ASSUMED_ABI = 1, // the prototype is in no public CRT/Win32 document; IMPL only with HostOptions.assume_abi, else TRAP_UNIMPL
  HOST_F_DATA = 2,        // an exported object: va is title memory
  HOST_F_INTERNAL = 4,    // not in the game's import list: a vtable slot or an extra for GetProcAddress
  HOST_F_HOOK = 8         // needs the exception dispatcher (HostEhOps): traps loudly while there is none
};
typedef struct HostRt HostRt;
typedef struct HostThread HostThread;
typedef struct HostCall HostCall;
typedef struct HostThunkEntry HostThunkEntry;
typedef void (*HostFn)(HostCall *);
struct HostThunkEntry {
  const char *dll, *name; // name NULL: by ordinal
  uint32_t ordinal;
  const char *tier;       // which part of the runtime owns it
  const char *milestone;  // of a trap: the group of work it belongs to
  HostStatus status;
  uint32_t flags;
  HostFn fn;              // never NULL: a trap's fn is the trap
  uint64_t va;
};

// The registers of one call, hardware order.
typedef struct { uint64_t gpr[16], rip; uint64_t xmm[16][2]; } HostRegs;
typedef enum {
  HOST_RET,     // returned: rax/xmm0 are set
  HOST_JUMP,    // longjmp or an unwind: every register, including rip and rsp, is set; do not pop a return address
  HOST_TRAPPED, // an unimplemented or unsupported request; the trap hook has been called
  HOST_FAULT,   // the call touched memory it may not; the trap hook has been called
  HOST_EXITED,  // the process or thread asked to end
  HOST_NO_THUNK // the address is no thunk
} HostOutcome;
HostOutcome hostInvokeEntrySyncErr(HostRt *, const HostThunkEntry *e, HostRegs *, uint32_t *io_last_error, int *err_changed);

#define HOST_PAGE_NONE 0xffffffffu
typedef struct { // mem.h's physical half. A NULL member makes the calls that need it trap.
  void *ctx;
  int (*pages)(void *, uint32_t n, uint32_t align_pages, uint32_t *first);
  int (*free)(void *, uint32_t first, uint32_t n);
  int (*map)(void *, uint64_t va, const uint32_t *pages, uint32_t n, uint32_t rights); // page HOST_PAGE_NONE unmaps
  int (*scatter)(void *, const uint64_t *va, const uint32_t *pages, uint32_t n, uint32_t rights);
  uint32_t (*page_at)(void *, uint64_t va);
  int (*decommit)(void *, uint64_t va, uint64_t bytes);
} HostPhysOps;
typedef struct { // running title code. call returns 0 and sets *ret, or nonzero when the title code stopped
  void *ctx;
  int (*call)(void *, HostRt *, uint64_t rip, const uint64_t *args, int nargs, uint64_t *ret);
  int (*thread_enter)(void *, HostRt *, uint32_t tid); // optional: on a new thread, before its first call (TEB, context)
  void (*thread_exit)(void *, HostRt *, uint32_t tid);
} HostCpuOps;
typedef struct { // SEH and C++ exceptions. Every member absent: the calls that need one trap with their exact name.
  void *ctx;
  HostOutcome (*raise)(void *, HostCall *, uint32_t code, uint32_t flags, uint32_t nparams, const uint64_t *params);
  HostOutcome (*personality)(void *, HostCall *); // __C_specific_handler, __CxxFrameHandler3/4: which one is hostCallEntry(c)
} HostEhOps;
// Returning nonzero ends the guest call with HOST_TRAPPED/HOST_FAULT; zero, or no hook, aborts the process.
typedef int (*HostTrapFn)(void *ctx, const HostThunkEntry *, const char *detail);
// The title ended: kind is "exit", "_exit", "abort", "terminate", "fastfail", "TerminateProcess". Returning lets hostInvoke return HOST_EXITED.
typedef void (*HostExitFn)(void *ctx, const char *kind, int code, const char *detail);
typedef struct {
  OsMemOps mem;
  const OsSpace *space; // optional: modules, for GetModuleHandle, GetProcAddress, Rtl*
  HostPhysOps phys;
  HostCpuOps cpu;
  HostEhOps eh;
  HostTrapFn trap; void *trap_ctx;
  HostExitFn exit; void *exit_ctx;
  void (*log)(void *, const char *utf8); void *log_ctx; // OutputDebugString
  const char *fs_root;      // the directory that all drive letters name. NULL: path calls trap
  const char *command_line; // NULL: "game"
  uint64_t cpu_features;    // bit n answers IsProcessorFeaturePresent(n). 0: the translator's baseline
  uint32_t acp;             // what CP_ACP means. 0: 65001
  int assume_abi;           // see HOST_F_ASSUMED_ABI
  // Optional short memmove / memset using mem.ctx. On refusal leave memory untouched.
  int (*try_move)(void *ctx, uint64_t dst, uint64_t src, uint64_t n);
  int (*try_fill)(void *ctx, uint64_t dst, uint8_t val, uint64_t n);
} HostOptions;

typedef struct HostRegistry HostRegistry;
HostRt *hostCreate(const HostOptions *, OsErr *why);
void hostDestroy(HostRt *);
HostRegistry *hostRegistry(HostRt *);
int hostResolve(void *registry, const char *dll, const char *name, uint32_t ordinal, uint64_t *va); // 1 = resolved
OsResolver hostResolver(HostRt *);
OsErr hostLookup(HostRegistry *, const char *dll, const char *name, uint32_t ordinal, const HostThunkEntry **); // OS_E_EXPORT_MISSING
const HostThunkEntry *hostAt(HostRegistry *, uint64_t va);
uint32_t hostCount(const HostRegistry *);          // all entries; those the game imports come first
uint32_t hostCensusCount(const HostRegistry *);
const HostThunkEntry *hostEntry(const HostRegistry *, uint32_t i);
const HostThunkEntry *hostCallEntry(const HostCall *);
HostRegs *hostCallRegs(HostCall *);
void hostSetEh(HostRt *, const HostEhOps *);
void hostThreadSetStack(HostRt *, uint64_t lo, uint64_t hi); // for GetCurrentThreadStackLimits; call from thread_enter
int hostThreadGetStack(HostRt *, uint64_t *lo, uint64_t *hi); // false when none was told, or 0, 0 took it back
void hostSetLastError(HostRt *, uint32_t err);
void hostThreadDetach(HostRt *); // the calling host thread is done with this runtime

uint64_t hostMalloc(HostRt *, uint64_t bytes);  // the title's heap: a title address, 16-aligned, or 0
void hostFree(HostRt *, uint64_t va);
// XNATIVE_FIXED_STEP (xn_fixed_step.h, comparisons only): QueryPerformanceCounter calls from the title's frame timer step
// by 1/30 s once `step_on`, and its random seeds are constant. title_base 0 (the default) turns all of it off.
void hostFixedStep(uint64_t title_base, int step_on);
void hostFixedStepReport(char *out, uint64_t cap);
int hostRead(HostRt *, uint64_t va, void *, uint64_t bytes);        // 0 = ok
int hostWrite(HostRt *, uint64_t va, const void *, uint64_t bytes); // 0 = ok
#ifdef __cplusplus
}
#endif
#endif
