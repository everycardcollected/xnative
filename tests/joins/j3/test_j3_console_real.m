// The console's D3D12 interface end to end on a real Metal 4 GPU: a DirectStorage file is unpacked into guest memory and signals a fence, then a
// console compute shader runs through the shifted CommandQueueX and CommandListX vtables on that buffer. Also checks the fields that the game's
// inline fast paths read ([dev+0x18]==1, [list+0x18/+0x28/+0x30]==0) and the Win64 calls that return a struct.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdatomic.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <zlib.h>

#include "gfx.h"
#include "gfx_d3d12_xs.h"
#include "gfx_fssm_adapter.h"
#include "xnative_dstorage.h"

#define C(o, m, ...) (o)->v->m((o), ##__VA_ARGS__)

static const char *g_op = "init";
static _Atomic int g_exec_faults = 0;
static _Atomic int g_gfx_faults = 0;
static _Atomic int g_xs_traps = 0;
static void *g_dev = NULL;

static void fail(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));
static void fail(const char *fmt, ...) {
  fprintf(stderr, "[FAIL] test_j3_console_real (%s): ", g_op);
  va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap);
  fputc('\n', stderr); fflush(stderr);
  exit(1);
}

static void check_hr(HRESULT hr, const char *what) {
  if (hr != S_OK) fail("%s returned HRESULT 0x%08x", what, (unsigned)hr);
}

static void on_exec_fault(void *ctx, const char *name, const char *detail) {
  (void)ctx; atomic_fetch_add(&g_exec_faults, 1);
  fprintf(stderr, "[EXEC FAULT %s] %s\n", name, detail);
}
static void on_gfx_fault(void *ctx, const char *name, const char *detail) {
  (void)ctx; atomic_fetch_add(&g_gfx_faults, 1);
  fprintf(stderr, "[GFX FAULT %s] %s\n", name, detail);
}
static void on_xs_trap(void *ctx, const GfxXsTrapInfo *info) {
  (void)ctx; atomic_fetch_add(&g_xs_traps, 1);
  fprintf(stderr, "[XS TRAP] %s slot %u (+0x%x)\n", info->iface, info->slot, info->byte_offset);
}
static void on_ended(void *ctx, uint64_t ticket, int failed) {
  (void)ctx;
  if (g_dev) gfxEnded(g_dev, ticket, failed);
}

static void *ds_mem_begin(void *ctx, uint64_t va, uint64_t bytes, uint32_t access, uint64_t *bad) {
  Mem *mem = (Mem *)ctx;
  return memHostBegin(mem, va, bytes, access, bad);
}
static void ds_mem_end(void *ctx, uint64_t va, uint64_t bytes) {
  Mem *mem = (Mem *)ctx;
  memHostEnd(mem, va, bytes);
}
static HRESULT ds_signal_fence(void *ctx, void *fence, uint64_t value) {
  (void)ctx;
  GfxXsFence *f = (GfxXsFence *)fence;
  return C(f, Signal, value);
}

static NSData *load_file(const char *path) {
  NSData *d = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:path]];
  if (!d || d.length == 0) fail("failed to load %s", path);
  return d;
}

static D3D12_CPU_DESCRIPTOR_HANDLE cpu_at_xs(GfxXsDevice *dev, GfxXsDescHeap *heap, uint32_t idx) {
  D3D12_CPU_DESCRIPTOR_HANDLE h = C(heap, GetCPUDescriptorHandleForHeapStart);
  uint32_t inc = C(dev, GetDescriptorHandleIncrementSize, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  h.ptr += (uint64_t)idx * inc;
  return h;
}

int main(int argc, char **argv) {
  int neg = (argc > 1 && strcmp(argv[1], "--neg") == 0);
  @autoreleasepool {
    const char *corpus = getenv("XNATIVE_CORPUS");
    if (!corpus || !*corpus) corpus = "data/corpus";
    char cs_path[512];
    snprintf(cs_path, sizeof cs_path, "%s/frames/vqis/shaders/da72acbf805a315d.compute.bin", corpus);
    NSData *cs_guest = load_file(cs_path);

    g_op = "init_metal4";
    id<MTLDevice> mtl_dev = MTLCreateSystemDefaultDevice();
    if (!mtl_dev || ![mtl_dev supportsFamily:MTLGPUFamilyMetal4]) fail("Metal 4 device required");

    MemErr me = MEM_OK;
    Mem *mem = memCreate((__bridge void *)mtl_dev, &me);
    if (!mem || me != MEM_OK) fail("memCreate failed (%d)", me);
    Tex *tex = texCreate(mem);
    if (!tex) fail("texCreate failed");
    ExecConfig ec = {
      .queues = 2, .view_rows = 256, .sampler_rows = 64,
      .fault = on_exec_fault, .ended = on_ended,
    };
    ExecErr ee = EXEC_OK;
    Exec *exec = execCreate((__bridge void *)mtl_dev, mem, &ec, &ee);
    if (!exec || ee != EXEC_OK) fail("execCreate failed (%d)", ee);

    // 1. A device with the FSSM reflection adapter, wrapped in the console's d3d12_xs proxy.
    g_op = "create_xs_device";
    GfxConfig gc = {
      .reflect = gfxFssmReflectAdapter,
      .fault = on_gfx_fault,
      .queues = 2, .view_rows = 256, .sampler_rows = 64,
      .timestamp_hz = 1000000000ull,
    };
    ID3D12Device2 *inner_dev = NULL;
    check_hr(gfxCreateDevice(mem, tex, exec, &gc, &IID_ID3D12Device2, (void **)&inner_dev), "gfxCreateDevice");
    g_dev = inner_dev;

    GfxXsDevice *dev = NULL;
    check_hr(gfxXsWrapDevice(inner_dev, &dev), "gfxXsWrapDevice");
    gfxXsSetTrapHandler(dev, on_xs_trap, NULL);
    // Verify console inline CBV kill switch byte at [dev + 0x18] == 1
    if (*((const uint8_t *)dev + 0x18) != 1) fail("inline CBV kill switch [dev+0x18] != 1");

    D3D12_RESOURCE_DESC buf_desc = {
      .Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = 65536, .Height = 1,
      .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = {1, 0}, .Layout = 1,
      .Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
    };

    // 3. Create QueueX (slot 48), Allocator, CommandListX (slot 73), FenceX
    g_op = "create_queue_list_x";
    D3D12XBOX_COMMAND_QUEUE_DESC qd = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
    GfxXsQueue *q0 = NULL;
    check_hr(C(dev, CreateCommandQueueX, &qd, &IID_ID3D12CommandQueue, (void **)&q0), "CreateCommandQueueX");

    GfxXsAllocator *alloc = NULL;
    check_hr(C(dev, CreateCommandAllocator, D3D12_COMMAND_LIST_TYPE_DIRECT,
               &IID_ID3D12CommandAllocator, (void **)&alloc), "CreateCommandAllocator");

    D3D12XBOX_COMMAND_LIST_DESC cld = {
      .Type = D3D12_COMMAND_LIST_TYPE_DIRECT, .pCommandAllocator = alloc,
    };
    GfxXsCommandList *list = NULL;
    check_hr(C(dev, CreateCommandListX, &cld, &IID_ID3D12GraphicsCommandList, (void **)&list), "CreateCommandListX");
    // Verify inline PM4 kill switches at +0x18, +0x28, +0x30 == 0
    if (*(const uint64_t *)((const uint8_t *)list + 0x18) != 0 ||
        *(const uint64_t *)((const uint8_t *)list + 0x28) != 0 ||
        *(const uint64_t *)((const uint8_t *)list + 0x30) != 0)
      fail("CommandListX inline PM4 kill switches not 0");

    GfxXsFence *ds_fence = NULL, *gpu_fence = NULL;
    check_hr(C(dev, CreateFence, 0, 0, &IID_ID3D12Fence, (void **)&ds_fence), "CreateFence(ds)");
    check_hr(C(dev, CreateFence, 0, 0, &IID_ID3D12Fence, (void **)&gpu_fence), "CreateFence(gpu)");

    // 4. Create UAV work buffer + descriptor heap via console DeviceX
    g_op = "create_resources";
    D3D12_HEAP_PROPERTIES hp_def = {.Type = D3D12_HEAP_TYPE_DEFAULT};
    GfxXsResource *work_buf = NULL;
    check_hr(C(dev, CreateCommittedResource, &hp_def, 0, &buf_desc, 0, NULL,
               &IID_ID3D12Resource, (void **)&work_buf), "CreateCommittedResource(work)");
    uint64_t work_va = C(work_buf, GetGPUVirtualAddress);
    if (!work_va) fail("work_buf GPU VA is 0");

    D3D12_DESCRIPTOR_HEAP_DESC dhd_v = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    D3D12_DESCRIPTOR_HEAP_DESC dhd_s = {D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    GfxXsDescHeap *view_heap = NULL, *samp_heap = NULL;
    check_hr(C(dev, CreateDescriptorHeap, &dhd_v, &IID_ID3D12DescriptorHeap, (void **)&view_heap), "CreateDescriptorHeap(view)");
    check_hr(C(dev, CreateDescriptorHeap, &dhd_s, &IID_ID3D12DescriptorHeap, (void **)&samp_heap), "CreateDescriptorHeap(samp)");
    // The shader-visible view and sampler heaps lie in the same 4 GiB band, with a low half that is not zero.
    uint64_t vh_va = C(view_heap, GetGPUDescriptorHandleForHeapStart).ptr, sh_va = C(samp_heap, GetGPUDescriptorHandleForHeapStart).ptr;
    if ((vh_va >> 32) != (sh_va >> 32) || (vh_va & 0xFFFFFFFFu) == 0 || (sh_va & 0xFFFFFFFFu) == 0)
      fail("shader-visible heap band mismatch: vh=0x%llx sh=0x%llx", (unsigned long long)vh_va, (unsigned long long)sh_va);

    // CreatePlacedResourceX uses the guest gpu_va it is given.
    GfxXsResource *placed_alias = NULL;
    check_hr(C(dev, CreatePlacedResourceX, work_va, &buf_desc, 0, NULL, &IID_ID3D12Resource, (void **)&placed_alias),
             "CreatePlacedResourceX(work_va)");
    if (C(placed_alias, GetGPUVirtualAddress) != work_va)
      fail("CreatePlacedResourceX VA mismatch: got 0x%llx want 0x%llx",
           (unsigned long long)C(placed_alias, GetGPUVirtualAddress), (unsigned long long)work_va);

    D3D12_UNORDERED_ACCESS_VIEW_DESC buf_uav = {
      .Format = DXGI_FORMAT_R32_TYPELESS, .ViewDimension = D3D12_UAV_DIMENSION_BUFFER,
      .Buffer = {.FirstElement = 0, .NumElements = 16, .StructureByteStride = 0, .Flags = 1},
    };
    C(dev, CreateUnorderedAccessView, placed_alias, NULL, &buf_uav, cpu_at_xs(dev, view_heap, 0));

    // 5. DirectStorage: a zlib file on disk, unpacked to a guest address, then the fence.
    g_op = "dstorage_to_mem";
    uint32_t seed_words[16];
    for (uint32_t i = 0; i < 16; i++) seed_words[i] = 0xDEAD0000u | i;
    Bytef zbuf[256];
    uLongf zlen = sizeof zbuf;
    if (compress2(zbuf, &zlen, (const Bytef *)seed_words, sizeof seed_words, Z_BEST_COMPRESSION) != Z_OK)
      fail("zlib compress2 failed");

    char tmp_dir[] = "/tmp/xn_j3_ds_XXXXXX";
    if (!mkdtemp(tmp_dir)) fail("mkdtemp failed");
    char asset_path[256];
    snprintf(asset_path, sizeof asset_path, "%s/payload.bin", tmp_dir);
    FILE *fp = fopen(asset_path, "wb");
    if (!fp || fwrite(zbuf, 1, zlen, fp) != zlen) fail("write payload.bin failed");
    fclose(fp);

    XnDStorageHostOps ds_ops = {
      .ctx = mem,
      .mem_host_begin = ds_mem_begin,
      .mem_host_end = ds_mem_end,
      .signal_fence = ds_signal_fence,
      .root_dir = tmp_dir,
      .worker_threads = 2,
    };
    IDStorageFactory *ds_fac = NULL;
    check_hr(xnativeDStorageCreateFactory(&ds_ops, &IID_IDStorageFactory, (void **)&ds_fac), "xnativeDStorageCreateFactory");
    WCHAR wname[] = {'p','a','y','l','o','a','d','.','b','i','n',0};
    IDStorageFile *ds_file = NULL;
    check_hr(C(ds_fac, OpenFile, wname, &IID_IDStorageFile, (void **)&ds_file), "DStorage::OpenFile");
    DSTORAGE_QUEUE_DESC dq_desc = {.SourceType = DSTORAGE_REQUEST_SOURCE_FILE, .Capacity = DSTORAGE_MIN_QUEUE_CAPACITY, .Priority = DSTORAGE_PRIORITY_NORMAL};
    IDStorageQueue *ds_q = NULL;
    check_hr(C(ds_fac, CreateQueue, &dq_desc, &IID_IDStorageQueue, (void **)&ds_q), "DStorage::CreateQueue");

    DSTORAGE_REQUEST req; memset(&req, 0, sizeof req);
    req.Options.CompressionFormat = DSTORAGE_COMPRESSION_FORMAT_ZLIB;
    req.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
    req.Options.DestinationType = DSTORAGE_REQUEST_DESTINATION_MEMORY;
    req.Source.File.Source = ds_file;
    req.Source.File.Offset = 0;
    req.Source.File.Size = (UINT32)zlen;
    req.Destination.Memory.Buffer = (void *)(uintptr_t)work_va;
    req.Destination.Memory.Size = sizeof seed_words;
    req.UncompressedSize = sizeof seed_words;
    C(ds_q, EnqueueRequest, &req);
    C(ds_q, EnqueueSignal, ds_fence, 7);
    C(ds_q, Submit);

    for (int i = 0; i < 2000 && C(ds_fence, GetCompletedValue) < 7; i++) usleep(1000);
    if (C(ds_fence, GetCompletedValue) < 7) fail("DirectStorage fence did not reach 7");

    // Verify DirectStorage wrote the exact bytes before the GPU runs
    uint32_t pre_words[16] = {0};
    uint64_t bad = 0;
    void *mp = memHostBegin(mem, work_va, sizeof pre_words, MEM_R, &bad);
    if (!mp) fail("memHostBegin pre-read failed");
    memcpy(pre_words, mp, sizeof pre_words);
    memHostEnd(mem, work_va, sizeof pre_words);
    if (memcmp(pre_words, seed_words, sizeof seed_words) != 0)
      fail("DirectStorage payload mismatch in mem.m (got 0x%08x want 0x%08x)", pre_words[0], seed_words[0]);

    // 6. Create Root Signature + Compute PSO via console DeviceX (using real gfxFssmReflectAdapter)
    g_op = "create_fssm_pso";
    D3D12_DESCRIPTOR_RANGE rng[1] = {{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 4, 0, 0, 0xffffffff}};
    D3D12_ROOT_PARAMETER rparams[1] = {{.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, .DescriptorTable = {1, rng}}};
    D3D12_ROOT_SIGNATURE_DESC rsd = {.NumParameters = 1, .pParameters = rparams};
    void *rs_blob = NULL; size_t rs_len = 0;
    check_hr(gfxSerializeRootSignature(&rsd, &rs_blob, &rs_len), "gfxSerializeRootSignature");
    ID3D12RootSignature *rs = NULL;
    check_hr(C(dev, CreateRootSignature, 0, rs_blob, rs_len, &IID_ID3D12RootSignature, (void **)&rs), "CreateRootSignature");
    free(rs_blob);

    D3D12_COMPUTE_PIPELINE_STATE_DESC cs_desc = {
      .pRootSignature = rs,
      .CS = {.pShaderBytecode = cs_guest.bytes, .BytecodeLength = cs_guest.length},
    };
    ID3D12PipelineState *pso = NULL;
    check_hr(C(dev, CreateComputePipelineStateX, &cs_desc, 0, &IID_ID3D12PipelineState, (void **)&pso),
             "CreateComputePipelineStateX(FSSM)");

    // 7. Record via SHIFTED console CommandListX vtable and execute via ExecuteCommandListsX (slot 35) + Signal (slot 16).
    g_op = "dispatch_console_cmdlist";
    void *heaps[1] = {view_heap};
    C(list, SetDescriptorHeaps, 1, heaps);
    C(list, SetComputeRootSignature, rs);
    C(list, SetPipelineState, pso);
    C(list, SetComputeRootDescriptorTable, 0, view_heap->v->GetGPUDescriptorHandleForHeapStart(view_heap));
    C(list, Dispatch, 1, 1, 1);
    check_hr(C(list, Close), "CommandListX::Close");

    // FenceX::GetCpuAddressX gives the live cell that GPU completion updates.
    const uint64_t *live_fence_cell = C(gpu_fence, GetCpuAddressX);
    if (!live_fence_cell || __atomic_load_n(live_fence_cell, __ATOMIC_ACQUIRE) != 0)
      fail("GetCpuAddressX invalid initial live cell");

    void *lists[1] = {list};
    C(q0, ExecuteCommandListsX, 1, lists, 1ull, 0u);
    check_hr(C(q0, Signal, gpu_fence, 1), "CommandQueueX::Signal");
    execDrain(exec);
    if (__atomic_load_n(live_fence_cell, __ATOMIC_ACQUIRE) != 1)
      fail("GetCpuAddressX live cell did not advance to 1 on GPU completion!");
    if (C(gpu_fence, GetCompletedValue) != 1) fail("GPU fence did not reach 1");

    // 8. The compute shader ran and changed the buffer that DirectStorage filled.
    g_op = "verify_gpu_output";
    uint32_t post_words[16] = {0};
    mp = memHostBegin(mem, work_va, sizeof post_words, MEM_R, &bad);
    if (!mp) fail("memHostBegin post-read failed");
    memcpy(post_words, mp, sizeof post_words);
    memHostEnd(mem, work_va, sizeof post_words);

    // da72acbf805a315d.compute.bin clears dwords of UAV0.
    uint32_t want_first = neg ? 0xDEAD0000u : 0u;
    if (post_words[0] != want_first)
      fail("FSSM compute shader output mismatch: got 0x%08x want 0x%08x (pre=0x%08x)", post_words[0], want_first, pre_words[0]);

    // 9. Clean teardown
    g_op = "teardown";
    C(ds_q, Release);
    C(ds_file, Release);
    C(ds_fac, Release);
    unlink(asset_path);
    rmdir(tmp_dir);

    C(list, Release);
    C(alloc, Release);
    C(pso, Release);
    C(rs, Release);
    C(samp_heap, Release);
    C(view_heap, Release);
    C(placed_alias, Release);
    C(work_buf, Release);
    C(gpu_fence, Release);
    C(ds_fence, Release);
    C(q0, Release);
    C(dev, Release);
    if (gfxLiveObjects(inner_dev) != 0) fail("leaked COM objects: %u", gfxLiveObjects(inner_dev));
    g_dev = NULL;
    if (C(inner_dev, Release) != 0) fail("inner_dev refcount != 0");

    if (atomic_load(&g_exec_faults) || atomic_load(&g_gfx_faults) || atomic_load(&g_xs_traps))
      fail("faults/traps during run: exec=%d gfx=%d xs=%d",
           atomic_load(&g_exec_faults), atomic_load(&g_gfx_faults), atomic_load(&g_xs_traps));
    if (memZeroClean(mem) != 1) fail("memZeroClean(mem) != 1");

    execDrain(exec);
    execDestroy(exec);
    texDestroy(tex);
    memDestroy(mem);

    printf("test_j3_console_real: PASS (DirectStorage zlib -> mem.m -> gfxXsWrapDevice + gfxFssmReflectAdapter -> shifted CmdListX/QueueX -> real M5 Pro Metal 4 vqis FSSM shader: pre=0x%08x post=0x%08x, faults=0, traps=0, memZeroClean=1)\n",
           pre_words[0], post_words[0]);
    return 0;
  }
}
