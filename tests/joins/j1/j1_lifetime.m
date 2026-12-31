// Lifetime and queue rules on real Metal 4: fence pins and the ticket frontier, a queue held by a masked wait, a texture released while a held queue
// still uses it, and clears by load action. --neg leaves out a signal.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "tex.h"
#include "exec.h"
#include "mem.h"

static void fail(const char *msg) {
    fprintf(stderr, "j1_lifetime FAIL: %s\n", msg);
    exit(1);
}

typedef struct {
    Mem *mem;
    MemPin *pin;
    uint64_t *ptr;
    uint32_t page;
    MemErr mark_err;
} PinThreadCtx;

static void *mark_and_release_pin_other_thread(void *arg) {
    PinThreadCtx *c = arg;
    if (*c->ptr != 0x1122334455667788ull) fail("pin data mismatch on worker thread");
    // memMark on a 16 KiB part with a live pin, from another thread, must not deadlock.
    c->mark_err = memMark(c->mem, &c->page, 1, 1, MEM_R);
    if (c->mark_err != MEM_OK) fail("cross-thread memMark failed under live pin");
    if (memMark(c->mem, &c->page, 1, 1, MEM_R | MEM_W) != MEM_OK) fail("cross-thread memMark restore failed");
    memPinRelease(c->mem, c->pin);
    return NULL;
}

static void test_frontier_and_pins(id<MTLDevice> dev) {
    MemErr me;
    Mem *m = memCreate((__bridge void *)dev, &me);
    if (!m) fail("memCreate");

    uint64_t va = 0;
    uint32_t page = 0;
    if (memReserve(m, 0, MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &va) != MEM_OK) fail("memReserve");
    if (memPages(m, 1, 1, &page) != MEM_OK) fail("memPages");
    if (memMap(m, va, &page, 1, MEM_W) != MEM_OK) fail("memMap");

    // 1. Transferable pin coexists with memHostBegin AND memMark on the same 16 KiB part.
    void *pin_ptr = NULL;
    MemPin *pin = memPinCreate(m, va, 8, MEM_W, &pin_ptr, &me);
    if (!pin || !pin_ptr) fail("memPinCreate");
    *(uint64_t *)pin_ptr = 0x1122334455667788ull;

    // memMark by the same thread on the exact 16 KiB part that holds the pin must succeed.
    if (memMark(m, &page, 1, 1, MEM_R) != MEM_OK) fail("same-thread memMark refused under live pin (P0-B)");
    if (memMark(m, &page, 1, 1, MEM_R | MEM_W) != MEM_OK) fail("same-thread memMark restore failed");

    uint64_t bad = 0;
    void *br = memHostBegin(m, va + 64, 64, MEM_W, &bad);
    if (!br) fail("memHostBegin blocked by transferable pin");
    memHostEnd(m, va + 64, 64);

    pthread_t th;
    PinThreadCtx ctx = {m, pin, (uint64_t *)pin_ptr, page, MEM_OK};
    if (pthread_create(&th, NULL, mark_and_release_pin_other_thread, &ctx) != 0) fail("pthread_create");
    pthread_join(th, NULL);

    // 2. Contiguous completion frontier on out-of-order ticket completion.
    int barrier = 0;
    if (memGpuMap(m, va, &page, 1, 1) != MEM_OK) fail("memGpuMap");
    if (memGpuSubmit(m, NULL, 1, &barrier) != MEM_OK) fail("submit 1");
    if (memGpuSubmit(m, NULL, 2, &barrier) != MEM_OK) fail("submit 2");
    if (memGpuFrontier(m) != 0) fail("initial frontier != 0");

    // Ticket 2 finishes before ticket 1.
    memGpuEnded(m, 2, 0);
    if (memGpuFrontier(m) != 0) fail("frontier advanced on out-of-order ticket 2 while ticket 1 active");

    // Now ticket 1 finishes -> frontier moves on to 2.
    memGpuEnded(m, 1, 0);
    if (memGpuFrontier(m) != 2) fail("frontier did not advance contiguously to 2");

    uint32_t none = MEM_NONE;
    if (memGpuMap(m, va, &none, 1, 3) != MEM_OK) fail("gpu unmap");
    if (memGpuSubmit(m, NULL, 3, &barrier) != MEM_OK) fail("submit 3");
    memGpuEnded(m, 3, 0);

    if (memRelease(m, va, MEM_PAGE) != MEM_OK) fail("memRelease");
    if (memFree(m, page, 1) != MEM_OK) fail("memFree");
    memDestroy(m);
}

static void notify_flag(void *ctx) {
    atomic_store((_Atomic int *)ctx, 1);
}

typedef struct {
    uint32_t *label_ptr;
} CpuWakeCtx;

static void *cpu_label_writer(void *arg) {
    CpuWakeCtx *c = arg;
    usleep(15000); // 15 ms so exec thread goes to sleep waiting on WAIT_LABEL
    __atomic_store_n(c->label_ptr, 0x00000042u, __ATOMIC_RELEASE);
    return NULL;
}

static void test_two_queue_predicate_and_deferred_release(id<MTLDevice> dev) {
    MemErr me;
    Mem *m = memCreate((__bridge void *)dev, &me);
    if (!m) fail("memCreate(exec)");

    uint64_t va = 0;
    uint32_t page = 0;
    if (memReserve(m, 0, MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &va) != MEM_OK) fail("memReserve(exec)");
    if (memPages(m, 1, 1, &page) != MEM_OK) fail("memPages(exec)");
    if (memMap(m, va, &page, 1, MEM_W) != MEM_OK) fail("memMap(exec)");

    void *cell_ptr = NULL;
    MemPin *cell_pin = memPinCreate(m, va + 256, 16, MEM_W, &cell_ptr, &me);
    if (!cell_pin || !cell_ptr) fail("memPinCreate(fence)");
    uint64_t *cells = (uint64_t *)cell_ptr;
    cells[0] = 0;
    cells[1] = 0;

    ExecConfig cfg = {.flags = EXEC_CHECK_FATAL, .queues = 2, .view_rows = 16, .sampler_rows = 4};
    ExecErr ee;
    Exec *e = execCreate((__bridge void *)dev, m, &cfg, &ee);
    if (!e) fail("execCreate");

    // Map page on GPU via queue 0
    ExecOp map_op = {EXEC_OP_MAP, 0};
    ExecMap map_rec = {.va = va, .pages = 1};
    ExecStream s_map = {.version = EXEC_VERSION, .nops = 1, .ops = &map_op, .nmaps = 1, .maps = &map_rec,
                        .npage_list = 1, .page_list = &page};
    execSubmit(e, 0, &s_map);
    execDrain(e);

    // The texture that queue 1's held work uses.
    ExecTextureDesc td = {.format = 70 /* RGBA8Unorm */, .type = 2, .width = 4, .height = 4, .depth = 1,
                          .levels = 1, .slices = 1, .samples = 1, .usage = 1};
    ExecHandle tex = execTexture(e, &td);
    if (!tex) fail("execTexture");

    ExecFence *q1_done = execFence(e, &cells[0]);
    ExecFence *q0_step1 = execFence(e, &cells[1]);
    if (!q1_done || !q0_step1) fail("execFence");

    // Queue 1 waits for (va & 0xFF) == 0x5A, then clears `tex` to 0xAABBCCDD, copies tex -> va+64, writes 0xCAFEBABE to va+8, and signals q1_done =
    // 1.
    execWaitLabelPred(e, 1, va, 4, 0xFFull, EXEC_CMP_EQ, 0x5Aull);
    ExecOp ops_q1[3] = {{EXEC_OP_CLEAR, 0}, {EXEC_OP_COPY, 0}, {EXEC_OP_LABEL, 0}};
    ExecClear clr = {.texture = tex, .level = 0, .slice = 0, .plane = 0, .words = {0xDDCCBBAAu, 0, 0, 0}};
    ExecCopy cp = {.kind = EXEC_COPY_FROM_TEXTURE, .from_texture = tex, .from_level = 0, .from_slice = 0,
                   .size = {4, 4, 1}, .to_va = va + 64, .bytes = 64, .row_bytes = 16};
    ExecLabel l1 = {.va = va + 8, .value = 0xCAFEBABEu, .bytes = 4, .clock = 0};
    ExecStream s_q1 = {.version = EXEC_VERSION, .nops = 3, .ops = ops_q1,
                       .nclears = 1, .clears = &clr, .ncopies = 1, .copies = &cp, .nlabels = 1, .labels = &l1};
    execSubmit(e, 1, &s_q1);
    execSignal(e, 1, q1_done, 1);

    // Deferred release while queue 1 is still held. If it drops `tex` too early, s_q1 faults with dead-handle.
    execReleaseAfterQueued(e, tex);

    // Step A: queue 0 writes 0x123400FF; the low byte is not 0x5A, so queue 1 must stay asleep.
    ExecOp lab_q0 = {EXEC_OP_LABEL, 0};
    ExecLabel l0a = {.va = va, .value = 0x123400FFu, .bytes = 4, .clock = 0};
    ExecStream s_q0a = {.version = EXEC_VERSION, .nops = 1, .ops = &lab_q0, .nlabels = 1, .labels = &l0a};
    execSubmit(e, 0, &s_q0a);
    execSignal(e, 0, q0_step1, 1);

    _Atomic int step1_done = 0;
    execFenceNotify(q0_step1, 1, notify_flag, &step1_done);
    for (int i = 0; i < 500 && !atomic_load(&step1_done); i++) usleep(1000);
    if (!atomic_load(&step1_done)) fail("q0 step 1 did not finish");
    usleep(10000); // give exec thread ample time if it were going to wake prematurely

    const uint32_t *out = (const uint32_t *)memPageBytes(m, page);
    if (execCount(e).waits_held < 1) fail("wait on queue 1 was never held (waits_held == 0)");
    if (__atomic_load_n(&cells[0], __ATOMIC_ACQUIRE) != 0 || __atomic_load_n(&out[2], __ATOMIC_ACQUIRE) != 0)
        fail("queue 1 woke prematurely on non-matching 0x123400FF!");

    // Step B: queue 0 writes 0x9988005A (a match) and then 0x99880000 over it in one stream: the short match must still wake queue 1, which clears
    // and copies `tex`.
    ExecOp pulse_ops[2] = {{EXEC_OP_LABEL, 0}, {EXEC_OP_LABEL, 1}};
    ExecLabel pulse_labs[2] = {
        {.va = va, .value = 0x9988005Au, .bytes = 4, .clock = 0},
        {.va = va, .value = 0x99880000u, .bytes = 4, .clock = 0},
    };
    ExecStream s_q0b = {.version = EXEC_VERSION, .nops = 2, .ops = pulse_ops, .nlabels = 2, .labels = pulse_labs};
    execSubmit(e, 0, &s_q0b);
    execDrain(e);

    if (__atomic_load_n(&cells[0], __ATOMIC_ACQUIRE) != 1) fail("queue 1 did not signal fence after masked EQ wake");
    if (out[2] != 0xCAFEBABEu) fail("queue 1 label write missing");
    if (out[16] != 0xDDCCBBAAu) fail("deferred-released texture clear+copy result mismatch (P0-A)");

    // Step C: CPU-written label wake (no GPU label op, no manual poke).
    void *cpu_lab_ptr = NULL;
    MemPin *cpu_lab_pin = memPinCreate(m, va + 16, 4, MEM_W, &cpu_lab_ptr, &me);
    if (!cpu_lab_pin || !cpu_lab_ptr) fail("memPinCreate(cpu_lab)");
    *(uint32_t *)cpu_lab_ptr = 0;

    execWaitLabelPred(e, 1, va + 16, 4, 0xFFFFFFFFull, EXEC_CMP_EQ, 0x42ull);
    ExecLabel l2 = {.va = va + 20, .value = 0x55AA55AAu, .bytes = 4, .clock = 0};
    ExecStream s_q1c = {.version = EXEC_VERSION, .nops = 1, .ops = &lab_q0, .nlabels = 1, .labels = &l2};
    execSubmit(e, 1, &s_q1c);

    pthread_t wth;
    CpuWakeCtx wctx = {(uint32_t *)cpu_lab_ptr};
    if (pthread_create(&wth, NULL, cpu_label_writer, &wctx) != 0) fail("pthread_create(cpu_wake)");
    execDrain(e);
    pthread_join(wth, NULL);
    if (out[5] != 0x55AA55AAu) fail("CPU-written label did not wake queue 1");
    memPinRelease(m, cpu_lab_pin);

    // Step D: clears by MTLLoadActionClear (D16Unorm, D32S8 planes 0/1/2, X32_Stencil8 to zero, RGBA8 target).
    {
        // 1) RGBA8Unorm RT clear (usage=5)
        ExecTextureDesc td_c = {.format = 70, .type = 2, .width = 4, .height = 4, .depth = 1,
                                .levels = 1, .slices = 1, .samples = 1, .usage = 5};
        ExecHandle tc = execTexture(e, &td_c);
        if (!tc) fail("execTexture(hw_clear RGBA8)");
        ExecClear cc = {.texture = tc, .words = {0xDDCCBBAAu, 0, 0, 0}};
        ExecCopy cpc = {.kind = EXEC_COPY_FROM_TEXTURE, .from_texture = tc, .size = {4, 4, 1}, .to_va = va + 256, .bytes = 64, .row_bytes = 16};
        ExecOp cops[2] = {{EXEC_OP_CLEAR, 0}, {EXEC_OP_COPY, 0}};
        ExecStream sc = {.version = EXEC_VERSION, .nops = 2, .ops = cops, .nclears = 1, .clears = &cc, .ncopies = 1, .copies = &cpc};
        execSubmit(e, 0, &sc);
        execDrain(e);
        if (out[64] != 0xDDCCBBAAu) fail("hw_clear RGBA8 mismatch");
        execRelease(e, tc, 0);

        // 2) Depth16Unorm clear (0xFFFF -> 0xFFFF, not denormal ~0)
        ExecTextureDesc td_d16 = {.format = 250 /* Depth16Unorm */, .type = 2, .width = 4, .height = 4, .depth = 1,
                                  .levels = 1, .slices = 1, .samples = 1, .usage = 5};
        ExecHandle td16 = execTexture(e, &td_d16);
        if (!td16) fail("execTexture(hw_clear D16)");
        ExecClear cd16 = {.texture = td16, .words = {0x0000FFFFu, 0, 0, 0}};
        ExecCopy cpd16 = {.kind = EXEC_COPY_FROM_TEXTURE, .from_texture = td16, .size = {4, 4, 1}, .to_va = va + 512, .bytes = 32, .row_bytes = 8};
        ExecStream sd16 = {.version = EXEC_VERSION, .nops = 2, .ops = cops, .nclears = 1, .clears = &cd16, .ncopies = 1, .copies = &cpd16};
        execSubmit(e, 0, &sd16);
        execDrain(e);
        if ((out[128] & 0xFFFFu) != 0xFFFFu) fail("hw_clear D16 0xFFFF mismatch");
        execRelease(e, td16, 0);

        // 3) Depth32Float_Stencil8 plane 1 (depth=0.5f) + plane 2 (stencil=0x5A) + X32_Stencil8 zero clear
        ExecTextureDesc td_ds = {.format = 260 /* Depth32Float_Stencil8 */, .type = 2, .width = 4, .height = 4, .depth = 1,
                                 .levels = 1, .slices = 1, .samples = 1, .usage = 5};
        ExecHandle tds = execTexture(e, &td_ds);
        if (!tds) fail("execTexture(hw_clear D32S8)");
        ExecHandle tx32 = execTextureView(e, tds, 261 /* X32_Stencil8 */, 0, 1, 0, 1);
        if (!tx32) fail("execTextureView(X32_Stencil8)");
        uint32_t half_f = 0x3F000000u; // 0.5f
        ExecClear cds_d = {.texture = tds, .plane = 1, .words = {half_f, 0, 0, 0}};
        ExecClear cds_s = {.texture = tds, .plane = 2, .words = {0x5Au, 0, 0, 0}};
        ExecCopy cp_d = {.kind = EXEC_COPY_FROM_TEXTURE, .from_texture = tds, .plane = 1, .size = {4, 4, 1}, .to_va = va + 1024, .bytes = 64, .row_bytes = 16};
        ExecCopy cp_s = {.kind = EXEC_COPY_FROM_TEXTURE, .from_texture = tds, .plane = 2, .size = {4, 4, 1}, .to_va = va + 1280, .bytes = 16, .row_bytes = 4};
        ExecOp ds_ops[4] = {{EXEC_OP_CLEAR, 0}, {EXEC_OP_CLEAR, 1}, {EXEC_OP_COPY, 0}, {EXEC_OP_COPY, 1}};
        ExecClear ds_clrs[2] = {cds_d, cds_s};
        ExecCopy ds_cps[2] = {cp_d, cp_s};
        ExecStream sds = {.version = EXEC_VERSION, .nops = 4, .ops = ds_ops, .nclears = 2, .clears = ds_clrs, .ncopies = 2, .copies = ds_cps};
        execSubmit(e, 0, &sds);
        execDrain(e);
        if (out[256] != half_f) fail("hw_clear D32S8 depth 0.5f mismatch");
        if ((out[320] & 0xFFu) != 0x5Au) fail("hw_clear D32S8 stencil 0x5A mismatch");

        // A zero clear of an X32_Stencil8 view must not bind the stencil view as a color attachment.
        ExecClear cx32 = {.texture = tx32, .plane = 0, .words = {0, 0, 0, 0}};
        ExecCopy cp_s2 = {.kind = EXEC_COPY_FROM_TEXTURE, .from_texture = tds, .plane = 2, .size = {4, 4, 1}, .to_va = va + 1280, .bytes = 16, .row_bytes = 4};
        ExecStream sx32 = {.version = EXEC_VERSION, .nops = 2, .ops = cops, .nclears = 1, .clears = &cx32, .ncopies = 1, .copies = &cp_s2};
        execSubmit(e, 0, &sx32);
        execDrain(e);
        if ((out[320] & 0xFFu) != 0x00u) fail("hw_clear X32_Stencil8 zero mismatch");
        execRelease(e, tx32, 0);
        execRelease(e, tds, 0);
    }

    // Unmap GPU before teardown
    uint32_t none = MEM_NONE;
    ExecStream s_unmap = {.version = EXEC_VERSION, .nops = 1, .ops = &map_op, .nmaps = 1, .maps = &map_rec,
                          .npage_list = 1, .page_list = &none};
    execSubmit(e, 0, &s_unmap);
    execDrain(e);

    execDestroy(e);
    memPinRelease(m, cell_pin);
    if (memRelease(m, va, MEM_PAGE) != MEM_OK) fail("memRelease(exec)");
    if (memFree(m, page, 1) != MEM_OK) fail("memFree(exec)");
    memDestroy(m);
}

static uint64_t nop_run(void *ctx, const GpuConvertJob *j, uint32_t n) { (void)ctx; (void)j; (void)n; return 1; }
static void test_wave1_coherence(id<MTLDevice> dev) {
    MemErr me;
    Mem *m = memCreate((__bridge void *)dev, &me);
    if (!m) fail("memCreate(w1)");
    Tex *t = texCreate(m);
    if (!t) fail("texCreate(w1)");
    texSetRun(t, nop_run, NULL);

    // Committing 4 KiB again inside a 64 KiB granule that the GPU has must succeed.
    uint64_t gva = 0;
    if (memReserve(m, 0, MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &gva) != MEM_OK) fail("memReserve(T16)");
    if (memCommit(m, gva, MEM_PAGE, MEM_R | MEM_W | MEM_GPU_RW, 1) != MEM_OK) fail("memCommit(T16 gpu)");
    if (memCommit(m, gva + 4096, 4096, MEM_R | MEM_W, 0) != MEM_OK) fail("memCommit(T16 4K inside GPU granule)");
    if (memPageAt(m, gva) == MEM_NONE) fail("T16 lost GPU page");
    if (memRelease(m, gva, MEM_PAGE) != MEM_OK) fail("memRelease(T16)");

    // texJoin and texRevive must revive P_STALE slots after an overlapping texture takes ownership.
    uint64_t va = 0;
    uint32_t pg = 0;
    if (memReserve(m, 0, MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &va) != MEM_OK) fail("memReserve(T13)");
    if (memPages(m, 1, 1, &pg) != MEM_OK) fail("memPages(T13)");
    if (memMap(m, va, &pg, 1, MEM_R | MEM_W | MEM_GPU_RW) != MEM_OK) fail("memMap(T13)");
    ExecConfig ecfg = {.flags = EXEC_CHECK_FATAL, .queues = 1, .view_rows = 16, .sampler_rows = 4};
    ExecErr ee;
    Exec *e = execCreate((__bridge void *)dev, m, &ecfg, &ee);
    if (!e) fail("execCreate(w1)");
    ExecMap mr = {.va = va, .first_page = 0, .pages = 1};
    ExecOp mop = {EXEC_OP_MAP, 0};
    ExecStream smap = {.version = EXEC_VERSION, .nops = 1, .ops = &mop, .nmaps = 1, .maps = &mr, .npage_list = 1, .page_list = &pg};
    execSubmit(e, 0, &smap);
    execDrain(e);
    TexDesc td1 = {.format = 28, .dimension = 2, .width = 64, .height = 64, .depth = 1, .levels = 1, .slices = 1, .samples = 1, .mode = 0};
    TexDesc td2 = {.format = 28, .dimension = 2, .width = 32, .height = 32, .depth = 1, .levels = 1, .slices = 1, .samples = 1, .mode = 0};
    TexId id1 = 0, id2 = 0, id3 = 0;
    if (texAdd(t, &td1, va, 101, 0, 0, &id1) != TEX_OK) fail("texAdd(T13 id1)");
    GpuConvertJob jobs[16];
    texSync(t, jobs, 16); texHanded(t);
    // Overlap with writable td2 -> id1 becomes P_STALE (read-only overlaps preserve live RO twins).
    if (texAdd(t, &td2, va, 102, 0, 1, &id2) != TEX_OK) fail("texAdd(T13 id2)");
    texSync(t, jobs, 16); texHanded(t);
    texRemove(t, id2, 0);
    // Joining id1 must turn P_STALE into P_CPU, so that texSync emits at least one job.
    uint32_t jh = 0;
    if (texJoin(t, &td1, va, 0, &id3, &jh, NULL) != TEX_OK || jh != 101) fail("texJoin(T13)");
    uint32_t nj = texSync(t, jobs, 16);
    if (nj == 0) fail("T13 texJoin did not revive P_STALE (jobs=0)");
    texHanded(t);

    // memPageHostBegin holds a page bracket, so memMark on the same thread returns MEM_BUSY.
    void *pp = memPageHostBegin(m, pg, 0, 4096);
    if (!pp) fail("memPageHostBegin(T15)");
    if (memMark(m, &pg, 1, 1, MEM_R) != MEM_BUSY) fail("T15 memMark did not see page bracket");
    memset(pp, 0x5A, 64);
    memPageHostEnd(m, pg);
    if (memMark(m, &pg, 1, 1, MEM_R) != MEM_OK) fail("T15 memMark failed after memPageHostEnd");

    texRemove(t, id3, 0);
    texRemove(t, id1, 0);
    uint32_t none_pg = MEM_NONE;
    ExecStream sunmap = {.version = EXEC_VERSION, .nops = 1, .ops = &mop, .nmaps = 1, .maps = &mr, .npage_list = 1, .page_list = &none_pg};
    execSubmit(e, 0, &sunmap);
    execDrain(e);
    execDestroy(e);
    texDestroy(t);
    if (memRelease(m, va, MEM_PAGE) != MEM_OK) fail("memRelease(T13)");
    if (memFree(m, pg, 1) != MEM_OK) fail("memFree(T13)");
    memDestroy(m);
}

static _Atomic int g_neg_faults = 0;
static char g_neg_name[64] = {0};

static void on_neg_fault(void *ctx, const char *name, const char *detail) {
    (void)ctx;
    if (atomic_fetch_add(&g_neg_faults, 1) == 0)
        snprintf(g_neg_name, sizeof(g_neg_name), "%s", name ? name : "");
    fprintf(stderr, "j1_lifetime --neg fault [%s]: %s\n", name, detail);
}

static int test_missing_signal_neg(id<MTLDevice> dev) {
    MemErr me;
    Mem *m = memCreate((__bridge void *)dev, &me);
    if (!m) fail("memCreate(neg)");
    uint64_t va = 0;
    uint32_t page = 0;
    if (memReserve(m, 0, MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &va) != MEM_OK) fail("memReserve(neg)");
    if (memPages(m, 1, 1, &page) != MEM_OK) fail("memPages(neg)");
    if (memMap(m, va, &page, 1, MEM_W) != MEM_OK) fail("memMap(neg)");

    ExecConfig cfg = {.flags = EXEC_CHECK_FATAL, .queues = 2, .view_rows = 16, .sampler_rows = 4, .fault = on_neg_fault};
    ExecErr ee;
    Exec *e = execCreate((__bridge void *)dev, m, &cfg, &ee);
    if (!e) fail("execCreate(neg)");

    // Queue 1 waits on a label that is never signalled: execDrain must fail with missing-signal.
    execWaitLabelPred(e, 1, va, 4, 0xFFFFFFFFull, EXEC_CMP_EQ, 0xDEADBEEFull);
    execDrain(e);

    int matched = (atomic_load(&g_neg_faults) > 0 && strcmp(g_neg_name, "missing-signal") == 0);
    execDestroy(e);
    memRelease(m, va, MEM_PAGE);
    memFree(m, page, 1);
    memDestroy(m);
    if (matched) {
        fprintf(stderr, "j1_lifetime --neg: caught expected [missing-signal] fault\n");
        return 1;
    }
    fprintf(stderr, "FAIL: j1_lifetime --neg did not catch missing-signal (name='%s')\n", g_neg_name);
    return 0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        int neg = (argc > 1 && strcmp(argv[1], "--neg") == 0);
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) fail("MTLCreateSystemDefaultDevice");
        if (neg) return test_missing_signal_neg(dev);
        test_frontier_and_pins(dev);
        test_two_queue_predicate_and_deferred_release(dev);
        test_wave1_coherence(dev);
        printf("j1_lifetime: PASS (pins+memMark P0-B, contiguous frontier, held masked EQ+pulse, deferred tex P0-A, CPU wake, W1 T13/T15/T16)\n");
        return 0;
    }
}
