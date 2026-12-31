// GPU stress test: overlapping Metal 4 command buffers with several EXEC_OP_LABEL (clock=1) timestamps, dispatches and blits between them, and
// command buffers without labels on the same MTL4CommandQueue. No clock fence may time out.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mem.h"
#include "exec.h"
#include "exec_dev.h"

enum {
  kStressPages         = 8,
  kStressWaves         = 256,
  kStressCbs           = 8,
  kStressClksPerCb     = 8,
  kCoalescedWaves      = 32,
  kCoalescedSubs       = 4,
};

static const uint64_t kWaveTimeoutNs = 15000000000ull; // 15s per wave

typedef struct {
  // Phase 1 backing storage (kept alive across all async submits until after execDestroy).
  ExecOp     clk_ops[kStressCbs][19];
  ExecCopy   clk_copies[kStressCbs][6];
  ExecLabel  clk_labels[kStressCbs][13];
  ExecStream clk_streams[kStressCbs];

  ExecOp     nl_ops[kStressCbs][2];
  ExecCopy   nl_copies[kStressCbs][1];
  ExecLabel  nl_labels[kStressCbs][1];
  ExecStream nl_streams[kStressCbs];

  // Phase 2's memory (several submits in one command buffer).
  ExecOp     c_ops[kCoalescedSubs][kStressClksPerCb];
  ExecLabel  c_labels[kCoalescedSubs][kStressClksPerCb];
  ExecStream c_streams[kCoalescedSubs];
} StressWaveBuf;

static _Atomic int g_faulted = 0;

static void on_fault(void *ctx, const char *name, const char *detail) {
  (void)ctx;
  atomic_store_explicit(&g_faulted, 1, memory_order_release);
  fprintf(stderr, "FATAL exec fault: %s: %s\n", name ? name : "?", detail ? detail : "");
}

static int verify_clock_wave(const uint64_t *clocks, uint32_t ncbs, uint32_t nclk_per_cb,
                             char *why, size_t why_sz) {
  for (uint32_t cb = 0; cb < ncbs; cb++) {
    uint64_t prev = 0;
    for (uint32_t k = 0; k < nclk_per_cb; k++) {
      uint64_t v = clocks[cb * nclk_per_cb + k];
      if (v == 0) {
        snprintf(why, why_sz,
                 "clock_stress: non-monotonic or zero GPU clock at cb=%u slot=%u (v=0)", cb, k);
        return 0;
      }
      if (k > 0 && v < prev) {
        snprintf(why, why_sz,
                 "clock_stress: non-monotonic or zero GPU clock at cb=%u slot=%u (%llu < %llu)",
                 cb, k, (unsigned long long)v, (unsigned long long)prev);
        return 0;
      }
      prev = v;
    }
  }
  return 1;
}

int main(int argc, char **argv) {
  int neg = (argc > 1 && strcmp(argv[1], "--neg") == 0);
  // With --neg a failure of the setup exits with 128 or more, which the runner does not take for the expected failure.
  const int setup_err_rc = neg ? 128 : 1;
  int rc = setup_err_rc;
  @autoreleasepool {
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (!dev || ![dev supportsFamily:MTLGPUFamilyMetal4]) {
      fprintf(stderr, "Metal 4 device required\n");
      return neg ? 128 : 77;
    }

    MemErr merr = MEM_OK;
    Mem *mem = memCreate((__bridge void *)dev, &merr);
    if (!mem) {
      fprintf(stderr, "memCreate failed: %d\n", merr);
      return setup_err_rc;
    }

    // Reserve & map 8 contiguous 64 KiB pages (512 KiB):
    //   page 0 (+0x00000): clock outputs, clock=0 sentinels, and gate labels
    //   page 1 (+0x10000): work_a (64 KiB fill target, MTLStageDispatch)
    //   page 2 (+0x20000): work_b (64 KiB copy target, MTLStageBlit)
    //   page 3 (+0x30000): work_c (64 KiB independent non-label CB copy target)
    uint64_t base_va = 0;
    uint32_t first_page = 0;
    if (memReserve(mem, 0, (uint64_t)kStressPages * MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &base_va) != MEM_OK ||
        memPages(mem, kStressPages, 1, &first_page) != MEM_OK) {
      fprintf(stderr, "memReserve/memPages failed\n");
      memDestroy(mem);
      return setup_err_rc;
    }
    uint32_t pages[kStressPages];
    for (uint32_t i = 0; i < kStressPages; i++) pages[i] = first_page + i;
    if (memMap(mem, base_va, pages, kStressPages, MEM_R | MEM_W) != MEM_OK) {
      fprintf(stderr, "memMap failed\n");
      memFree(mem, first_page, kStressPages);
      memRelease(mem, base_va, (uint64_t)kStressPages * MEM_PAGE);
      memDestroy(mem);
      return setup_err_rc;
    }

    char tmpdir[] = "/tmp/xn_clock_stress_XXXXXX";
    if (!mkdtemp(tmpdir)) {
      uint32_t none[kStressPages];
      for (uint32_t i = 0; i < kStressPages; i++) none[i] = MEM_NONE;
      memMap(mem, base_va, none, kStressPages, 0);
      memFree(mem, first_page, kStressPages);
      memRelease(mem, base_va, (uint64_t)kStressPages * MEM_PAGE);
      memDestroy(mem);
      return setup_err_rc;
    }

    // The streams are on the heap so that they outlive execDestroy() after a fault or a cancel too.
    StressWaveBuf *wb = calloc(1, sizeof *wb);
    if (!wb) {
      fprintf(stderr, "OOM allocating StressWaveBuf\n");
      [[NSFileManager defaultManager] removeItemAtPath:@(tmpdir) error:nil];
      uint32_t none[kStressPages];
      for (uint32_t i = 0; i < kStressPages; i++) none[i] = MEM_NONE;
      memMap(mem, base_va, none, kStressPages, 0);
      memFree(mem, first_page, kStressPages);
      memRelease(mem, base_va, (uint64_t)kStressPages * MEM_PAGE);
      memDestroy(mem);
      return setup_err_rc;
    }

    ExecConfig ec = {
      .queues = 2,
      .view_rows = 256,
      .sampler_rows = 256,
      .fault = on_fault,
      .archive = tmpdir,
    };
    ExecErr eerr = EXEC_OK;
    Exec *ex = execCreate((__bridge void *)dev, mem, &ec, &eerr);
    if (!ex) {
      fprintf(stderr, "execCreate failed: %d\n", eerr);
      free(wb);
      [[NSFileManager defaultManager] removeItemAtPath:@(tmpdir) error:nil];
      uint32_t none[kStressPages];
      for (uint32_t i = 0; i < kStressPages; i++) none[i] = MEM_NONE;
      memMap(mem, base_va, none, kStressPages, 0);
      memFree(mem, first_page, kStressPages);
      memRelease(mem, base_va, (uint64_t)kStressPages * MEM_PAGE);
      memDestroy(mem);
      return setup_err_rc;
    }

    ExecMap mp = {.va = base_va, .first_page = 0, .pages = kStressPages};
    int gpu_map_attempted = 1;
    int timed_out = 0;
    int gpu_mapped = execMapSync(ex, &mp, 1, pages, kStressPages);
    if (!gpu_mapped) {
      fprintf(stderr, "execMapSync failed\n");
      rc = setup_err_rc;
      goto teardown;
    }

    const uint64_t clocks_va = base_va + 0x0000ull; // kStressCbs * kStressClksPerCb * 8 B
    const uint64_t sent_va   = base_va + 0x1000ull; // kStressCbs * kStressClksPerCb * 8 B
    const uint64_t gate_va   = base_va + 0x2000ull; // kStressCbs * 8 B (q0 flush gates)
    const uint64_t ngate_va  = base_va + 0x2400ull; // kStressCbs * 8 B (q1 non-label flush gates)
    const uint64_t work_a_va = base_va + 0x10000ull;
    const uint64_t work_b_va = base_va + 0x20000ull;
    const uint64_t work_c_va = base_va + 0x30000ull;

    const uint64_t base_tickets = execCommitted(ex);
    uint64_t gate_seq = 1;
    uint64_t ngate_seq = 1;
    const uint32_t run_waves = neg ? 1u : (uint32_t)kStressWaves;
    uint64_t wave0_clocks[kStressCbs * kStressClksPerCb];
    memset(wave0_clocks, 0, sizeof wave0_clocks);

    // Phase 1: 256 waves of 8 overlapping command buffers with 8 clock=1 labels each and 8 without labels on queue 1, queued behind execGate() and
    // released at once.
    for (uint32_t w = 0; w < run_waves; w++) {
      uint64_t zeros[kStressCbs * kStressClksPerCb];
      memset(zeros, 0, sizeof zeros);
      uint64_t bad = 0;
      if (!memHostWrite(mem, clocks_va, zeros, sizeof zeros, &bad) ||
          !memHostWrite(mem, sent_va, zeros, sizeof zeros, &bad)) {
        fprintf(stderr, "memHostWrite zero failed at 0x%llx\n", (unsigned long long)bad);
        rc = setup_err_rc;
        goto teardown;
      }

      const uint32_t fill_pat = 0xA5000000u | w;
      uint64_t expected_gate[kStressCbs];
      uint64_t expected_ngate[kStressCbs];

      execGate(ex, 1);
      for (uint32_t cb = 0; cb < kStressCbs; cb++) {
        uint32_t nop = 0, ncp = 0, nlb = 0;
        const uint64_t wa = work_a_va + (uint64_t)cb * 4096ull;
        const uint64_t wbuf_b = work_b_va + (uint64_t)cb * 4096ull;
        const uint64_t wbuf_c = work_c_va + (uint64_t)cb * 4096ull;

        wb->clk_copies[cb][ncp] = (ExecCopy){
          .kind = EXEC_COPY_FILL, .to_va = wa, .bytes = 4096u, .fill = fill_pat,
        };
        wb->clk_ops[cb][nop++] = (ExecOp){EXEC_OP_COPY, ncp++};

        wb->clk_copies[cb][ncp] = (ExecCopy){
          .kind = EXEC_COPY_MEMORY, .from_va = wa, .to_va = wbuf_b, .bytes = 4096u,
        };
        wb->clk_ops[cb][nop++] = (ExecOp){EXEC_OP_COPY, ncp++};

        for (uint32_t k = 0; k < kStressClksPerCb; k++) {
          wb->clk_labels[cb][nlb] = (ExecLabel){
            .va = clocks_va + (uint64_t)(cb * kStressClksPerCb + k) * 8ull,
            .value = 0, .bytes = 8u, .clock = 1u,
          };
          wb->clk_ops[cb][nop++] = (ExecOp){EXEC_OP_LABEL, nlb++};

          if (k & 1u) {
            // Mix MTLStageDispatch work between clock=1 labels inside the same CB.
            wb->clk_copies[cb][ncp] = (ExecCopy){
              .kind = EXEC_COPY_FILL, .to_va = wa, .bytes = 256u, .fill = fill_pat,
            };
            wb->clk_ops[cb][nop++] = (ExecOp){EXEC_OP_COPY, ncp++};
          } else {
            // Mix clock=0 immediate labels alongside clock=1 labels (matching live lbl=7).
            uint64_t sval = 0xC000000000000000ull | ((uint64_t)w << 16) | ((uint64_t)cb << 8) | k;
            wb->clk_labels[cb][nlb] = (ExecLabel){
              .va = sent_va + (uint64_t)(cb * kStressClksPerCb + k) * 8ull,
              .value = sval, .bytes = 8u, .clock = 0u,
            };
            wb->clk_ops[cb][nop++] = (ExecOp){EXEC_OP_LABEL, nlb++};
          }
        }

        uint64_t gval = gate_seq++;
        expected_gate[cb] = gval;
        wb->clk_labels[cb][nlb] = (ExecLabel){
          .va = gate_va + (uint64_t)cb * 8ull,
          .value = gval, .bytes = 8u, .clock = 0u,
        };
        wb->clk_ops[cb][nop++] = (ExecOp){EXEC_OP_LABEL, nlb++};

        wb->clk_streams[cb] = (ExecStream){
          .version = EXEC_VERSION,
          .nops = nop, .ops = wb->clk_ops[cb],
          .ncopies = ncp, .copies = wb->clk_copies[cb],
          .nlabels = nlb, .labels = wb->clk_labels[cb],
        };

        // A clock submission on queue 0 and a WAIT_LABEL for it, so that exec.c commits it as its own MTL4CommandBuffer while the next ones overlap
        // on the GPU.
        if (!execSubmit(ex, 0, &wb->clk_streams[cb])) {
          execGate(ex, 0);
          fprintf(stderr, "FAIL: execSubmit q0 failed wave=%u cb=%u\n", w, cb);
          rc = setup_err_rc;
          goto teardown;
        }
        execWaitLabel(ex, 0, gate_va + (uint64_t)cb * 8ull, 8u, gval);

        // Interleaved non-label CB on queue 1 (independent of queue 0, mirroring t=50051..50053).
        uint64_t ngval = ngate_seq++;
        expected_ngate[cb] = ngval;
        wb->nl_copies[cb][0] = (ExecCopy){
          .kind = EXEC_COPY_FILL, .to_va = wbuf_c, .bytes = 4096u, .fill = fill_pat ^ 0x55555555u,
        };
        wb->nl_ops[cb][0] = (ExecOp){EXEC_OP_COPY, 0u};
        wb->nl_labels[cb][0] = (ExecLabel){
          .va = ngate_va + (uint64_t)cb * 8ull,
          .value = ngval, .bytes = 8u, .clock = 0u,
        };
        wb->nl_ops[cb][1] = (ExecOp){EXEC_OP_LABEL, 0u};
        wb->nl_streams[cb] = (ExecStream){
          .version = EXEC_VERSION,
          .nops = 2u, .ops = wb->nl_ops[cb],
          .ncopies = 1u, .copies = wb->nl_copies[cb],
          .nlabels = 1u, .labels = wb->nl_labels[cb],
        };
        if (!execSubmit(ex, 1, &wb->nl_streams[cb])) {
          execGate(ex, 0);
          fprintf(stderr, "FAIL: execSubmit q1 failed wave=%u cb=%u\n", w, cb);
          rc = setup_err_rc;
          goto teardown;
        }
        execWaitLabel(ex, 1, ngate_va + (uint64_t)cb * 8ull, 8u, ngval);
      }
      execGate(ex, 0);

      int idle_ok = execWaitIdleNoFault(ex, kWaveTimeoutNs);
      if (!idle_ok) timed_out = 1;
      if (!idle_ok || execIsDead(ex) ||
          atomic_load_explicit(&g_faulted, memory_order_acquire)) {
        fprintf(stderr, "FAIL wave=%u: exec timed out or faulted (idle=%d dead=%d faulted=%d)\n",
                w, idle_ok, execIsDead(ex), atomic_load_explicit(&g_faulted, memory_order_acquire));
        rc = setup_err_rc;
        goto teardown;
      }

      uint64_t got_clocks[kStressCbs * kStressClksPerCb];
      uint64_t got_sent[kStressCbs * kStressClksPerCb];
      uint64_t got_gate[kStressCbs];
      uint64_t got_ngate[kStressCbs];
      if (!memHostRead(mem, clocks_va, got_clocks, sizeof got_clocks, &bad) ||
          !memHostRead(mem, sent_va, got_sent, sizeof got_sent, &bad) ||
          !memHostRead(mem, gate_va, got_gate, sizeof got_gate, &bad) ||
          !memHostRead(mem, ngate_va, got_ngate, sizeof got_ngate, &bad)) {
        fprintf(stderr, "memHostRead failed at 0x%llx\n", (unsigned long long)bad);
        rc = setup_err_rc;
        goto teardown;
      }

      char why[256] = "";
      if (!verify_clock_wave(got_clocks, kStressCbs, kStressClksPerCb, why, sizeof why)) {
        fprintf(stderr, "FAIL wave=%u: %s\n", w, why);
        rc = setup_err_rc;
        goto teardown;
      }
      for (uint32_t cb = 0; cb < kStressCbs; cb++) {
        if (got_gate[cb] != expected_gate[cb] || got_ngate[cb] != expected_ngate[cb]) {
          fprintf(stderr, "FAIL wave=%u cb=%u gate mismatch (got %llu/%llu want %llu/%llu)\n",
                  w, cb, (unsigned long long)got_gate[cb], (unsigned long long)got_ngate[cb],
                  (unsigned long long)expected_gate[cb], (unsigned long long)expected_ngate[cb]);
          rc = setup_err_rc;
          goto teardown;
        }
        for (uint32_t k = 0; k < kStressClksPerCb; k += 2) {
          uint64_t want = 0xC000000000000000ull | ((uint64_t)w << 16) | ((uint64_t)cb << 8) | k;
          if (got_sent[cb * kStressClksPerCb + k] != want) {
            fprintf(stderr, "FAIL wave=%u cb=%u k=%u sentinel mismatch (got 0x%llx want 0x%llx)\n",
                    w, cb, k, (unsigned long long)got_sent[cb * kStressClksPerCb + k], (unsigned long long)want);
            rc = setup_err_rc;
            goto teardown;
          }
        }
        uint32_t wb_word = 0, wc_word = 0;
        if (!memHostRead(mem, work_b_va + (uint64_t)cb * 4096ull, &wb_word, 4, &bad) ||
            !memHostRead(mem, work_c_va + (uint64_t)cb * 4096ull, &wc_word, 4, &bad)) {
          fprintf(stderr, "memHostRead work failed at 0x%llx\n", (unsigned long long)bad);
          rc = setup_err_rc;
          goto teardown;
        }
        if (wb_word != fill_pat || wc_word != (fill_pat ^ 0x55555555u)) {
          fprintf(stderr, "FAIL wave=%u cb=%u work pattern mismatch (wb=0x%x wc=0x%x)\n",
                  w, cb, wb_word, wc_word);
          rc = setup_err_rc;
          goto teardown;
        }
      }
      if (w == 0) memcpy(wave0_clocks, got_clocks, sizeof wave0_clocks);
    }

    const uint64_t p1_end_tickets = execCommitted(ex);
    const uint64_t delta_p1 = p1_end_tickets - base_tickets;
    const uint64_t want_p1_tickets = (uint64_t)run_waves * 2ull * (uint64_t)kStressCbs;
    if (delta_p1 < want_p1_tickets) {
      fprintf(stderr, "FAIL: Phase 1 expected >=%llu distinct tickets (q0+q1), got %llu\n",
              (unsigned long long)want_p1_tickets, (unsigned long long)delta_p1);
      rc = setup_err_rc;
      goto teardown;
    }

    if (neg) {
      // verify_clock_wave must refuse clocks that are zero (resolveCounterHeap not waited for) and clocks that run backwards, checked against real
      // GPU data.
      char why0[256] = "", why1[256] = "";
      uint64_t bad_zero[kStressCbs * kStressClksPerCb];
      uint64_t bad_back[kStressCbs * kStressClksPerCb];
      memcpy(bad_zero, wave0_clocks, sizeof bad_zero);
      memcpy(bad_back, wave0_clocks, sizeof bad_back);
      bad_zero[3] = 0;
      if (bad_back[3] < 2ull) {
        for (uint32_t k = 0; k <= 3u; k++) bad_back[k] = 100ull;
      }
      bad_back[4] = bad_back[3] - 1ull;

      int ok0 = verify_clock_wave(bad_zero, kStressCbs, kStressClksPerCb, why0, sizeof why0);
      int ok1 = verify_clock_wave(bad_back, kStressCbs, kStressClksPerCb, why1, sizeof why1);
      if (!ok0 && !ok1 &&
          strstr(why0, "non-monotonic or zero GPU clock") != NULL &&
          strstr(why0, "(v=0)") != NULL &&
          strstr(why1, "non-monotonic or zero GPU clock") != NULL &&
          strstr(why1, " < ") != NULL) {
        fprintf(stderr, "test_exec_clock_label_stress --neg: %s | %s\n", why0, why1);
        rc = 1;
      } else {
        fprintf(stderr, "UNEXPECTED PASS: --neg missed corrupted clock (ok0=%d ok1=%d why0=%s why1=%s)\n",
                ok0, ok1, why0, why1);
        rc = 0;
      }
      goto teardown;
    }

    // Phase 2: several submits in one command buffer (32 waves of 4 submits with 8 clock=1 labels each, released at once by execGate).
    for (uint32_t w = 0; w < kCoalescedWaves; w++) {
      uint64_t zeros[kCoalescedSubs * kStressClksPerCb];
      memset(zeros, 0, sizeof zeros);
      uint64_t bad = 0;
      if (!memHostWrite(mem, clocks_va, zeros, sizeof zeros, &bad)) {
        fprintf(stderr, "memHostWrite coalesced zero failed at 0x%llx\n", (unsigned long long)bad);
        rc = 1;
        goto teardown;
      }
      const uint64_t t_before = execCommitted(ex);
      execGate(ex, 1);
      for (uint32_t si = 0; si < kCoalescedSubs; si++) {
        for (uint32_t k = 0; k < kStressClksPerCb; k++) {
          wb->c_labels[si][k] = (ExecLabel){
            .va = clocks_va + (uint64_t)(si * kStressClksPerCb + k) * 8ull,
            .value = 0, .bytes = 8u, .clock = 1u,
          };
          wb->c_ops[si][k] = (ExecOp){EXEC_OP_LABEL, k};
        }
        wb->c_streams[si] = (ExecStream){
          .version = EXEC_VERSION,
          .nops = kStressClksPerCb, .ops = wb->c_ops[si],
          .nlabels = kStressClksPerCb, .labels = wb->c_labels[si],
        };
        if (!execSubmit(ex, 0, &wb->c_streams[si])) {
          execGate(ex, 0);
          fprintf(stderr, "FAIL: coalesced submit failed wave=%u si=%u\n", w, si);
          rc = 1;
          goto teardown;
        }
      }
      execGate(ex, 0);

      int idle_ok = execWaitIdleNoFault(ex, kWaveTimeoutNs);
      if (!idle_ok) timed_out = 1;
      if (!idle_ok || execIsDead(ex) ||
          atomic_load_explicit(&g_faulted, memory_order_acquire)) {
        fprintf(stderr, "FAIL coalesced wave=%u: exec timed out or faulted (idle=%d dead=%d faulted=%d)\n",
                w, idle_ok, execIsDead(ex), atomic_load_explicit(&g_faulted, memory_order_acquire));
        rc = 1;
        goto teardown;
      }
      const uint64_t wave_tickets = execCommitted(ex) - t_before;
      if (wave_tickets != 1ull) {
        fprintf(stderr, "FAIL coalesced wave=%u: expected 4 submits to coalesce into 1 ticket, got %llu\n",
                w, (unsigned long long)wave_tickets);
        rc = 1;
        goto teardown;
      }

      uint64_t got[kCoalescedSubs * kStressClksPerCb];
      if (!memHostRead(mem, clocks_va, got, sizeof got, &bad)) {
        fprintf(stderr, "memHostRead coalesced failed at 0x%llx\n", (unsigned long long)bad);
        rc = 1;
        goto teardown;
      }
      char why[256] = "";
      if (!verify_clock_wave(got, 1u, kCoalescedSubs * kStressClksPerCb, why, sizeof why)) {
        fprintf(stderr, "FAIL coalesced wave=%u: %s\n", w, why);
        rc = 1;
        goto teardown;
      }
    }

    // Phase 3: phase 1 had a ticket for each submit, phase 2 exactly one a wave, and all have retired.
    ExecBreakdown b1 = {0};
    execMemStats(ex, &b1);
    const uint64_t delta_p2 = b1.committed_ticket - p1_end_tickets;
    printf("test_exec_clock_label_stress: waves=%u+%u clocks=%u p1_tickets=%llu p2_tickets=%llu ended=%llu/%llu\n",
           (unsigned)kStressWaves, (unsigned)kCoalescedWaves,
           (unsigned)(kStressWaves * kStressCbs * kStressClksPerCb + kCoalescedWaves * kCoalescedSubs * kStressClksPerCb),
           (unsigned long long)delta_p1,
           (unsigned long long)delta_p2,
           (unsigned long long)b1.ended_ticket,
           (unsigned long long)b1.committed_ticket);
    if (delta_p2 != (uint64_t)kCoalescedWaves) {
      fprintf(stderr, "FAIL: Phase 2 expected %u coalesced tickets, got %llu\n",
              (unsigned)kCoalescedWaves, (unsigned long long)delta_p2);
      rc = 1;
      goto teardown;
    }
    if (b1.ended_ticket != b1.committed_ticket) {
      fprintf(stderr, "FAIL: tickets did not fully retire (ended=%llu committed=%llu)\n",
              (unsigned long long)b1.ended_ticket, (unsigned long long)b1.committed_ticket);
      rc = 1;
      goto teardown;
    }

    rc = 0;

  teardown:
    {
      int unmapped = !gpu_map_attempted;
      if (ex) {
        execGate(ex, 0);
        if (!timed_out && gpu_mapped && !execIsDead(ex)) {
          uint32_t none[kStressPages];
          for (uint32_t i = 0; i < kStressPages; i++) none[i] = MEM_NONE;
          unmapped = execMapSync(ex, &mp, 1, none, kStressPages);
          if (unmapped) {
            if (!execWaitIdleNoFault(ex, kWaveTimeoutNs)) {
              unmapped = 0;
              timed_out = 1;
            } else if (execIsDead(ex)) {
              unmapped = 0;
            }
          }
        }
        if (!timed_out) {
          execDestroy(ex);
          ex = NULL;
        }
      }
      if (gpu_mapped && !unmapped) {
        fprintf(stderr, "FAIL: teardown GPU unmap failed (timed_out=%d)\n", timed_out);
        if (rc == 0 || neg) rc = setup_err_rc;
      }
      // The streams' memory goes only after execDestroy(), so that no active or cancelled submit points into it.
      if (!timed_out) {
        free(wb);
        wb = NULL;
      }
      if (!timed_out && unmapped) {
        uint32_t none[kStressPages];
        for (uint32_t i = 0; i < kStressPages; i++) none[i] = MEM_NONE;
        memMap(mem, base_va, none, kStressPages, 0);
        memFree(mem, first_page, kStressPages);
        memRelease(mem, base_va, (uint64_t)kStressPages * MEM_PAGE);
        memDestroy(mem);
      }
      [[NSFileManager defaultManager] removeItemAtPath:@(tmpdir) error:nil];
    }
    if (!neg && rc == 0) printf("test_exec_clock_label_stress: PASS\n");
    return rc;
  }
}
