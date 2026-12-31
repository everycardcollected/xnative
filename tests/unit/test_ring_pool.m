// The upload and scratch chunks that all queues share (exec_metal.m): reuse, the cap, chunks over the usual size thrown out at once, and the memory
// figures.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mem.h"
#include "exec.h"
#include "exec_dev.h"

static void on_fault(void *ctx, const char *name, const char *detail) {
  (void)ctx;
  fprintf(stderr, "FATAL exec fault: %s: %s\n", name ? name : "?", detail ? detail : "");
  abort();
}

int main(int argc, char **argv) {
  int neg = (argc > 1 && strcmp(argv[1], "--neg") == 0);
  // 64 MiB for each kind, so 128 MiB together; the defaults (exec_chunk_pool.h) are covered CPU-only by test_exec_chunk_pool.
  setenv("XNATIVE_RING_POOL_MIB", "64", 1);
  // With --neg, errors of the setup exit with 128, so that they are not taken for a fault that was caught (exit 1).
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
    if (!mem) { fprintf(stderr, "memCreate failed: %d\n", merr); return setup_err_rc; }

    uint64_t dst_va = 0;
    uint32_t page = 0;
    if (memReserve(mem, 0, 256u * 1024u, MEM_PAGE, MEM_LO, MEM_HI, &dst_va) != MEM_OK ||
        memPages(mem, 4, 1, &page) != MEM_OK) {
      fprintf(stderr, "memReserve/memPages failed\n");
      memDestroy(mem);
      return setup_err_rc;
    }
    uint32_t pages[4] = {page, page + 1, page + 2, page + 3};
    if (memMap(mem, dst_va, pages, 4, MEM_R | MEM_W) != MEM_OK) {
      fprintf(stderr, "memMap failed\n");
      memFree(mem, page, 4);
      memRelease(mem, dst_va, 256u * 1024u);
      memDestroy(mem);
      return setup_err_rc;
    }

    char tmpdir[] = "/tmp/xn_ring_pool_XXXXXX";
    if (!mkdtemp(tmpdir)) {
      uint32_t none4[4] = {MEM_NONE, MEM_NONE, MEM_NONE, MEM_NONE};
      memMap(mem, dst_va, none4, 4, 0);
      memFree(mem, page, 4);
      memRelease(mem, dst_va, 256u * 1024u);
      memDestroy(mem);
      return setup_err_rc;
    }

    ExecConfig ec = {
      .queues = 1, .view_rows = 256, .sampler_rows = 256,
      .fault = on_fault, .archive = tmpdir,
    };
    ExecErr eerr = EXEC_OK;
    Exec *ex = execCreate((__bridge void *)dev, mem, &ec, &eerr);
    if (!ex) {
      fprintf(stderr, "execCreate failed: %d\n", eerr);
      [[NSFileManager defaultManager] removeItemAtPath:@(tmpdir) error:nil];
      uint32_t none4[4] = {MEM_NONE, MEM_NONE, MEM_NONE, MEM_NONE};
      memMap(mem, dst_va, none4, 4, 0);
      memFree(mem, page, 4);
      memRelease(mem, dst_va, 256u * 1024u);
      memDestroy(mem);
      return setup_err_rc;
    }

    ExecMap mp = {.va = dst_va, .first_page = 0, .pages = 4};
    if (!execMapSync(ex, &mp, 1, pages, 4)) {
      fprintf(stderr, "execMapSync failed\n");
      rc = setup_err_rc;
      goto teardown;
    }

    // 1 (burst): 48 tickets with 64 KiB uploads; pooled shared bytes must be >= 4 MiB and the pool within its limit.
    enum { NBURST = 48 };
    static uint8_t payload[64 * 1024];
    memset(payload, 0x5a, sizeof payload);
    ExecOp ops[1] = {{EXEC_OP_LABEL, 0}};
    ExecLabel lbls[NBURST];
    ExecStream streams[NBURST];
    for (int i = 0; i < NBURST; i++) {
      lbls[i] = (ExecLabel){.va = dst_va + (uint64_t)(i % 32) * 8ull, .value = (uint64_t)(i + 1), .bytes = 8, .clock = 0};
      streams[i] = (ExecStream){
        .version = EXEC_VERSION, .nops = 1, .ops = ops,
        .nlabels = 1, .labels = &lbls[i],
        .upload_bytes = sizeof payload, .upload = payload,
      };
      if (!execSubmit(ex, 0, &streams[i])) {
        fprintf(stderr, "submit %d failed\n", i);
        rc = setup_err_rc;
        goto teardown;
      }
    }
    execDrain(ex);

    ExecBreakdown b1 = {0};
    execMemStats(ex, &b1);
    printf("after burst1: pool_sh=%.1fMB pool_pr=%.1fMB flight=%.1fMB alloc=%llu reused=%llu evicted=%llu tickets=%llu/%llu\n",
           (double)b1.ring_shared_pool_bytes / 1048576.0,
           (double)b1.ring_private_pool_bytes / 1048576.0,
           (double)(b1.ring_shared_flight_bytes + b1.ring_private_flight_bytes) / 1048576.0,
           (unsigned long long)b1.chunks_alloc,
           (unsigned long long)b1.chunks_reused,
           (unsigned long long)b1.chunks_evicted,
           (unsigned long long)b1.ended_ticket,
           (unsigned long long)b1.committed_ticket);

    if (b1.ring_shared_pool_bytes < (4ull << 20)) {
      fprintf(stderr, "FAIL: expected at least one 4 MiB chunk in shared pool (got %llu bytes)\n",
              (unsigned long long)b1.ring_shared_pool_bytes);
      rc = setup_err_rc;
      goto teardown;
    }

    char why[160] = "";
    if (neg) {
      // The planted fault: the real check of the cap (execCheckRingPoolCap) against shared pool bytes the GPU really has (>= 4 MiB), with a cap of 2
      // MiB, below kChunkSize (4 MiB). Exits 1 only when it returns 0 and says "exceeds cap", 0 if it was missed, 128 on errors of the setup.
      const uint64_t neg_cap = 2ull << 20;
      int within_cap = execCheckRingPoolCap(&b1, neg_cap, why);
      if (!within_cap && strstr(why, "exceeds cap") != NULL) {
        fprintf(stderr, "test_ring_pool --neg: %s\n", why);
        rc = 1;
      } else {
        fprintf(stderr, "UNEXPECTED PASS: --neg failed to catch real cap violation (within_cap=%d pool_sh=%llu cap=%llu why=%s)\n",
                within_cap, (unsigned long long)b1.ring_shared_pool_bytes, (unsigned long long)neg_cap, why);
        rc = 0;
      }
      goto teardown;
    }

    if (!execCheckRingPoolCap(&b1, 0, why)) {
      fprintf(stderr, "FAIL [burst1]: %s\n", why);
      rc = 1;
      goto teardown;
    }

    // 2: 32 tickets one after the other must use pooled chunks, with 0 new allocations.
    uint64_t alloc_before = b1.chunks_alloc;
    uint64_t reused_before = b1.chunks_reused;
    for (int i = 0; i < 32; i++) {
      if (!execSubmit(ex, 0, &streams[i % NBURST])) { rc = 1; goto teardown; }
      execDrain(ex);
    }
    ExecBreakdown b2 = {0};
    execMemStats(ex, &b2);
    printf("after wave2:  pool_sh=%.1fMB alloc=%llu(+%llu) reused=%llu(+%llu) evicted=%llu\n",
           (double)b2.ring_shared_pool_bytes / 1048576.0,
           (unsigned long long)b2.chunks_alloc, (unsigned long long)(b2.chunks_alloc - alloc_before),
           (unsigned long long)b2.chunks_reused, (unsigned long long)(b2.chunks_reused - reused_before),
           (unsigned long long)b2.chunks_evicted);

    if (b2.chunks_reused <= reused_before || b2.chunks_alloc > alloc_before) {
      fprintf(stderr, "FAIL: wave2 did not reuse pooled chunks (alloc +%llu, reused +%llu)\n",
              (unsigned long long)(b2.chunks_alloc - alloc_before),
              (unsigned long long)(b2.chunks_reused - reused_before));
      rc = 1;
      goto teardown;
    }

    // The limit of 128 MiB for both kinds together, without depending on time. Uploads of rising power-of-two sizes (8, 16, 32, 64 MiB on top of the
    // pooled 4 MiB chunk), drained after each, so that none can reuse another's chunk however fast the GPU is: 4 + 8 + 16 + 32 = 60 MiB kept, 64 MiB
    // make 124 MiB, more than one kind's 64 and still kept. Then two at once: the second one is too much.
    const size_t bucket_uploads[4] = {
      6u  * 1024u * 1024u, // rounds to 8 MiB
      12u * 1024u * 1024u, // rounds to 16 MiB
      24u * 1024u * 1024u, // rounds to 32 MiB
      48u * 1024u * 1024u, // rounds to 64 MiB -> 60 + 64 = 124 MiB
    };
    uint8_t *bucket_buf = calloc(1, bucket_uploads[3]);
    if (!bucket_buf) { fprintf(stderr, "OOM allocating 48 MiB buffer\n"); rc = 1; goto teardown; }
    uint64_t ev_before_cap = b2.chunks_evicted;
    for (int bi = 0; bi < 4; bi++) {
      ExecStream bs = {
        .version = EXEC_VERSION, .nops = 1, .ops = ops,
        .nlabels = 1, .labels = &lbls[0],
        .upload_bytes = bucket_uploads[bi], .upload = bucket_buf,
      };
      if (!execSubmit(ex, 0, &bs)) { free(bucket_buf); rc = 1; goto teardown; }
      execDrain(ex);
    }
    ExecBreakdown full = {0};
    execMemStats(ex, &full);
    if (full.chunks_evicted != ev_before_cap) { fprintf(stderr, "FAIL: a chunk was thrown out below the limit of both kinds\n"); free(bucket_buf); rc = 1; goto teardown; }
    ExecStream both[2];
    for (int i = 0; i < 2; i++) both[i] = (ExecStream){.version = EXEC_VERSION, .nops = 1, .ops = ops, .nlabels = 1, .labels = &lbls[i], .upload_bytes = bucket_uploads[3], .upload = bucket_buf};
    if (!execSubmit(ex, 0, &both[0]) || !execSubmit(ex, 0, &both[1])) { execDrain(ex); free(bucket_buf); rc = 1; goto teardown; }
    execDrain(ex);
    free(bucket_buf);
    ExecBreakdown b3 = {0};
    execMemStats(ex, &b3);
    printf("after 2 of 64M: pool_sh=%.1fMB evicted=%llu(+%llu)\n",
           (double)b3.ring_shared_pool_bytes / 1048576.0,
           (unsigned long long)b3.chunks_evicted, (unsigned long long)(b3.chunks_evicted - ev_before_cap));
    if (b3.chunks_evicted <= ev_before_cap) {
      fprintf(stderr, "FAIL: two chunks of 64 MiB at once beside 60 MiB did not reach the limit of 128 MiB\n");
      rc = 1;
      goto teardown;
    }
    if (!execCheckRingPoolCap(&b3, 0, why)) {
      fprintf(stderr, "FAIL [cap124M]: %s\n", why);
      rc = 1;
      goto teardown;
    }

    // 4: a 68 MiB upload (> kMaxPoolChunkSize = 64 MiB) must go at once on drain.
    size_t big_sz = 68u * 1024u * 1024u;
    uint8_t *big = calloc(1, big_sz);
    if (!big) { fprintf(stderr, "OOM allocating 68 MiB buffer\n"); rc = 1; goto teardown; }
    ExecStream big_s = {
      .version = EXEC_VERSION, .nops = 1, .ops = ops,
      .nlabels = 1, .labels = &lbls[0],
      .upload_bytes = big_sz, .upload = big,
    };
    uint64_t ev_before_big = b3.chunks_evicted;
    if (!execSubmit(ex, 0, &big_s)) { free(big); rc = 1; goto teardown; }
    execDrain(ex);
    free(big);
    ExecBreakdown b4 = {0};
    execMemStats(ex, &b4);
    printf("after big68M: pool_sh=%.1fMB evicted=%llu(+%llu)\n",
           (double)b4.ring_shared_pool_bytes / 1048576.0,
           (unsigned long long)b4.chunks_evicted, (unsigned long long)(b4.chunks_evicted - ev_before_big));
    if (b4.chunks_evicted <= ev_before_big) {
      fprintf(stderr, "FAIL: oversized 68 MiB chunk (> 64 MiB kMaxPoolChunkSize) was not evicted!\n");
      rc = 1;
      goto teardown;
    }
    if (!execCheckRingPoolCap(&b4, 0, why)) {
      fprintf(stderr, "FAIL [big68M]: %s\n", why);
      rc = 1;
      goto teardown;
    }

    rc = 0;

  teardown:
    {
      uint32_t none4[4] = {MEM_NONE, MEM_NONE, MEM_NONE, MEM_NONE};
      execMapSync(ex, &mp, 1, none4, 4);
      execDrain(ex);
      execDestroy(ex);
      memMap(mem, dst_va, none4, 4, 0);
      memFree(mem, page, 4);
      memRelease(mem, dst_va, 256u * 1024u);
      memDestroy(mem);
      [[NSFileManager defaultManager] removeItemAtPath:@(tmpdir) error:nil];
    }
    if (!neg && rc == 0) printf("test_ring_pool: PASS\n");
    return rc;
  }
}
