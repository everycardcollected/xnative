// DirectStorage, input, audio and the other host services without a GPU or a controller. --neg runs the planted faults.

#include "xnative_audio.h"
#include "xnative_dstorage.h"
#include "xnative_gameinput.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <zlib.h>

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg, ...)                                                    \
  do {                                                                           \
    if (cond) {                                                                  \
      g_pass++;                                                                  \
    } else {                                                                     \
      g_fail++;                                                                  \
      fprintf(stderr, "[FAIL] %s:%d: " msg "\n", __FILE__, __LINE__,             \
              ##__VA_ARGS__);                                                    \
    }                                                                            \
  } while (0)

static void ascii_to_wstr(const char *src, WCHAR *dst, size_t cap) {
  size_t i = 0;
  for (; src[i] != '\0' && i + 1 < cap; i++) {
    dst[i] = (WCHAR)(uint8_t)src[i];
  }
  dst[i] = 0;
}

static int write_host_file(const char *path, const void *data, size_t len) {
  FILE *fp = fopen(path, "wb");
  if (!fp) return -1;
  size_t nw = fwrite(data, 1, len, fp);
  fclose(fp);
  return (nw == len) ? 0 : -1;
}

// DirectStorage Test Fixtures (Mock Guest Mem + FIFO Fence/Event Tracker)
typedef struct DsTestGuestMem {
  uint8_t *backing;
  uint64_t guest_base;
  size_t size;
  _Atomic uint64_t begin_calls;
  _Atomic uint64_t end_calls;

  pthread_mutex_t mu;
  pthread_cond_t cv;
  uint64_t fence_log[32];
  uint32_t fence_count;
  uint32_t event_count;
  uint32_t error_event_count;
  int verify_before_fence_failed;

  // Expected slices to validate at each fence checkpoint
  uint8_t *expected_buf;
  size_t slice_size;
  uint32_t slices_per_checkpoint;
} DsTestGuestMem;

static void *mock_mem_begin(void *ctx, uint64_t va, uint64_t bytes, uint32_t access, uint64_t *bad) {
  (void)access;
  DsTestGuestMem *m = (DsTestGuestMem *)ctx;
  if (va < m->guest_base || va + bytes > m->guest_base + m->size) {
    if (bad) *bad = va;
    return NULL;
  }
  atomic_fetch_add(&m->begin_calls, 1u);
  return m->backing + (va - m->guest_base);
}

static void mock_mem_end(void *ctx, uint64_t va, uint64_t bytes) {
  (void)va; (void)bytes;
  DsTestGuestMem *m = (DsTestGuestMem *)ctx;
  atomic_fetch_add(&m->end_calls, 1u);
}

static HRESULT mock_signal_fence(void *ctx, void *fence, uint64_t value) {
  (void)fence;
  DsTestGuestMem *m = (DsTestGuestMem *)ctx;
  pthread_mutex_lock(&m->mu);
  if (m->fence_count < 32u) {
    m->fence_log[m->fence_count++] = value;
  }
  // Verify that all preceding requests for this checkpoint are already byte-exact in guest memory.
  if (m->expected_buf && m->slices_per_checkpoint > 0) {
    size_t check_bytes = (size_t)value * (size_t)m->slices_per_checkpoint * m->slice_size;
    if (check_bytes <= m->size) {
      if (memcmp(m->backing, m->expected_buf, check_bytes) != 0) {
        m->verify_before_fence_failed = 1;
      }
    }
  }
  pthread_cond_broadcast(&m->cv);
  pthread_mutex_unlock(&m->mu);
  return S_OK;
}

static void mock_set_event(void *ctx, HANDLE ev) {
  DsTestGuestMem *m = (DsTestGuestMem *)ctx;
  pthread_mutex_lock(&m->mu);
  if (ev == (HANDLE)(uintptr_t)0xE001u || ev == (HANDLE)(uintptr_t)0xE002u) {
    m->event_count++;
  } else {
    m->error_event_count++;
  }
  pthread_cond_broadcast(&m->cv);
  pthread_mutex_unlock(&m->mu);
}

// Custom XOR codec for testing pluggable decompression callback
static HRESULT mock_custom_xor_decompress(void *ctx, DSTORAGE_COMPRESSION_FORMAT fmt,
                                          const void *src, size_t src_bytes,
                                          void *dst, size_t dst_bytes,
                                          size_t *out_bytes) {
  (void)ctx;
  if (fmt != DSTORAGE_COMPRESSION_FORMAT_CUSTOM_0) {
    return E_NOTIMPL; // fall back to built-in none / ZLIB
  }
  if (src_bytes != dst_bytes) return E_DSTORAGE_DECOMPRESSION_ERROR;
  const uint8_t *s = (const uint8_t *)src;
  uint8_t *d = (uint8_t *)dst;
  for (size_t i = 0; i < src_bytes; i++) d[i] = (uint8_t)(s[i] ^ 0x5Au);
  *out_bytes = dst_bytes;
  return S_OK;
}

static void test_dstorage_positive(void) {
  printf("Running DirectStorage positive tests...\n");
  char tmpdir[] = XN_TEST_TMP "/xn_ds_pos_XXXXXX";
  CHECK(mkdtemp(tmpdir) != NULL, "mkdtemp failed");

  const uint32_t kNumReqs = 64;
  const uint32_t kNumFiles = 4;
  const uint32_t kCheckpoints = 8; // 8 requests per fence checkpoint
  const size_t kSliceSize = 4096;
  const size_t kTotalSize = kNumReqs * kSliceSize;

  uint8_t *expected = (uint8_t *)malloc(kTotalSize);
  uint8_t *guest_mem = (uint8_t *)calloc(1, kTotalSize);
  CHECK(expected && guest_mem, "alloc test buffers");

  for (uint32_t i = 0; i < kNumReqs; i++) {
    for (size_t b = 0; b < kSliceSize; b++) {
      expected[i * kSliceSize + b] = (uint8_t)((i * 37u + b * 13u + (b >> 5)) & 0xFFu);
    }
  }

  // Build 4 host files:
  // File 0 & 2: raw uncompressed slices (16 slices each)
  // File 1 & 3: zlib-compressed chunks with recorded offset & compressed size table
  char file_paths[4][512];
  uint64_t comp_off[64];
  uint32_t comp_sz[64];
  memset(comp_off, 0, sizeof(comp_off));
  memset(comp_sz, 0, sizeof(comp_sz));

  for (uint32_t fi = 0; fi < kNumFiles; fi++) {
    snprintf(file_paths[fi], sizeof(file_paths[fi]), "%s/pak_%u.bin", tmpdir, fi);
    if ((fi & 1u) == 0) {
      // Raw slices for requests where (req % 4 == fi)
      uint8_t raw_file[16 * 4096];
      uint32_t slot = 0;
      for (uint32_t i = 0; i < kNumReqs; i++) {
        if ((i % kNumFiles) == fi) {
          comp_off[i] = (uint64_t)slot * kSliceSize;
          comp_sz[i] = (uint32_t)kSliceSize;
          memcpy(raw_file + comp_off[i], expected + i * kSliceSize, kSliceSize);
          slot++;
        }
      }
      CHECK(write_host_file(file_paths[fi], raw_file, sizeof(raw_file)) == 0, "write raw file %u", fi);
    } else {
      // Zlib-compressed slices concatenated into file
      size_t cap = 16 * (kSliceSize + 256);
      uint8_t *zfile = (uint8_t *)malloc(cap);
      size_t cursor = 0;
      for (uint32_t i = 0; i < kNumReqs; i++) {
        if ((i % kNumFiles) == fi) {
          uLongf out_len = (uLongf)(cap - cursor);
          int zrc = compress2(zfile + cursor, &out_len,
                              expected + i * kSliceSize, (uLong)kSliceSize, Z_BEST_SPEED);
          CHECK(zrc == Z_OK, "zlib compress2 req %u", i);
          comp_off[i] = (uint64_t)cursor;
          comp_sz[i] = (uint32_t)out_len;
          cursor += (size_t)out_len;
        }
      }
      CHECK(write_host_file(file_paths[fi], zfile, cursor) == 0, "write zlib file %u", fi);
      free(zfile);
    }
  }

  DsTestGuestMem gm;
  memset(&gm, 0, sizeof(gm));
  gm.backing = guest_mem;
  gm.guest_base = 0x8000000000ull; // matches MEM_LO from mem.h
  gm.size = kTotalSize;
  gm.expected_buf = expected;
  gm.slice_size = kSliceSize;
  gm.slices_per_checkpoint = kNumReqs / kCheckpoints;
  pthread_mutex_init(&gm.mu, NULL);
  pthread_cond_init(&gm.cv, NULL);

  XnDStorageHostOps ops;
  memset(&ops, 0, sizeof(ops));
  ops.ctx = &gm;
  ops.mem_host_begin = mock_mem_begin;
  ops.mem_host_end = mock_mem_end;
  ops.signal_fence = mock_signal_fence;
  ops.set_event = mock_set_event;
  ops.decompress = mock_custom_xor_decompress;
  ops.root_dir = tmpdir;
  ops.worker_threads = 4;

  IDStorageFactory *factory = NULL;
  CHECK(xnativeDStorageCreateFactory(&ops, &IID_IDStorageFactory, (void **)&factory) == S_OK,
        "create DirectStorage factory");

  IDStorageFile *files[4] = { NULL, NULL, NULL, NULL };
  for (uint32_t fi = 0; fi < kNumFiles; fi++) {
    char rel[64];
    WCHAR wrel[64];
    snprintf(rel, sizeof(rel), "pak_%u.bin", fi);
    ascii_to_wstr(rel, wrel, 64);
    CHECK(factory->v->OpenFile(factory, wrel, &IID_IDStorageFile, (void **)&files[fi]) == S_OK,
          "OpenFile pak_%u.bin", fi);
    DSTORAGE_BY_HANDLE_FILE_INFORMATION finfo;
    CHECK(files[fi]->v->GetFileInformation(files[fi], &finfo) == S_OK && finfo.nFileSizeLow > 0,
          "GetFileInformation pak_%u.bin", fi);
  }

  DSTORAGE_QUEUE_DESC qdesc;
  memset(&qdesc, 0, sizeof(qdesc));
  qdesc.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
  qdesc.Capacity = 256;
  qdesc.Priority = DSTORAGE_PRIORITY_NORMAL;
  qdesc.Name = "main-io-queue";

  IDStorageQueue *queue = NULL;
  CHECK(factory->v->CreateQueue(factory, &qdesc, &IID_IDStorageQueue1, (void **)&queue) == S_OK,
        "CreateQueue");

  IDStorageStatusArray *status = NULL;
  CHECK(factory->v->CreateStatusArray(factory, kCheckpoints, "io-status",
                                      &IID_IDStorageStatusArray, (void **)&status) == S_OK,
        "CreateStatusArray");

  // Enqueue 64 concurrent file + zlib reads across 4 files, interleaved with 8 fences, status, and events.
  void *dummy_fence = (void *)(uintptr_t)0xF001u;
  for (uint32_t i = 0; i < kNumReqs; i++) {
    uint32_t fi = i % kNumFiles;
    DSTORAGE_REQUEST req;
    memset(&req, 0, sizeof(req));
    req.Options.CompressionFormat = (fi & 1u) ? DSTORAGE_COMPRESSION_FORMAT_ZLIB
                                              : DSTORAGE_COMPRESSION_FORMAT_NONE;
    req.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
    req.Options.DestinationType = DSTORAGE_REQUEST_DESTINATION_MEMORY;
    req.Source.File.Source = files[fi];
    req.Source.File.Offset = comp_off[i];
    req.Source.File.Size = comp_sz[i];
    req.Destination.Memory.Buffer = (void *)(uintptr_t)(gm.guest_base + (uint64_t)i * kSliceSize);
    req.Destination.Memory.Size = (UINT32)kSliceSize;
    req.UncompressedSize = (UINT32)kSliceSize;
    req.CancellationTag = i;
    req.Name = "read-slice";

    queue->v->EnqueueRequest(queue, &req);

    if (((i + 1u) % (kNumReqs / kCheckpoints)) == 0) {
      uint32_t cp = (i + 1u) / (kNumReqs / kCheckpoints);
      queue->v->EnqueueStatus(queue, status, cp - 1u);
      queue->v->EnqueueSignal(queue, dummy_fence, (UINT64)cp);
      if (cp == 4u) queue->v->EnqueueSetEvent(queue, (HANDLE)(uintptr_t)0xE001u);
      if (cp == 8u) queue->v->EnqueueSetEvent(queue, (HANDLE)(uintptr_t)0xE002u);
    }
  }

  DSTORAGE_QUEUE_INFO qinfo;
  queue->v->Query(queue, &qinfo);
  CHECK(qinfo.EmptySlotCount == (256u - (64u + 8u + 8u + 2u)),
        "Queue Query EmptySlotCount before submit (got %u)", qinfo.EmptySlotCount);

  queue->v->Submit(queue);

  // Wait for final checkpoint fence & events
  pthread_mutex_lock(&gm.mu);
  while (gm.fence_count < kCheckpoints || gm.event_count < 2u) {
    pthread_cond_wait(&gm.cv, &gm.mu);
  }
  pthread_mutex_unlock(&gm.mu);

  // Verify strict FIFO fence order & memory visibility at every fence.
  CHECK(gm.fence_count == kCheckpoints, "expected %u fences, got %u", kCheckpoints, gm.fence_count);
  int fifo_ok = 1;
  for (uint32_t c = 0; c < kCheckpoints; c++) {
    if (gm.fence_log[c] != (uint64_t)(c + 1u)) fifo_ok = 0;
  }
  CHECK(fifo_ok, "strict FIFO fence ordering 1..%u", kCheckpoints);
  CHECK(gm.verify_before_fence_failed == 0, "all preceding reads visible before every EnqueueSignal");
  CHECK(gm.event_count == 2u, "EnqueueSetEvent fired twice (got %u)", gm.event_count);
  CHECK(gm.error_event_count == 0u, "zero error events on clean batch");
  CHECK(memcmp(guest_mem, expected, kTotalSize) == 0, "all 64 buffers byte-exact");
  CHECK(atomic_load(&gm.begin_calls) == kNumReqs && atomic_load(&gm.end_calls) == kNumReqs,
        "memHostBegin/memHostEnd balanced (%llu/%llu)",
        (unsigned long long)atomic_load(&gm.begin_calls),
        (unsigned long long)atomic_load(&gm.end_calls));

  for (uint32_t c = 0; c < kCheckpoints; c++) {
    CHECK(status->v->IsComplete(status, c) == 1u && status->v->GetHResult(status, c) == S_OK,
          "status[%u] complete S_OK", c);
  }

  DSTORAGE_ERROR_RECORD err;
  queue->v->RetrieveErrorRecord(queue, &err);
  CHECK(err.FailureCount == 0u, "zero errors recorded");

  // Bonus positive check: memory-to-memory request with custom XOR decompression codec
  uint8_t custom_src[256];
  uint8_t custom_exp[256];
  for (size_t i = 0; i < sizeof(custom_src); i++) {
    custom_exp[i] = (uint8_t)(i * 3u + 7u);
    custom_src[i] = (uint8_t)(custom_exp[i] ^ 0x5Au);
  }
  // Place custom_src at guest_base + 0, destination at guest_base + 512
  memcpy(guest_mem, custom_src, sizeof(custom_src));
  memset(guest_mem + 512, 0, sizeof(custom_exp));

  DSTORAGE_REQUEST mreq;
  memset(&mreq, 0, sizeof(mreq));
  mreq.Options.CompressionFormat = DSTORAGE_COMPRESSION_FORMAT_CUSTOM_0;
  mreq.Options.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
  mreq.Options.DestinationType = DSTORAGE_REQUEST_DESTINATION_MEMORY;
  mreq.Source.Memory.Source = (const void *)(uintptr_t)(gm.guest_base);
  mreq.Source.Memory.Size = sizeof(custom_src);
  mreq.Destination.Memory.Buffer = (void *)(uintptr_t)(gm.guest_base + 512u);
  mreq.Destination.Memory.Size = sizeof(custom_exp);
  mreq.UncompressedSize = sizeof(custom_exp);
  mreq.Name = "mem-custom-codec";

  queue->v->EnqueueRequest(queue, &mreq);
  queue->v->EnqueueSignal(queue, dummy_fence, 99u);
  queue->v->Submit(queue);
  pthread_mutex_lock(&gm.mu);
  while (gm.fence_count < kCheckpoints + 1u) {
    pthread_cond_wait(&gm.cv, &gm.mu);
  }
  pthread_mutex_unlock(&gm.mu);
  queue->v->Close(queue);

  CHECK(memcmp(guest_mem + 512, custom_exp, sizeof(custom_exp)) == 0,
        "memory-to-memory pluggable decompression exact");

  status->v->Release(status);
  queue->v->Release(queue);
  for (uint32_t fi = 0; fi < kNumFiles; fi++) {
    files[fi]->v->Close(files[fi]);
    files[fi]->v->Release(files[fi]);
    unlink(file_paths[fi]);
  }
  factory->v->Release(factory);
  rmdir(tmpdir);
  pthread_cond_destroy(&gm.cv);
  pthread_mutex_destroy(&gm.mu);
  free(guest_mem);
  free(expected);
}

// Ops.on_batch_complete is a producer boundary: it fires for a STATUS / EVENT after
// retired REQUESTs, strictly after every earlier REQUEST's destination bytes are written and strictly before the
// STATUS entry completes / the event fires; never for an empty STATUS / EVENT, never for a SIGNAL.
// Mid-burst STATUS / EVENT entries while more REQUESTs remain queued in flight in the same queue coalesce
// until the burst drains (zero remaining REQUESTs) or the batch threshold (64 requests) is met.
typedef struct {
  DsTestGuestMem *gm;
  IDStorageStatusArray *status;
  const uint8_t *expected;
  size_t slice;
  uint32_t expected_status_idx;
  int check_event;
  _Atomic uint32_t calls, reqs, bad_bytes, bad_visible, bad_event;
} DsHookCheck;
static DsHookCheck *g_hook;
static int ds_hook_check(DsHookCheck *h, uint32_t total_reqs, uint32_t status_idx, int check_event) {
  int ok = 1;
  const size_t nb = (size_t)total_reqs * h->slice;
  if (memcmp(h->gm->backing, h->expected, nb) != 0) { atomic_fetch_add(&h->bad_bytes, 1u); ok = 0; }
  if (!check_event) {
    if (h->status->v->IsComplete(h->status, status_idx)) { atomic_fetch_add(&h->bad_visible, 1u); ok = 0; }
  } else {
    pthread_mutex_lock(&h->gm->mu);
    const uint32_t ev = h->gm->event_count;
    pthread_mutex_unlock(&h->gm->mu);
    if (ev) { atomic_fetch_add(&h->bad_event, 1u); ok = 0; }
  }
  return ok;
}
static void mock_on_batch_complete(void *ctx, uint32_t reqs) {
  (void)ctx;
  DsHookCheck *h = g_hook;
  atomic_fetch_add(&h->calls, 1u);
  const uint32_t total = atomic_fetch_add(&h->reqs, reqs) + reqs;
  (void)ds_hook_check(h, total, h->expected_status_idx, h->check_event);
}
static void ds_batch_hook_run(int neg) {
  const size_t kSlice = 4096, kBurst1 = 40, kBurst2 = 8, kN = kBurst1 + kBurst2;
  uint8_t *mem = calloc(2, kN * kSlice), *expected = malloc(kN * kSlice);
  CHECK(mem && expected, "alloc");
  for (size_t i = 0; i < kN * kSlice; i++) expected[i] = (uint8_t)((i * 7u) ^ (i >> 9));
  memcpy(mem + kN * kSlice, expected, kN * kSlice);   // the memory source region
  DsTestGuestMem gm;
  memset(&gm, 0, sizeof gm);
  gm.backing = mem; gm.guest_base = 0x8000000000ull; gm.size = 2 * kN * kSlice;
  pthread_mutex_init(&gm.mu, NULL);
  pthread_cond_init(&gm.cv, NULL);
  XnDStorageHostOps ops;
  memset(&ops, 0, sizeof ops);
  ops.ctx = &gm; ops.mem_host_begin = mock_mem_begin; ops.mem_host_end = mock_mem_end;
  ops.signal_fence = mock_signal_fence; ops.set_event = mock_set_event; ops.worker_threads = 4;
  ops.on_batch_complete = neg ? NULL : mock_on_batch_complete;
  IDStorageFactory *factory = NULL;
  CHECK(xnativeDStorageCreateFactory(&ops, &IID_IDStorageFactory, (void **)&factory) == S_OK, "hook factory");
  DSTORAGE_QUEUE_DESC qd;
  memset(&qd, 0, sizeof qd);
  qd.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY; qd.Capacity = 256; qd.Priority = DSTORAGE_PRIORITY_NORMAL; qd.Name = "hook-q";
  IDStorageQueue *queue = NULL;
  CHECK(factory->v->CreateQueue(factory, &qd, &IID_IDStorageQueue1, (void **)&queue) == S_OK, "hook queue");
  IDStorageStatusArray *status = NULL;
  CHECK(factory->v->CreateStatusArray(factory, 10, "hook-status", &IID_IDStorageStatusArray, (void **)&status) == S_OK, "status");
  DsHookCheck h;
  memset(&h, 0, sizeof h);
  h.gm = &gm; h.status = status; h.expected = expected; h.slice = kSlice;
  h.check_event = 1;
  g_hook = &h;
  // Burst 1: 40 requests with 4 STATUS entries among them and an EVENT at the end, in one Submit: the STATUS entries wait while more REQUESTs are
  // queued, and the callback comes once, after all 40 and before the EVENT is seen.
  for (uint32_t i = 0; i < kBurst1; i++) {
    DSTORAGE_REQUEST r;
    memset(&r, 0, sizeof r);
    r.Options.CompressionFormat = DSTORAGE_COMPRESSION_FORMAT_NONE;
    r.Options.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
    r.Options.DestinationType = DSTORAGE_REQUEST_DESTINATION_MEMORY;
    r.Source.Memory.Source = (const void *)(uintptr_t)(gm.guest_base + (kN + i) * kSlice);
    r.Source.Memory.Size = (UINT32)kSlice;
    r.Destination.Memory.Buffer = (void *)(uintptr_t)(gm.guest_base + (uint64_t)i * kSlice);
    r.Destination.Memory.Size = (UINT32)kSlice;
    r.UncompressedSize = (UINT32)kSlice;
    r.Name = "hook-slice";
    queue->v->EnqueueRequest(queue, &r);
    if ((i + 1u) % 8u == 0u && i + 1u < kBurst1) {
      const uint32_t cp = (i + 1u) / 8u - 1u;
      queue->v->EnqueueStatus(queue, status, cp);
      queue->v->EnqueueStatus(queue, status, cp + 4u);       // empty: no hook
      queue->v->EnqueueSignal(queue, (void *)(uintptr_t)0xF001u, cp + 1u);   // SIGNAL: no hook
    }
  }
  queue->v->EnqueueSetEvent(queue, (HANDLE)(uintptr_t)0xE001u);
  queue->v->EnqueueSetEvent(queue, (HANDLE)(uintptr_t)0xE002u);   // empty: no hook
  queue->v->Submit(queue);
  pthread_mutex_lock(&gm.mu);
  while (gm.event_count < 2u) pthread_cond_wait(&gm.cv, &gm.mu);
  pthread_mutex_unlock(&gm.mu);

  // Burst 2: standalone 8 requests + trailing STATUS (no more queued REQUESTs) -> fires once strictly before STATUS 8.
  h.check_event = 0;
  h.expected_status_idx = 8u;
  for (uint32_t i = kBurst1; i < kN; i++) {
    DSTORAGE_REQUEST r;
    memset(&r, 0, sizeof r);
    r.Options.CompressionFormat = DSTORAGE_COMPRESSION_FORMAT_NONE;
    r.Options.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
    r.Options.DestinationType = DSTORAGE_REQUEST_DESTINATION_MEMORY;
    r.Source.Memory.Source = (const void *)(uintptr_t)(gm.guest_base + (kN + i) * kSlice);
    r.Source.Memory.Size = (UINT32)kSlice;
    r.Destination.Memory.Buffer = (void *)(uintptr_t)(gm.guest_base + (uint64_t)i * kSlice);
    r.Destination.Memory.Size = (UINT32)kSlice;
    r.UncompressedSize = (UINT32)kSlice;
    r.Name = "hook-slice2";
    queue->v->EnqueueRequest(queue, &r);
  }
  queue->v->EnqueueStatus(queue, status, 8u);
  queue->v->EnqueueStatus(queue, status, 9u);   // empty: no hook
  queue->v->Submit(queue);
  while (!status->v->IsComplete(status, 9u)) sched_yield();

  if (!neg) {
    CHECK(atomic_load(&h.calls) == 2u, "on_batch_complete: 1 coalesced burst EVENT + 1 standalone STATUS (got %u)", atomic_load(&h.calls));
    CHECK(atomic_load(&h.reqs) == kN, "on_batch_complete: every request counted once (got %u)", atomic_load(&h.reqs));
    CHECK(atomic_load(&h.bad_bytes) == 0u, "on_batch_complete: all earlier requests' bytes written");
    CHECK(atomic_load(&h.bad_visible) == 0u && atomic_load(&h.bad_event) == 0u,
          "on_batch_complete: before the STATUS completes / the event fires");
  } else {
    // Negative control: the same checker run after the completion is visible must flag both STATUS and EVENT.
    int caught = 0;
    caught += !ds_hook_check(&h, kBurst1, 0u, 1);
    caught += !ds_hook_check(&h, kN, 8u, 0);
    CHECK(caught == 2 && atomic_load(&h.bad_visible) == 1u && atomic_load(&h.bad_event) == 1u,
          "NEG on_batch_complete checker catches a hook after completion visibility (caught %d)", caught);
  }
  g_hook = NULL;
  queue->v->Close(queue);
  status->v->Release(status);
  queue->v->Release(queue);
  factory->v->Release(factory);
  pthread_cond_destroy(&gm.cv);
  pthread_mutex_destroy(&gm.mu);
  free(mem); free(expected);
}

static void test_dstorage_negative(void) {
  printf("Running DirectStorage negative tests...\n");
  char tmpdir[] = XN_TEST_TMP "/xn_ds_neg_XXXXXX";
  CHECK(mkdtemp(tmpdir) != NULL, "mkdtemp failed");

  char short_path[512];
  snprintf(short_path, sizeof(short_path), "%s/short.bin", tmpdir);
  uint8_t short_data[32];
  memset(short_data, 0x42, sizeof(short_data));
  CHECK(write_host_file(short_path, short_data, sizeof(short_data)) == 0, "write short file");

  DsTestGuestMem gm;
  memset(&gm, 0, sizeof(gm));
  pthread_mutex_init(&gm.mu, NULL);
  pthread_cond_init(&gm.cv, NULL);

  XnDStorageHostOps ops;
  memset(&ops, 0, sizeof(ops));
  ops.ctx = &gm;
  ops.set_event = mock_set_event;
  ops.root_dir = tmpdir;
  ops.worker_threads = 2;
  // Intentionally ops.decompress = NULL so unsupported compression fails with E_NOTIMPL.

  IDStorageFactory *factory = NULL;
  CHECK(xnativeDStorageCreateFactory(&ops, &IID_IDStorageFactory, (void **)&factory) == S_OK,
        "create neg factory");

  // 1. Missing file returns ERROR_FILE_NOT_FOUND
  WCHAR wmissing[64];
  ascii_to_wstr("does_not_exist.pak", wmissing, 64);
  IDStorageFile *missing_f = NULL;
  HRESULT hr = factory->v->OpenFile(factory, wmissing, &IID_IDStorageFile, (void **)&missing_f);
  CHECK(hr == XN_HRESULT_FROM_WIN32(XN_ERROR_FILE_NOT_FOUND) && missing_f == NULL,
        "missing file returns ERROR_FILE_NOT_FOUND (got 0x%08x)", (unsigned)hr);

  // 2. Invalid queue capacity & priority
  DSTORAGE_QUEUE_DESC bad_q;
  memset(&bad_q, 0, sizeof(bad_q));
  bad_q.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
  bad_q.Capacity = 4; // < DSTORAGE_MIN_QUEUE_CAPACITY
  IDStorageQueue *q_bad = NULL;
  CHECK(factory->v->CreateQueue(factory, &bad_q, &IID_IDStorageQueue, (void **)&q_bad) == E_DSTORAGE_INVALIDQUEUEDEPTH,
        "invalid queue depth rejected");

  bad_q.Capacity = 128;
  bad_q.Priority = 99;
  CHECK(factory->v->CreateQueue(factory, &bad_q, &IID_IDStorageQueue, (void **)&q_bad) == E_DSTORAGE_INVALIDPRIORITY,
        "invalid queue priority rejected");

  // Open valid short file
  WCHAR wshort[64];
  ascii_to_wstr("short.bin", wshort, 64);
  IDStorageFile *short_f = NULL;
  CHECK(factory->v->OpenFile(factory, wshort, &IID_IDStorageFile, (void **)&short_f) == S_OK,
        "open short.bin");

  DSTORAGE_QUEUE_DESC qdesc;
  memset(&qdesc, 0, sizeof(qdesc));
  qdesc.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
  qdesc.Capacity = 128;
  qdesc.Priority = DSTORAGE_PRIORITY_NORMAL;
  IDStorageQueue *queue = NULL;
  CHECK(factory->v->CreateQueue(factory, &qdesc, &IID_IDStorageQueue1, (void **)&queue) == S_OK,
        "create neg queue");

  // 3. Truncated read must populate RetrieveErrorRecord and never corrupt destination memory.
  uint8_t dst_sentinel[128];
  uint8_t expected_sentinel[128];
  memset(dst_sentinel, 0xA5, sizeof(dst_sentinel));
  memset(expected_sentinel, 0xA5, sizeof(expected_sentinel));

  DSTORAGE_REQUEST trunc_req;
  memset(&trunc_req, 0, sizeof(trunc_req));
  trunc_req.Options.CompressionFormat = DSTORAGE_COMPRESSION_FORMAT_NONE;
  trunc_req.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
  trunc_req.Options.DestinationType = DSTORAGE_REQUEST_DESTINATION_MEMORY;
  trunc_req.Source.File.Source = short_f;
  trunc_req.Source.File.Offset = 0;
  trunc_req.Source.File.Size = 128; // File is only 32 bytes -> truncated read.
  trunc_req.Destination.Memory.Buffer = dst_sentinel;
  trunc_req.Destination.Memory.Size = sizeof(dst_sentinel);
  trunc_req.UncompressedSize = sizeof(dst_sentinel);
  trunc_req.Name = "truncated-read";

  IDStorageStatusArray *neg_st = NULL;
  CHECK(factory->v->CreateStatusArray(factory, 4u, "neg-st",
                                      &IID_IDStorageStatusArray, (void **)&neg_st) == S_OK,
        "create neg status array");

  queue->v->EnqueueRequest(queue, &trunc_req);
  queue->v->EnqueueStatus(queue, neg_st, 0u);
  queue->v->Submit(queue);
  while (!neg_st->v->IsComplete(neg_st, 0u)) {
    struct timespec ts = { 0, 1000000 };
    nanosleep(&ts, NULL);
  }
  CHECK(neg_st->v->GetHResult(neg_st, 0u) == XN_HRESULT_FROM_WIN32(XN_ERROR_HANDLE_EOF),
        "status[0] reflects truncated read EOF");
  queue->v->Close(queue);

  DSTORAGE_ERROR_RECORD err;
  queue->v->RetrieveErrorRecord(queue, &err);
  CHECK(err.FailureCount == 1u, "truncated read FailureCount == 1 (got %u)", err.FailureCount);
  CHECK(err.FirstFailure.HResult == XN_HRESULT_FROM_WIN32(XN_ERROR_HANDLE_EOF),
        "truncated read HR == ERROR_HANDLE_EOF (got 0x%08x)", (unsigned)err.FirstFailure.HResult);
  CHECK(err.FirstFailure.CommandType == DSTORAGE_COMMAND_TYPE_REQUEST, "error CommandType == REQUEST");
  CHECK(strcmp(err.FirstFailure.Request.RequestName, "truncated-read") == 0, "error RequestName captured");
  CHECK(memcmp(dst_sentinel, expected_sentinel, sizeof(dst_sentinel)) == 0,
        "destination memory untouched after truncated read");
  CHECK(gm.error_event_count >= 1u, "error event signaled on truncated read");
  queue->v->Release(queue);

  // 4. Unsupported compression format (GDEFLATE without codec) -> E_NOTIMPL, zero corruption.
  CHECK(factory->v->CreateQueue(factory, &qdesc, &IID_IDStorageQueue1, (void **)&queue) == S_OK,
        "create neg queue 2");

  DSTORAGE_REQUEST gdef_req;
  memset(&gdef_req, 0, sizeof(gdef_req));
  gdef_req.Options.CompressionFormat = DSTORAGE_COMPRESSION_FORMAT_GDEFLATE;
  gdef_req.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
  gdef_req.Options.DestinationType = DSTORAGE_REQUEST_DESTINATION_MEMORY;
  gdef_req.Source.File.Source = short_f;
  gdef_req.Source.File.Offset = 0;
  gdef_req.Source.File.Size = 32;
  gdef_req.Destination.Memory.Buffer = dst_sentinel;
  gdef_req.Destination.Memory.Size = 128;
  gdef_req.UncompressedSize = 128;
  gdef_req.Name = "unsupported-gdeflate";

  queue->v->EnqueueRequest(queue, &gdef_req);
  queue->v->EnqueueStatus(queue, neg_st, 1u);
  queue->v->Submit(queue);
  while (!neg_st->v->IsComplete(neg_st, 1u)) {
    struct timespec ts = { 0, 1000000 };
    nanosleep(&ts, NULL);
  }
  CHECK(neg_st->v->GetHResult(neg_st, 1u) == E_NOTIMPL, "status[1] reflects E_NOTIMPL");
  queue->v->Close(queue);

  queue->v->RetrieveErrorRecord(queue, &err);
  CHECK(err.FailureCount == 1u && err.FirstFailure.HResult == E_NOTIMPL,
        "unsupported GDEFLATE fails explicitly with E_NOTIMPL (got 0x%08x)",
        (unsigned)err.FirstFailure.HResult);
  CHECK(memcmp(dst_sentinel, expected_sentinel, sizeof(dst_sentinel)) == 0,
        "destination memory untouched after unsupported compression");
  queue->v->Release(queue);

  // 5. Corrupt zlib stream -> E_DSTORAGE_ZLIB_BADDATA, zero corruption.
  CHECK(factory->v->CreateQueue(factory, &qdesc, &IID_IDStorageQueue1, (void **)&queue) == S_OK,
        "create neg queue 3");

  DSTORAGE_REQUEST badz_req = gdef_req;
  badz_req.Options.CompressionFormat = DSTORAGE_COMPRESSION_FORMAT_ZLIB;
  badz_req.Name = "corrupt-zlib";

  queue->v->EnqueueRequest(queue, &badz_req);
  queue->v->EnqueueStatus(queue, neg_st, 2u);
  queue->v->Submit(queue);
  while (!neg_st->v->IsComplete(neg_st, 2u)) {
    struct timespec ts = { 0, 1000000 };
    nanosleep(&ts, NULL);
  }
  CHECK(neg_st->v->GetHResult(neg_st, 2u) == E_DSTORAGE_ZLIB_BADDATA, "status[2] reflects ZLIB_BADDATA");
  queue->v->Close(queue);

  queue->v->RetrieveErrorRecord(queue, &err);
  CHECK(err.FailureCount == 1u && err.FirstFailure.HResult == E_DSTORAGE_ZLIB_BADDATA,
        "corrupt zlib fails with E_DSTORAGE_ZLIB_BADDATA (got 0x%08x)",
        (unsigned)err.FirstFailure.HResult);
  CHECK(memcmp(dst_sentinel, expected_sentinel, sizeof(dst_sentinel)) == 0,
        "destination memory untouched after corrupt zlib");

  neg_st->v->Release(neg_st);

  queue->v->Release(queue);
  short_f->v->Close(short_f);
  short_f->v->Release(short_f);
  factory->v->Release(factory);
  unlink(short_path);
  rmdir(tmpdir);
  pthread_cond_destroy(&gm.cv);
  pthread_mutex_destroy(&gm.mu);
}

// GameInput Tests
typedef struct GiCbTracker {
  uint32_t count;
  uint32_t last_buttons;
  uint64_t last_ts;
} GiCbTracker;

static void on_gi_reading(GameInputCallbackToken token, void *ctx,
                          IGameInputReading *reading, uint8_t overrun) {
  (void)token; (void)overrun;
  GiCbTracker *t = (GiCbTracker *)ctx;
  GameInputGamepadState st;
  if (reading && reading->v->GetGamepadState(reading, &st)) {
    t->count++;
    t->last_buttons = st.buttons;
    t->last_ts = reading->v->GetTimestamp(reading);
  }
}

static void test_gameinput_positive(void) {
  printf("Running GameInput positive tests...\n");
  IGameInput *gi = NULL;
  CHECK(GameInputCreate(&gi) == S_OK && gi != NULL, "GameInputCreate");

  GiCbTracker tracker = { 0, 0, 0 };
  GameInputCallbackToken cb_tok = 0;
  CHECK(gi->v->RegisterReadingCallback(gi, NULL, GameInputKindGamepad, 0.0f,
                                       &tracker, on_gi_reading, &cb_tok) == S_OK && cb_tok != 0,
        "RegisterReadingCallback");

  GameInputGamepadState gp1 = { GameInputGamepadA, 0.25f, 0.0f, 0.5f, -0.5f, 0.0f, 0.0f };
  GameInputGamepadState gp2 = { GameInputGamepadA | GameInputGamepadB, 0.5f, 0.75f, 1.0f, 0.0f, -0.25f, 0.25f };
  GameInputGamepadState gp3 = { GameInputGamepadMenu, 0.0f, 1.0f, 0.0f, 1.0f, 0.5f, -0.5f };

  CHECK(xnativeGameInputPushGamepad(gi, 0, &gp1, 1000u) == S_OK, "push gp1");
  CHECK(xnativeGameInputPushGamepad(gi, 0, &gp2, 2000u) == S_OK, "push gp2");
  CHECK(xnativeGameInputPushGamepad(gi, 0, &gp3, 3000u) == S_OK, "push gp3");

  CHECK(tracker.count == 3u && tracker.last_buttons == GameInputGamepadMenu && tracker.last_ts == 3000u,
        "reading callback fired 3 times for gamepad only (got count=%u)", tracker.count);

  // GetCurrentReading (Gamepad) -> gp3
  IGameInputReading *r3 = NULL, *r2 = NULL, *r1 = NULL, *r2_fwd = NULL;
  CHECK(gi->v->GetCurrentReading(gi, GameInputKindGamepad, NULL, &r3) == S_OK && r3 != NULL,
        "GetCurrentReading gamepad");
  GameInputGamepadState out_gp;
  CHECK(r3->v->GetGamepadState(r3, &out_gp) == 1u &&
        out_gp.buttons == GameInputGamepadMenu && r3->v->GetTimestamp(r3) == 3000u,
        "r3 matches gp3");

  // Traverse backward with GetPreviousReading: r3 -> r2 -> r1
  CHECK(gi->v->GetPreviousReading(gi, r3, GameInputKindGamepad, NULL, &r2) == S_OK, "GetPreviousReading r3->r2");
  CHECK(r2->v->GetGamepadState(r2, &out_gp) == 1u &&
        out_gp.buttons == (GameInputGamepadA | GameInputGamepadB) && r2->v->GetTimestamp(r2) == 2000u,
        "r2 matches gp2");

  CHECK(gi->v->GetPreviousReading(gi, r2, GameInputKindGamepad, NULL, &r1) == S_OK, "GetPreviousReading r2->r1");
  CHECK(r1->v->GetGamepadState(r1, &out_gp) == 1u &&
        out_gp.buttons == GameInputGamepadA && r1->v->GetTimestamp(r1) == 1000u,
        "r1 matches gp1");

  // Traverse forward with GetNextReading: r1 -> r2_fwd
  CHECK(gi->v->GetNextReading(gi, r1, GameInputKindGamepad, NULL, &r2_fwd) == S_OK, "GetNextReading r1->r2");
  CHECK(r2_fwd->v->GetGamepadState(r2_fwd, &out_gp) == 1u && r2_fwd->v->GetTimestamp(r2_fwd) == 2000u,
        "forward traversal matches gp2");

  // Device inspection from reading
  IGameInputDevice *dev = NULL;
  r3->v->GetDevice(r3, &dev);
  CHECK(dev != NULL && (dev->v->GetDeviceStatus(dev) & GameInputDeviceConnected) != 0,
        "reading device connected");
  GameInputRumbleParams rumb = { 0.5f, 0.25f, 0.1f, 0.1f };
  dev->v->SetRumbleState(dev, &rumb);
  dev->v->Release(dev);

  // Stop & Unregister callback -> further pushes do not fire
  gi->v->StopCallback(gi, cb_tok);
  CHECK(xnativeGameInputPushGamepad(gi, 0, &gp1, 4000u) == S_OK, "push after StopCallback");
  CHECK(tracker.count == 3u, "StopCallback prevented callback invocation");
  CHECK(gi->v->UnregisterCallback(gi, cb_tok, 0u) == 1u, "UnregisterCallback returned true");

  r3->v->Release(r3);
  r2->v->Release(r2);
  r1->v->Release(r1);
  r2_fwd->v->Release(r2_fwd);
  gi->v->Release(gi);
}

static void test_gameinput_negative(void) {
  printf("Running GameInput negative tests...\n");
  CHECK(GameInputCreate(NULL) == E_POINTER, "GameInputCreate(NULL) -> E_POINTER");

  IGameInput *gi = NULL;
  CHECK(GameInputCreate(&gi) == S_OK, "GameInputCreate for neg");

  IGameInputReading *r = NULL;
  // Empty ring -> GAMEINPUT_E_READING_NOT_FOUND
  CHECK(gi->v->GetCurrentReading(gi, GameInputKindGamepad, NULL, &r) == GAMEINPUT_E_READING_NOT_FOUND,
        "empty ring returns GAMEINPUT_E_READING_NOT_FOUND");
  // Null output pointer -> E_POINTER
  CHECK(gi->v->GetCurrentReading(gi, GameInputKindGamepad, NULL, NULL) == E_POINTER,
        "GetCurrentReading NULL out -> E_POINTER");
  // Unknown input kind -> E_INVALIDARG
  CHECK(gi->v->GetCurrentReading(gi, GameInputKindUnknown, NULL, &r) == E_INVALIDARG,
        "GetCurrentReading Unknown kind -> E_INVALIDARG");
  // Null reference reading -> E_INVALIDARG
  CHECK(gi->v->GetNextReading(gi, NULL, GameInputKindGamepad, NULL, &r) == E_INVALIDARG,
        "GetNextReading NULL ref -> E_INVALIDARG");
  CHECK(gi->v->GetPreviousReading(gi, NULL, GameInputKindGamepad, NULL, &r) == E_INVALIDARG,
        "GetPreviousReading NULL ref -> E_INVALIDARG");
  // Null callback function -> E_INVALIDARG
  CHECK(gi->v->RegisterReadingCallback(gi, NULL, GameInputKindGamepad, 0.0f, NULL, NULL, NULL) == E_INVALIDARG,
        "RegisterReadingCallback NULL fn -> E_INVALIDARG");

  // Push 1 reading, save ref, then push 600 more to evict it -> GAMEINPUT_E_REFERENCE_READING_TOO_OLD
  GameInputGamepadState gp = { GameInputGamepadX, 0, 0, 0, 0, 0, 0 };
  CHECK(xnativeGameInputPushGamepad(gi, 0, &gp, 100u) == S_OK, "push initial");
  IGameInputReading *old_ref = NULL;
  CHECK(gi->v->GetCurrentReading(gi, GameInputKindGamepad, NULL, &old_ref) == S_OK, "get old_ref");
  for (uint32_t i = 0; i < XN_GAMEINPUT_RING_CAPACITY + 32u; i++) {
    xnativeGameInputPushGamepad(gi, 0, &gp, 200u + i);
  }
  CHECK(gi->v->GetNextReading(gi, old_ref, GameInputKindGamepad, NULL, &r) == GAMEINPUT_E_REFERENCE_READING_TOO_OLD,
        "evicted ref reading returns GAMEINPUT_E_REFERENCE_READING_TOO_OLD");

  old_ref->v->Release(old_ref);
  gi->v->Release(gi);
}

static void test_audio_positive(void) {
  printf("Running audio positive tests...\n");
  IXAudio2 *xa = NULL;
  CHECK(XAudio2Create(&xa, 0, 0) == S_OK && xa != NULL, "XAudio2Create");

  IXAudio2MasteringVoice *master = NULL;
  CHECK(xa->v->CreateMasteringVoice(xa, &master, 2u, 48000u, 0, NULL, NULL, 0) == S_OK && master,
        "CreateMasteringVoice stereo 48kHz");

  // Voice 1: Stereo float32
  XnWaveFormatEx fmt_f32_st = { XN_WAVE_FORMAT_IEEE_FLOAT, 2, 48000, 48000 * 8, 8, 32, 0 };
  // Voice 2: Mono float32
  XnWaveFormatEx fmt_f32_mo = { XN_WAVE_FORMAT_IEEE_FLOAT, 1, 48000, 48000 * 4, 4, 32, 0 };
  // Voice 3: Stereo int16 PCM
  XnWaveFormatEx fmt_i16_st = { XN_WAVE_FORMAT_PCM, 2, 48000, 48000 * 4, 4, 16, 0 };

  IXAudio2SourceVoice *v1 = NULL, *v2 = NULL, *v3 = NULL;
  CHECK(xa->v->CreateSourceVoice(xa, &v1, &fmt_f32_st, 0, 2.0f, NULL, NULL, NULL) == S_OK,
        "CreateSourceVoice v1");
  CHECK(xa->v->CreateSourceVoice(xa, &v2, &fmt_f32_mo, 0, 2.0f, NULL, NULL, NULL) == S_OK,
        "CreateSourceVoice v2");
  CHECK(xa->v->CreateSourceVoice(xa, &v3, &fmt_i16_st, 0, 2.0f, NULL, NULL, NULL) == S_OK,
        "CreateSourceVoice v3");

  float pcm1[128 * 2] = {0};
  float pcm2[128] = {0};
  int16_t pcm3[128 * 2] = {0};
  CHECK(v2->v->SetVolume(v2, 0.5f, 0) == S_OK, "v2 SetVolume 0.5");

  XAUDIO2_BUFFER b1 = { 0, sizeof(pcm1), (const uint8_t *)pcm1, 0, 0, 0, 0, 0, (void *)(uintptr_t)0xB001u };
  XAUDIO2_BUFFER b2 = { 0, sizeof(pcm2), (const uint8_t *)pcm2, 0, 0, 0, 0, 0, (void *)(uintptr_t)0xB002u };
  XAUDIO2_BUFFER b3 = { 0, sizeof(pcm3), (const uint8_t *)pcm3, 0, 0, 0, 0, 0, (void *)(uintptr_t)0xB003u };

  CHECK(v1->v->SubmitSourceBuffer(v1, &b1, NULL) == S_OK, "submit b1");
  CHECK(v2->v->SubmitSourceBuffer(v2, &b2, NULL) == S_OK, "submit b2");
  CHECK(v3->v->SubmitSourceBuffer(v3, &b3, NULL) == S_OK, "submit b3");
  static const struct { uint32_t begin, length; int ok; } part[] = {   // of the 128 frames
    {0, 128, 1}, {127, 0, 1}, {127, 1, 1}, {128, 0, 0}, {129, 0, 0}, {127, 2, 0}, {0, 129, 0}, {1, UINT32_MAX, 0}, {64, UINT32_MAX - 32, 0}, {UINT32_MAX, 1, 0}};
  for (unsigned i = 0; i < sizeof part / sizeof *part; i++) {
    XAUDIO2_BUFFER b = b1;
    b.PlayBegin = part[i].begin; b.PlayLength = part[i].length;
    CHECK((v1->v->SubmitSourceBuffer(v1, &b, NULL) == S_OK) == part[i].ok, "frames %u + %u of 128", part[i].begin, part[i].length);
  }
  CHECK(v1->v->Start(v1, 0, 0) == S_OK && v2->v->Start(v2, 0, 0) == S_OK && v3->v->Start(v3, 0, 0) == S_OK,
        "start all 3 source voices");

  // Verify AcpHal unified APU heap round-trip
  CHECK(ApuCreateHeap(1024 * 1024, 1024 * 1024) == S_OK, "ApuCreateHeap");
  void *apu_va = NULL;
  XN_APU_ADDRESS apu_addr = 0;
  CHECK(ApuAlloc(&apu_va, &apu_addr, 4096, 256, 0) == S_OK && apu_va && apu_addr != 0, "ApuAlloc");
  CHECK(ApuIsVirtualAddressValid(apu_va, 256) == 1, "ApuIsVirtualAddressValid");
  CHECK(ApuMapVirtualAddress(apu_va) == apu_addr, "ApuMapVirtualAddress");
  CHECK(ApuMapApuAddress(apu_addr) == apu_va, "ApuMapApuAddress");
  CHECK(ApuFree(apu_va) == S_OK, "ApuFree");

  v1->v->DestroyVoice(v1);
  v2->v->DestroyVoice(v2);
  v3->v->DestroyVoice(v3);
  master->v->DestroyVoice(master);
  xa->v->Release(xa);
}

static void test_audio_negative(void) {
  printf("Running Audio negative tests...\n");
  CHECK(XAudio2Create(NULL, 0, 0) == E_POINTER, "XAudio2Create(NULL) -> E_POINTER");

  IXAudio2 *xa = NULL;
  CHECK(XAudio2Create(&xa, 0, 0) == S_OK, "XAudio2Create neg");

  XnWaveFormatEx bad_fmt = { 99, 2, 48000, 0, 0, 32, 0 };
  IXAudio2SourceVoice *sv = NULL;
  CHECK(xa->v->CreateSourceVoice(xa, &sv, &bad_fmt, 0, 2.0f, NULL, NULL, NULL) == XAUDIO2_E_INVALID_CALL,
        "unsupported wave format rejected");

  // Ring underrun & overrun accounting
  XnAudioRing ring;
  CHECK(xnAudioRingInit(&ring, 64u, 2u, 48000u) == 0, "init small ring");
  float out[16 * 2];
  for (int i = 0; i < 32; i++) out[i] = 1.0f;
  CHECK(xnAudioRingRead(&ring, out, 16u) == 0u, "empty ring returns 0 real frames");
  int all_zero = 1;
  for (int i = 0; i < 32; i++) if (out[i] != 0.0f) all_zero = 0;
  CHECK(all_zero && atomic_load(&ring.underruns) == 16u, "ring underrun zero-filled & counted");

  float big[80 * 2];
  memset(big, 0, sizeof(big));
  CHECK(xnAudioRingWrite(&ring, big, 80u) == 64u && atomic_load(&ring.overruns) == 16u,
        "ring overrun clamped & counted");
  xnAudioRingDestroy(&ring);

  // Explicit E_NOTIMPL on hardware audio offload stubs (no silent corruption)
  void *h = NULL;
  CHECK(AcpHalCreate(&h) == E_NOTIMPL, "AcpHalCreate explicit E_NOTIMPL");
  CHECK(XApuConnect(NULL, &h) == E_NOTIMPL, "XApuConnect explicit E_NOTIMPL");
  CHECK(XDspConnectWithMaximumStreamLimit(8, &h) == E_NOTIMPL, "XDspConnect explicit E_NOTIMPL");

  xa->v->Release(xa);
}

// Main Entry Point
int main(int argc, char **argv) {
  int neg_mode = 0;
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--neg") == 0) neg_mode = 1;
  }

  if (!neg_mode) {
    printf("=== Task O Positive Test Suite (CPU-safe headless) ===\n");
    test_dstorage_positive();
    ds_batch_hook_run(0);
    test_gameinput_positive();
    test_audio_positive();
  } else {
    printf("=== Task O Negative Test Suite (CPU-safe headless) ===\n");
    test_dstorage_negative();
    ds_batch_hook_run(1);
    test_gameinput_negative();
    test_audio_negative();
  }

  printf("=== Summary (%s): %d passed, %d failed ===\n",
         neg_mode ? "NEGATIVE" : "POSITIVE", g_pass, g_fail);
  return g_fail == 0 ? 0 : 1;
}
