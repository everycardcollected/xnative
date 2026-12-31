// mem, the PE loader and the x86-64 translator together. Guest code that writes a read-only page faults, the page becomes writable and the code goes
// on; guest code that reads an unmapped address makes cpu_call return CPU_ERR_ACCESS with the exact RIP and address; and the game's own exe, if it is
// there, loads and its entry point translates.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdatomic.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "mem.h"
#include "os_pe.h"
#include "os_mem_xn.h"
#include "cpu_aot.h"

static void fail(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));
static void fail(const char *fmt, ...) {
  fprintf(stderr, "[FAIL] test_j4_os_cpu: ");
  va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap);
  fputc('\n', stderr); fflush(stderr);
  exit(1);
}

typedef struct {
  Mem *mem;
  uint64_t guard_va;
  _Atomic int retry_hits;
  _Atomic int title_hits;
} J4FaultCtx;

static void j4_by_hand_done(void *user, cpu_fault *f) {
  J4FaultCtx *c = (J4FaultCtx *)user;
  memFaultDone(c->mem, f->addr, f->bytes ? f->bytes : 4u);
}

static cpu_fault_action j4_fault_cb(void *user, cpu_fault *f) {
  J4FaultCtx *c = (J4FaultCtx *)user;
  // 1) A write to a guarded page: make it R|W and retry.
  if (f->addr >= c->guard_va && f->addr < c->guard_va + MEM_PAGE && (f->access & CPU_ACCESS_W)) {
    MemErr e = memProtect(c->mem, c->guard_va, MEM_PAGE, MEM_R | MEM_W, NULL);
    if (e == MEM_OK) {
      atomic_fetch_add(&c->retry_hits, 1);
      return CPU_FAULT_RETRY;
    }
  }
  // 2) Every memFault answer: RETRY, BY_HAND (with its memFaultDone), GUARD/TITLE
  MemVerdict mv = memFault(c->mem, f->addr, f->bytes ? f->bytes : 4u, (f->access & CPU_ACCESS_W) ? MEM_W : MEM_R);
  if (mv.what == MEM_FAULT_RETRY) {
    atomic_fetch_add(&c->retry_hits, 1);
    return CPU_FAULT_RETRY;
  }
  if (mv.what == MEM_FAULT_BY_HAND) {
    f->hand = mv.hand;
    f->done = j4_by_hand_done;
    return CPU_FAULT_BY_HAND;
  }
  // 3) Unmapped / guard title fault -> deliver CPU_ERR_ACCESS with exact RIP
  if (f->can_raise) {
    atomic_fetch_add(&c->title_hits, 1);
    return CPU_FAULT_TITLE;
  }
  return CPU_FAULT_NOT_OURS;
}

int main(int argc, char **argv) {
  int neg = (argc > 1 && strcmp(argv[1], "--neg") == 0);
  @autoreleasepool {
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (!dev) fail("no Metal device");

    MemErr me = MEM_OK;
    Mem *mem = memCreate((__bridge void *)dev, &me);
    if (!mem || me != MEM_OK) fail("memCreate failed (%d)", me);

    // Reserve code, stack, and guarded data pages inside [MEM_LO, MEM_HI)
    uint64_t code_va = 0, stack_va = 0, data_va = 0;
    if (memReserve(mem, 0, MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &code_va) != MEM_OK) fail("reserve code");
    if (memCommit(mem, code_va, MEM_PAGE, MEM_R | MEM_W, 0) != MEM_OK) fail("commit code");
    if (memReserve(mem, 0, MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &stack_va) != MEM_OK) fail("reserve stack");
    if (memCommit(mem, stack_va, MEM_PAGE, MEM_R | MEM_W, 0) != MEM_OK) fail("commit stack");
    if (memReserve(mem, 0, MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &data_va) != MEM_OK) fail("reserve data");
    if (memCommit(mem, data_va, MEM_PAGE, MEM_R, 0) != MEM_OK) fail("commit data RO"); // initially READ-ONLY.

    // Guest fn 1 @ code_va + 0x00:
    //   mov dword ptr [rcx], 0x12345678  ; C7 01 78 56 34 12  (faults on RO data_va -> RETRY)
    //   mov eax, dword ptr [rcx]         ; 8B 01
    //   add eax, edx                     ; 01 D0
    //   ret                              ; C3
    const uint8_t fn1[] = { 0xC7, 0x01, 0x78, 0x56, 0x34, 0x12, 0x8B, 0x01, 0x01, 0xD0, 0xC3 };

    // Guest fn 2 @ code_va + 0x40:
    //   mov eax, dword ptr [rcx]         ; 8B 01  (rcx = unmapped VA -> CPU_ERR_ACCESS at exact RIP)
    //   ret                              ; C3
    const uint8_t fn2[] = { 0x8B, 0x01, 0xC3 };

    // Guest fn 3 @ code_va + 0x80: read TEB self-pointer via GS:[0x30] -> RAX.
    //   mov rax, gs:[0x30] ; 65 48 8B 04 25 30 00 00 00
    //   ret                ; C3
    const uint8_t fn3[] = { 0x65, 0x48, 0x8B, 0x04, 0x25, 0x30, 0x00, 0x00, 0x00, 0xC3 };

    uint64_t bad = 0;
    uint8_t *cp = memHostBegin(mem, code_va, MEM_PAGE, MEM_W, &bad);
    if (!cp) fail("memHostBegin(code)");
    memcpy(cp + 0x00, fn1, sizeof fn1);
    memcpy(cp + 0x40, fn2, sizeof fn2);
    memcpy(cp + 0x80, fn3, sizeof fn3);
    memHostEnd(mem, code_va, MEM_PAGE);
    if (memProtect(mem, code_va, MEM_PAGE, MEM_R | MEM_X, NULL) != MEM_OK) fail("protect code RX");

    cpu_config cfg = {
      .cache_size = 16u * 1024u * 1024u,
      .tso = CPU_TSO_ELIDED,
      .tso_rcpc = true,
      .fault_mode = CPU_FAULT_MACH,
    };
    cpu_error cerr = {0};
    cpu_aot *aot = cpu_aot_create(&cfg, &cerr);
    if (!aot) fail("cpu_aot_create: %s", cerr.msg);

    J4FaultCtx fctx = { .mem = mem, .guard_va = data_va };
    cpu_aot_set_fault_cb(aot, j4_fault_cb, &fctx);

    if (cpu_aot_add_code(aot, code_va, MEM_PAGE, code_va, NULL, 0) != CPU_OK) fail("add_code");
    if (cpu_aot_compile(aot, code_va, &cerr) != CPU_OK) fail("compile fn1: %s", cerr.msg);
    if (cpu_aot_compile(aot, code_va + 0x40, &cerr) != CPU_OK) fail("compile fn2: %s", cerr.msg);
    if (cpu_aot_compile(aot, code_va + 0x80, &cerr) != CPU_OK) fail("compile fn3: %s", cerr.msg);

    cpu_ctx *ctx = cpu_ctx_create(aot);
    if (!ctx) fail("cpu_ctx_create");

    // 1) fn1 write-faults on the read-only data_va, is retried and succeeds.
    uint64_t *gpr = cpu_ctx_gpr(ctx);
    gpr[CPU_RSP] = stack_va + MEM_PAGE - 0x80;
    gpr[CPU_RCX] = data_va;
    gpr[CPU_RDX] = 0x00000010u;
    cpu_status st = cpu_call(ctx, code_va, &cerr);
    if (st != CPU_OK) fail("fn1 returned %s (%s)", cpu_status_name(st), cerr.msg);
    uint32_t want_rax = neg ? 0x99999999u : 0x12345688u;
    if ((uint32_t)gpr[CPU_RAX] != want_rax)
      fail("fn1 RAX mismatch: got 0x%08x want 0x%08x", (uint32_t)gpr[CPU_RAX], want_rax);
    if (atomic_load(&fctx.retry_hits) < 1) fail("expected >= 1 Mach RETRY fault on RO data_va");

    // 2) fn2 reads an unmapped address: CPU_ERR_ACCESS with the exact RIP and aux.
    uint64_t unmapped_va = MEM_LO + 0x700000000ull;
    gpr[CPU_RSP] = stack_va + MEM_PAGE - 0x80;
    gpr[CPU_RCX] = unmapped_va;
    st = cpu_call(ctx, code_va + 0x40, &cerr);
    if (st != CPU_ERR_ACCESS) fail("fn2 expected CPU_ERR_ACCESS, got %s", cpu_status_name(st));
    if (cerr.rip != code_va + 0x40) fail("fn2 exact RIP mismatch: got 0x%llx want 0x%llx",
                                         (unsigned long long)cerr.rip, (unsigned long long)(code_va + 0x40));
    if (cerr.aux != unmapped_va) fail("fn2 fault VA mismatch: got 0x%llx want 0x%llx",
                                      (unsigned long long)cerr.aux, (unsigned long long)unmapped_va);
    if (atomic_load(&fctx.title_hits) < 1) fail("expected >= 1 Mach TITLE fault");

    // 3) TEB and GS as os_pe sets them up (osThreadCreate, cpu_ctx_set_gs, `mov rax, gs:[0x30]`).
    {
      OsMemOps mops = osMemXn(mem);
      OsSpace sp;
      osSpaceInit(&sp, &mops);
      OsDiag diag = {0};
      OsModule dummy_title = {.base = code_va};
      if (osProcessInit(&sp, &dummy_title, &diag) != OS_OK) fail("osProcessInit: %s", diag.text);
      OsThreadParams tp = {.stack_base = stack_va + MEM_PAGE, .stack_limit = stack_va, .pid = 100, .tid = 42};
      OsThread thr = {0};
      if (osThreadCreate(&sp, &tp, &thr, &diag) != OS_OK) fail("osThreadCreate: %s", diag.text);
      cpu_ctx_set_gs(ctx, thr.teb);
      gpr[CPU_RSP] = stack_va + MEM_PAGE - 0x80;
      st = cpu_call(ctx, code_va + 0x80, &cerr);
      if (st != CPU_OK) fail("fn3 GS:[0x30] failed: %s", cerr.msg);
      if (gpr[CPU_RAX] != thr.teb) fail("GS:[0x30] TEB self-ptr mismatch: got 0x%llx want 0x%llx",
                                        (unsigned long long)gpr[CPU_RAX], (unsigned long long)thr.teb);
      osThreadDestroy(&sp, &thr, &diag);
      osSpaceDestroy(&sp);
    }

    // 4) Optional PE entry-point AOT compile check if XNATIVE_TEST_EXE is provided in env
    const char *exe_path = getenv("XNATIVE_TEST_EXE");
    int loaded_real_exe = 0;
    uint64_t entry_rip = 0;
    if (exe_path && *exe_path && access(exe_path, R_OK) == 0) {
      NSData *exe_bytes = [NSData dataWithContentsOfFile:@(exe_path) options:NSDataReadingMappedIfSafe error:nil];
      if (!exe_bytes || exe_bytes.length == 0) fail("failed to map test exe");
      OsMemOps mops = osMemXn(mem);
      OsSpace sp;
      osSpaceInit(&sp, &mops);
      OsModule *mod = NULL;
      OsDiag diag = {0};
      OsLoadOpts lopts = {.name = "test_exe"};
      OsErr oe = osLoad(&sp, exe_bytes.bytes, exe_bytes.length, &lopts, &mod, &diag);
      if (oe != OS_OK || !mod) fail("osLoad failed (%d): %s", oe, diag.text);
      if (mod->img.entry_rva != 0) {
        entry_rip = mod->base + mod->img.entry_rva;
        if (cpu_aot_add_code(aot, mod->base, mod->img.image_size, mod->base, NULL, 0) != CPU_OK)
          fail("cpu_aot_add_code");
        if (cpu_aot_compile(aot, entry_rip, &cerr) != CPU_OK)
          fail("cpu_aot_compile(entry 0x%llx) failed: %s", (unsigned long long)entry_rip, cerr.msg);
        loaded_real_exe = 1;
      }
      osSpaceDestroy(&sp);
    }

    cpu_ctx_destroy(ctx);
    cpu_aot_destroy(aot);
    memDecommit(mem, data_va, MEM_PAGE); memRelease(mem, data_va, MEM_PAGE);
    memDecommit(mem, stack_va, MEM_PAGE); memRelease(mem, stack_va, MEM_PAGE);
    memDecommit(mem, code_va, MEM_PAGE); memRelease(mem, code_va, MEM_PAGE);
    memDestroy(mem);

    printf("test_j4_os_cpu: PASS (mem.m + cpu_aot + Mach EXC RETRY=%d TITLE=%d, pristine_exe=%d entry=0x%llx)\n",
           atomic_load(&fctx.retry_hits), atomic_load(&fctx.title_hits),
           loaded_real_exe, (unsigned long long)entry_rip);
    return 0;
  }
}
