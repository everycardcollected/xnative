// Connects the libraries of the runtime: libos_pe.a (PE images, TLS), libhost_rt.a (host functions), libos_runtime.a (exceptions, Win32) and
// libxnative_app_io.a (DirectStorage, GameInput, audio).

#define _DARWIN_C_SOURCE 1
#include "m30_glue.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

// Override Dispatch Table Entry
typedef HostOutcome (*M30ThunkFn)(M30Glue *g, const HostThunkEntry *e, HostRegs *r);

typedef struct {
  M30ThunkFn fn;          // Non-NULL if M30Glue handles this thunk directly
  M30Provider provider;   // Owning subsystem
  HostStatus status;      // status with the glue (HOST_IMPL when bridged)
  int upgraded_from_trap; // 1 if the host runtime alone has this symbol as TRAP_UNIMPL
} M30Override;

// Async OVERLAPPED I/O in progress, with its staging buffer
typedef struct M30AsyncIo {
  M30Glue *g;
  uint64_t guest_buf_va;
  uint64_t ov_va;
  uint8_t *staging;
  uint32_t nbytes;
  int is_write;
  OS_HANDLE orig_event;
  OS_HANDLE done_event;
  OsOverlapped host_ov;
  OsTpWait *tp_wait;
  _Atomic int finished;
  struct M30AsyncIo *next;
} M30AsyncIo;

// Tracked Threadpool Work / Timer Callback Wrappers
typedef struct M30TpWrap {
  M30Glue *g;
  uint64_t cb_va;
  uint64_t ctx_va;
  int is_host_cb;
  OsTpWork *work;
  OsTpTimer *timer;
  struct M30TpWrap *next;
} M30TpWrap;

// Tracked Win32 Thread Entry Wrapper
typedef struct {
  M30Glue *g;
  uint64_t start_va;
  uint64_t param_va;
  int is_host_fn;
} M30ThreadStart;

// DirectStorage factory proxy: keeps E_ACCESSDENIED for a path that leaves the drive's root
typedef struct {
  IDStorageFactory iface;
  IDStorageFactory *inner;
  M30Glue *g;
  _Atomic uint32_t refcount;
} M30DStorageFactoryProxy;

// Main Glue State
struct M30Glue {
  OsMemOps mem;
  OsSpace *space;
  HostRt *host_rt;
  OsEhRuntime *eh_rt;
  OsTlsRegistry *tls_reg;
  OsWin32Runtime *win32_rt;

  HostCpuOps cpu;
  OsEhCallbacks user_eh_cbs;
  HostTrapFn trap;
  void *trap_ctx;

  // The host runtime's thunk VAs of the MSVC/Win64 personalities
  uint64_t va_c_specific;
  uint64_t va_cxx_fh3;
  uint64_t va_cxx_fh4;

  // DirectStorage host bridge config
  XnDStorageHostOps ds_ops;
  HRESULT (*ds_signal_fence)(void *ctx, void *fence, uint64_t value);
  void *ds_fence_ctx;

  // Parallel override table indexed by HostRegistry entry index
  M30Override *overrides;
  uint32_t override_count;

  // Async I/O and threadpool wrappers in use (cleaned on m30GlueDestroy)
  pthread_mutex_t track_mu;
  M30AsyncIo *async_head;
  M30TpWrap *tp_head;
};

// Helpers: Win64 Argument & Guest Memory Access
static int m30_read_guest(M30Glue *g, uint64_t va, void *dst, uint64_t n) {
  if (n == 0) return 0;
  return hostRead(g->host_rt, va, dst, n);
}

static int m30_write_guest(M30Glue *g, uint64_t va, const void *src, uint64_t n) {
  if (n == 0) return 0;
  return hostWrite(g->host_rt, va, src, n);
}

static HostOutcome m30_fault(M30Glue *g, const HostThunkEntry *e, uint64_t va, const char *what) {
  char msg[256];
  snprintf(msg, sizeof(msg), "%s at 0x%llx", what, (unsigned long long)va);
  if (g->trap && g->trap(g->trap_ctx, e, msg)) return HOST_FAULT;
  fprintf(stderr, "M30 FAULT: %s!%s: %s\n", e ? e->dll : "?",
          (e && e->name) ? e->name : "#", msg);
  abort();
}

static HostOutcome m30_trap(M30Glue *g, const HostThunkEntry *e, const char *detail) {
  if (g->trap && g->trap(g->trap_ctx, e, detail)) return HOST_TRAPPED;
  fprintf(stderr, "M30 TRAP: %s!%s: %s\n", e ? e->dll : "?",
          (e && e->name) ? e->name : "#", detail ? detail : "trap");
  abort();
}

static int m30_arg(M30Glue *g, const HostRegs *r, int idx, uint64_t *out) {
  static const int reg_idx[4] = { OS_RCX, OS_RDX, 8, 9 };
  if (idx < 4) {
    *out = r->gpr[reg_idx[idx]];
    return 0;
  }
  uint64_t val = 0;
  if (m30_read_guest(g, r->gpr[OS_RSP] + 8ull + 8ull * (uint64_t)idx, &val, 8) != 0) {
    return -1;
  }
  *out = val;
  return 0;
}

static int m30_read_wstr(M30Glue *g, uint64_t va, OS_WCHAR *buf, size_t cap) {
  if (!va || !buf || cap == 0) return -1;
  for (size_t i = 0; i < cap - 1; i++) {
    OS_WCHAR ch = 0;
    if (m30_read_guest(g, va + (uint64_t)i * 2ull, &ch, 2) != 0) return -1;
    buf[i] = ch;
    if (ch == 0) return 0;
  }
  buf[cap - 1] = 0;
  return 0;
}

static int m30_read_cstr(M30Glue *g, uint64_t va, char *buf, size_t cap) {
  if (!va || !buf || cap == 0) return -1;
  for (size_t i = 0; i < cap - 1; i++) {
    char ch = 0;
    if (m30_read_guest(g, va + (uint64_t)i, &ch, 1) != 0) return -1;
    buf[i] = ch;
    if (ch == 0) return 0;
  }
  buf[cap - 1] = '\0';
  return 0;
}

static int m30_is_guest_va(uint64_t va) {
  return va >= OS_MEM_LO && va < HOST_VA_HI;
}

// Bridge 2: HostEhOps of the host runtime <-> two-phase SEH / FH3 / FH4 of the OS layer

// Active glue slot for OsEhCallbacks (OsEhPersonalityFn takes OsEhRuntime*, not user_ctx): a small table keyed by OsEhRuntime*, so several glues can
// exist one after the other or at once.
enum { M30_MAX_ACTIVE = 16 };
static pthread_mutex_t g_eh_map_mu = PTHREAD_MUTEX_INITIALIZER;
static struct { OsEhRuntime *eh; M30Glue *g; } g_eh_map[M30_MAX_ACTIVE];

static void m30_eh_map_add(OsEhRuntime *eh, M30Glue *g) {
  pthread_mutex_lock(&g_eh_map_mu);
  for (int i = 0; i < M30_MAX_ACTIVE; i++) {
    if (!g_eh_map[i].eh) {
      g_eh_map[i].eh = eh;
      g_eh_map[i].g = g;
      break;
    }
  }
  pthread_mutex_unlock(&g_eh_map_mu);
}

static void m30_eh_map_del(OsEhRuntime *eh) {
  pthread_mutex_lock(&g_eh_map_mu);
  for (int i = 0; i < M30_MAX_ACTIVE; i++) {
    if (g_eh_map[i].eh == eh) {
      g_eh_map[i].eh = NULL;
      g_eh_map[i].g = NULL;
      break;
    }
  }
  pthread_mutex_unlock(&g_eh_map_mu);
}

static M30Glue *m30_eh_map_find(OsEhRuntime *eh) {
  M30Glue *found = NULL;
  pthread_mutex_lock(&g_eh_map_mu);
  for (int i = 0; i < M30_MAX_ACTIVE; i++) {
    if (g_eh_map[i].eh == eh) {
      found = g_eh_map[i].g;
      break;
    }
  }
  pthread_mutex_unlock(&g_eh_map_mu);
  return found;
}

static int32_t m30_eh_cb_filter(void *ctx, uint64_t filter_va,
                                const OsExceptionPointers *ptrs, uint64_t frame) {
  M30Glue *g = (M30Glue *)ctx;
  if (g->user_eh_cbs.call_filter) {
    return g->user_eh_cbs.call_filter(g->user_eh_cbs.user_ctx, filter_va, ptrs, frame);
  }
  return OS_EXCEPTION_CONTINUE_SEARCH;
}

static void m30_eh_cb_finally(void *ctx, uint64_t finally_va, int abnormal, uint64_t frame) {
  M30Glue *g = (M30Glue *)ctx;
  if (g->user_eh_cbs.call_finally) {
    g->user_eh_cbs.call_finally(g->user_eh_cbs.user_ctx, finally_va, abnormal, frame);
  }
}

static void m30_eh_cb_dtor(void *ctx, uint64_t action_va, uint64_t obj_va,
                           uint64_t frame, int has_obj) {
  M30Glue *g = (M30Glue *)ctx;
  if (g->user_eh_cbs.call_dtor) {
    g->user_eh_cbs.call_dtor(g->user_eh_cbs.user_ctx, action_va, obj_va, frame, has_obj);
  }
}

static uint64_t m30_eh_cb_catch(void *ctx, uint64_t handler_va,
                                uint64_t frame, uint64_t exc_obj_va) {
  M30Glue *g = (M30Glue *)ctx;
  if (g->user_eh_cbs.call_catch) {
    return g->user_eh_cbs.call_catch(g->user_eh_cbs.user_ctx, handler_va, frame, exc_obj_va);
  }
  return 0;
}

// Resolves per-module PE `.text` `FF 25 <disp32>` import jump stubs into the built-in __C_specific_handler / __CxxFrameHandler3 / 4.
static OsExceptionDisposition m30_eh_personality_resolver(
    OsEhRuntime *rt, OsExceptionRecord *exc_rec, uint64_t establisher_frame,
    OsX64Context *ctx, OsDispatcherContext *dc) {
  M30Glue *g = m30_eh_map_find(rt);
  if (!g || !dc) return OS_DISP_CONTINUE_SEARCH;

  uint64_t hva = dc->LanguageHandler;
  if (hva != 0) {
    // Check x64 `FF 25 <disp32>` (jmp qword ptr [rip + disp32]) import jump stub in PE .text
    uint8_t stub[6] = {0};
    if (m30_read_guest(g, hva, stub, sizeof(stub)) == 0 && stub[0] == 0xFFu && stub[1] == 0x25u) {
      int32_t disp = 0;
      memcpy(&disp, stub + 2, 4);
      uint64_t iat_va = (uint64_t)((int64_t)(hva + 6ull) + (int64_t)disp);
      uint64_t target_va = 0;
      if (m30_read_guest(g, iat_va, &target_va, 8) == 0) {
        if (target_va == g->va_c_specific) {
          return osCSpecificHandler(rt, exc_rec, establisher_frame, ctx, dc);
        }
        if (target_va == g->va_cxx_fh3) {
          return osCxxFrameHandler3(rt, exc_rec, establisher_frame, ctx, dc);
        }
        if (target_va == g->va_cxx_fh4) {
          return osCxxFrameHandler4(rt, exc_rec, establisher_frame, ctx, dc);
        }
      }
    }
  }

  if (g->user_eh_cbs.call_custom_personality) {
    return g->user_eh_cbs.call_custom_personality(rt, exc_rec, establisher_frame, ctx, dc);
  }
  return OS_DISP_CONTINUE_SEARCH;
}

static HostOutcome m30_eh_raise(void *ctx, HostCall *c, uint32_t code, uint32_t flags,
                                uint32_t nparams, const uint64_t *params) {
  if (code == 0x406D1388u) return HOST_RET; // MS_VC_EXCEPTION (SetThreadName debugger notification)
  M30Glue *g = (M30Glue *)ctx;
  HostRegs *r = hostCallRegs(c);
  OsX64Context xctx;
  m30RegsToContext(r, &xctx);

  // Inside an IAT thunk call, r->rip is not the caller PC; the caller's return address sits at [RSP] and the caller's frame RSP is RSP + 8.
  if (xctx.rip == 0 || !osModuleAt(g->space, xctx.rip)) {
    uint64_t ret_rip = 0;
    if (m30_read_guest(g, xctx.gpr[OS_RSP], &ret_rip, 8) != 0) {
      return m30_fault(g, hostCallEntry(c), xctx.gpr[OS_RSP], "EH raise stack read");
    }
    xctx.rip = ret_rip;
    xctx.gpr[OS_RSP] += 8ull;
  }

  OsDiag diag;
  memset(&diag, 0, sizeof(diag));
  OsEhDispatchStatus st = osEhRaiseException(g->eh_rt, code, flags, nparams, params, &xctx, &diag);
  if (st == OS_EH_DISPATCH_HANDLED || st == OS_EH_DISPATCH_CONTINUE_EXECUTION) {
    m30ContextToRegs(&xctx, r);
    return HOST_JUMP;
  }

  char msg[320];
  snprintf(msg, sizeof(msg), "unhandled exception 0x%08x (status=%d%s%s)",
           code, (int)st, diag.text[0] ? ": " : "", diag.text);
  return m30_trap(g, hostCallEntry(c), msg);
}

static HostOutcome m30_eh_personality_thunk(void *ctx, HostCall *c) {
  M30Glue *g = (M30Glue *)ctx;
  const HostThunkEntry *e = hostCallEntry(c);
  HostRegs *r = hostCallRegs(c);
  if (!e || !e->name) return m30_trap(g, e, "unknown personality routine");

  uint64_t exc_va = r->gpr[OS_RCX];
  uint64_t est_frame = r->gpr[OS_RDX];
  uint64_t ctx_va = r->gpr[8];
  uint64_t dc_va = r->gpr[9];

  OsExceptionRecord rec;
  memset(&rec, 0, sizeof(rec));
  if (exc_va && m30_read_guest(g, exc_va, &rec, sizeof(rec)) != 0) {
    return m30_fault(g, e, exc_va, "personality ExceptionRecord read");
  }

  OsX64Context xctx;
  memset(&xctx, 0, sizeof(xctx));
  if (ctx_va) {
    // Win64 CONTEXT: Rax..R15 at +0x78 (128 bytes), Rip at +0xF8 (8 bytes), Xmm0..15 at +0x1A0 (256 bytes)
    if (m30_read_guest(g, ctx_va + 0x78ull, xctx.gpr, 128) != 0 ||
        m30_read_guest(g, ctx_va + 0xF8ull, &xctx.rip, 8) != 0 ||
        m30_read_guest(g, ctx_va + 0x1A0ull, xctx.xmm, 256) != 0) {
      return m30_fault(g, e, ctx_va, "personality CONTEXT read");
    }
  }

  OsDispatcherContext dc;
  memset(&dc, 0, sizeof(dc));
  if (dc_va) {
    // Win64 DISPATCHER_CONTEXT:
    // +0x00 ControlPc, +0x08 ImageBase, +0x10 FunctionEntry*, +0x18 EstablisherFrame,
    // +0x20 TargetIp, +0x28 ContextRecord*, +0x30 LanguageHandler, +0x38 HandlerData,
    // +0x40 HistoryTable, +0x48 ScopeIndex
    uint64_t fn_ptr = 0;
    if (m30_read_guest(g, dc_va + 0x00ull, &dc.ControlPc, 8) != 0 ||
        m30_read_guest(g, dc_va + 0x08ull, &dc.ImageBase, 8) != 0 ||
        m30_read_guest(g, dc_va + 0x10ull, &fn_ptr, 8) != 0 ||
        m30_read_guest(g, dc_va + 0x18ull, &dc.EstablisherFrame, 8) != 0 ||
        m30_read_guest(g, dc_va + 0x20ull, &dc.TargetIp, 8) != 0 ||
        m30_read_guest(g, dc_va + 0x30ull, &dc.LanguageHandler, 8) != 0 ||
        m30_read_guest(g, dc_va + 0x38ull, &dc.HandlerData, 8) != 0 ||
        m30_read_guest(g, dc_va + 0x48ull, &dc.ScopeIndex, 4) != 0) {
      return m30_fault(g, e, dc_va, "personality DISPATCHER_CONTEXT read");
    }
    if (fn_ptr) {
      (void)m30_read_guest(g, fn_ptr, &dc.FunctionEntry, sizeof(dc.FunctionEntry));
    }
  }
  dc.ContextRecord = &xctx;

  OsExceptionDisposition disp = OS_DISP_CONTINUE_SEARCH;
  if (!strcmp(e->name, "__C_specific_handler")) {
    disp = osCSpecificHandler(g->eh_rt, &rec, est_frame, &xctx, &dc);
  } else if (!strcmp(e->name, "__CxxFrameHandler3")) {
    disp = osCxxFrameHandler3(g->eh_rt, &rec, est_frame, &xctx, &dc);
  } else if (!strcmp(e->name, "__CxxFrameHandler4")) {
    disp = osCxxFrameHandler4(g->eh_rt, &rec, est_frame, &xctx, &dc);
  } else {
    return m30_trap(g, e, "unrecognized personality thunk");
  }

  if (ctx_va) {
    (void)m30_write_guest(g, ctx_va + 0x78ull, xctx.gpr, 128);
    (void)m30_write_guest(g, ctx_va + 0xF8ull, &xctx.rip, 8);
    (void)m30_write_guest(g, ctx_va + 0x1A0ull, xctx.xmm, 256);
  }
  if (dc_va) {
    (void)m30_write_guest(g, dc_va + 0x48ull, &dc.ScopeIndex, 4);
  }

  r->gpr[OS_RAX] = (uint64_t)(uint32_t)disp;
  return HOST_RET;
}

static HostOutcome th_unhandled_exception_filter(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  uint64_t ptrs_va = r->gpr[OS_RCX];
  OsExceptionRecord rec;
  OsX64Context xctx;
  memset(&rec, 0, sizeof(rec));
  memset(&xctx, 0, sizeof(xctx));
  if (ptrs_va) {
    uint64_t rec_va = 0, ctx_va = 0;
    if (m30_read_guest(g, ptrs_va, &rec_va, 8) != 0 ||
        m30_read_guest(g, ptrs_va + 8, &ctx_va, 8) != 0) {
      return m30_fault(g, e, ptrs_va, "UnhandledExceptionFilter ptrs read");
    }
    if (rec_va) (void)m30_read_guest(g, rec_va, &rec, sizeof(rec));
    if (ctx_va) {
      (void)m30_read_guest(g, ctx_va + 0x78ull, xctx.gpr, 128);
      (void)m30_read_guest(g, ctx_va + 0xF8ull, &xctx.rip, 8);
    }
  }
  OsExceptionPointers ptrs = { &rec, &xctx };
  int32_t res = osEhUnhandledExceptionFilter(g->eh_rt, &ptrs);
  r->gpr[OS_RAX] = (uint64_t)(uint32_t)res;
  return HOST_RET;
}

// Bridge 3: Win32 files, OVERLAPPED, threads and threadpool of the host runtime <-> the OS layer

static void m30_async_io_done_cb(OsTpCallbackInstance *inst, void *ctx,
                                 OsTpWait *wait, OS_DWORD wait_result) {
  (void)inst; (void)wait; (void)wait_result;
  M30AsyncIo *io = (M30AsyncIo *)ctx;
  M30Glue *g = io->g;

  if (!io->is_write && io->host_ov.Internal == 0 && io->host_ov.InternalHigh > 0) {
    uint64_t n = io->host_ov.InternalHigh;
    if (n > io->nbytes) n = io->nbytes;
    (void)m30_write_guest(g, io->guest_buf_va, io->staging, n);
  }
  // Write updated Internal + InternalHigh back to guest OVERLAPPED struct
  uint64_t hdr[2] = { io->host_ov.Internal, io->host_ov.InternalHigh };
  (void)m30_write_guest(g, io->ov_va, hdr, sizeof(hdr));

  // Signal the caller's hEvent strictly AFTER guest memory is updated.
  if (io->orig_event != 0) {
    (void)osSetEvent(g->win32_rt, io->orig_event);
  }
  atomic_store_explicit(&io->finished, 1, memory_order_release);
}

static void m30_async_reap_completed(M30Glue *g, int drain_all) {
  for (;;) {
    M30AsyncIo *reap = NULL;
    pthread_mutex_lock(&g->track_mu);
    M30AsyncIo **pp = &g->async_head;
    while (*pp) {
      M30AsyncIo *cur = *pp;
      if (drain_all || atomic_load_explicit(&cur->finished, memory_order_acquire)) {
        *pp = cur->next;
        cur->next = reap;
        reap = cur;
      } else {
        pp = &cur->next;
      }
    }
    pthread_mutex_unlock(&g->track_mu);

    if (!reap) break;
    while (reap) {
      M30AsyncIo *next = reap->next;
      if (reap->tp_wait) {
        osWaitForThreadpoolWaitCallbacks(reap->tp_wait, 0);
        osCloseThreadpoolWait(reap->tp_wait);
      }
      if (reap->done_event) {
        osCloseHandle(g->win32_rt, reap->done_event);
      }
      free(reap->staging);
      free(reap);
      reap = next;
    }
    if (!drain_all) break;
  }
}

// We have no texts for error numbers. Windows answers so for a number it has no text for. The game asks after a failed send or receive.
static HostOutcome th_format_message(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  (void)g; (void)e;
  osSetLastError(317u);   // ERROR_MR_MID_NOT_FOUND
  r->gpr[OS_RAX] = 0;
  return HOST_RET;
}

static HostOutcome th_get_last_error(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  (void)g; (void)e;
  r->gpr[OS_RAX] = (uint64_t)osGetLastError();
  return HOST_RET;
}

static HostOutcome th_set_last_error(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  (void)e;
  OS_DWORD err = (OS_DWORD)r->gpr[OS_RCX];
  osSetLastError(err);
  hostSetLastError(g->host_rt, err);
  return HOST_RET;
}

static HostOutcome th_close_handle(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  (void)e;
  OS_BOOL ok = osCloseHandle(g->win32_rt, (OS_HANDLE)r->gpr[OS_RCX]);
  r->gpr[OS_RAX] = (uint64_t)(uint32_t)ok;
  return HOST_RET;
}

static HostOutcome th_create_file_w(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  uint64_t name_va = 0, access = 0, share = 0, sec = 0, disp = 0, flags = 0, tmpl = 0;
  if (m30_arg(g, r, 0, &name_va) || m30_arg(g, r, 1, &access) || m30_arg(g, r, 2, &share) ||
      m30_arg(g, r, 3, &sec) || m30_arg(g, r, 4, &disp) || m30_arg(g, r, 5, &flags) ||
      m30_arg(g, r, 6, &tmpl)) {
    return m30_fault(g, e, r->gpr[OS_RSP], "CreateFileW stack arg read");
  }
  OS_WCHAR wpath[1024];
  if (m30_read_wstr(g, name_va, wpath, 1024) != 0) {
    return m30_fault(g, e, name_va, "CreateFileW path read");
  }
  OS_HANDLE h = osCreateFileW(g->win32_rt, wpath, (OS_DWORD)access, (OS_DWORD)share,
                              NULL, (OS_DWORD)disp, (OS_DWORD)flags, (OS_HANDLE)tmpl);
  r->gpr[OS_RAX] = (uint64_t)h;
  return HOST_RET;
}

static HostOutcome th_create_file_a(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  uint64_t name_va = 0, access = 0, share = 0, sec = 0, disp = 0, flags = 0, tmpl = 0;
  if (m30_arg(g, r, 0, &name_va) || m30_arg(g, r, 1, &access) || m30_arg(g, r, 2, &share) ||
      m30_arg(g, r, 3, &sec) || m30_arg(g, r, 4, &disp) || m30_arg(g, r, 5, &flags) ||
      m30_arg(g, r, 6, &tmpl)) {
    return m30_fault(g, e, r->gpr[OS_RSP], "CreateFileA stack arg read");
  }
  char path[1024];
  if (m30_read_cstr(g, name_va, path, sizeof(path)) != 0) {
    return m30_fault(g, e, name_va, "CreateFileA path read");
  }
  OS_HANDLE h = osCreateFileA(g->win32_rt, path, (OS_DWORD)access, (OS_DWORD)share,
                              NULL, (OS_DWORD)disp, (OS_DWORD)flags, (OS_HANDLE)tmpl);
  r->gpr[OS_RAX] = (uint64_t)h;
  return HOST_RET;
}

static HostOutcome th_create_file2(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  uint64_t name_va = 0, access = 0, share = 0, disp = 0, params_va = 0;
  if (m30_arg(g, r, 0, &name_va) || m30_arg(g, r, 1, &access) || m30_arg(g, r, 2, &share) ||
      m30_arg(g, r, 3, &disp) || m30_arg(g, r, 4, &params_va)) {
    return m30_fault(g, e, r->gpr[OS_RSP], "CreateFile2 stack arg read");
  }
  OS_WCHAR wpath[1024];
  if (m30_read_wstr(g, name_va, wpath, 1024) != 0) {
    return m30_fault(g, e, name_va, "CreateFile2 path read");
  }
  OsCreateFile2Params p;
  memset(&p, 0, sizeof(p));
  const OsCreateFile2Params *pp = NULL;
  if (params_va) {
    if (m30_read_guest(g, params_va, &p, sizeof(p)) != 0) {
      return m30_fault(g, e, params_va, "CreateFile2 params read");
    }
    pp = &p;
  }
  OS_HANDLE h = osCreateFile2(g->win32_rt, wpath, (OS_DWORD)access, (OS_DWORD)share,
                              (OS_DWORD)disp, pp);
  r->gpr[OS_RAX] = (uint64_t)h;
  return HOST_RET;
}

static HostOutcome th_rw_file(M30Glue *g, const HostThunkEntry *e, HostRegs *r, int is_write) {
  m30_async_reap_completed(g, 0);
  uint64_t h_va = 0, buf_va = 0, nbytes = 0, xfer_va = 0, ov_va = 0;
  if (m30_arg(g, r, 0, &h_va) || m30_arg(g, r, 1, &buf_va) || m30_arg(g, r, 2, &nbytes) ||
      m30_arg(g, r, 3, &xfer_va) || m30_arg(g, r, 4, &ov_va)) {
    return m30_fault(g, e, r->gpr[OS_RSP], is_write ? "WriteFile args" : "ReadFile args");
  }
  OS_HANDLE h = (OS_HANDLE)h_va;
  OS_DWORD count = (OS_DWORD)nbytes;

  // Synchronous path (ov_va == 0)
  if (!ov_va) {
    uint8_t *tmp = count ? (uint8_t *)malloc(count) : NULL;
    if (count && !tmp) {
      osSetLastError(OS_ERROR_NOT_ENOUGH_MEMORY);
      r->gpr[OS_RAX] = 0;
      return HOST_RET;
    }
    if (is_write && count && m30_read_guest(g, buf_va, tmp, count) != 0) {
      free(tmp);
      return m30_fault(g, e, buf_va, "WriteFile buffer read");
    }
    OS_DWORD xfer = 0;
    OS_BOOL ok = is_write ? osWriteFile(g->win32_rt, h, tmp, count, &xfer, NULL)
                          : osReadFile(g->win32_rt, h, tmp, count, &xfer, NULL);
    if (!is_write && ok && xfer > 0 && m30_write_guest(g, buf_va, tmp, xfer) != 0) {
      free(tmp);
      return m30_fault(g, e, buf_va, "ReadFile buffer write");
    }
    free(tmp);
    if (xfer_va && m30_write_guest(g, xfer_va, &xfer, 4) != 0) {
      return m30_fault(g, e, xfer_va, "RWFile transferred write");
    }
    r->gpr[OS_RAX] = (uint64_t)(uint32_t)ok;
    return HOST_RET;
  }

  // OVERLAPPED async/offset path: staging buffer + ThreadpoolWait completion
  OsOverlapped guest_ov;
  memset(&guest_ov, 0, sizeof(guest_ov));
  if (m30_read_guest(g, ov_va, &guest_ov, sizeof(guest_ov)) != 0) {
    return m30_fault(g, e, ov_va, "OVERLAPPED read");
  }
  M30AsyncIo *io = (M30AsyncIo *)calloc(1, sizeof(*io));
  if (!io) {
    osSetLastError(OS_ERROR_NOT_ENOUGH_MEMORY);
    r->gpr[OS_RAX] = 0;
    return HOST_RET;
  }
  io->g = g;
  io->guest_buf_va = buf_va;
  io->ov_va = ov_va;
  io->nbytes = count;
  io->is_write = is_write;
  io->orig_event = guest_ov.hEvent;
  io->staging = count ? (uint8_t *)malloc(count) : NULL;
  if (count && !io->staging) {
    free(io);
    osSetLastError(OS_ERROR_NOT_ENOUGH_MEMORY);
    r->gpr[OS_RAX] = 0;
    return HOST_RET;
  }
  if (is_write && count && m30_read_guest(g, buf_va, io->staging, count) != 0) {
    free(io->staging);
    free(io);
    return m30_fault(g, e, buf_va, "OVERLAPPED WriteFile buffer read");
  }
  io->done_event = osCreateEventW(g->win32_rt, NULL, 1, 0, NULL);
  if (!io->done_event) {
    free(io->staging);
    free(io);
    osSetLastError(OS_ERROR_NOT_ENOUGH_MEMORY);
    r->gpr[OS_RAX] = 0;
    return HOST_RET;
  }
  io->host_ov = guest_ov;
  io->host_ov.hEvent = io->done_event;

  if (io->orig_event != 0) {
    (void)osResetEvent(g->win32_rt, io->orig_event);
  }

  OS_DWORD xfer = 0;
  OS_BOOL ok = is_write ? osWriteFile(g->win32_rt, h, io->staging, count, &xfer, &io->host_ov)
                        : osReadFile(g->win32_rt, h, io->staging, count, &xfer, &io->host_ov);
  OS_DWORD err = osGetLastError();

  if (ok) {
    // completed synchronously
    if (!is_write && xfer > 0 && m30_write_guest(g, buf_va, io->staging, xfer) != 0) {
      osCloseHandle(g->win32_rt, io->done_event);
      free(io->staging);
      free(io);
      return m30_fault(g, e, buf_va, "OVERLAPPED sync ReadFile write");
    }
    uint64_t hdr[2] = { io->host_ov.Internal, io->host_ov.InternalHigh };
    (void)m30_write_guest(g, ov_va, hdr, sizeof(hdr));
    if (xfer_va) (void)m30_write_guest(g, xfer_va, &xfer, 4);
    if (io->orig_event != 0) (void)osSetEvent(g->win32_rt, io->orig_event);
    osCloseHandle(g->win32_rt, io->done_event);
    free(io->staging);
    free(io);
    r->gpr[OS_RAX] = 1;
    return HOST_RET;
  }

  if (err == OS_ERROR_IO_PENDING) {
    if (io->orig_event != 0) {
      uint64_t hdr[2] = { 0x103ull, 0ull }; // STATUS_PENDING
      (void)m30_write_guest(g, ov_va, hdr, sizeof(hdr));
      io->tp_wait = osCreateThreadpoolWait(g->win32_rt, m30_async_io_done_cb, io);
      pthread_mutex_lock(&g->track_mu);
      io->next = g->async_head;
      g->async_head = io;
      pthread_mutex_unlock(&g->track_mu);
      osSetThreadpoolWait(io->tp_wait, io->done_event, NULL);
      osSetLastError(OS_ERROR_IO_PENDING);
      r->gpr[OS_RAX] = 0;
      return HOST_RET;
    }
    // No caller hEvent: wait synchronously so staging buffer commits before return
    OS_DWORD done_bytes = 0;
    OS_BOOL w_ok = osGetOverlappedResult(g->win32_rt, h, &io->host_ov, &done_bytes, 1);
    if (w_ok && !is_write && done_bytes > 0) {
      (void)m30_write_guest(g, buf_va, io->staging, done_bytes);
    }
    uint64_t hdr[2] = { io->host_ov.Internal, io->host_ov.InternalHigh };
    (void)m30_write_guest(g, ov_va, hdr, sizeof(hdr));
    if (xfer_va) (void)m30_write_guest(g, xfer_va, &done_bytes, 4);
    osCloseHandle(g->win32_rt, io->done_event);
    free(io->staging);
    free(io);
    r->gpr[OS_RAX] = (uint64_t)(uint32_t)w_ok;
    return HOST_RET;
  }

  // Real failure
  osCloseHandle(g->win32_rt, io->done_event);
  free(io->staging);
  free(io);
  osSetLastError(err);
  r->gpr[OS_RAX] = 0;
  return HOST_RET;
}

static HostOutcome th_read_file(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  return th_rw_file(g, e, r, 0);
}

static HostOutcome th_write_file(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  return th_rw_file(g, e, r, 1);
}

static HostOutcome th_set_file_pointer(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  OS_HANDLE h = (OS_HANDLE)r->gpr[OS_RCX];
  int32_t dist_lo = (int32_t)(uint32_t)r->gpr[OS_RDX];
  uint64_t dist_hi_va = r->gpr[8];
  OS_DWORD method = (OS_DWORD)r->gpr[9];
  int32_t dist_hi = 0;
  if (dist_hi_va && m30_read_guest(g, dist_hi_va, &dist_hi, 4) != 0) {
    return m30_fault(g, e, dist_hi_va, "SetFilePointer dist_high read");
  }
  OS_DWORD res = osSetFilePointer(g->win32_rt, h, dist_lo, dist_hi_va ? &dist_hi : NULL, method);
  if (dist_hi_va) (void)m30_write_guest(g, dist_hi_va, &dist_hi, 4);
  r->gpr[OS_RAX] = (uint64_t)res;
  return HOST_RET;
}

static HostOutcome th_set_file_pointer_ex(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  OS_HANDLE h = (OS_HANDLE)r->gpr[OS_RCX];
  int64_t dist = (int64_t)r->gpr[OS_RDX];
  uint64_t out_va = r->gpr[8];
  OS_DWORD method = (OS_DWORD)r->gpr[9];
  int64_t pos = 0;
  OS_BOOL ok = osSetFilePointerEx(g->win32_rt, h, dist, out_va ? &pos : NULL, method);
  if (ok && out_va && m30_write_guest(g, out_va, &pos, 8) != 0) {
    return m30_fault(g, e, out_va, "SetFilePointerEx write");
  }
  r->gpr[OS_RAX] = (uint64_t)(uint32_t)ok;
  return HOST_RET;
}

static HostOutcome th_get_file_size_ex(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  int64_t sz = 0;
  OS_BOOL ok = osGetFileSizeEx(g->win32_rt, (OS_HANDLE)r->gpr[OS_RCX], &sz);
  if (ok && r->gpr[OS_RDX] && m30_write_guest(g, r->gpr[OS_RDX], &sz, 8) != 0) {
    return m30_fault(g, e, r->gpr[OS_RDX], "GetFileSizeEx write");
  }
  r->gpr[OS_RAX] = (uint64_t)(uint32_t)ok;
  return HOST_RET;
}

static HostOutcome th_set_end_of_file(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  (void)e;
  r->gpr[OS_RAX] = (uint64_t)(uint32_t)osSetEndOfFile(g->win32_rt, (OS_HANDLE)r->gpr[OS_RCX]);
  return HOST_RET;
}

static HostOutcome th_flush_file_buffers(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  (void)e;
  r->gpr[OS_RAX] = (uint64_t)(uint32_t)osFlushFileBuffers(g->win32_rt, (OS_HANDLE)r->gpr[OS_RCX]);
  return HOST_RET;
}

static HostOutcome th_get_file_attrs_w(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  OS_WCHAR wpath[1024];
  if (m30_read_wstr(g, r->gpr[OS_RCX], wpath, 1024) != 0) {
    return m30_fault(g, e, r->gpr[OS_RCX], "GetFileAttributesW path read");
  }
  r->gpr[OS_RAX] = (uint64_t)osGetFileAttributesW(g->win32_rt, wpath);
  return HOST_RET;
}

static HostOutcome th_get_file_attrs_a(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  char path[1024];
  if (m30_read_cstr(g, r->gpr[OS_RCX], path, sizeof(path)) != 0) {
    return m30_fault(g, e, r->gpr[OS_RCX], "GetFileAttributesA path read");
  }
  r->gpr[OS_RAX] = (uint64_t)osGetFileAttributesA(g->win32_rt, path);
  return HOST_RET;
}

static HostOutcome th_get_file_attrs_ex_w(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  OS_WCHAR wpath[1024];
  if (m30_read_wstr(g, r->gpr[OS_RCX], wpath, 1024) != 0) {
    return m30_fault(g, e, r->gpr[OS_RCX], "GetFileAttributesExW path read");
  }
  OsWin32FileAttrData data;
  memset(&data, 0, sizeof(data));
  OS_BOOL ok = osGetFileAttributesExW(g->win32_rt, wpath, (int)r->gpr[OS_RDX], &data);
  if (ok && r->gpr[8] && m30_write_guest(g, r->gpr[8], &data, sizeof(data)) != 0) {
    return m30_fault(g, e, r->gpr[8], "GetFileAttributesExW out write");
  }
  r->gpr[OS_RAX] = (uint64_t)(uint32_t)ok;
  return HOST_RET;
}

static HostOutcome th_set_file_attrs_w(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  OS_WCHAR wpath[1024];
  if (m30_read_wstr(g, r->gpr[OS_RCX], wpath, 1024) != 0) {
    return m30_fault(g, e, r->gpr[OS_RCX], "SetFileAttributesW path read");
  }
  r->gpr[OS_RAX] = (uint64_t)(uint32_t)osSetFileAttributesW(g->win32_rt, wpath, (OS_DWORD)r->gpr[OS_RDX]);
  return HOST_RET;
}

static HostOutcome th_get_file_time(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  OsFileTime c = {0}, a = {0}, w = {0};
  OS_BOOL ok = osGetFileTime(g->win32_rt, (OS_HANDLE)r->gpr[OS_RCX],
                             r->gpr[OS_RDX] ? &c : NULL,
                             r->gpr[8] ? &a : NULL,
                             r->gpr[9] ? &w : NULL);
  if (ok) {
    if (r->gpr[OS_RDX] && m30_write_guest(g, r->gpr[OS_RDX], &c, sizeof(c)) != 0) return m30_fault(g, e, r->gpr[OS_RDX], "GetFileTime c");
    if (r->gpr[8] && m30_write_guest(g, r->gpr[8], &a, sizeof(a)) != 0) return m30_fault(g, e, r->gpr[8], "GetFileTime a");
    if (r->gpr[9] && m30_write_guest(g, r->gpr[9], &w, sizeof(w)) != 0) return m30_fault(g, e, r->gpr[9], "GetFileTime w");
  }
  r->gpr[OS_RAX] = (uint64_t)(uint32_t)ok;
  return HOST_RET;
}

static HostOutcome th_set_file_time(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  OsFileTime c = {0}, a = {0}, w = {0};
  if (r->gpr[OS_RDX] && m30_read_guest(g, r->gpr[OS_RDX], &c, sizeof(c)) != 0) return m30_fault(g, e, r->gpr[OS_RDX], "SetFileTime c");
  if (r->gpr[8] && m30_read_guest(g, r->gpr[8], &a, sizeof(a)) != 0) return m30_fault(g, e, r->gpr[8], "SetFileTime a");
  if (r->gpr[9] && m30_read_guest(g, r->gpr[9], &w, sizeof(w)) != 0) return m30_fault(g, e, r->gpr[9], "SetFileTime w");
  OS_BOOL ok = osSetFileTime(g->win32_rt, (OS_HANDLE)r->gpr[OS_RCX],
                             r->gpr[OS_RDX] ? &c : NULL,
                             r->gpr[8] ? &a : NULL,
                             r->gpr[9] ? &w : NULL);
  r->gpr[OS_RAX] = (uint64_t)(uint32_t)ok;
  return HOST_RET;
}

static HostOutcome th_create_dir_w(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  OS_WCHAR wpath[1024];
  if (m30_read_wstr(g, r->gpr[OS_RCX], wpath, 1024) != 0) return m30_fault(g, e, r->gpr[OS_RCX], "CreateDirectoryW");
  r->gpr[OS_RAX] = (uint64_t)(uint32_t)osCreateDirectoryW(g->win32_rt, wpath, NULL);
  return HOST_RET;
}

static HostOutcome th_remove_dir_w(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  OS_WCHAR wpath[1024];
  if (m30_read_wstr(g, r->gpr[OS_RCX], wpath, 1024) != 0) return m30_fault(g, e, r->gpr[OS_RCX], "RemoveDirectoryW");
  r->gpr[OS_RAX] = (uint64_t)(uint32_t)osRemoveDirectoryW(g->win32_rt, wpath);
  return HOST_RET;
}

static HostOutcome th_delete_file_w(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  OS_WCHAR wpath[1024];
  if (m30_read_wstr(g, r->gpr[OS_RCX], wpath, 1024) != 0) return m30_fault(g, e, r->gpr[OS_RCX], "DeleteFileW");
  r->gpr[OS_RAX] = (uint64_t)(uint32_t)osDeleteFileW(g->win32_rt, wpath);
  return HOST_RET;
}

static HostOutcome th_move_file_ex_w(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  OS_WCHAR a[1024], b[1024];
  if (m30_read_wstr(g, r->gpr[OS_RCX], a, 1024) != 0) return m30_fault(g, e, r->gpr[OS_RCX], "MoveFileExW src");
  if (m30_read_wstr(g, r->gpr[OS_RDX], b, 1024) != 0) return m30_fault(g, e, r->gpr[OS_RDX], "MoveFileExW dst");
  r->gpr[OS_RAX] = (uint64_t)(uint32_t)osMoveFileExW(g->win32_rt, a, b, (OS_DWORD)r->gpr[8]);
  return HOST_RET;
}

static HostOutcome th_find_first_file_w(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  OS_WCHAR pat[1024];
  if (m30_read_wstr(g, r->gpr[OS_RCX], pat, 1024) != 0) return m30_fault(g, e, r->gpr[OS_RCX], "FindFirstFileW");
  OsWin32FindDataW fd;
  memset(&fd, 0, sizeof(fd));
  OS_HANDLE h = osFindFirstFileW(g->win32_rt, pat, &fd);
  if (h != OS_INVALID_HANDLE_VALUE && r->gpr[OS_RDX]) {
    if (m30_write_guest(g, r->gpr[OS_RDX], &fd, sizeof(fd)) != 0) {
      osFindClose(g->win32_rt, h);
      return m30_fault(g, e, r->gpr[OS_RDX], "FindFirstFileW out");
    }
  }
  r->gpr[OS_RAX] = (uint64_t)h;
  return HOST_RET;
}

static HostOutcome th_find_next_file_w(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  OsWin32FindDataW fd;
  memset(&fd, 0, sizeof(fd));
  OS_BOOL ok = osFindNextFileW(g->win32_rt, (OS_HANDLE)r->gpr[OS_RCX], &fd);
  if (ok && r->gpr[OS_RDX] && m30_write_guest(g, r->gpr[OS_RDX], &fd, sizeof(fd)) != 0) {
    return m30_fault(g, e, r->gpr[OS_RDX], "FindNextFileW out");
  }
  r->gpr[OS_RAX] = (uint64_t)(uint32_t)ok;
  return HOST_RET;
}

static HostOutcome th_find_close(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  (void)e;
  r->gpr[OS_RAX] = (uint64_t)(uint32_t)osFindClose(g->win32_rt, (OS_HANDLE)r->gpr[OS_RCX]);
  return HOST_RET;
}

static HostOutcome th_get_disk_free_space_ex_w(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  OS_WCHAR wpath[1024];
  const OS_WCHAR *p = NULL;
  if (r->gpr[OS_RCX]) {
    if (m30_read_wstr(g, r->gpr[OS_RCX], wpath, 1024) != 0) return m30_fault(g, e, r->gpr[OS_RCX], "GetDiskFreeSpaceExW");
    p = wpath;
  }
  uint64_t avail = 0, total = 0, tfree = 0;
  OS_BOOL ok = osGetDiskFreeSpaceExW(g->win32_rt, p, &avail, &total, &tfree);
  if (ok) {
    if (r->gpr[OS_RDX]) (void)m30_write_guest(g, r->gpr[OS_RDX], &avail, 8);
    if (r->gpr[8]) (void)m30_write_guest(g, r->gpr[8], &total, 8);
    if (r->gpr[9]) (void)m30_write_guest(g, r->gpr[9], &tfree, 8);
  }
  r->gpr[OS_RAX] = (uint64_t)(uint32_t)ok;
  return HOST_RET;
}

static HostOutcome th_lstrcmp_w(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  OS_WCHAR a[1024], b[1024];
  if (m30_read_wstr(g, r->gpr[OS_RCX], a, 1024) != 0) return m30_fault(g, e, r->gpr[OS_RCX], "lstrcmpW a");
  if (m30_read_wstr(g, r->gpr[OS_RDX], b, 1024) != 0) return m30_fault(g, e, r->gpr[OS_RDX], "lstrcmpW b");
  r->gpr[OS_RAX] = (uint64_t)(uint32_t)osWcsCmp(a, b);
  return HOST_RET;
}

// Win32 Synchronization & Mixed Waits
static HostOutcome th_create_event_w(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  OS_WCHAR wname[256];
  const OS_WCHAR *nm = NULL;
  if (r->gpr[9]) {
    if (m30_read_wstr(g, r->gpr[9], wname, 256) != 0) return m30_fault(g, e, r->gpr[9], "CreateEventW name");
    nm = wname;
  }
  r->gpr[OS_RAX] = (uint64_t)osCreateEventW(g->win32_rt, NULL, (OS_BOOL)r->gpr[OS_RDX],
                                            (OS_BOOL)r->gpr[8], nm);
  return HOST_RET;
}

static HostOutcome th_create_event_a(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  char name[256];
  const char *nm = NULL;
  if (r->gpr[9]) {
    if (m30_read_cstr(g, r->gpr[9], name, sizeof(name)) != 0) return m30_fault(g, e, r->gpr[9], "CreateEventA name");
    nm = name;
  }
  r->gpr[OS_RAX] = (uint64_t)osCreateEventA(g->win32_rt, NULL, (OS_BOOL)r->gpr[OS_RDX],
                                            (OS_BOOL)r->gpr[8], nm);
  return HOST_RET;
}

static HostOutcome th_set_event(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  (void)e;
  r->gpr[OS_RAX] = (uint64_t)(uint32_t)osSetEvent(g->win32_rt, (OS_HANDLE)r->gpr[OS_RCX]);
  return HOST_RET;
}

static HostOutcome th_reset_event(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  (void)e;
  r->gpr[OS_RAX] = (uint64_t)(uint32_t)osResetEvent(g->win32_rt, (OS_HANDLE)r->gpr[OS_RCX]);
  return HOST_RET;
}

static HostOutcome th_create_mutex_a(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  char name[256];
  const char *nm = NULL;
  if (r->gpr[8]) {
    if (m30_read_cstr(g, r->gpr[8], name, sizeof(name)) != 0) return m30_fault(g, e, r->gpr[8], "CreateMutexA");
    nm = name;
  }
  r->gpr[OS_RAX] = (uint64_t)osCreateMutexA(g->win32_rt, NULL, (OS_BOOL)r->gpr[OS_RDX], nm);
  return HOST_RET;
}

static HostOutcome th_release_mutex(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  (void)e;
  r->gpr[OS_RAX] = (uint64_t)(uint32_t)osReleaseMutex(g->win32_rt, (OS_HANDLE)r->gpr[OS_RCX]);
  return HOST_RET;
}

static HostOutcome th_create_sem_w(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  OS_WCHAR name[256];
  const OS_WCHAR *nm = NULL;
  if (r->gpr[9]) {
    if (m30_read_wstr(g, r->gpr[9], name, 256) != 0) return m30_fault(g, e, r->gpr[9], "CreateSemaphoreW");
    nm = name;
  }
  r->gpr[OS_RAX] = (uint64_t)osCreateSemaphoreW(g->win32_rt, NULL, (int32_t)r->gpr[OS_RDX],
                                                (int32_t)r->gpr[8], nm);
  return HOST_RET;
}

static HostOutcome th_create_sem_ex_w(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  uint64_t flags = 0, access = 0;
  if (m30_arg(g, r, 4, &flags) || m30_arg(g, r, 5, &access)) {
    return m30_fault(g, e, r->gpr[OS_RSP], "CreateSemaphoreExW args");
  }
  OS_WCHAR name[256];
  const OS_WCHAR *nm = NULL;
  if (r->gpr[9]) {
    if (m30_read_wstr(g, r->gpr[9], name, 256) != 0) return m30_fault(g, e, r->gpr[9], "CreateSemaphoreExW");
    nm = name;
  }
  r->gpr[OS_RAX] = (uint64_t)osCreateSemaphoreExW(g->win32_rt, NULL, (int32_t)r->gpr[OS_RDX],
                                                  (int32_t)r->gpr[8], nm, (OS_DWORD)flags, (OS_DWORD)access);
  return HOST_RET;
}

static HostOutcome th_release_sem(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  int32_t prev = 0;
  OS_BOOL ok = osReleaseSemaphore(g->win32_rt, (OS_HANDLE)r->gpr[OS_RCX],
                                  (int32_t)r->gpr[OS_RDX], r->gpr[8] ? &prev : NULL);
  if (ok && r->gpr[8] && m30_write_guest(g, r->gpr[8], &prev, 4) != 0) {
    return m30_fault(g, e, r->gpr[8], "ReleaseSemaphore prev");
  }
  r->gpr[OS_RAX] = (uint64_t)(uint32_t)ok;
  return HOST_RET;
}

static HostOutcome th_wait_single(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  (void)e;
  r->gpr[OS_RAX] = (uint64_t)osWaitForSingleObject(g->win32_rt, (OS_HANDLE)r->gpr[OS_RCX],
                                                   (OS_DWORD)r->gpr[OS_RDX]);
  return HOST_RET;
}

static HostOutcome th_wait_single_ex(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  (void)e;
  r->gpr[OS_RAX] = (uint64_t)osWaitForSingleObjectEx(g->win32_rt, (OS_HANDLE)r->gpr[OS_RCX],
                                                     (OS_DWORD)r->gpr[OS_RDX], (OS_BOOL)r->gpr[8]);
  return HOST_RET;
}

static HostOutcome th_wait_multiple(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  OS_DWORD count = (OS_DWORD)r->gpr[OS_RCX];
  uint64_t handles_va = r->gpr[OS_RDX];
  OS_BOOL wait_all = (OS_BOOL)r->gpr[8];
  OS_DWORD ms = (OS_DWORD)r->gpr[9];
  if (count == 0 || count > OS_MAXIMUM_WAIT_OBJECTS) {
    osSetLastError(OS_ERROR_INVALID_PARAMETER);
    r->gpr[OS_RAX] = OS_WAIT_FAILED;
    return HOST_RET;
  }
  OS_HANDLE handles[OS_MAXIMUM_WAIT_OBJECTS];
  if (m30_read_guest(g, handles_va, handles, (uint64_t)count * sizeof(OS_HANDLE)) != 0) {
    return m30_fault(g, e, handles_va, "WaitForMultipleObjects handles read");
  }
  r->gpr[OS_RAX] = (uint64_t)osWaitForMultipleObjects(g->win32_rt, count, handles, wait_all, ms);
  return HOST_RET;
}

// Win32 Threading & Topology
static OS_DWORD m30_thread_trampoline(void *param) {
  M30ThreadStart *ts = (M30ThreadStart *)param;
  M30Glue *g = ts->g;
  uint64_t start_va = ts->start_va;
  uint64_t arg_va = ts->param_va;
  int is_host = ts->is_host_fn;
  free(ts);

  // Give the OS layer the stack limits of the thread
  uint64_t lo = 0, hi = 0;
  osGetCurrentThreadStackLimits(&lo, &hi);
  if (lo && hi) hostThreadSetStack(g->host_rt, lo, hi);

  OS_DWORD rc = 0;
  if (is_host) {
    OsThreadStartFn fn = (OsThreadStartFn)(uintptr_t)start_va;
    rc = fn((void *)(uintptr_t)arg_va);
  } else if (g->cpu.call) {
    uint64_t ret = 0;
    uint64_t args[1] = { arg_va };
    if (g->cpu.call(g->cpu.ctx, g->host_rt, start_va, args, 1, &ret) == 0) {
      rc = (OS_DWORD)ret;
    }
  }
  hostThreadDetach(g->host_rt);
  return rc;
}

static HostOutcome th_create_thread(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  uint64_t sec = 0, stack_sz = 0, start_va = 0, param_va = 0, flags = 0, tid_va = 0;
  if (m30_arg(g, r, 0, &sec) || m30_arg(g, r, 1, &stack_sz) || m30_arg(g, r, 2, &start_va) ||
      m30_arg(g, r, 3, &param_va) || m30_arg(g, r, 4, &flags) || m30_arg(g, r, 5, &tid_va)) {
    return m30_fault(g, e, r->gpr[OS_RSP], "CreateThread args");
  }
  M30ThreadStart *ts = (M30ThreadStart *)calloc(1, sizeof(*ts));
  if (!ts) {
    osSetLastError(OS_ERROR_NOT_ENOUGH_MEMORY);
    r->gpr[OS_RAX] = 0;
    return HOST_RET;
  }
  ts->g = g;
  ts->start_va = start_va;
  ts->param_va = param_va;
  ts->is_host_fn = !m30_is_guest_va(start_va);

  OS_DWORD tid = 0;
  OS_HANDLE h = osWin32CreateThread(g->win32_rt, NULL, (size_t)stack_sz,
                                    m30_thread_trampoline, ts, (OS_DWORD)flags, &tid);
  if (!h) {
    free(ts);
    r->gpr[OS_RAX] = 0;
    return HOST_RET;
  }
  if (tid_va && m30_write_guest(g, tid_va, &tid, 4) != 0) {
    return m30_fault(g, e, tid_va, "CreateThread tid write");
  }
  r->gpr[OS_RAX] = (uint64_t)h;
  return HOST_RET;
}

static HostOutcome th_open_thread(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  (void)e;
  r->gpr[OS_RAX] = (uint64_t)osOpenThread(g->win32_rt, (OS_DWORD)r->gpr[OS_RCX],
                                          (OS_BOOL)r->gpr[OS_RDX], (OS_DWORD)r->gpr[8]);
  return HOST_RET;
}

static HostOutcome th_suspend_thread(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  (void)e;
  r->gpr[OS_RAX] = (uint64_t)osSuspendThread(g->win32_rt, (OS_HANDLE)r->gpr[OS_RCX]);
  return HOST_RET;
}

static HostOutcome th_resume_thread(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  (void)e;
  r->gpr[OS_RAX] = (uint64_t)osResumeThread(g->win32_rt, (OS_HANDLE)r->gpr[OS_RCX]);
  return HOST_RET;
}

static HostOutcome th_set_thread_prio(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  (void)e;
  r->gpr[OS_RAX] = (uint64_t)(uint32_t)osSetThreadPriority(g->win32_rt, (OS_HANDLE)r->gpr[OS_RCX],
                                                           (int)(int32_t)r->gpr[OS_RDX]);
  return HOST_RET;
}

static HostOutcome th_get_thread_prio(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  (void)e;
  r->gpr[OS_RAX] = (uint64_t)(uint32_t)osGetThreadPriority(g->win32_rt, (OS_HANDLE)r->gpr[OS_RCX]);
  return HOST_RET;
}

static HostOutcome th_get_cur_tid(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  (void)g; (void)e;
  r->gpr[OS_RAX] = (uint64_t)osGetCurrentThreadId();
  return HOST_RET;
}

static HostOutcome th_get_stack_limits(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  // The stack the title runs on, as in its TEB. The OS layer knows it only for threads of CreateThread: on the main thread and in
  // callbacks it answers with the Mac's own stack, and the title's scan of a parked thread's stack then ends before it starts.
  uint64_t lo = 0, hi = 0;
  if (!hostThreadGetStack(g->host_rt, &lo, &hi)) osGetCurrentThreadStackLimits(&lo, &hi);
  if (r->gpr[OS_RCX] && m30_write_guest(g, r->gpr[OS_RCX], &lo, 8) != 0) return m30_fault(g, e, r->gpr[OS_RCX], "StackLimits lo");
  if (r->gpr[OS_RDX] && m30_write_guest(g, r->gpr[OS_RDX], &hi, 8) != 0) return m30_fault(g, e, r->gpr[OS_RDX], "StackLimits hi");
  r->gpr[OS_RAX] = 0;
  return HOST_RET;
}

static HostOutcome th_set_thread_affinity(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  (void)e;
  r->gpr[OS_RAX] = osSetThreadAffinityMask(g->win32_rt, (OS_HANDLE)r->gpr[OS_RCX], r->gpr[OS_RDX]);
  return HOST_RET;
}

static HostOutcome th_get_thread_group_affinity(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  OsGroupAffinity aff;
  memset(&aff, 0, sizeof(aff));
  OS_BOOL ok = osGetThreadGroupAffinity(g->win32_rt, (OS_HANDLE)r->gpr[OS_RCX], &aff);
  if (ok && r->gpr[OS_RDX] && m30_write_guest(g, r->gpr[OS_RDX], &aff, sizeof(aff)) != 0) {
    return m30_fault(g, e, r->gpr[OS_RDX], "GetThreadGroupAffinity");
  }
  r->gpr[OS_RAX] = (uint64_t)(uint32_t)ok;
  return HOST_RET;
}

static HostOutcome th_set_thread_group_affinity(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  OsGroupAffinity aff, prev;
  memset(&aff, 0, sizeof(aff));
  memset(&prev, 0, sizeof(prev));
  if (m30_read_guest(g, r->gpr[OS_RDX], &aff, sizeof(aff)) != 0) {
    return m30_fault(g, e, r->gpr[OS_RDX], "SetThreadGroupAffinity in");
  }
  OS_BOOL ok = osSetThreadGroupAffinity(g->win32_rt, (OS_HANDLE)r->gpr[OS_RCX], &aff,
                                        r->gpr[8] ? &prev : NULL);
  if (ok && r->gpr[8] && m30_write_guest(g, r->gpr[8], &prev, sizeof(prev)) != 0) {
    return m30_fault(g, e, r->gpr[8], "SetThreadGroupAffinity prev");
  }
  r->gpr[OS_RAX] = (uint64_t)(uint32_t)ok;
  return HOST_RET;
}

static HostOutcome th_set_thread_ideal_proc(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  OsProcessorNumber ideal, prev;
  memset(&ideal, 0, sizeof(ideal));
  memset(&prev, 0, sizeof(prev));
  if (m30_read_guest(g, r->gpr[OS_RDX], &ideal, sizeof(ideal)) != 0) {
    return m30_fault(g, e, r->gpr[OS_RDX], "SetThreadIdealProcessorEx in");
  }
  OS_BOOL ok = osSetThreadIdealProcessorEx(g->win32_rt, (OS_HANDLE)r->gpr[OS_RCX], &ideal,
                                           r->gpr[8] ? &prev : NULL);
  if (ok && r->gpr[8] && m30_write_guest(g, r->gpr[8], &prev, sizeof(prev)) != 0) {
    return m30_fault(g, e, r->gpr[8], "SetThreadIdealProcessorEx prev");
  }
  r->gpr[OS_RAX] = (uint64_t)(uint32_t)ok;
  return HOST_RET;
}

static HostOutcome th_set_proc_prio_boost(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  (void)g; (void)e;
  r->gpr[OS_RAX] = (uint64_t)(uint32_t)osSetProcessPriorityBoost((OS_HANDLE)r->gpr[OS_RCX],
                                                                 (OS_BOOL)r->gpr[OS_RDX]);
  return HOST_RET;
}

// Win32 threadpool
static void m30_tp_work_trampoline(OsTpCallbackInstance *inst, void *ctx, OsTpWork *work) {
  M30TpWrap *w = (M30TpWrap *)ctx;
  if (w->is_host_cb) {
    OsTpWorkCallback fn = (OsTpWorkCallback)(uintptr_t)w->cb_va;
    fn(inst, (void *)(uintptr_t)w->ctx_va, work);
  } else if (w->g->cpu.call) {
    uint64_t args[3] = { (uint64_t)(uintptr_t)inst, w->ctx_va, (uint64_t)(uintptr_t)w };
    uint64_t ret = 0;
    (void)w->g->cpu.call(w->g->cpu.ctx, w->g->host_rt, w->cb_va, args, 3, &ret);
  }
}

static void m30_tp_timer_trampoline(OsTpCallbackInstance *inst, void *ctx, OsTpTimer *timer) {
  M30TpWrap *w = (M30TpWrap *)ctx;
  if (w->is_host_cb) {
    OsTpTimerCallback fn = (OsTpTimerCallback)(uintptr_t)w->cb_va;
    fn(inst, (void *)(uintptr_t)w->ctx_va, timer);
  } else if (w->g->cpu.call) {
    uint64_t args[3] = { (uint64_t)(uintptr_t)inst, w->ctx_va, (uint64_t)(uintptr_t)w };
    uint64_t ret = 0;
    (void)w->g->cpu.call(w->g->cpu.ctx, w->g->host_rt, w->cb_va, args, 3, &ret);
  }
}

static void m30_tp_untrack(M30Glue *g, M30TpWrap *w) {
  pthread_mutex_lock(&g->track_mu);
  M30TpWrap **pp = &g->tp_head;
  while (*pp) {
    if (*pp == w) {
      *pp = w->next;
      break;
    }
    pp = &(*pp)->next;
  }
  pthread_mutex_unlock(&g->track_mu);
}

static HostOutcome th_tp_create_work(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  (void)e;
  M30TpWrap *w = (M30TpWrap *)calloc(1, sizeof(*w));
  if (!w) {
    osSetLastError(OS_ERROR_NOT_ENOUGH_MEMORY);
    r->gpr[OS_RAX] = 0;
    return HOST_RET;
  }
  w->g = g;
  w->cb_va = r->gpr[OS_RCX];
  w->ctx_va = r->gpr[OS_RDX];
  w->is_host_cb = !m30_is_guest_va(w->cb_va);
  w->work = osCreateThreadpoolWork(g->win32_rt, m30_tp_work_trampoline, w);
  if (!w->work) {
    free(w);
    r->gpr[OS_RAX] = 0;
    return HOST_RET;
  }
  pthread_mutex_lock(&g->track_mu);
  w->next = g->tp_head;
  g->tp_head = w;
  pthread_mutex_unlock(&g->track_mu);
  r->gpr[OS_RAX] = (uint64_t)(uintptr_t)w;
  return HOST_RET;
}

static HostOutcome th_tp_submit_work(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  (void)g; (void)e;
  M30TpWrap *w = (M30TpWrap *)(uintptr_t)r->gpr[OS_RCX];
  if (w && w->work) osSubmitThreadpoolWork(w->work);
  r->gpr[OS_RAX] = 0;
  return HOST_RET;
}

static HostOutcome th_tp_wait_work(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  (void)g; (void)e;
  M30TpWrap *w = (M30TpWrap *)(uintptr_t)r->gpr[OS_RCX];
  if (w && w->work) osWaitForThreadpoolWorkCallbacks(w->work, (OS_BOOL)r->gpr[OS_RDX]);
  r->gpr[OS_RAX] = 0;
  return HOST_RET;
}

static HostOutcome th_tp_close_work(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  (void)e;
  M30TpWrap *w = (M30TpWrap *)(uintptr_t)r->gpr[OS_RCX];
  if (w) {
    m30_tp_untrack(g, w);
    if (w->work) osCloseThreadpoolWorkCtx(w->work, free);   // callbacks still to come need w: it goes with the last one
    else free(w);
  }
  r->gpr[OS_RAX] = 0;
  return HOST_RET;
}

static HostOutcome th_tp_create_timer(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  (void)e;
  M30TpWrap *w = (M30TpWrap *)calloc(1, sizeof(*w));
  if (!w) {
    osSetLastError(OS_ERROR_NOT_ENOUGH_MEMORY);
    r->gpr[OS_RAX] = 0;
    return HOST_RET;
  }
  w->g = g;
  w->cb_va = r->gpr[OS_RCX];
  w->ctx_va = r->gpr[OS_RDX];
  w->is_host_cb = !m30_is_guest_va(w->cb_va);
  w->timer = osCreateThreadpoolTimer(g->win32_rt, m30_tp_timer_trampoline, w);
  if (!w->timer) {
    free(w);
    r->gpr[OS_RAX] = 0;
    return HOST_RET;
  }
  pthread_mutex_lock(&g->track_mu);
  w->next = g->tp_head;
  g->tp_head = w;
  pthread_mutex_unlock(&g->track_mu);
  r->gpr[OS_RAX] = (uint64_t)(uintptr_t)w;
  return HOST_RET;
}

static HostOutcome th_tp_set_timer(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  M30TpWrap *w = (M30TpWrap *)(uintptr_t)r->gpr[OS_RCX];
  uint64_t due_va = r->gpr[OS_RDX];
  OS_DWORD period_ms = (OS_DWORD)r->gpr[8];
  OS_DWORD window_ms = (OS_DWORD)r->gpr[9];
  OsFileTime ft = {0};
  const OsFileTime *ftp = NULL;
  if (due_va) {
    if (m30_read_guest(g, due_va, &ft, sizeof(ft)) != 0) return m30_fault(g, e, due_va, "SetThreadpoolTimer due");
    ftp = &ft;
  }
  if (w && w->timer) osSetThreadpoolTimer(w->timer, ftp, period_ms, window_ms);
  r->gpr[OS_RAX] = 0;
  return HOST_RET;
}

static HostOutcome th_tp_wait_timer(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  (void)g; (void)e;
  M30TpWrap *w = (M30TpWrap *)(uintptr_t)r->gpr[OS_RCX];
  if (w && w->timer) osWaitForThreadpoolTimerCallbacks(w->timer, (OS_BOOL)r->gpr[OS_RDX]);
  r->gpr[OS_RAX] = 0;
  return HOST_RET;
}

static HostOutcome th_tp_close_timer(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  (void)e;
  M30TpWrap *w = (M30TpWrap *)(uintptr_t)r->gpr[OS_RCX];
  if (w) {
    m30_tp_untrack(g, w);
    if (w->timer) osCloseThreadpoolTimerCtx(w->timer, free);
    else free(w);
  }
  r->gpr[OS_RAX] = 0;
  return HOST_RET;
}

static HostOutcome th_tp_may_run_long(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  (void)g; (void)e;
  r->gpr[OS_RAX] = (uint64_t)(uint32_t)osCallbackMayRunLong((OsTpCallbackInstance *)(uintptr_t)r->gpr[OS_RCX]);
  return HOST_RET;
}

static HostOutcome th_tp_disassociate(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  (void)g; (void)e;
  osDisassociateCurrentThreadFromCallback((OsTpCallbackInstance *)(uintptr_t)r->gpr[OS_RCX]);
  r->gpr[OS_RAX] = 0;
  return HOST_RET;
}

// Bridge 4: DirectStorage / GameInput / XAudio2 / AcpHal Apu*

// Return values differ: osVfsResolveW returns 1=ok/0=err; DirectStorage expects 0=ok/-1=err.
static int m30_ds_resolve_path(void *ctx, const WCHAR *guest_path, char *out_path, size_t out_cap) {
  M30Glue *g = (M30Glue *)ctx;
  if (!g || !g->win32_rt) return -1;
  int ok = osVfsResolveW(g->win32_rt, (const OS_WCHAR *)guest_path, 1, out_path, out_cap);
  return ok ? 0 : -1;
}

static void *m30_ds_mem_begin(void *ctx, uint64_t va, uint64_t bytes, uint32_t access, uint64_t *bad) {
  M30Glue *g = (M30Glue *)ctx;
  if (!g || !g->space || !g->space->mem.hostBegin) return NULL;
  return g->space->mem.hostBegin(g->space->mem.ctx, va, bytes, access, bad);
}

static void m30_ds_mem_end(void *ctx, uint64_t va, uint64_t bytes) {
  M30Glue *g = (M30Glue *)ctx;
  if (!g || !g->space || !g->space->mem.hostEnd) return;
  g->space->mem.hostEnd(g->space->mem.ctx, va, bytes);
}

static HRESULT m30_ds_signal_fence(void *ctx, void *fence, uint64_t value) {
  M30Glue *g = (M30Glue *)ctx;
  if (g && g->ds_signal_fence) {
    return g->ds_signal_fence(g->ds_fence_ctx, fence, value);
  }
  return S_OK;
}

static void m30_ds_set_event(void *ctx, HANDLE event) {
  M30Glue *g = (M30Glue *)ctx;
  if (g && g->win32_rt && event) {
    (void)osSetEvent(g->win32_rt, (OS_HANDLE)(uintptr_t)event);
  }
}

// IDStorageFactory proxy: keeps E_ACCESSDENIED for a path that leaves the drive's root
static HRESULT m30_dsf_qi(void *This, REFIID riid, void **ppv) {
  M30DStorageFactoryProxy *p = (M30DStorageFactoryProxy *)This;
  if (!ppv) return E_POINTER;
  *ppv = NULL;
  if (!riid) return E_INVALIDARG;
  if (xnGuidEqual(riid, &XN_IID_IUnknown) || xnGuidEqual(riid, &IID_IDStorageFactory)) {
    atomic_fetch_add_explicit(&p->refcount, 1, memory_order_relaxed);
    *ppv = p;
    return S_OK;
  }
  return E_NOINTERFACE;
}

static ULONG m30_dsf_addref(void *This) {
  M30DStorageFactoryProxy *p = (M30DStorageFactoryProxy *)This;
  return atomic_fetch_add_explicit(&p->refcount, 1, memory_order_relaxed) + 1u;
}

static ULONG m30_dsf_release(void *This) {
  M30DStorageFactoryProxy *p = (M30DStorageFactoryProxy *)This;
  uint32_t prev = atomic_fetch_sub_explicit(&p->refcount, 1, memory_order_acq_rel);
  if (prev == 1u) {
    if (p->inner) p->inner->v->Release(p->inner);
    free(p);
    return 0;
  }
  return prev - 1u;
}

static HRESULT m30_dsf_create_queue(void *This, const DSTORAGE_QUEUE_DESC *desc,
                                    REFIID riid, void **ppv) {
  M30DStorageFactoryProxy *p = (M30DStorageFactoryProxy *)This;
  return p->inner->v->CreateQueue(p->inner, desc, riid, ppv);
}

static HRESULT m30_dsf_open_file(void *This, const WCHAR *path, REFIID riid, void **ppv) {
  M30DStorageFactoryProxy *p = (M30DStorageFactoryProxy *)This;
  osSetLastError(OS_ERROR_SUCCESS);
  HRESULT hr = p->inner->v->OpenFile(p->inner, path, riid, ppv);
  if (XN_FAILED(hr) && osGetLastError() == OS_ERROR_ACCESS_DENIED) {
    return E_ACCESSDENIED;
  }
  return hr;
}

static HRESULT m30_dsf_create_status_array(void *This, UINT32 cap, const char *name,
                                           REFIID riid, void **ppv) {
  M30DStorageFactoryProxy *p = (M30DStorageFactoryProxy *)This;
  return p->inner->v->CreateStatusArray(p->inner, cap, name, riid, ppv);
}

static void m30_dsf_set_debug_flags(void *This, UINT32 flags) {
  M30DStorageFactoryProxy *p = (M30DStorageFactoryProxy *)This;
  p->inner->v->SetDebugFlags(p->inner, flags);
}

static HRESULT m30_dsf_set_staging_size(void *This, UINT32 size) {
  M30DStorageFactoryProxy *p = (M30DStorageFactoryProxy *)This;
  return p->inner->v->SetStagingBufferSize(p->inner, size);
}

static const IDStorageFactoryVtbl g_m30_dsf_vtbl = {
  .QueryInterface       = m30_dsf_qi,
  .AddRef               = m30_dsf_addref,
  .Release              = m30_dsf_release,
  .CreateQueue          = m30_dsf_create_queue,
  .OpenFile             = m30_dsf_open_file,
  .CreateStatusArray    = m30_dsf_create_status_array,
  .SetDebugFlags        = m30_dsf_set_debug_flags,
  .SetStagingBufferSize = m30_dsf_set_staging_size,
};

static HostOutcome th_dstorage_get_factory(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  uint64_t riid_va = r->gpr[OS_RCX];
  uint64_t ppv_va = r->gpr[OS_RDX];
  if (!ppv_va) {
    r->gpr[OS_RAX] = (uint64_t)(uint32_t)E_POINTER;
    return HOST_RET;
  }
  GUID iid;
  if (!riid_va) {
    r->gpr[OS_RAX] = (uint64_t)(uint32_t)E_INVALIDARG;
    return HOST_RET;
  }
  if (m30_read_guest(g, riid_va, &iid, sizeof(iid)) != 0) {
    return m30_fault(g, e, riid_va, "DStorageGetFactory riid read");
  }

  IDStorageFactory *inner = NULL;
  HRESULT hr = xnativeDStorageCreateFactory(&g->ds_ops, &iid, (void **)&inner);
  uint64_t out_ptr = 0;
  if (XN_SUCCEEDED(hr) && inner) {
    M30DStorageFactoryProxy *proxy = (M30DStorageFactoryProxy *)calloc(1, sizeof(*proxy));
    if (!proxy) {
      inner->v->Release(inner);
      hr = E_OUTOFMEMORY;
    } else {
      proxy->iface.v = &g_m30_dsf_vtbl;
      proxy->inner = inner;
      proxy->g = g;
      atomic_init(&proxy->refcount, 1u);
      out_ptr = (uint64_t)(uintptr_t)&proxy->iface;
    }
  }
  if (m30_write_guest(g, ppv_va, &out_ptr, 8) != 0) {
    if (out_ptr) {
      IDStorageFactory *f = (IDStorageFactory *)(uintptr_t)out_ptr;
      f->v->Release(f);
    }
    return m30_fault(g, e, ppv_va, "DStorageGetFactory ppv write");
  }
  r->gpr[OS_RAX] = (uint64_t)(uint32_t)hr;
  return HOST_RET;
}

static HostOutcome th_gameinput_create(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  uint64_t pp_va = r->gpr[OS_RCX];
  if (!pp_va) {
    r->gpr[OS_RAX] = (uint64_t)(uint32_t)E_POINTER;
    return HOST_RET;
  }
  IGameInput *gi = NULL;
  HRESULT hr = GameInputCreate(&gi);
  uint64_t out_ptr = (uint64_t)(uintptr_t)gi;
  if (m30_write_guest(g, pp_va, &out_ptr, 8) != 0) {
    if (gi) gi->v->Release(gi);
    return m30_fault(g, e, pp_va, "GameInputCreate out write");
  }
  r->gpr[OS_RAX] = (uint64_t)(uint32_t)hr;
  return HOST_RET;
}

static HostOutcome th_xaudio2_create(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  uint64_t pp_va = r->gpr[OS_RCX];
  uint32_t flags = (uint32_t)r->gpr[OS_RDX];
  uint32_t proc = (uint32_t)r->gpr[8];
  if (!pp_va) {
    r->gpr[OS_RAX] = (uint64_t)(uint32_t)E_POINTER;
    return HOST_RET;
  }
  IXAudio2 *xa = NULL;
  HRESULT hr = XAudio2Create(&xa, flags, proc);
  uint64_t out_ptr = (uint64_t)(uintptr_t)xa;
  if (m30_write_guest(g, pp_va, &out_ptr, 8) != 0) {
    if (xa) xa->v->Release(xa);
    return m30_fault(g, e, pp_va, "XAudio2Create out write");
  }
  r->gpr[OS_RAX] = (uint64_t)(uint32_t)hr;
  return HOST_RET;
}

static HostOutcome th_apu_create_heap(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  (void)g; (void)e;
  HRESULT hr = ApuCreateHeap((uint32_t)r->gpr[OS_RCX], (uint32_t)r->gpr[OS_RDX]);
  r->gpr[OS_RAX] = (uint64_t)(uint32_t)hr;
  return HOST_RET;
}

static HostOutcome th_apu_alloc(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  uint64_t va_out_guest = 0, apu_out_guest = 0, sz = 0, align = 0, flags = 0;
  if (m30_arg(g, r, 0, &va_out_guest) || m30_arg(g, r, 1, &apu_out_guest) ||
      m30_arg(g, r, 2, &sz) || m30_arg(g, r, 3, &align) || m30_arg(g, r, 4, &flags)) {
    return m30_fault(g, e, r->gpr[OS_RSP], "ApuAlloc args");
  }
  void *host_va = NULL;
  XN_APU_ADDRESS apu_addr = 0;
  HRESULT hr = ApuAlloc(&host_va, apu_out_guest ? &apu_addr : NULL,
                        (uint32_t)sz, (uint32_t)align, (uint32_t)flags);
  if (XN_SUCCEEDED(hr)) {
    uint64_t p = (uint64_t)(uintptr_t)host_va;
    if (va_out_guest && m30_write_guest(g, va_out_guest, &p, 8) != 0) {
      ApuFree(host_va);
      return m30_fault(g, e, va_out_guest, "ApuAlloc va_out write");
    }
    if (apu_out_guest && m30_write_guest(g, apu_out_guest, &apu_addr, 4) != 0) {
      ApuFree(host_va);
      return m30_fault(g, e, apu_out_guest, "ApuAlloc apu_out write");
    }
  }
  r->gpr[OS_RAX] = (uint64_t)(uint32_t)hr;
  return HOST_RET;
}

static HostOutcome th_apu_free(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  (void)g; (void)e;
  HRESULT hr = ApuFree((void *)(uintptr_t)r->gpr[OS_RCX]);
  r->gpr[OS_RAX] = (uint64_t)(uint32_t)hr;
  return HOST_RET;
}

static HostOutcome th_apu_is_valid(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  (void)g; (void)e;
  int32_t v = ApuIsVirtualAddressValid((const void *)(uintptr_t)r->gpr[OS_RCX],
                                       (uint32_t)r->gpr[OS_RDX]);
  r->gpr[OS_RAX] = (uint64_t)(uint32_t)v;
  return HOST_RET;
}

static HostOutcome th_apu_map_va(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  (void)g; (void)e;
  r->gpr[OS_RAX] = (uint64_t)ApuMapVirtualAddress((const void *)(uintptr_t)r->gpr[OS_RCX]);
  return HOST_RET;
}

static HostOutcome th_apu_map_apu(M30Glue *g, const HostThunkEntry *e, HostRegs *r) {
  (void)g; (void)e;
  r->gpr[OS_RAX] = (uint64_t)(uintptr_t)ApuMapApuAddress((XN_APU_ADDRESS)r->gpr[OS_RCX]);
  return HOST_RET;
}

// Registration of all bridges

static void m30_bind_symbol_family(M30Glue *g, const char *dll_or_family, const char *name,
                                   uint32_t ordinal, M30ThunkFn fn, M30Provider prov) {
  HostRegistry *reg = hostRegistry(g->host_rt);
  uint32_t n = hostCount(reg);
  for (uint32_t i = 0; i < n; i++) {
    const HostThunkEntry *e = hostEntry(reg, i);
    if (!e || (e->flags & HOST_F_DATA)) continue;

    int name_match = name ? (e->name && !strcmp(e->name, name))
                          : (!e->name && e->ordinal == ordinal);
    if (!name_match) continue;

    int dll_match = 0;
    if (!strcmp(dll_or_family, "kernel32_fam")) {
      dll_match = (!strcasecmp(e->dll, "KERNEL32.dll") ||
                   !strncasecmp(e->dll, "api-ms-win-core-", 16));
    } else {
      dll_match = !strcasecmp(e->dll, dll_or_family);
    }
    if (!dll_match) continue;

    M30Override *ov = &g->overrides[i];
    ov->fn = fn;
    ov->provider = prov;
    ov->status = HOST_IMPL;
    ov->upgraded_from_trap = (e->status == HOST_TRAP_UNIMPL);
  }
}

static void m30_install_overrides(M30Glue *g) {
  HostRegistry *reg = hostRegistry(g->host_rt);
  uint32_t n = hostCount(reg);

  // Defaults from the host runtime
  for (uint32_t i = 0; i < n; i++) {
    const HostThunkEntry *e = hostEntry(reg, i);
    g->overrides[i].fn = NULL;
    g->overrides[i].provider = M30_PROV_TASK_L;
    g->overrides[i].status = e ? e->status : HOST_TRAP_UNIMPL;
    g->overrides[i].upgraded_from_trap = 0;
  }

  // Bridge 2: SEH / FH3 / FH4 (13 HOST_F_HOOK entries and 2 UnhandledExceptionFilter). The HOST_F_HOOK entries go through hostInvoke to HostEhOps (fn
  // == NULL).
  for (uint32_t i = 0; i < n; i++) {
    const HostThunkEntry *e = hostEntry(reg, i);
    if (!e || !(e->flags & HOST_F_HOOK)) continue;
    // Skip the internal error_category::slot (not a thrower; it stays a trap)
    if (e->flags & HOST_F_INTERNAL) continue;
    g->overrides[i].fn = NULL; // goes through hostThrow/v_throw/v_personality -> HostEhOps -> the OS layer
    g->overrides[i].provider = M30_PROV_TASK_M_EH;
    g->overrides[i].status = HOST_IMPL;
    g->overrides[i].upgraded_from_trap = (e->status == HOST_TRAP_UNIMPL);
  }
  m30_bind_symbol_family(g, "kernel32_fam", "UnhandledExceptionFilter", 0,
                         th_unhandled_exception_filter, M30_PROV_TASK_M_EH);

  // Bridge 3: Win32 file I/O, OVERLAPPED, VFS, sync, threading and threadpool. Only here, not in the host runtime: threadpool (10)
  m30_bind_symbol_family(g, "kernel32_fam", "CreateThreadpoolWork", 0, th_tp_create_work, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "SubmitThreadpoolWork", 0, th_tp_submit_work, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "WaitForThreadpoolWorkCallbacks", 0, th_tp_wait_work, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "CloseThreadpoolWork", 0, th_tp_close_work, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "CreateThreadpoolTimer", 0, th_tp_create_timer, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "SetThreadpoolTimer", 0, th_tp_set_timer, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "WaitForThreadpoolTimerCallbacks", 0, th_tp_wait_timer, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "CloseThreadpoolTimer", 0, th_tp_close_timer, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "CallbackMayRunLong", 0, th_tp_may_run_long, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "DisassociateCurrentThreadFromCallback", 0, th_tp_disassociate, M30_PROV_TASK_M_WIN32);
  //   File enumeration & disk space (4)
  m30_bind_symbol_family(g, "kernel32_fam", "FindFirstFileW", 0, th_find_first_file_w, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "FindNextFileW", 0, th_find_next_file_w, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "FindClose", 0, th_find_close, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "GetDiskFreeSpaceExW", 0, th_get_disk_free_space_ex_w, M30_PROV_TASK_M_WIN32);
  //   Threading & topology (7)
  m30_bind_symbol_family(g, "kernel32_fam", "OpenThread", 0, th_open_thread, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "SuspendThread", 0, th_suspend_thread, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "SetThreadIdealProcessorEx", 0, th_set_thread_ideal_proc, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "SetProcessPriorityBoost", 0, th_set_proc_prio_boost, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "GetThreadGroupAffinity", 0, th_get_thread_group_affinity, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "SetThreadGroupAffinity", 0, th_set_thread_group_affinity, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "SetThreadAffinityMask", 0, th_set_thread_affinity, M30_PROV_TASK_M_WIN32);
  //   Wide string comparison (1)
  m30_bind_symbol_family(g, "kernel32_fam", "lstrcmpW", 0, th_lstrcmp_w, M30_PROV_TASK_M_WIN32);

  // Also in the host runtime, but sent to the OS layer's one engine for handles, VFS, OVERLAPPED and TLS:
  m30_bind_symbol_family(g, "kernel32_fam", "GetLastError", 0, th_get_last_error, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "FormatMessageA", 0, th_format_message, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "SetLastError", 0, th_set_last_error, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "CloseHandle", 0, th_close_handle, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "CreateFileW", 0, th_create_file_w, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "CreateFileA", 0, th_create_file_a, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "CreateFile2", 0, th_create_file2, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "ReadFile", 0, th_read_file, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "WriteFile", 0, th_write_file, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "SetFilePointer", 0, th_set_file_pointer, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "SetFilePointerEx", 0, th_set_file_pointer_ex, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "GetFileSizeEx", 0, th_get_file_size_ex, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "SetEndOfFile", 0, th_set_end_of_file, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "FlushFileBuffers", 0, th_flush_file_buffers, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "GetFileAttributesW", 0, th_get_file_attrs_w, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "GetFileAttributesA", 0, th_get_file_attrs_a, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "GetFileAttributesExW", 0, th_get_file_attrs_ex_w, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "SetFileAttributesW", 0, th_set_file_attrs_w, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "GetFileTime", 0, th_get_file_time, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "SetFileTime", 0, th_set_file_time, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "CreateDirectoryW", 0, th_create_dir_w, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "RemoveDirectoryW", 0, th_remove_dir_w, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "DeleteFileW", 0, th_delete_file_w, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "MoveFileExW", 0, th_move_file_ex_w, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "CreateEventW", 0, th_create_event_w, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "CreateEventA", 0, th_create_event_a, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "SetEvent", 0, th_set_event, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "ResetEvent", 0, th_reset_event, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "CreateMutexA", 0, th_create_mutex_a, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "ReleaseMutex", 0, th_release_mutex, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "CreateSemaphoreW", 0, th_create_sem_w, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "CreateSemaphoreExW", 0, th_create_sem_ex_w, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "ReleaseSemaphore", 0, th_release_sem, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "WaitForSingleObject", 0, th_wait_single, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "WaitForSingleObjectEx", 0, th_wait_single_ex, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "WaitForMultipleObjects", 0, th_wait_multiple, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "CreateThread", 0, th_create_thread, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "ResumeThread", 0, th_resume_thread, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "SetThreadPriority", 0, th_set_thread_prio, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "GetThreadPriority", 0, th_get_thread_prio, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "GetCurrentThreadId", 0, th_get_cur_tid, M30_PROV_TASK_M_WIN32);
  m30_bind_symbol_family(g, "kernel32_fam", "GetCurrentThreadStackLimits", 0, th_get_stack_limits, M30_PROV_TASK_M_WIN32);

  // Bridge 4: app I/O (9 symbols)
  m30_bind_symbol_family(g, "XCRDAPI.dll", "DStorageGetFactory", 0, th_dstorage_get_factory, M30_PROV_TASK_O_DSTORAGE);
  m30_bind_symbol_family(g, "GameInput.dll", NULL, 1, th_gameinput_create, M30_PROV_TASK_O_INPUT);
  m30_bind_symbol_family(g, "XAudio2_9.dll", NULL, 1, th_xaudio2_create, M30_PROV_TASK_O_AUDIO);
  m30_bind_symbol_family(g, "AcpHal.dll", "ApuCreateHeap", 0, th_apu_create_heap, M30_PROV_TASK_O_AUDIO);
  m30_bind_symbol_family(g, "AcpHal.dll", "ApuAlloc", 0, th_apu_alloc, M30_PROV_TASK_O_AUDIO);
  m30_bind_symbol_family(g, "AcpHal.dll", "ApuFree", 0, th_apu_free, M30_PROV_TASK_O_AUDIO);
  m30_bind_symbol_family(g, "AcpHal.dll", "ApuIsVirtualAddressValid", 0, th_apu_is_valid, M30_PROV_TASK_O_AUDIO);
  m30_bind_symbol_family(g, "AcpHal.dll", "ApuMapVirtualAddress", 0, th_apu_map_va, M30_PROV_TASK_O_AUDIO);
  m30_bind_symbol_family(g, "AcpHal.dll", "ApuMapApuAddress", 0, th_apu_map_apu, M30_PROV_TASK_O_AUDIO);
}

// Public API

M30Glue *m30GlueCreate(const M30GlueConfig *cfg, OsErr *why) {
  OsErr local_err = OS_OK;
  if (!why) why = &local_err;
  *why = OS_E_ARG;
  if (!cfg || !cfg->space || !cfg->mem.reserve || !cfg->mem.hostBegin) return NULL;

  M30Glue *g = (M30Glue *)calloc(1, sizeof(*g));
  if (!g) {
    *why = OS_E_NOMEM;
    return NULL;
  }
  g->mem = cfg->mem;
  g->space = cfg->space;
  g->cpu = cfg->cpu;
  g->user_eh_cbs = cfg->eh_cbs;
  g->trap = cfg->trap;
  g->trap_ctx = cfg->trap_ctx;
  g->ds_signal_fence = cfg->ds_signal_fence;
  g->ds_fence_ctx = cfg->ds_fence_ctx;
  pthread_mutex_init(&g->track_mu, NULL);

  // 1) HostRt
  HostOptions ho;
  memset(&ho, 0, sizeof(ho));
  ho.mem = cfg->mem;
  ho.try_move = cfg->try_move;
  ho.try_fill = cfg->try_fill;
  ho.space = cfg->space;
  ho.phys = cfg->phys;
  ho.cpu = cfg->cpu;
  ho.trap = cfg->trap;
  ho.trap_ctx = cfg->trap_ctx;
  ho.exit = cfg->exit;
  ho.exit_ctx = cfg->exit_ctx;
  ho.log = cfg->log;
  ho.log_ctx = cfg->log_ctx;
  ho.fs_root = cfg->drive_g_root;
  ho.command_line = cfg->command_line;
  ho.assume_abi = cfg->assume_abi;

  g->host_rt = hostCreate(&ho, why);
  if (!g->host_rt) goto fail;

  // 2) OsEhRuntime + the personality resolver for several modules
  OsEhCallbacks eh_cbs;
  memset(&eh_cbs, 0, sizeof(eh_cbs));
  eh_cbs.user_ctx = g;
  eh_cbs.call_filter = m30_eh_cb_filter;
  eh_cbs.call_finally = m30_eh_cb_finally;
  eh_cbs.call_dtor = m30_eh_cb_dtor;
  eh_cbs.call_catch = m30_eh_cb_catch;
  eh_cbs.call_custom_personality = m30_eh_personality_resolver;

  g->eh_rt = osEhCreate(cfg->space, &eh_cbs);
  if (!g->eh_rt) {
    *why = OS_E_NOMEM;
    goto fail;
  }
  m30_eh_map_add(g->eh_rt, g);

  // The host runtime's personality thunk VAs, registered in the OS layer
  const HostThunkEntry *e_cspec = NULL, *e_fh3 = NULL, *e_fh4 = NULL;
  HostRegistry *reg = hostRegistry(g->host_rt);
  if (hostLookup(reg, "VCRUNTIME140.dll", "__C_specific_handler", 0, &e_cspec) == OS_OK && e_cspec) {
    g->va_c_specific = e_cspec->va;
  }
  if (hostLookup(reg, "VCRUNTIME140.dll", "__CxxFrameHandler3", 0, &e_fh3) == OS_OK && e_fh3) {
    g->va_cxx_fh3 = e_fh3->va;
  }
  if (hostLookup(reg, "VCRUNTIME140_1.dll", "__CxxFrameHandler4", 0, &e_fh4) == OS_OK && e_fh4) {
    g->va_cxx_fh4 = e_fh4->va;
  }
  osEhRegisterPersonalities(g->eh_rt, g->va_c_specific, g->va_cxx_fh3, g->va_cxx_fh4);

  // HostEhOps of this bridge
  HostEhOps eh_ops = {
    .ctx = g,
    .raise = m30_eh_raise,
    .personality = m30_eh_personality_thunk,
  };
  hostSetEh(g->host_rt, &eh_ops);

  // 3) OsTlsRegistry + OsWin32Runtime
  g->tls_reg = osTlsRegistryCreate();
  if (!g->tls_reg) {
    *why = OS_E_NOMEM;
    goto fail;
  }

  OsWin32Config wcfg;
  memset(&wcfg, 0, sizeof(wcfg));
  wcfg.drive_g_root = cfg->drive_g_root;
  wcfg.drive_t_root = cfg->drive_t_root;
  wcfg.drive_d_root = cfg->drive_d_root;
  wcfg.drive_c_root = cfg->drive_c_root;
  wcfg.space = cfg->space;
  wcfg.tls_reg = g->tls_reg;
  wcfg.io_workers = cfg->io_workers ? cfg->io_workers : 2u;
  wcfg.tp_workers = cfg->tp_workers ? cfg->tp_workers : 4u;

  g->win32_rt = osWin32Create(&wcfg);
  if (!g->win32_rt) {
    *why = OS_E_NOMEM;
    goto fail;
  }

  // 4) DirectStorage host ops (VFS and events: OS layer, memory: guest memory)
  memset(&g->ds_ops, 0, sizeof(g->ds_ops));
  g->ds_ops.ctx = g;
  g->ds_ops.resolve_path = m30_ds_resolve_path;
  g->ds_ops.mem_host_begin = m30_ds_mem_begin;
  g->ds_ops.mem_host_end = m30_ds_mem_end;
  g->ds_ops.signal_fence = m30_ds_signal_fence;
  g->ds_ops.set_event = m30_ds_set_event;
  g->ds_ops.root_dir = cfg->drive_g_root;
  g->ds_ops.worker_threads = cfg->ds_workers ? cfg->ds_workers : 4u;
  xnativeDStorageSetDefaultHostOps(&g->ds_ops);

  // 5) The override table, parallel to HostRegistry
  g->override_count = hostCount(reg);
  g->overrides = (M30Override *)calloc(g->override_count, sizeof(*g->overrides));
  if (!g->overrides) {
    *why = OS_E_NOMEM;
    goto fail;
  }
  m30_install_overrides(g);

  *why = OS_OK;
  return g;

fail:
  m30GlueDestroy(g);
  return NULL;
}

void m30GlueDestroy(M30Glue *g) {
  if (!g) return;

  // The order of teardown matters: 1) Drain and close pending OVERLAPPED contexts and leftover threadpool wraps
  if (g->win32_rt) {
    m30_async_reap_completed(g, 1);

    pthread_mutex_lock(&g->track_mu);
    M30TpWrap *tw = g->tp_head;
    g->tp_head = NULL;
    pthread_mutex_unlock(&g->track_mu);
    while (tw) {
      M30TpWrap *next = tw->next;
      if (tw->work) {
        osWaitForThreadpoolWorkCallbacks(tw->work, 1);
        osCloseThreadpoolWorkCtx(tw->work, free);   // a callback that slipped in after the wait still needs tw; the pool ends before g goes
      } else if (tw->timer) {
        osWaitForThreadpoolTimerCallbacks(tw->timer, 1);
        osCloseThreadpoolTimerCtx(tw->timer, free);
      } else {
        free(tw);
      }
      tw = next;
    }

    // 2) Destroy the Win32 runtime BEFORE HostRt, so that worker threads exit and run their pthread_key destructors.
    osWin32Destroy(g->win32_rt);
    g->win32_rt = NULL;
  }

  // 3) Destroy the TLS registry while OsSpace is still alive
  if (g->tls_reg) {
    osTlsRegistryDestroy(g->tls_reg, g->space);
    g->tls_reg = NULL;
  }

  // 4) Destroy the EH runtime
  if (g->eh_rt) {
    m30_eh_map_del(g->eh_rt);
    osEhDestroy(g->eh_rt);
    g->eh_rt = NULL;
  }

  // 5) Destroy HostRt after all worker threads have joined
  if (g->host_rt) {
    hostDestroy(g->host_rt);
    g->host_rt = NULL;
  }

  free(g->overrides);
  pthread_mutex_destroy(&g->track_mu);
  free(g);
}

HostRt *m30GlueHostRt(M30Glue *g) { return g ? g->host_rt : NULL; }
OsSpace *m30GlueSpace(M30Glue *g) { return g ? g->space : NULL; }
OsTlsRegistry *m30GlueTls(M30Glue *g) { return g ? g->tls_reg : NULL; }
OsWin32Runtime *m30GlueWin32(M30Glue *g) { return g ? g->win32_rt : NULL; }

OsResolver m30GlueResolver(M30Glue *g) {
  if (!g || !g->host_rt) return (OsResolver){ NULL, NULL };
  return hostResolver(g->host_rt);
}

static uint32_t m30_entry_index(const M30Glue *g, const HostThunkEntry *e) {
  if (!g || !e) return UINT32_MAX;
  if (e->flags & HOST_F_DATA) {
    const HostRegistry *reg = hostRegistry(g->host_rt);
    uint32_t n = hostCount(reg);
    for (uint32_t i = 0; i < n; i++) {
      if (hostEntry(reg, i) == e) return i;
    }
    return UINT32_MAX;
  }
  uint64_t d = e->va - HOST_THUNK_VA;
  if (e->va < HOST_THUNK_VA || (d % HOST_STRIDE) != 0) return UINT32_MAX;
  uint32_t idx = (uint32_t)(d / HOST_STRIDE);
  return (idx < g->override_count) ? idx : UINT32_MAX;
}

OsErr m30GlueLookup(M30Glue *g, const char *dll, const char *name, uint32_t ordinal,
                    uint64_t *va_out, HostStatus *status_out, M30Provider *prov_out) {
  if (!g || !g->host_rt) return OS_E_ARG;
  const HostThunkEntry *e = NULL;
  OsErr err = hostLookup(hostRegistry(g->host_rt), dll, name, ordinal, &e);
  if (err != OS_OK || !e) return OS_E_EXPORT_MISSING;
  if (va_out) *va_out = e->va;
  uint32_t idx = m30_entry_index(g, e);
  if (idx < g->override_count) {
    if (status_out) *status_out = g->overrides[idx].status;
    if (prov_out) *prov_out = g->overrides[idx].provider;
  } else {
    if (status_out) *status_out = e->status;
    if (prov_out) *prov_out = M30_PROV_TASK_L;
  }
  return OS_OK;
}

HostStatus m30GlueEntryStatus(const M30Glue *g, uint32_t idx, M30Provider *prov_out) {
  if (!g || idx >= g->override_count) {
    if (prov_out) *prov_out = M30_PROV_TASK_L;
    return HOST_TRAP_UNIMPL;
  }
  if (prov_out) *prov_out = g->overrides[idx].provider;
  return g->overrides[idx].status;
}

static inline HostOutcome m30_glue_invoke_entry(M30Glue *g, const HostThunkEntry *e, uint32_t idx, HostRegs *regs) {
  if (idx < g->override_count && g->overrides[idx].fn != NULL) {
    return g->overrides[idx].fn(g, e, regs);
  }
  uint32_t err = osGetLastError();
  int changed = 0;
  HostOutcome out = hostInvokeEntrySyncErr(g->host_rt, e, regs, &err, &changed);
  if (__builtin_expect(changed, 0)) osSetLastError(err);
  return out;
}

HostOutcome m30GlueInvoke(M30Glue *g, uint64_t va, HostRegs *regs) {
  if (!g || !g->host_rt || !regs) return HOST_NO_THUNK;
  const HostThunkEntry *e = hostAt(hostRegistry(g->host_rt), va);
  if (!e) return HOST_NO_THUNK;
  uint32_t idx = (uint32_t)((va - HOST_THUNK_VA) / HOST_STRIDE);
  return m30_glue_invoke_entry(g, e, idx, regs);
}

HostOutcome m30GlueInvokeIdx(M30Glue *g, uint32_t idx, HostRegs *regs) {
  if (!g || !g->host_rt || !regs) return HOST_NO_THUNK;
  const HostThunkEntry *e = hostEntry(hostRegistry(g->host_rt), idx);
  if (!e || (e->flags & HOST_F_DATA)) return HOST_NO_THUNK;
  return m30_glue_invoke_entry(g, e, idx, regs);
}

void m30GlueGetStats(const M30Glue *g, M30GlueStats *out) {
  if (!g || !out) return;
  memset(out, 0, sizeof(*out));
  const HostRegistry *reg = hostRegistry(g->host_rt);
  uint32_t census = hostCensusCount(reg);
  out->census_total = census;
  for (uint32_t i = 0; i < census && i < g->override_count; i++) {
    const HostThunkEntry *e = hostEntry(reg, i);
    const M30Override *ov = &g->overrides[i];
    if (e->status == HOST_IMPL) out->task_l_impl++;
    else out->task_l_trap++;

    if (ov->status == HOST_IMPL) out->combined_impl++;
    else out->combined_trap++;

    if (ov->upgraded_from_trap) {
      if (ov->provider == M30_PROV_TASK_M_EH) out->m30_eh_upgraded++;
      else if (ov->provider == M30_PROV_TASK_M_WIN32) out->m30_win32_upgraded++;
      else if (ov->provider == M30_PROV_TASK_O_DSTORAGE ||
               ov->provider == M30_PROV_TASK_O_INPUT ||
               ov->provider == M30_PROV_TASK_O_AUDIO) out->m30_app_io_upgraded++;
    } else if (e->status == HOST_IMPL && ov->provider == M30_PROV_TASK_M_WIN32) {
      out->win32_rerouted_existing++;
    }
  }
}

