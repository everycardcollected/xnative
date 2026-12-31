// Joins the PE loader (os_pe.h), the host runtime (host_rt.h), exceptions, threads and files (os_eh.h, os_win32_io.h) and the app's I/O
// (DirectStorage, GameInput, audio, PresentX) into one resolver and thunk dispatcher for the game's imports.
#ifndef M30_GLUE_H
#define M30_GLUE_H

#include <stddef.h>
#include <stdint.h>

// All four subsystems' public headers together, so that a clash of names fails the build.
#include "os_pe.h"
#include "host_rt.h"
#include "os_eh.h"
#include "os_win32_io.h"
#include "xnative_com.h"
#include "xnative_dstorage.h"
#include "xnative_gameinput.h"
#include "xnative_audio.h"

#ifdef __cplusplus
extern "C" {
#endif

// Types that two of the libraries define must have the same layout.
_Static_assert(sizeof(OS_HANDLE) == sizeof(HANDLE),
               "OS_HANDLE (uint64_t) must be as wide as HANDLE (void*)");
_Static_assert(sizeof(OsX64Context) == sizeof(HostRegs),
               "OsX64Context and HostRegs must have the same size");
_Static_assert(offsetof(OsX64Context, gpr) == offsetof(HostRegs, gpr),
               "OsX64Context.gpr / HostRegs.gpr offset mismatch");
_Static_assert(offsetof(OsX64Context, rip) == offsetof(HostRegs, rip),
               "OsX64Context.rip / HostRegs.rip offset mismatch");
_Static_assert(offsetof(OsX64Context, xmm) == offsetof(HostRegs, xmm),
               "OsX64Context.xmm / HostRegs.xmm offset mismatch");
_Static_assert((uint32_t)OS_R == (uint32_t)XN_DS_MEM_R && (uint32_t)OS_W == (uint32_t)XN_DS_MEM_W,
               "OS_R/OS_W must match XN_DS_MEM_R/XN_DS_MEM_W");

typedef enum {
  M30_PROV_TASK_L          = 0, // served by host_rt (or a loud trap if TRAP_UNIMPL)
  M30_PROV_TASK_M_EH       = 1, // two-phase SEH / FH3 / FH4 (os_eh.h)
  M30_PROV_TASK_M_WIN32    = 2, // files, OVERLAPPED, threads, thread pool (os_win32_io.h)
  M30_PROV_TASK_O_DSTORAGE = 3, // DirectStorage (XCRDAPI.dll)
  M30_PROV_TASK_O_INPUT    = 4, // GameInput (GameInput.dll)
  M30_PROV_TASK_O_AUDIO    = 5  // XAudio2 / AcpHal Apu*
} M30Provider;

typedef struct M30Glue M30Glue;

typedef struct {
  OsMemOps mem;               // Required: guest address space memory adapter
  OsSpace *space;             // Required: OsSpace initialized with `mem`
  HostPhysOps phys;           // Optional: physical page adapter for xmem
  HostCpuOps cpu;             // Optional: guest callback invoker
  OsEhCallbacks eh_cbs;       // Optional: SEH/FH4 filter/finally/dtor/catch hooks
  HostTrapFn trap;            // Optional: trap callback (returns 1 to avoid abort in tests)
  void *trap_ctx;
  HostExitFn exit;            // Optional: exit callback
  void *exit_ctx;
  void (*log)(void *, const char *utf8);
  void *log_ctx;

  // console VFS drive roots (passed to OsWin32Config and to host_rt's fs_root)
  const char *drive_g_root;
  const char *drive_t_root;
  const char *drive_d_root;
  const char *drive_c_root;

  // Worker pool sizing
  uint32_t io_workers;        // 0 => default (2)
  uint32_t tp_workers;        // 0 => default (4)
  uint32_t ds_workers;        // 0 => default (4)

  // DirectStorage fence callback (wired into XnDStorageHostOps.signal_fence)
  HRESULT (*ds_signal_fence)(void *ctx, void *fence, uint64_t value);
  void *ds_fence_ctx;

  // Forwarded to HostOptions
  const char *command_line;
  int assume_abi;
  // Optional short memmove / memset using mem.ctx. On refusal leave memory untouched.
  int (*try_move)(void *ctx, uint64_t dst, uint64_t src, uint64_t n);
  int (*try_fill)(void *ctx, uint64_t dst, uint8_t val, uint64_t n);
} M30GlueConfig;

typedef struct {
  uint32_t census_total;           // 635 distinct host symbols the game imports
  uint32_t task_l_impl;            // IMPL in host_rt alone (477 default, 492 assume_abi=1)
  uint32_t task_l_trap;            // TRAP_UNIMPL in host_rt alone (158 default, 143 assume_abi=1)
  uint32_t m30_eh_upgraded;        // TRAP_UNIMPL -> IMPL by exceptions (+15)
  uint32_t m30_win32_upgraded;     // TRAP_UNIMPL -> IMPL by threads and thread pool (+22)
  uint32_t m30_app_io_upgraded;    // TRAP_UNIMPL -> IMPL by app I/O (+9)
  uint32_t win32_rerouted_existing;// host_rt functions replaced by os_win32's
  uint32_t combined_impl;          // all IMPL together
  uint32_t combined_trap;          // remaining TRAP_UNIMPL (loud traps)
} M30GlueStats;

M30Glue *m30GlueCreate(const M30GlueConfig *cfg, OsErr *why);

// Teardown in dependency order: drain async I/O -> Win32 workers/threadpool -> TLS registry -> EH -> HostRt. The caller owns `cfg->space` and
// destroys it after m30GlueDestroy().
void m30GlueDestroy(M30Glue *g);

HostRt *m30GlueHostRt(M30Glue *g);
OsSpace *m30GlueSpace(M30Glue *g);
OsTlsRegistry *m30GlueTls(M30Glue *g);
OsWin32Runtime *m30GlueWin32(M30Glue *g);

// Goes into OsBindOpts.host.
OsResolver m30GlueResolver(M30Glue *g);

// Look up any host symbol by (dll, name, ordinal): its thunk VA, its status (IMPL vs TRAP_UNIMPL) and who provides it.
OsErr m30GlueLookup(M30Glue *g, const char *dll, const char *name, uint32_t ordinal,
                    uint64_t *va_out, HostStatus *status_out, M30Provider *prov_out);

// Query combined status and provider for HostRegistry entry index `idx`.
HostStatus m30GlueEntryStatus(const M30Glue *g, uint32_t idx, M30Provider *prov_out);

// Calls a thunk: a replaced one directly, everything else through hostInvoke().
HostOutcome m30GlueInvoke(M30Glue *g, uint64_t va, HostRegs *regs);
HostOutcome m30GlueInvokeIdx(M30Glue *g, uint32_t idx, HostRegs *regs);

// Counts over all 635 imported host symbols.
void m30GlueGetStats(const M30Glue *g, M30GlueStats *out);

// HostRegs <-> OsX64Context.
static inline void m30RegsToContext(const HostRegs *r, OsX64Context *c) {
  memcpy(c->gpr, r->gpr, sizeof(c->gpr));
  c->rip = r->rip;
  memcpy(c->xmm, r->xmm, sizeof(c->xmm));
}

static inline void m30ContextToRegs(const OsX64Context *c, HostRegs *r) {
  memcpy(r->gpr, c->gpr, sizeof(r->gpr));
  r->rip = c->rip;
  memcpy(r->xmm, c->xmm, sizeof(r->xmm));
}

#ifdef __cplusplus
}
#endif

#endif
