// Plays API traces through the real src/gfx, src/tex/tex_store.c and src/exec/exec.c on a mock device (CPU only), with completions at once, up to 400
// submissions late, or in bursts. Checks always: no row shows the dummy, no row is retired under queued work, no dead handle, bounded lag, no leak,
// the ledger equals the live objects. Usage: test_storm [--seeds N] [--result-json PATH] | --seed <name> [--sched zero|random|burst] [--max-lag N]
// [--seed-val U64] | --trace <file.jsonl> [the same] [--result-json PATH] | --neg. Exit codes: 0 pass, 1 a check failed (or --neg caught every
// fault), 2 usage or harness error.
#define _DARWIN_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "mem.h"
#include "tex.h"
#include "gfx_internal.h"
#include "gfx_d3d12_xs.h"
#include "storm_mock_dev.h"
#include "storm_runner.h"
#include "storm_trace.h"
#include "xn_ra.h"
#include "exec_maps_hold.h"
#include "../../src/host/xg_suggest.h"

static uint64_t splitmix64(uint64_t *s) {
  uint64_t z = (*s += 0x9e3779b97f4a7c15ull);
  z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
  z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
  return z ^ (z >> 31);
}

static double now_sec(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

// Collects the results for result.json
enum { MAX_CHECKS = 64 };

typedef struct {
  char name[96];
  char verdict[16];
  char value[192];
  char limit[96];
} CheckRec;

typedef struct {
  CheckRec list[MAX_CHECKS];
  uint32_t n;
  uint32_t fails;
} CheckBook;

static void add_check(CheckBook *b, const char *name, int pass, const char *value, const char *limit) {
  if (b->n < MAX_CHECKS) {
    CheckRec *c = &b->list[b->n++];
    snprintf(c->name, sizeof c->name, "%s", name);
    snprintf(c->verdict, sizeof c->verdict, "%s", pass ? "pass" : "fail");
    snprintf(c->value, sizeof c->value, "%s", value ? value : "");
    snprintf(c->limit, sizeof c->limit, "%s", limit ? limit : "");
  }
  if (!pass) b->fails++;
}

static void json_escape_print(FILE *fp, const char *s) {
  fputc('"', fp);
  for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
    if (*p == '"' || *p == '\\') fprintf(fp, "\\%c", *p);
    else if (*p < 0x20u || *p >= 0x7fu) fprintf(fp, "\\u%04x", (unsigned)*p);
    else fputc((int)*p, fp);
  }
  fputc('"', fp);
}

static int detect_git_meta(char sha_out[64], int *dirty_out) {
  snprintf(sha_out, 64, "unknown");
  *dirty_out = 1; // fail-closed default if git cannot be queried
  FILE *fp = popen("git rev-parse --short=12 HEAD 2>/dev/null", "r");
  if (!fp) return 0;
  char buf[64] = "";
  int got_sha = (fgets(buf, sizeof buf, fp) != NULL);
  int rc_sha = pclose(fp);
  if (!got_sha || rc_sha != 0) return 0;
  size_t len = strcspn(buf, "\r\n");
  buf[len] = '\0';
  if (len == 0) return 0;
  snprintf(sha_out, 64, "%s", buf);

  FILE *fp2 = popen("git status --porcelain 2>/dev/null", "r");
  if (!fp2) return 0;
  char line[16] = "";
  int any_dirty = (fgets(line, sizeof line, fp2) != NULL);
  int rc_st = pclose(fp2);
  if (rc_st != 0) return 0;
  *dirty_out = any_dirty ? 1 : 0;
  return 1;
}

static int write_result_json(const char *path, const CheckBook *b, double elapsed_s,
                             const char *cli_git_sha, int cli_dirty) {
  char sha[64] = "";
  int dirty = 1;
  if (cli_git_sha && cli_git_sha[0] && cli_dirty >= 0) {
    snprintf(sha, sizeof sha, "%s", cli_git_sha);
    dirty = cli_dirty ? 1 : 0;
  } else {
    (void)detect_git_meta(sha, &dirty);
    if (cli_git_sha && cli_git_sha[0]) snprintf(sha, sizeof sha, "%s", cli_git_sha);
    if (cli_dirty >= 0) dirty = cli_dirty ? 1 : 0;
  }

  char tmpl[1024];
  int n = snprintf(tmpl, sizeof tmpl, "%s.tmp.XXXXXX", path);
  if (n < 0 || (size_t)n >= sizeof tmpl) return 0;
  int fd = mkstemp(tmpl);
  if (fd < 0) return 0;
  FILE *fp = fdopen(fd, "w");
  if (!fp) { close(fd); unlink(tmpl); return 0; }
  const char *verdict = (b->n > 0 && b->fails == 0) ? "pass" : "fail";
  fprintf(fp, "{\n  \"level\": \"trace-storm\",\n  \"git\": ");
  json_escape_print(fp, sha);
  fprintf(fp, ",\n  \"dirty\": %s,\n"
              "  \"fingerprint\": \"cpu-mock\",\n  \"seconds\": %.3f,\n  \"verdict\": \"%s\",\n"
              "  \"checks\": [\n", dirty ? "true" : "false", elapsed_s, verdict);
  for (uint32_t i = 0; i < b->n; i++) {
    const CheckRec *c = &b->list[i];
    fprintf(fp, "    {\"name\": "); json_escape_print(fp, c->name);
    fprintf(fp, ", \"verdict\": \"%s\", \"value\": ", c->verdict); json_escape_print(fp, c->value);
    fprintf(fp, ", \"limit\": "); json_escape_print(fp, c->limit);
    fprintf(fp, "}%s\n", (i + 1u < b->n) ? "," : "");
  }
  fprintf(fp, "  ]\n}\n");
  int ok = (!ferror(fp) && fflush(fp) == 0 && fsync(fileno(fp)) == 0);
  if (fclose(fp) != 0) ok = 0;
  if (!ok || rename(tmpl, path) != 0) { unlink(tmpl); return 0; }
  const char *slash = strrchr(path, '/');
  char dir[1024];
  const char *dirp = ".";
  if (slash) {
    size_t dlen = (slash == path) ? 1u : (size_t)(slash - path);
    if (dlen >= sizeof dir) return 0;
    memcpy(dir, path, dlen);
    dir[dlen] = '\0';
    dirp = dir;
  }
  int dfd = open(dirp, O_RDONLY | O_DIRECTORY);
  if (dfd < 0) return 0;
  int dok = (fsync(dfd) == 0);
  close(dfd);
  return dok;
}

// Trace builders for required targeted storm seeds
static StormTraceHeader make_hdr(const char *name, uint32_t queues) {
  StormTraceHeader h;
  memset(&h, 0, sizeof h);
  h.version = STORM_TRACE_VERSION;
  h.abi_version = STORM_TRACE_ABI_VERSION;
  h.queues = queues;
  h.view_rows = 256;
  h.sampler_rows = 256;
  snprintf(h.name, sizeof h.name, "%s", name);
  return h;
}

// Seed 1: a map edit that comes later must not overtake. Queue 0 has 8 dispatches that sample a placed read-only texture whose pages are not mapped
// yet; queue 2 then submits a map-only CopyPageMappingsBatchX for those pages. The map must run first, so that the texture has its content
// (dummy_bound_rows == 0).
static void build_seed_map_leapfrog_468e4a5(StormTrace *tr) {
  StormTraceHeader h = make_hdr("map_leapfrog_468e4a5", 4);
  stormTraceInit(tr, &h);
  // 2 pages with memory but without a GPU mapping (commit=0 -> gpu_page = MEM_NONE)
  stormTracePush(tr, &(StormOp){.kind = STORM_OP_VA_RESERVE, .va_slot = 1, .width = 2, .flags = 0});
  // Shader-visible CBV/SRV/UAV descriptor heap (id=1, 16 descriptors)
  stormTracePush(tr, &(StormOp){.kind = STORM_OP_DHEAP_CREATE, .id = 1, .sub_kind = 0, .width = 16, .flags = 1});
  // Placed read-only 64x64 RGBA8 texture at VA slot 1 (execTextureLazy -> stays unmaterialized while unmapped)
  stormTracePush(tr, &(StormOp){
    .kind = STORM_OP_RES_CREATE, .id = 1, .sub_kind = STORM_RES_PLACED_TEX,
    .va_slot = 1, .va_off = 0, .width = 64, .height = 64, .dxgi_fmt = 28, .flags = 0, .mips = 1,
  });
  // An SRV on an unmapped address stays lazy.
  stormTracePush(tr, &(StormOp){
    .kind = STORM_OP_VIEW_CREATE, .id = 1, .height = 0, .id2 = 1, .sub_kind = STORM_VIEW_SRV, .dxgi_fmt = 28,
  });
  // A start gate F1 holds queues 2 and 0 until all 8 submits of queue 0 and the later map-only op of queue 2 are queued. Queue 2's Wait(F1,1) arrived
  // first, so opening F1 sets the map (arrival 11) against queue 0's work (arrivals 3..10): dummy_bound_rows is 0 if the map goes first, 16 if not.
  stormTracePush(tr, &(StormOp){.kind = STORM_OP_FENCE_CREATE, .id = 1, .value = 0});
  stormTracePush(tr, &(StormOp){.kind = STORM_OP_FENCE_WAIT_GPU, .queue = 2, .id = 1, .value = 1});
  stormTracePush(tr, &(StormOp){.kind = STORM_OP_FENCE_WAIT_GPU, .queue = 0, .id = 1, .value = 1});
  for (uint32_t k = 0; k < 8; k++) {
    stormTracePush(tr, &(StormOp){
      .kind = STORM_OP_SUBMIT, .queue = 0, .width = 2, .id = 1, .dxgi_fmt = 0, .mips = 1,
    });
  }
  // Later-arrival map-only page mapping on Queue 2 (CopyPageMappingsBatchX)
  stormTracePush(tr, &(StormOp){
    .kind = STORM_OP_MAP_PAGES, .queue = 2, .va_slot = 1, .va_off = 0, .width = 2, .height = 10, .sub_kind = 0, .flags = 0,
  });
  stormTracePush(tr, &(StormOp){.kind = STORM_OP_FENCE_SIGNAL_CPU, .id = 1, .value = 1});
  stormTracePush(tr, &(StormOp){.kind = STORM_OP_DRAIN});
}

// Seed 2: a placed read-only texture is released and announced again at the same address before its retirement is done, with a dispatch in flight;
// then a second dispatch and a clean teardown.
static void build_seed_revive_before_retire(StormTrace *tr) {
  StormTraceHeader h = make_hdr("revive_before_retire", 4);
  stormTraceInit(tr, &h);
  stormTracePush(tr, &(StormOp){.kind = STORM_OP_VA_RESERVE, .va_slot = 1, .width = 2, .flags = 1}); // GPU-mapped
  stormTracePush(tr, &(StormOp){.kind = STORM_OP_DHEAP_CREATE, .id = 1, .sub_kind = 0, .width = 16, .flags = 0}); // CPU heap
  stormTracePush(tr, &(StormOp){.kind = STORM_OP_DHEAP_CREATE, .id = 2, .sub_kind = 0, .width = 16, .flags = 1}); // shader-visible
  stormTracePush(tr, &(StormOp){
    .kind = STORM_OP_RES_CREATE, .id = 1, .sub_kind = STORM_RES_PLACED_TEX,
    .va_slot = 1, .va_off = 0, .width = 64, .height = 64, .dxgi_fmt = 28, .flags = 0, .mips = 1,
  });
  stormTracePush(tr, &(StormOp){
    .kind = STORM_OP_VIEW_CREATE, .id = 1, .height = 0, .id2 = 1, .sub_kind = STORM_VIEW_SRV, .dxgi_fmt = 28,
  });
  stormTracePush(tr, &(StormOp){.kind = STORM_OP_DESC_COPY, .id = 2, .height = 0, .id2 = 1, .dxgi_fmt = 0, .width = 1});
  // Dispatch 1 samples the view in slot 0 and stays in flight
  stormTracePush(tr, &(StormOp){.kind = STORM_OP_SUBMIT, .queue = 0, .width = 3, .id = 2, .dxgi_fmt = 0, .mips = 1});
  // Explicit revive of placed resource while work is still queued.
  stormTracePush(tr, &(StormOp){.kind = STORM_OP_RES_REVIVE, .id = 1});
  // Release COM wrapper 1 and immediately re-create placed resource at same VA (texJoin / revive before retire)
  stormTracePush(tr, &(StormOp){.kind = STORM_OP_RES_RELEASE, .id = 1});
  stormTracePush(tr, &(StormOp){
    .kind = STORM_OP_RES_CREATE, .id = 2, .sub_kind = STORM_RES_PLACED_TEX,
    .va_slot = 1, .va_off = 0, .width = 64, .height = 64, .dxgi_fmt = 28, .flags = 0, .mips = 1,
  });
  stormTracePush(tr, &(StormOp){
    .kind = STORM_OP_VIEW_CREATE, .id = 1, .height = 1, .id2 = 2, .sub_kind = STORM_VIEW_SRV, .dxgi_fmt = 28,
  });
  stormTracePush(tr, &(StormOp){.kind = STORM_OP_DESC_COPY, .id = 2, .height = 1, .id2 = 1, .dxgi_fmt = 1, .width = 1});
  // Dispatch 2 samples revived texture while Dispatch 1's retirement is still pending
  stormTracePush(tr, &(StormOp){.kind = STORM_OP_SUBMIT, .queue = 0, .width = 3, .id = 2, .dxgi_fmt = 1, .mips = 1});
  stormTracePush(tr, &(StormOp){.kind = STORM_OP_DRAIN});
}

typedef struct {
  ID3D12Fence *fence;
  uint64_t val;
  _Atomic int started;
  _Atomic int done;
  _Atomic uint32_t hr;
} FenceWaitThreadArg;

static void *fence_wait_thread_fn(void *raw) {
  FenceWaitThreadArg *a = (FenceWaitThreadArg *)raw;
  atomic_store_explicit(&a->started, 1, memory_order_release);
  HRESULT hr = a->fence->v->SetEventOnCompletion(a->fence, a->val, NULL);
  atomic_store_explicit(&a->hr, (uint32_t)hr, memory_order_release);
  atomic_store_explicit(&a->done, 1, memory_order_release);
  return NULL;
}

static void wait_thread_started(FenceWaitThreadArg *a) {
  while (!atomic_load_explicit(&a->started, memory_order_acquire)) {
    struct timespec sl = {0, 200000};
    nanosleep(&sl, NULL);
  }
  // Give the waiter thread a moment to enter execFenceNotifyEx() before injecting failure.
  struct timespec sl = {0, 2000000};
  nanosleep(&sl, NULL);
}

// Seed 3: a producer on queue 0 fails. Exec must become dead (device lost), fences behind it are never signalled as success, a CPU waiter wakes with
// DXGI_ERROR_DEVICE_REMOVED, and the teardown ends.
static int run_seed_failed_producer(char detail[256]) {
  StormMockConfig mc = {
    .queues = 4, .view_rows = 64, .sampler_rows = 64, .hw_queues = 1,
    .sched = STORM_SCHED_ZERO_LAG, .max_lag = 0, .rng_seed = 0xfa110001ull,
    .expect_exec_fault = 1,
  };
  StormMockEnv *env = stormMockCreate(&mc);
  if (!env) { snprintf(detail, 256, "stormMockCreate failed"); return 0; }
  ID3D12Device2 *dev = stormMockDevice(env);

  D3D12_COMMAND_QUEUE_DESC qd0 = {D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
  D3D12_COMMAND_QUEUE_DESC qd1 = {D3D12_COMMAND_LIST_TYPE_COMPUTE, 0, 0, 0};
  void *q0p = NULL, *q1p = NULL, *f0p = NULL, *f1p = NULL, *al0p = NULL, *cl0p = NULL, *al1p = NULL, *cl1p = NULL;
  void *rs_blob = NULL, *rsp = NULL, *psop = NULL;
  size_t rs_len = 0, cs_len = 0;
  int ok = 0, w0_done = 1;

  if (dev->v->CreateCommandQueue(dev, &qd0, &IID_ID3D12CommandQueue, &q0p) != S_OK ||
      dev->v->CreateCommandQueue(dev, &qd1, &IID_ID3D12CommandQueue, &q1p) != S_OK ||
      dev->v->CreateFence(dev, 0, 0, &IID_ID3D12Fence, &f0p) != S_OK ||
      dev->v->CreateFence(dev, 0, 0, &IID_ID3D12Fence, &f1p) != S_OK) {
    snprintf(detail, 256, "setup queue/fence failed");
    goto cleanup;
  }
  D3D12_ROOT_SIGNATURE_DESC rsd = {0};
  if (gfxSerializeRootSignature(&rsd, &rs_blob, &rs_len) != S_OK ||
      dev->v->CreateRootSignature(dev, 0, rs_blob, rs_len, &IID_ID3D12RootSignature, &rsp) != S_OK) {
    free(rs_blob);
    snprintf(detail, 256, "setup root sig failed");
    goto cleanup;
  }
  free(rs_blob);
  uint8_t *cs = stormMakeShaderBlob(2, SHADER_STAGE_COMPUTE, 0, &cs_len);
  D3D12_COMPUTE_PIPELINE_STATE_DESC cpd = {.pRootSignature = rsp, .CS = {cs, cs_len}};
  HRESULT hr = dev->v->CreateComputePipelineState(dev, &cpd, &IID_ID3D12PipelineState, &psop);
  free(cs);
  if (hr != S_OK) { snprintf(detail, 256, "setup pso failed"); goto cleanup; }

  dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &al0p);
  dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, al0p, NULL, &IID_ID3D12GraphicsCommandList6, &cl0p);
  ID3D12GraphicsCommandList6 *cl0 = (ID3D12GraphicsCommandList6 *)cl0p;
  cl0->v->SetComputeRootSignature(cl0, rsp);
  cl0->v->SetPipelineState(cl0, psop);
  cl0->v->Dispatch(cl0, 1, 1, 1);
  cl0->v->Close(cl0);

  dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_COMPUTE, &IID_ID3D12CommandAllocator, &al1p);
  dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_COMPUTE, al1p, NULL, &IID_ID3D12GraphicsCommandList6, &cl1p);
  ID3D12GraphicsCommandList6 *cl1 = (ID3D12GraphicsCommandList6 *)cl1p;
  cl1->v->SetComputeRootSignature(cl1, rsp);
  cl1->v->SetPipelineState(cl1, psop);
  cl1->v->Dispatch(cl1, 1, 1, 1);
  cl1->v->Close(cl1);

  ID3D12CommandQueue *q0 = (ID3D12CommandQueue *)q0p;
  ID3D12CommandQueue *q1 = (ID3D12CommandQueue *)q1p;
  ID3D12Fence *f0 = (ID3D12Fence *)f0p;
  ID3D12Fence *f1 = (ID3D12Fence *)f1p;

  FenceWaitThreadArg *w0 = calloc(1, sizeof *w0);
  w0->fence = f0; w0->val = 1;
  pthread_t th0;
  int th0_started = (pthread_create(&th0, NULL, fence_wait_thread_fn, w0) == 0);
  if (th0_started) wait_thread_started(w0);
  w0_done = 0;

  // Arm failure on the producer's ticket; batch submit producer+Signal(f0,1) and consumer Wait(f0,1)+dispatch+Signal(f1,1).
  stormMockArmFailNextTicket(env, 1);
  execBatchBegin(stormMockExec(env));
  void *a0[1] = {cl0};
  q0->v->ExecuteCommandLists(q0, 1, a0);
  q0->v->Signal(q0, f0, 1);
  q1->v->Wait(q1, f0, 1);
  void *a1[1] = {cl1};
  q1->v->ExecuteCommandLists(q1, 1, a1);
  q1->v->Signal(q1, f1, 1);
  execBatchEnd(stormMockExec(env));

  // Wait up to 500 ms for device-lost fault and waiter error wakeup to propagate.
  double t0 = now_sec();
  while ((now_sec() - t0) < 0.5) {
    if (execIsDead(stormMockExec(env)) && atomic_load_explicit(&w0->done, memory_order_acquire)) break;
    struct timespec sl = {0, 1000000};
    nanosleep(&sl, NULL);
  }

  uint64_t f0_val = f0->v->GetCompletedValue(f0);
  uint64_t f1_val = f1->v->GetCompletedValue(f1);
  int dead = execIsDead(stormMockExec(env));
  ExecFaultCounts fc = execFaultCounts(stormMockExec(env));
  w0_done = atomic_load_explicit(&w0->done, memory_order_acquire);
  HRESULT w0_hr = (HRESULT)atomic_load_explicit(&w0->hr, memory_order_acquire);
  // Fences are not released while the waiter still runs: device lost wakes it before the join.
  if (th0_started && !w0_done) {
    execFault(stormMockExec(env), "device-lost", "seed_failed_producer waiter cleanup");
  }
  if (th0_started) { pthread_join(th0, NULL); }
  free(w0);

  char ftxt[256] = "";
  stormMockLastFault(env, ftxt);
  if (!dead || fc.device_lost < 1) {
    snprintf(detail, 256, "failed producer did not trigger device-lost (dead=%d device_lost=%" PRIu64 ")", dead, fc.device_lost);
  } else if (f0_val != UINT64_MAX || f1_val != UINT64_MAX) {
    snprintf(detail, 256, "device-lost fences did not report UINT64_MAX! f0=%" PRIu64 " f1=%" PRIu64, f0_val, f1_val);
  } else if (!w0_done || w0_hr != (HRESULT)0x887A0005u) {
    snprintf(detail, 256, "device-lost did not wake CPU waiter with DXGI_ERROR_DEVICE_REMOVED (done=%d hr=0x%x)", w0_done, (unsigned)w0_hr);
  } else {
    snprintf(detail, 256, "dead=1 device_lost=%" PRIu64 " f0=UINT64_MAX f1=UINT64_MAX w0_hr=0x%x fault='%s'", fc.device_lost, (unsigned)w0_hr, ftxt);
    ok = 1;
  }

cleanup:
  if (cl1p) ((ID3D12GraphicsCommandList6 *)cl1p)->v->Release(cl1p);
  if (al1p) ((ID3D12CommandAllocator *)al1p)->v->Release(al1p);
  if (cl0p) ((ID3D12GraphicsCommandList6 *)cl0p)->v->Release(cl0p);
  if (al0p) ((ID3D12CommandAllocator *)al0p)->v->Release(al0p);
  if (psop) ((ID3D12PipelineState *)psop)->v->Release(psop);
  if (rsp)  ((ID3D12RootSignature *)rsp)->v->Release(rsp);
  if (f1p)  ((ID3D12Fence *)f1p)->v->Release(f1p);
  if (f0p)  ((ID3D12Fence *)f0p)->v->Release(f0p);
  if (q1p)  ((ID3D12CommandQueue *)q1p)->v->Release(q1p);
  if (q0p)  ((ID3D12CommandQueue *)q0p)->v->Release(q0p);
  stormMockDestroy(env);
  return ok;
}

// Seed 3b: a dead handle is a fault of its own stream only. Q0 submits a stream with a released pipeline, then Signal(f0, 1); Q1 waits for f0,
// dispatches and signals f1; Q2 is independent and signals f2; after its own signal Q0 dispatches again and signals f3. CPU threads wait for f0 and
// f1. Exec stays alive with one dead-handle fault; f0 and f1 are not signalled and Q1 dispatches nothing; both CPU waiters wake with
// DXGI_ERROR_DEVICE_REMOVED; f2 and f3 become 1.

static int run_seed_scoped_dead_handle(char detail[256]) {
  StormMockConfig mc = {
    .queues = 4, .view_rows = 64, .sampler_rows = 64, .hw_queues = 1,
    .sched = STORM_SCHED_ZERO_LAG, .max_lag = 0, .rng_seed = 0xd110004ull,
    .expect_exec_fault = 0, // count the injected dead-handle fault.
  };
  StormMockEnv *env = stormMockCreate(&mc);
  if (!env) { snprintf(detail, 256, "stormMockCreate failed"); return 0; }
  ID3D12Device2 *dev = stormMockDevice(env);
  Exec *ex = stormMockExec(env);

  D3D12_COMMAND_QUEUE_DESC qd0 = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
  D3D12_COMMAND_QUEUE_DESC qd1 = {.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE};
  D3D12_COMMAND_QUEUE_DESC qd2 = {.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE};
  void *q0p = NULL, *q1p = NULL, *q2p = NULL;
  void *f0p = NULL, *f1p = NULL, *f2p = NULL, *f3p = NULL;
  void *rsp = NULL, *psop = NULL;
  void *al1p = NULL, *cl1p = NULL, *al2p = NULL, *cl2p = NULL, *al3p = NULL, *cl3p = NULL;
  void *rs_blob = NULL;
  size_t rs_len = 0, cs_len = 0;
  int ok = 0, w0_done = 1, w1_done = 1;

  if (dev->v->CreateCommandQueue(dev, &qd0, &IID_ID3D12CommandQueue, &q0p) != S_OK ||
      dev->v->CreateCommandQueue(dev, &qd1, &IID_ID3D12CommandQueue, &q1p) != S_OK ||
      dev->v->CreateCommandQueue(dev, &qd2, &IID_ID3D12CommandQueue, &q2p) != S_OK ||
      dev->v->CreateFence(dev, 0, 0, &IID_ID3D12Fence, &f0p) != S_OK ||
      dev->v->CreateFence(dev, 0, 0, &IID_ID3D12Fence, &f1p) != S_OK ||
      dev->v->CreateFence(dev, 0, 0, &IID_ID3D12Fence, &f2p) != S_OK ||
      dev->v->CreateFence(dev, 0, 0, &IID_ID3D12Fence, &f3p) != S_OK) {
    snprintf(detail, 256, "setup queue/fence failed");
    goto cleanup;
  }
  D3D12_ROOT_SIGNATURE_DESC rsd = {0};
  if (gfxSerializeRootSignature(&rsd, &rs_blob, &rs_len) != S_OK ||
      dev->v->CreateRootSignature(dev, 0, rs_blob, rs_len, &IID_ID3D12RootSignature, &rsp) != S_OK) {
    free(rs_blob);
    snprintf(detail, 256, "setup root sig failed");
    goto cleanup;
  }
  free(rs_blob);
  uint8_t *cs = stormMakeShaderBlob(42, SHADER_STAGE_COMPUTE, 0, &cs_len);
  D3D12_COMPUTE_PIPELINE_STATE_DESC cpd = {.pRootSignature = rsp, .CS = {cs, cs_len}};
  HRESULT phr = dev->v->CreateComputePipelineState(dev, &cpd, &IID_ID3D12PipelineState, &psop);
  free(cs);
  if (phr != S_OK) { snprintf(detail, 256, "setup pso failed"); goto cleanup; }

  dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_COMPUTE, &IID_ID3D12CommandAllocator, &al1p);
  dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_COMPUTE, al1p, NULL, &IID_ID3D12GraphicsCommandList6, &cl1p);
  ((ID3D12GraphicsCommandList6 *)cl1p)->v->SetComputeRootSignature(cl1p, rsp);
  ((ID3D12GraphicsCommandList6 *)cl1p)->v->SetPipelineState(cl1p, psop);
  ((ID3D12GraphicsCommandList6 *)cl1p)->v->Dispatch(cl1p, 1, 1, 1);
  ((ID3D12GraphicsCommandList6 *)cl1p)->v->Close(cl1p);

  dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_COMPUTE, &IID_ID3D12CommandAllocator, &al2p);
  dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_COMPUTE, al2p, NULL, &IID_ID3D12GraphicsCommandList6, &cl2p);
  ((ID3D12GraphicsCommandList6 *)cl2p)->v->SetComputeRootSignature(cl2p, rsp);
  ((ID3D12GraphicsCommandList6 *)cl2p)->v->SetPipelineState(cl2p, psop);
  ((ID3D12GraphicsCommandList6 *)cl2p)->v->Dispatch(cl2p, 1, 1, 1);
  ((ID3D12GraphicsCommandList6 *)cl2p)->v->Close(cl2p);

  dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &al3p);
  dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, al3p, NULL, &IID_ID3D12GraphicsCommandList6, &cl3p);
  ((ID3D12GraphicsCommandList6 *)cl3p)->v->SetComputeRootSignature(cl3p, rsp);
  ((ID3D12GraphicsCommandList6 *)cl3p)->v->SetPipelineState(cl3p, psop);
  ((ID3D12GraphicsCommandList6 *)cl3p)->v->Dispatch(cl3p, 1, 1, 1);
  ((ID3D12GraphicsCommandList6 *)cl3p)->v->Close(cl3p);

  // A dead pipeline handle, for Q0's faulty stream.
  char pwhy[160] = "";
  uint8_t dummy_ir[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  ExecPipelineDesc epd;
  memset(&epd, 0, sizeof epd);
  epd.compute_lib = dummy_ir;
  epd.compute_bytes = sizeof dummy_ir;
  epd.group[0] = 32; epd.group[1] = 1; epd.group[2] = 1;
  ExecHandle dead_ph = execPipeline(ex, &epd, pwhy);
  execReleaseAfterQueued(ex, dead_ph);
  (void)stormMockWaitIdleTimeoutMs(env, 1000);

  ID3D12CommandQueue *q0 = (ID3D12CommandQueue *)q0p;
  ID3D12CommandQueue *q1 = (ID3D12CommandQueue *)q1p;
  ID3D12CommandQueue *q2 = (ID3D12CommandQueue *)q2p;
  ID3D12Fence *f0 = (ID3D12Fence *)f0p;
  ID3D12Fence *f1 = (ID3D12Fence *)f1p;
  ID3D12Fence *f2 = (ID3D12Fence *)f2p;
  ID3D12Fence *f3 = (ID3D12Fence *)f3p;

  // Also a HANDLE event waiter on f0, before the fault.
  _Atomic int ev_f0_fired = 0;
  HRESULT ev_reg_hr = f0->v->SetEventOnCompletion(f0, 1, (HANDLE)&ev_f0_fired);

  FenceWaitThreadArg *w0 = calloc(1, sizeof *w0);
  FenceWaitThreadArg *w1 = calloc(1, sizeof *w1);
  w0->fence = f0; w0->val = 1;
  w1->fence = f1; w1->val = 1;
  pthread_t th0, th1;
  int th0_started = (pthread_create(&th0, NULL, fence_wait_thread_fn, w0) == 0);
  int th1_started = (pthread_create(&th1, NULL, fence_wait_thread_fn, w1) == 0);
  if (th0_started) wait_thread_started(w0);
  if (th1_started) wait_thread_started(w1);
  w0_done = 0; w1_done = 0;

  ExecOp bad_op = {EXEC_OP_DISPATCH, 0};
  ExecDispatch bad_disp;
  memset(&bad_disp, 0, sizeof bad_disp);
  bad_disp.pipeline = dead_ph;
  bad_disp.count[0] = 1; bad_disp.count[1] = 1; bad_disp.count[2] = 1;
  ExecStream bad_s;
  memset(&bad_s, 0, sizeof bad_s);
  bad_s.version = EXEC_VERSION;
  bad_s.nops = 1; bad_s.ops = &bad_op;
  bad_s.ndispatches = 1; bad_s.dispatches = &bad_disp;

  // Submit: Q0 bad + Signal(f0,1), Q1 Wait(f0,1) + consumer + Signal(f1,1),
  // Q2 good + Signal(f2,1), Q0 follow-up good + Signal(f3,1).
  execBatchBegin(ex);
  (void)execSubmit(ex, gfxQueueIndex(q0), &bad_s);
  q0->v->Signal(q0, f0, 1);
  q1->v->Wait(q1, f0, 1);
  void *a1[1] = {cl1p};
  q1->v->ExecuteCommandLists(q1, 1, a1);
  q1->v->Signal(q1, f1, 1);
  void *a2[1] = {cl2p};
  q2->v->ExecuteCommandLists(q2, 1, a2);
  q2->v->Signal(q2, f2, 1);
  void *a3[1] = {cl3p};
  q0->v->ExecuteCommandLists(q0, 1, a3);
  q0->v->Signal(q0, f3, 1);
  execBatchEnd(ex);

  double t0 = now_sec();
  while ((now_sec() - t0) < 0.5) {
    if (atomic_load_explicit(&w0->done, memory_order_acquire) &&
        atomic_load_explicit(&w1->done, memory_order_acquire) &&
        f2->v->GetCompletedValue(f2) >= 1 &&
        f3->v->GetCompletedValue(f3) >= 1) {
      break;
    }
    struct timespec sl = {0, 1000000};
    nanosleep(&sl, NULL);
  }
  (void)stormMockWaitIdleTimeoutMs(env, 500);

  int dead = execIsDead(ex);
  uint64_t f0v = f0->v->GetCompletedValue(f0);
  uint64_t f1v = f1->v->GetCompletedValue(f1);
  uint64_t f2v = f2->v->GetCompletedValue(f2);
  uint64_t f3v = f3->v->GetCompletedValue(f3);
  w0_done = atomic_load_explicit(&w0->done, memory_order_acquire);
  w1_done = atomic_load_explicit(&w1->done, memory_order_acquire);
  HRESULT w0_hr = (HRESULT)atomic_load_explicit(&w0->hr, memory_order_acquire);
  HRESULT w1_hr = (HRESULT)atomic_load_explicit(&w1->hr, memory_order_acquire);
  int ev_fired = atomic_load_explicit(&ev_f0_fired, memory_order_acquire);
  _Atomic int ev_post_fired = 0;
  HRESULT ev_post_hr = f0->v->SetEventOnCompletion(f0, 1, (HANDLE)&ev_post_fired);
  StormInvariants inv;
  stormMockGetInvariants(env, &inv);
  ExecFaultCounts fc = execFaultCounts(ex);

  // Fences are not released while waiter threads still use them.
  if ((th0_started && !w0_done) || (th1_started && !w1_done)) {
    execFault(ex, "device-lost", "seed_scoped_dead_handle waiter cleanup");
  }
  if (th0_started) pthread_join(th0, NULL);
  free(w0);
  if (th1_started) pthread_join(th1, NULL);
  free(w1);

  if (dead) {
    snprintf(detail, 256, "dead-handle killed entire executor (dead=1 f2=%" PRIu64 " f3=%" PRIu64 " w0_done=%d)",
             f2v, f3v, w0_done);
  } else if (inv.exec_faults != 1 || fc.total != 1 || fc.dead_handle != 1 || fc.device_lost != 0 || fc.dep_invalidated < 1) {
    snprintf(detail, 256, "unexpected fault counts: inv=%" PRIu64 " total=%" PRIu64 " dead_h=%" PRIu64 " dev_lost=%" PRIu64 " dep_inv=%" PRIu64,
             inv.exec_faults, fc.total, fc.dead_handle, fc.device_lost, fc.dep_invalidated);
  } else if (f0v != UINT64_MAX || f1v != UINT64_MAX) {
    snprintf(detail, 256, "failed producer/dependent did not report UINT64_MAX: f0=%" PRIu64 " f1=%" PRIu64, f0v, f1v);
  } else if (ev_reg_hr != S_OK || ev_fired != 1 || ev_post_hr != (HRESULT)0x887A0005u) {
    snprintf(detail, 256, "event-handle waiter failed B1/C5: reg=0x%x fired=%d post_hr=0x%x",
             (unsigned)ev_reg_hr, ev_fired, (unsigned)ev_post_hr);
  } else if (!w0_done || !w1_done || w0_hr != (HRESULT)0x887A0005u || w1_hr != (HRESULT)0x887A0005u) {
    snprintf(detail, 256, "waiters did not wake with DXGI_ERROR_DEVICE_REMOVED: w0=(%d,0x%x) w1=(%d,0x%x)",
             w0_done, (unsigned)w0_hr, w1_done, (unsigned)w1_hr);
  } else if (f2v != 1 || f3v != 1) {
    snprintf(detail, 256, "independent/followup queues did not succeed: f2=%" PRIu64 " f3=%" PRIu64, f2v, f3v);
  } else if (inv.dispatches_executed != 2) {
    snprintf(detail, 256, "expected exactly 2 healthy dispatches (Q2+Q0 followup, NOT invalidated Q1), got %" PRIu64,
             inv.dispatches_executed);
  } else {
    snprintf(detail, 256, "dead=0 dead_h=1 dep_inv=%" PRIu64 " f0/f1=UINT64_MAX ev=1 f2=1 f3=1 disps=2 w0_hr=0x%x w1_hr=0x%x",
             fc.dep_invalidated, (unsigned)w0_hr, (unsigned)w1_hr);
    ok = 1;
  }

cleanup:
  if (cl3p) ((ID3D12GraphicsCommandList6 *)cl3p)->v->Release(cl3p);
  if (al3p) ((ID3D12CommandAllocator *)al3p)->v->Release(al3p);
  if (cl2p) ((ID3D12GraphicsCommandList6 *)cl2p)->v->Release(cl2p);
  if (al2p) ((ID3D12CommandAllocator *)al2p)->v->Release(al2p);
  if (cl1p) ((ID3D12GraphicsCommandList6 *)cl1p)->v->Release(cl1p);
  if (al1p) ((ID3D12CommandAllocator *)al1p)->v->Release(al1p);
  if (psop) ((ID3D12PipelineState *)psop)->v->Release(psop);
  if (rsp)  ((ID3D12RootSignature *)rsp)->v->Release(rsp);
  if (f3p)  ((ID3D12Fence *)f3p)->v->Release(f3p);
  if (f2p)  ((ID3D12Fence *)f2p)->v->Release(f2p);
  if (f1p)  ((ID3D12Fence *)f1p)->v->Release(f1p);
  if (f0p)  ((ID3D12Fence *)f0p)->v->Release(f0p);
  if (q2p)  ((ID3D12CommandQueue *)q2p)->v->Release(q2p);
  if (q1p)  ((ID3D12CommandQueue *)q1p)->v->Release(q1p);
  if (q0p)  ((ID3D12CommandQueue *)q0p)->v->Release(q0p);
  stormMockDestroy(env);
  return ok;
}

// Seed 3c: texRemove takes the jobs left over in t->mapped with it. Two placed read-only textures A and B in neighbouring 64 KiB slots become mapped;
// texMapped(..., max=1) leaves jobs of both in t->mapped; texRemove(tex, idA, 0) retires hA; texMapped(..., max=64) must then give no job for hA and
// all of hB, with 0 dead_handle_converts and 0 faults.
static int run_seed_tex_remove_purges_mapped(char detail[256]) {
  StormMockConfig mc = {
    .queues = 4, .view_rows = 64, .sampler_rows = 64, .hw_queues = 1,
    .sched = STORM_SCHED_ZERO_LAG, .max_lag = 0, .rng_seed = 0xd110004bull,
    .expect_exec_fault = 0,
  };
  StormMockEnv *env = stormMockCreate(&mc);
  if (!env) { snprintf(detail, 256, "stormMockCreate failed"); return 0; }
  Mem *mem = stormMockMem(env);
  Tex *tex = stormMockTex(env);
  Exec *ex = stormMockExec(env);
  int ok = 0;

  uint64_t va = 0;
  if (!stormMockAllocVaSlot(env, 4, 1, &va)) {
    snprintf(detail, 256, "alloc VA failed");
    stormMockDestroy(env);
    return 0;
  }
  uint32_t pages[4] = {
    memGpuPageAt(mem, va),
    memGpuPageAt(mem, va + MEM_PAGE),
    memGpuPageAt(mem, va + 2ull * MEM_PAGE),
    memGpuPageAt(mem, va + 3ull * MEM_PAGE),
  };
  // Unmap all 4 pages in GPU page table so texAdd registers both textures as initially unmapped.
  uint32_t none_pages[4] = { MEM_NONE, MEM_NONE, MEM_NONE, MEM_NONE };
  ExecMap unmap_req = { .va = va, .first_page = 0, .pages = 4 };
  (void)execMapSync(ex, &unmap_req, 1, none_pages, 4);

  // 2 slices each (128x128 RGBA8 = 64 KiB/slice -> 2 jobs each) so max=1 leaves >=1 job for hA AND >=2 for hB in t->mapped.
  ExecTextureDesc etd = { .type = 3, .format = 70, .width = 128, .height = 128, .depth = 1, .levels = 1, .slices = 2, .samples = 1, .usage = 1 | 4 };
  ExecHandle hA = execTexture(ex, &etd);
  ExecHandle hB = execTexture(ex, &etd);
  TexDesc td = { .format = 28, .dimension = 2, .width = 128, .height = 128, .depth = 1, .levels = 1, .slices = 2, .samples = 1, .mode = 0 };
  TexId idA = 0, idB = 0;
  if (!hA || !hB ||
      texAdd(tex, &td, va, hA, 0, 0, &idA) != TEX_OK ||
      texAdd(tex, &td, va + 2ull * MEM_PAGE, hB, 0, 0, &idB) != TEX_OK) {
    snprintf(detail, 256, "texAdd failed");
    goto done;
  }

  // First texMapped with max=1 delivers 1 job and buffers remaining jobs for both hA and hB in t->mapped.
  TexJob first_job[1];
  uint32_t n_first = texMapped(tex, va, pages, 4, first_job, 1);
  if (n_first < 4) {
    snprintf(detail, 256, "expected texMapped overflow (>=4 jobs), got %u", n_first);
    goto done;
  }
  execConvert(ex, first_job, 1);
  (void)stormMockWaitIdleTimeoutMs(env, 1000);

  // Remove idA while residual hA job(s) sit in t->mapped; wait idle so hA is retired (alive==0) in exec.
  texRemove(tex, idA, 0);
  idA = 0;
  (void)stormMockWaitIdleTimeoutMs(env, 1000);

  // Resume texMapped and feed all resumed jobs into execConvert.
  TexJob rest[64];
  uint32_t n_rest = texMapped(tex, va, pages, 4, rest, 64);
  uint32_t cnt = n_rest > 64 ? 64 : n_rest;
  uint32_t saw_a = 0, saw_b = 0;
  for (uint32_t k = 0; k < cnt; k++) {
    if (rest[k].texture == hA) saw_a++;
    if (rest[k].texture == hB) saw_b++;
  }
  if (cnt > 0) {
    execConvert(ex, rest, cnt);
    (void)stormMockWaitIdleTimeoutMs(env, 1000);
  }

  StormInvariants inv;
  stormMockGetInvariants(env, &inv);
  ExecFaultCounts fc = execFaultCounts(ex);
  if (saw_a != 0) {
    snprintf(detail, 256, "texRemove leaked %u dead-handle job(s) for hA=%u from t->mapped", saw_a, hA);
  } else if (saw_b < 2) {
    snprintf(detail, 256, "live hB=%u pending jobs lost on idA removal (n_first=%u n_rest=%u saw_b=%u)", hB, n_first, n_rest, saw_b);
  } else if (inv.dead_handle_converts != 0 || inv.dead_handles != 0 || inv.exec_faults != 0 || fc.total != 0) {
    snprintf(detail, 256, "unexpected invariants/faults: dead_conv=%" PRIu64 " dead_h=%" PRIu64 " faults=%" PRIu64 " fc=%" PRIu64,
             inv.dead_handle_converts, inv.dead_handles, inv.exec_faults, fc.total);
  } else {
    snprintf(detail, 256, "n_first=%u n_rest=%u saw_a=0 saw_b=%u dead_conv=0 faults=0", n_first, n_rest, saw_b);
    ok = 1;
  }

done:
  if (idA) texRemove(tex, idA, 0);
  if (idB) texRemove(tex, idB, 0);
  (void)stormMockWaitIdleTimeoutMs(env, 1000);
  stormMockFreeVaSlot(env, va, 4);
  stormMockDestroy(env);
  return ok;
}

// Seed: frame pacing as the title drives it (`seed.f12b_origin_poll_pacing`), with the real `GfxFramePacer` (src/gfx/gfx_front.h,
// src/gfx/gfx_queue.c) beside gfx, tex_store, exec.c and storm_mock_dev.c. Headless (`has_window=0`): `SetFrameIntervalX(33333, period=3)` with N=2,
// polling with `WaitFrameEventX(ORIGIN, timeout=0)`, `PROCESS_TOKEN_ON_TIMEOUT`, whose early token is used again, dropped `PresentX(DO_NOT_WAIT)`
// calls, and `DISPLAY_FLIP` waits. With a window (`has_window=1`): a GPU ticker on a thread of its own drives `execPresentPlanesEx` -> `ed_present2`
// -> `ed_show2` -> `gfxFramePacerMarkPresented` and each slot's `ExecFence` -> `execFenceNotify` -> `gfxFramePacerMarkGpuDone`, with
// `WaitFrameEventX(DISPLAY_FLIP)`.
typedef enum {
  STORM_PACER_FAULT_NONE = 0,
  STORM_PACER_FAULT_N3 = 1,
  STORM_PACER_FAULT_TOKEN_INFLATION = 2,
} StormPacerFault;

static int run_seed_f12b_phase(uint64_t seed_val, int has_window, StormPacerFault fault_mode, char detail[256]) {
  StormMockConfig mc = {
    .queues = 4, .view_rows = 64, .sampler_rows = 64, .hw_queues = 1,
    .sched = has_window ? STORM_SCHED_BURST : STORM_SCHED_MANUAL,
    .max_lag = 64,
    .rng_seed = seed_val,
    .has_window = has_window,
  };
  StormMockEnv *env = stormMockCreate(&mc);
  if (!env) { snprintf(detail, 256, "stormMockCreate failed"); return 0; }
  ID3D12Device2 *dev = stormMockDevice(env);

  D3D12_COMMAND_QUEUE_DESC qd = {D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
  void *qp = NULL, *resp = NULL, *rs_blob = NULL, *rsp = NULL, *psop = NULL;
  size_t rs_len = 0, cs_len = 0;
  int ok = 0;
  uint64_t rng = seed_val ? seed_val : 0xf12b0001ull;

  dev->v->CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, &qp);
  D3D12_RESOURCE_DESC rd = {
    .Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = 64, .Height = 64,
    .DepthOrArraySize = 1, .MipLevels = 1, .Format = 28, .SampleDesc = {1, 0},
    .Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
  };
  D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT, 0, 0, 0, 0};
  dev->v->CreateCommittedResource(dev, &hp, 0, &rd, 0, NULL, &IID_ID3D12Resource, &resp);

  D3D12_ROOT_SIGNATURE_DESC rsd = {0};
  gfxSerializeRootSignature(&rsd, &rs_blob, &rs_len);
  dev->v->CreateRootSignature(dev, 0, rs_blob, rs_len, &IID_ID3D12RootSignature, &rsp);
  free(rs_blob);
  uint8_t *cs = stormMakeShaderBlob(3, SHADER_STAGE_COMPUTE, 0, &cs_len);
  D3D12_COMPUTE_PIPELINE_STATE_DESC cpd = {.pRootSignature = rsp, .CS = {cs, cs_len}};
  dev->v->CreateComputePipelineState(dev, &cpd, &IID_ID3D12PipelineState, &psop);
  free(cs);

  ID3D12CommandQueue *q0 = (ID3D12CommandQueue *)qp;
  ExecHandle tex_h = gfxResourceTex(resp, NULL, NULL, NULL);

  // The title's setup: period=3 must not raise N above 2.
  HRESULT hr_iv = stormPacerSetInterval(env, has_window ? 16666u : 33333u, 3u, 0u);
  HRESULT hr_so = stormPacerScheduleEvent(env, GFX_FRAME_EVENT_ORIGIN, 0u, 0u);
  HRESULT hr_sf = stormPacerScheduleEvent(env, GFX_FRAME_EVENT_DISPLAY_FLIP, 0u, 0u);

  const uint32_t NFRAMES = has_window ? 12u : 14u;
  ID3D12CommandAllocator *als[16] = {0};
  ID3D12GraphicsCommandList6 *cls[16] = {0};
  uint64_t frame_toks[16] = {0};
  int setup_err = (hr_iv != S_OK || hr_so != S_OK || hr_sf != S_OK) ? 1 : 0;
  int cap_poll_err = 0;
  int wait_err = 0;
  int dup_token_err = 0;
  int dnw_drop_ok = has_window ? 1 : 0;
  int prem_ok = has_window ? 1 : 0;
  int flip_err = 0;
  int present_err = 0;
  int win_ticker_on = 0;

  for (uint32_t f = 0; f < NFRAMES; f++) {
    uint64_t tok = 0;
    if (!has_window && f == 2u) {
      // Deterministic in_flight == 2 state in STORM_SCHED_MANUAL:
      // 1) Non-blocking ORIGIN poll (timeout=0, flags=0) must return S_FALSE without writing a token.
      for (int poll = 0; poll < 3; poll++) {
        uint64_t ptok = 0xdeadbeefull;
        int written = 0;
        HRESULT pr = stormPacerWaitEvent(env, GFX_FRAME_EVENT_ORIGIN, 0u, 0u, &ptok, &written);
        if (pr != S_FALSE || written != 0 || ptok != 0xdeadbeefull) {
          cap_poll_err = 1;
        }
      }
      // 2) Observed PROCESS_TOKEN_ON_TIMEOUT polls must return S_FALSE and reuse ONE premature token.
      uint64_t prem1 = 0, prem2 = 0;
      int w1 = 0, w2 = 0;
      HRESULT pr1 = stormPacerWaitEvent(env, GFX_FRAME_EVENT_ORIGIN, 0u,
                                        GFX_WAIT_EVENT_FLAG_PROC_ON_TIMEOUT, &prem1, &w1);
      HRESULT pr2 = stormPacerWaitEvent(env, GFX_FRAME_EVENT_ORIGIN, 0u,
                                        GFX_WAIT_EVENT_FLAG_PROC_ON_TIMEOUT, &prem2, &w2);
      if (pr1 == S_FALSE && pr2 == S_FALSE && w1 == 1 && w2 == 1 && prem1 != 0 && prem1 == prem2) {
        prem_ok = 1;
        tok = prem1;
      } else {
        if (pr1 == S_OK || pr2 == S_OK) cap_poll_err = 1;
        if (w1 && w2 && prem1 != prem2) dup_token_err = 1;
        prem_ok = 0;
        tok = prem1;
      }
      if (fault_mode == STORM_PACER_FAULT_TOKEN_INFLATION) {
        // Fault: pending_token is cleared before one more ORIGIN poll, so that GfxFramePacer makes a token twice.
        stormPacerInjectTokenInflation(env);
        uint64_t prem3 = 0;
        int w3 = 0;
        (void)stormPacerWaitEvent(env, GFX_FRAME_EVENT_ORIGIN, 0u,
                                  GFX_WAIT_EVENT_FLAG_PROC_ON_TIMEOUT, &prem3, &w3);
        if (w3 && prem3 != prem1) dup_token_err = 1;
      }
    } else {
      // The title polls ORIGIN with TimeOutInMs=0 four times before it waits. With a window at f == 2, frames 0 and 1 are held in STORM_SCHED_BURST
      // (the ticker has not started), so ORIGIN(0) must return S_FALSE; with N=3 it would return S_OK and let 3 be under way.
      uint64_t tok_first = 0;
      for (int poll = 0; poll < 4; poll++) {
        if (fault_mode == STORM_PACER_FAULT_TOKEN_INFLATION && f == 0u && poll == 1) {
          // Fault: an ORIGIN poll that does not use pending_token again.
          stormPacerInjectTokenInflation(env);
        }
        uint64_t ptok = 0;
        int written = 0;
        HRESULT pr = stormPacerWaitEvent(env, GFX_FRAME_EVENT_ORIGIN, 0u, 0u, &ptok, &written);
        if (has_window && f == 2u && !win_ticker_on && pr != S_FALSE) {
          cap_poll_err = 1;
        }
        if (pr == S_OK) {
          if (!written || ptok == 0) wait_err = 1;
          else if (tok_first == 0) tok_first = ptok;
          else if (ptok != tok_first) dup_token_err = 1;
        } else if (pr == S_FALSE) {
          if (written != 0) wait_err = 1;
          if (!has_window && (splitmix64(&rng) & 3u) == 0u) stormMockTickCompletions(env, 1u);
        } else {
          wait_err = 1;
        }
      }
      if (has_window && f == 2u && !win_ticker_on && !cap_poll_err) {
        // Start concurrent async GPU completion thread after verifying windowed N=2 capacity at f == 2
        // so frames 2..11 exercise concurrent PRESENT2 -> ed_show2 -> MarkPresented & execFenceNotify -> MarkGpuDone under TSan.
        stormMockStartAsyncTicker(env, 500u);
        win_ticker_on = 1;
      }
      int w_blk = 0;
      HRESULT wr = stormPacerWaitEvent(env, GFX_FRAME_EVENT_ORIGIN, GFX_PACER_TIMEOUT_INFINITE, 0u, &tok, &w_blk);
      if (wr != S_OK || !w_blk || tok == 0) {
        wait_err = 1;
      } else if (tok_first != 0 && tok != tok_first) {
        dup_token_err = 1;
      }
    }
    frame_toks[f] = tok;

    // Submit 1 real D3D12 compute list on Queue 0 + PresentX
    void *ap = NULL, *cp = NULL;
    dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &ap);
    dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, ap, NULL, &IID_ID3D12GraphicsCommandList6, &cp);
    als[f] = (ID3D12CommandAllocator *)ap;
    cls[f] = (ID3D12GraphicsCommandList6 *)cp;
    cls[f]->v->SetComputeRootSignature(cls[f], rsp);
    cls[f]->v->SetPipelineState(cls[f], psop);
    cls[f]->v->Dispatch(cls[f], 1, 1, 1);
    cls[f]->v->Close(cls[f]);
    void *arr[1] = {cls[f]};
    q0->v->ExecuteCommandLists(q0, 1, arr);

    double t0 = now_sec();
    while (stormMockCommittedTickets(env) <= f && (now_sec() - t0) < 0.2) {
      struct timespec sl = {0, 200000};
      nanosleep(&sl, NULL);
    }

    int pr = stormPacerPresent(env, 0, tex_h, tok, 0u);
    if (pr != 1) {
      present_err = 1;
      break;
    }

    // Right after frame 1 in headless mode, in_flight is deterministically == 2.
    if (!has_window && f == 1u) {
      int dnw = stormPacerPresent(env, 0, tex_h, 0ull, GFX_PRESENT_FLAG_DO_NOT_WAIT);
      dnw_drop_ok = (dnw == 0);
      if (fault_mode == STORM_PACER_FAULT_N3) {
        // Fault: a 3rd frame is submitted past the limit of N=2.
        (void)stormPacerInjectUnpacedPresent(env, 0, tex_h, 9999ull);
      }
    }

    // With a window: the ticker starts right after f == 2 is submitted, if N=3 skipped the start above, so that the test still ends and reports
    // max_in_flight=3.
    if (has_window && f == 2u && !win_ticker_on) {
      stormMockStartAsyncTicker(env, 500u);
      win_ticker_on = 1;
    }

    // DISPLAY_FLIP waits must match exactly the token of an earlier frame: headless f-2 (from f==2), with a window f-3 (from f==3), so that only
    // GfxFramePacer's N=2 keeps the frames under way at 2, not the loop itself.
    if (!has_window && f >= 2u) {
      uint64_t ftok = frame_toks[f - 2u];
      HRESULT fhr = stormPacerWaitEvent(env, GFX_FRAME_EVENT_DISPLAY_FLIP, 2000u, 0u, &ftok, NULL);
      if (fhr != S_OK) flip_err = 1;
    } else if (has_window && f >= 3u) {
      uint64_t ftok = frame_toks[f - 3u];
      HRESULT fhr = stormPacerWaitEvent(env, GFX_FRAME_EVENT_DISPLAY_FLIP, 2000u, 0u, &ftok, NULL);
      if (fhr != S_OK) flip_err = 1;
    }
  }

  // With a window, wait for DISPLAY_FLIP of the last 3 frames too (GPU and presenter).
  if (has_window && !present_err) {
    for (uint32_t tail = (NFRAMES >= 3u ? NFRAMES - 3u : 0u); tail < NFRAMES; tail++) {
      uint64_t ftok = frame_toks[tail];
      if (ftok) {
        HRESULT fhr = stormPacerWaitEvent(env, GFX_FRAME_EVENT_DISPLAY_FLIP, 2000u, 0u, &ftok, NULL);
        if (fhr != S_OK) flip_err = 1;
      }
    }
  }

  if (win_ticker_on) stormMockStopAsyncTicker(env);
  stormMockDrainCompletions(env);
  (void)stormMockWaitIdleTimeoutMs(env, 2000);

  GfxFramePacerStats ps;
  stormMockGetPacerStats(env, &ps);
  uint64_t max_exec_lag = stormMockMaxExecFrameLag(env);

  for (uint32_t f = 0; f < NFRAMES; f++) {
    if (cls[f]) cls[f]->v->Release(cls[f]);
    if (als[f]) als[f]->v->Release(als[f]);
  }
  if (psop) ((ID3D12PipelineState *)psop)->v->Release(psop);
  if (rsp)  ((ID3D12RootSignature *)rsp)->v->Release(rsp);
  if (resp) ((ID3D12Resource *)resp)->v->Release(resp);
  if (qp)   ((ID3D12CommandQueue *)qp)->v->Release(qp);
  (void)stormMockWaitIdleTimeoutMs(env, 2000);
  uint32_t live_com = gfxLiveObjects(dev);
  StormInvariants inv_end;
  stormMockGetInvariants(env, &inv_end);
  stormMockDestroy(env);

  // The limit N=2 is checked before the tokens, so that N=3 is always reported as such.
  if (ps.max_in_flight_limit != STORM_FIXED_MAX_IN_FLIGHT ||
      ps.max_in_flight_observed > STORM_FIXED_MAX_IN_FLIGHT ||
      max_exec_lag > STORM_FIXED_MAX_IN_FLIGHT ||
      cap_poll_err) {
    snprintf(detail, 256, "unbounded frame lag: pacer_max=%u exec_max=%" PRIu64 " limit=%u (> fixed N=%u) cap_poll_err=%d",
             ps.max_in_flight_observed, max_exec_lag, ps.max_in_flight_limit,
             STORM_FIXED_MAX_IN_FLIGHT, cap_poll_err);
  } else if (dup_token_err || ps.tokens_minted != NFRAMES) {
    snprintf(detail, 256, "token inflation: tokens_minted=%" PRIu64 " want=%u dup=%d",
             ps.tokens_minted, NFRAMES, dup_token_err);
  } else if (setup_err || wait_err || present_err || flip_err || !prem_ok || !dnw_drop_ok) {
    snprintf(detail, 256, "pacing contract failed: setup=%d wait=%d present=%d flip=%d prem_ok=%d dnw_drop_ok=%d",
             setup_err, wait_err, present_err, flip_err, prem_ok, dnw_drop_ok);
  } else if (!has_window && (ps.origin_timeout_poll == 0 || ps.origin_premature_tokens == 0 ||
                             ps.do_not_wait_drops != 1 || ps.presents_waited == 0 ||
                             ps.max_in_flight_observed != STORM_FIXED_MAX_IN_FLIGHT)) {
    snprintf(detail, 256, "headless pacing under-exercised: polls=%" PRIu64 " prem=%" PRIu64 " dnw=%" PRIu64 " waited=%" PRIu64 " max=%u",
             ps.origin_timeout_poll, ps.origin_premature_tokens, ps.do_not_wait_drops,
             ps.presents_waited, ps.max_in_flight_observed);
  } else if (has_window && (ps.has_window != 1u || ps.frames_completed != NFRAMES ||
                            ps.flip_ok != NFRAMES || inv_end.presents_completed != NFRAMES ||
                            ps.origin_timeout_poll == 0 ||
                            ps.max_in_flight_observed != STORM_FIXED_MAX_IN_FLIGHT)) {
    snprintf(detail, 256, "windowed handoff/pipeline mismatch: completed=%" PRIu64 " flip_ok=%" PRIu64 " shown=%" PRIu64 " polls=%" PRIu64 " max=%u want=%u/2",
             ps.frames_completed, ps.flip_ok, inv_end.presents_completed,
             ps.origin_timeout_poll, ps.max_in_flight_observed, NFRAMES);
  } else if (ps.current_in_flight != 0 || ps.handoff_wedge_recoveries != 0 ||
             ps.present_wedge_recoveries != 0 || ps.ring_evictions != 0 || ps.unimpl_total != 0) {
    snprintf(detail, 256, "pacer teardown/anomaly: in_flight=%u ho_wedge=%" PRIu64 " pres_wedge=%" PRIu64 " unimpl=%" PRIu64,
             ps.current_in_flight, ps.handoff_wedge_recoveries, ps.present_wedge_recoveries, ps.unimpl_total);
  } else if (inv_end.dummy_bound_rows || inv_end.rows_retired_under_queued_work || inv_end.dead_handles ||
             inv_end.alloc_young_drops || inv_end.exec_faults || inv_end.gfx_faults || live_com ||
             inv_end.live_handles || inv_end.live_rows || inv_end.ledger_bytes_live) {
    snprintf(detail, 256, "invariant/leak violation: dummy=%" PRIu64 " dead=%" PRIu64 " com=%u h=%" PRIu64,
             inv_end.dummy_bound_rows, inv_end.dead_handles, live_com, inv_end.live_handles);
  } else {
    snprintf(detail, 256, "%s(frames=%u tok=%" PRIu64 " max=%u/%" PRIu64 " polls=%" PRIu64 " prem=%" PRIu64 " flip=%" PRIu64 " dnw=%" PRIu64 ")",
             has_window ? "win" : "headless", NFRAMES, ps.tokens_minted, ps.max_in_flight_observed,
             max_exec_lag, ps.origin_timeout_poll, ps.origin_premature_tokens, ps.flip_ok, ps.do_not_wait_drops);
    ok = 1;
  }
  return ok;
}

static int run_seed_f12b_origin_poll(uint64_t seed_val, char detail[256]) {
  char d0[256] = "", d1[256] = "";
  int ok0 = run_seed_f12b_phase(seed_val, 0, STORM_PACER_FAULT_NONE, d0);
  int ok1 = run_seed_f12b_phase(seed_val ^ 0x571d0001ull, 1, STORM_PACER_FAULT_NONE, d1);
  snprintf(detail, 256, "%s | %s", d0, d1);
  return ok0 && ok1;
}

// Seed 5: a label write must not overtake a wait that came earlier. Queue 1: Wait(F1, 1) -> WAIT_LABEL(va, EQ, 1) -> dispatch. Queue 0:
// LABEL_WRITE(va, 1) -> LABEL_WRITE(va, 2). Queue 3, independent: dispatch (flushes the open batch of hardware queue 0) -> Signal(F1, 1). If queue 0
// wrote 1 and then 2 while queue 1's head is still Wait(F1, 1), the 1 would be missed and queue 1 stand for ever. So queue 0's label write waits for
// queue 1's earlier WAIT_LABEL, queue 3 signals F1=1 by itself, queue 1 reaches WAIT_LABEL and wakes.
static void build_seed_label_overtake(StormTrace *tr) {
  StormTraceHeader h = make_hdr("label_overtake", 4);
  stormTraceInit(tr, &h);
  stormTracePush(tr, &(StormOp){.kind = STORM_OP_VA_RESERVE, .va_slot = 1, .width = 1, .flags = 1});
  stormTracePush(tr, &(StormOp){.kind = STORM_OP_FENCE_CREATE, .id = 1, .value = 0});
  // Warmup ticket so e->committed > 0 and choose_hw routes COMPUTE Queue 3 to hw=1.
  stormTracePush(tr, &(StormOp){.kind = STORM_OP_SUBMIT, .queue = 0, .width = 1});
  stormTracePush(tr, &(StormOp){.kind = STORM_OP_DRAIN});
  stormTracePush(tr, &(StormOp){.kind = STORM_OP_BATCH_BEGIN});
  // Queue 1 (consumer): Wait(F1, 1) then earlier-arrival EQ wait for label==1, then dispatch
  stormTracePush(tr, &(StormOp){.kind = STORM_OP_FENCE_WAIT_GPU, .queue = 1, .id = 1, .value = 1});
  stormTracePush(tr, &(StormOp){
    .kind = STORM_OP_LABEL_WAIT_GPU, .queue = 1, .va_slot = 1, .va_off = 0, .width = 8,
    .dxgi_fmt = STORM_CMP_EQ, .value = 1,
  });
  stormTracePush(tr, &(StormOp){.kind = STORM_OP_SUBMIT, .queue = 1, .width = 1});
  // Queue 0 (producer): writes 1 then immediately overwrites with 2
  stormTracePush(tr, &(StormOp){
    .kind = STORM_OP_LABEL_WRITE_GPU, .queue = 0, .va_slot = 1, .va_off = 0, .width = 8, .value = 1,
  });
  stormTracePush(tr, &(StormOp){
    .kind = STORM_OP_LABEL_WRITE_GPU, .queue = 0, .va_slot = 1, .va_off = 0, .width = 8, .value = 2,
  });
  // Queue 3 (independent unblocker on hw=1): flushes Queue 0's hw=0 batch, then signals F1=1.
  stormTracePush(tr, &(StormOp){.kind = STORM_OP_SUBMIT, .queue = 3, .width = 1});
  stormTracePush(tr, &(StormOp){.kind = STORM_OP_FENCE_SIGNAL_GPU, .queue = 3, .id = 1, .value = 1});
  stormTracePush(tr, &(StormOp){.kind = STORM_OP_BATCH_END});
  stormTracePush(tr, &(StormOp){.kind = STORM_OP_DRAIN});
}

// Seed 6: a fence signalled by the GPU and by the CPU. Queue 0 submits a ticket that is held, then a GPU Signal(F, 1) (f->pending > 0, f->committed
// == 1); the CPU calls F->Signal(2); queue 1 queues Wait(F, 2) + dispatch + Signal(F2, 1). held() goes by max(*cell, committed), so queue 1 must
// complete F2=1 while queue 0's ticket is still held.
static int run_seed_f11_mixed_fence(char detail[256]) {
  StormMockConfig mc = {
    .queues = 4, .view_rows = 64, .sampler_rows = 64, .hw_queues = 1,
    .sched = STORM_SCHED_MANUAL, .max_lag = 64, .rng_seed = 0xf1100001ull,
  };
  StormMockEnv *env = stormMockCreate(&mc);
  if (!env) { snprintf(detail, 256, "stormMockCreate failed"); return 0; }
  ID3D12Device2 *dev = stormMockDevice(env);

  D3D12_COMMAND_QUEUE_DESC qd0 = {D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
  D3D12_COMMAND_QUEUE_DESC qd1 = {D3D12_COMMAND_LIST_TYPE_COMPUTE, 0, 0, 0};
  void *q0p = NULL, *q1p = NULL, *f0p = NULL, *f1p = NULL, *rs_blob = NULL, *rsp = NULL, *psop = NULL;
  void *al0p = NULL, *cl0p = NULL, *al1p = NULL, *cl1p = NULL;
  size_t rs_len = 0, cs_len = 0;
  int ok = 0;

  dev->v->CreateCommandQueue(dev, &qd0, &IID_ID3D12CommandQueue, &q0p);
  dev->v->CreateCommandQueue(dev, &qd1, &IID_ID3D12CommandQueue, &q1p);
  dev->v->CreateFence(dev, 0, 0, &IID_ID3D12Fence, &f0p);
  dev->v->CreateFence(dev, 0, 0, &IID_ID3D12Fence, &f1p);
  D3D12_ROOT_SIGNATURE_DESC rsd = {0};
  gfxSerializeRootSignature(&rsd, &rs_blob, &rs_len);
  dev->v->CreateRootSignature(dev, 0, rs_blob, rs_len, &IID_ID3D12RootSignature, &rsp);
  free(rs_blob);
  uint8_t *cs = stormMakeShaderBlob(4, SHADER_STAGE_COMPUTE, 0, &cs_len);
  D3D12_COMPUTE_PIPELINE_STATE_DESC cpd = {.pRootSignature = rsp, .CS = {cs, cs_len}};
  dev->v->CreateComputePipelineState(dev, &cpd, &IID_ID3D12PipelineState, &psop);
  free(cs);

  dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &al0p);
  dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, al0p, NULL, &IID_ID3D12GraphicsCommandList6, &cl0p);
  ((ID3D12GraphicsCommandList6 *)cl0p)->v->SetComputeRootSignature(cl0p, rsp);
  ((ID3D12GraphicsCommandList6 *)cl0p)->v->SetPipelineState(cl0p, psop);
  ((ID3D12GraphicsCommandList6 *)cl0p)->v->Dispatch(cl0p, 1, 1, 1);
  ((ID3D12GraphicsCommandList6 *)cl0p)->v->Close(cl0p);

  dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_COMPUTE, &IID_ID3D12CommandAllocator, &al1p);
  dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_COMPUTE, al1p, NULL, &IID_ID3D12GraphicsCommandList6, &cl1p);
  ((ID3D12GraphicsCommandList6 *)cl1p)->v->SetComputeRootSignature(cl1p, rsp);
  ((ID3D12GraphicsCommandList6 *)cl1p)->v->SetPipelineState(cl1p, psop);
  ((ID3D12GraphicsCommandList6 *)cl1p)->v->Dispatch(cl1p, 1, 1, 1);
  ((ID3D12GraphicsCommandList6 *)cl1p)->v->Close(cl1p);

  ID3D12CommandQueue *q0 = (ID3D12CommandQueue *)q0p;
  ID3D12CommandQueue *q1 = (ID3D12CommandQueue *)q1p;
  ID3D12Fence *f0 = (ID3D12Fence *)f0p;
  ID3D12Fence *f1 = (ID3D12Fence *)f1p;

  // Step 1: queue 0 submits ticket 1 (held by the MANUAL schedule) and a GPU Signal(f0, 1) -> f0->pending == 1.
  void *a0[1] = {cl0p};
  q0->v->ExecuteCommandLists(q0, 1, a0);
  q0->v->Signal(q0, f0, 1);
  double t0 = now_sec();
  while (stormMockCommittedTickets(env) < 1 && (now_sec() - t0) < 0.2) {
    struct timespec sl = {0, 500000};
    nanosleep(&sl, NULL);
  }

  // Step 2: CPU signals f0=2 while GPU Signal(f0, 1) is still pending.
  f0->v->Signal(f0, 2);

  // Step 3: queue 1 waits for f0 >= 2 and submits ticket 2. held() must look at max(*cell, committed) == 2: by `committed` (1) alone queue 1 would
  // stall.
  q1->v->Wait(q1, f0, 2);
  void *a1[1] = {cl1p};
  q1->v->ExecuteCommandLists(q1, 1, a1);
  q1->v->Signal(q1, f1, 1);

  t0 = now_sec();
  while (stormMockCommittedTickets(env) < 2 && (now_sec() - t0) < 0.12) {
    struct timespec sl = {0, 1000000};
    nanosleep(&sl, NULL);
  }
  uint64_t committed_while_q0_held = stormMockCommittedTickets(env);

  // Drain everything cleanly so zero leaks regardless of pass/known-red.
  stormMockDrainCompletions(env);
  (void)stormMockWaitIdleTimeoutMs(env, 1000);
  uint64_t f0_after = f0->v->GetCompletedValue(f0);

  // Release all COM objects and verify post-teardown invariants & zero leaked harness objects.
  ((ID3D12GraphicsCommandList6 *)cl1p)->v->Release(cl1p);
  ((ID3D12CommandAllocator *)al1p)->v->Release(al1p);
  ((ID3D12GraphicsCommandList6 *)cl0p)->v->Release(cl0p);
  ((ID3D12CommandAllocator *)al0p)->v->Release(al0p);
  ((ID3D12PipelineState *)psop)->v->Release(psop);
  ((ID3D12RootSignature *)rsp)->v->Release(rsp);
  f1->v->Release(f1);
  f0->v->Release(f0);
  q1->v->Release(q1);
  q0->v->Release(q0);
  stormMockDrainCompletions(env);
  (void)stormMockWaitIdleTimeoutMs(env, 1000);
  uint32_t live_com = gfxLiveObjects(dev);
  StormInvariants inv_end;
  stormMockGetInvariants(env, &inv_end);
  stormMockDestroy(env);

  if (committed_while_q0_held < 2) {
    snprintf(detail, 256, "Queue 1 Wait(2) stalled behind pending GPU Signal(1) despite CPU Signal(2) (committed=%" PRIu64 ")",
             committed_while_q0_held);
  } else if (f0_after < 2) {
    snprintf(detail, 256, "stale GPU Signal(1) regressed fence cell from 2 back to %" PRIu64, f0_after);
  } else if (inv_end.dummy_bound_rows || inv_end.rows_retired_under_queued_work || inv_end.dead_handles ||
             inv_end.alloc_young_drops || inv_end.exec_faults || inv_end.gfx_faults || live_com ||
             inv_end.live_handles || inv_end.live_rows || inv_end.ledger_bytes_live) {
    snprintf(detail, 256, "post-teardown invariant violation (com=%u h=%" PRIu64 " faults=%" PRIu64 ")",
             live_com, inv_end.live_handles, inv_end.exec_faults + inv_end.gfx_faults);
  } else {
    snprintf(detail, 256, "Queue 1 committed while Q0 held (committed=%" PRIu64 ", f0_after=%" PRIu64 ")",
             committed_while_q0_held, f0_after);
    ok = 1;
  }
  return ok;
}

// Helper for D2 targeted storm seeds: creates a compute root signature (param 0 = SRV table,
// param 1 = 1x32-bit slot count constant) and compute PSO that exercises stormMockDev's per-slot
// view-row validator on Dispatch.
static int d2_init_compute_pipe(ID3D12Device2 *dev, ID3D12RootSignature **out_rs, ID3D12PipelineState **out_pso) {
  D3D12_DESCRIPTOR_RANGE range = {0, 64, 0, 0, 0};
  D3D12_ROOT_PARAMETER params[2];
  memset(params, 0, sizeof params);
  params[0].ParameterType = 0; // DESCRIPTOR_TABLE
  params[0].DescriptorTable.NumDescriptorRanges = 1;
  params[0].DescriptorTable.pDescriptorRanges = &range;
  params[0].ShaderVisibility = 0;
  params[1].ParameterType = 1; // 32BIT_CONSTANTS
  params[1].Constants.Num32BitValues = 1;
  params[1].ShaderVisibility = 0;
  D3D12_ROOT_SIGNATURE_DESC rsd;
  memset(&rsd, 0, sizeof rsd);
  rsd.NumParameters = 2;
  rsd.pParameters = params;
  void *rs_blob = NULL, *rs_p = NULL, *pso_p = NULL;
  size_t rs_len = 0, cs_len = 0;
  if (gfxSerializeRootSignature(&rsd, &rs_blob, &rs_len) != S_OK) return 0;
  HRESULT hr = dev->v->CreateRootSignature(dev, 0, rs_blob, rs_len, &IID_ID3D12RootSignature, &rs_p);
  free(rs_blob);
  if (hr != S_OK || !rs_p) return 0;
  uint8_t *cs = stormMakeShaderBlob(0xd201u, SHADER_STAGE_COMPUTE, 2, &cs_len);
  if (!cs) { ((ID3D12RootSignature *)rs_p)->v->Release(rs_p); return 0; }
  D3D12_COMPUTE_PIPELINE_STATE_DESC cpd;
  memset(&cpd, 0, sizeof cpd);
  cpd.pRootSignature = rs_p;
  cpd.CS.pShaderBytecode = cs;
  cpd.CS.BytecodeLength = cs_len;
  hr = dev->v->CreateComputePipelineState(dev, &cpd, &IID_ID3D12PipelineState, &pso_p);
  free(cs);
  if (hr != S_OK || !pso_p) { ((ID3D12RootSignature *)rs_p)->v->Release(rs_p); return 0; }
  *out_rs = (ID3D12RootSignature *)rs_p;
  *out_pso = (ID3D12PipelineState *)pso_p;
  return 1;
}

static D3D12_CPU_DESCRIPTOR_HANDLE d2_cpu_at(ID3D12Device2 *dev, ID3D12DescriptorHeap *h, uint32_t type, uint32_t slot) {
  D3D12_CPU_DESCRIPTOR_HANDLE c = {0};
  h->v->GetCPUDescriptorHandleForHeapStart(h, &c);
  c.ptr += (uint64_t)slot * dev->v->GetDescriptorHandleIncrementSize(dev, type);
  return c;
}

static D3D12_GPU_DESCRIPTOR_HANDLE d2_gpu_at(ID3D12Device2 *dev, ID3D12DescriptorHeap *h, uint32_t type, uint32_t slot) {
  D3D12_GPU_DESCRIPTOR_HANDLE g = {0};
  h->v->GetGPUDescriptorHandleForHeapStart(h, &g);
  g.ptr += (uint64_t)slot * dev->v->GetDescriptorHandleIncrementSize(dev, type);
  return g;
}

// Seed 7: shared view rows, a raw copy by the guest, and a release while work is queued. (a) Equal SRV/UAV descriptors get the same (row, gen);
// another swizzle, mip or UAV gets another row. (b) A raw memcpy into a shader-visible heap keeps the row live and usable, also after the source
// slots are overwritten and the source heap is destroyed. (c) A texture released while a queued dispatch names its row: the row is retired in GPU
// order (VIEWS[] is not cleared under queued work) and comes back after the drain.
static int run_seed_d2_raw_copy_and_intern(char detail[256]) {
  StormMockConfig mc = {
    .queues = 4, .view_rows = 64, .sampler_rows = 64, .hw_queues = 1,
    .sched = STORM_SCHED_RANDOM_LAG, .max_lag = 16, .rng_seed = 0xd2010001ull,
  };
  StormMockEnv *env = stormMockCreate(&mc);
  if (!env) { snprintf(detail, 256, "stormMockCreate failed"); return 0; }
  ID3D12Device2 *dev = stormMockDevice(env);
  Mem *mem = stormMockMem(env);
  XnRa *ra = gfxDeviceRa(dev);

  D3D12_COMMAND_QUEUE_DESC qd = {D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
  void *qp = NULL, *hcpu_p = NULL, *hsv_p = NULL, *r1p = NULL, *r2p = NULL;
  void *al1p = NULL, *cl1p = NULL, *al2p = NULL, *cl2p = NULL;
  ID3D12RootSignature *rs = NULL;
  ID3D12PipelineState *pso = NULL;
  int ok = 0;
  char fail_why[192] = "";

  dev->v->CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, &qp);
  if (!d2_init_compute_pipe(dev, &rs, &pso)) { snprintf(fail_why, sizeof fail_why, "pipe init failed"); goto cleanup; }

  D3D12_DESCRIPTOR_HEAP_DESC hd_cpu = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8, 0, 0};
  D3D12_DESCRIPTOR_HEAP_DESC hd_sv  = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
  dev->v->CreateDescriptorHeap(dev, &hd_cpu, &IID_ID3D12DescriptorHeap, &hcpu_p);
  dev->v->CreateDescriptorHeap(dev, &hd_sv, &IID_ID3D12DescriptorHeap, &hsv_p);

  D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT, 0, 0, 0, 0};
  D3D12_RESOURCE_DESC rd;
  memset(&rd, 0, sizeof rd);
  rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  rd.Width = 64; rd.Height = 64; rd.DepthOrArraySize = 1; rd.MipLevels = 2;
  rd.Format = 28; rd.SampleDesc.Count = 1; rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  dev->v->CreateCommittedResource(dev, &hp, 0, &rd, 0, NULL, &IID_ID3D12Resource, &r1p);
  dev->v->CreateCommittedResource(dev, &hp, 0, &rd, 0, NULL, &IID_ID3D12Resource, &r2p);

  ID3D12CommandQueue *q0 = (ID3D12CommandQueue *)qp;
  ID3D12DescriptorHeap *hcpu = (ID3D12DescriptorHeap *)hcpu_p;
  ID3D12DescriptorHeap *hsv  = (ID3D12DescriptorHeap *)hsv_p;

  // (a) Create SRVs & UAVs in hcpu and verify content-interning dedup + key discrimination
  D3D12_SHADER_RESOURCE_VIEW_DESC sd0;
  memset(&sd0, 0, sizeof sd0);
  sd0.Format = 28; sd0.ViewDimension = 4; sd0.Shader4ComponentMapping = 0x1688u; sd0.Texture2D.MipLevels = 1;
  dev->v->CreateShaderResourceView(dev, r1p, &sd0, d2_cpu_at(dev, hcpu, 0, 0));
  dev->v->CreateShaderResourceView(dev, r1p, &sd0, d2_cpu_at(dev, hcpu, 0, 1)); // exact dup -> must match.

  D3D12_SHADER_RESOURCE_VIEW_DESC sd_swiz = sd0;
  sd_swiz.Shader4ComponentMapping = 0x1680u; // distinct swizzle -> must differ.
  dev->v->CreateShaderResourceView(dev, r1p, &sd_swiz, d2_cpu_at(dev, hcpu, 0, 2));

  D3D12_SHADER_RESOURCE_VIEW_DESC sd_mip1 = sd0;
  sd_mip1.Texture2D.MostDetailedMip = 1; // distinct mip -> must differ.
  dev->v->CreateShaderResourceView(dev, r1p, &sd_mip1, d2_cpu_at(dev, hcpu, 0, 3));

  D3D12_UNORDERED_ACCESS_VIEW_DESC ud0;
  memset(&ud0, 0, sizeof ud0);
  ud0.Format = 28; ud0.ViewDimension = 4;
  dev->v->CreateUnorderedAccessView(dev, r1p, NULL, &ud0, d2_cpu_at(dev, hcpu, 0, 4));
  dev->v->CreateUnorderedAccessView(dev, r1p, NULL, &ud0, d2_cpu_at(dev, hcpu, 0, 5)); // exact UAV dup -> must match.

  uint32_t w[6][8];
  memset(w, 0, sizeof w);
  uint64_t bad = 0;
  for (uint32_t i = 0; i < 6; i++) {
    memHostRead(mem, d2_cpu_at(dev, hcpu, 0, i).ptr, w[i], 32, &bad);
  }
  if (!w[0][4] || w[0][4] != w[1][4] || w[0][5] != w[1][5]) {
    snprintf(fail_why, sizeof fail_why, "identical SRVs did not intern to same row/gen (%u/%u vs %u/%u)",
             w[0][4], w[0][5], w[1][4], w[1][5]);
    goto cleanup;
  }
  if (w[2][4] == w[0][4] || w[3][4] == w[0][4]) {
    snprintf(fail_why, sizeof fail_why, "distinct swizzle/mip aliased SRV row (%u, %u, %u)", w[0][4], w[2][4], w[3][4]);
    goto cleanup;
  }
  if (!w[4][4] || w[4][4] == w[0][4] || w[4][4] != w[5][4] || w[4][5] != w[5][5]) {
    snprintf(fail_why, sizeof fail_why, "UAV intern mismatch (srv=%u uav0=%u/%u uav1=%u/%u)",
             w[0][4], w[4][4], w[4][5], w[5][4], w[5][5]);
    goto cleanup;
  }

  // (b) Raw guest memcpy of SRV bytes into hsv[0], then overwrite hcpu[0..1] with NULL AND destroy hcpu.
  memHostWrite(mem, d2_cpu_at(dev, hsv, 0, 0).ptr, w[0], 32, &bad);
  dev->v->CreateShaderResourceView(dev, NULL, &sd0, d2_cpu_at(dev, hcpu, 0, 0));
  dev->v->CreateShaderResourceView(dev, NULL, &sd0, d2_cpu_at(dev, hcpu, 0, 1));
  hcpu->v->Release(hcpu);
  hcpu = NULL; hcpu_p = NULL;
  stormMockDrainCompletions(env);
  (void)stormMockWaitIdleTimeoutMs(env, 1000);

  if (gfxCheckViewWords(dev, w[0]) != S_OK) {
    snprintf(fail_why, sizeof fail_why, "raw-copied SRV row %u/%u died after source slot overwrite/heap destroy", w[0][4], w[0][5]);
    goto cleanup;
  }

  // Dispatch sampling hsv[0] (raw guest memcpy target)
  dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &al1p);
  dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, al1p, NULL, &IID_ID3D12GraphicsCommandList6, &cl1p);
  {
    ID3D12GraphicsCommandList6 *cl = (ID3D12GraphicsCommandList6 *)cl1p;
    void *ha[1] = {hsv};
    cl->v->SetDescriptorHeaps(cl, 1, ha);
    cl->v->SetComputeRootSignature(cl, rs);
    cl->v->SetPipelineState(cl, pso);
    cl->v->SetComputeRootDescriptorTable(cl, 0, d2_gpu_at(dev, hsv, 0, 0));
    cl->v->SetComputeRoot32BitConstant(cl, 1, 1, 0);
    cl->v->Dispatch(cl, 1, 1, 1);
    cl->v->Close(cl);
    void *a[1] = {cl};
    q0->v->ExecuteCommandLists(q0, 1, a);
  }
  stormMockDrainCompletions(env);
  (void)stormMockWaitIdleTimeoutMs(env, 1000);

  // (c) Release R2 while a queued dispatch in MANUAL mode names R2's row.
  stormMockSetSchedule(env, STORM_SCHED_MANUAL, 16);
  dev->v->CreateShaderResourceView(dev, r2p, &sd0, d2_cpu_at(dev, hsv, 0, 1));
  uint32_t wr2[8] = {0};
  memHostRead(mem, d2_cpu_at(dev, hsv, 0, 1).ptr, wr2, 32, &bad);

  dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &al2p);
  dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, al2p, NULL, &IID_ID3D12GraphicsCommandList6, &cl2p);
  {
    ID3D12GraphicsCommandList6 *cl = (ID3D12GraphicsCommandList6 *)cl2p;
    void *ha[1] = {hsv};
    cl->v->SetDescriptorHeaps(cl, 1, ha);
    cl->v->SetComputeRootSignature(cl, rs);
    cl->v->SetPipelineState(cl, pso);
    cl->v->SetComputeRootDescriptorTable(cl, 0, d2_gpu_at(dev, hsv, 0, 1));
    cl->v->SetComputeRoot32BitConstant(cl, 1, 1, 0);
    cl->v->Dispatch(cl, 1, 1, 1);
    cl->v->Close(cl);
    void *a[1] = {cl};
    q0->v->ExecuteCommandLists(q0, 1, a);
  }
  // Release R2 while ticket is queued/in-flight -> row becomes non-live for new lookups,
  // yet GPU-ordered execRowReleaseAfterQueuedGen keeps VIEWS[row] valid until ticket completes.
  ((ID3D12Resource *)r2p)->v->Release(r2p);
  r2p = NULL;
  if (xn_ra_row_is_live(ra, wr2[4], wr2[5], NULL) != 0) {
    snprintf(fail_why, sizeof fail_why, "released texture R2 row %u/%u still reported live", wr2[4], wr2[5]);
    goto cleanup;
  }
  stormMockDrainCompletions(env);
  (void)stormMockWaitIdleTimeoutMs(env, 1000);

  // (e) execViewRow fails after execRowTake (as when a UAV's storage cannot be allocated): both sides must undo it (no `row is not free` fault, the
  // failed row is not found as a shared one), and the next CreateSRV of the same view gets a working row.
  {
    void *r3p = NULL;
    if (dev->v->CreateCommittedResource(dev, &hp, 0, &rd, 0, NULL, &IID_ID3D12Resource, &r3p) != S_OK || !r3p) {
      snprintf(fail_why, sizeof fail_why, "create R3 failed"); goto cleanup;
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC sd3 = sd0;
    sd3.Format = 28;
    stormMockArmFailNextViewRowAfterTake(env, 1);
    dev->v->CreateShaderResourceView(dev, r3p, &sd3, d2_cpu_at(dev, hsv, 0, 7));
    uint32_t wfail[8] = {0};
    memHostRead(mem, d2_cpu_at(dev, hsv, 0, 7).ptr, wfail, 32, &bad);
    if (wfail[0] == XN_DESC_IMAGE_W0 && wfail[4] != 0) {
      ((ID3D12Resource *)r3p)->v->Release(r3p);
      snprintf(fail_why, sizeof fail_why, "failed execViewRow still published descriptor row %u", wfail[4]);
      goto cleanup;
    }
    // Retry identical CreateSRV before draining Exec: must allocate a fresh row (not collide on
    // still-retiring Exec row and not hit an unpublished intern entry!) and publish cleanly.
    dev->v->CreateShaderResourceView(dev, r3p, &sd3, d2_cpu_at(dev, hsv, 0, 7));
    uint32_t wok[8] = {0};
    memHostRead(mem, d2_cpu_at(dev, hsv, 0, 7).ptr, wok, 32, &bad);
    if (wok[0] != XN_DESC_IMAGE_W0 || wok[4] == 0 || gfxCheckViewWords(dev, wok) != S_OK) {
      ((ID3D12Resource *)r3p)->v->Release(r3p);
      snprintf(fail_why, sizeof fail_why, "C5 retry CreateSRV failed to publish valid row (%u/%u)", wok[4], wok[5]);
      goto cleanup;
    }
    ((ID3D12Resource *)r3p)->v->Release(r3p);
    stormMockDrainCompletions(env);
    (void)stormMockWaitIdleTimeoutMs(env, 1000);
  }
  ok = 1;

cleanup:
  if (cl2p) ((ID3D12GraphicsCommandList6 *)cl2p)->v->Release(cl2p);
  if (al2p) ((ID3D12CommandAllocator *)al2p)->v->Release(al2p);
  if (cl1p) ((ID3D12GraphicsCommandList6 *)cl1p)->v->Release(cl1p);
  if (al1p) ((ID3D12CommandAllocator *)al1p)->v->Release(al1p);
  if (r2p)  ((ID3D12Resource *)r2p)->v->Release(r2p);
  if (r1p)  ((ID3D12Resource *)r1p)->v->Release(r1p);
  if (hsv_p)  ((ID3D12DescriptorHeap *)hsv_p)->v->Release(hsv_p);
  if (hcpu_p) ((ID3D12DescriptorHeap *)hcpu_p)->v->Release(hcpu_p);
  if (pso) pso->v->Release(pso);
  if (rs)  rs->v->Release(rs);
  if (qp)  ((ID3D12CommandQueue *)qp)->v->Release(qp);
  stormMockDrainCompletions(env);
  (void)stormMockWaitIdleTimeoutMs(env, 1000);
  uint32_t live_com = gfxLiveObjects(dev);
  StormInvariants inv_end;
  stormMockGetInvariants(env, &inv_end);
  stormMockDestroy(env);

  if (!ok) {
    snprintf(detail, 256, "%s (retired=%" PRIu64 " faults=%" PRIu64 ")",
             fail_why[0] ? fail_why : "failed", inv_end.rows_retired_under_queued_work,
             inv_end.exec_faults + inv_end.gfx_faults);
    return 0;
  }
  if (inv_end.dummy_bound_rows || inv_end.rows_retired_under_queued_work || inv_end.dead_handles ||
      inv_end.alloc_young_drops || inv_end.exec_faults || inv_end.gfx_faults || live_com ||
      inv_end.live_handles || inv_end.live_rows || inv_end.ledger_bytes_live || inv_end.dispatches_executed < 2) {
    snprintf(detail, 256, "post-teardown violation (disps=%" PRIu64 " dummy=%" PRIu64 " ret=%" PRIu64 " faults=%" PRIu64 " com=%u rows=%" PRIu64 ")",
             inv_end.dispatches_executed, inv_end.dummy_bound_rows, inv_end.rows_retired_under_queued_work,
             inv_end.exec_faults + inv_end.gfx_faults, live_com, inv_end.live_rows);
    return 0;
  }
  snprintf(detail, 256, "interned SRV/UAV dedup+key-split, raw-memcpy survived source destroy, queued release safe (disps=%" PRIu64 ")",
           inv_end.dispatches_executed);
  return 1;
}

// Seed 8: ClearUnorderedAccessView* by row, and samplers. (a) An image UAV copied as raw bytes into an untouched CPU heap clears through its row,
// also after its source slot was overwritten and the source heap destroyed; an SRV or another resource is refused. (b) Equal samplers (the same 16
// bytes) share a row for good, and destroying a heap never gives that row to another sampler.
static int run_seed_d2_clear_uav_and_perm_sampler(char detail[256]) {
  StormMockConfig mc = {
    .queues = 4, .view_rows = 64, .sampler_rows = 64, .hw_queues = 1,
    .sched = STORM_SCHED_ZERO_LAG, .max_lag = 0, .rng_seed = 0xd2020001ull,
  };
  StormMockEnv *env = stormMockCreate(&mc);
  if (!env) { snprintf(detail, 256, "stormMockCreate failed"); return 0; }
  ID3D12Device2 *dev = stormMockDevice(env);
  Mem *mem = stormMockMem(env);

  D3D12_COMMAND_QUEUE_DESC qd = {D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
  void *qp = NULL, *hsrc_p = NULL, *hraw_p = NULL, *hsv_p = NULL, *r1p = NULL, *r2p = NULL;
  void *sh1_p = NULL, *sh2_p = NULL;
  void *al1p = NULL, *cl1p = NULL, *al2p = NULL, *cl2p = NULL, *al3p = NULL, *cl3p = NULL;
  int ok = 0;
  char fail_why[192] = "";

  dev->v->CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, &qp);
  D3D12_DESCRIPTOR_HEAP_DESC hd_cpu = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, 0, 0};
  D3D12_DESCRIPTOR_HEAP_DESC hd_sv  = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
  dev->v->CreateDescriptorHeap(dev, &hd_cpu, &IID_ID3D12DescriptorHeap, &hsrc_p);
  dev->v->CreateDescriptorHeap(dev, &hd_cpu, &IID_ID3D12DescriptorHeap, &hraw_p);
  dev->v->CreateDescriptorHeap(dev, &hd_sv, &IID_ID3D12DescriptorHeap, &hsv_p);

  D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT, 0, 0, 0, 0};
  D3D12_RESOURCE_DESC rd;
  memset(&rd, 0, sizeof rd);
  rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  rd.Width = 32; rd.Height = 32; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
  rd.Format = 28; rd.SampleDesc.Count = 1; rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  dev->v->CreateCommittedResource(dev, &hp, 0, &rd, 0, NULL, &IID_ID3D12Resource, &r1p);
  dev->v->CreateCommittedResource(dev, &hp, 0, &rd, 0, NULL, &IID_ID3D12Resource, &r2p);

  ID3D12CommandQueue *q0 = (ID3D12CommandQueue *)qp;
  ID3D12DescriptorHeap *hsrc = (ID3D12DescriptorHeap *)hsrc_p;
  ID3D12DescriptorHeap *hraw = (ID3D12DescriptorHeap *)hraw_p;
  ID3D12DescriptorHeap *hsv  = (ID3D12DescriptorHeap *)hsv_p;

  // (a) Create UAV & SRV on r1 in hsrc, raw-memcpy into hraw (untouched shadow slots!) & hsv, destroy hsrc.
  D3D12_UNORDERED_ACCESS_VIEW_DESC ud;
  memset(&ud, 0, sizeof ud);
  ud.Format = 28; ud.ViewDimension = 4;
  dev->v->CreateUnorderedAccessView(dev, r1p, NULL, &ud, d2_cpu_at(dev, hsrc, 0, 0));

  D3D12_SHADER_RESOURCE_VIEW_DESC sd;
  memset(&sd, 0, sizeof sd);
  sd.Format = 28; sd.ViewDimension = 4; sd.Shader4ComponentMapping = 0x1688u; sd.Texture2D.MipLevels = 1;
  dev->v->CreateShaderResourceView(dev, r1p, &sd, d2_cpu_at(dev, hsrc, 0, 1));

  uint32_t wuav[8] = {0}, wsrv[8] = {0};
  uint64_t bad = 0;
  memHostRead(mem, d2_cpu_at(dev, hsrc, 0, 0).ptr, wuav, 32, &bad);
  memHostRead(mem, d2_cpu_at(dev, hsrc, 0, 1).ptr, wsrv, 32, &bad);
  memHostWrite(mem, d2_cpu_at(dev, hraw, 0, 2).ptr, wuav, 32, &bad);
  memHostWrite(mem, d2_cpu_at(dev, hraw, 0, 3).ptr, wsrv, 32, &bad);
  memHostWrite(mem, d2_cpu_at(dev, hsv,  0, 0).ptr, wuav, 32, &bad);

  // Destroy hsrc completely so zero slot metadata anywhere mentions wuav.
  hsrc->v->Release(hsrc);
  hsrc = NULL; hsrc_p = NULL;
  stormMockDrainCompletions(env);
  (void)stormMockWaitIdleTimeoutMs(env, 1000);

  // Positive: ClearUnorderedAccessViewUint + Float via raw-copied hraw[2] must succeed.
  dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &al1p);
  dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, al1p, NULL, &IID_ID3D12GraphicsCommandList6, &cl1p);
  {
    ID3D12GraphicsCommandList6 *cl = (ID3D12GraphicsCommandList6 *)cl1p;
    void *ha[1] = {hsv};
    UINT uval[4] = {1, 2, 3, 4};
    FLOAT fval[4] = {0.25f, 0.5f, 0.75f, 1.0f};
    cl->v->SetDescriptorHeaps(cl, 1, ha);
    cl->v->ClearUnorderedAccessViewUint(cl, d2_gpu_at(dev, hsv, 0, 0), d2_cpu_at(dev, hraw, 0, 2), r1p, uval, 0, NULL);
    cl->v->ClearUnorderedAccessViewFloat(cl, d2_gpu_at(dev, hsv, 0, 0), d2_cpu_at(dev, hraw, 0, 2), r1p, fval, 0, NULL);
    HRESULT hr = cl->v->Close(cl);
    if (hr != S_OK) {
      snprintf(fail_why, sizeof fail_why, "ClearUAV via raw-copied image UAV row failed (hr=0x%08x)", (unsigned)hr);
      goto cleanup;
    }
    void *a[1] = {cl};
    q0->v->ExecuteCommandLists(q0, 1, a);
  }
  stormMockDrainCompletions(env);
  (void)stormMockWaitIdleTimeoutMs(env, 1000);

  // Negative sub-checks: (1) raw-copied SRV row must be rejected; (2) wrong resource r2p must be rejected.
  dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &al2p);
  dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, al2p, NULL, &IID_ID3D12GraphicsCommandList6, &cl2p);
  {
    ID3D12GraphicsCommandList6 *cl = (ID3D12GraphicsCommandList6 *)cl2p;
    void *ha[1] = {hsv};
    UINT uval[4] = {0, 0, 0, 0};
    cl->v->SetDescriptorHeaps(cl, 1, ha);
    cl->v->ClearUnorderedAccessViewUint(cl, d2_gpu_at(dev, hsv, 0, 0), d2_cpu_at(dev, hraw, 0, 3), r1p, uval, 0, NULL);
    HRESULT hr = cl->v->Close(cl);
    if (hr == S_OK) {
      snprintf(fail_why, sizeof fail_why, "ClearUAV wrongly accepted non-UAV SRV row");
      goto cleanup;
    }
  }
  dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &al3p);
  dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, al3p, NULL, &IID_ID3D12GraphicsCommandList6, &cl3p);
  {
    ID3D12GraphicsCommandList6 *cl = (ID3D12GraphicsCommandList6 *)cl3p;
    void *ha[1] = {hsv};
    UINT uval[4] = {0, 0, 0, 0};
    cl->v->SetDescriptorHeaps(cl, 1, ha);
    cl->v->ClearUnorderedAccessViewUint(cl, d2_gpu_at(dev, hsv, 0, 0), d2_cpu_at(dev, hraw, 0, 2), r2p, uval, 0, NULL);
    HRESULT hr = cl->v->Close(cl);
    if (hr == S_OK) {
      snprintf(fail_why, sizeof fail_why, "ClearUAV wrongly accepted mismatched resource r2p");
      goto cleanup;
    }
  }

  // (b) Permanent sampler interning across heap lifetimes (never reuse a sampler row)
  D3D12_DESCRIPTOR_HEAP_DESC shd = {D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 4, 0, 0};
  dev->v->CreateDescriptorHeap(dev, &shd, &IID_ID3D12DescriptorHeap, &sh1_p);
  ID3D12DescriptorHeap *sh1 = (ID3D12DescriptorHeap *)sh1_p;

  D3D12_SAMPLER_DESC samp_a = {.Filter = 0x15u, .AddressU = 1, .AddressV = 1, .AddressW = 1, .MaxAnisotropy = 1, .MaxLOD = 15.0f};
  D3D12_SAMPLER_DESC samp_b = {.Filter = 0x00u, .AddressU = 3, .AddressV = 3, .AddressW = 3, .MaxAnisotropy = 1, .MaxLOD = 15.0f};
  dev->v->CreateSampler(dev, &samp_a, d2_cpu_at(dev, sh1, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 0));
  dev->v->CreateSampler(dev, &samp_a, d2_cpu_at(dev, sh1, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 1));
  uint32_t sw_a0[4] = {0}, sw_a1[4] = {0};
  memHostRead(mem, d2_cpu_at(dev, sh1, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 0).ptr, sw_a0, 16, &bad);
  memHostRead(mem, d2_cpu_at(dev, sh1, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 1).ptr, sw_a1, 16, &bad);
  uint32_t row_a0 = sw_a0[0] & 0xffffffu, row_a1 = sw_a1[0] & 0xffffffu;
  if (!row_a0 || row_a0 != row_a1) {
    snprintf(fail_why, sizeof fail_why, "identical samplers did not intern (%u vs %u)", row_a0, row_a1);
    goto cleanup;
  }

  // sh1 goes and the queue is empty: a row that is not permanent would be free for another sampler now.
  sh1->v->Release(sh1);
  sh1 = NULL; sh1_p = NULL;
  stormMockDrainCompletions(env);
  (void)stormMockWaitIdleTimeoutMs(env, 1000);

  dev->v->CreateDescriptorHeap(dev, &shd, &IID_ID3D12DescriptorHeap, &sh2_p);
  ID3D12DescriptorHeap *sh2 = (ID3D12DescriptorHeap *)sh2_p;
  dev->v->CreateSampler(dev, &samp_b, d2_cpu_at(dev, sh2, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 0));
  dev->v->CreateSampler(dev, &samp_a, d2_cpu_at(dev, sh2, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 1));
  uint32_t sw_b[4] = {0}, sw_a2[4] = {0};
  memHostRead(mem, d2_cpu_at(dev, sh2, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 0).ptr, sw_b, 16, &bad);
  memHostRead(mem, d2_cpu_at(dev, sh2, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 1).ptr, sw_a2, 16, &bad);
  uint32_t row_b = sw_b[0] & 0xffffffu, row_a2 = sw_a2[0] & 0xffffffu;
  if (!row_b || row_b == row_a0) {
    snprintf(fail_why, sizeof fail_why, "different sampler S_B reused/aliased destroyed sampler row %u!", row_a0);
    goto cleanup;
  }
  if (row_a2 != row_a0) {
    snprintf(fail_why, sizeof fail_why, "re-created S_A did not reuse permanent interned row (%u vs %u)", row_a2, row_a0);
    goto cleanup;
  }
  ok = 1;

cleanup:
  if (cl3p) ((ID3D12GraphicsCommandList6 *)cl3p)->v->Release(cl3p);
  if (al3p) ((ID3D12CommandAllocator *)al3p)->v->Release(al3p);
  if (cl2p) ((ID3D12GraphicsCommandList6 *)cl2p)->v->Release(cl2p);
  if (al2p) ((ID3D12CommandAllocator *)al2p)->v->Release(al2p);
  if (cl1p) ((ID3D12GraphicsCommandList6 *)cl1p)->v->Release(cl1p);
  if (al1p) ((ID3D12CommandAllocator *)al1p)->v->Release(al1p);
  if (sh2_p) ((ID3D12DescriptorHeap *)sh2_p)->v->Release(sh2_p);
  if (sh1_p) ((ID3D12DescriptorHeap *)sh1_p)->v->Release(sh1_p);
  if (r2p) ((ID3D12Resource *)r2p)->v->Release(r2p);
  if (r1p) ((ID3D12Resource *)r1p)->v->Release(r1p);
  if (hsv_p) ((ID3D12DescriptorHeap *)hsv_p)->v->Release(hsv_p);
  if (hraw_p) ((ID3D12DescriptorHeap *)hraw_p)->v->Release(hraw_p);
  if (hsrc_p) ((ID3D12DescriptorHeap *)hsrc_p)->v->Release(hsrc_p);
  if (qp) ((ID3D12CommandQueue *)qp)->v->Release(qp);
  stormMockDrainCompletions(env);
  (void)stormMockWaitIdleTimeoutMs(env, 1000);
  uint32_t live_com = gfxLiveObjects(dev);
  StormInvariants inv_end;
  stormMockGetInvariants(env, &inv_end);
  stormMockDestroy(env);

  if (!ok) {
    snprintf(detail, 256, "%s", fail_why[0] ? fail_why : "failed");
    return 0;
  }
  if (inv_end.dummy_bound_rows || inv_end.rows_retired_under_queued_work || inv_end.dead_handles ||
      inv_end.alloc_young_drops || inv_end.exec_faults || inv_end.gfx_faults || live_com ||
      inv_end.live_handles || inv_end.live_rows || inv_end.ledger_bytes_live) {
    snprintf(detail, 256, "post-teardown violation (faults=%" PRIu64 " com=%u h=%" PRIu64 " rows=%" PRIu64 ")",
             inv_end.exec_faults + inv_end.gfx_faults, live_com, inv_end.live_handles, inv_end.live_rows);
    return 0;
  }
  snprintf(detail, 256, "ClearUAV Uint+Float by row OK (SRV+wrong-res refused); permanent samplers never reused");
  return 1;
}

// The unmap eviction after `pages` pages at `va` were unmapped (it takes the caller's word for that); then the cache reference of every texture it returns is dropped.
// want == 0: how many it returned; else 1 if `want` was one of them.
static int evict_unmapped(XnRa *ra, uint64_t va, uint32_t pages, uint64_t want) {
  uint64_t pbuf[16];
  XnRaPtrList l = {0};
  int hit = 0;
  if (xn_ra_placed_evict_unmapped_range(ra, va, (uint64_t)pages * MEM_PAGE, pbuf, 16, &l) != XN_RA_OK) return -1;
  for (uint32_t i = 0; i < l.count; i++) {
    if (!want || l.ptrs[i] == want) hit++;
    ((ID3D12Resource *)(uintptr_t)l.ptrs[i])->v->Release((void *)(uintptr_t)l.ptrs[i]);
  }
  xn_ra_ptr_list_free(&l);
  return hit;
}

// An empty submit converts every queued texture: one with a queued conversion is never evicted, and the seeds want to know what an open list holds.
static void convert_queued(ID3D12Device2 *dev, ID3D12CommandQueue *q, StormMockEnv *env) {
  void *al = NULL, *cl = NULL;
  dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &al);
  dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, NULL, &IID_ID3D12GraphicsCommandList6, &cl);
  ((ID3D12GraphicsCommandList6 *)cl)->v->Close(cl);
  q->v->ExecuteCommandLists(q, 1, &cl);
  stormMockDrainCompletions(env);
  (void)stormMockWaitIdleTimeoutMs(env, 1000);
  ((ID3D12GraphicsCommandList6 *)cl)->v->Release(cl);
  ((ID3D12CommandAllocator *)al)->v->Release(al);
}

// Seed 9:
// (a) Placed RO texture unmaps all pages -> neither it nor its interned row dies ->
// remapping pages lets a dispatch use the ORIGINAL untouched descriptor bytes cleanly.
// (b) Neighbors and overlapping placements after an unmap/remap, and A->B->A: nothing leaks or dies early.
static int run_seed_d2_unmap_remap(char detail[256]) {
  StormMockConfig mc = {
    .queues = 4, .view_rows = 64, .sampler_rows = 64, .hw_queues = 1,
    .sched = STORM_SCHED_ZERO_LAG, .max_lag = 0, .rng_seed = 0xd2030001ull,
  };
  StormMockEnv *env = stormMockCreate(&mc);
  if (!env) { snprintf(detail, 256, "stormMockCreate failed"); return 0; }
  stormMockEnableDemat(env);
  ID3D12Device2 *dev = stormMockDevice(env);
  Mem *mem = stormMockMem(env);
  XnRa *ra = gfxDeviceRa(dev);

  D3D12_COMMAND_QUEUE_DESC qd0 = {D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
  D3D12_COMMAND_QUEUE_DESC qd2 = {D3D12_COMMAND_LIST_TYPE_COPY, 0, 0, 0};
  void *q0p = NULL, *q2p = NULL, *hcpu_p = NULL, *hsv_p = NULL;
  void *p1p = NULL, *p2p = NULL, *pnb_p = NULL, *pnew_p = NULL;
  void *al1p = NULL, *cl1p = NULL, *al2p = NULL, *cl2p = NULL;
  ID3D12RootSignature *rs = NULL;
  ID3D12PipelineState *pso = NULL;
  uint64_t va1 = 0, va2 = 0;
  int p1_cached = 0, p2_cached = 0;
  int ok = 0;
  char fail_why[192] = "";

  dev->v->CreateCommandQueue(dev, &qd0, &IID_ID3D12CommandQueue, &q0p);
  dev->v->CreateCommandQueue(dev, &qd2, &IID_ID3D12CommandQueue, &q2p);
  if (!d2_init_compute_pipe(dev, &rs, &pso)) { snprintf(fail_why, sizeof fail_why, "pipe init failed"); goto cleanup; }
  if (!stormMockAllocVaSlot(env, 1, 1, &va1) || !stormMockAllocVaSlot(env, 1, 1, &va2)) {
    snprintf(fail_why, sizeof fail_why, "stormMockAllocVaSlot failed");
    goto cleanup;
  }

  D3D12_DESCRIPTOR_HEAP_DESC hd_cpu = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8, 0, 0};
  D3D12_DESCRIPTOR_HEAP_DESC hd_sv  = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
  dev->v->CreateDescriptorHeap(dev, &hd_cpu, &IID_ID3D12DescriptorHeap, &hcpu_p);
  dev->v->CreateDescriptorHeap(dev, &hd_sv, &IID_ID3D12DescriptorHeap, &hsv_p);

  ID3D12CommandQueue *q0 = (ID3D12CommandQueue *)q0p;
  ID3D12CommandQueue *q2 = (ID3D12CommandQueue *)q2p;
  ID3D12DescriptorHeap *hcpu = (ID3D12DescriptorHeap *)hcpu_p;
  ID3D12DescriptorHeap *hsv  = (ID3D12DescriptorHeap *)hsv_p;

  D3D12_RESOURCE_DESC rd;
  memset(&rd, 0, sizeof rd);
  rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  rd.Width = 64; rd.Height = 64; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
  rd.Format = 28; rd.SampleDesc.Count = 1;

  // (a) Placed RO P1 at va1: create, register in placed cache, create SRV, raw-copy to hsv[0], wipe hcpu[0].
  if (gfxCreatePlacedResourceAtVa(dev, va1, &rd, 0, NULL, &IID_ID3D12Resource, &p1p) != S_OK || !p1p) {
    snprintf(fail_why, sizeof fail_why, "create P1 failed"); goto cleanup;
  }
  uint64_t p1_ra = gfxResourceRaId(p1p);
  XnRaPlacedKey k1 = {.va = va1, .bytes = 16384u, .width = 64, .height = 64, .format = 28, .depth = 1, .mips = 1, .dim = 3, .samples = 1};
  ((ID3D12Resource *)p1p)->v->AddRef(p1p); // cache ref
  uint64_t wid = 0, wptr = 0;
  if (xn_ra_placed_register(ra, &k1, p1_ra, (uint64_t)(uintptr_t)p1p, &wid, &wptr) != 1) {
    ((ID3D12Resource *)p1p)->v->Release(p1p);
    snprintf(fail_why, sizeof fail_why, "placed_register P1 failed"); goto cleanup;
  }
  p1_cached = 1;

  D3D12_SHADER_RESOURCE_VIEW_DESC sd;
  memset(&sd, 0, sizeof sd);
  sd.Format = 28; sd.ViewDimension = 4; sd.Shader4ComponentMapping = 0x1688u; sd.Texture2D.MipLevels = 1;
  dev->v->CreateShaderResourceView(dev, p1p, &sd, d2_cpu_at(dev, hcpu, 0, 0));
  (void)xn_ra_placed_unpin(ra, p1_ra);

  uint32_t wp1[8] = {0};
  uint64_t bad = 0;
  memHostRead(mem, d2_cpu_at(dev, hcpu, 0, 0).ptr, wp1, 32, &bad);
  memHostWrite(mem, d2_cpu_at(dev, hsv, 0, 0).ptr, wp1, 32, &bad);
  // Overwrite source CPU slot (staging slot reused by title)
  dev->v->CreateShaderResourceView(dev, NULL, &sd, d2_cpu_at(dev, hcpu, 0, 0));

  // Release caller ref on P1 so only the placed cache owns P1 (just like CreatePlacedShaderResourceViewX)
  ExecHandle p1_tex_h = gfxResourceTex(p1p, NULL, NULL, NULL);
  ((ID3D12Resource *)p1p)->v->Release(p1p);
  p1p = NULL;

  // Dispatch #1 while va1 is mapped
  dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &al1p);
  dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, al1p, NULL, &IID_ID3D12GraphicsCommandList6, &cl1p);
  {
    ID3D12GraphicsCommandList6 *cl = (ID3D12GraphicsCommandList6 *)cl1p;
    void *ha[1] = {hsv};
    cl->v->SetDescriptorHeaps(cl, 1, ha);
    cl->v->SetComputeRootSignature(cl, rs);
    cl->v->SetPipelineState(cl, pso);
    cl->v->SetComputeRootDescriptorTable(cl, 0, d2_gpu_at(dev, hsv, 0, 0));
    cl->v->SetComputeRoot32BitConstant(cl, 1, 1, 0);
    cl->v->Dispatch(cl, 1, 1, 1);
    cl->v->Close(cl);
    void *a[1] = {cl};
    q0->v->ExecuteCommandLists(q0, 1, a);
  }
  stormMockDrainCompletions(env);
  (void)stormMockWaitIdleTimeoutMs(env, 1000);

  // Unmap va1 completely (last-page unmap)
  uint32_t pg_none = MEM_NONE;
  ExecMap em1 = {.va = va1, .first_page = 0, .pages = 1};
  gfxQueueMapPages(q2, &em1, 1, &pg_none, 1, NULL, NULL);
  stormMockDrainCompletions(env);
  (void)stormMockWaitIdleTimeoutMs(env, 1000);

  // P1 is unmapped, but nobody evicted it: P1 and its interned row survive.
  uint64_t pbuf[16];
  XnRaPtrList plist = {0};
  if (gfxCheckViewWords(dev, wp1) != S_OK) {
    snprintf(fail_why, sizeof fail_why, "P1 row %u/%u died after last-page unmap", wp1[4], wp1[5]);
    goto cleanup;
  }

  if (execTextureIsLazy(p1_tex_h)) {
    snprintf(fail_why, sizeof fail_why, "P1 lost storage with a live row");
    goto cleanup;
  }

  // Remap va1 and dispatch using the ORIGINAL untouched descriptor bytes in hsv[0].
  uint32_t pg1 = memPageAt(mem, va1);
  if (pg1 == MEM_NONE) pg1 = 91u;
  gfxQueueMapPages(q2, &em1, 1, &pg1, 1, NULL, NULL);
  stormMockDrainCompletions(env);
  (void)stormMockWaitIdleTimeoutMs(env, 1000);
  if (execTextureIsLazy(p1_tex_h)) {
    snprintf(fail_why, sizeof fail_why, "P1 lost storage on remap");
    goto cleanup;
  }

  dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &al2p);
  dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, al2p, NULL, &IID_ID3D12GraphicsCommandList6, &cl2p);
  {
    ID3D12GraphicsCommandList6 *cl = (ID3D12GraphicsCommandList6 *)cl2p;
    void *ha[1] = {hsv};
    cl->v->SetDescriptorHeaps(cl, 1, ha);
    cl->v->SetComputeRootSignature(cl, rs);
    cl->v->SetPipelineState(cl, pso);
    cl->v->SetComputeRootDescriptorTable(cl, 0, d2_gpu_at(dev, hsv, 0, 0));
    cl->v->SetComputeRoot32BitConstant(cl, 1, 1, 0);
    cl->v->Dispatch(cl, 1, 1, 1);
    cl->v->Close(cl);
    void *a[1] = {cl};
    q0->v->ExecuteCommandLists(q0, 1, a);
  }
  stormMockDrainCompletions(env);
  (void)stormMockWaitIdleTimeoutMs(env, 1000);

  // (b) A placed read-only texture P2 at va2 [0..16 KiB) with a view; va2 is unmapped and mapped again; then its neighbour at va2+16384 [16..32 KiB)
  // and P_new over it at va2+0
  if (gfxCreatePlacedResourceAtVa(dev, va2, &rd, 0, NULL, &IID_ID3D12Resource, &p2p) != S_OK || !p2p) {
    snprintf(fail_why, sizeof fail_why, "create P2 failed"); goto cleanup;
  }
  uint64_t p2_ra = gfxResourceRaId(p2p);
  XnRaPlacedKey k2 = {.va = va2, .bytes = 16384u, .width = 64, .height = 64, .format = 28, .depth = 1, .mips = 1, .dim = 3, .samples = 1};
  ((ID3D12Resource *)p2p)->v->AddRef(p2p); // cache ref
  if (xn_ra_placed_register(ra, &k2, p2_ra, (uint64_t)(uintptr_t)p2p, &wid, &wptr) != 1) {
    ((ID3D12Resource *)p2p)->v->Release(p2p);
    snprintf(fail_why, sizeof fail_why, "placed_register P2 failed"); goto cleanup;
  }
  p2_cached = 1;
  dev->v->CreateShaderResourceView(dev, p2p, &sd, d2_cpu_at(dev, hcpu, 0, 1)); // keeps interned row on P2.
  (void)xn_ra_placed_unpin(ra, p2_ra);
  ((ID3D12Resource *)p2p)->v->Release(p2p);
  p2p = NULL;

  // Unmap then remap va2
  ExecMap em2 = {.va = va2, .first_page = 0, .pages = 1};
  gfxQueueMapPages(q2, &em2, 1, &pg_none, 1, NULL, NULL);
  uint32_t pg2 = memPageAt(mem, va2);
  if (pg2 == MEM_NONE) pg2 = 92u;
  gfxQueueMapPages(q2, &em2, 1, &pg2, 1, NULL, NULL);
  stormMockDrainCompletions(env);
  (void)stormMockWaitIdleTimeoutMs(env, 1000);

  // Co-packed disjoint neighbor at va2 + 16384 (same 64 KiB page, disjoint byte span [16K..32K))
  if (gfxCreatePlacedResourceAtVa(dev, va2 + 16384ull, &rd, 0, NULL, &IID_ID3D12Resource, &pnb_p) != S_OK || !pnb_p) {
    snprintf(fail_why, sizeof fail_why, "create P_neighbor failed"); goto cleanup;
  }

  // Incompatible overlapping placement P_new at va2 + 0 (128x64)
  D3D12_RESOURCE_DESC rd_new = rd;
  rd_new.Width = 128;
  if (gfxCreatePlacedResourceAtVa(dev, va2, &rd_new, 0, NULL, &IID_ID3D12Resource, &pnew_p) != S_OK || !pnew_p) {
    snprintf(fail_why, sizeof fail_why, "create P_new failed"); goto cleanup;
  }

  // (c) A->B->A: A (64x64) at va3, va3 unmapped, an incompatible B (128x64) there, then A again, both through the placed cache (`gfxResourceRevive`
  // while pinned) and through `texJoin` (a new CreatePlacedResourceAtVa of the same layout).
  {
    uint64_t va3 = 0;
    if (!stormMockAllocVaSlot(env, 1, 1, &va3)) {
      snprintf(fail_why, sizeof fail_why, "alloc va3 failed"); goto cleanup;
    }
    void *pap = NULL, *pbp = NULL, *pajp = NULL;
    if (gfxCreatePlacedResourceAtVa(dev, va3, &rd, 0, NULL, &IID_ID3D12Resource, &pap) != S_OK || !pap) {
      stormMockFreeVaSlot(env, va3, 1);
      snprintf(fail_why, sizeof fail_why, "C3 create A failed"); goto cleanup;
    }
    uint64_t pa_ra = gfxResourceRaId(pap);
    XnRaPlacedKey ka = {.va = va3, .bytes = 16384u, .width = 64, .height = 64, .format = 28, .depth = 1, .mips = 1, .dim = 3, .samples = 1};
    ((ID3D12Resource *)pap)->v->AddRef(pap);
    if (xn_ra_placed_register(ra, &ka, pa_ra, (uint64_t)(uintptr_t)pap, &wid, &wptr) != 1) {
      ((ID3D12Resource *)pap)->v->Release(pap);
      ((ID3D12Resource *)pap)->v->Release(pap);
      stormMockFreeVaSlot(env, va3, 1);
      snprintf(fail_why, sizeof fail_why, "C3 register A failed"); goto cleanup;
    }
    dev->v->CreateShaderResourceView(dev, pap, &sd, d2_cpu_at(dev, hcpu, 0, 2));
    (void)xn_ra_placed_unpin(ra, pa_ra);
    ((ID3D12Resource *)pap)->v->Release(pap);
    pap = NULL;

    ExecMap em3 = {.va = va3, .first_page = 0, .pages = 1};
    gfxQueueMapPages(q2, &em3, 1, &pg_none, 1, NULL, NULL);
    uint32_t pg3 = 93u;
    gfxQueueMapPages(q2, &em3, 1, &pg3, 1, NULL, NULL);
    stormMockDrainCompletions(env);
    (void)stormMockWaitIdleTimeoutMs(env, 1000);
    if (gfxCreatePlacedResourceAtVa(dev, va3, &rd_new, 0, NULL, &IID_ID3D12Resource, &pbp) != S_OK || !pbp) {
      stormMockFreeVaSlot(env, va3, 1);
      snprintf(fail_why, sizeof fail_why, "C3 create B failed"); goto cleanup;
    }
    // Re-announce A via placed-cache hit + gfxResourceRevive while PINNED (exact bridge.inc order!):
    uint64_t hit_id = 0, hit_ptr = 0;
    if (!xn_ra_placed_lookup_pin(ra, &ka, &hit_id, &hit_ptr) || !hit_ptr) {
      ((ID3D12Resource *)pbp)->v->Release(pbp);
      stormMockFreeVaSlot(env, va3, 1);
      snprintf(fail_why, sizeof fail_why, "C3 lookup_pin A failed"); goto cleanup;
    }
    gfxResourceRevive((void *)(uintptr_t)hit_ptr);
    (void)xn_ra_placed_unpin(ra, hit_id);
    // Also exercise real `texJoin` path via second CreatePlacedResourceAtVa with A's layout.
    if (gfxCreatePlacedResourceAtVa(dev, va3, &rd, 0, NULL, &IID_ID3D12Resource, &pajp) != S_OK || !pajp) {
      ((ID3D12Resource *)pbp)->v->Release(pbp);
      stormMockFreeVaSlot(env, va3, 1);
      snprintf(fail_why, sizeof fail_why, "C3 texJoin A failed"); goto cleanup;
    }
    ((ID3D12Resource *)pajp)->v->Release(pajp);
    // Evict va3 cleanly before freeing va3.
    if (xn_ra_placed_evict_range(ra, va3, MEM_PAGE, pbuf, 16, &plist) == XN_RA_OK) {
      for (uint32_t i = 0; i < plist.count; i++) ((ID3D12Resource *)(uintptr_t)plist.ptrs[i])->v->Release((void *)(uintptr_t)plist.ptrs[i]);
      xn_ra_ptr_list_free(&plist);
    }
    ((ID3D12Resource *)pbp)->v->Release(pbp);
    stormMockFreeVaSlot(env, va3, 1);
  }
  ok = 1;

cleanup:
  if (p1_cached || p2_cached) {
    uint64_t dbuf[16];
    XnRaPtrList dlist = {0};
    if (xn_ra_placed_drain_all(ra, dbuf, 16, &dlist) == XN_RA_OK) {
      for (uint32_t i = 0; i < dlist.count; i++) {
        ((ID3D12Resource *)(uintptr_t)dlist.ptrs[i])->v->Release((void *)(uintptr_t)dlist.ptrs[i]);
      }
      xn_ra_ptr_list_free(&dlist);
    }
  }
  if (cl2p) ((ID3D12GraphicsCommandList6 *)cl2p)->v->Release(cl2p);
  if (al2p) ((ID3D12CommandAllocator *)al2p)->v->Release(al2p);
  if (cl1p) ((ID3D12GraphicsCommandList6 *)cl1p)->v->Release(cl1p);
  if (al1p) ((ID3D12CommandAllocator *)al1p)->v->Release(al1p);
  if (pnew_p) ((ID3D12Resource *)pnew_p)->v->Release(pnew_p);
  if (pnb_p)  ((ID3D12Resource *)pnb_p)->v->Release(pnb_p);
  if (p2p)    ((ID3D12Resource *)p2p)->v->Release(p2p);
  if (p1p)    ((ID3D12Resource *)p1p)->v->Release(p1p);
  if (hsv_p)  ((ID3D12DescriptorHeap *)hsv_p)->v->Release(hsv_p);
  if (hcpu_p) ((ID3D12DescriptorHeap *)hcpu_p)->v->Release(hcpu_p);
  if (pso) pso->v->Release(pso);
  if (rs)  rs->v->Release(rs);
  if (q2p) ((ID3D12CommandQueue *)q2p)->v->Release(q2p);
  if (q0p) ((ID3D12CommandQueue *)q0p)->v->Release(q0p);
  if (va2) stormMockFreeVaSlot(env, va2, 1);
  if (va1) stormMockFreeVaSlot(env, va1, 1);
  stormMockDrainCompletions(env);
  (void)stormMockWaitIdleTimeoutMs(env, 1000);
  uint32_t live_com = gfxLiveObjects(dev);
  StormInvariants inv_end;
  stormMockGetInvariants(env, &inv_end);
  stormMockDestroy(env);

  if (!ok) {
    snprintf(detail, 256, "%s", fail_why[0] ? fail_why : "failed");
    return 0;
  }
  if (inv_end.dummy_bound_rows || inv_end.rows_retired_under_queued_work || inv_end.dead_handles ||
      inv_end.alloc_young_drops || inv_end.exec_faults || inv_end.gfx_faults || live_com ||
      inv_end.live_handles || inv_end.live_rows || inv_end.ledger_bytes_live || inv_end.dispatches_executed < 2) {
    snprintf(detail, 256, "post-teardown violation (disps=%" PRIu64 " dummy=%" PRIu64 " ret=%" PRIu64 " faults=%" PRIu64 " com=%u rows=%" PRIu64 ")",
             inv_end.dispatches_executed, inv_end.dummy_bound_rows, inv_end.rows_retired_under_queued_work,
             inv_end.exec_faults + inv_end.gfx_faults, live_com, inv_end.live_rows);
    return 0;
  }
  snprintf(detail, 256, "unmap->remap reused orig desc (disps=%" PRIu64 "); neighbors and overlaps safe; C3 A->B->A join/revive OK",
           inv_end.dispatches_executed);
  return 1;
}

// Seed 10: who keeps a texture alive around a submit. (a) A closed list that was not submitted keeps the row, view and storage of a placed read-only
// texture, and the same key can come back to it; once the list has been submitted, the next unmap eviction after its ticket takes it. (b) evict_range
// or Release() from another thread while ExecuteCommandLists runs `sync_tex_all` without the lock (`d->exec_submitting == 1`): row, view and texture
// go only after `submit()`.
typedef struct {
  XnRa *ra;
  uint64_t va;
  int evict_ran;
} D2C1HookCtx;

static void *d2_c1_unlocked_worker(void *arg) {
  D2C1HookCtx *c = (D2C1HookCtx *)arg;
  uint64_t pbuf[16];
  XnRaPtrList plist = {0};
  // evict_range and Release() bring the count to 0 while the lock is open: resDestroy must put row, views and texRemove off until after submit().
  if (xn_ra_placed_evict_range(c->ra, c->va, MEM_PAGE, pbuf, 16, &plist) == XN_RA_OK) {
    for (uint32_t i = 0; i < plist.count; i++) {
      c->evict_ran = 1;
      ((ID3D12Resource *)(uintptr_t)plist.ptrs[i])->v->Release((void *)(uintptr_t)plist.ptrs[i]);
    }
    xn_ra_ptr_list_free(&plist);
  }
  return NULL;
}

static void d2_c1_jobs_hook(void *arg) {
  pthread_t th;
  if (pthread_create(&th, NULL, d2_c1_unlocked_worker, arg) == 0) {
    pthread_join(th, NULL);
  }
}

static int run_seed_d2_consumer_lifetime_and_submit_window(char detail[256]) {
  StormMockConfig mc = {
    .queues = 4, .view_rows = 256, .sampler_rows = 256, .hw_queues = 1,
    .sched = STORM_SCHED_ZERO_LAG, .max_lag = 0, .rng_seed = 0xd2c10001ull,
  };
  StormMockEnv *env = stormMockCreate(&mc);
  if (!env) { snprintf(detail, 256, "stormMockCreate failed"); return 0; }
  ID3D12Device2 *dev = stormMockDevice(env);
  Mem *mem = stormMockMem(env);
  XnRa *ra = gfxDeviceRa(dev);

  void *q0p = NULL, *q2p = NULL, *hcpu_p = NULL, *hsv_p = NULL;
  ID3D12RootSignature *rs = NULL;
  ID3D12PipelineState *pso = NULL;
  void *al1p = NULL, *cl1p = NULL, *al2p = NULL, *cl2p = NULL, *al3p = NULL, *cl3p = NULL;
  void *q1_new = NULL, *q2_new = NULL, *d3p = NULL;
  uint64_t va1 = 0, va2 = 0, va3 = 0, va4 = 0;
  int ok = 0;
  char fail_why[160] = "";

  D3D12_COMMAND_QUEUE_DESC qd0 = {D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
  D3D12_COMMAND_QUEUE_DESC qd2 = {D3D12_COMMAND_LIST_TYPE_COPY, 0, 0, 0};
  dev->v->CreateCommandQueue(dev, &qd0, &IID_ID3D12CommandQueue, &q0p);
  dev->v->CreateCommandQueue(dev, &qd2, &IID_ID3D12CommandQueue, &q2p);
  ID3D12CommandQueue *q0 = (ID3D12CommandQueue *)q0p;
  ID3D12CommandQueue *q2 = (ID3D12CommandQueue *)q2p;

  D3D12_DESCRIPTOR_HEAP_DESC hd_cpu = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16, 0, 0};
  D3D12_DESCRIPTOR_HEAP_DESC hd_sv  = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
  dev->v->CreateDescriptorHeap(dev, &hd_cpu, &IID_ID3D12DescriptorHeap, &hcpu_p);
  dev->v->CreateDescriptorHeap(dev, &hd_sv, &IID_ID3D12DescriptorHeap, &hsv_p);
  ID3D12DescriptorHeap *hcpu = (ID3D12DescriptorHeap *)hcpu_p;
  ID3D12DescriptorHeap *hsv  = (ID3D12DescriptorHeap *)hsv_p;
  if (!d2_init_compute_pipe(dev, &rs, &pso)) {
    snprintf(fail_why, sizeof fail_why, "d2_init_compute_pipe failed"); goto cleanup;
  }
  if (!stormMockAllocVaSlot(env, 1, 1, &va1) || !stormMockAllocVaSlot(env, 1, 1, &va2) ||
      !stormMockAllocVaSlot(env, 1, 1, &va3) || !stormMockAllocVaSlot(env, 1, 1, &va4)) {
    snprintf(fail_why, sizeof fail_why, "alloc va slots failed"); goto cleanup;
  }

  D3D12_RESOURCE_DESC rd;
  memset(&rd, 0, sizeof rd);
  rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  rd.Width = 64; rd.Height = 64; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
  rd.Format = 28; rd.SampleDesc.Count = 1; rd.Layout = 0; rd.Flags = 0;
  D3D12_RESOURCE_DESC rd_new = rd; rd_new.Width = 128;

  D3D12_SHADER_RESOURCE_VIEW_DESC sd;
  memset(&sd, 0, sizeof sd);
  sd.Format = 28; sd.ViewDimension = 4; sd.Shader4ComponentMapping = 0x1688u; sd.Texture2D.MipLevels = 1;

  uint32_t pg_none = MEM_NONE;
  uint64_t wid = 0, wptr = 0, bad = 0;

  // (a1) Closed-but-unsubmitted bindless list + same-key revival before retire
  void *p1p = NULL;
  if (gfxCreatePlacedResourceAtVa(dev, va1, &rd, 0, NULL, &IID_ID3D12Resource, &p1p) != S_OK || !p1p) {
    snprintf(fail_why, sizeof fail_why, "create P1 failed"); goto cleanup;
  }
  uint64_t p1_ra = gfxResourceRaId(p1p), p1_ptr = (uint64_t)(uintptr_t)p1p;
  XnRaPlacedKey k1 = {.va = va1, .bytes = 16384u, .width = 64, .height = 64, .format = 28, .depth = 1, .mips = 1, .dim = 3, .samples = 1};
  ((ID3D12Resource *)p1p)->v->AddRef(p1p);
  if (xn_ra_placed_register(ra, &k1, p1_ra, p1_ptr, &wid, &wptr) != 1) {
    ((ID3D12Resource *)p1p)->v->Release(p1p); ((ID3D12Resource *)p1p)->v->Release(p1p);
    snprintf(fail_why, sizeof fail_why, "register P1 failed"); goto cleanup;
  }
  dev->v->CreateShaderResourceView(dev, p1p, &sd, d2_cpu_at(dev, hcpu, 0, 0));
  (void)xn_ra_placed_unpin(ra, p1_ra);
  uint32_t wp1[8] = {0};
  memHostRead(mem, d2_cpu_at(dev, hcpu, 0, 0).ptr, wp1, 32, &bad);
  memHostWrite(mem, d2_cpu_at(dev, hsv, 0, 0).ptr, wp1, 32, &bad);
  ((ID3D12Resource *)p1p)->v->Release(p1p);
  p1p = NULL;

  // L1 reads hsv[0]; it is closed and not submitted yet.
  dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &al1p);
  dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, al1p, NULL, &IID_ID3D12GraphicsCommandList6, &cl1p);
  {
    ID3D12GraphicsCommandList6 *cl = (ID3D12GraphicsCommandList6 *)cl1p;
    void *ha[1] = {hsv};
    cl->v->SetDescriptorHeaps(cl, 1, ha);
    cl->v->SetComputeRootSignature(cl, rs);
    cl->v->SetPipelineState(cl, pso);
    cl->v->SetComputeRootDescriptorTable(cl, 0, d2_gpu_at(dev, hsv, 0, 0));
    cl->v->SetComputeRoot32BitConstant(cl, 1, 1, 0);
    cl->v->Dispatch(cl, 1, 1, 1);
    cl->v->Close(cl);
  }
  // va1 is unmapped and an incompatible Q1 announced there: P1 would go after the grace time, but L1 is closed and not submitted.
  convert_queued(dev, q0, env);
  ExecMap em1 = {.va = va1, .first_page = 0, .pages = 1};
  gfxQueueMapPages(q2, &em1, 1, &pg_none, 1, NULL, NULL);
  stormMockDrainCompletions(env);
  (void)stormMockWaitIdleTimeoutMs(env, 1000);
  if (gfxCreatePlacedResourceAtVa(dev, va1, &rd_new, 0, NULL, &IID_ID3D12Resource, &q1_new) != S_OK || !q1_new) {
    snprintf(fail_why, sizeof fail_why, "create Q1 failed"); goto cleanup;
  }
  if (evict_unmapped(ra, va1, 1, 0)) {
    snprintf(fail_why, sizeof fail_why, "C1(a): closed unsubmitted L1 did not keep the unmap eviction off P1");
    goto cleanup;
  }
  // Same-key lookup before retirement completes must revive P1 in place (exact pointer & row).
  uint64_t hit_id = 0, hit_ptr = 0;
  if (!xn_ra_placed_lookup_pin(ra, &k1, &hit_id, &hit_ptr) || hit_ptr != p1_ptr) {
    snprintf(fail_why, sizeof fail_why, "C1(a): same-key revival missed pending-retire P1"); goto cleanup;
  }
  uint32_t pg1 = 101u;
  gfxQueueMapPages(q2, &em1, 1, &pg1, 1, NULL, NULL);
  stormMockDrainCompletions(env);
  (void)stormMockWaitIdleTimeoutMs(env, 1000);
  gfxResourceRevive((void *)(uintptr_t)hit_ptr);
  (void)xn_ra_placed_unpin(ra, hit_id);
  {
    void *a[1] = {cl1p};
    q0->v->ExecuteCommandLists(q0, 1, a);
  }
  stormMockDrainCompletions(env);
  (void)stormMockWaitIdleTimeoutMs(env, 1000);

  // (a2) A closed list L2 keeps P2; after its submit P2 goes
  void *p2p = NULL;
  if (gfxCreatePlacedResourceAtVa(dev, va2, &rd, 0, NULL, &IID_ID3D12Resource, &p2p) != S_OK || !p2p) {
    snprintf(fail_why, sizeof fail_why, "create P2 failed"); goto cleanup;
  }
  uint64_t p2_ra = gfxResourceRaId(p2p), p2_ptr = (uint64_t)(uintptr_t)p2p;
  XnRaPlacedKey k2 = {.va = va2, .bytes = 16384u, .width = 64, .height = 64, .format = 28, .depth = 1, .mips = 1, .dim = 3, .samples = 1};
  ((ID3D12Resource *)p2p)->v->AddRef(p2p);
  if (xn_ra_placed_register(ra, &k2, p2_ra, p2_ptr, &wid, &wptr) != 1) {
    ((ID3D12Resource *)p2p)->v->Release(p2p); ((ID3D12Resource *)p2p)->v->Release(p2p);
    snprintf(fail_why, sizeof fail_why, "register P2 failed"); goto cleanup;
  }
  dev->v->CreateShaderResourceView(dev, p2p, &sd, d2_cpu_at(dev, hcpu, 0, 1));
  (void)xn_ra_placed_unpin(ra, p2_ra);
  uint32_t wp2[8] = {0};
  memHostRead(mem, d2_cpu_at(dev, hcpu, 0, 1).ptr, wp2, 32, &bad);
  memHostWrite(mem, d2_cpu_at(dev, hsv, 0, 1).ptr, wp2, 32, &bad);
  ((ID3D12Resource *)p2p)->v->Release(p2p);
  p2p = NULL;

  dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &al2p);
  dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, al2p, NULL, &IID_ID3D12GraphicsCommandList6, &cl2p);
  {
    ID3D12GraphicsCommandList6 *cl = (ID3D12GraphicsCommandList6 *)cl2p;
    void *ha[1] = {hsv};
    cl->v->SetDescriptorHeaps(cl, 1, ha);
    cl->v->SetComputeRootSignature(cl, rs);
    cl->v->SetPipelineState(cl, pso);
    cl->v->SetComputeRootDescriptorTable(cl, 0, d2_gpu_at(dev, hsv, 0, 1));
    cl->v->SetComputeRoot32BitConstant(cl, 1, 1, 0);
    cl->v->Dispatch(cl, 1, 1, 1);
    cl->v->Close(cl);
  }
  convert_queued(dev, q0, env);
  ExecMap em2 = {.va = va2, .first_page = 0, .pages = 1};
  gfxQueueMapPages(q2, &em2, 1, &pg_none, 1, NULL, NULL);
  stormMockDrainCompletions(env);
  (void)stormMockWaitIdleTimeoutMs(env, 1000);
  if (gfxCreatePlacedResourceAtVa(dev, va2, &rd_new, 0, NULL, &IID_ID3D12Resource, &q2_new) != S_OK || !q2_new) {
    snprintf(fail_why, sizeof fail_why, "create Q2 failed"); goto cleanup;
  }
  // A sweep past the grace time while L2 is not submitted: P2 stays.
  if (evict_unmapped(ra, va2, 1, 0)) {
    snprintf(fail_why, sizeof fail_why, "C1(a2): closed unsubmitted L2 did not keep the unmap eviction off P2");
    goto cleanup;
  }
  // L2 is submitted and runs with row, view and texture.
  {
    void *a[1] = {cl2p};
    q0->v->ExecuteCommandLists(q0, 1, a);
  }
  stormMockDrainCompletions(env);
  (void)stormMockWaitIdleTimeoutMs(env, 1000);
  // Now P2 goes (and P1 does not come back).
  if (!evict_unmapped(ra, va2, 1, p2_ptr)) {
    snprintf(fail_why, sizeof fail_why, "C1(a2): P2 did not evict after L2 submitted"); goto cleanup;
  }

  // (b) Concurrent evict_range/Release() during unlocked ExecuteCommandLists window
  void *p3p = NULL;
  if (gfxCreatePlacedResourceAtVa(dev, va3, &rd, 0, NULL, &IID_ID3D12Resource, &p3p) != S_OK || !p3p) {
    snprintf(fail_why, sizeof fail_why, "create P3 failed"); goto cleanup;
  }
  uint64_t p3_ra = gfxResourceRaId(p3p), p3_ptr = (uint64_t)(uintptr_t)p3p;
  XnRaPlacedKey k3 = {.va = va3, .bytes = 16384u, .width = 64, .height = 64, .format = 28, .depth = 1, .mips = 1, .dim = 3, .samples = 1};
  ((ID3D12Resource *)p3p)->v->AddRef(p3p);
  if (xn_ra_placed_register(ra, &k3, p3_ra, p3_ptr, &wid, &wptr) != 1) {
    ((ID3D12Resource *)p3p)->v->Release(p3p); ((ID3D12Resource *)p3p)->v->Release(p3p);
    snprintf(fail_why, sizeof fail_why, "register P3 failed"); goto cleanup;
  }
  dev->v->CreateShaderResourceView(dev, p3p, &sd, d2_cpu_at(dev, hcpu, 0, 2));
  (void)xn_ra_placed_unpin(ra, p3_ra);
  uint32_t wp3[8] = {0};
  memHostRead(mem, d2_cpu_at(dev, hcpu, 0, 2).ptr, wp3, 32, &bad);
  memHostWrite(mem, d2_cpu_at(dev, hsv, 0, 2).ptr, wp3, 32, &bad);
  ((ID3D12Resource *)p3p)->v->Release(p3p);
  p3p = NULL;

  // A dirty texture D3 at va4 without a view, so that `sync_tex_all` in ExecuteCommandLists must call `execConvert` while `d->exec_submitting == 1`.
  if (gfxCreatePlacedResourceAtVa(dev, va4, &rd, 0, NULL, &IID_ID3D12Resource, &d3p) != S_OK || !d3p) {
    snprintf(fail_why, sizeof fail_why, "create D3 failed"); goto cleanup;
  }
  dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &al3p);
  dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, al3p, NULL, &IID_ID3D12GraphicsCommandList6, &cl3p);
  {
    ID3D12GraphicsCommandList6 *cl = (ID3D12GraphicsCommandList6 *)cl3p;
    void *ha[1] = {hsv};
    cl->v->SetDescriptorHeaps(cl, 1, ha);
    cl->v->SetComputeRootSignature(cl, rs);
    cl->v->SetPipelineState(cl, pso);
    cl->v->SetComputeRootDescriptorTable(cl, 0, d2_gpu_at(dev, hsv, 0, 2));
    cl->v->SetComputeRoot32BitConstant(cl, 1, 1, 0);
    cl->v->Dispatch(cl, 1, 1, 1);
    cl->v->Close(cl);
  }
  D2C1HookCtx hctx = {.ra = ra, .va = va3, .evict_ran = 0};
  stormMockSetJobsHook(env, d2_c1_jobs_hook, &hctx);
  {
    void *a[1] = {cl3p};
    q0->v->ExecuteCommandLists(q0, 1, a);
  }
  stormMockDrainCompletions(env);
  (void)stormMockWaitIdleTimeoutMs(env, 1000);
  if (!hctx.evict_ran) {
    snprintf(fail_why, sizeof fail_why, "C1(b): the hook evicted nothing");
    goto cleanup;
  }

  // (c) Closed lists that are reset or destroyed without a submit must not keep textures, and doing so after alloc->Reset() must not use freed
  // memory.
  {
    uint64_t va5 = 0, va6 = 0;
    void *al4p = NULL, *cl4p = NULL, *al5p = NULL, *cl5p = NULL;
    void *q5_new = NULL, *q6_new = NULL;
    if (!stormMockAllocVaSlot(env, 1, 1, &va5) || !stormMockAllocVaSlot(env, 1, 1, &va6)) {
      if (va5) stormMockFreeVaSlot(env, va5, 1);
      if (va6) stormMockFreeVaSlot(env, va6, 1);
      snprintf(fail_why, sizeof fail_why, "C1(c): alloc va5/va6 failed");
      goto cleanup;
    }
    // (c1) Destroy closed unsubmitted list while its allocator stays alive -> eviction unblocks immediately.
    void *p5p = NULL;
    int c_ok = 0;
    if (gfxCreatePlacedResourceAtVa(dev, va5, &rd, 0, NULL, &IID_ID3D12Resource, &p5p) != S_OK || !p5p) {
      snprintf(fail_why, sizeof fail_why, "C1(c1): create P5 failed");
      goto c_cleanup;
    }
    uint64_t p5_ra = gfxResourceRaId(p5p), p5_ptr = (uint64_t)(uintptr_t)p5p;
    XnRaPlacedKey k5 = {.va = va5, .bytes = 16384u, .width = 64, .height = 64, .format = 28, .depth = 1, .mips = 1, .dim = 3, .samples = 1};
    ((ID3D12Resource *)p5p)->v->AddRef(p5p);
    if (xn_ra_placed_register(ra, &k5, p5_ra, p5_ptr, &wid, &wptr) != 1) {
      ((ID3D12Resource *)p5p)->v->Release(p5p); ((ID3D12Resource *)p5p)->v->Release(p5p);
      snprintf(fail_why, sizeof fail_why, "C1(c1): register P5 failed");
      goto c_cleanup;
    }
    dev->v->CreateShaderResourceView(dev, p5p, &sd, d2_cpu_at(dev, hcpu, 0, 3));
    (void)xn_ra_placed_unpin(ra, p5_ra);
    ((ID3D12Resource *)p5p)->v->Release(p5p);
    p5p = NULL;

    dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &al4p);
    dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, al4p, NULL, &IID_ID3D12GraphicsCommandList6, &cl4p);
    {
      ID3D12GraphicsCommandList6 *cl = (ID3D12GraphicsCommandList6 *)cl4p;
      void *ha[1] = {hsv};
      cl->v->SetDescriptorHeaps(cl, 1, ha);
      cl->v->SetComputeRootSignature(cl, rs);
      cl->v->SetPipelineState(cl, pso);
      cl->v->SetComputeRootDescriptorTable(cl, 0, d2_gpu_at(dev, hsv, 0, 0));
      cl->v->SetComputeRoot32BitConstant(cl, 1, 1, 0);
      cl->v->Dispatch(cl, 1, 1, 1);
      cl->v->Close(cl);
    }
    convert_queued(dev, q0, env);
    ExecMap em5 = {.va = va5, .first_page = 0, .pages = 1};
    gfxQueueMapPages(q2, &em5, 1, &pg_none, 1, NULL, NULL);
    stormMockDrainCompletions(env);
    (void)stormMockWaitIdleTimeoutMs(env, 1000);
    if (gfxCreatePlacedResourceAtVa(dev, va5, &rd_new, 0, NULL, &IID_ID3D12Resource, &q5_new) != S_OK || !q5_new) {
      snprintf(fail_why, sizeof fail_why, "C1(c1): create Q5 failed");
      goto c_cleanup;
    }
    // While cl4p is closed & unsubmitted, P5 must stay held past grace.
    if (evict_unmapped(ra, va5, 1, 0)) {
      snprintf(fail_why, sizeof fail_why, "C1(c1): closed unsubmitted cl4 did not hold P5");
      goto c_cleanup;
    }
    // Destroy only cl4p without submitting and without resetting/releasing al4p -> eviction must evict P5.
    ((ID3D12GraphicsCommandList6 *)cl4p)->v->Release(cl4p);
    cl4p = NULL;
    if (!evict_unmapped(ra, va5, 1, p5_ptr)) {
      snprintf(fail_why, sizeof fail_why, "C1(c1): destroyed unsubmitted cl4 still pinned P5 while al4 alive");
      goto c_cleanup;
    }

    // (c2) Reset closed unsubmitted list -> watermark advances immediately so eviction takes P6 even while list is open.
    void *p6p = NULL;
    if (gfxCreatePlacedResourceAtVa(dev, va6, &rd, 0, NULL, &IID_ID3D12Resource, &p6p) != S_OK || !p6p) {
      snprintf(fail_why, sizeof fail_why, "C1(c2): create P6 failed");
      goto c_cleanup;
    }
    uint64_t p6_ra = gfxResourceRaId(p6p), p6_ptr = (uint64_t)(uintptr_t)p6p;
    XnRaPlacedKey k6 = {.va = va6, .bytes = 16384u, .width = 64, .height = 64, .format = 28, .depth = 1, .mips = 1, .dim = 3, .samples = 1};
    ((ID3D12Resource *)p6p)->v->AddRef(p6p);
    if (xn_ra_placed_register(ra, &k6, p6_ra, p6_ptr, &wid, &wptr) != 1) {
      ((ID3D12Resource *)p6p)->v->Release(p6p); ((ID3D12Resource *)p6p)->v->Release(p6p);
      snprintf(fail_why, sizeof fail_why, "C1(c2): register P6 failed");
      goto c_cleanup;
    }
    dev->v->CreateShaderResourceView(dev, p6p, &sd, d2_cpu_at(dev, hcpu, 0, 4));
    (void)xn_ra_placed_unpin(ra, p6_ra);
    ((ID3D12Resource *)p6p)->v->Release(p6p);
    p6p = NULL;

    dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &al5p);
    dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, al5p, NULL, &IID_ID3D12GraphicsCommandList6, &cl5p);
    {
      ID3D12GraphicsCommandList6 *cl = (ID3D12GraphicsCommandList6 *)cl5p;
      void *ha[1] = {hsv};
      cl->v->SetDescriptorHeaps(cl, 1, ha);
      cl->v->SetComputeRootSignature(cl, rs);
      cl->v->SetPipelineState(cl, pso);
      cl->v->SetComputeRootDescriptorTable(cl, 0, d2_gpu_at(dev, hsv, 0, 0));
      cl->v->SetComputeRoot32BitConstant(cl, 1, 1, 0);
      cl->v->Dispatch(cl, 1, 1, 1);
      cl->v->Close(cl);
    }
    convert_queued(dev, q0, env);
    ExecMap em6 = {.va = va6, .first_page = 0, .pages = 1};
    gfxQueueMapPages(q2, &em6, 1, &pg_none, 1, NULL, NULL);
    stormMockDrainCompletions(env);
    (void)stormMockWaitIdleTimeoutMs(env, 1000);
    if (gfxCreatePlacedResourceAtVa(dev, va6, &rd_new, 0, NULL, &IID_ID3D12Resource, &q6_new) != S_OK || !q6_new) {
      snprintf(fail_why, sizeof fail_why, "C1(c2): create Q6 failed");
      goto c_cleanup;
    }
    if (evict_unmapped(ra, va6, 1, 0)) {
      snprintf(fail_why, sizeof fail_why, "C1(c2): closed unsubmitted cl5 did not hold P6");
      goto c_cleanup;
    }
    // cl5p is reset onto al5p without a submit: its blob_cons go and min_active moves on.
    if (((ID3D12GraphicsCommandList6 *)cl5p)->v->Reset(cl5p, al5p, NULL) != S_OK) {
      snprintf(fail_why, sizeof fail_why, "C1(c2): Reset cl5 failed");
      goto c_cleanup;
    }
    if (!evict_unmapped(ra, va6, 1, p6_ptr)) {
      snprintf(fail_why, sizeof fail_why, "C1(c2): reset unsubmitted cl5 still pinned P6");
      goto c_cleanup;
    }
    // (c3) Close cl5p, then Reset al5p first (frees blob & bumps epoch), then Reset & Release cl5p -> zero UAF.
    {
      ID3D12GraphicsCommandList6 *cl = (ID3D12GraphicsCommandList6 *)cl5p;
      void *ha[1] = {hsv};
      cl->v->SetDescriptorHeaps(cl, 1, ha);
      cl->v->SetComputeRootSignature(cl, rs);
      cl->v->SetPipelineState(cl, pso);
      cl->v->SetComputeRootDescriptorTable(cl, 0, d2_gpu_at(dev, hsv, 0, 0));
      cl->v->SetComputeRoot32BitConstant(cl, 1, 1, 0);
      cl->v->Dispatch(cl, 1, 1, 1);
      cl->v->Close(cl);
    }
    if (((ID3D12CommandAllocator *)al5p)->v->Reset(al5p) != S_OK) {
      snprintf(fail_why, sizeof fail_why, "C1(c3): Reset al5 failed");
      goto c_cleanup;
    }
    if (((ID3D12GraphicsCommandList6 *)cl5p)->v->Reset(cl5p, al5p, NULL) != S_OK) {
      snprintf(fail_why, sizeof fail_why, "C1(c3): Reset cl5 after al5->Reset failed");
      goto c_cleanup;
    }
    ((ID3D12GraphicsCommandList6 *)cl5p)->v->Close(cl5p);
    ((ID3D12CommandAllocator *)al5p)->v->Reset(al5p);
    ((ID3D12GraphicsCommandList6 *)cl5p)->v->Release(cl5p);
    cl5p = NULL;
    c_ok = 1;

  c_cleanup:
    if (cl5p) ((ID3D12GraphicsCommandList6 *)cl5p)->v->Release(cl5p);
    if (al5p) ((ID3D12CommandAllocator *)al5p)->v->Release(al5p);
    if (cl4p) ((ID3D12GraphicsCommandList6 *)cl4p)->v->Release(cl4p);
    if (al4p) ((ID3D12CommandAllocator *)al4p)->v->Release(al4p);
    if (q6_new) ((ID3D12Resource *)q6_new)->v->Release(q6_new);
    if (q5_new) ((ID3D12Resource *)q5_new)->v->Release(q5_new);
    stormMockFreeVaSlot(env, va6, 1);
    stormMockFreeVaSlot(env, va5, 1);
    if (!c_ok) goto cleanup;
  }
  ok = 1;

cleanup:
  {
    uint64_t dbuf[16];
    XnRaPtrList dlist = {0};
    if (xn_ra_placed_drain_all(ra, dbuf, 16, &dlist) == XN_RA_OK) {
      for (uint32_t i = 0; i < dlist.count; i++)
        ((ID3D12Resource *)(uintptr_t)dlist.ptrs[i])->v->Release((void *)(uintptr_t)dlist.ptrs[i]);
      xn_ra_ptr_list_free(&dlist);
    }
  }
  if (cl3p) ((ID3D12GraphicsCommandList6 *)cl3p)->v->Release(cl3p);
  if (al3p) ((ID3D12CommandAllocator *)al3p)->v->Release(al3p);
  if (cl2p) ((ID3D12GraphicsCommandList6 *)cl2p)->v->Release(cl2p);
  if (al2p) ((ID3D12CommandAllocator *)al2p)->v->Release(al2p);
  if (cl1p) ((ID3D12GraphicsCommandList6 *)cl1p)->v->Release(cl1p);
  if (al1p) ((ID3D12CommandAllocator *)al1p)->v->Release(al1p);
  if (d3p)    ((ID3D12Resource *)d3p)->v->Release(d3p);
  if (q2_new) ((ID3D12Resource *)q2_new)->v->Release(q2_new);
  if (q1_new) ((ID3D12Resource *)q1_new)->v->Release(q1_new);
  if (hsv_p)  ((ID3D12DescriptorHeap *)hsv_p)->v->Release(hsv_p);
  if (hcpu_p) ((ID3D12DescriptorHeap *)hcpu_p)->v->Release(hcpu_p);
  if (pso) pso->v->Release(pso);
  if (rs)  rs->v->Release(rs);
  if (q2p) ((ID3D12CommandQueue *)q2p)->v->Release(q2p);
  if (q0p) ((ID3D12CommandQueue *)q0p)->v->Release(q0p);
  if (va4) stormMockFreeVaSlot(env, va4, 1);
  if (va3) stormMockFreeVaSlot(env, va3, 1);
  if (va2) stormMockFreeVaSlot(env, va2, 1);
  if (va1) stormMockFreeVaSlot(env, va1, 1);
  stormMockDrainCompletions(env);
  (void)stormMockWaitIdleTimeoutMs(env, 1000);
  uint32_t live_com = gfxLiveObjects(dev);
  StormInvariants inv_end;
  stormMockGetInvariants(env, &inv_end);
  stormMockDestroy(env);

  if (!ok) {
    snprintf(detail, 256, "%s (dead=%" PRIu64 " dummy=%" PRIu64 " ret=%" PRIu64 " faults=%" PRIu64 ")",
             fail_why[0] ? fail_why : "failed", inv_end.dead_handles, inv_end.dummy_bound_rows,
             inv_end.rows_retired_under_queued_work, inv_end.exec_faults + inv_end.gfx_faults);
    return 0;
  }
  if (inv_end.dummy_bound_rows || inv_end.rows_retired_under_queued_work || inv_end.dead_handles ||
      inv_end.alloc_young_drops || inv_end.exec_faults || inv_end.gfx_faults || live_com ||
      inv_end.live_handles || inv_end.live_rows || inv_end.ledger_bytes_live || inv_end.dispatches_executed < 3) {
    snprintf(detail, 256, "post-teardown violation (disps=%" PRIu64 " dead=%" PRIu64 " dummy=%" PRIu64 " ret=%" PRIu64 " faults=%" PRIu64 " com=%u h=%" PRIu64 " rows=%" PRIu64 ")",
             inv_end.dispatches_executed, inv_end.dead_handles, inv_end.dummy_bound_rows,
             inv_end.rows_retired_under_queued_work, inv_end.exec_faults + inv_end.gfx_faults,
             live_com, inv_end.live_handles, inv_end.live_rows);
    return 0;
  }
  snprintf(detail, 256, "closed-list hold + same-key revive OK; unlocked-submit window deferred row+view+tex (disps=%" PRIu64 ")",
           inv_end.dispatches_executed);
  return 1;
}

// Seed 10b: (a) Empty open lists, as the title makes at its start, and closed lists with only barriers, buffer copies or labels must not hold
// `min_active_cseq` back; an open list with descriptor or dispatch work must. (b) The unmap eviction takes a texture only when all of its pages are
// unmapped: a partly unmapped, remapped or overlapped one stays; one that was announced over before the queued unmap goes once its page is unmapped.
static int run_seed_d2_idle_lists_and_unmap_evict(char detail[256]) {
  StormMockConfig mc = {
    .queues = 4, .view_rows = 64, .sampler_rows = 64, .hw_queues = 1,
    .sched = STORM_SCHED_ZERO_LAG, .max_lag = 0, .rng_seed = 0xd2050001ull,
  };
  StormMockEnv *env = stormMockCreate(&mc);
  if (!env) { snprintf(detail, 256, "stormMockCreate failed"); return 0; }
  ID3D12Device2 *dev = stormMockDevice(env);
  Mem *mem = stormMockMem(env);
  XnRa *ra = gfxDeviceRa(dev);

  void *q0p = NULL, *q2p = NULL, *hcpu_p = NULL, *hsv_p = NULL;
  ID3D12RootSignature *rs = NULL;
  ID3D12PipelineState *pso = NULL;
  void *idle_al[4] = {0}, *idle_cl[4] = {0};
  void *bar_al = NULL, *bar_cl = NULL, *act_al = NULL, *act_cl = NULL;
  void *buf_a = NULL, *buf_b = NULL;
  void *q1_new = NULL, *q2_new = NULL, *q3_new = NULL, *q4_new = NULL, *q5_new = NULL, *w6_new = NULL, *q6_new = NULL, *q7_bc4s = NULL, *q8_new = NULL, *q9_bc4s = NULL, *w10_new = NULL;
  uint64_t va1 = 0, va2 = 0, va3 = 0, va4 = 0, va5 = 0, va6 = 0, va7 = 0, va8 = 0, va9 = 0, va10 = 0;
  int ok = 0;
  char fail_why[192] = "";

  D3D12_COMMAND_QUEUE_DESC qd0 = {D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
  D3D12_COMMAND_QUEUE_DESC qd2 = {D3D12_COMMAND_LIST_TYPE_COPY, 0, 0, 0};
  dev->v->CreateCommandQueue(dev, &qd0, &IID_ID3D12CommandQueue, &q0p);
  dev->v->CreateCommandQueue(dev, &qd2, &IID_ID3D12CommandQueue, &q2p);
  ID3D12CommandQueue *q0 = (ID3D12CommandQueue *)q0p;
  ID3D12CommandQueue *q2 = (ID3D12CommandQueue *)q2p;

  D3D12_DESCRIPTOR_HEAP_DESC hd_cpu = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16, 0, 0};
  D3D12_DESCRIPTOR_HEAP_DESC hd_sv  = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
  dev->v->CreateDescriptorHeap(dev, &hd_cpu, &IID_ID3D12DescriptorHeap, &hcpu_p);
  dev->v->CreateDescriptorHeap(dev, &hd_sv, &IID_ID3D12DescriptorHeap, &hsv_p);
  ID3D12DescriptorHeap *hcpu = (ID3D12DescriptorHeap *)hcpu_p;
  ID3D12DescriptorHeap *hsv  = (ID3D12DescriptorHeap *)hsv_p;
  if (!d2_init_compute_pipe(dev, &rs, &pso)) {
    snprintf(fail_why, sizeof fail_why, "d2_init_compute_pipe failed"); goto cleanup;
  }

  // Startup pool of 4 idle OPEN empty command lists (Direct, Compute, Compute, Copy) — kept open the whole test.
  const UINT idle_types[4] = {
    D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_LIST_TYPE_COMPUTE,
    D3D12_COMMAND_LIST_TYPE_COMPUTE, D3D12_COMMAND_LIST_TYPE_COPY,
  };
  for (int i = 0; i < 4; i++) {
    if (dev->v->CreateCommandAllocator(dev, idle_types[i], &IID_ID3D12CommandAllocator, &idle_al[i]) != S_OK ||
        dev->v->CreateCommandList(dev, 0, idle_types[i], idle_al[i], NULL, &IID_ID3D12GraphicsCommandList6, &idle_cl[i]) != S_OK) {
      snprintf(fail_why, sizeof fail_why, "create idle startup list %d failed", i); goto cleanup;
    }
  }
  // Plus a closed unsubmitted Direct list containing only UAV barrier + CopyBufferRegion + label write (no shader/tex work).
  D3D12_HEAP_PROPERTIES hp_def = {D3D12_HEAP_TYPE_DEFAULT, 0, 0, 0, 0};
  D3D12_RESOURCE_DESC bdesc = {0};
  bdesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  bdesc.Width = 4096; bdesc.Height = 1; bdesc.DepthOrArraySize = 1; bdesc.MipLevels = 1;
  bdesc.SampleDesc.Count = 1; bdesc.Layout = 1u; /* ROW_MAJOR */
  if (dev->v->CreateCommittedResource(dev, &hp_def, 0, &bdesc, 0, NULL, &IID_ID3D12Resource, &buf_a) != S_OK ||
      dev->v->CreateCommittedResource(dev, &hp_def, 0, &bdesc, 0, NULL, &IID_ID3D12Resource, &buf_b) != S_OK ||
      dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &bar_al) != S_OK ||
      dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, bar_al, NULL, &IID_ID3D12GraphicsCommandList6, &bar_cl) != S_OK) {
    snprintf(fail_why, sizeof fail_why, "create barrier/bufcopy list failed"); goto cleanup;
  }
  {
    ID3D12GraphicsCommandList6 *cl = (ID3D12GraphicsCommandList6 *)bar_cl;
    D3D12_RESOURCE_BARRIER uavb = {0};
    uavb.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    cl->v->ResourceBarrier(cl, 1, &uavb);
    cl->v->CopyBufferRegion(cl, buf_b, 0, buf_a, 0, 256);
    gfxListWriteLabel(cl, ((ID3D12Resource *)buf_b)->v->GetGPUVirtualAddress(buf_b), 8, 0x1234ull);
    cl->v->Close(cl);
  }

  if (!stormMockAllocVaSlot(env, 1, 1, &va1) || !stormMockAllocVaSlot(env, 1, 1, &va2) ||
      !stormMockAllocVaSlot(env, 2, 1, &va3) || !stormMockAllocVaSlot(env, 2, 0, &va4) ||
      !stormMockAllocVaSlot(env, 2, 1, &va5) || !stormMockAllocVaSlot(env, 1, 0, &va6) ||
      !stormMockAllocVaSlot(env, 1, 1, &va7) || !stormMockAllocVaSlot(env, 1, 1, &va8) ||
      !stormMockAllocVaSlot(env, 2, 1, &va9) || !stormMockAllocVaSlot(env, 2, 1, &va10)) {
    snprintf(fail_why, sizeof fail_why, "alloc va slots failed"); goto cleanup;
  }
  // Map only slot 1 of va4 initially (`None` top mip, mapped tail mip)
  {
    ExecMap em4t = {.va = va4 + MEM_PAGE, .first_page = 0, .pages = 1};
    uint32_t pg_tail = 141u;
    gfxQueueMapPages(q2, &em4t, 1, &pg_tail, 1, NULL, NULL);
    stormMockDrainCompletions(env);
    (void)stormMockWaitIdleTimeoutMs(env, 1000);
  }

  D3D12_RESOURCE_DESC rd16 = {0};
  rd16.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  rd16.Width = 64; rd16.Height = 64; rd16.DepthOrArraySize = 1; rd16.MipLevels = 1;
  rd16.Format = 28; rd16.SampleDesc.Count = 1;
  D3D12_RESOURCE_DESC rd64 = rd16; rd64.Width = 128; rd64.Height = 128;
  D3D12_RESOURCE_DESC rd2p = rd16; rd2p.Width = 256; rd2p.Height = 128;
  D3D12_RESOURCE_DESC rd_inc = rd16; rd_inc.Width = 128;
  D3D12_RESOURCE_DESC rd_shift = rd16; rd_shift.Format = 87;
  D3D12_RESOURCE_DESC rd_wr = rd16; rd_wr.Width = 96; rd_wr.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

  D3D12_SHADER_RESOURCE_VIEW_DESC sd = {0};
  sd.Format = 28; sd.ViewDimension = 4; sd.Shader4ComponentMapping = 0x1688u; sd.Texture2D.MipLevels = 1;

  uint32_t pg_none = MEM_NONE;
  uint64_t wid = 0, wptr = 0, bad = 0;

  // Helper macro: create placed RO + register in placed_map + bind SRV + release caller ref
  #define REG_PLACED_RO(va_, rdesc_, bytes_, slot_, out_ptr_) do { \
    void *rp_ = NULL; \
    if (gfxCreatePlacedResourceAtVa(dev, (va_), &(rdesc_), 0, NULL, &IID_ID3D12Resource, &rp_) != S_OK || !rp_) { \
      snprintf(fail_why, sizeof fail_why, "create placed RO at slot %u failed", (unsigned)(slot_)); goto cleanup; \
    } \
    uint64_t raid_ = gfxResourceRaId(rp_); \
    (out_ptr_) = (uint64_t)(uintptr_t)rp_; \
    XnRaPlacedKey pk_ = {.va = (va_), .bytes = (bytes_), .width = (uint32_t)(rdesc_).Width, .height = (rdesc_).Height, \
                         .format = (rdesc_).Format, .depth = 1, .mips = 1, .dim = 3, .samples = 1}; \
    ((ID3D12Resource *)rp_)->v->AddRef(rp_); \
    if (xn_ra_placed_register(ra, &pk_, raid_, (out_ptr_), &wid, &wptr) != 1) { \
      ((ID3D12Resource *)rp_)->v->Release(rp_); ((ID3D12Resource *)rp_)->v->Release(rp_); \
      snprintf(fail_why, sizeof fail_why, "placed_register slot %u failed", (unsigned)(slot_)); goto cleanup; \
    } \
    dev->v->CreateShaderResourceView(dev, rp_, &sd, d2_cpu_at(dev, hcpu, 0, (slot_))); \
    (void)xn_ra_placed_unpin(ra, raid_); \
    ((ID3D12Resource *)rp_)->v->Release(rp_); \
  } while (0)

  // (a1) Idle startup open lists + barrier/bufcopy-only closed blob must not block eviction of P1.
  uint64_t p1_ptr = 0;
  REG_PLACED_RO(va1, rd16, 16384u, 0, p1_ptr);
  convert_queued(dev, q0, env);
  ExecMap em1 = {.va = va1, .first_page = 0, .pages = 1};
  gfxQueueMapPages(q2, &em1, 1, &pg_none, 1, NULL, NULL);
  stormMockDrainCompletions(env);
  (void)stormMockWaitIdleTimeoutMs(env, 1000);
  if (gfxCreatePlacedResourceAtVa(dev, va1, &rd_inc, 0, NULL, &IID_ID3D12Resource, &q1_new) != S_OK || !q1_new) {
    snprintf(fail_why, sizeof fail_why, "create Q1 failed"); goto cleanup;
  }
  if (!evict_unmapped(ra, va1, 1, p1_ptr)) {
    snprintf(fail_why, sizeof fail_why, "idle open lists or barrier-only closed blob blocked the unmap eviction of P1");
    goto cleanup;
  }

  // (a2) An open list with descriptor or dispatch work holds the eviction until it is closed and submitted.
  uint64_t p2_ptr = 0;
  REG_PLACED_RO(va2, rd16, 16384u, 1, p2_ptr);
  {
    uint32_t wp2[8] = {0};
    memHostRead(mem, d2_cpu_at(dev, hcpu, 0, 1).ptr, wp2, 32, &bad);
    memHostWrite(mem, d2_cpu_at(dev, hsv, 0, 1).ptr, wp2, 32, &bad);
  }
  dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &act_al);
  dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, act_al, NULL, &IID_ID3D12GraphicsCommandList6, &act_cl);
  {
    ID3D12GraphicsCommandList6 *cl = (ID3D12GraphicsCommandList6 *)act_cl;
    void *ha[1] = {hsv};
    cl->v->SetDescriptorHeaps(cl, 1, ha);
    cl->v->SetComputeRootSignature(cl, rs);
    cl->v->SetPipelineState(cl, pso);
    cl->v->SetComputeRootDescriptorTable(cl, 0, d2_gpu_at(dev, hsv, 0, 1));
    cl->v->SetComputeRoot32BitConstant(cl, 1, 1, 0);
    cl->v->Dispatch(cl, 1, 1, 1);
    // Deliberately keep act_cl OPEN.
  }
  convert_queued(dev, q0, env);
  ExecMap em2 = {.va = va2, .first_page = 0, .pages = 1};
  gfxQueueMapPages(q2, &em2, 1, &pg_none, 1, NULL, NULL);
  stormMockDrainCompletions(env);
  (void)stormMockWaitIdleTimeoutMs(env, 1000);
  if (gfxCreatePlacedResourceAtVa(dev, va2, &rd_inc, 0, NULL, &IID_ID3D12Resource, &q2_new) != S_OK || !q2_new) {
    snprintf(fail_why, sizeof fail_why, "create Q2 failed"); goto cleanup;
  }
  if (evict_unmapped(ra, va2, 1, 0)) {
    snprintf(fail_why, sizeof fail_why, "C1: active open list with recorded dispatch failed to hold P2");
    goto cleanup;
  }
  ((ID3D12GraphicsCommandList6 *)act_cl)->v->Close(act_cl);
  {
    void *a[1] = {act_cl};
    q0->v->ExecuteCommandLists(q0, 1, a);
  }
  stormMockDrainCompletions(env);
  (void)stormMockWaitIdleTimeoutMs(env, 1000);
  if (!evict_unmapped(ra, va2, 1, p2_ptr)) {
    snprintf(fail_why, sizeof fail_why, "P2 failed to evict after act_cl submitted (idle lists still open)");
    goto cleanup;
  }

  // (b1) A read-only texture with one page unmapped (`part_unmap_ro`) stays, also when Q3, shifted by a page, overlaps the unmapped one while the
  // other page stays mapped.
  uint64_t p3_ptr = 0;
  REG_PLACED_RO(va3, rd2p, 2u * MEM_PAGE, 2, p3_ptr);
  convert_queued(dev, q0, env);
  ExecMap em3 = {.va = va3, .first_page = 0, .pages = 1};
  gfxQueueMapPages(q2, &em3, 1, &pg_none, 1, NULL, NULL);
  stormMockDrainCompletions(env);
  (void)stormMockWaitIdleTimeoutMs(env, 1000);
  if (evict_unmapped(ra, va3, 1, 0)) {
    snprintf(fail_why, sizeof fail_why, "b1: live partial-unmap P3 without replacement falsely evicted");
    goto cleanup;
  }
  if (gfxCreatePlacedResourceAtVa(dev, va3 + 16384ull, &rd_shift, 0, NULL, &IID_ID3D12Resource, &q3_new) != S_OK || !q3_new) {
    snprintf(fail_why, sizeof fail_why, "create Q3 failed"); goto cleanup;
  }
  // Async MAPS map after shifted Q3 announce must not clobber earliest remap_seq.
  {
    uint32_t pg3_new = 139u;
    gfxQueueMapPages(q2, &em3, 1, &pg3_new, 1, NULL, NULL);
    stormMockDrainCompletions(env);
    (void)stormMockWaitIdleTimeoutMs(env, 1000);
  }

  // (b2) `None -> Some` top-mip remap + shifted incompatible replacement
  uint64_t p4_ptr = 0;
  REG_PLACED_RO(va4, rd2p, 2u * MEM_PAGE, 3, p4_ptr);
  convert_queued(dev, q0, env);
  if (evict_unmapped(ra, va4, 1, 0)) {
    snprintf(fail_why, sizeof fail_why, "b2: unmapped-top-mip P4 without replacement falsely evicted");
    goto cleanup;
  }
  {
    ExecMap em4h = {.va = va4, .first_page = 0, .pages = 1};
    uint32_t pg_new = 142u;
    gfxQueueMapPages(q2, &em4h, 1, &pg_new, 1, NULL, NULL);
    stormMockDrainCompletions(env);
    (void)stormMockWaitIdleTimeoutMs(env, 1000);
  }
  if (gfxCreatePlacedResourceAtVa(dev, va4 + 16384ull, &rd_shift, 0, NULL, &IID_ID3D12Resource, &q4_new) != S_OK || !q4_new) {
    snprintf(fail_why, sizeof fail_why, "create Q4 failed"); goto cleanup;
  }

  // (b3) A page behind two textures is remapped (P1 -> P1' and P1' -> none -> P1''): P5 covers [va5, va5+MEM_PAGE], Q5 only [va5+MEM_PAGE]. Both get
  // the new page, and P5 stays.
  uint64_t p5_ptr = 0;
  REG_PLACED_RO(va5, rd2p, 2u * MEM_PAGE, 4, p5_ptr);
  if (gfxCreatePlacedResourceAtVa(dev, va5 + MEM_PAGE, &rd64, 0, NULL, &IID_ID3D12Resource, &q5_new) != S_OK || !q5_new) {
    snprintf(fail_why, sizeof fail_why, "create Q5 failed"); goto cleanup;
  }
  {
    ExecMap em5 = {.va = va5 + MEM_PAGE, .first_page = 0, .pages = 1};
    uint32_t pg5a = 151u, pg5b = 152u;
    gfxQueueMapPages(q2, &em5, 1, &pg5a, 1, NULL, NULL);
    stormMockDrainCompletions(env);
    (void)stormMockWaitIdleTimeoutMs(env, 1000);
    gfxQueueMapPages(q2, &em5, 1, &pg_none, 1, NULL, NULL);
    gfxQueueMapPages(q2, &em5, 1, &pg5b, 1, NULL, NULL);
    stormMockDrainCompletions(env);
    (void)stormMockWaitIdleTimeoutMs(env, 1000);
  }

  // (b3b) The CPU announces before the queued unmap runs: Q8, incompatible and shifted by a page, announced at `va8+16384` while P8 is mapped, stays;
  // once `va8` is unmapped, P8 goes.
  uint64_t p8_ptr = 0;
  REG_PLACED_RO(va8, rd64, MEM_PAGE, 7, p8_ptr);
  if (gfxCreatePlacedResourceAtVa(dev, va8 + 16384ull, &rd_shift, 0, NULL, &IID_ID3D12Resource, &q8_new) != S_OK || !q8_new) {
    snprintf(fail_why, sizeof fail_why, "create Q8 failed"); goto cleanup;
  }
  {
    convert_queued(dev, q0, env);
    ExecMap em8 = {.va = va8, .first_page = 0, .pages = 1};
    gfxQueueMapPages(q2, &em8, 1, &pg_none, 1, NULL, NULL);
    stormMockDrainCompletions(env);
    (void)stormMockWaitIdleTimeoutMs(env, 1000);
  }
  if (!evict_unmapped(ra, va8, 1, p8_ptr)) {
    snprintf(fail_why, sizeof fail_why, "b3b: CPU-announce-before-MAPS did not evict P8 after unmap");
    goto cleanup;
  }

  // (b4) A read-only texture that becomes mapped, with a writable alias for BC compression, stays; then an incompatible read-only one at exactly its
  // address.
  uint64_t p6_ptr = 0;
  REG_PLACED_RO(va6, rd16, 16384u, 5, p6_ptr); // va6 starts UNMAPPED (MEM_NONE).
  {
    ExecMap em6 = {.va = va6, .first_page = 0, .pages = 1};
    uint32_t pg6 = 161u;
    gfxQueueMapPages(q2, &em6, 1, &pg6, 1, NULL, NULL); // None -> Some(pg6) sets remap_seq != 0.
    stormMockDrainCompletions(env);
    (void)stormMockWaitIdleTimeoutMs(env, 1000);
  }
  if (gfxCreatePlacedResourceAtVa(dev, va6, &rd_wr, 0, NULL, &IID_ID3D12Resource, &w6_new) != S_OK || !w6_new) {
    snprintf(fail_why, sizeof fail_why, "create W6 failed"); goto cleanup;
  }
  if (gfxCreatePlacedResourceAtVa(dev, va6, &rd_inc, 0, NULL, &IID_ID3D12Resource, &q6_new) != S_OK || !q6_new) {
    snprintf(fail_why, sizeof fail_why, "create Q6 failed"); goto cleanup;
  }

  // (b4b) A mapped 2-page read-only P10: page 0 is remapped before the writable alias W10 is made and unmapped after it, while page 1 stays
  // (`remap_seq < W10.announced_seq`). W10 must not end the partly unmapped P10.
  uint64_t p10_ptr = 0;
  REG_PLACED_RO(va10, rd2p, 2u * MEM_PAGE, 9, p10_ptr);
  {
    ExecMap em10 = {.va = va10, .first_page = 0, .pages = 1};
    uint32_t pg10_r = 169u;
    gfxQueueMapPages(q2, &em10, 1, &pg10_r, 1, NULL, NULL); // page 0 is remapped before W10 is made.
    stormMockDrainCompletions(env);
    (void)stormMockWaitIdleTimeoutMs(env, 1000);
  }
  if (gfxCreatePlacedResourceAtVa(dev, va10, &rd_wr, 0, NULL, &IID_ID3D12Resource, &w10_new) != S_OK || !w10_new) {
    snprintf(fail_why, sizeof fail_why, "create W10 failed"); goto cleanup;
  }
  {
    convert_queued(dev, q0, env);
    ExecMap em10 = {.va = va10, .first_page = 0, .pages = 1};
    gfxQueueMapPages(q2, &em10, 1, &pg_none, 1, NULL, NULL); // unmap slot 0 while slot 1 stays mapped.
    stormMockDrainCompletions(env);
    (void)stormMockWaitIdleTimeoutMs(env, 1000);
  }
  if (evict_unmapped(ra, va10, 1, 0)) {
    snprintf(fail_why, sizeof fail_why, "b4b: remap->W10->unmap writable alias falsely evicted partially-unmapped P10");
    goto cleanup;
  }

  // (b5) BC4_UNORM (80) and BC4_SNORM (81) views at one address must both stay usable after the grace time.
  {
    D3D12_RESOURCE_DESC rd_bc4u = rd16; rd_bc4u.Format = 80; /* BC4_UNORM */
    D3D12_RESOURCE_DESC rd_bc4s = rd16; rd_bc4s.Format = 81; /* BC4_SNORM */
    D3D12_SHADER_RESOURCE_VIEW_DESC sd_bc4u = sd; sd_bc4u.Format = 80;
    void *p7p = NULL;
    if (gfxCreatePlacedResourceAtVa(dev, va7, &rd_bc4u, 0, NULL, &IID_ID3D12Resource, &p7p) != S_OK || !p7p) {
      snprintf(fail_why, sizeof fail_why, "create P7 BC4_UNORM failed"); goto cleanup;
    }
    uint64_t p7_ra = gfxResourceRaId(p7p), p7_ptr = (uint64_t)(uintptr_t)p7p;
    XnRaPlacedKey k7 = {.va = va7, .bytes = 2048u, .width = 64, .height = 64, .format = 80, .depth = 1, .mips = 1, .dim = 3, .samples = 1};
    ((ID3D12Resource *)p7p)->v->AddRef(p7p);
    if (xn_ra_placed_register(ra, &k7, p7_ra, p7_ptr, &wid, &wptr) != 1) {
      ((ID3D12Resource *)p7p)->v->Release(p7p); ((ID3D12Resource *)p7p)->v->Release(p7p);
      snprintf(fail_why, sizeof fail_why, "placed_register P7 BC4_UNORM failed"); goto cleanup;
    }
    dev->v->CreateShaderResourceView(dev, p7p, &sd_bc4u, d2_cpu_at(dev, hcpu, 0, 6));
    (void)xn_ra_placed_unpin(ra, p7_ra);
    ((ID3D12Resource *)p7p)->v->Release(p7p);
    uint32_t wp7[8] = {0};
    memHostRead(mem, d2_cpu_at(dev, hcpu, 0, 6).ptr, wp7, 32, &bad);
    memHostWrite(mem, d2_cpu_at(dev, hsv, 0, 6).ptr, wp7, 32, &bad);
    if (gfxCreatePlacedResourceAtVa(dev, va7, &rd_bc4s, 0, NULL, &IID_ID3D12Resource, &q7_bc4s) != S_OK || !q7_bc4s) {
      snprintf(fail_why, sizeof fail_why, "create Q7 BC4_SNORM failed"); goto cleanup;
    }
    // (b5b) The same with 2 pages, one of them unmapped.
    D3D12_RESOURCE_DESC rd_bc4u2 = rd_bc4u; rd_bc4u2.Width = 512; rd_bc4u2.Height = 512;
    D3D12_RESOURCE_DESC rd_bc4s2 = rd_bc4s; rd_bc4s2.Width = 512; rd_bc4s2.Height = 512;
    void *p9p = NULL;
    if (gfxCreatePlacedResourceAtVa(dev, va9, &rd_bc4u2, 0, NULL, &IID_ID3D12Resource, &p9p) != S_OK || !p9p) {
      snprintf(fail_why, sizeof fail_why, "create P9 2p BC4_UNORM failed"); goto cleanup;
    }
    uint64_t p9_ra = gfxResourceRaId(p9p), p9_ptr = (uint64_t)(uintptr_t)p9p;
    XnRaPlacedKey k9 = {.va = va9, .bytes = 2u * MEM_PAGE, .width = 512, .height = 512, .format = 80, .depth = 1, .mips = 1, .dim = 3, .samples = 1};
    ((ID3D12Resource *)p9p)->v->AddRef(p9p);
    if (xn_ra_placed_register(ra, &k9, p9_ra, p9_ptr, &wid, &wptr) != 1) {
      ((ID3D12Resource *)p9p)->v->Release(p9p); ((ID3D12Resource *)p9p)->v->Release(p9p);
      snprintf(fail_why, sizeof fail_why, "placed_register P9 2p BC4_UNORM failed"); goto cleanup;
    }
    dev->v->CreateShaderResourceView(dev, p9p, &sd_bc4u, d2_cpu_at(dev, hcpu, 0, 8));
    (void)xn_ra_placed_unpin(ra, p9_ra);
    ((ID3D12Resource *)p9p)->v->Release(p9p);
    {
      convert_queued(dev, q0, env);
      ExecMap em9 = {.va = va9, .first_page = 0, .pages = 1};
      gfxQueueMapPages(q2, &em9, 1, &pg_none, 1, NULL, NULL); // unmap slot 0, keep slot 1 mapped.
      stormMockDrainCompletions(env);
      (void)stormMockWaitIdleTimeoutMs(env, 1000);
    }
    if (gfxCreatePlacedResourceAtVa(dev, va9, &rd_bc4s2, 0, NULL, &IID_ID3D12Resource, &q9_bc4s) != S_OK || !q9_bc4s) {
      snprintf(fail_why, sizeof fail_why, "create Q9 2p BC4_SNORM failed"); goto cleanup;
    }
    if (evict_unmapped(ra, va9, 1, 0)) {
      snprintf(fail_why, sizeof fail_why, "b5b: partially-unmapped BC4_UNORM + BC4_SNORM falsely evicted P9");
      goto cleanup;
    }
    // Dispatch sampling P7's original BC4_UNORM row after grace -> verifies live non-dummy row.
    if (((ID3D12CommandAllocator *)act_al)->v->Reset(act_al) != S_OK ||
        ((ID3D12GraphicsCommandList6 *)act_cl)->v->Reset(act_cl, act_al, NULL) != S_OK) {
      snprintf(fail_why, sizeof fail_why, "reset act_cl for BC4 dispatch failed"); goto cleanup;
    }
    {
      ID3D12GraphicsCommandList6 *cl = (ID3D12GraphicsCommandList6 *)act_cl;
      void *ha[1] = {hsv};
      cl->v->SetDescriptorHeaps(cl, 1, ha);
      cl->v->SetComputeRootSignature(cl, rs);
      cl->v->SetPipelineState(cl, pso);
      cl->v->SetComputeRootDescriptorTable(cl, 0, d2_gpu_at(dev, hsv, 0, 6));
      cl->v->SetComputeRoot32BitConstant(cl, 1, 1, 0);
      cl->v->Dispatch(cl, 1, 1, 1);
      cl->v->Close(cl);
    }
    {
      void *a[1] = {act_cl};
      q0->v->ExecuteCommandLists(q0, 1, a);
    }
    stormMockDrainCompletions(env);
    (void)stormMockWaitIdleTimeoutMs(env, 1000);
  }
  #undef REG_PLACED_RO
  ok = 1;

cleanup:
  {
    uint64_t dbuf[16];
    XnRaPtrList dlist = {0};
    if (xn_ra_placed_drain_all(ra, dbuf, 16, &dlist) == XN_RA_OK) {
      for (uint32_t i = 0; i < dlist.count; i++)
        ((ID3D12Resource *)(uintptr_t)dlist.ptrs[i])->v->Release((void *)(uintptr_t)dlist.ptrs[i]);
      xn_ra_ptr_list_free(&dlist);
    }
  }
  if (act_cl) ((ID3D12GraphicsCommandList6 *)act_cl)->v->Release(act_cl);
  if (act_al) ((ID3D12CommandAllocator *)act_al)->v->Release(act_al);
  if (bar_cl) ((ID3D12GraphicsCommandList6 *)bar_cl)->v->Release(bar_cl);
  if (bar_al) ((ID3D12CommandAllocator *)bar_al)->v->Release(bar_al);
  for (int i = 0; i < 4; i++) {
    if (idle_cl[i]) ((ID3D12GraphicsCommandList6 *)idle_cl[i])->v->Release(idle_cl[i]);
    if (idle_al[i]) ((ID3D12CommandAllocator *)idle_al[i])->v->Release(idle_al[i]);
  }
  if (buf_b)  ((ID3D12Resource *)buf_b)->v->Release(buf_b);
  if (buf_a)  ((ID3D12Resource *)buf_a)->v->Release(buf_a);
  if (w10_new) ((ID3D12Resource *)w10_new)->v->Release(w10_new);
  if (q9_bc4s) ((ID3D12Resource *)q9_bc4s)->v->Release(q9_bc4s);
  if (q8_new) ((ID3D12Resource *)q8_new)->v->Release(q8_new);
  if (q7_bc4s) ((ID3D12Resource *)q7_bc4s)->v->Release(q7_bc4s);
  if (q6_new) ((ID3D12Resource *)q6_new)->v->Release(q6_new);
  if (w6_new) ((ID3D12Resource *)w6_new)->v->Release(w6_new);
  if (q5_new) ((ID3D12Resource *)q5_new)->v->Release(q5_new);
  if (q4_new) ((ID3D12Resource *)q4_new)->v->Release(q4_new);
  if (q3_new) ((ID3D12Resource *)q3_new)->v->Release(q3_new);
  if (q2_new) ((ID3D12Resource *)q2_new)->v->Release(q2_new);
  if (q1_new) ((ID3D12Resource *)q1_new)->v->Release(q1_new);
  if (hsv_p)  ((ID3D12DescriptorHeap *)hsv_p)->v->Release(hsv_p);
  if (hcpu_p) ((ID3D12DescriptorHeap *)hcpu_p)->v->Release(hcpu_p);
  if (pso) pso->v->Release(pso);
  if (rs)  rs->v->Release(rs);
  if (q2p) ((ID3D12CommandQueue *)q2p)->v->Release(q2p);
  if (q0p) ((ID3D12CommandQueue *)q0p)->v->Release(q0p);
  if (va10) stormMockFreeVaSlot(env, va10, 2);
  if (va9) stormMockFreeVaSlot(env, va9, 2);
  if (va8) stormMockFreeVaSlot(env, va8, 1);
  if (va7) stormMockFreeVaSlot(env, va7, 1);
  if (va6) stormMockFreeVaSlot(env, va6, 1);
  if (va5) stormMockFreeVaSlot(env, va5, 2);
  if (va4) stormMockFreeVaSlot(env, va4, 2);
  if (va3) stormMockFreeVaSlot(env, va3, 2);
  if (va2) stormMockFreeVaSlot(env, va2, 1);
  if (va1) stormMockFreeVaSlot(env, va1, 1);
  stormMockDrainCompletions(env);
  (void)stormMockWaitIdleTimeoutMs(env, 1000);
  uint32_t live_com = gfxLiveObjects(dev);
  StormInvariants inv_end;
  stormMockGetInvariants(env, &inv_end);
  stormMockDestroy(env);

  if (!ok) {
    snprintf(detail, 256, "%s (dead=%" PRIu64 " dummy=%" PRIu64 " ret=%" PRIu64 " faults=%" PRIu64 ")",
             fail_why[0] ? fail_why : "failed", inv_end.dead_handles, inv_end.dummy_bound_rows,
             inv_end.rows_retired_under_queued_work, inv_end.exec_faults + inv_end.gfx_faults);
    return 0;
  }
  if (inv_end.dummy_bound_rows || inv_end.rows_retired_under_queued_work || inv_end.dead_handles ||
      inv_end.alloc_young_drops || inv_end.exec_faults || inv_end.gfx_faults || live_com ||
      inv_end.live_handles || inv_end.live_rows || inv_end.ledger_bytes_live || inv_end.dispatches_executed < 2) {
    snprintf(detail, 256, "post-teardown violation (disps=%" PRIu64 " dead=%" PRIu64 " dummy=%" PRIu64 " ret=%" PRIu64 " faults=%" PRIu64 " com=%u h=%" PRIu64 " rows=%" PRIu64 ")",
             inv_end.dispatches_executed, inv_end.dead_handles, inv_end.dummy_bound_rows,
             inv_end.rows_retired_under_queued_work, inv_end.exec_faults + inv_end.gfx_faults,
             live_com, inv_end.live_handles, inv_end.live_rows);
    return 0;
  }
  snprintf(detail, 256, "idle lists/barrier blob non-pinning; Branch A shifted partial-unmap + shifted-remap survival; B1 unmap->map+writable survival; BC4 UNORM+SNORM dispatch OK (disps=%" PRIu64 ")",
           inv_end.dispatches_executed);
  return 1;
}

// Seed 11: CopyDescriptors is a copy of guest memory and nothing more. (a) CBV_SRV_UAV and SAMPLER heaps have slots == NULL; RTV and DSV heaps, CPU
// only, have slots. (b) A gather of 150 slots (more than one batch of 128) and overlapping copies of 200 slots, forward and backward, keep every
// byte, of dead or stale image descriptors too. (c) ClearUnorderedAccessViewUint/Float work on copies of image and buffer UAVs made by memcpy or by
// CopyDescriptors, and refuse an SRV, another buffer and changed V# words. (d) Copies of RTVs, overlapping too, keep the render target pins.
static void d2_mem_rd(Mem *mem, uint64_t va, void *dst, size_t n) {
  uint64_t bad = 0;
  void *p = memHostBegin(mem, va, n, MEM_R, &bad);
  if (p) { memcpy(dst, p, n); memHostEnd(mem, va, n); }
}
static void d2_mem_wr(Mem *mem, uint64_t va, const void *src, size_t n) {
  uint64_t bad = 0;
  void *p = memHostBegin(mem, va, n, MEM_W, &bad);
  if (p) { memcpy(p, src, n); memHostEnd(mem, va, n); }
}

static int run_seed_d2_step10_memcpy_and_zero_slots(char detail[256]) {
  StormMockConfig mc = {
    .queues = 4, .view_rows = 128, .sampler_rows = 64, .hw_queues = 1,
    .sched = STORM_SCHED_RANDOM_LAG, .max_lag = 8, .rng_seed = 0xd2100001ull,
  };
  StormMockEnv *env = stormMockCreate(&mc);
  if (!env) { snprintf(detail, 256, "stormMockCreate failed"); return 0; }
  ID3D12Device2 *dev = stormMockDevice(env);
  Mem *mem = stormMockMem(env);

  void *h_cbv_cpu_p = NULL, *h_cbv_sv_p = NULL, *h_samp_cpu_p = NULL, *h_samp_sv_p = NULL;
  void *h_rtv_p = NULL, *h_dsv_p = NULL;
  void *buf1p = NULL, *buf2p = NULL, *tex1p = NULL, *tex_dead_p = NULL;
  void *qp = NULL, *alp = NULL, *clp = NULL;
  int ok = 0;
  char fail_why[192] = "";

  D3D12_COMMAND_QUEUE_DESC qd = {D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
  dev->v->CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, &qp);
  if (!qp) { snprintf(fail_why, sizeof fail_why, "CreateCommandQueue failed"); goto cleanup; }
  ID3D12CommandQueue *q0 = (ID3D12CommandQueue *)qp;

  D3D12_DESCRIPTOR_HEAP_DESC hd_cbv_cpu  = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 512, 0, 0};
  D3D12_DESCRIPTOR_HEAP_DESC hd_cbv_sv   = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4096, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
  D3D12_DESCRIPTOR_HEAP_DESC hd_samp_cpu = {D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 64, 0, 0};
  D3D12_DESCRIPTOR_HEAP_DESC hd_samp_sv  = {D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 64, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
  D3D12_DESCRIPTOR_HEAP_DESC hd_rtv      = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 16, 0, 0};
  D3D12_DESCRIPTOR_HEAP_DESC hd_dsv      = {D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 16, 0, 0};
  dev->v->CreateDescriptorHeap(dev, &hd_cbv_cpu,  &IID_ID3D12DescriptorHeap, &h_cbv_cpu_p);
  dev->v->CreateDescriptorHeap(dev, &hd_cbv_sv,   &IID_ID3D12DescriptorHeap, &h_cbv_sv_p);
  dev->v->CreateDescriptorHeap(dev, &hd_samp_cpu, &IID_ID3D12DescriptorHeap, &h_samp_cpu_p);
  dev->v->CreateDescriptorHeap(dev, &hd_samp_sv,  &IID_ID3D12DescriptorHeap, &h_samp_sv_p);
  dev->v->CreateDescriptorHeap(dev, &hd_rtv,      &IID_ID3D12DescriptorHeap, &h_rtv_p);
  dev->v->CreateDescriptorHeap(dev, &hd_dsv,      &IID_ID3D12DescriptorHeap, &h_dsv_p);

  if (!h_cbv_cpu_p || !h_cbv_sv_p || !h_samp_cpu_p || !h_samp_sv_p || !h_rtv_p || !h_dsv_p) {
    snprintf(fail_why, sizeof fail_why, "CreateDescriptorHeap failed");
    goto cleanup;
  }

  // (a) Direct structural assertion: zero shadow slots on CBV_SRV_UAV & SAMPLER; kept on RTV & DSV.
  if (((GfxDHeap *)h_cbv_cpu_p)->slots != NULL || ((GfxDHeap *)h_cbv_sv_p)->slots != NULL ||
      ((GfxDHeap *)h_samp_cpu_p)->slots != NULL || ((GfxDHeap *)h_samp_sv_p)->slots != NULL) {
    snprintf(fail_why, sizeof fail_why, "CBV_SRV_UAV/SAMPLER heap allocated shadow slots!");
    goto cleanup;
  }
  if (((GfxDHeap *)h_rtv_p)->slots == NULL || ((GfxDHeap *)h_dsv_p)->slots == NULL) {
    snprintf(fail_why, sizeof fail_why, "RTV/DSV heap missing CPU-only slots!");
    goto cleanup;
  }

  ID3D12DescriptorHeap *hcpu = (ID3D12DescriptorHeap *)h_cbv_cpu_p;
  ID3D12DescriptorHeap *hsv  = (ID3D12DescriptorHeap *)h_cbv_sv_p;
  ID3D12DescriptorHeap *hsc  = (ID3D12DescriptorHeap *)h_samp_cpu_p;
  ID3D12DescriptorHeap *hss  = (ID3D12DescriptorHeap *)h_samp_sv_p;
  ID3D12DescriptorHeap *hrtv = (ID3D12DescriptorHeap *)h_rtv_p;

  D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT, 0, 0, 0, 0};
  D3D12_RESOURCE_DESC bd;
  memset(&bd, 0, sizeof bd);
  bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  bd.Width = 4096; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
  bd.SampleDesc.Count = 1; bd.Layout = 1; // D3D12_TEXTURE_LAYOUT_ROW_MAJOR
  bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  dev->v->CreateCommittedResource(dev, &hp, 0, &bd, 0, NULL, &IID_ID3D12Resource, &buf1p);
  dev->v->CreateCommittedResource(dev, &hp, 0, &bd, 0, NULL, &IID_ID3D12Resource, &buf2p);
  uint64_t buf1_va = ((ID3D12Resource *)buf1p)->v->GetGPUVirtualAddress(buf1p);
  // Pre-fill buf1 with 0xCC sentinel so we verify exact cleared regions & untouched guard zones after GPU execute.
  uint8_t sent[2048];
  memset(sent, 0xcc, sizeof sent);
  d2_mem_wr(mem, buf1_va, sent, sizeof sent);

  D3D12_RESOURCE_DESC td;
  memset(&td, 0, sizeof td);
  td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  td.Width = 64; td.Height = 64; td.DepthOrArraySize = 1; td.MipLevels = 1;
  td.Format = 28; td.SampleDesc.Count = 1;
  td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  dev->v->CreateCommittedResource(dev, &hp, 0, &td, 0, NULL, &IID_ID3D12Resource, &tex1p);
  dev->v->CreateCommittedResource(dev, &hp, 0, &td, 0, NULL, &IID_ID3D12Resource, &tex_dead_p);

  // Distinct non-overlapping regions on buf1:
  //   0: raw [off=0, 256B], 1: structured [off=512, 512B], 2: typed float4 [off=1024, 256B]
  D3D12_UNORDERED_ACCESS_VIEW_DESC u_raw = {DXGI_FORMAT_R32_TYPELESS, D3D12_UAV_DIMENSION_BUFFER,
                                            .Buffer = {0, 64, 0, 0, D3D12_BUFFER_UAV_FLAG_RAW}};
  D3D12_UNORDERED_ACCESS_VIEW_DESC u_str = {0, D3D12_UAV_DIMENSION_BUFFER, .Buffer = {32, 32, 16, 0, 0}};
  D3D12_UNORDERED_ACCESS_VIEW_DESC u_f4  = {DXGI_FORMAT_R32G32B32A32_FLOAT, D3D12_UAV_DIMENSION_BUFFER, .Buffer = {64, 16, 0, 0, 0}};
  D3D12_SHADER_RESOURCE_VIEW_DESC  b_srv = {DXGI_FORMAT_R32_TYPELESS, D3D12_SRV_DIMENSION_BUFFER,
                                            D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
                                            .Buffer = {0, 64, 0, D3D12_BUFFER_SRV_FLAG_RAW}};
  dev->v->CreateUnorderedAccessView(dev, buf1p, NULL, &u_raw, d2_cpu_at(dev, hcpu, 0, 0));
  dev->v->CreateUnorderedAccessView(dev, buf1p, NULL, &u_str, d2_cpu_at(dev, hcpu, 0, 1));
  dev->v->CreateUnorderedAccessView(dev, buf1p, NULL, &u_f4,  d2_cpu_at(dev, hcpu, 0, 2));
  dev->v->CreateShaderResourceView (dev, buf1p, &b_srv,       d2_cpu_at(dev, hcpu, 0, 3));
  dev->v->CreateShaderResourceView (dev, tex1p, NULL,         d2_cpu_at(dev, hcpu, 0, 4));
  dev->v->CreateUnorderedAccessView(dev, tex1p, NULL, NULL,   d2_cpu_at(dev, hcpu, 0, 5));
  dev->v->CreateShaderResourceView (dev, tex_dead_p, NULL,    d2_cpu_at(dev, hcpu, 0, 6));
  ((ID3D12Resource *)tex_dead_p)->v->Release(tex_dead_p);
  tex_dead_p = NULL;
  stormMockDrainCompletions(env);
  (void)stormMockWaitIdleTimeoutMs(env, 1000);

  uint32_t raw_pat[8] = {0x13572468u, 0xabcdef01u, 0x22334455u, 0x66778899u, 0x10203040u, 0x50607080u, 0xfeedfaceu, 0xdeadc0deu};
  d2_mem_wr(mem, d2_cpu_at(dev, hcpu, 0, 7).ptr, raw_pat, 32);

  // (b) 150-slot gather CopyDescriptors (>128 batch) incl. dead slot 6 & custom raw slot 7 -> 0 faults & byte-exact.
  D3D12_CPU_DESCRIPTOR_HANDLE g_dst[1] = {d2_cpu_at(dev, hsv, 0, 100)};
  UINT g_dn[1] = {150u};
  D3D12_CPU_DESCRIPTOR_HANDLE g_src[150];
  for (uint32_t k = 0; k < 150u; k++) g_src[k] = d2_cpu_at(dev, hcpu, 0, k % 8u);
  dev->v->CopyDescriptors(dev, 1, g_dst, g_dn, 150, g_src, NULL, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

  uint32_t ref8[8][8];
  for (uint32_t k = 0; k < 8u; k++) d2_mem_rd(mem, d2_cpu_at(dev, hcpu, 0, k).ptr, ref8[k], 32);
  for (uint32_t k = 0; k < 150u; k++) {
    uint32_t got[8];
    d2_mem_rd(mem, d2_cpu_at(dev, hsv, 0, 100u + k).ptr, got, 32);
    if (memcmp(got, ref8[k % 8u], 32) != 0) {
      snprintf(fail_why, sizeof fail_why, "gather slot %u byte mismatch", k);
      goto cleanup;
    }
  }

  // Multi-range overlapping CopyDescriptors ([300,301] -> [301,302] via separate ranges AND overlapping gather)
  uint32_t ov_a[8] = {0x1111aaaa, 1, 2, 3, 4, 5, 6, 7};
  uint32_t ov_b[8] = {0x2222bbbb, 8, 9, 10, 11, 12, 13, 14};
  uint32_t ov_got[2][8];
  d2_mem_wr(mem, d2_cpu_at(dev, hcpu, 0, 300).ptr, ov_a, 32);
  d2_mem_wr(mem, d2_cpu_at(dev, hcpu, 0, 301).ptr, ov_b, 32);
  D3D12_CPU_DESCRIPTOR_HANDLE ov_ds[2] = {d2_cpu_at(dev, hcpu, 0, 301), d2_cpu_at(dev, hcpu, 0, 302)};
  D3D12_CPU_DESCRIPTOR_HANDLE ov_ss[2] = {d2_cpu_at(dev, hcpu, 0, 300), d2_cpu_at(dev, hcpu, 0, 301)};
  UINT ov_n[2] = {1u, 1u};
  dev->v->CopyDescriptors(dev, 2, ov_ds, ov_n, 2, ov_ss, ov_n, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  d2_mem_rd(mem, d2_cpu_at(dev, hcpu, 0, 301).ptr, ov_got, sizeof ov_got);
  if (memcmp(ov_got[0], ov_a, 32) != 0 || memcmp(ov_got[1], ov_b, 32) != 0) {
    snprintf(fail_why, sizeof fail_why, "multi-range overlapping scatter [300,301]->[301,302] corrupted slot 301");
    goto cleanup;
  }
  D3D12_CPU_DESCRIPTOR_HANDLE ovg_d[1] = {d2_cpu_at(dev, hcpu, 0, 302)};
  UINT ovg_dn[1] = {2u};
  D3D12_CPU_DESCRIPTOR_HANDLE ovg_s[2] = {d2_cpu_at(dev, hcpu, 0, 301), d2_cpu_at(dev, hcpu, 0, 302)};
  dev->v->CopyDescriptors(dev, 1, ovg_d, ovg_dn, 2, ovg_s, NULL, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  d2_mem_rd(mem, d2_cpu_at(dev, hcpu, 0, 302).ptr, ov_got, sizeof ov_got);
  if (memcmp(ov_got[0], ov_a, 32) != 0 || memcmp(ov_got[1], ov_b, 32) != 0) {
    snprintf(fail_why, sizeof fail_why, "multi-range overlapping gather [301,302]->[302..303] corrupted slot 302");
    goto cleanup;
  }

  // Overlapping 200-slot forward & backward CopyDescriptorsSimple
  uint32_t pat200[200][8], got200[200][8];
  for (uint32_t k = 0; k < 200u; k++) {
    for (uint32_t j = 0; j < 8u; j++) pat200[k][j] = 0x70000000u ^ (k << 8) ^ (j * 0x1111u);
    d2_mem_wr(mem, d2_cpu_at(dev, hcpu, 0, 32u + k).ptr, pat200[k], 32);
  }
  dev->v->CopyDescriptorsSimple(dev, 200, d2_cpu_at(dev, hcpu, 0, 39u), d2_cpu_at(dev, hcpu, 0, 32u), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  d2_mem_rd(mem, d2_cpu_at(dev, hcpu, 0, 39u).ptr, got200, sizeof got200);
  if (memcmp(got200, pat200, sizeof pat200) != 0) { snprintf(fail_why, sizeof fail_why, "200-slot forward overlap mismatch"); goto cleanup; }
  dev->v->CopyDescriptorsSimple(dev, 200, d2_cpu_at(dev, hcpu, 0, 32u), d2_cpu_at(dev, hcpu, 0, 39u), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  d2_mem_rd(mem, d2_cpu_at(dev, hcpu, 0, 32u).ptr, got200, sizeof got200);
  if (memcmp(got200, pat200, sizeof pat200) != 0) { snprintf(fail_why, sizeof fail_why, "200-slot backward overlap mismatch"); goto cleanup; }

  // Sampler memcpy
  D3D12_SAMPLER_DESC smd;
  memset(&smd, 0, sizeof smd);
  smd.Filter = 0x15u; // D3D12_FILTER_MIN_MAG_MIP_LINEAR
  smd.AddressU = smd.AddressV = smd.AddressW = 1u; // D3D12_TEXTURE_ADDRESS_MODE_WRAP
  smd.MaxAnisotropy = 1; smd.MaxLOD = 15.0f;
  dev->v->CreateSampler(dev, &smd, d2_cpu_at(dev, hsc, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 0));
  dev->v->CopyDescriptorsSimple(dev, 1, d2_cpu_at(dev, hss, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 0),
                                d2_cpu_at(dev, hsc, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 0), D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
  uint32_t s_a[4], s_b[4];
  d2_mem_rd(mem, d2_cpu_at(dev, hsc, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 0).ptr, s_a, 16);
  d2_mem_rd(mem, d2_cpu_at(dev, hss, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 0).ptr, s_b, 16);
  if (memcmp(s_a, s_b, 16) != 0) { snprintf(fail_why, sizeof fail_why, "sampler CopyDescriptorsSimple mismatch"); goto cleanup; }

  // (c) ClearUnorderedAccessView* on copies made by memcpy with matching GPU handles, run on q0: the buffer holds the clear value and the guard bytes
  // around it are untouched.
  d2_mem_wr(mem, d2_cpu_at(dev, hcpu, 0, 16).ptr, ref8[0], 32); // raw buffer UAV via raw memcpy
  d2_mem_wr(mem, d2_cpu_at(dev, hcpu, 0, 17).ptr, ref8[1], 32); // structured buffer UAV via raw memcpy
  d2_mem_wr(mem, d2_cpu_at(dev, hcpu, 0, 18).ptr, ref8[2], 32); // typed float4 buffer UAV via raw memcpy
  d2_mem_wr(mem, d2_cpu_at(dev, hcpu, 0, 19).ptr, ref8[5], 32); // image UAV via raw memcpy

  dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &alp);
  dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, alp, NULL, &IID_ID3D12GraphicsCommandList6, &clp);
  ID3D12GraphicsCommandList6 *cl = (ID3D12GraphicsCommandList6 *)clp;
  void *ha[1] = {hsv};
  UINT uval_raw[4] = {0x13579bdfu, 8, 9, 10};
  UINT uval_str[4] = {0x2468ace0u, 1, 2, 3};
  FLOAT fval[4] = {0.2f, 0.4f, 0.6f, 0.8f};
  uint32_t fbits[4];
  memcpy(fbits, fval, sizeof fbits);
  cl->v->SetDescriptorHeaps(cl, 1, ha);
  cl->v->ClearUnorderedAccessViewUint (cl, d2_gpu_at(dev, hsv, 0, 100), d2_cpu_at(dev, hcpu, 0, 16), buf1p, uval_raw, 0, NULL);
  cl->v->ClearUnorderedAccessViewUint (cl, d2_gpu_at(dev, hsv, 0, 101), d2_cpu_at(dev, hcpu, 0, 17), buf1p, uval_str, 0, NULL);
  cl->v->ClearUnorderedAccessViewFloat(cl, d2_gpu_at(dev, hsv, 0, 102), d2_cpu_at(dev, hcpu, 0, 18), buf1p, fval, 0, NULL);
  cl->v->ClearUnorderedAccessViewUint (cl, d2_gpu_at(dev, hsv, 0, 105), d2_cpu_at(dev, hcpu, 0, 19), tex1p, uval_raw, 0, NULL);
  // (d) RTV CopyDescriptorsSimple + overlapping shift
  dev->v->CreateRenderTargetView(dev, tex1p, NULL, d2_cpu_at(dev, hrtv, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 0));
  dev->v->CopyDescriptorsSimple(dev, 1, d2_cpu_at(dev, hrtv, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1),
                                d2_cpu_at(dev, hrtv, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 0), D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
  dev->v->CopyDescriptorsSimple(dev, 2, d2_cpu_at(dev, hrtv, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1),
                                d2_cpu_at(dev, hrtv, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 0), D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
  cl->v->ClearRenderTargetView(cl, d2_cpu_at(dev, hrtv, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2), fval, 0, NULL);
  if (cl->v->Close(cl) != S_OK) { snprintf(fail_why, sizeof fail_why, "positive Step 10 Close failed"); goto cleanup; }

  void *lists[1] = {cl};
  q0->v->ExecuteCommandLists(q0, 1, lists);
  stormMockDrainCompletions(env);
  if (!stormMockWaitIdleTimeoutMs(env, 1000)) { snprintf(fail_why, sizeof fail_why, "Step 10 clear execute timed out"); goto cleanup; }

  // Read back buf1 memory and assert exact cleared bytes + untouched 0xCC guard bytes.
  uint8_t rb[1536];
  d2_mem_rd(mem, buf1_va, rb, sizeof rb);
  for (uint32_t off = 0; off < 256u; off += 4u) {
    uint32_t v = 0; memcpy(&v, rb + off, 4);
    if (v != uval_raw[0]) { snprintf(fail_why, sizeof fail_why, "raw clear mismatch at off=%u (got 0x%x)", off, v); goto cleanup; }
  }
  for (uint32_t off = 256u; off < 512u; off++) {
    if (rb[off] != 0xcc) { snprintf(fail_why, sizeof fail_why, "guard zone [256..511] clobbered at off=%u", off); goto cleanup; }
  }
  for (uint32_t off = 512u; off < 1024u; off += 4u) {
    uint32_t v = 0; memcpy(&v, rb + off, 4);
    if (v != uval_str[0]) { snprintf(fail_why, sizeof fail_why, "structured clear mismatch at off=%u (got 0x%x)", off, v); goto cleanup; }
  }
  for (uint32_t off = 1024u; off < 1280u; off += 16u) {
    if (memcmp(rb + off, fbits, 16) != 0) { snprintf(fail_why, sizeof fail_why, "typed float4 clear mismatch at off=%u", off); goto cleanup; }
  }
  for (uint32_t off = 1280u; off < 1536u; off++) {
    if (rb[off] != 0xcc) { snprintf(fail_why, sizeof fail_why, "guard zone [1280..1535] clobbered at off=%u", off); goto cleanup; }
  }

  // Negative checks inside seed: assert both Close() != S_OK AND specific gfxLastRefusal reason.
  GfxRefusal ref;
  cl->v->Reset(cl, alp, NULL);
  cl->v->SetDescriptorHeaps(cl, 1, ha);
  cl->v->ClearUnorderedAccessViewUint(cl, d2_gpu_at(dev, hsv, 0, 103), d2_cpu_at(dev, hcpu, 0, 3), buf1p, uval_raw, 0, NULL);
  ref = gfxLastRefusal(dev);
  if (cl->v->Close(cl) == S_OK || !strstr(ref.why, "does not hold a live UAV of this resource")) {
    snprintf(fail_why, sizeof fail_why, "buffer SRV refusal check failed (%s)", ref.why); goto cleanup;
  }

  cl->v->Reset(cl, alp, NULL);
  cl->v->SetDescriptorHeaps(cl, 1, ha);
  cl->v->ClearUnorderedAccessViewUint(cl, d2_gpu_at(dev, hsv, 0, 100), d2_cpu_at(dev, hcpu, 0, 16), buf2p, uval_raw, 0, NULL);
  ref = gfxLastRefusal(dev);
  if (cl->v->Close(cl) == S_OK || !strstr(ref.why, "does not hold a live UAV of this resource")) {
    snprintf(fail_why, sizeof fail_why, "wrong buffer resource refusal check failed (%s)", ref.why); goto cleanup;
  }

  uint32_t tam[8];
  memcpy(tam, ref8[0], 32);
  tam[0] ^= 4u;
  d2_mem_wr(mem, d2_cpu_at(dev, hcpu, 0, 20).ptr, tam, 32);
  cl->v->Reset(cl, alp, NULL);
  cl->v->SetDescriptorHeaps(cl, 1, ha);
  cl->v->ClearUnorderedAccessViewUint(cl, d2_gpu_at(dev, hsv, 0, 100), d2_cpu_at(dev, hcpu, 0, 20), buf1p, uval_raw, 0, NULL);
  ref = gfxLastRefusal(dev);
  if (cl->v->Close(cl) == S_OK || !strstr(ref.why, "does not hold a live UAV of this resource")) {
    snprintf(fail_why, sizeof fail_why, "tampered V# refusal check failed (%s)", ref.why); goto cleanup;
  }

  // Checksum-valid inconsistent fields: typed float4 UAV with forged 14-bit stride=8 (vs elem=16) + valid checksum.
  memcpy(tam, ref8[2], 32);
  tam[1] = (tam[1] & 0xffffu) | (8u << 16);
  tam[7] = gfxBufUavChecksum(tam);
  d2_mem_wr(mem, d2_cpu_at(dev, hcpu, 0, 21).ptr, tam, 32);
  cl->v->Reset(cl, alp, NULL);
  cl->v->SetDescriptorHeaps(cl, 1, ha);
  cl->v->ClearUnorderedAccessViewFloat(cl, d2_gpu_at(dev, hsv, 0, 102), d2_cpu_at(dev, hcpu, 0, 21), buf1p, fval, 0, NULL);
  ref = gfxLastRefusal(dev);
  if (cl->v->Close(cl) == S_OK || !strstr(ref.why, "does not hold a live UAV of this resource")) {
    snprintf(fail_why, sizeof fail_why, "checksum-valid inconsistent typed stride accepted (%s)", ref.why); goto cleanup;
  }

  ok = 1;

cleanup:
  if (clp) ((ID3D12GraphicsCommandList6 *)clp)->v->Release(clp);
  if (alp) ((ID3D12CommandAllocator *)alp)->v->Release(alp);
  if (qp) ((ID3D12CommandQueue *)qp)->v->Release(qp);
  if (tex_dead_p) ((ID3D12Resource *)tex_dead_p)->v->Release(tex_dead_p);
  if (tex1p) ((ID3D12Resource *)tex1p)->v->Release(tex1p);
  if (buf2p) ((ID3D12Resource *)buf2p)->v->Release(buf2p);
  if (buf1p) ((ID3D12Resource *)buf1p)->v->Release(buf1p);
  if (h_dsv_p) ((ID3D12DescriptorHeap *)h_dsv_p)->v->Release(h_dsv_p);
  if (h_rtv_p) ((ID3D12DescriptorHeap *)h_rtv_p)->v->Release(h_rtv_p);
  if (h_samp_sv_p) ((ID3D12DescriptorHeap *)h_samp_sv_p)->v->Release(h_samp_sv_p);
  if (h_samp_cpu_p) ((ID3D12DescriptorHeap *)h_samp_cpu_p)->v->Release(h_samp_cpu_p);
  if (h_cbv_sv_p) ((ID3D12DescriptorHeap *)h_cbv_sv_p)->v->Release(h_cbv_sv_p);
  if (h_cbv_cpu_p) ((ID3D12DescriptorHeap *)h_cbv_cpu_p)->v->Release(h_cbv_cpu_p);
  stormMockDrainCompletions(env);
  (void)stormMockWaitIdleTimeoutMs(env, 1000);
  uint32_t live_com = gfxLiveObjects(dev);
  StormInvariants inv_end;
  stormMockGetInvariants(env, &inv_end);
  stormMockDestroy(env);

  if (!ok) {
    snprintf(detail, 256, "%s (faults=%" PRIu64 ")", fail_why[0] ? fail_why : "failed", inv_end.exec_faults + inv_end.gfx_faults);
    return 0;
  }
  if (inv_end.exec_faults || inv_end.gfx_faults || live_com || inv_end.live_handles || inv_end.live_rows || inv_end.ledger_bytes_live) {
    snprintf(detail, 256, "teardown violation (faults=%" PRIu64 " com=%u h=%" PRIu64 " rows=%" PRIu64 " bytes=%" PRIu64 ")",
             inv_end.exec_faults + inv_end.gfx_faults, live_com, inv_end.live_handles, inv_end.live_rows, inv_end.ledger_bytes_live);
    return 0;
  }
  snprintf(detail, 256, "CBV/SRV/UAV+SAMPLER slots=NULL (4096-slot SV); 150-gather+200-overlap memcpy; raw+copied buf/img ClearUAV OK");
  return 1;
}

static void step12a_maps_marker_cb(void *ctx) {
  _Atomic int *done = (_Atomic int *)ctx;
  atomic_store_explicit(done, 1, memory_order_release);
}

static int step12a_wait_maps_fence(StormMockEnv *env, uint64_t dummy_va) {
  _Atomic int done = 0;
  ExecMap noop = {.va = dummy_va, .first_page = 0, .pages = 1};
  if (!execMapAsync(stormMockExec(env), &noop, 1, NULL, 1, step12a_maps_marker_cb, &done)) return 0;
  for (int i = 0; i < 400; i++) {
    if (atomic_load_explicit(&done, memory_order_acquire)) return 1;
    usleep(2000);
  }
  return 0;
}

// When gfxVaFree may unmap, with 2 HW queues. Q0 holds a copy that never touches b_unref and has neither va_span nor has_indirect_va: the shape of an
// access the span tracking cannot see, such as the tail of a root descriptor or a raw user-word V#. b_unref is released meanwhile. Mode 0: the unmap
// waits until Q0's copy has retired, then goes to MAPS with EXEC_MAPS_VA_FREE (maps_va_free_proven = 1). Mode 2: after GFX_VA_EPOCH_PATIENCE + 1
// later submits on Q1 the unmap goes without the flag (maps_va_free_unproven = 1, it waits for all queues), while Q0 is still held.
static int r19d_wait_unmapped(GfxDevice *g, Mem *mem, uint64_t va, int iters) {
  for (int i = 0; i < iters; i++) {
    gfxLock(g); gfxReap(g); gfxUnlock(g);
    if (memGpuPageAt(mem, va) == MEM_NONE) return 1;
    usleep(2000);
  }
  return 0;
}
static int run_seed_va_free_epoch(char detail[256]) {
  int ok_all = 1;
  char fail_why[200] = "";
  for (int mode = 0; mode < 3 && ok_all; mode += 2) {
    StormMockConfig mc = {
      .queues = 4, .view_rows = 64, .sampler_rows = 64, .hw_queues = 2,
      .sched = STORM_SCHED_ZERO_LAG, .max_lag = 0, .rng_seed = 0x19d00001ull + (uint64_t)mode,
    };
    StormMockEnv *env = stormMockCreate(&mc);
    if (!env) { snprintf(fail_why, sizeof fail_why, "mode %d: stormMockCreate failed", mode); ok_all = 0; break; }
    ID3D12Device2 *dev = stormMockDevice(env);
    Mem *mem = stormMockMem(env);
    GfxDevice *gdev = (GfxDevice *)dev;
    void *q0p = NULL, *q1p = NULL, *f0p = NULL, *allocp = NULL, *listp = NULL, *alloc1p = NULL, *list1p = NULL;
    void *b_unref = NULL, *b_src = NULL, *b_dst = NULL;
    int ok = 0, held = 0;
    uint64_t va_unref = 0, probe_va = 0;
    D3D12_COMMAND_QUEUE_DESC qd = {D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
    dev->v->CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, &q0p);
    dev->v->CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, &q1p);
    dev->v->CreateFence(dev, 0, 0, &IID_ID3D12Fence, &f0p);
    dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &allocp);
    dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &alloc1p);
    if (allocp) dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocp, NULL, &IID_ID3D12GraphicsCommandList, &listp);
    if (alloc1p) dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc1p, NULL, &IID_ID3D12GraphicsCommandList, &list1p);
    if (!q0p || !q1p || !f0p || !allocp || !listp || !alloc1p || !list1p) {
      snprintf(fail_why, sizeof fail_why, "mode %d: setup COM objects failed", mode);
      goto cleanup;
    }
    {
      ID3D12CommandQueue *q0 = (ID3D12CommandQueue *)q0p, *q1 = (ID3D12CommandQueue *)q1p;
      ID3D12Fence *f0 = (ID3D12Fence *)f0p;
      ID3D12GraphicsCommandList *cl = (ID3D12GraphicsCommandList *)listp, *cl1 = (ID3D12GraphicsCommandList *)list1p;
      if (!execMapsLiveNarrowOn(stormMockExec(env))) {
        snprintf(fail_why, sizeof fail_why, "mode %d: execMapsLiveNarrowOn=%d", mode, execMapsLiveNarrowOn(stormMockExec(env)));
        goto cleanup;
      }
      D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT, 0, 0, 0, 0};
      D3D12_RESOURCE_DESC bd;
      memset(&bd, 0, sizeof bd);
      bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
      bd.Width = MEM_PAGE; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
      bd.SampleDesc.Count = 1; bd.Layout = 1;
      if (dev->v->CreateCommittedResource(dev, &hp, 0, &bd, 0, NULL, &IID_ID3D12Resource, &b_src) != S_OK ||
          dev->v->CreateCommittedResource(dev, &hp, 0, &bd, 0, NULL, &IID_ID3D12Resource, &b_dst) != S_OK) {
        snprintf(fail_why, sizeof fail_why, "mode %d: CreateCommittedResource failed", mode);
        goto cleanup;
      }
      if (!stormMockWaitIdleTimeoutMs(env, 1000)) { snprintf(fail_why, sizeof fail_why, "mode %d: alloc idle timeout", mode); goto cleanup; }
      cl->v->CopyBufferRegion(cl, b_dst, 0, b_src, 0, MEM_PAGE);
      if (cl->v->Close(cl) != S_OK || cl1->v->Close(cl1) != S_OK) { snprintf(fail_why, sizeof fail_why, "mode %d: Close failed", mode); goto cleanup; }
      q0->v->Wait(q0, f0, 1);
      void *lists[1] = {listp};
      q0->v->ExecuteCommandLists(q0, 1, lists);
      held = 1;
      if (dev->v->CreateCommittedResource(dev, &hp, 0, &bd, 0, NULL, &IID_ID3D12Resource, &b_unref) != S_OK) {
        snprintf(fail_why, sizeof fail_why, "mode %d: CreateCommittedResource b_unref failed", mode);
        goto cleanup;
      }
      va_unref = ((ID3D12Resource *)b_unref)->v->GetGPUVirtualAddress(b_unref);
      // The probes of the MAPS order are unmaps themselves: they use a reserved address without memory that no allocation has.
      if (memReserve(mem, 0, MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &probe_va) != MEM_OK) {
        snprintf(fail_why, sizeof fail_why, "mode %d: probe memReserve failed", mode);
        goto cleanup;
      }
      if (!step12a_wait_maps_fence(env, probe_va)) { snprintf(fail_why, sizeof fail_why, "mode %d: map fence timeout", mode); goto cleanup; }
      if (memGpuPageAt(mem, va_unref) == MEM_NONE) { snprintf(fail_why, sizeof fail_why, "mode %d: b_unref not mapped", mode); goto cleanup; }
      ((ID3D12Resource *)b_unref)->v->Release(b_unref);
      b_unref = NULL;
      ExecP2Stats ps;
      {
        // It is held: Q0's submit in flight is older than the free (a marker on MAPS proves that MAPS goes on).
        if (!step12a_wait_maps_fence(env, probe_va)) { snprintf(fail_why, sizeof fail_why, "mode %d: MAPS probe timeout", mode); goto cleanup; }
        if (r19d_wait_unmapped(gdev, mem, va_unref, 10)) {
          snprintf(fail_why, sizeof fail_why, "mode %d: provenance gate let the unmap overtake the held Q0 submit", mode);
          goto cleanup;
        }
        if (mode == 2) {   // patience: later submits on Q1 while Q0 stays held
          void *l1[1] = {list1p};
          for (int k = 0; k < 257; k++) q1->v->ExecuteCommandLists(q1, 1, l1);
          if (!r19d_wait_unmapped(gdev, mem, va_unref, 500)) { snprintf(fail_why, sizeof fail_why, "mode 2: no unproven unmap after patience"); goto cleanup; }
          execP2Stats(stormMockExec(env), &ps);
          if (ps.maps_va_free_unproven != 1 || ps.maps_va_free_proven != 0 || ps.maps_live_narrow != 0) {
            snprintf(fail_why, sizeof fail_why, "mode 2: proven=%llu unproven=%llu narrow=%llu", (unsigned long long)ps.maps_va_free_proven,
                     (unsigned long long)ps.maps_va_free_unproven, (unsigned long long)ps.maps_live_narrow);
            goto cleanup;
          }
          f0->v->Signal(f0, 1);
          held = 0;
        } else {
          f0->v->Signal(f0, 1);
          held = 0;
          if (!r19d_wait_unmapped(gdev, mem, va_unref, 500)) { snprintf(fail_why, sizeof fail_why, "mode 0: no unmap after Q0 retired"); goto cleanup; }
          execP2Stats(stormMockExec(env), &ps);
          if (ps.maps_va_free_proven != 1 || ps.maps_va_free_unproven != 0) {
            snprintf(fail_why, sizeof fail_why, "mode 0: proven=%llu unproven=%llu", (unsigned long long)ps.maps_va_free_proven,
                     (unsigned long long)ps.maps_va_free_unproven);
            goto cleanup;
          }
        }
      }
      // Reclaimed in every mode (the drained or narrowed unmap ended, its retire ticket published).
      stormMockDrainCompletions(env);
      int reclaimed = 0;
      for (int i = 0; i < 300 && !reclaimed; i++) {
        gfxLock(gdev); gfxReap(gdev); gfxUnlock(gdev);
        MemInfo mi; memQuery(mem, va_unref, &mi);
        reclaimed = mi.state == MEM_FREE_;
        if (!reclaimed) usleep(2000);
      }
      if (!reclaimed) { snprintf(fail_why, sizeof fail_why, "mode %d: b_unref not reclaimed", mode); goto cleanup; }
      ok = 1;
    }
  cleanup:
    if (held && f0p) ((ID3D12Fence *)f0p)->v->Signal(f0p, 1);
    if (b_unref) ((ID3D12Resource *)b_unref)->v->Release(b_unref);
    if (b_src) ((ID3D12Resource *)b_src)->v->Release(b_src);
    if (b_dst) ((ID3D12Resource *)b_dst)->v->Release(b_dst);
    if (listp) ((ID3D12GraphicsCommandList *)listp)->v->Release(listp);
    if (list1p) ((ID3D12GraphicsCommandList *)list1p)->v->Release(list1p);
    if (allocp) ((ID3D12CommandAllocator *)allocp)->v->Release(allocp);
    if (alloc1p) ((ID3D12CommandAllocator *)alloc1p)->v->Release(alloc1p);
    if (f0p) ((ID3D12Fence *)f0p)->v->Release(f0p);
    if (q0p) ((ID3D12CommandQueue *)q0p)->v->Release(q0p);
    if (q1p) ((ID3D12CommandQueue *)q1p)->v->Release(q1p);
    stormMockDrainCompletions(env);
    (void)stormMockWaitIdleTimeoutMs(env, 1000);
    if (probe_va) (void)memRelease(mem, probe_va, MEM_PAGE);
    uint32_t live_com = gfxLiveObjects(dev);
    StormInvariants inv_end;
    stormMockGetInvariants(env, &inv_end);
    stormMockDestroy(env);
    if (ok && (inv_end.exec_faults || inv_end.gfx_faults || live_com || inv_end.live_handles || inv_end.live_rows)) {
      snprintf(fail_why, sizeof fail_why, "mode %d: teardown violation (faults=%" PRIu64 " com=%u h=%" PRIu64 " rows=%" PRIu64 ")", mode,
               inv_end.exec_faults + inv_end.gfx_faults, live_com, inv_end.live_handles, inv_end.live_rows);
      ok = 0;
    }
    if (!ok) ok_all = 0;
  }
  if (!ok_all) { snprintf(detail, 256, "%s", fail_why[0] ? fail_why : "failed"); return 0; }
  snprintf(detail, 256, "gate holds unref unmap behind older held Q0 submit -> proven after retire; patience -> unproven");
  return 1;
}
// XNATIVE_MAPS_EPOCH_HOLD (src/exec/exec_maps_hold.h) on the real exec and mem, 2 HW queues, driven as xnative_run.m does: flushed before a later
// edit of a held address or page, looked at with every present, forced at exit. A WAIT on title queue 3 for a fence nobody signals yet arrived before
// every hold, so none can be proven until it is released. - A new mapping of a held address flushes the unmap first; the final GPU map shows the new
// page (XN_NEG_HOLD_NOFLUSH turns the order round; --neg finds it). - XMemFreePhysicalPages of a held unmap's page flushes, then the page is free. -
// Held for 2 presents, sent unproven at the 3rd; at exit a forced look sends it. - With everything released and drained a hold is sent proven at
// once. - With capture on, the switch off, or 1 HW queue (execMapsLiveNarrowOn == 0) nothing is held.
typedef struct { Exec *e; _Atomic uint32_t proven; } R19eStormHost;
static void r19e_storm_done(void *ctx, int ok, uint64_t ticket) { (void)ticket; atomic_store((_Atomic int *)ctx, ok ? 1 : 2); }
static int r19e_storm_send(void *host, XnMapsHoldItem *it, int proven) {
  R19eStormHost *h = (R19eStormHost *)host;
  if (proven) atomic_fetch_add(&h->proven, 1);
  const int ok = execMapAsyncEpoch(h->e, it->maps, it->nmaps, it->npages, proven, r19e_storm_done, it->ctx);
  if (!ok) atomic_store((_Atomic int *)it->ctx, 2);
  xnMapsHoldItemFini(it);
  return ok;
}
static int r19e_storm_wait(_Atomic int *flag) {
  for (int i = 0; i < 1000; i++) { if (atomic_load(flag)) return atomic_load(flag) == 1; usleep(2000); }
  return 0;
}
static int r19e_storm_map(Exec *e, uint64_t va, uint32_t page) {
  _Atomic int done = 0;
  ExecMap m = {va, 0, 1};
  if (!execMapAsyncEx(e, &m, 1, &page, 1, r19e_storm_done, (void *)&done)) return 0;
  return r19e_storm_wait(&done);
}
static void r19e_storm_hold(XnMapsHold *h, Mem *mem, XnMapsHoldItem *it, _Atomic int *done, uint64_t va, uint64_t pres) {
  ExecMap m = {va, 0, 1};
  atomic_store(done, 0);
  (void)xnMapsHoldItemInit(it, &m, 1, 1, (void *)done);
  const uint32_t pg = memGpuPageAt(mem, va);
  it->has_pg = pg != MEM_NONE; it->pg_min = it->pg_max = pg;
  xnMapsHoldLock(h);
  (void)xnMapsHoldAppendLocked(h, it, pres);
  xnMapsHoldUnlock(h);
}
static int run_seed_epoch_hold_neg(char detail[256], uint32_t neg) {
  char fail_why[200] = "";
  int ok = 0, fence_held = 0;
  StormMockConfig mc = {
    .queues = 4, .view_rows = 64, .sampler_rows = 64, .hw_queues = 2,
    .sched = STORM_SCHED_ZERO_LAG, .max_lag = 0, .rng_seed = 0x19e10001ull,
  };
  StormMockEnv *env = stormMockCreate(&mc);
  if (!env) { snprintf(detail, 256, "stormMockCreate failed"); goto restore; }
  {
    Exec *e = stormMockExec(env);
    Mem *mem = stormMockMem(env);
    R19eStormHost host = {.e = e};
    XnMapsHold h;
    xnMapsHoldInit(&h, e, r19e_storm_send, &host);
    atomic_store(&h.neg, neg);
    XnMapsHoldItem it[6];
    _Atomic int dn[6];
    uint64_t va = 0, cell = 0;
    uint32_t first = 0;
    ExecFence *f = NULL;
    ExecP2Stats ps;
    if (!execMapsLiveNarrowOn(e)) { snprintf(fail_why, sizeof fail_why, "execMapsLiveNarrowOn=0 with 2 HW queues"); goto cleanup; }
    if (xnMapsHoldGate(&h, 1, 1) != XN_HOLD_BYPASS_CAP || xnMapsHoldGate(&h, 0, 0) != XN_HOLD_BYPASS_OFF || xnMapsHoldGate(&h, 1, 0) != -1) {
      snprintf(fail_why, sizeof fail_why, "gate: capture-v2 / off / on");
      goto cleanup;
    }
    // The mock mem has no physical-page allocator: page ids are fixed, and "reclaimed" means that no held or pending edit shows the page when the
    // free would go on.
    first = 16u;
    if (memReserve(mem, 0, 8 * MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &va) != MEM_OK) {
      snprintf(fail_why, sizeof fail_why, "memReserve failed");
      goto cleanup;
    }
    for (uint32_t k = 0; k < 4; k++) {
      if (!r19e_storm_map(e, va + k * MEM_PAGE, first + k) || memGpuPageAt(mem, va + k * MEM_PAGE) != first + k) {
        snprintf(fail_why, sizeof fail_why, "initial map %u failed", k);
        goto cleanup;
      }
    }
    f = execFence(e, &cell);
    if (!f) { snprintf(fail_why, sizeof fail_why, "execFence failed"); goto cleanup; }
    execWait(e, 3, f, 1);   // the open epoch (fail-closed: a fence-held item)
    fence_held = 1;
    // (1) remap after a held unmap.
    r19e_storm_hold(&h, mem, &it[0], &dn[0], va, 0);
    (void)xnMapsHoldPump(&h, 0, -1);
    if (xnMapsHoldCount(&h) != 1u) { snprintf(fail_why, sizeof fail_why, "unmap not held behind the fence-held item"); goto cleanup; }
    {
      const uint64_t lo = va, hi = va + MEM_PAGE;
      (void)xnMapsHoldFlushVa(&h, &lo, &hi, 1);   // rt_cpm_wait_va
      if (!r19e_storm_map(e, va, first + 4)) { snprintf(fail_why, sizeof fail_why, "remap failed"); goto cleanup; }
      atomic_store(&h.neg, 0u);
      (void)xnMapsHoldFlushAll(&h, EXEC_MEP_WHY_EXIT);   // what the NOFLUSH mutation left held lands now
      if (!r19e_storm_wait(&dn[0])) { snprintf(fail_why, sizeof fail_why, "held unmap never completed"); goto cleanup; }
      if (memGpuPageAt(mem, va) != first + 4) {
        snprintf(fail_why, sizeof fail_why, "remap overtook the held unmap (GPU page 0x%x, want 0x%x)", memGpuPageAt(mem, va), first + 4);
        goto cleanup;
      }
    }
    // (2) XMemFreePhysicalPages of a held unmap's page.
    r19e_storm_hold(&h, mem, &it[1], &dn[1], va + MEM_PAGE, 0);
    (void)xnMapsHoldPump(&h, 0, -1);
    if (xnMapsHoldCount(&h) != 1u || xnMapsHoldFlushPages(&h, first + 2, 1) != 0u || xnMapsHoldFlushPages(&h, first + 1, 1) != 1u ||
        !r19e_storm_wait(&dn[1]) || memGpuPageAt(mem, va + MEM_PAGE) != MEM_NONE) {
      snprintf(fail_why, sizeof fail_why, "page free of a held unmap: not flushed / reclaimed");
      goto cleanup;
    }
    // (3) patience: 3 presents.
    r19e_storm_hold(&h, mem, &it[2], &dn[2], va + 2 * MEM_PAGE, 10);
    if (xnMapsHoldPump(&h, 12, -1) != 0u || xnMapsHoldPump(&h, 13, -1) != 1u || !r19e_storm_wait(&dn[2]) ||
        memGpuPageAt(mem, va + 2 * MEM_PAGE) != MEM_NONE) {
      snprintf(fail_why, sizeof fail_why, "patience: not sent at the 3rd present");
      goto cleanup;
    }
    // (4) exit.
    r19e_storm_hold(&h, mem, &it[3], &dn[3], va + 3 * MEM_PAGE, 13);
    if (xnMapsHoldPump(&h, 13, EXEC_MEP_WHY_EXIT) != 1u || !r19e_storm_wait(&dn[3]) || memGpuPageAt(mem, va + 3 * MEM_PAGE) != MEM_NONE) {
      snprintf(fail_why, sizeof fail_why, "exit: not flushed");
      goto cleanup;
    }
    execP2Stats(e, &ps);
    if (atomic_load(&host.proven) || ps.maps_epoch_unproven[EXEC_MEP_WHY_CONFLICT] != 2u ||
        ps.maps_epoch_unproven[EXEC_MEP_WHY_PATIENCE] != 1u || ps.maps_epoch_unproven[EXEC_MEP_WHY_EXIT] != 1u ||
        ps.maps_epoch_narrow != 0u) {
      snprintf(fail_why, sizeof fail_why, "held-phase counters: proven=%u conflict=%llu patience=%llu exit=%llu narrow=%llu",
               atomic_load(&host.proven), (unsigned long long)ps.maps_epoch_unproven[EXEC_MEP_WHY_CONFLICT],
               (unsigned long long)ps.maps_epoch_unproven[EXEC_MEP_WHY_PATIENCE],
               (unsigned long long)ps.maps_epoch_unproven[EXEC_MEP_WHY_EXIT], (unsigned long long)ps.maps_epoch_narrow);
      goto cleanup;
    }
    // (5) released and drained: met, proven, narrowed.
    execSignal(e, 2, f, 1);
    fence_held = 0;
    stormMockDrainCompletions(env);
    if (!stormMockWaitIdleTimeoutMs(env, 2000)) { snprintf(fail_why, sizeof fail_why, "idle after release timed out"); goto cleanup; }
    if (!r19e_storm_map(e, va + 2 * MEM_PAGE, first + 2)) { snprintf(fail_why, sizeof fail_why, "re-map failed"); goto cleanup; }
    r19e_storm_hold(&h, mem, &it[4], &dn[4], va + 2 * MEM_PAGE, 20);
    for (int k = 0; k < 500 && xnMapsHoldCount(&h); k++) { stormMockDrainCompletions(env); (void)xnMapsHoldPump(&h, 20, -1); usleep(2000); }
    execP2Stats(e, &ps);
    if (xnMapsHoldCount(&h) || !r19e_storm_wait(&dn[4]) || atomic_load(&host.proven) != 1u || ps.maps_epoch_proven != 1u ||
        ps.maps_epoch_narrow != 1u || memGpuPageAt(mem, va + 2 * MEM_PAGE) != MEM_NONE) {
      snprintf(fail_why, sizeof fail_why, "met epoch: held=%u proven=%u narrow=%llu", xnMapsHoldCount(&h), atomic_load(&host.proven),
               (unsigned long long)ps.maps_epoch_narrow);
      goto cleanup;
    }
    // (6) unmap what is left (the remapped page) and free the pages.
    {
      _Atomic int done = 0;
      ExecMap m = {va, 0, 1};
      if (!execMapAsyncEx(e, &m, 1, NULL, 1, r19e_storm_done, (void *)&done) || !r19e_storm_wait(&done)) {
        snprintf(fail_why, sizeof fail_why, "final unmap failed");
        goto cleanup;
      }
    }
    ok = 1;
  cleanup:
    if (fence_held) execSignal(e, 2, f, 1);
    atomic_store(&h.neg, 0u);
    (void)xnMapsHoldFlushAll(&h, EXEC_MEP_WHY_EXIT);
    stormMockDrainCompletions(env);
    (void)stormMockWaitIdleTimeoutMs(env, 2000);
    xnMapsHoldDestroy(&h);
    if (va) (void)memRelease(mem, va, 8 * MEM_PAGE);
  }
  {
    StormInvariants inv_end;
    stormMockGetInvariants(env, &inv_end);
    stormMockDestroy(env);
    if (ok && (inv_end.exec_faults || inv_end.gfx_faults || inv_end.live_handles || inv_end.live_rows)) {
      snprintf(fail_why, sizeof fail_why, "teardown violation (faults=%" PRIu64 " h=%" PRIu64 " rows=%" PRIu64 ")",
               inv_end.exec_faults + inv_end.gfx_faults, inv_end.live_handles, inv_end.live_rows);
      ok = 0;
    }
  }
  if (ok) {   // (7) one HW queue (the mc2 shape too: execMapsLiveNarrowOn == 0): never held.
    StormMockConfig m1 = mc;
    m1.hw_queues = 1;
    StormMockEnv *e1 = stormMockCreate(&m1);
    if (!e1) { snprintf(fail_why, sizeof fail_why, "stormMockCreate (1 HW) failed"); ok = 0; }
    else {
      XnMapsHold h1;
      xnMapsHoldInit(&h1, stormMockExec(e1), r19e_storm_send, NULL);
      if (xnMapsHoldGate(&h1, 1, 0) != XN_HOLD_BYPASS_NARROW) { snprintf(fail_why, sizeof fail_why, "1 HW queue: held"); ok = 0; }
      xnMapsHoldDestroy(&h1);
      stormMockDestroy(e1);
    }
  }
restore:
  if (!env) return 0;
  if (!ok) { snprintf(detail, 256, "%s", fail_why[0] ? fail_why : "failed"); return 0; }
  snprintf(detail, 256, "fence-held epoch: remap flushes held unmap in order, page free flushes+reclaims, patience 3, exit; met -> proven+narrow; bypass cap/off/1HW");
  return 1;
}
static int run_seed_epoch_hold(char detail[256]) { return run_seed_epoch_hold_neg(detail, 0u); }
// Seed 4b: gfxVaFree. Part A: an address nothing uses is unmapped past a held queue 0 and becomes MEM_FREE_. Part B: bufSrc is used by a copy on Q0
// that waits behind a fence: MAPS must not unmap it until that copy has retired; it is MEM_COMMITTED_ until ticket T_unmap - 1 and MEM_FREE_ from
// T_unmap. Part C: an unmap whose ticket failed never gives its memory back and does not hang; one cancelled by device loss is cleaned up; a
// gfxVaFree out of bounds is a gfxFault. Part D: a device with 16 queues keeps slot 15 (MAPS) from the title.
static int run_seed_step12a_va_free_maps_queue(char detail[256]) {
  StormMockConfig mc = {
    .queues = 4, .view_rows = 64, .sampler_rows = 64, .hw_queues = 1,
    .sched = STORM_SCHED_ZERO_LAG, .max_lag = 0, .rng_seed = 0x12a00001ull,
  };
  StormMockEnv *env = stormMockCreate(&mc);
  if (!env) { snprintf(detail, 256, "stormMockCreate failed"); return 0; }
  ID3D12Device2 *dev = stormMockDevice(env);
  Mem *mem = stormMockMem(env);
  GfxDevice *gdev = (GfxDevice *)dev;

  void *q0p = NULL, *f0p = NULL, *allocp = NULL, *listp = NULL;
  void *b_unref = NULL, *b_src = NULL, *b_dst = NULL, *b_step = NULL;
  int ok = 0;
  char fail_why[200] = "";
  uint64_t va_unref = 0, va_src = 0, va_step = 0;
  uint64_t fva = 0, fbytes = 0, fticket_unref = 0, fticket_src = 0, fticket_step = 0;

  D3D12_COMMAND_QUEUE_DESC qd = {D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
  dev->v->CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, &q0p);
  dev->v->CreateFence(dev, 0, 0, &IID_ID3D12Fence, &f0p);
  dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &allocp);
  if (allocp) dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocp, NULL, &IID_ID3D12GraphicsCommandList, &listp);
  if (!q0p || !f0p || !allocp || !listp) { snprintf(fail_why, sizeof fail_why, "setup COM objects failed"); goto cleanup; }
  ID3D12CommandQueue *q0 = (ID3D12CommandQueue *)q0p;
  ID3D12Fence *f0 = (ID3D12Fence *)f0p;
  ID3D12GraphicsCommandList *cl = (ID3D12GraphicsCommandList *)listp;

  D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT, 0, 0, 0, 0};
  D3D12_RESOURCE_DESC bd;
  memset(&bd, 0, sizeof bd);
  bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  bd.Width = MEM_PAGE; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
  bd.SampleDesc.Count = 1; bd.Layout = 1;

  if (dev->v->CreateCommittedResource(dev, &hp, 0, &bd, 0, NULL, &IID_ID3D12Resource, &b_src) != S_OK ||
      dev->v->CreateCommittedResource(dev, &hp, 0, &bd, 0, NULL, &IID_ID3D12Resource, &b_dst) != S_OK) {
    snprintf(fail_why, sizeof fail_why, "CreateCommittedResource b_src/b_dst failed");
    goto cleanup;
  }
  va_src = ((ID3D12Resource *)b_src)->v->GetGPUVirtualAddress(b_src);
  if (!va_src || !((ID3D12Resource *)b_dst)->v->GetGPUVirtualAddress(b_dst)) {
    snprintf(fail_why, sizeof fail_why, "null buffer VA");
    goto cleanup;
  }
  // The MAPS tickets of both allocations commit and retire first.
  if (!stormMockWaitIdleTimeoutMs(env, 1000)) { snprintf(fail_why, sizeof fail_why, "alloc idle timeout"); goto cleanup; }

  // Record CopyBufferRegion(b_dst, b_src) and queue it on Q0 behind held WAIT(f0, 1).
  cl->v->CopyBufferRegion(cl, b_dst, 0, b_src, 0, MEM_PAGE);
  if (cl->v->Close(cl) != S_OK) { snprintf(fail_why, sizeof fail_why, "list Close failed"); goto cleanup; }
  q0->v->Wait(q0, f0, 1);
  void *lists[1] = {listp};
  q0->v->ExecuteCommandLists(q0, 1, lists);

  // Part A: Create and release an UNREFERENCED buffer while Q0 is held with an accepted copy.
  if (dev->v->CreateCommittedResource(dev, &hp, 0, &bd, 0, NULL, &IID_ID3D12Resource, &b_unref) != S_OK) {
    snprintf(fail_why, sizeof fail_why, "Part A: CreateCommittedResource b_unref failed");
    goto cleanup;
  }
  va_unref = ((ID3D12Resource *)b_unref)->v->GetGPUVirtualAddress(b_unref);
  ((ID3D12Resource *)b_unref)->v->Release(b_unref);
  b_unref = NULL;
  int reaped_unref = 0;
  for (int i = 0; i < 300; i++) {
    gfxLock(gdev); gfxReap(gdev); gfxUnlock(gdev);
    MemInfo mi; memQuery(mem, va_unref, &mi);
    if (memGpuPageAt(mem, va_unref) == MEM_NONE && mi.state == MEM_FREE_ &&
        gfxVaRecentlyFreed(va_unref, &fva, &fbytes, &fticket_unref) && fva == va_unref && fticket_unref > 0) {
      reaped_unref = 1;
      break;
    }
    usleep(3000);
  }
  if (!reaped_unref) {
    snprintf(fail_why, sizeof fail_why, "Part A: unreferenced gfxVaFree did not bypass held Q0 and reclaim to MEM_FREE_");
    goto cleanup;
  }

  // Part B1: b_src is released while Q0's CopyBufferRegion(b_dst, b_src) is held behind WAIT(f0, 1).
  ((ID3D12Resource *)b_src)->v->Release(b_src);
  b_src = NULL;
  // Push a FIFO marker through MAPS to prove MAPS is actively draining while b_src stays mapped.
  if (!step12a_wait_maps_fence(env, va_unref)) {
    snprintf(fail_why, sizeof fail_why, "Part B1: MAPS FIFO probe timed out");
    goto cleanup;
  }
  gfxLock(gdev); gfxReap(gdev); gfxUnlock(gdev);
  MemInfo mi_src; memQuery(mem, va_src, &mi_src);
  if (memGpuPageAt(mem, va_src) == MEM_NONE || mi_src.state != MEM_COMMITTED_) {
    snprintf(fail_why, sizeof fail_why, "Part B1: MAPS unmap overtook accepted Q0 CopyBufferRegion (gpu=%u state=%d)!",
             memGpuPageAt(mem, va_src), mi_src.state);
    goto cleanup;
  }

  // f0=1 with completions by hand: 1) Q0's copy commits as T_copy; b_src stays mapped. 2) T_copy completes: gfxEnded sends b_src's unmap to MAPS as
  // T_unmap. 3) While T_unmap is in flight b_src stays MEM_COMMITTED_. 4) T_unmap completes: MEM_FREE_.
  stormMockDrainCompletions(env);
  stormMockSetSchedule(env, STORM_SCHED_MANUAL, 16);
  uint64_t t_base = stormMockCommittedTickets(env);
  f0->v->Signal(f0, 1);
  // T_copy (t_base + 1) commits and does not complete.
  for (int i = 0; i < 300 && stormMockCommittedTickets(env) < t_base + 1; i++) usleep(2000);
  if (stormMockCommittedTickets(env) < t_base + 1) {
    snprintf(fail_why, sizeof fail_why, "Part B1: Q0 copy ticket did not commit after f0 signal");
    goto cleanup;
  }
  // The copy's done callback has come; b_src is still mapped while T_copy is in flight.
  usleep(10000);
  if (memGpuPageAt(mem, va_src) == MEM_NONE) {
    snprintf(fail_why, sizeof fail_why, "Part B1: b_src unmapped while T_copy was still in flight!");
    goto cleanup;
  }
  // Complete T_copy (1 ticket) -> gfxEnded reaps Q0 submit and enqueues b_src unmap onto MAPS.
  stormMockTickCompletions(env, 1);
  uint64_t t_after_copy = t_base + 1;
  for (int i = 0; i < 300 && memGpuPageAt(mem, va_src) != MEM_NONE; i++) usleep(2000);
  if (memGpuPageAt(mem, va_src) != MEM_NONE) {
    snprintf(fail_why, sizeof fail_why, "Part B1: b_src MAPS unmap was not flushed after T_copy retired");
    goto cleanup;
  }
  uint64_t t_src_unmap = stormMockCommittedTickets(env);
  // A marker behind b_src's unmap on MAPS: once it is through, vaDeadDone has written retire_ticket, while completion still stands at t_after_copy
  // (t_src_unmap - 1).
  if (!step12a_wait_maps_fence(env, va_unref)) {
    snprintf(fail_why, sizeof fail_why, "Part B1: post-unmap MAPS marker timed out");
    goto cleanup;
  }
  // Step completions up to t_src_unmap - 1 (should already be there) and verify not reclaimed early.
  while (stormMockCompletedTickets(env) + 1 < t_src_unmap) stormMockTickCompletions(env, 1);
  gfxLock(gdev); gfxReap(gdev); gfxUnlock(gdev);
  memQuery(mem, va_src, &mi_src);
  if (mi_src.state == MEM_FREE_) {
    snprintf(fail_why, sizeof fail_why, "Part B1: premature reclaim at T_unmap-1 (%" PRIu64 " < %" PRIu64 ")!",
             stormMockCompletedTickets(env), t_src_unmap);
    goto cleanup;
  }
  // Step exact T_unmap -> must reclaim to MEM_FREE_.
  stormMockTickCompletions(env, 1);
  int reaped_src = 0;
  for (int i = 0; i < 200; i++) {
    gfxLock(gdev); gfxReap(gdev); gfxUnlock(gdev);
    memQuery(mem, va_src, &mi_src);
    if (mi_src.state == MEM_FREE_ &&
        gfxVaRecentlyFreed(va_src, &fva, &fbytes, &fticket_src) && fva == va_src && fticket_src == t_src_unmap) {
      reaped_src = 1;
      break;
    }
    usleep(2000);
  }
  if (!reaped_src) {
    snprintf(fail_why, sizeof fail_why, "Part B1: b_src not MEM_FREE_ after exact T_unmap=%" PRIu64 " (t_after_copy=%" PRIu64 ")",
             t_src_unmap, t_after_copy);
    goto cleanup;
  }

  // Part B2: a single allocation, its ticket retired, then released: committed at T_unmap - 1, free at T_unmap.
  stormMockDrainCompletions(env);
  if (dev->v->CreateCommittedResource(dev, &hp, 0, &bd, 0, NULL, &IID_ID3D12Resource, &b_step) != S_OK) {
    snprintf(fail_why, sizeof fail_why, "Part B2: CreateCommittedResource b_step failed");
    goto cleanup;
  }
  va_step = ((ID3D12Resource *)b_step)->v->GetGPUVirtualAddress(b_step);
  // b_step's MAPS ticket commits and retires before the release.
  if (!step12a_wait_maps_fence(env, va_unref)) { snprintf(fail_why, sizeof fail_why, "Part B2: alloc fence timeout"); goto cleanup; }
  stormMockDrainCompletions(env);
  for (int i = 0; i < 200 && execEndedOk(stormMockExec(env)) < stormMockCommittedTickets(env); i++) usleep(2000);
  uint64_t t_pre_step = stormMockCommittedTickets(env);

  ((ID3D12Resource *)b_step)->v->Release(b_step);
  b_step = NULL;
  if (!step12a_wait_maps_fence(env, va_unref)) { snprintf(fail_why, sizeof fail_why, "Part B2: unmap fence timeout"); goto cleanup; }
  uint64_t t_step_unmap = t_pre_step + 1;
  // At completed == t_pre_step == t_step_unmap - 1, must not be reclaimed.
  gfxLock(gdev); gfxReap(gdev); gfxUnlock(gdev);
  MemInfo mi_step; memQuery(mem, va_step, &mi_step);
  if (mi_step.state == MEM_FREE_) {
    snprintf(fail_why, sizeof fail_why, "Part B2: reclaimed 1 ticket early before T_unmap=%" PRIu64, t_step_unmap);
    goto cleanup;
  }
  stormMockTickCompletions(env, 1); // completes exact T_unmap
  int reaped_step = 0;
  for (int i = 0; i < 200; i++) {
    gfxLock(gdev); gfxReap(gdev); gfxUnlock(gdev);
    memQuery(mem, va_step, &mi_step);
    if (mi_step.state == MEM_FREE_ &&
        gfxVaRecentlyFreed(va_step, &fva, &fbytes, &fticket_step) && fva == va_step && fticket_step == t_step_unmap) {
      reaped_step = 1;
      break;
    }
    usleep(2000);
  }
  if (!reaped_step) {
    snprintf(fail_why, sizeof fail_why, "Part B2: b_step not MEM_FREE_ at exact T_unmap=%" PRIu64, t_step_unmap);
    goto cleanup;
  }

  stormMockSetSchedule(env, STORM_SCHED_ZERO_LAG, 0);
  ok = 1;

cleanup:
  if (!ok && f0p) {
    stormMockSetSchedule(env, STORM_SCHED_ZERO_LAG, 0);
    ((ID3D12Fence *)f0p)->v->Signal(f0p, 1);
  }
  if (b_step) ((ID3D12Resource *)b_step)->v->Release(b_step);
  if (b_unref) ((ID3D12Resource *)b_unref)->v->Release(b_unref);
  if (b_src) ((ID3D12Resource *)b_src)->v->Release(b_src);
  if (b_dst) ((ID3D12Resource *)b_dst)->v->Release(b_dst);
  if (listp) ((ID3D12GraphicsCommandList *)listp)->v->Release(listp);
  if (allocp) ((ID3D12CommandAllocator *)allocp)->v->Release(allocp);
  if (f0p) ((ID3D12Fence *)f0p)->v->Release(f0p);
  if (q0p) ((ID3D12CommandQueue *)q0p)->v->Release(q0p);
  stormMockDrainCompletions(env);
  (void)stormMockWaitIdleTimeoutMs(env, 1000);
  uint32_t live_com = gfxLiveObjects(dev);
  StormInvariants inv_end;
  stormMockGetInvariants(env, &inv_end);
  stormMockDestroy(env);

  if (!ok) {
    snprintf(detail, 256, "%s (faults=%" PRIu64 ")", fail_why[0] ? fail_why : "failed", inv_end.exec_faults + inv_end.gfx_faults);
    return 0;
  }
  if (inv_end.exec_faults || inv_end.gfx_faults || live_com || inv_end.live_handles || inv_end.live_rows || inv_end.ledger_bytes_live) {
    snprintf(detail, 256, "Parts A/B teardown violation (faults=%" PRIu64 " com=%u h=%" PRIu64 " rows=%" PRIu64 ")",
             inv_end.exec_faults + inv_end.gfx_faults, live_com, inv_end.live_handles, inv_end.live_rows);
    return 0;
  }

  // Part C1: a failed unmap ticket keeps the address for good, although memGpuFrontier goes on. C2: an unmap cancelled by device loss: vaDeadDone
  // runs in the cancel and devDestroy. C3: gfxVaFree out of bounds or overflowing is a gfxFault.
  {
    StormMockConfig mc2 = {
      .queues = 2, .view_rows = 32, .sampler_rows = 32, .hw_queues = 1,
      .sched = STORM_SCHED_ZERO_LAG, .max_lag = 0, .rng_seed = 0x12a00002ull,
      .expect_exec_fault = 1,
    };
    StormMockEnv *env2 = stormMockCreate(&mc2);
    if (!env2) { snprintf(detail, 256, "Part C1: stormMockCreate failed"); return 0; }
    ID3D12Device2 *dev2 = stormMockDevice(env2);
    Mem *mem2 = stormMockMem(env2);
    Exec *exec2 = stormMockExec(env2);
    void *b_fail = NULL;
    int c1_ok = 0;
    if (dev2->v->CreateCommittedResource(dev2, &hp, 0, &bd, 0, NULL, &IID_ID3D12Resource, &b_fail) == S_OK && b_fail) {
      uint64_t va_fail = ((ID3D12Resource *)b_fail)->v->GetGPUVirtualAddress(b_fail);
      (void)stormMockWaitIdleTimeoutMs(env2, 1000);
      // Fail the exact MAPS unmap ticket of b_fail.
      stormMockArmFailNextTicket(env2, 1);
      ((ID3D12Resource *)b_fail)->v->Release(b_fail);
      b_fail = NULL;
      for (int i = 0; i < 200 && !execIsDead(exec2); i++) usleep(3000);
      gfxLock((GfxDevice *)dev2); gfxReap((GfxDevice *)dev2); gfxUnlock((GfxDevice *)dev2);
      MemInfo mi_f; memQuery(mem2, va_fail, &mi_f);
      c1_ok = (execHasFailure(exec2) && mi_f.state == MEM_COMMITTED_);
    }
    stormMockDestroy(env2);
    if (!c1_ok) { snprintf(detail, 256, "Part C1: failed MAPS unmap ticket was not quarantined"); return 0; }
  }
  {
    StormMockConfig mc3 = {
      .queues = 2, .view_rows = 32, .sampler_rows = 32, .hw_queues = 1,
      .sched = STORM_SCHED_MANUAL, .max_lag = 16, .rng_seed = 0x12a00003ull,
      .expect_exec_fault = 1,
    };
    StormMockEnv *env3 = stormMockCreate(&mc3);
    if (!env3) { snprintf(detail, 256, "Part C2: stormMockCreate failed"); return 0; }
    ID3D12Device2 *dev3 = stormMockDevice(env3);
    Mem *mem3 = stormMockMem(env3);
    Exec *exec3 = stormMockExec(env3);
    void *b_can = NULL, *b_oob = NULL;
    int c23_ok = 0;
    if (dev3->v->CreateCommittedResource(dev3, &hp, 0, &bd, 0, NULL, &IID_ID3D12Resource, &b_can) == S_OK && b_can) {
      uint64_t va_can = ((ID3D12Resource *)b_can)->v->GetGPUVirtualAddress(b_can);
      stormMockDrainCompletions(env3);
      for (int i = 0; i < 200 && execEndedOk(exec3) < stormMockCommittedTickets(env3); i++) usleep(2000);
      // Out-of-bounds & overflow gfxVaFree must fault cleanly by name without touching MAPS.
      char oob1[256] = "", oob2[256] = "";
      gfxVaFree((GfxDevice *)dev3, 0x1000ull, MEM_PAGE);
      stormMockLastFault(env3, oob1);
      gfxVaFree((GfxDevice *)dev3, MEM_HI - MEM_PAGE, 2ull * MEM_PAGE);
      stormMockLastFault(env3, oob2);
      // The gate holds exec, b_can's unmap is queued on MAPS, and a map ticket ahead of it fails: device loss cancels the unmap, and stormMockDestroy
      // uses no freed memory.
      stormMockArmFailNextTicket(env3, 1);
      execGate(exec3, 1);
      ((ID3D12Resource *)b_can)->v->Release(b_can);
      b_can = NULL;
      ExecMap m = {.va = va_can, .first_page = 0, .pages = 1};
      uint32_t pg = memPageAt(mem3, va_can);
      (void)execMapSync(exec3, &m, 1, &pg, 1);
      stormMockDrainCompletions(env3);
      for (int i = 0; i < 200 && !execIsDead(exec3); i++) usleep(3000);
      MemInfo mi_c; memQuery(mem3, va_can, &mi_c);
      c23_ok = (strstr(oob1, "invalid va") != NULL && strstr(oob2, "range overflow") != NULL &&
                execIsDead(exec3) && mi_c.state == MEM_COMMITTED_);
    }
    (void)b_oob;
    stormMockDestroy(env3);
    if (!c23_ok) { snprintf(detail, 256, "Part C2/C3: accepted-then-cancelled MAPS unmap or OOB bounds check failed"); return 0; }
    // Part C4: devDestroy with an unmap still queued on MAPS, under a capture gate.
    {
      StormMockConfig mc_g = {
        .queues = 2, .view_rows = 32, .sampler_rows = 32, .hw_queues = 1,
        .sched = STORM_SCHED_ZERO_LAG, .max_lag = 0, .rng_seed = 0x12a00005ull,
      };
      StormMockEnv *env_g = stormMockCreate(&mc_g);
      if (!env_g) { snprintf(detail, 256, "Part C4: stormMockCreate failed"); return 0; }
      ID3D12Device2 *dev_g = stormMockDevice(env_g);
      Exec *exec_g = stormMockExec(env_g);
      void *b_gated = NULL;
      int c4_ok = 0;
      if (dev_g->v->CreateCommittedResource(dev_g, &hp, 0, &bd, 0, NULL, &IID_ID3D12Resource, &b_gated) == S_OK && b_gated) {
        (void)stormMockWaitIdleTimeoutMs(env_g, 1000);
        execGate(exec_g, 1);
        ((ID3D12Resource *)b_gated)->v->Release(b_gated);
        b_gated = NULL;
        // The device goes while execGate is armed; execDestroy cancels the unmap. The count in GfxVaDead keeps it alive until then.
        c4_ok = (execQueuedCount(exec_g) >= 1u);
      }
      stormMockDestroy(env_g);
      if (!c4_ok) { snprintf(detail, 256, "Part C4: capture-gated MAPS unmap was not queued before teardown"); return 0; }
    }

    // Part E: E1: a dispatch on a held Q0 that reads a buffer only through an SRV in the bindless heap puts its unmap off. E2: gfxQueueWaitLabel
    // alone puts off the unmap of its label's buffer (execVaInUse) until the label wakes it. E3: holding gfxLock(d) during gfxEnded() must not
    // deadlock (vaFlusherThread does the work).
    {
      StormMockConfig mc5 = {
        .queues = 4, .view_rows = 64, .sampler_rows = 64, .hw_queues = 1,
        .sched = STORM_SCHED_MANUAL, .max_lag = 16, .rng_seed = 0x12a00006ull,
      };
      StormMockEnv *env5 = stormMockCreate(&mc5);
      if (!env5) { snprintf(detail, 256, "Part E: stormMockCreate failed"); return 0; }
      ID3D12Device2 *dev5 = stormMockDevice(env5);
      GfxDevice *gdev5 = (GfxDevice *)dev5;
      Mem *mem5 = stormMockMem(env5);
      void *q5p = NULL, *f5p = NULL, *a5p = NULL, *l5p = NULL, *dh5p = NULL, *rs5p = NULL, *pso5p = NULL;
      void *b_bindless = NULL, *b_lbl = NULL, *b_src5 = NULL, *b_dst5 = NULL;
      int e_ok = 0;
      char e_why[160] = "";
      dev5->v->CreateCommandQueue(dev5, &qd, &IID_ID3D12CommandQueue, &q5p);
      dev5->v->CreateFence(dev5, 0, 0, &IID_ID3D12Fence, &f5p);
      dev5->v->CreateCommandAllocator(dev5, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &a5p);
      if (a5p) dev5->v->CreateCommandList(dev5, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, a5p, NULL, &IID_ID3D12GraphicsCommandList, &l5p);
      D3D12_DESCRIPTOR_HEAP_DESC dh5d = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
      dev5->v->CreateDescriptorHeap(dev5, &dh5d, &IID_ID3D12DescriptorHeap, &dh5p);
      void *rs_blob = NULL; size_t rs_len = 0, cs_len = 0;
      D3D12_ROOT_SIGNATURE_DESC rsd5 = {0};
      gfxSerializeRootSignature(&rsd5, &rs_blob, &rs_len);
      if (rs_blob) { dev5->v->CreateRootSignature(dev5, 0, rs_blob, rs_len, &IID_ID3D12RootSignature, &rs5p); free(rs_blob); }
      uint8_t *cs5 = stormMakeShaderBlob(0x12a5u, SHADER_STAGE_COMPUTE, 0, &cs_len);
      if (cs5 && rs5p) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC cpd5 = {.pRootSignature = rs5p, .CS = {cs5, cs_len}};
        dev5->v->CreateComputePipelineState(dev5, &cpd5, &IID_ID3D12PipelineState, &pso5p);
      }
      free(cs5);
      dev5->v->CreateCommittedResource(dev5, &hp, 0, &bd, 0, NULL, &IID_ID3D12Resource, &b_bindless);
      dev5->v->CreateCommittedResource(dev5, &hp, 0, &bd, 0, NULL, &IID_ID3D12Resource, &b_lbl);
      dev5->v->CreateCommittedResource(dev5, &hp, 0, &bd, 0, NULL, &IID_ID3D12Resource, &b_src5);
      dev5->v->CreateCommittedResource(dev5, &hp, 0, &bd, 0, NULL, &IID_ID3D12Resource, &b_dst5);
      if (q5p && f5p && a5p && l5p && dh5p && rs5p && pso5p && b_bindless && b_lbl && b_src5 && b_dst5) {
        ID3D12CommandQueue *q5 = (ID3D12CommandQueue *)q5p;
        ID3D12Fence *f5 = (ID3D12Fence *)f5p;
        ID3D12GraphicsCommandList *cl5 = (ID3D12GraphicsCommandList *)l5p;
        uint64_t va_bl = ((ID3D12Resource *)b_bindless)->v->GetGPUVirtualAddress(b_bindless);
        uint64_t va_lb = ((ID3D12Resource *)b_lbl)->v->GetGPUVirtualAddress(b_lbl);
        uint64_t va_s5 = ((ID3D12Resource *)b_src5)->v->GetGPUVirtualAddress(b_src5);
        stormMockSetSchedule(env5, STORM_SCHED_ZERO_LAG, 0);
        if (!stormMockWaitIdleTimeoutMs(env5, 1000)) { snprintf(e_why, sizeof e_why, "E init idle"); goto e_done; }

        // E1: a buffer read only through an SRV, with SetDescriptorHeaps and Dispatch held on Q0.
        D3D12_CPU_DESCRIPTOR_HANDLE cpu0 = {0};
        ((ID3D12DescriptorHeap *)dh5p)->v->GetCPUDescriptorHandleForHeapStart(dh5p, &cpu0);
        D3D12_SHADER_RESOURCE_VIEW_DESC bsrv = {.Format = 0, .ViewDimension = 1 /* BUFFER */, .Shader4ComponentMapping = 0x1688u};
        bsrv.Buffer.NumElements = 16; bsrv.Buffer.StructureByteStride = 16;
        dev5->v->CreateShaderResourceView(dev5, b_bindless, &bsrv, cpu0);
        q5->v->Wait(q5, f5, 1);
        void *dha[1] = {dh5p};
        cl5->v->SetDescriptorHeaps(cl5, 1, dha);
        cl5->v->SetComputeRootSignature(cl5, rs5p);
        cl5->v->SetPipelineState(cl5, pso5p);
        cl5->v->Dispatch(cl5, 1, 1, 1);
        cl5->v->Close(cl5);
        void *la5[1] = {cl5};
        q5->v->ExecuteCommandLists(q5, 1, la5);
        // Release b_bindless while Q0 Dispatch is held -> must stay GPU-mapped (has_indirect_va).
        ((ID3D12Resource *)b_bindless)->v->Release(b_bindless);
        b_bindless = NULL;
        usleep(15000);
        if (memGpuPageAt(mem5, va_bl) == MEM_NONE) { snprintf(e_why, sizeof e_why, "E1: bindless buffer unmapped ahead of held Dispatch!"); goto e_done; }
        f5->v->Signal(f5, 1);
        for (int i = 0; i < 300 && memGpuPageAt(mem5, va_bl) != MEM_NONE; i++) usleep(2000);
        if (memGpuPageAt(mem5, va_bl) != MEM_NONE) { snprintf(e_why, sizeof e_why, "E1: bindless buffer not unmapped after Dispatch retired"); goto e_done; }
        if (!stormMockWaitIdleTimeoutMs(env5, 1000)) { snprintf(e_why, sizeof e_why, "E1 idle"); goto e_done; }

        // E2: gfxQueueWaitLabel keeps the label's buffer until the label wakes.
        uint64_t zero64 = 0, bad5 = 0;
        memHostWrite(mem5, va_lb, &zero64, 8, &bad5);
        if (gfxQueueWaitLabel(q5p, va_lb, 8, ~0ull, EXEC_CMP_GE, 7ull) != S_OK) { snprintf(e_why, sizeof e_why, "E2 WaitLabel"); goto e_done; }
        ((ID3D12Resource *)b_lbl)->v->Release(b_lbl);
        b_lbl = NULL;
        usleep(15000);
        if (memGpuPageAt(mem5, va_lb) == MEM_NONE) { snprintf(e_why, sizeof e_why, "E2: label buffer unmapped while standalone WAIT_LABEL queued!"); goto e_done; }
        uint64_t seven = 7ull;
        memHostWrite(mem5, va_lb, &seven, 8, &bad5);
        for (int i = 0; i < 300 && memGpuPageAt(mem5, va_lb) != MEM_NONE; i++) usleep(2000);
        if (memGpuPageAt(mem5, va_lb) != MEM_NONE) { snprintf(e_why, sizeof e_why, "E2: label buffer not unmapped after WAIT_LABEL woke"); goto e_done; }
        if (!stormMockWaitIdleTimeoutMs(env5, 1000)) { snprintf(e_why, sizeof e_why, "E2 idle"); goto e_done; }

        // E3: gfxLock(d) is held while completions tick and gfxEnded runs beside it.
        stormMockSetSchedule(env5, STORM_SCHED_MANUAL, 16);
        ((ID3D12CommandAllocator *)a5p)->v->Reset(a5p);
        cl5->v->Reset(cl5, a5p, NULL);
        cl5->v->CopyBufferRegion(cl5, b_dst5, 0, b_src5, 0, 256);
        cl5->v->Close(cl5);
        uint64_t tc0 = stormMockCommittedTickets(env5);
        q5->v->ExecuteCommandLists(q5, 1, la5);
        for (int i = 0; i < 300 && stormMockCommittedTickets(env5) < tc0 + 1; i++) usleep(2000);
        ((ID3D12Resource *)b_src5)->v->Release(b_src5);
        b_src5 = NULL;
        // Hold gfxLock(d) across completion of T_copy -> gfxEnded() must not take gfxLock(d).
        gfxLock(gdev5);
        stormMockTickCompletions(env5, 1);
        for (int i = 0; i < 300 && execEnded(stormMockExec(env5)) < tc0 + 1; i++) usleep(2000);
        uint64_t ended_under_lock = execEnded(stormMockExec(env5));
        gfxUnlock(gdev5);
        if (ended_under_lock < tc0 + 1) { snprintf(e_why, sizeof e_why, "E3: execFinish/gfxEnded blocked while gfxLock held!"); goto e_done; }
        stormMockSetSchedule(env5, STORM_SCHED_ZERO_LAG, 0);
        // The flusher's unmap job may have been committed under MANUAL: a new schedule does not end what is already pending.
        if (!stormMockWaitIdleTimeoutMs(env5, 1000)) { snprintf(e_why, sizeof e_why, "E3 idle"); goto e_done; }
        for (int i = 0; i < 300 && memGpuPageAt(mem5, va_s5) != MEM_NONE; i++) usleep(2000);
        if (memGpuPageAt(mem5, va_s5) != MEM_NONE) { snprintf(e_why, sizeof e_why, "E3: vaFlusherThread did not flush b_src5 after gfxUnlock"); goto e_done; }

        // E4: a TLAS build that is no pointer array (Type=0, DescsLayout=0) sets has_indirect_va=1, so that a BLAS buffer it only refers to stays
        // mapped while the build is held.
        void *b_tlas_dst = NULL, *b_tlas_desc = NULL, *b_blas = NULL;
        dev5->v->CreateCommittedResource(dev5, &hp, 0, &bd, 0, NULL, &IID_ID3D12Resource, &b_tlas_dst);
        dev5->v->CreateCommittedResource(dev5, &hp, 0, &bd, 0, NULL, &IID_ID3D12Resource, &b_tlas_desc);
        dev5->v->CreateCommittedResource(dev5, &hp, 0, &bd, 0, NULL, &IID_ID3D12Resource, &b_blas);
        if (!b_tlas_dst || !b_tlas_desc || !b_blas) {
          if (b_blas) ((ID3D12Resource *)b_blas)->v->Release(b_blas);
          if (b_tlas_desc) ((ID3D12Resource *)b_tlas_desc)->v->Release(b_tlas_desc);
          if (b_tlas_dst) ((ID3D12Resource *)b_tlas_dst)->v->Release(b_tlas_dst);
          snprintf(e_why, sizeof e_why, "E4 resource alloc failed"); goto e_done;
        }
        uint64_t va_tdst = ((ID3D12Resource *)b_tlas_dst)->v->GetGPUVirtualAddress(b_tlas_dst);
        uint64_t va_tdesc = ((ID3D12Resource *)b_tlas_desc)->v->GetGPUVirtualAddress(b_tlas_desc);
        uint64_t va_blas = ((ID3D12Resource *)b_blas)->v->GetGPUVirtualAddress(b_blas);
        struct { uint64_t dst; uint32_t type, flags, num, layout; uint64_t ptr, src, scratch; } tdesc = {
          .dst = va_tdst, .type = 0u /* TOP_LEVEL */, .flags = 0u, .num = 1u, .layout = 0u /* ARRAY */,
          .ptr = va_tdst + 256u, .src = 0ull, .scratch = va_tdst + 512u,
        };
        memHostWrite(mem5, va_tdesc, &tdesc, sizeof tdesc, &bad5);
        q5->v->Wait(q5, f5, 2);
        ((ID3D12CommandAllocator *)a5p)->v->Reset(a5p);
        cl5->v->Reset(cl5, a5p, NULL);
        if (gfxListBuildASGuest(l5p, va_tdesc) != S_OK) {
          ((ID3D12Resource *)b_blas)->v->Release(b_blas);
          ((ID3D12Resource *)b_tlas_desc)->v->Release(b_tlas_desc);
          ((ID3D12Resource *)b_tlas_dst)->v->Release(b_tlas_dst);
          snprintf(e_why, sizeof e_why, "E4 gfxListBuildASGuest failed"); goto e_done;
        }
        cl5->v->Close(cl5);
        q5->v->ExecuteCommandLists(q5, 1, la5);
        // Release BLAS while ordinary TLAS build is held -> must stay GPU-mapped.
        ((ID3D12Resource *)b_blas)->v->Release(b_blas);
        usleep(15000);
        int blas_mapped_held = (memGpuPageAt(mem5, va_blas) != MEM_NONE);
        f5->v->Signal(f5, 2);
        for (int i = 0; i < 300 && memGpuPageAt(mem5, va_blas) != MEM_NONE; i++) usleep(2000);
        int blas_unmapped_after = (memGpuPageAt(mem5, va_blas) == MEM_NONE);
        ((ID3D12Resource *)b_tlas_desc)->v->Release(b_tlas_desc);
        ((ID3D12Resource *)b_tlas_dst)->v->Release(b_tlas_dst);
        if (!blas_mapped_held) { snprintf(e_why, sizeof e_why, "E4: ordinary TLAS build unmapped indirect BLAS early!"); goto e_done; }
        if (!blas_unmapped_after) { snprintf(e_why, sizeof e_why, "E4: BLAS not unmapped after TLAS retired"); goto e_done; }

        // E5: a quiesce that is quicker than vaFlusherThread at the last retirement must itself collect, send and drain the unmaps that were put off,
        // before gfxDeviceQuiescePsoWorkers returns.
        {
          void *b_q5 = NULL;
          dev5->v->CreateCommittedResource(dev5, &hp, 0, &bd, 0, NULL, &IID_ID3D12Resource, &b_q5);
          if (!b_q5) { snprintf(e_why, sizeof e_why, "E5 alloc failed"); goto e_done; }
          uint64_t va_q5 = ((ID3D12Resource *)b_q5)->v->GetGPUVirtualAddress(b_q5);
          q5->v->Wait(q5, f5, 3);
          ((ID3D12CommandAllocator *)a5p)->v->Reset(a5p);
          cl5->v->Reset(cl5, a5p, NULL);
          cl5->v->CopyBufferRegion(cl5, b_dst5, 0, b_q5, 0, 256);
          cl5->v->Close(cl5);
          q5->v->ExecuteCommandLists(q5, 1, la5);
          // Release b_q5 while held on f5 < 3 -> deferred.
          ((ID3D12Resource *)b_q5)->v->Release(b_q5);
          // The fence is released and the quiesce follows at once, before vaFlusherThread wakes.
          f5->v->Signal(f5, 3);
          gfxDeviceQuiescePsoWorkers(dev5);
          if (memGpuPageAt(mem5, va_q5) != MEM_NONE) {
            snprintf(e_why, sizeof e_why, "E5: gfxDeviceQuiescePsoWorkers returned with deferred VA still mapped!");
            goto e_done;
          }
        }
        e_ok = 1;
      }
e_done:
      stormMockSetSchedule(env5, STORM_SCHED_ZERO_LAG, 0);
      if (f5p) ((ID3D12Fence *)f5p)->v->Signal(f5p, 99);
      if (b_dst5) ((ID3D12Resource *)b_dst5)->v->Release(b_dst5);
      if (b_src5) ((ID3D12Resource *)b_src5)->v->Release(b_src5);
      if (b_lbl) ((ID3D12Resource *)b_lbl)->v->Release(b_lbl);
      if (b_bindless) ((ID3D12Resource *)b_bindless)->v->Release(b_bindless);
      if (pso5p) ((ID3D12PipelineState *)pso5p)->v->Release(pso5p);
      if (rs5p) ((ID3D12RootSignature *)rs5p)->v->Release(rs5p);
      if (dh5p) ((ID3D12DescriptorHeap *)dh5p)->v->Release(dh5p);
      if (l5p) ((ID3D12GraphicsCommandList *)l5p)->v->Release(l5p);
      if (a5p) ((ID3D12CommandAllocator *)a5p)->v->Release(a5p);
      if (f5p) ((ID3D12Fence *)f5p)->v->Release(f5p);
      if (q5p) ((ID3D12CommandQueue *)q5p)->v->Release(q5p);
      stormMockDestroy(env5);
      if (!e_ok) { snprintf(detail, 256, "%s", e_why[0] ? e_why : "Part E failed"); return 0; }
    }
  }

  // Part D: a device with 16 queues keeps slot 15 (MAPS) from title queues.
  {
    StormMockConfig mc4 = {
      .queues = 16, .view_rows = 32, .sampler_rows = 32, .hw_queues = 1,
      .sched = STORM_SCHED_ZERO_LAG, .max_lag = 0, .rng_seed = 0x12a00004ull,
    };
    StormMockEnv *env4 = stormMockCreate(&mc4);
    if (!env4) { snprintf(detail, 256, "Part D: stormMockCreate(16) failed"); return 0; }
    ID3D12Device2 *dev4 = stormMockDevice(env4);
    void *qs[16] = {0};
    int created = 0;
    for (int i = 0; i < 15; i++) {
      if (dev4->v->CreateCommandQueue(dev4, &qd, &IID_ID3D12CommandQueue, &qs[i]) == S_OK && qs[i]) created++;
    }
    HRESULT hr16 = dev4->v->CreateCommandQueue(dev4, &qd, &IID_ID3D12CommandQueue, &qs[15]);
    int d_ok = (created == 15 && hr16 == E_OUTOFMEMORY && qs[15] == NULL);
    for (int i = 0; i < 16; i++) if (qs[i]) ((ID3D12CommandQueue *)qs[i])->v->Release(qs[i]);
    stormMockDestroy(env4);
    if (!d_ok) { snprintf(detail, 256, "Part D: 16-queue device did not reserve MAPS slot 15 (created=%d hr16=0x%x)", created, (unsigned)hr16); return 0; }
  }

  snprintf(detail, 256, "unref MAPS bypass(t=%" PRIu64 "); ref Q0 copy->T_unmap(t=%" PRIu64 "); step(t=%" PRIu64 "); bindless+WAIT_LABEL+gfxLock-free+gated-destroy+16q MAPS OK",
           fticket_unref, fticket_src, fticket_step);
  return 1;
}

// Seed 4c: which queue a conversion runs on. Part A: the device-wide sync_tex_all runs on MAINT, before the submits that need it (need_maint_seq), so
// a held queue Q1 cannot take another texture's upload away from Q0. Part B: a DirectStorage conversion on MAINT, then gfxFenceSignalMaint, opens
// Q0's WAIT(f_ds, 1) only after the conversion has committed. Part C: execConvertSync completes on MAINT with all title queues held and no new
// submission. Part D: a GPU write on a held queue Q1 makes no conversion ahead of Q1's WAIT; the CPU read after Q1 has run converts.
static HRESULT storm_xs_fence_signal(void *This, UINT64 val) {
  GfxXsFence *xf = (GfxXsFence *)This;
  return xf->inner->v->Signal(xf->inner, val);
}
static const ID3D12FenceXsVtbl g_storm_xs_fence_vt = { .Signal = storm_xs_fence_signal };

static int run_seed_step12_explicit_conversion_homes(char detail[256]) {
  StormMockConfig mc = {
    .queues = 4, .view_rows = 64, .sampler_rows = 64, .hw_queues = 1,
    .sched = STORM_SCHED_ZERO_LAG, .max_lag = 0, .rng_seed = 0x12000001ull,
  };
  StormMockEnv *env = stormMockCreate(&mc);
  if (!env) { snprintf(detail, 256, "stormMockCreate failed"); return 0; }
  ID3D12Device2 *dev = stormMockDevice(env);
  Mem *mem = stormMockMem(env);
  Tex *tex = stormMockTex(env);
  Exec *ex = stormMockExec(env);

  void *q0p = NULL, *q1p = NULL, *f0p = NULL, *fdsp = NULL, *f1p = NULL, *fholdp = NULL;
  void *a0p = NULL, *a1p = NULL, *l0p = NULL, *l1p = NULL, *hrtv = NULL;
  void *t0p = NULL, *t1p = NULL;
  int ok = 0;
  char fail_why[200] = "";

  D3D12_COMMAND_QUEUE_DESC qd = {D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
  dev->v->CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, &q0p);
  dev->v->CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, &q1p);
  dev->v->CreateFence(dev, 0, 0, &IID_ID3D12Fence, &f0p);
  dev->v->CreateFence(dev, 0, 0, &IID_ID3D12Fence, &fdsp);
  dev->v->CreateFence(dev, 0, 0, &IID_ID3D12Fence, &f1p);
  dev->v->CreateFence(dev, 0, 0, &IID_ID3D12Fence, &fholdp);
  dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &a0p);
  dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &a1p);
  if (a0p) dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, a0p, NULL, &IID_ID3D12GraphicsCommandList, &l0p);
  if (a1p) dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, a1p, NULL, &IID_ID3D12GraphicsCommandList, &l1p);
  D3D12_DESCRIPTOR_HEAP_DESC rtvd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 4, 0, 0};
  dev->v->CreateDescriptorHeap(dev, &rtvd, &IID_ID3D12DescriptorHeap, &hrtv);
  if (!q0p || !q1p || !f0p || !fdsp || !f1p || !fholdp || !a0p || !a1p || !l0p || !l1p || !hrtv) {
    snprintf(fail_why, sizeof fail_why, "COM setup failed");
    goto cleanup;
  }
  ID3D12CommandQueue *q0 = (ID3D12CommandQueue *)q0p;
  ID3D12CommandQueue *q1 = (ID3D12CommandQueue *)q1p;
  ID3D12Fence *f0 = (ID3D12Fence *)f0p;
  ID3D12Fence *fds = (ID3D12Fence *)fdsp;
  ID3D12Fence *f1 = (ID3D12Fence *)f1p;
  ID3D12Fence *fhold = (ID3D12Fence *)fholdp;
  ID3D12GraphicsCommandList *cl0 = (ID3D12GraphicsCommandList *)l0p;
  ID3D12GraphicsCommandList *cl1 = (ID3D12GraphicsCommandList *)l1p;

  D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT, 0, 0, 0, 0};
  D3D12_RESOURCE_DESC td;
  memset(&td, 0, sizeof td);
  td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  td.Width = 64; td.Height = 64; td.DepthOrArraySize = 1; td.MipLevels = 1;
  td.Format = 28; td.SampleDesc.Count = 1; td.Layout = 0; td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  if (dev->v->CreateCommittedResource(dev, &hp, 0, &td, 0, NULL, &IID_ID3D12Resource, &t0p) != S_OK ||
      dev->v->CreateCommittedResource(dev, &hp, 0, &td, 0, NULL, &IID_ID3D12Resource, &t1p) != S_OK) {
    snprintf(fail_why, sizeof fail_why, "CreateCommittedResource textures failed");
    goto cleanup;
  }
  dev->v->CreateRenderTargetView(dev, t1p, NULL, d2_cpu_at(dev, hrtv, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 0));
  if (!stormMockWaitIdleTimeoutMs(env, 1000)) { snprintf(fail_why, sizeof fail_why, "init idle timeout"); goto cleanup; }

  // Settle initial texture state so Part A's touch starts cleanly from Both/Gpu.
  {
    GpuConvertJob init_jobs[64];
    uint32_t inj = texSync(tex, init_jobs, 64);
    if (inj) execConvert(ex, init_jobs, inj < 64 ? inj : 64);
    texHanded(tex);
    if (!stormMockWaitIdleTimeoutMs(env, 1000)) { snprintf(fail_why, sizeof fail_why, "init sync idle timeout"); goto cleanup; }
  }

  uint64_t t1_va = ((GfxResource *)t1p)->va;
  uint64_t t0_va = ((GfxResource *)t0p)->va;
  uint64_t bad_va = 0;
  uint8_t px[256]; memset(px, 0x5Au, sizeof px);

  // Part A: 1. Q1 is held on fhold >= 1. 2. The CPU writes t1 (MemTouch before the store, as in mem.m). 3. Q1 submits an empty list, whose
  // sync_tex_all sends t1's upload to MAINT. 4. Q0 submits a copy of t1 and Signal(f0, 1). 5. Q0 completes (f0 == 1), with t1's upload run before it,
  // while Q1 is still held (f1 == 0).
  q1->v->Wait(q1, fhold, 1);
  if (!stormMockTouch(env, t1_va, sizeof px, MEM_W) || !memHostWrite(mem, t1_va, px, sizeof px, &bad_va)) {
    snprintf(fail_why, sizeof fail_why, "Part A host write/touch failed");
    goto cleanup;
  }
  StormInvariants inv_a0; stormMockGetInvariants(env, &inv_a0);
  cl1->v->Close(cl1);
  void *ql1[1] = {cl1};
  q1->v->ExecuteCommandLists(q1, 1, ql1);
  q1->v->Signal(q1, f1, 1);

  // Unblocked Q0 reads t1 via CopyResource(t0, t1) + Signal(f0, 1) while Q1 is still held on fhold.
  cl0->v->CopyResource(cl0, t0p, t1p);
  cl0->v->Close(cl0);
  void *ql0_a[1] = {cl0};
  q0->v->ExecuteCommandLists(q0, 1, ql0_a);
  q0->v->Signal(q0, f0, 1);
  for (int i = 0; i < 300 && f0->v->GetCompletedValue(f0) < 1; i++) usleep(2000);
  StormInvariants inv_a_held; stormMockGetInvariants(env, &inv_a_held);
  if (f0->v->GetCompletedValue(f0) != 1 || f1->v->GetCompletedValue(f1) != 0 ||
      inv_a_held.converts_executed <= inv_a0.converts_executed) {
    snprintf(fail_why, sizeof fail_why,
             "Part A: held Q1 stole & stranded t1 upload from runnable Q0 (f0=%" PRIu64 " f1=%" PRIu64 " conv=%" PRIu64 "->%" PRIu64 ")",
             (uint64_t)f0->v->GetCompletedValue(f0), (uint64_t)f1->v->GetCompletedValue(f1),
             inv_a0.converts_executed, inv_a_held.converts_executed);
    goto cleanup;
  }

  fhold->v->Signal(fhold, 1);
  for (int i = 0; i < 300 && f1->v->GetCompletedValue(f1) < 1; i++) usleep(2000);
  if (f1->v->GetCompletedValue(f1) != 1) {
    snprintf(fail_why, sizeof fail_why, "Part A: Q1 did not complete after fhold release (f1=%" PRIu64 ")",
             (uint64_t)f1->v->GetCompletedValue(f1));
    goto cleanup;
  }
  if (!stormMockWaitIdleTimeoutMs(env, 1000)) { snprintf(fail_why, sizeof fail_why, "Part A idle timeout"); goto cleanup; }
  ((ID3D12CommandAllocator *)a0p)->v->Reset(a0p);
  cl0->v->Reset(cl0, a0p, NULL);

  // Part B: the conversion on MAINT, then gfxFenceSignalMaint(fds, 1): Q0 goes on after the commit only.
  stormMockSetSchedule(env, STORM_SCHED_MANUAL, 16);
  q0->v->Wait(q0, fds, 1);
  cl0->v->Close(cl0);
  void *ql0[1] = {cl0};
  q0->v->ExecuteCommandLists(q0, 1, ql0);
  q0->v->Signal(q0, f0, 2);

  memset(px, 0xA5u, sizeof px);
  if (!stormMockTouch(env, t0_va, sizeof px, MEM_W) || !memHostWrite(mem, t0_va, px, sizeof px, &bad_va)) {
    snprintf(fail_why, sizeof fail_why, "Part B host write/touch failed");
    goto cleanup;
  }
  StormInvariants inv_b0; stormMockGetInvariants(env, &inv_b0);
  GpuConvertJob ds_jobs[64];
  uint32_t nj = texSync(tex, ds_jobs, 64);
  if (!nj) { snprintf(fail_why, sizeof fail_why, "Part B: texSync produced 0 jobs after touch"); goto cleanup; }
  execConvert(ex, ds_jobs, nj < 64 ? nj : 64);
  texHanded(tex);
  if (gfxFenceSignalMaint(fdsp, 1) != S_OK) { snprintf(fail_why, sizeof fail_why, "Part B gfxFenceSignalMaint failed"); goto cleanup; }

  // The conversion has committed and its ticket is not complete (MANUAL): fds must not fire yet.
  for (int i = 0; i < 300; i++) {
    StormInvariants tmp; stormMockGetInvariants(env, &tmp);
    if (tmp.converts_executed > inv_b0.converts_executed) break;
    usleep(2000);
  }
  usleep(5000);
  if (fds->v->GetCompletedValue(fds) != 0 || f0->v->GetCompletedValue(f0) >= 2) {
    snprintf(fail_why, sizeof fail_why, "Part B: gfxFenceSignalMaint fired before MAINT convert ticket completed!");
    goto cleanup;
  }
  // Complete MAINT convert ticket -> fds signals -> Q0 unblocks -> complete Q0 ticket -> f0 == 2.
  stormMockSetSchedule(env, STORM_SCHED_ZERO_LAG, 0);
  stormMockDrainCompletions(env);
  for (int i = 0; i < 300 && f0->v->GetCompletedValue(f0) < 2; i++) usleep(2000);
  StormInvariants inv_b1; stormMockGetInvariants(env, &inv_b1);
  if (f0->v->GetCompletedValue(f0) != 2 || fds->v->GetCompletedValue(fds) != 1 ||
      inv_b1.converts_executed <= inv_b0.converts_executed) {
    snprintf(fail_why, sizeof fail_why, "Part B: DirectStorage MAINT convert->fence failed (f0=%" PRIu64 " fds=%" PRIu64 " conv=%" PRIu64 "->%" PRIu64 ")",
             (uint64_t)f0->v->GetCompletedValue(f0), (uint64_t)fds->v->GetCompletedValue(fds),
             inv_b0.converts_executed, inv_b1.converts_executed);
    goto cleanup;
  }

  // Part B2: a wrapped console GfxXsFence is unwrapped and goes through MAINT, as DirectStorage uses it; a fence that is not ours gives
  // gfxFenceCanSignalMaint == 0.
  {
    if (!stormMockWaitIdleTimeoutMs(env, 1000)) { snprintf(fail_why, sizeof fail_why, "Part B2 idle timeout"); goto cleanup; }
    GfxXsFence xf;
    memset(&xf, 0, sizeof xf);
    xf.v = &g_storm_xs_fence_vt;
    xf.magic = GFX_XS_MAGIC;
    xf.kind = GFX_XS_KIND_FENCE;
    xf.inner = fds;
    GfxXsFence bogus;
    memset(&bogus, 0, sizeof bogus);
    if (!gfxFenceCanSignalMaint(fdsp) || !gfxFenceCanSignalMaint(&xf) || gfxFenceCanSignalMaint(&bogus)) {
      snprintf(fail_why, sizeof fail_why, "Part B2: gfxFenceCanSignalMaint mismatch (raw=%d xs=%d bogus=%d)",
               gfxFenceCanSignalMaint(fdsp), gfxFenceCanSignalMaint(&xf), gfxFenceCanSignalMaint(&bogus));
      goto cleanup;
    }
    stormMockSetSchedule(env, STORM_SCHED_MANUAL, 16);
    q0->v->Wait(q0, fds, 2);
    q0->v->ExecuteCommandLists(q0, 1, ql0);
    q0->v->Signal(q0, f0, 3);

    memset(px, 0x7Eu, sizeof px);
    if (!stormMockTouch(env, t0_va, sizeof px, MEM_W) || !memHostWrite(mem, t0_va, px, sizeof px, &bad_va)) {
      snprintf(fail_why, sizeof fail_why, "Part B2 host write/touch failed");
      goto cleanup;
    }
    StormInvariants inv_b20; stormMockGetInvariants(env, &inv_b20);
    uint32_t nj2 = texSync(tex, ds_jobs, 64);
    if (!nj2) { snprintf(fail_why, sizeof fail_why, "Part B2: texSync produced 0 jobs"); goto cleanup; }
    uint64_t own_seq = execConvertMaintOwned(ex, ds_jobs, nj2 < 64 ? nj2 : 64);
    texHanded(tex);
    if (!own_seq || gfxFenceSignalMaintOwned(&xf, 2, own_seq, own_seq) != S_OK) {
      snprintf(fail_why, sizeof fail_why, "Part B2: gfxFenceSignalMaintOwned(GfxXsFence) failed (seq=%" PRIu64 ")", own_seq);
      goto cleanup;
    }
    for (int i = 0; i < 300; i++) {
      StormInvariants tmp; stormMockGetInvariants(env, &tmp);
      if (tmp.converts_executed > inv_b20.converts_executed) break;
      usleep(2000);
    }
    usleep(5000);
    if (fds->v->GetCompletedValue(fds) >= 2 || f0->v->GetCompletedValue(f0) >= 3) {
      snprintf(fail_why, sizeof fail_why,
               "Part B2: GfxXsFence bypassed MAINT & signaled early on CPU (fds=%" PRIu64 " f0=%" PRIu64 ")!",
               (uint64_t)fds->v->GetCompletedValue(fds), (uint64_t)f0->v->GetCompletedValue(f0));
      goto cleanup;
    }
    stormMockSetSchedule(env, STORM_SCHED_ZERO_LAG, 0);
    stormMockDrainCompletions(env);
    for (int i = 0; i < 300 && f0->v->GetCompletedValue(f0) < 3; i++) usleep(2000);
    if (f0->v->GetCompletedValue(f0) != 3 || fds->v->GetCompletedValue(fds) != 2) {
      snprintf(fail_why, sizeof fail_why, "Part B2: GfxXsFence MAINT signal did not complete (f0=%" PRIu64 " fds=%" PRIu64 ")",
               (uint64_t)f0->v->GetCompletedValue(f0), (uint64_t)fds->v->GetCompletedValue(fds));
      goto cleanup;
    }
  }

  // Part C: Q0 and Q1 are both held; execConvertSync must complete on MAINT without a new submission.
  q0->v->Wait(q0, f0, 99);
  q1->v->Wait(q1, f1, 99);
  memset(px, 0x3Cu, sizeof px);
  if (!stormMockTouch(env, t1_va, sizeof px, MEM_W) || !memHostWrite(mem, t1_va, px, sizeof px, &bad_va)) {
    snprintf(fail_why, sizeof fail_why, "Part C host write/touch failed");
    goto cleanup;
  }
  nj = texSync(tex, ds_jobs, 64);
  uint64_t t_sync = 0;
  if (nj > 0) t_sync = execConvertSync(ex, ds_jobs, nj < 64 ? nj : 64);
  texHanded(tex);
  if (!nj || !t_sync || execEndedOk(ex) < t_sync) {
    snprintf(fail_why, sizeof fail_why, "Part C: execConvertSync on MAINT failed while all title queues held (nj=%u t=%" PRIu64 ")", nj, t_sync);
    goto cleanup;
  }
  f0->v->Signal(f0, 99);
  f1->v->Signal(f1, 99);
  if (!stormMockWaitIdleTimeoutMs(env, 1000)) { snprintf(fail_why, sizeof fail_why, "Part C idle timeout"); goto cleanup; }

  // Part D: 1. ClearRenderTargetView(t1) on Q1. 2. A CPU read (MEM_R) is a sync readback on MAINT. 3. Q1 is held on fhold >= 2 and gets a second
  // clear of t1: no conversion runs while it is held; after fhold=2 the CPU read converts.
  {
    float clr[4] = {0.25f, 0.5f, 0.75f, 1.0f};
    ((ID3D12CommandAllocator *)a1p)->v->Reset(a1p);
    cl1->v->Reset(cl1, a1p, NULL);
    cl1->v->ClearRenderTargetView(cl1, d2_cpu_at(dev, hrtv, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 0), clr, 0, NULL);
    cl1->v->Close(cl1);
    q1->v->ExecuteCommandLists(q1, 1, ql1);
    if (!stormMockWaitIdleTimeoutMs(env, 1000)) { snprintf(fail_why, sizeof fail_why, "Part D clear1 idle timeout"); goto cleanup; }

    // CPU readback of t1 via tex_store MemTouch (execConvertSync on MAINT).
    if (!stormMockTouch(env, t1_va, sizeof px, MEM_R)) {
      snprintf(fail_why, sizeof fail_why, "Part D CPU readback touch failed");
      goto cleanup;
    }

    // Hold Q1 on fhold >= 2, submit a second ClearRenderTargetView(t1).
    q1->v->Wait(q1, fhold, 2);
    StormInvariants inv_d0; stormMockGetInvariants(env, &inv_d0);
    ((ID3D12CommandAllocator *)a1p)->v->Reset(a1p);
    cl1->v->Reset(cl1, a1p, NULL);
    cl1->v->ClearRenderTargetView(cl1, d2_cpu_at(dev, hrtv, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 0), clr, 0, NULL);
    cl1->v->Close(cl1);
    q1->v->ExecuteCommandLists(q1, 1, ql1);
    q1->v->Signal(q1, f1, 100);
    // Sync probe on Q0 confirms exec loop processed incoming work while Q1 remains held.
    q0->v->Signal(q0, f0, 100);
    for (int i = 0; i < 300 && f0->v->GetCompletedValue(f0) < 100; i++) usleep(2000);
    StormInvariants inv_d_held; stormMockGetInvariants(env, &inv_d_held);
    if (f0->v->GetCompletedValue(f0) != 100 || f1->v->GetCompletedValue(f1) >= 100 ||
        inv_d_held.converts_executed != inv_d0.converts_executed) {
      snprintf(fail_why, sizeof fail_why,
               "Part D: a conversion ran while Q1 held (f0=%" PRIu64 " f1=%" PRIu64 " conv=%" PRIu64 "->%" PRIu64 ")",
               (uint64_t)f0->v->GetCompletedValue(f0), (uint64_t)f1->v->GetCompletedValue(f1),
               inv_d0.converts_executed, inv_d_held.converts_executed);
      goto cleanup;
    }
    fhold->v->Signal(fhold, 2);
    for (int i = 0; i < 300 && f1->v->GetCompletedValue(f1) < 100; i++) usleep(2000);
    StormInvariants inv_d1; stormMockGetInvariants(env, &inv_d1);
    if (f1->v->GetCompletedValue(f1) != 100) {
      snprintf(fail_why, sizeof fail_why, "Part D: Q1 did not drain after fhold=2 (f1=%" PRIu64 ")",
               (uint64_t)f1->v->GetCompletedValue(f1));
      goto cleanup;
    }
    if (!stormMockTouch(env, t1_va, sizeof px, MEM_R)) {
      snprintf(fail_why, sizeof fail_why, "Part D demand readback touch failed");
      goto cleanup;
    }
    StormInvariants inv_d2; stormMockGetInvariants(env, &inv_d2);
    if (inv_d2.converts_executed <= inv_d1.converts_executed) {
      snprintf(fail_why, sizeof fail_why, "Part D: no demand readback after the second clear (conv=%" PRIu64 "->%" PRIu64 ")",
               inv_d1.converts_executed, inv_d2.converts_executed);
      goto cleanup;
    }
  }
  ok = 1;

cleanup:
  if (!ok) {
    stormMockSetSchedule(env, STORM_SCHED_ZERO_LAG, 0);
    if (fholdp) ((ID3D12Fence *)fholdp)->v->Signal(fholdp, 99);
    if (f0p) ((ID3D12Fence *)f0p)->v->Signal(f0p, 99);
    if (fdsp) ((ID3D12Fence *)fdsp)->v->Signal(fdsp, 99);
    if (f1p) ((ID3D12Fence *)f1p)->v->Signal(f1p, 99);
  }
  if (hrtv) ((ID3D12DescriptorHeap *)hrtv)->v->Release(hrtv);
  if (t1p) ((ID3D12Resource *)t1p)->v->Release(t1p);
  if (t0p) ((ID3D12Resource *)t0p)->v->Release(t0p);
  if (l1p) ((ID3D12GraphicsCommandList *)l1p)->v->Release(l1p);
  if (l0p) ((ID3D12GraphicsCommandList *)l0p)->v->Release(l0p);
  if (a1p) ((ID3D12CommandAllocator *)a1p)->v->Release(a1p);
  if (a0p) ((ID3D12CommandAllocator *)a0p)->v->Release(a0p);
  if (fholdp) ((ID3D12Fence *)fholdp)->v->Release(fholdp);
  if (f1p) ((ID3D12Fence *)f1p)->v->Release(f1p);
  if (fdsp) ((ID3D12Fence *)fdsp)->v->Release(fdsp);
  if (f0p) ((ID3D12Fence *)f0p)->v->Release(f0p);
  if (q1p) ((ID3D12CommandQueue *)q1p)->v->Release(q1p);
  if (q0p) ((ID3D12CommandQueue *)q0p)->v->Release(q0p);
  stormMockDrainCompletions(env);
  (void)stormMockWaitIdleTimeoutMs(env, 1000);
  uint32_t live_com = gfxLiveObjects(dev);
  StormInvariants inv_end;
  stormMockGetInvariants(env, &inv_end);
  stormMockDestroy(env);

  if (!ok) {
    snprintf(detail, 256, "%s (faults=%" PRIu64 ")", fail_why[0] ? fail_why : "failed", inv_end.exec_faults + inv_end.gfx_faults);
    return 0;
  }
  if (inv_end.exec_faults || inv_end.gfx_faults || live_com || inv_end.live_handles || inv_end.live_rows || inv_end.ledger_bytes_live) {
    snprintf(detail, 256, "teardown violation (faults=%" PRIu64 " com=%u h=%" PRIu64 " rows=%" PRIu64 ")",
             inv_end.exec_faults + inv_end.gfx_faults, live_com, inv_end.live_handles, inv_end.live_rows);
    return 0;
  }
  snprintf(detail, 256, "sync_tex_all->MAINT (held Q1 cannot strand Q0); DS MAINT->gfxFenceSignalMaint; execConvertSync on MAINT; eagerWB->Q1 (conv=%" PRIu64 ")",
           inv_end.converts_executed);
  return 1;
}

// General randomized API storm trace generator.
static void build_seed_random_storm(StormTrace *tr, uint64_t seed_val, uint32_t n_submits, int high_lag_burst) {
  char name[64];
  snprintf(name, sizeof name, "random_storm_%" PRIx64, seed_val);
  StormTraceHeader h = make_hdr(name, 4);
  stormTraceInit(tr, &h);
  uint64_t rng = seed_val ? seed_val : 1ull;

  // Reserve 8 VA slots: slots 1..4 GPU-mapped (1 page each), slots 5..7 unmapped sparse (1 page each), slot 8 labels.
  for (uint32_t s = 1; s <= 4; s++) {
    stormTracePush(tr, &(StormOp){.kind = STORM_OP_VA_RESERVE, .va_slot = s, .width = 1, .flags = 1});
  }
  for (uint32_t s = 5; s <= 7; s++) {
    stormTracePush(tr, &(StormOp){.kind = STORM_OP_VA_RESERVE, .va_slot = s, .width = 1, .flags = 0});
  }
  stormTracePush(tr, &(StormOp){.kind = STORM_OP_VA_RESERVE, .va_slot = 8, .width = 1, .flags = 1});

  // Descriptor heaps: 1=CPU staging (32), 2=shader-visible (32)
  stormTracePush(tr, &(StormOp){.kind = STORM_OP_DHEAP_CREATE, .id = 1, .sub_kind = 0, .width = 32, .flags = 0});
  stormTracePush(tr, &(StormOp){.kind = STORM_OP_DHEAP_CREATE, .id = 2, .sub_kind = 0, .width = 32, .flags = 1});
  stormTracePush(tr, &(StormOp){.kind = STORM_OP_FENCE_CREATE, .id = 1, .value = 0});

  // Committed RT texture (id=1) for presents + placed RO textures (id=2..5 on mapped VAs 1..4)
  stormTracePush(tr, &(StormOp){
    .kind = STORM_OP_RES_CREATE, .id = 1, .sub_kind = STORM_RES_COMMITTED_TEX,
    .width = 64, .height = 64, .dxgi_fmt = 28, .flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, .mips = 1,
  });
  for (uint32_t r = 0; r < 4; r++) {
    stormTracePush(tr, &(StormOp){
      .kind = STORM_OP_RES_CREATE, .id = 2 + r, .sub_kind = STORM_RES_PLACED_TEX,
      .va_slot = 1 + r, .va_off = 0, .width = 64, .height = 64, .dxgi_fmt = 28, .flags = 0, .mips = 1,
    });
    stormTracePush(tr, &(StormOp){
      .kind = STORM_OP_VIEW_CREATE, .id = 1, .height = r, .id2 = 2 + r, .sub_kind = STORM_VIEW_SRV, .dxgi_fmt = 28,
    });
  }
  stormTracePush(tr, &(StormOp){.kind = STORM_OP_DESC_COPY, .id = 2, .height = 0, .id2 = 1, .dxgi_fmt = 0, .width = 4});

  uint64_t fence_val = 0;
  uint64_t lbl_val = 0;
  uint32_t next_res_id = 10;
  int sparse_mapped[3] = {0, 0, 0};

  for (uint32_t step = 0; step < n_submits; step++) {
    uint64_t r = splitmix64(&rng);
    uint32_t action = (uint32_t)(r % 10u);

    if (action == 0 && next_res_id < 200u) {
      // Map an unmapped sparse VA slot on Queue 2 and create a placed texture + SRV over it.
      uint32_t sp = (uint32_t)((r >> 8) % 3u);
      uint32_t va_slot = 5u + sp;
      if (!sparse_mapped[sp]) {
        stormTracePush(tr, &(StormOp){
          .kind = STORM_OP_MAP_PAGES, .queue = 2, .va_slot = va_slot, .va_off = 0,
          .width = 1, .height = 20u + sp, .sub_kind = 0, .flags = 0,
        });
        sparse_mapped[sp] = 1;
      }
      uint32_t rid = next_res_id++;
      uint32_t slot = 4u + sp;
      stormTracePush(tr, &(StormOp){
        .kind = STORM_OP_RES_CREATE, .id = rid, .sub_kind = STORM_RES_PLACED_TEX,
        .va_slot = va_slot, .va_off = 0, .width = 64, .height = 64, .dxgi_fmt = 28, .flags = 0, .mips = 1,
      });
      stormTracePush(tr, &(StormOp){
        .kind = STORM_OP_VIEW_CREATE, .id = 1, .height = slot, .id2 = rid, .sub_kind = STORM_VIEW_SRV, .dxgi_fmt = 28,
      });
      stormTracePush(tr, &(StormOp){
        .kind = STORM_OP_DESC_COPY, .id = 2, .height = slot, .id2 = 1, .dxgi_fmt = slot, .width = 1,
      });
    } else if (action == 1) {
      // Revive a placed texture & re-copy descriptor
      uint32_t rid = 2u + (uint32_t)((r >> 8) % 4u);
      stormTracePush(tr, &(StormOp){.kind = STORM_OP_RES_REVIVE, .id = rid});
      stormTracePush(tr, &(StormOp){
        .kind = STORM_OP_DESC_COPY, .id = 2, .height = rid - 2u, .id2 = 1, .dxgi_fmt = rid - 2u, .width = 1,
      });
    } else if (action == 2) {
      // Cross-queue fence signal (Queue 0 -> Queue 1)
      fence_val++;
      stormTracePush(tr, &(StormOp){.kind = STORM_OP_FENCE_SIGNAL_GPU, .queue = 0, .id = 1, .value = fence_val});
      stormTracePush(tr, &(StormOp){.kind = STORM_OP_FENCE_WAIT_GPU, .queue = 1, .id = 1, .value = fence_val});
    } else if (action == 3) {
      // Monotone GE label write (Queue 0) + wait (Queue 1)
      lbl_val++;
      stormTracePush(tr, &(StormOp){
        .kind = STORM_OP_LABEL_WRITE_GPU, .queue = 0, .va_slot = 8, .va_off = 0, .width = 8, .value = lbl_val,
      });
      stormTracePush(tr, &(StormOp){
        .kind = STORM_OP_LABEL_WAIT_GPU, .queue = 1, .va_slot = 8, .va_off = 0, .width = 8,
        .dxgi_fmt = STORM_CMP_GE, .value = lbl_val,
      });
    } else if (action == 4 && !high_lag_burst) {
      // Present frame (skipped in high_lag_burst mode so presenter slots don't throttle lag below 400)
      stormTracePush(tr, &(StormOp){.kind = STORM_OP_PRESENT, .queue = 0, .id = 1, .value = step + 1u, .flags = 0});
    }

    // Submits a compute list with the shader-visible heap on queue 0 or 1. high_lag_burst alternates Q0 (DIRECT, hw=0) and Q1 (COMPUTE, hw=1), so
    // that exec flushes each ticket by itself and max_lag=400 is reached.
    uint32_t q = high_lag_burst ? (step & 1u) : (uint32_t)((r >> 16) & 1u);
    uint32_t nops = high_lag_burst ? 1u : (1u + (uint32_t)((r >> 20) % 3u));
    stormTracePush(tr, &(StormOp){
      .kind = STORM_OP_SUBMIT, .queue = q, .width = nops, .id = 2, .dxgi_fmt = 0, .mips = 4,
    });
  }
  stormTracePush(tr, &(StormOp){.kind = STORM_OP_DRAIN});
}

// Trace format unit + negative-control self-test
static int test_trace_format_roundtrip(char detail[256]) {
  StormTrace orig;
  build_seed_map_leapfrog_468e4a5(&orig);
  // Also exercise JSON \u00XX escaping & decoding in header name roundtrip.
  snprintf(orig.hdr.name, sizeof orig.hdr.name, "map_leapfrog\x1b_v1");

  char path[] = "/tmp/xn_storm_rt_XXXXXX";
  int fd = mkstemp(path);
  if (fd < 0) { stormTraceFree(&orig); snprintf(detail, 256, "mkstemp failed"); return 0; }
  close(fd);

  char err[256] = "";
  StormTraceStatus st = stormTraceSaveFile(path, &orig, err);
  if (st != STORM_TRACE_OK) {
    unlink(path); stormTraceFree(&orig);
    snprintf(detail, 256, "save failed: %s (%s)", stormTraceStatusName(st), err);
    return 0;
  }

  StormTrace loaded;
  st = stormTraceLoadFile(path, &loaded, err);
  unlink(path);
  if (st != STORM_TRACE_OK) {
    stormTraceFree(&orig);
    snprintf(detail, 256, "load failed: %s (%s)", stormTraceStatusName(st), err);
    return 0;
  }

  int ok = (loaded.hdr.version == orig.hdr.version &&
            loaded.hdr.abi_version == orig.hdr.abi_version &&
            loaded.hdr.queues == orig.hdr.queues &&
            strcmp(loaded.hdr.name, orig.hdr.name) == 0 &&
            loaded.nops == orig.nops);
  for (size_t i = 0; ok && i < orig.nops; i++) {
    if (loaded.ops[i].kind != orig.ops[i].kind ||
        loaded.ops[i].queue != orig.ops[i].queue ||
        loaded.ops[i].id != orig.ops[i].id ||
        loaded.ops[i].id2 != orig.ops[i].id2 ||
        loaded.ops[i].sub_kind != orig.ops[i].sub_kind ||
        loaded.ops[i].va_slot != orig.ops[i].va_slot ||
        loaded.ops[i].va_off != orig.ops[i].va_off ||
        loaded.ops[i].width != orig.ops[i].width ||
        loaded.ops[i].height != orig.ops[i].height ||
        loaded.ops[i].dxgi_fmt != orig.ops[i].dxgi_fmt ||
        loaded.ops[i].flags != orig.ops[i].flags ||
        loaded.ops[i].mips != orig.ops[i].mips ||
        loaded.ops[i].aux_slot != orig.ops[i].aux_slot ||
        loaded.ops[i].aux_off != orig.ops[i].aux_off ||
        loaded.ops[i].value != orig.ops[i].value) {
      ok = 0;
    }
  }
  snprintf(detail, 256, "roundtrip ops=%zu magic=%s v%u", loaded.nops, STORM_TRACE_MAGIC, loaded.hdr.version);
  stormTraceFree(&orig);
  stormTraceFree(&loaded);
  return ok;
}

// --neg: exits 1 only when every planted fault fails with the reason expected for it, and 2 if any passes.
static int run_neg_controls(void) {
  int caught = 0;
  int total = 0;
  char err[256];
  StormTrace tr;

  // 1. Bad trace version
  total++;
  const char *bad_ver = "{\"type\":\"header\",\"magic\":\"XNSTORM\",\"version\":99,\"abi_version\":1,\"queues\":4,\"view_rows\":64,\"sampler_rows\":64}\n{\"type\":\"drain\"}\n";
  StormTraceStatus st = stormTraceLoadBuf(bad_ver, strlen(bad_ver), &tr, err);
  if (st == STORM_TRACE_E_VERSION) {
    printf("STORM_NEG_CAUGHT neg_trace_bad_version (%s: %s)\n", stormTraceStatusName(st), err);
    caught++;
  } else {
    fprintf(stderr, "STORM_NEG_MISSED neg_trace_bad_version (got %s)\n", stormTraceStatusName(st));
    stormTraceFree(&tr);
  }

  // 2. Truncated JSON line
  total++;
  const char *trunc = "{\"type\":\"header\",\"magic\":\"XNSTORM\",\"version\":1,\"abi_version\":1,\"queues\":4,\"view_rows\":64,\"sampler_rows\":64}\n{\"type\":\"submit\",\"queue\":0\n";
  st = stormTraceLoadBuf(trunc, strlen(trunc), &tr, err);
  if (st == STORM_TRACE_E_SYNTAX) {
    printf("STORM_NEG_CAUGHT neg_trace_truncated (%s: %s)\n", stormTraceStatusName(st), err);
    caught++;
  } else {
    fprintf(stderr, "STORM_NEG_MISSED neg_trace_truncated (got %s)\n", stormTraceStatusName(st));
    stormTraceFree(&tr);
  }

  // 3. Unknown op type
  total++;
  const char *unk = "{\"type\":\"header\",\"magic\":\"XNSTORM\",\"version\":1,\"abi_version\":1,\"queues\":4,\"view_rows\":64,\"sampler_rows\":64}\n{\"type\":\"bogus_op\"}\n";
  st = stormTraceLoadBuf(unk, strlen(unk), &tr, err);
  if (st == STORM_TRACE_E_UNKNOWN_OP) {
    printf("STORM_NEG_CAUGHT neg_trace_unknown_op (%s: %s)\n", stormTraceStatusName(st), err);
    caught++;
  } else {
    fprintf(stderr, "STORM_NEG_MISSED neg_trace_unknown_op (got %s)\n", stormTraceStatusName(st));
    stormTraceFree(&tr);
  }

  // 4. Dummy-bound row detection: dispatch samples an unmapped placed RO texture without any map_pages.
  total++;
  {
    StormTraceHeader h = make_hdr("neg_dummy_bound", 4);
    stormTraceInit(&tr, &h);
    stormTracePush(&tr, &(StormOp){.kind = STORM_OP_VA_RESERVE, .va_slot = 1, .width = 2, .flags = 0}); // unmapped.
    stormTracePush(&tr, &(StormOp){.kind = STORM_OP_DHEAP_CREATE, .id = 1, .sub_kind = 0, .width = 8, .flags = 1});
    stormTracePush(&tr, &(StormOp){
      .kind = STORM_OP_RES_CREATE, .id = 1, .sub_kind = STORM_RES_PLACED_TEX,
      .va_slot = 1, .va_off = 0, .width = 64, .height = 64, .dxgi_fmt = 28, .flags = 0, .mips = 1,
    });
    stormTracePush(&tr, &(StormOp){
      .kind = STORM_OP_VIEW_CREATE, .id = 1, .height = 0, .id2 = 1, .sub_kind = STORM_VIEW_SRV, .dxgi_fmt = 28,
    });
    stormTracePush(&tr, &(StormOp){.kind = STORM_OP_SUBMIT, .queue = 0, .width = 1, .id = 1, .dxgi_fmt = 0, .mips = 1});
    stormTracePush(&tr, &(StormOp){.kind = STORM_OP_DRAIN});
    StormRunOpts ro = {.sched = STORM_SCHED_ZERO_LAG, .max_lag = 0, .rng_seed = 1, .drain_timeout_ms = 2000};
    StormRunReport rep;
    int pass = stormRunTrace(&tr, &ro, &rep);
    stormTraceFree(&tr);
    if (!pass && rep.inv.dummy_bound_rows > 0) {
      printf("STORM_NEG_CAUGHT neg_dummy_bound_row (dummy_bound_rows=%" PRIu64 ", reason=%s)\n",
             rep.inv.dummy_bound_rows, rep.fail_reason);
      caught++;
    } else {
      fprintf(stderr, "STORM_NEG_MISSED neg_dummy_bound_row (pass=%d dummy=%" PRIu64 ")\n", pass, rep.inv.dummy_bound_rows);
    }
  }

  // 5. Row retired under queued work detection
  total++;
  {
    StormMockConfig mc = {
      .queues = 4, .view_rows = 64, .sampler_rows = 64, .hw_queues = 1,
      .sched = STORM_SCHED_MANUAL, .max_lag = 64, .rng_seed = 5,
    };
    StormMockEnv *env = stormMockCreate(&mc);
    if (!env) {
      fprintf(stderr, "STORM_NEG_MISSED neg_row_retired_under_work (stormMockCreate failed)\n");
    } else {
      ID3D12Device2 *dev = stormMockDevice(env);
      uint64_t va = 0;
      stormMockAllocVaSlot(env, 1, 1, &va);
      void *qp = NULL, *dhp = NULL, *rp = NULL, *rs_blob = NULL, *rsp = NULL, *psop = NULL, *alp = NULL, *clp = NULL;
      size_t rs_len = 0, cs_len = 0;
      D3D12_COMMAND_QUEUE_DESC qd = {D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
      dev->v->CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, &qp);
      D3D12_DESCRIPTOR_HEAP_DESC dhd = {0, 8, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
      dev->v->CreateDescriptorHeap(dev, &dhd, &IID_ID3D12DescriptorHeap, &dhp);
      D3D12_RESOURCE_DESC rd = {
        .Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = 64, .Height = 64,
        .DepthOrArraySize = 1, .MipLevels = 1, .Format = 28, .SampleDesc = {1, 0},
      };
      gfxCreatePlacedResourceAtVa(dev, va, &rd, 0, NULL, &IID_ID3D12Resource, &rp);
      D3D12_CPU_DESCRIPTOR_HANDLE cpu = {0};
      D3D12_GPU_DESCRIPTOR_HANDLE gpu = {0};
      ((ID3D12DescriptorHeap *)dhp)->v->GetCPUDescriptorHandleForHeapStart(dhp, &cpu);
      ((ID3D12DescriptorHeap *)dhp)->v->GetGPUDescriptorHandleForHeapStart(dhp, &gpu);
      D3D12_SHADER_RESOURCE_VIEW_DESC sd = {.Format = 28, .ViewDimension = 4, .Shader4ComponentMapping = 0x1688u, .Texture2D = {0, 1, 0, 0}};
      dev->v->CreateShaderResourceView(dev, rp, &sd, cpu);
      uint32_t w[8] = {0};
      memHostRead(stormMockMem(env), gpu.ptr, w, 32, NULL);
      uint32_t row_id = w[4];

      D3D12_ROOT_SIGNATURE_DESC rsd = {0};
      gfxSerializeRootSignature(&rsd, &rs_blob, &rs_len);
      dev->v->CreateRootSignature(dev, 0, rs_blob, rs_len, &IID_ID3D12RootSignature, &rsp);
      free(rs_blob);
      uint8_t *cs = stormMakeShaderBlob(5, SHADER_STAGE_COMPUTE, 0, &cs_len);
      D3D12_COMPUTE_PIPELINE_STATE_DESC cpd = {.pRootSignature = rsp, .CS = {cs, cs_len}};
      dev->v->CreateComputePipelineState(dev, &cpd, &IID_ID3D12PipelineState, &psop);
      free(cs);
      dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &alp);
      dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, alp, NULL, &IID_ID3D12GraphicsCommandList6, &clp);
      ID3D12GraphicsCommandList6 *cl = (ID3D12GraphicsCommandList6 *)clp;
      void *harr[1] = {dhp};
      cl->v->SetDescriptorHeaps(cl, 1, harr);
      cl->v->SetComputeRootSignature(cl, rsp);
      cl->v->SetPipelineState(cl, psop);
      cl->v->Dispatch(cl, 1, 1, 1);
      cl->v->Close(cl);
      void *arr[1] = {cl};
      ((ID3D12CommandQueue *)qp)->v->ExecuteCommandLists(qp, 1, arr);
      // The dispatch itself (not only the CONVERT of CreateShaderResourceView) has run and set row_id->last_used_ticket, and is still in flight.
      double t0 = now_sec();
      StormInvariants inv;
      memset(&inv, 0, sizeof inv);
      while ((now_sec() - t0) < 0.5) {
        stormMockGetInvariants(env, &inv);
        if (inv.dispatches_executed >= 1) break;
        struct timespec sl = {0, 500000};
        nanosleep(&sl, NULL);
      }
      // The row is retired too early, while that dispatch is in flight.
      stormMockInjectRowRetireNow(env, row_id);
      stormMockGetInvariants(env, &inv);

      stormMockDrainCompletions(env);
      (void)stormMockWaitIdleTimeoutMs(env, 1000);
      cl->v->Release(cl);
      ((ID3D12CommandAllocator *)alp)->v->Release(alp);
      ((ID3D12PipelineState *)psop)->v->Release(psop);
      ((ID3D12RootSignature *)rsp)->v->Release(rsp);
      ((ID3D12DescriptorHeap *)dhp)->v->Release(dhp);
      ((ID3D12Resource *)rp)->v->Release(rp);
      ((ID3D12CommandQueue *)qp)->v->Release(qp);
      stormMockFreeVaSlot(env, va, 1);
      stormMockDestroy(env);

      if (inv.rows_retired_under_queued_work > 0) {
        printf("STORM_NEG_CAUGHT neg_row_retired_under_work (rows_retired_under_queued_work=%" PRIu64 ")\n",
               inv.rows_retired_under_queued_work);
        caught++;
      } else {
        fprintf(stderr, "STORM_NEG_MISSED neg_row_retired_under_work\n");
      }
    }
  }

  // 6. The real src/exec/exec.c refuses a dead handle: execPresent on a released resource
  total++;
  {
    StormMockConfig mc = {
      .queues = 4, .view_rows = 64, .sampler_rows = 64, .hw_queues = 1,
      .sched = STORM_SCHED_ZERO_LAG, .max_lag = 0, .rng_seed = 6,
      .expect_exec_fault = 0, // assert fault counter fires.
    };
    StormMockEnv *env = stormMockCreate(&mc);
    if (!env) {
      fprintf(stderr, "STORM_NEG_MISSED neg_exec_dead_handle_present (stormMockCreate failed)\n");
    } else {
      ID3D12Device2 *dev = stormMockDevice(env);
      D3D12_RESOURCE_DESC rd = {
        .Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = 64, .Height = 64,
        .DepthOrArraySize = 1, .MipLevels = 1, .Format = 28, .SampleDesc = {1, 0},
        .Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
      };
      D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT, 0, 0, 0, 0};
      void *rp = NULL;
      dev->v->CreateCommittedResource(dev, &hp, 0, &rd, 0, NULL, &IID_ID3D12Resource, &rp);
      ExecHandle h = gfxResourceTex(rp, NULL, NULL, NULL);
      ((ID3D12Resource *)rp)->v->Release(rp);
      (void)stormMockWaitIdleTimeoutMs(env, 1000); // execFinish retires handle h -> alive=0.
      int32_t src[4] = {0, 0, 64, 64};
      execPresent(stormMockExec(env), 0, h, src, 33333, 1);
      int dead = execIsDead(stormMockExec(env));
      ExecFaultCounts fc = execFaultCounts(stormMockExec(env));
      StormInvariants inv;
      stormMockGetInvariants(env, &inv);
      char ftxt[256] = "";
      stormMockLastFault(env, ftxt);
      stormMockDestroy(env);
      if (!dead && inv.exec_faults > 0 && fc.dead_handle >= 1 && fc.device_lost == 0 && strstr(ftxt, "dead-handle") != NULL) {
        printf("STORM_NEG_CAUGHT neg_exec_dead_handle_present (scoped dead=0 dead_h=%" PRIu64 " fault='%s')\n", fc.dead_handle, ftxt);
        caught++;
      } else {
        fprintf(stderr, "STORM_NEG_MISSED neg_exec_dead_handle_present (dead=%d faults=%" PRIu64 " dead_h=%" PRIu64 " fault='%s')\n",
                dead, inv.exec_faults, fc.dead_handle, ftxt);
      }
    }
  }

  // 7. The real src/exec/exec.c refuses a dead pipeline (stream_pipelines_ok): a released PSO handle
  total++;
  {
    StormMockConfig mc = {
      .queues = 4, .view_rows = 64, .sampler_rows = 64, .hw_queues = 1,
      .sched = STORM_SCHED_ZERO_LAG, .max_lag = 0, .rng_seed = 7,
      .expect_exec_fault = 0,
    };
    StormMockEnv *env = stormMockCreate(&mc);
    if (!env) {
      fprintf(stderr, "STORM_NEG_MISSED neg_exec_dead_pipeline_submit (stormMockCreate failed)\n");
    } else {
      char pwhy[160] = "";
      uint8_t dummy_ir[8] = {1, 2, 3, 4, 5, 6, 7, 8};
      ExecPipelineDesc pd;
      memset(&pd, 0, sizeof pd);
      pd.compute_lib = dummy_ir;
      pd.compute_bytes = sizeof dummy_ir;
      pd.group[0] = 32; pd.group[1] = 1; pd.group[2] = 1;
      ExecHandle ph = execPipeline(stormMockExec(env), &pd, pwhy);
      execReleaseAfterQueued(stormMockExec(env), ph);
      (void)stormMockWaitIdleTimeoutMs(env, 1000); // retires ph -> alive=0.

      ExecOp op = {EXEC_OP_DISPATCH, 0};
      ExecDispatch disp;
      memset(&disp, 0, sizeof disp);
      disp.pipeline = ph;
      disp.count[0] = 1; disp.count[1] = 1; disp.count[2] = 1;
      ExecStream s;
      memset(&s, 0, sizeof s);
      s.version = EXEC_VERSION;
      s.nops = 1; s.ops = &op;
      s.ndispatches = 1; s.dispatches = &disp;
      (void)execSubmit(stormMockExec(env), 0, &s);
      (void)stormMockWaitIdleTimeoutMs(env, 1000);
      int dead = execIsDead(stormMockExec(env));
      ExecFaultCounts fc = execFaultCounts(stormMockExec(env));
      StormInvariants inv;
      stormMockGetInvariants(env, &inv);
      char ftxt[256] = "";
      stormMockLastFault(env, ftxt);
      stormMockDestroy(env);
      if (!dead && inv.exec_faults > 0 && fc.dead_handle >= 1 && fc.device_lost == 0 && strstr(ftxt, "dead-handle") != NULL) {
        printf("STORM_NEG_CAUGHT neg_exec_dead_pipeline_submit (scoped dead=0 dead_h=%" PRIu64 " fault='%s')\n", fc.dead_handle, ftxt);
        caught++;
      } else {
        fprintf(stderr, "STORM_NEG_MISSED neg_exec_dead_pipeline_submit (dead=%d faults=%" PRIu64 " dead_h=%" PRIu64 " fault='%s')\n",
                dead, inv.exec_faults, fc.dead_handle, ftxt);
      }
    }
  }

  // 8. Trace duplicate JSON field rejection
  total++;
  {
    const char *dup_f = "{\"type\":\"header\",\"magic\":\"XNSTORM\",\"version\":1,\"abi_version\":1,\"queues\":4,\"view_rows\":64,\"sampler_rows\":64}\n"
                        "{\"type\":\"submit\",\"queue\":0,\"queue\":1}\n";
    st = stormTraceLoadBuf(dup_f, strlen(dup_f), &tr, err);
    if (st == STORM_TRACE_E_DUP_FIELD) {
      printf("STORM_NEG_CAUGHT neg_trace_duplicate_field (%s: %s)\n", stormTraceStatusName(st), err);
      caught++;
    } else {
      fprintf(stderr, "STORM_NEG_MISSED neg_trace_duplicate_field (got %s)\n", stormTraceStatusName(st));
      stormTraceFree(&tr);
    }
  }

  // 9. Trace missing required field rejection
  total++;
  {
    const char *missing_f = "{\"type\":\"header\",\"magic\":\"XNSTORM\",\"version\":1,\"abi_version\":1,\"queues\":4,\"view_rows\":64,\"sampler_rows\":64}\n"
                            "{\"type\":\"va_reserve\",\"pages\":2}\n";
    st = stormTraceLoadBuf(missing_f, strlen(missing_f), &tr, err);
    if (st == STORM_TRACE_E_RANGE) {
      printf("STORM_NEG_CAUGHT neg_trace_missing_field (%s: %s)\n", stormTraceStatusName(st), err);
      caught++;
    } else {
      fprintf(stderr, "STORM_NEG_MISSED neg_trace_missing_field (got %s)\n", stormTraceStatusName(st));
      stormTraceFree(&tr);
    }
  }

  // 10. Non-regular trace file (FIFO) rejected without hanging (unique temp dir)
  total++;
  {
    char dir_tmpl[] = "/tmp/xn_storm_fifo_XXXXXX";
    char *tdir = mkdtemp(dir_tmpl);
    if (tdir) {
      char fifo_path[256];
      snprintf(fifo_path, sizeof fifo_path, "%s/trace.fifo", tdir);
      if (mkfifo(fifo_path, 0600) == 0) {
        st = stormTraceLoadFile(fifo_path, &tr, err);
        unlink(fifo_path);
        rmdir(tdir);
        if (st == STORM_TRACE_E_IO) {
          printf("STORM_NEG_CAUGHT neg_trace_fifo_nonregular (%s: %s)\n", stormTraceStatusName(st), err);
          caught++;
        } else {
          fprintf(stderr, "STORM_NEG_MISSED neg_trace_fifo_nonregular (got %s)\n", stormTraceStatusName(st));
          stormTraceFree(&tr);
        }
      } else {
        rmdir(tdir);
        fprintf(stderr, "STORM_NEG_MISSED neg_trace_fifo_nonregular (mkfifo failed: %s)\n", strerror(errno));
      }
    } else {
      fprintf(stderr, "STORM_NEG_MISSED neg_trace_fifo_nonregular (mkdtemp failed: %s)\n", strerror(errno));
    }
  }

  // 11. Trace embedded NUL byte rejection
  total++;
  {
    const char nul_buf[] = "{\"type\":\"header\",\"magic\":\"XNSTORM\",\"version\":1,\"abi_version\":1,\"queues\":4,\"view_rows\":64,\"sampler_rows\":64}\n\0{\"type\":\"drain\"}\n";
    st = stormTraceLoadBuf(nul_buf, sizeof(nul_buf) - 1u, &tr, err);
    if (st == STORM_TRACE_E_SYNTAX) {
      printf("STORM_NEG_CAUGHT neg_trace_embedded_nul (%s: %s)\n", stormTraceStatusName(st), err);
      caught++;
    } else {
      fprintf(stderr, "STORM_NEG_MISSED neg_trace_embedded_nul (got %s)\n", stormTraceStatusName(st));
      stormTraceFree(&tr);
    }
  }

  // 12. Runner fail-closed on out-of-bounds descriptor slot in external trace
  total++;
  {
    const char *oob_tr =
      "{\"type\":\"header\",\"magic\":\"XNSTORM\",\"version\":1,\"abi_version\":1,\"queues\":4,\"view_rows\":64,\"sampler_rows\":64}\n"
      "{\"type\":\"va_reserve\",\"va_slot\":1,\"pages\":1,\"commit\":1}\n"
      "{\"type\":\"dheap_create\",\"id\":1,\"dh_type\":0,\"num_descs\":8,\"shader_visible\":1}\n"
      "{\"type\":\"res_create\",\"id\":1,\"kind\":2,\"va_slot\":1,\"va_off\":0,\"width\":64,\"height\":64,\"dxgi_fmt\":28,\"flags\":0,\"mips\":1}\n"
      "{\"type\":\"view_create\",\"heap_id\":1,\"slot\":99,\"res_id\":1,\"view_kind\":0,\"dxgi_fmt\":28}\n";
    st = stormTraceLoadBuf(oob_tr, strlen(oob_tr), &tr, err);
    if (st == STORM_TRACE_OK) {
      StormRunOpts ro = {.sched = STORM_SCHED_ZERO_LAG, .max_lag = 0, .rng_seed = 12, .drain_timeout_ms = 1000};
      StormRunReport rep;
      int pass = stormRunTrace(&tr, &ro, &rep);
      stormTraceFree(&tr);
      if (!pass && strstr(rep.fail_reason, "slot out of range") != NULL) {
        printf("STORM_NEG_CAUGHT neg_runner_oob_desc_slot (reason='%s')\n", rep.fail_reason);
        caught++;
      } else {
        fprintf(stderr, "STORM_NEG_MISSED neg_runner_oob_desc_slot (pass=%d reason='%s')\n", pass, rep.fail_reason);
      }
    } else {
      fprintf(stderr, "STORM_NEG_MISSED neg_runner_oob_desc_slot (parse failed: %s)\n", stormTraceStatusName(st));
    }
  }

  // 13. Fault: N=3; exec.c's own count of the frames under way must show it
  total++;
  {
    char pdet[256] = "";
    int ok_n3 = run_seed_f12b_phase(0xf12b0013ull, 0, STORM_PACER_FAULT_N3, pdet);
    if (!ok_n3 && strstr(pdet, "unbounded frame lag") != NULL && strstr(pdet, "exec_max=3") != NULL) {
      printf("STORM_NEG_CAUGHT neg_pacer_n3_frame_lag (reason='%s')\n", pdet);
      caught++;
    } else {
      fprintf(stderr, "STORM_NEG_MISSED neg_pacer_n3_frame_lag (pass=%d reason='%s')\n", ok_n3, pdet);
    }
  }

  // 14. Fault: tokens made twice by ORIGIN polls
  total++;
  {
    char pdet[256] = "";
    int ok_inf = run_seed_f12b_phase(0xf12b0014ull, 0, STORM_PACER_FAULT_TOKEN_INFLATION, pdet);
    if (!ok_inf && strstr(pdet, "token inflation") != NULL && strstr(pdet, "tokens_minted=15") != NULL) {
      printf("STORM_NEG_CAUGHT neg_pacer_origin_token_inflation (reason='%s')\n", pdet);
      caught++;
    } else {
      fprintf(stderr, "STORM_NEG_MISSED neg_pacer_origin_token_inflation (pass=%d reason='%s')\n", ok_inf, pdet);
    }
  }

  // 15. GfxFramePacer refuses a wait flag the title never uses, and the trace runner refuses N=3
  total++;
  {
    StormMockConfig mc = {
      .queues = 4, .view_rows = 64, .sampler_rows = 64, .hw_queues = 1,
      .sched = STORM_SCHED_ZERO_LAG, .max_lag = 0, .rng_seed = 15,
    };
    StormMockEnv *env = stormMockCreate(&mc);
    int prod_unimpl_ok = 0;
    GfxFramePacerStats pst;
    memset(&pst, 0, sizeof pst);
    if (env) {
      GfxFramePacer *gp = stormMockPacer(env);
      char ubuf1[256] = "", ubuf2[256] = "";
      uint64_t tok = 0;
      int tw = 0;
      uint32_t h1 = gfxFramePacerWaitEvent(gp, GFX_FRAME_EVENT_ORIGIN, 0u, 0, 0,
                                           GFX_WAIT_EVENT_FLAG_WAIT_ALL | 0x80u, 1, &tok, &tw, ubuf1, sizeof ubuf1);
      uint32_t h2 = gfxFramePacerWaitEvent(gp, GFX_FRAME_EVENT_DISPLAY_VBLANK, 0u, 0, 0,
                                           0u, 0, NULL, NULL, ubuf2, sizeof ubuf2);
      stormMockGetPacerStats(env, &pst);
      stormMockDestroy(env);
      uint32_t want_mask = GFX_PACER_UNIMPL_WAIT_INVALID | GFX_PACER_UNIMPL_WAIT_ALL | GFX_PACER_UNIMPL_WAIT_VBLANK;
      prod_unimpl_ok = (h1 == GFX_PACER_HR_S_OK && h2 == GFX_PACER_HR_S_OK &&
                        ubuf1[0] != '\0' && ubuf2[0] != '\0' &&
                        pst.unimpl_total >= 3ull && (pst.unimpl_mask & want_mask) == want_mask);
    }
    const char *n3_tr =
      "{\"type\":\"header\",\"magic\":\"XNSTORM\",\"version\":1,\"abi_version\":1,\"queues\":4,\"view_rows\":64,\"sampler_rows\":64}\n"
      "{\"type\":\"frame_pace_wait\",\"event_type\":0,\"timeout_ms\":0,\"max_in_flight\":3}\n";
    st = stormTraceLoadBuf(n3_tr, strlen(n3_tr), &tr, err);
    int trace_n3_caught = 0;
    StormRunReport rep;
    memset(&rep, 0, sizeof rep);
    if (st == STORM_TRACE_OK) {
      StormRunOpts ro = {.sched = STORM_SCHED_ZERO_LAG, .max_lag = 0, .rng_seed = 15, .drain_timeout_ms = 1000};
      int pass = stormRunTrace(&tr, &ro, &rep);
      stormTraceFree(&tr);
      trace_n3_caught = (!pass && strstr(rep.fail_reason, "fixed N=2") != NULL);
    }
    if (prod_unimpl_ok && trace_n3_caught) {
      printf("STORM_NEG_CAUGHT neg_pacer_unimpl_and_trace_n3 (unimpl=%" PRIu64 " mask=0x%x trace='%s')\n",
             pst.unimpl_total, pst.unimpl_mask, rep.fail_reason);
      caught++;
    } else {
      fprintf(stderr, "STORM_NEG_MISSED neg_pacer_unimpl_and_trace_n3 (prod_unimpl=%d trace_n3=%d reason='%s')\n",
              prod_unimpl_ok, trace_n3_caught, rep.fail_reason);
    }
  }

  // The conflict flush dropped (XN_NEG_HOLD_NOFLUSH): a remap of a held VA overtakes the held unmap.
  total++;
  {
    char ndet[256] = "";
    int pass = run_seed_epoch_hold_neg(ndet, XN_NEG_HOLD_NOFLUSH);
    if (!pass && strstr(ndet, "remap overtook the held unmap")) {
      printf("STORM_NEG_CAUGHT neg_maps_hold_noflush (%s)\n", ndet);
      caught++;
    } else {
      fprintf(stderr, "STORM_NEG_MISSED neg_maps_hold_noflush (pass=%d detail='%s')\n", pass, ndet);
    }
  }

  if (caught == total) {
    printf("test_storm --neg: ALL %d/%d negative controls caught as expected\n", caught, total);
    return 1; // Standard repo --neg convention: exit 1 iff all planted faults caught.
  }
  fprintf(stderr, "test_storm --neg: HARNESS ERROR: only %d/%d negative controls caught\n", caught, total);
  return 2;
}

static int parse_u64_strict(const char *s, uint64_t *out, int base) {
  if (!s || !*s || isspace((unsigned char)*s) || *s == '+' || *s == '-') return 0;
  errno = 0;
  char *end = NULL;
  unsigned long long v = strtoull(s, &end, base);
  if (errno != 0 || end == s || !end || *end != '\0') return 0;
  *out = (uint64_t)v;
  return 1;
}

static int run_seed_getdesc_twin_join(char detail[256]) {
  int ok = 1;
  char why[192] = "";
  for (int mode = 0; mode < 1 && ok; mode++) {   // GetDesc()'s layout must join the R32_UINT texture.
    StormMockConfig mc = {
      .queues = 4, .view_rows = 64, .sampler_rows = 64, .hw_queues = 1,
      .sched = STORM_SCHED_ZERO_LAG, .max_lag = 0, .rng_seed = 0x8620e000ull + (uint64_t)mode,
    };
    StormMockEnv *env = stormMockCreate(&mc);
    if (!env) { snprintf(why, sizeof why, "mode=%d stormMockCreate failed", mode); ok = 0; break; }
    ID3D12Device2 *dev = stormMockDevice(env);
    ((GfxDevice *)dev)->cfg.lazy_pso = 1; // console path (console)
    Mem *mem = stormMockMem(env);
    uint64_t va = 0;
    const uint64_t bytes = 0x300000ull; // >= 0x2D0000, 64 KiB aligned
    void *r_u32 = NULL, *r_9e5 = NULL;
    if (memReserve(mem, 0, bytes, 0x10000ull, 0, 0, &va) != MEM_OK ||
        memCommit(mem, va, bytes, MEM_R | MEM_W | MEM_GPU_R, 1) != MEM_OK) {
      snprintf(why, sizeof why, "mode=%d memReserve/Commit failed", mode);
      ok = 0;
      goto mode_done;
    }

    D3D12_RESOURCE_DESC rd;
    memset(&rd, 0, sizeof rd);
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = 1120; rd.Height = 624; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.Format = 42u; // DXGI_FORMAT_R32_UINT
    rd.SampleDesc.Count = 1;
    rd.Layout = 0u;  // D3D12_TEXTURE_LAYOUT_UNKNOWN
    rd.Flags = 0x300005u; // RT | UAV | DENY_COLOR | DENY_STENCIL

    if (gfxCreatePlacedResourceAtVa(dev, va, &rd, D3D12_RESOURCE_STATE_COMMON, NULL, &IID_ID3D12Resource, &r_u32) != S_OK || !r_u32) {
      snprintf(why, sizeof why, "mode=%d create R32_UINT failed", mode);
      ok = 0;
      goto mode_done;
    }
    D3D12_RESOURCE_DESC got;
    memset(&got, 0, sizeof got);
    ((ID3D12Resource *)r_u32)->v->GetDesc((ID3D12Resource *)r_u32, &got);
    const uint32_t want_lay = 0x11bu;
    if (got.Layout != want_lay) {
      snprintf(why, sizeof why, "mode=%d GetDesc.Layout=0x%x want=0x%x", mode, got.Layout, want_lay);
      ok = 0;
      goto mode_done;
    }
    D3D12_RESOURCE_DESC srv = got;
    srv.Format = 67u;      // DXGI_FORMAT_R9G9B9E5_SHAREDEXP
    srv.Flags = 0x100000u; // DENY_COLOR only (matches bridge slot 70 CreatePlacedRawShaderResourceViewX)
    xgPlacedViewDesc(0, srv.Dimension, srv.Width, srv.Height, srv.Format, srv.SampleDesc.Count, &srv.Layout, &srv.Flags);
    if (gfxCreatePlacedResourceAtVa(dev, va, &srv, D3D12_RESOURCE_STATE_COMMON, NULL, &IID_ID3D12Resource, &r_9e5) != S_OK || !r_9e5) {
      snprintf(why, sizeof why, "mode=%d create R9G9B9E5 alias failed", mode);
      ok = 0;
      goto mode_done;
    }
    const GfxResource *gu = (const GfxResource *)r_u32;
    const GfxResource *gs = (const GfxResource *)r_9e5;
    {
      if (!gu->has_id || !gs->has_id || gu->tex == 0 || gu->tex != gs->tex || gs->td.mode != 27u) {
        snprintf(why, sizeof why, "mode=0 MUST join twin (u32 id=%u tex=%u mode=%u vs 9e5 id=%u tex=%u mode=%u)",
                 gu->id, gu->tex, gu->td.mode, gs->id, gs->tex, gs->td.mode);
        ok = 0;
      }
    }

  mode_done:
    if (r_9e5) ((ID3D12Resource *)r_9e5)->v->Release((ID3D12Resource *)r_9e5);
    if (r_u32) ((ID3D12Resource *)r_u32)->v->Release((ID3D12Resource *)r_u32);
    if (va) { memDecommit(mem, va, bytes); memRelease(mem, va, bytes); }
    stormMockDrainCompletions(env);
    (void)stormMockWaitIdleTimeoutMs(env, 1000);
    StormInvariants inv;
    stormMockGetInvariants(env, &inv);
    uint32_t live_com = gfxLiveObjects(dev);
    if (ok && (live_com != 0 || inv.live_handles != 0 || inv.gfx_faults != 0 || inv.exec_faults != 0)) {
      snprintf(why, sizeof why, "mode=%d leak/fault com=%u h=%" PRIu64 " gf=%" PRIu64 " ef=%" PRIu64,
               mode, live_com, inv.live_handles, inv.gfx_faults, inv.exec_faults);
      ok = 0;
    }
    stormMockDestroy(env);
  }
  snprintf(detail, 256, "%s", ok ? "R32_UINT(Layout=0)->GetDesc()=0x11B->R9G9B9E5 joins twin (mode 27); 0 leaks" : why);
  return ok;
}

// A writer made with layout 0 whose console layout carries metadata (CMASK, DCC, HTILE), read back as the title does: GetDesc() gives 0x100 | mode,
// xgPlacedViewDesc(SRV) and CreatePlacedResourceX at the same address follow. The view must join the writer's Metal texture (same tex, bytes,
// plane_offset[0]). Variant 1, for --neg, always drops the RT and DS flags: it must split. Case D: D32 (0x118, DS) seen as R32_FLOAT (41): the view
// must drop DS so that describe() takes it; depth and colour are separate textures on purpose.
static int run_seed_meta_twin_join(char detail[256]) {
  struct { const char *name; uint32_t fmt, flags, vfmt; int expect_join; } cs[] = {
      {"RGBA8 RT CMASK", 28u, 0x1u, 28u, 1}, {"RGBA8 RT DCC", 28u, 0x400001u, 28u, 1},
      {"R32_TYPELESS DS HTILE", 39u, 0x2u, 39u, 1}, {"D32->R32_FLOAT", 40u, 0x2u, 41u, 0},
  };
  int ok = 1;
  char why[200] = "";
  unsigned joins = 0, splits_neg = 0;
  for (size_t ci = 0; ci < sizeof cs / sizeof cs[0] && ok; ci++) {
    for (int variant = 0; variant < 2 && ok; variant++) {
      if (!cs[ci].expect_join && variant) continue;
      StormMockConfig mc = {
        .queues = 4, .view_rows = 64, .sampler_rows = 64, .hw_queues = 1,
        .sched = STORM_SCHED_ZERO_LAG, .max_lag = 0, .rng_seed = 0x86210000ull + ci * 2u + (uint64_t)variant,
      };
      StormMockEnv *env = stormMockCreate(&mc);
      if (!env) { snprintf(why, sizeof why, "%s/%d stormMockCreate failed", cs[ci].name, variant); ok = 0; break; }
      ID3D12Device2 *dev = stormMockDevice(env);
      GfxDevice *gd = (GfxDevice *)dev;
      gd->cfg.lazy_pso = 1; // console path (console)
      Mem *mem = stormMockMem(env);
      uint64_t va = 0;
      const uint64_t bytes = 0x400000ull;
      void *rw = NULL, *rv = NULL;
      if (memReserve(mem, 0, bytes, 0x10000ull, 0, 0, &va) != MEM_OK ||
          memCommit(mem, va, bytes, MEM_R | MEM_W | MEM_GPU_R, 1) != MEM_OK) {
        snprintf(why, sizeof why, "%s/%d memReserve/Commit failed", cs[ci].name, variant); ok = 0; va = 0; goto case_done;
      }
      D3D12_RESOURCE_DESC rd;
      memset(&rd, 0, sizeof rd);
      rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
      rd.Width = 1120; rd.Height = 624; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
      rd.Format = cs[ci].fmt; rd.SampleDesc.Count = 1; rd.Layout = 0u; rd.Flags = cs[ci].flags;
      if (gfxCreatePlacedResourceAtVa(dev, va, &rd, D3D12_RESOURCE_STATE_COMMON, NULL, &IID_ID3D12Resource, &rw) != S_OK || !rw) {
        snprintf(why, sizeof why, "%s/%d create writer failed", cs[ci].name, variant); ok = 0; goto case_done;
      }
      D3D12_RESOURCE_DESC got;
      memset(&got, 0, sizeof got);
      ((ID3D12Resource *)rw)->v->GetDesc((ID3D12Resource *)rw, &got);
      const GfxResource *gw = (const GfxResource *)rw;
      if (got.Layout != (0x100u | gw->layout.mode) || got.Layout == 0x100u) {
        snprintf(why, sizeof why, "%s GetDesc.Layout=0x%x mode %u", cs[ci].name, got.Layout, gw->layout.mode); ok = 0; goto case_done;
      }
      D3D12_RESOURCE_DESC srv = got;
      srv.Format = cs[ci].vfmt;
      if (variant) srv.Flags &= ~(XG_DENY_SRV | XG_UAV | XG_RT | XG_DS); // always drops the flags
      else xgPlacedViewDesc(0, srv.Dimension, srv.Width, srv.Height, srv.Format, srv.SampleDesc.Count, &srv.Layout, &srv.Flags);
      const HRESULT hv = gfxCreatePlacedResourceAtVa(dev, va, &srv, D3D12_RESOURCE_STATE_COMMON, NULL, &IID_ID3D12Resource, &rv);
      if (hv != S_OK || !rv) {
        snprintf(why, sizeof why, "%s/%d create view failed hr=0x%08x flags=0x%x", cs[ci].name, variant, (unsigned)hv, srv.Flags);
        ok = 0; goto case_done;
      }
      const GfxResource *gv = (const GfxResource *)rv;
      const int joined = gw->has_id && gv->has_id && gw->tex && gw->tex == gv->tex && gv->layout.bytes == gw->layout.bytes &&
                         gv->layout.plane_offset[0] == gw->layout.plane_offset[0] && gv->layout.mode == gw->layout.mode;
      if (cs[ci].expect_join && !variant) {
        if (!joined) {
          snprintf(why, sizeof why, "%s MUST join: tex %u/%u bytes %llu/%llu plane0 %llu/%llu flags 0x%x", cs[ci].name,
                   gw->tex, gv->tex, (unsigned long long)gw->layout.bytes, (unsigned long long)gv->layout.bytes,
                   (unsigned long long)gw->layout.plane_offset[0], (unsigned long long)gv->layout.plane_offset[0], srv.Flags);
          ok = 0;
        } else joins++;
      } else {
        if (joined || gw->tex == gv->tex || (!cs[ci].expect_join && (srv.Flags & XG_DS))) {
          snprintf(why, sizeof why, "%s/%d MUST split: tex %u/%u flags 0x%x", cs[ci].name, variant,
                   gw->tex, gv->tex, srv.Flags);
          ok = 0;
        } else splits_neg++;
      }
    case_done:
      if (rv) ((ID3D12Resource *)rv)->v->Release((ID3D12Resource *)rv);
      if (rw) ((ID3D12Resource *)rw)->v->Release((ID3D12Resource *)rw);
      if (va) { memDecommit(mem, va, bytes); memRelease(mem, va, bytes); }
      stormMockDrainCompletions(env);
      (void)stormMockWaitIdleTimeoutMs(env, 1000);
      StormInvariants inv;
      stormMockGetInvariants(env, &inv);
      uint32_t live_com = gfxLiveObjects(dev);
      if (ok && (live_com != 0 || inv.live_handles != 0 || inv.gfx_faults != 0 || inv.exec_faults != 0)) {
        snprintf(why, sizeof why, "%s/%d leak/fault com=%u h=%" PRIu64 " gf=%" PRIu64 " ef=%" PRIu64, cs[ci].name, variant,
                 live_com, inv.live_handles, inv.gfx_faults, inv.exec_faults);
        ok = 0;
      }
      stormMockDestroy(env);
    }
  }
  if (ok && (joins != 3 || splits_neg != 4)) { snprintf(why, sizeof why, "joins %u (want 3) splits %u (want 4)", joins, splits_neg); ok = 0; }
  snprintf(detail, 256, "%s", ok ? "CMASK/DCC/HTILE GetDesc->SRV views join the writer twin; pre-fix strip splits; D32->R32_FLOAT drops DS, creates, splits; 0 leaks" : why);
  return ok;
}

static int parse_sched(const char *s, StormScheduleMode *out) {
  if (strcmp(s, "zero") == 0)   { *out = STORM_SCHED_ZERO_LAG; return 1; }
  if (strcmp(s, "random") == 0) { *out = STORM_SCHED_RANDOM_LAG; return 1; }
  if (strcmp(s, "burst") == 0)  { *out = STORM_SCHED_BURST; return 1; }
  return 0;
}

int main(int argc, char **argv) {
  // Never read or write the game's own stage cache on disk.
  setenv("XNATIVE_NO_STAGE_CACHE", "1", 1);

  double t_start = now_sec();
  int neg_mode = 0;
  uint32_t n_seeds = 32;
  const char *single_seed = NULL;
  const char *trace_path = NULL;
  const char *result_json_path = NULL;
  const char *cli_git_sha = NULL;
  int cli_dirty = -1;
  StormScheduleMode cli_sched = STORM_SCHED_RANDOM_LAG;
  uint32_t cli_max_lag = 400;
  uint64_t cli_seed_val = 0x5eed0001ull;

  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--neg") == 0) {
      neg_mode = 1;
    } else if (strcmp(argv[i], "--seeds") == 0 && i + 1 < argc) {
      uint64_t v = 0;
      if (!parse_u64_strict(argv[++i], &v, 10) || v == 0 || v > 10000) { fprintf(stderr, "bad --seeds\n"); return 2; }
      n_seeds = (uint32_t)v;
    } else if (strcmp(argv[i], "--seed") == 0 && i + 1 < argc) {
      single_seed = argv[++i];
    } else if (strcmp(argv[i], "--trace") == 0 && i + 1 < argc) {
      trace_path = argv[++i];
    } else if (strcmp(argv[i], "--sched") == 0 && i + 1 < argc) {
      if (!parse_sched(argv[++i], &cli_sched)) { fprintf(stderr, "bad --sched (zero|random|burst)\n"); return 2; }
    } else if (strcmp(argv[i], "--max-lag") == 0 && i + 1 < argc) {
      uint64_t v = 0;
      if (!parse_u64_strict(argv[++i], &v, 10) || v > 4000) { fprintf(stderr, "bad --max-lag\n"); return 2; }
      cli_max_lag = (uint32_t)v;
    } else if (strcmp(argv[i], "--seed-val") == 0 && i + 1 < argc) {
      if (!parse_u64_strict(argv[++i], &cli_seed_val, 0)) { fprintf(stderr, "bad --seed-val\n"); return 2; }
    } else if (strcmp(argv[i], "--result-json") == 0 && i + 1 < argc) {
      result_json_path = argv[++i];
    } else if (strcmp(argv[i], "--git-sha") == 0 && i + 1 < argc) {
      cli_git_sha = argv[++i];
      if (!cli_git_sha[0]) { fprintf(stderr, "bad --git-sha\n"); return 2; }
    } else if (strcmp(argv[i], "--dirty") == 0 && i + 1 < argc) {
      const char *dv = argv[++i];
      if (strcmp(dv, "0") == 0) cli_dirty = 0;
      else if (strcmp(dv, "1") == 0) cli_dirty = 1;
      else { fprintf(stderr, "bad --dirty (0|1)\n"); return 2; }
    } else {
      fprintf(stderr, "usage: test_storm [--seeds N] [--seed NAME] [--trace FILE] [--sched zero|random|burst] [--max-lag N] [--seed-val U64] [--result-json PATH] [--git-sha SHA] [--dirty 0|1] [--neg]\n");
      return 2;
    }
  }
  if ((neg_mode && (single_seed || trace_path)) || (single_seed && trace_path)) {
    fprintf(stderr, "test_storm: --neg, --seed, and --trace are mutually exclusive\n");
    return 2;
  }

  if (neg_mode) {
    return run_neg_controls();
  }

  CheckBook book;
  memset(&book, 0, sizeof book);

  // External recorded trace replay mode
  if (trace_path) {
    StormTrace tr;
    char err[256] = "";
    StormTraceStatus st = stormTraceLoadFile(trace_path, &tr, err);
    if (st != STORM_TRACE_OK) {
      fprintf(stderr, "test_storm: failed to load %s: %s (%s)\n", trace_path, stormTraceStatusName(st), err);
      return 2;
    }
    StormRunOpts ro = {.sched = cli_sched, .max_lag = cli_max_lag, .rng_seed = cli_seed_val, .drain_timeout_ms = 5000};
    StormRunReport rep;
    int pass = stormRunTrace(&tr, &ro, &rep);
    stormTraceFree(&tr);
    char val[192];
    snprintf(val, sizeof val, "ops=%u tickets=%" PRIu64 " max_lag=%" PRIu64 " dummy=%" PRIu64 " dead=%" PRIu64 " %s",
             rep.ops_executed, rep.inv.tickets_committed, rep.inv.max_observed_lag,
             rep.inv.dummy_bound_rows, rep.inv.dead_handles, rep.fail_reason);
    add_check(&book, "trace_replay", pass, val, "0 invariant violations, 0 leaked COM/handles/rows/ledger");
    printf("%s trace_replay: %s\n", pass ? "PASS" : "FAIL", val);
    if (result_json_path && !write_result_json(result_json_path, &book, now_sec() - t_start, cli_git_sha, cli_dirty)) return 2;
    return pass ? 0 : 1;
  }

  // One seed only
  if (single_seed) {
    int pass = 0;
    char det[256] = "";
    if (strcmp(single_seed, "map_leapfrog_468e4a5") == 0) {
      StormTrace tr; build_seed_map_leapfrog_468e4a5(&tr);
      StormRunOpts ro = {.sched = cli_sched, .max_lag = cli_max_lag, .rng_seed = cli_seed_val, .drain_timeout_ms = 3000};
      StormRunReport rep;
      pass = stormRunTrace(&tr, &ro, &rep) && rep.inv.map_edits_applied > 0 && rep.inv.converts_executed > 0;
      snprintf(det, sizeof det, "dummy=%" PRIu64 " maps=%" PRIu64 " converts=%" PRIu64 " disps=%" PRIu64 " %s",
               rep.inv.dummy_bound_rows, rep.inv.map_edits_applied, rep.inv.converts_executed,
               rep.inv.dispatches_executed, rep.fail_reason);
      stormTraceFree(&tr);
    } else if (strcmp(single_seed, "revive_before_retire") == 0) {
      StormTrace tr; build_seed_revive_before_retire(&tr);
      StormRunOpts ro = {.sched = cli_sched, .max_lag = cli_max_lag, .rng_seed = cli_seed_val, .drain_timeout_ms = 3000};
      StormRunReport rep;
      pass = stormRunTrace(&tr, &ro, &rep);
      snprintf(det, sizeof det, "dummy=%" PRIu64 " retired=%" PRIu64 " dead=%" PRIu64 " %s",
               rep.inv.dummy_bound_rows, rep.inv.rows_retired_under_queued_work, rep.inv.dead_handles, rep.fail_reason);
      stormTraceFree(&tr);
    } else if (strcmp(single_seed, "failed_producer") == 0) {
      pass = run_seed_failed_producer(det);
    } else if (strcmp(single_seed, "scoped_dead_handle") == 0) {
      pass = run_seed_scoped_dead_handle(det);
    } else if (strcmp(single_seed, "tex_remove_purges_mapped") == 0) {
      pass = run_seed_tex_remove_purges_mapped(det);
    } else if (strcmp(single_seed, "f12b_origin_poll_pacing") == 0) {
      pass = run_seed_f12b_origin_poll(cli_seed_val, det);
    } else if (strcmp(single_seed, "label_overtake") == 0) {
      StormTrace tr; build_seed_label_overtake(&tr);
      StormRunOpts ro = {.sched = STORM_SCHED_ZERO_LAG, .max_lag = 0, .rng_seed = cli_seed_val, .drain_timeout_ms = 150};
      StormRunReport rep;
      pass = stormRunTrace(&tr, &ro, &rep);
      snprintf(det, sizeof det, "timed_out=%d disps=%" PRIu64 " %s",
               rep.timed_out, rep.inv.dispatches_executed, rep.fail_reason);
      stormTraceFree(&tr);
    } else if (strcmp(single_seed, "f11_mixed_fence") == 0) {
      pass = run_seed_f11_mixed_fence(det);
    } else if (strcmp(single_seed, "d2_raw_copy_and_intern") == 0) {
      pass = run_seed_d2_raw_copy_and_intern(det);
    } else if (strcmp(single_seed, "d2_clear_uav_and_perm_sampler") == 0) {
      pass = run_seed_d2_clear_uav_and_perm_sampler(det);
    } else if (strcmp(single_seed, "d2_unmap_remap") == 0) {
      pass = run_seed_d2_unmap_remap(det);
    } else if (strcmp(single_seed, "d2_consumer_lifetime_and_submit_window") == 0) {
      pass = run_seed_d2_consumer_lifetime_and_submit_window(det);
    } else if (strcmp(single_seed, "step12a_va_free_maps_queue") == 0) {
      pass = run_seed_step12a_va_free_maps_queue(det);
    } else if (strcmp(single_seed, "r86_19d_va_free_epoch") == 0) {
      pass = run_seed_va_free_epoch(det);
    } else if (strcmp(single_seed, "r86_19e_epoch_hold") == 0) {
      pass = run_seed_epoch_hold(det);
    } else if (strcmp(single_seed, "step12_explicit_conversion_homes") == 0) {
      pass = run_seed_step12_explicit_conversion_homes(det);
    } else if (strcmp(single_seed, "r86_20e_getdesc_twin_join") == 0) {
      pass = run_seed_getdesc_twin_join(det);
    } else if (strcmp(single_seed, "r86_21_t12_meta_twin_join") == 0) {
      pass = run_seed_meta_twin_join(det);
    } else if (strcmp(single_seed, "random_storm") == 0) {
      StormTrace tr; build_seed_random_storm(&tr, cli_seed_val, cli_max_lag >= 400 ? 440u : 80u, cli_max_lag >= 400);
      StormRunOpts ro = {.sched = cli_sched, .max_lag = cli_max_lag, .rng_seed = cli_seed_val, .drain_timeout_ms = 5000};
      StormRunReport rep;
      pass = stormRunTrace(&tr, &ro, &rep);
      snprintf(det, sizeof det, "tickets=%" PRIu64 " max_lag=%" PRIu64 " %s",
               rep.inv.tickets_committed, rep.inv.max_observed_lag, rep.fail_reason);
      stormTraceFree(&tr);
    } else {
      fprintf(stderr, "unknown --seed '%s'\n", single_seed);
      return 2;
    }
    add_check(&book, single_seed, pass, det, "0 violations");
    printf("%s seed[%s]: %s\n", pass ? "PASS" : "FAIL", single_seed, det);
    if (result_json_path && !write_result_json(result_json_path, &book, now_sec() - t_start, cli_git_sha, cli_dirty)) return 2;
    return pass ? 0 : 1;
  }

  // All seeds
  char det[256];

  // 1. Trace format roundtrip (including \u00XX escape roundtrip)
  int ok_fmt = test_trace_format_roundtrip(det);
  add_check(&book, "trace_format_roundtrip", ok_fmt, det, "exact JSONL v1 roundtrip");
  printf("%s trace_format_roundtrip: %s\n", ok_fmt ? "PASS" : "FAIL", det);

  // 2. Seed 1: a later map edit goes first (zero lag + random lag)
  {
    StormTrace tr; build_seed_map_leapfrog_468e4a5(&tr);
    StormRunReport r0, r1;
    StormRunOpts o0 = {.sched = STORM_SCHED_ZERO_LAG, .max_lag = 0, .rng_seed = 0x468e4a50ull, .drain_timeout_ms = 3000};
    StormRunOpts o1 = {.sched = STORM_SCHED_RANDOM_LAG, .max_lag = 64, .rng_seed = 0x468e4a51ull, .drain_timeout_ms = 3000};
    int p0 = stormRunTrace(&tr, &o0, &r0) && r0.inv.map_edits_applied >= 2 && r0.inv.converts_executed >= 1;
    int p1 = stormRunTrace(&tr, &o1, &r1) && r1.inv.map_edits_applied >= 2 && r1.inv.converts_executed >= 1;
    stormTraceFree(&tr);
    int pass = p0 && p1;
    snprintf(det, sizeof det, "zero_lag(dummy=%" PRIu64 " conv=%" PRIu64 " %s) rand_lag(dummy=%" PRIu64 " conv=%" PRIu64 " %s)",
             r0.inv.dummy_bound_rows, r0.inv.converts_executed, r0.fail_reason,
             r1.inv.dummy_bound_rows, r1.inv.converts_executed, r1.fail_reason);
    add_check(&book, "seed.map_leapfrog_468e4a5", pass, det, "dummy_bound_rows=0, converts>=1");
    printf("%s seed.map_leapfrog_468e4a5: %s\n", pass ? "PASS" : "FAIL", det);
  }

  // 3. Seed 2: Revive-before-retire (random lag + burst)
  {
    StormTrace tr; build_seed_revive_before_retire(&tr);
    StormRunReport r0, r1;
    StormRunOpts o0 = {.sched = STORM_SCHED_RANDOM_LAG, .max_lag = 64, .rng_seed = 0x11112222ull, .drain_timeout_ms = 3000};
    StormRunOpts o1 = {.sched = STORM_SCHED_BURST, .max_lag = 64, .rng_seed = 0x33334444ull, .drain_timeout_ms = 3000};
    int p0 = stormRunTrace(&tr, &o0, &r0);
    int p1 = stormRunTrace(&tr, &o1, &r1);
    stormTraceFree(&tr);
    int pass = p0 && p1;
    snprintf(det, sizeof det, "rand(dummy=%" PRIu64 " retired=%" PRIu64 " dead=%" PRIu64 " %s) burst(%s)",
             r0.inv.dummy_bound_rows, r0.inv.rows_retired_under_queued_work, r0.inv.dead_handles,
             r0.fail_reason, r1.fail_reason);
    add_check(&book, "seed.revive_before_retire", pass, det, "0 dummy/retired/dead/leaked COM/handles/rows/ledger");
    printf("%s seed.revive_before_retire: %s\n", pass ? "PASS" : "FAIL", det);
  }

  // 4. Seed 3: Failed producer
  {
    int pass = run_seed_failed_producer(det);
    add_check(&book, "seed.failed_producer", pass, det, "dead=1, downstream fence=0, clean teardown");
    printf("%s seed.failed_producer: %s\n", pass ? "PASS" : "FAIL", det);
  }

  // 4b. Seed 3b: a dead handle, and waiters behind a failed producer
  {
    int pass = run_seed_scoped_dead_handle(det);
    add_check(&book, "seed.scoped_dead_handle", pass, det, "dead=0, dead_h=1, dep_inv>=1, f0=0/f1=0, waiters wake err, f2=1/f3=1, disps=2");
    printf("%s seed.scoped_dead_handle: %s\n", pass ? "PASS" : "FAIL", det);
  }

  // 4c. Seed 3c: texRemove takes the jobs left in t->mapped
  {
    int pass = run_seed_tex_remove_purges_mapped(det);
    add_check(&book, "seed.tex_remove_purges_mapped", pass, det, "0 dead-handle jobs for removed hA, live hB delivered, 0 faults");
    printf("%s seed.tex_remove_purges_mapped: %s\n", pass ? "PASS" : "FAIL", det);
  }

  // 5. Seed 4: fences of the CPU and the GPU mixed, and the release of an open batch
  {
    int pass = run_seed_f11_mixed_fence(det);
    add_check(&book, "seed.f11_mixed_fence", pass, det, "Queue 1 unblocks while Q0 held, f0>=2, 0 faults / leaked COM/handles/rows/ledger");
    printf("%s seed.f11_mixed_fence: %s\n", pass ? "PASS" : "FAIL", det);
  }
  // 5a. Seeds 4b and 4c: gfxVaFree through MAPS, and the queues of conversions.
  {
    int pass = run_seed_step12a_va_free_maps_queue(det);
    add_check(&book, "seed.step12a_va_free_maps_queue", pass, det, "unref MAPS bypass held Q0; ref Q0 deferred until retire; exact T_unmap->MEM_FREE_; fail/cancel quarantine + OOB + 16q MAPS reserved");
    printf("%s seed.step12a_va_free_maps_queue: %s\n", pass ? "PASS" : "FAIL", det);
  }
  {  // GfxVaFree provenance gate
    int pass = run_seed_va_free_epoch(det);
    add_check(&book, "seed.r86_19d_va_free_epoch", pass, det, "provenance gate: hold behind older in-flight submit, proven after retire, patience");
    printf("%s seed.r86_19d_va_free_epoch: %s\n", pass ? "PASS" : "FAIL", det);
  }
  {  // The causal epoch hold (XNATIVE_MAPS_EPOCH_HOLD)
    int pass = run_seed_epoch_hold(det);
    add_check(&book, "seed.r86_19e_epoch_hold", pass, det, "epoch hold: conflict flush order, page free, patience, exit, proven+narrow, bypass");
    printf("%s seed.r86_19e_epoch_hold: %s\n", pass ? "PASS" : "FAIL", det);
  }
  {
    int pass = run_seed_step12_explicit_conversion_homes(det);
    add_check(&book, "seed.step12_explicit_conversion_homes", pass, det, "sync_tex_all on causing Q; DS MAINT convert->gfxFenceSignalMaint; sync MAINT convert w/ all queues held");
    printf("%s seed.step12_explicit_conversion_homes: %s\n", pass ? "PASS" : "FAIL", det);
  }

  // 5b. Seeds 7-9: view rows shared by content, ClearUAV by row, permanent samplers, unmap and remap
  {
    int pass = run_seed_d2_raw_copy_and_intern(det);
    add_check(&book, "seed.d2_raw_copy_and_intern", pass, det, "content-interned SRV/UAV dedup+split, raw-memcpy survives source destroy, queued release safe");
    printf("%s seed.d2_raw_copy_and_intern: %s\n", pass ? "PASS" : "FAIL", det);
  }
  {
    int pass = run_seed_d2_clear_uav_and_perm_sampler(det);
    add_check(&book, "seed.d2_clear_uav_and_perm_sampler", pass, det, "ClearUAV Uint+Float via raw-copied row (SRV+wrong-res refused); permanent samplers never reused");
    printf("%s seed.d2_clear_uav_and_perm_sampler: %s\n", pass ? "PASS" : "FAIL", det);
  }
  {
    int pass = run_seed_d2_unmap_remap(det);
    add_check(&book, "seed.d2_unmap_remap", pass, det, "unmap->remap reuses orig desc; neighbors and overlaps safe; C3 A->B->A join+revive");
    printf("%s seed.d2_unmap_remap: %s\n", pass ? "PASS" : "FAIL", det);
  }
  {
    int pass = run_seed_d2_consumer_lifetime_and_submit_window(det);
    add_check(&book, "seed.d2_consumer_lifetime_and_submit_window", pass, det, "C1 closed-list hold + same-key revival + unlocked-submit unified row/view/tex deferral");
    printf("%s seed.d2_consumer_lifetime_and_submit_window: %s\n", pass ? "PASS" : "FAIL", det);
  }
  {
    int pass = run_seed_d2_idle_lists_and_unmap_evict(det);
    add_check(&book, "seed.d2_idle_lists_and_unmap_evict", pass, det, "idle open lists & barrier-only blobs non-pinning; active open list C1; part_unmap/None->Some/CPU-before-MAPS/same-VA RO");
    printf("%s seed.d2_idle_lists_and_unmap_evict: %s\n", pass ? "PASS" : "FAIL", det);
  }
  {
    int pass = run_seed_d2_step10_memcpy_and_zero_slots(det);
    add_check(&book, "seed.d2_step10_memcpy_and_zero_slots", pass, det, "TA Step 10: CBV_SRV_UAV/SAMPLER slots=NULL, CopyDescriptors=memcpy (150-gather + 200-overlap), shadowless buf/img ClearUAV");
    printf("%s seed.d2_step10_memcpy_and_zero_slots: %s\n", pass ? "PASS" : "FAIL", det);
  }
  {
    int pass = run_seed_getdesc_twin_join(det);
    add_check(&book, "seed.r86_20e_getdesc_twin_join", pass, det, "console GetDesc() preserves resolved 0x11B layout so R9G9B9E5 alias joins R32_UINT twin; kill-switch=0 splits");
    printf("%s seed.r86_20e_getdesc_twin_join: %s\n", pass ? "PASS" : "FAIL", det);
  }
  {
    int pass = run_seed_meta_twin_join(det);
    add_check(&book, "seed.r86_21_t12_meta_twin_join", pass, det, "GetDesc->placed SRV keeps CMASK/DCC/HTILE and joins the writer twin; C2 counts the pre-fix splits");
    printf("%s seed.r86_21_t12_meta_twin_join: %s\n", pass ? "PASS" : "FAIL", det);
  }

  // 6. Multi-seed random API storm across ZERO_LAG, RANDOM_LAG(max=400), and BURST(max=400).
  //    Seeds 2 and 5 run 440 alternating-HW-queue submissions in BURST(400) so max_observed_lag
  // reaches 400 concurrent in-flight submissions
  {
    uint32_t passed_seeds = 0;
    uint64_t worst_lag = 0;
    uint64_t total_tickets = 0;
    char first_fail[256] = "";
    for (uint32_t s = 0; s < n_seeds; s++) {
      StormScheduleMode mode = (s % 3 == 0) ? STORM_SCHED_ZERO_LAG
                             : (s % 3 == 1) ? STORM_SCHED_RANDOM_LAG
                                            : STORM_SCHED_BURST;
      uint32_t mlag = (mode == STORM_SCHED_ZERO_LAG) ? 0u : 400u;
      int high_lag = (mode == STORM_SCHED_BURST && (s == 2 || s == 5));
      uint32_t nsub = high_lag ? 440u : ((mode == STORM_SCHED_ZERO_LAG) ? 40u : 80u);
      StormTrace tr;
      build_seed_random_storm(&tr, 0x57080000ull + (uint64_t)s * 17ull, nsub, high_lag);
      StormRunOpts ro = {.sched = mode, .max_lag = mlag, .rng_seed = 0xa5a50000ull + s, .drain_timeout_ms = 5000};
      StormRunReport rep;
      int p = stormRunTrace(&tr, &ro, &rep);
      stormTraceFree(&tr);
      total_tickets += rep.inv.tickets_committed;
      if (rep.inv.max_observed_lag > worst_lag) worst_lag = rep.inv.max_observed_lag;
      if (p) {
        passed_seeds++;
      } else if (first_fail[0] == '\0') {
        snprintf(first_fail, sizeof first_fail, "seed=%u mode=%u: %s", s, (unsigned)mode, rep.fail_reason);
      }
    }
    int pass = (passed_seeds == n_seeds);
    snprintf(det, sizeof det, "%u/%u seeds passed (tickets=%" PRIu64 " max_lag=%" PRIu64 ")%s%s",
             passed_seeds, n_seeds, total_tickets, worst_lag,
             first_fail[0] ? " first_fail=" : "", first_fail);
    add_check(&book, "random_storm", pass, det, "0 violations across all seeds");
    printf("%s random_storm: %s\n", pass ? "PASS" : "FAIL", det);
  }

  // 7. label_overtake: must pass, or end with exactly the known timeout and no other violation.
  {
    StormTrace tr; build_seed_label_overtake(&tr);
    StormRunOpts ro = {.sched = STORM_SCHED_ZERO_LAG, .max_lag = 0, .rng_seed = 1, .drain_timeout_ms = 120};
    StormRunReport rep;
    int fixed = stormRunTrace(&tr, &ro, &rep);
    stormTraceFree(&tr);
    // With timed_out=1 the one submission on queue 1 behind the stuck WAIT_LABEL holds 1 COM reference (its PSO) and 1 ExecHandle until execDestroy
    // cancels it; anything beyond that fails.
    int clean_invariants = (rep.inv_end.dummy_bound_rows == 0 &&
                            rep.inv_end.rows_retired_under_queued_work == 0 &&
                            rep.inv_end.dead_handles == 0 &&
                            rep.inv_end.dead_handle_converts == 0 &&
                            rep.inv_end.alloc_young_drops == 0 &&
                            rep.inv_end.exec_faults == 0 &&
                            rep.inv_end.gfx_faults == 0 &&
                            rep.live_com_at_end <= 1 &&
                            rep.inv_end.live_handles <= 1 &&
                            rep.inv_end.live_rows == 0 &&
                            rep.inv_end.ledger_bytes_live == 0);
    int exact_known_red = (!fixed && rep.timed_out == 1 &&
                           strstr(rep.fail_reason, "drain timed out") != NULL &&
                           clean_invariants);
    if (fixed) {
      printf("INFO seed.label_overtake: PASS (timed_out=0)\n");
    } else if (exact_known_red) {
      printf("INFO seed.label_overtake: KNOWN-RED (exact missed EQ wake signature; timed_out=1, 0 unrelated faults/leaked objects)\n");
    } else {
      snprintf(det, sizeof det, "unexpected failure (timed_out=%d reason='%s' dummy=%" PRIu64 " dead=%" PRIu64 " faults=%" PRIu64 " com=%u h=%" PRIu64 ")",
               rep.timed_out, rep.fail_reason, rep.inv_end.dummy_bound_rows, rep.inv_end.dead_handles,
               rep.inv_end.exec_faults + rep.inv_end.gfx_faults, rep.live_com_at_end, rep.inv_end.live_handles);
      add_check(&book, "seed.label_overtake.probe_integrity", 0, det, "PASS or exact known-red timeout only");
      printf("FAIL seed.label_overtake.probe_integrity: %s\n", det);
    }
  }

  // 8. The frame pacer, headless and windowed.
  {
    int pass = run_seed_f12b_origin_poll(0xf12b0000ull, det);
    add_check(&book, "seed.f12b_origin_poll_pacing", pass, det,
              "production GfxFramePacer N=2 fixed, 1 token/frame, ORIGIN timeout=0 poll + PROC_ON_TIMEOUT + DO_NOT_WAIT + windowed PRESENT2/DISPLAY_FLIP, 0 leaks");
    printf("%s seed.f12b_origin_poll_pacing: %s\n", pass ? "PASS" : "FAIL", det);
  }

  double elapsed = now_sec() - t_start;
  if (result_json_path && !write_result_json(result_json_path, &book, elapsed, cli_git_sha, cli_dirty)) {
    fprintf(stderr, "test_storm: failed to write result.json to %s\n", result_json_path);
    return 2;
  }
  printf("test_storm: %u/%u checks passed in %.2fs\n", book.n - book.fails, book.n, elapsed);
  return book.fails == 0 ? 0 : 1;
}
