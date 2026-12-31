// Wait32/64BitValueX splits a command list at each wait: work before it runs at once, work after it waits until another queue or the CPU writes the
// label, and a held queue never deadlocks execMapSync on the MAPS queue.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>
#include "gfx.h"
#include "gfx_d3d12_xs.h"

static int bad;
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); bad = 1; } } while (0)
static void fault(void *c, const char *n, const char *d) { (void)c; printf("FAULT %s %s\n", n, d); bad = 1; }
static void *g_dev;
static void ended(void *c, uint64_t t, int f) { (void)c; if (g_dev) gfxEnded(g_dev, t, f); }

static ID3D12Resource *buf(ID3D12Device2 *d, uint32_t type, volatile uint64_t **p) {
  D3D12_HEAP_PROPERTIES hp = {.Type = type};
  D3D12_RESOURCE_DESC rd = {.Dimension = 1, .Width = 65536, .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = {1, 0}, .Layout = 1};
  ID3D12Resource *r = NULL; void *m = NULL;
  CHECK(d->v->CreateCommittedResource(d, &hp, 0, &rd, type == 2 ? 0xAC3 : 0x400, NULL, &IID_ID3D12Resource, (void **)&r) == S_OK);
  CHECK(r && r->v->Map(r, 0, NULL, &m) == S_OK);
  *p = m;
  return r;
}

int main(void) { @autoreleasepool {
  id<MTLDevice> m = MTLCreateSystemDefaultDevice();
  MemErr me; Mem *mem = memCreate((__bridge void *)m, &me);
  Tex *tex = texCreate(mem);
  ExecErr ee;
  ExecConfig ec = {.queues = 2, .view_rows = 256, .sampler_rows = 64, .fault = fault, .ended = ended, .clock_hz = 1000000000ull};
  Exec *e = execCreate((__bridge void *)m, mem, &ec, &ee);
  GfxConfig gc = {.fault = fault, .queues = 2, .view_rows = 256, .sampler_rows = 64, .timestamp_hz = 1000000000ull};
  ID3D12Device2 *d = NULL;
  if (!e || gfxCreateDevice(mem, tex, e, &gc, &IID_ID3D12Device2, (void **)&d) != S_OK) { printf("FAIL: no device\n"); return 1; }
  g_dev = d;

  volatile uint64_t *a, *b;
  ID3D12Resource *A = buf(d, 2, &a), *B = buf(d, 3, &b);
  uint64_t va = A->v->GetGPUVirtualAddress(A), vb = B->v->GetGPUVirtualAddress(B);
  a[0] = 0x1111; a[1] = 0x2222; a[2] = 0x3333; a[64] = 0;

  ID3D12CommandQueue *q[2]; ID3D12CommandAllocator *al[2]; ID3D12GraphicsCommandList6 *l[2];
  for (int i = 0; i < 2; i++) {
    D3D12_COMMAND_QUEUE_DESC qd = {.Type = i ? 2 : 0};
    CHECK(d->v->CreateCommandQueue(d, &qd, &IID_ID3D12CommandQueue, (void **)&q[i]) == S_OK);
    CHECK(d->v->CreateCommandAllocator(d, qd.Type, &IID_ID3D12CommandAllocator, (void **)&al[i]) == S_OK);
    CHECK(d->v->CreateCommandList(d, 0, qd.Type, al[i], NULL, &IID_ID3D12GraphicsCommandList, (void **)&l[i]) == S_OK);
  }
  gfxCopyMemory(l[0], vb, va, 8);
  CHECK(gfxListWaitValue(l[0], vb + 512, 8, 7, ~0ull, 5) == S_OK);        // GPU-written on queue 1
  gfxCopyMemory(l[0], vb + 8, va + 8, 8);
  CHECK(gfxListWaitValue(l[0], va + 512, 4, 7, 0xffffffffu, 9) == S_OK);  // CPU-written
  gfxCopyMemory(l[0], vb + 16, va + 16, 8);
  CHECK(gfxListWriteLabel(l[1], vb + 512, 8, 5) == S_OK);
  CHECK(l[0]->v->Close(l[0]) == S_OK); CHECK(l[1]->v->Close(l[1]) == S_OK);

  void *one[1] = {l[0]}; q[0]->v->ExecuteCommandLists(q[0], 1, one);
  usleep(150000);
  CHECK(b[0] == 0x1111); CHECK(b[1] == 0); CHECK(b[2] == 0);

  // Mapping a new buffer while queue 0 is held must not deadlock.
  uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  volatile uint64_t *c; (void)buf(d, 2, &c);
  CHECK(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0 < 1000000000ull);

  one[0] = l[1]; q[1]->v->ExecuteCommandLists(q[1], 1, one);
  usleep(150000);
  CHECK(b[1] == 0x2222); CHECK(b[2] == 0);

  *(volatile uint32_t *)&a[64] = 9;
  usleep(150000);
  CHECK(b[2] == 0x3333);

  printf(bad ? "FAILED\n" : "PASS test_list_waits\n");
  fflush(stdout);
  _exit(bad);
} }
