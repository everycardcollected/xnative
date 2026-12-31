// The D3D12 interface end to end on a real Metal 4 GPU: libgfx.a with mem, tex, exec and the shader translator.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "gfx.h"
#include "gfx_internal.h"

#define C(o, m, ...) (o)->v->m((o), ##__VA_ARGS__)

static const char *g_op = "init";
static _Atomic int g_exec_faults = 0;
static _Atomic int g_gfx_faults = 0;
static _Atomic uint64_t g_last_ended = 0;

static void *g_dev = NULL;
static Tex *g_tex = NULL;
static Exec *g_exec = NULL;
static NSData *g_vs_lib = nil;
static NSData *g_ps_lib = nil;

static void fail(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));
static void fail(const char *fmt, ...) {
  fprintf(stderr, "[FAIL] %s: ", g_op);
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
  fflush(stderr);
  exit(1);
}

static void check_hr(HRESULT hr, const char *what) {
  if (hr != S_OK) fail("%s returned HRESULT 0x%08x", what, (unsigned)hr);
}

static void on_exec_fault(void *ctx, const char *name, const char *detail) {
  (void)ctx;
  atomic_fetch_add(&g_exec_faults, 1);
  fprintf(stderr, "[EXEC FAULT %s] %s\n", name, detail);
}

static void on_gfx_fault(void *ctx, const char *name, const char *detail) {
  (void)ctx;
  atomic_fetch_add(&g_gfx_faults, 1);
  fprintf(stderr, "[GFX FAULT %s] %s\n", name, detail);
}

static void on_ended(void *ctx, uint64_t ticket, int failed) {
  (void)ctx;
  uint64_t cur = atomic_load_explicit(&g_last_ended, memory_order_relaxed);
  while (ticket > cur &&
         !atomic_compare_exchange_weak_explicit(&g_last_ended, &cur, ticket,
                                                memory_order_release, memory_order_relaxed)) {}
  if (g_dev) gfxEnded(g_dev, ticket, failed);
}

static uint32_t on_mapped(void *ctx, uint64_t va, const uint32_t *pages, uint32_t n,
                          GpuConvertJob *jobs, uint32_t max) {
  (void)ctx;
  return g_tex ? texMapped(g_tex, va, pages, n, jobs, max) : 0;
}

static uint64_t on_tex_run(void *ctx, const GpuConvertJob *jobs, uint32_t n) {
  (void)ctx;
  execConvert(g_exec, jobs, n);
  execDrain(g_exec);
  return atomic_load_explicit(&g_last_ended, memory_order_acquire);
}

static int reflect_hook(void *ctx, const void *guest, size_t bytes,
                        const ShaderReflect *r, GfxBindMap *m) {
  (void)ctx; (void)guest; (void)bytes;
  if (r->user_words > GFX_MAX_USER) return 0;
  memset(m, 0, sizeof *m);
  m->n = r->user_words;
  if (r->stage == SHADER_STAGE_COMPUTE) {
    // Both VQis compute shaders read their UAV descriptor table base from user_words[4].
    if (m->n < 5) return 0;
    m->w[4] = (GfxBindWord){GFX_SRC_TABLE, 0, 0};
    return 1;
  }
  if (r->stage == SHADER_STAGE_VERTEX) {
    return 1; // all zero words; vertex shader uses [[vertex_id]]
  }
  if (r->stage == SHADER_STAGE_PIXEL) {
    // j3_real_ps.metal reads user[0] = view table (param 0), user[1] = sampler table (param 1).
    if (m->n < 2) return 0;
    m->w[0] = (GfxBindWord){GFX_SRC_TABLE, 0, 0};
    m->w[1] = (GfxBindWord){GFX_SRC_TABLE, 1, 0};
    return 1;
  }
  return 0;
}

static int link_hook(void *ctx, const ShaderOutput *so, void **out, size_t *bytes, char why[96]) {
  (void)ctx;
  const void *src = so->ir_bytes;
  size_t len = so->ir_len;
  if (so->reflect.stage == SHADER_STAGE_VERTEX) {
    src = g_vs_lib.bytes; len = g_vs_lib.length;
  } else if (so->reflect.stage == SHADER_STAGE_PIXEL) {
    src = g_ps_lib.bytes; len = g_ps_lib.length;
  }
  void *buf = malloc(len ? len : 1);
  if (!buf) { snprintf(why, 96, "oom"); return 0; }
  if (len) memcpy(buf, src, len);
  *out = buf;
  *bytes = len;
  return 1;
}

static NSData *load_file(const char *path) {
  NSData *d = [NSData dataWithContentsOfFile:@(path)];
  if (!d || d.length == 0) fail("failed to read %s", path);
  return d;
}

static D3D12_CPU_DESCRIPTOR_HANDLE cpu_at(ID3D12Device2 *dev, ID3D12DescriptorHeap *h, uint32_t i) {
  D3D12_CPU_DESCRIPTOR_HANDLE r; D3D12_DESCRIPTOR_HEAP_DESC d;
  C(h, GetCPUDescriptorHandleForHeapStart, &r);
  C(h, GetDesc, &d);
  r.ptr += (uint64_t)i * C(dev, GetDescriptorHandleIncrementSize, d.Type);
  return r;
}

static D3D12_GPU_DESCRIPTOR_HANDLE gpu_at(ID3D12Device2 *dev, ID3D12DescriptorHeap *h, uint32_t i) {
  D3D12_GPU_DESCRIPTOR_HANDLE r; D3D12_DESCRIPTOR_HEAP_DESC d;
  C(h, GetGPUDescriptorHandleForHeapStart, &r);
  C(h, GetDesc, &d);
  r.ptr += (uint64_t)i * C(dev, GetDescriptorHandleIncrementSize, d.Type);
  return r;
}

static void mem_read_checked(Mem *mem, uint64_t va, void *dst, size_t len) {
  uint64_t bad = 0;
  void *p = memHostBegin(mem, va, len, MEM_R, &bad);
  if (!p) fail("memHostBegin(R, 0x%llx, %zu) failed at 0x%llx",
               (unsigned long long)va, len, (unsigned long long)bad);
  memcpy(dst, p, len);
  memHostEnd(mem, va, len);
}

static void mem_write_checked(Mem *mem, uint64_t va, const void *src, size_t len) {
  uint64_t bad = 0;
  void *p = memHostBegin(mem, va, len, MEM_W, &bad);
  if (!p) fail("memHostBegin(W, 0x%llx, %zu) failed at 0x%llx",
               (unsigned long long)va, len, (unsigned long long)bad);
  memcpy(p, src, len);
  memHostEnd(mem, va, len);
}

int main(int argc, char **argv) {
  int neg = (argc > 1 && strcmp(argv[1], "--neg") == 0);
  @autoreleasepool {
    g_op = "abi_check";
    if (shaderVerifyAbiLayout() != 0) fail("shaderVerifyAbiLayout failed");

    const char *corpus = getenv("XNATIVE_CORPUS");
    if (!corpus || !*corpus) corpus = "data/corpus";
    char buf_cs_path[512], img_cs_path[512], vs_guest_path[512], ps_guest_path[512];
    snprintf(buf_cs_path, sizeof buf_cs_path, "%s/frames/vqis/shaders/da72acbf805a315d.compute.bin", corpus);
    snprintf(img_cs_path, sizeof img_cs_path, "%s/frames/vqis/shaders/d45605a5d90e5ab7.compute.bin", corpus);
    snprintf(vs_guest_path, sizeof vs_guest_path, "%s/frames/vqis/shaders/58c9487ae46facf1.vertex.bin", corpus);
    snprintf(ps_guest_path, sizeof ps_guest_path, "%s/frames/vqis/shaders/013b71326830b11b.pixel.bin", corpus);

    g_op = "load_shaders";
    NSData *buf_cs_guest = load_file(buf_cs_path);
    NSData *img_cs_guest = load_file(img_cs_path);
    NSData *vs_guest = load_file(vs_guest_path);
    NSData *ps_guest = load_file(ps_guest_path);
    g_vs_lib = load_file("build/j3_real_vs.metallib");
    g_ps_lib = load_file("build/j3_real_ps.metallib");

    g_op = "init_backends";
    id<MTLDevice> mtl_dev = MTLCreateSystemDefaultDevice();
    if (!mtl_dev || ![mtl_dev supportsFamily:MTLGPUFamilyMetal4])
      fail("Metal 4 device required");

    MemErr me;
    Mem *mem = memCreate((__bridge void *)mtl_dev, &me);
    if (!mem) fail("memCreate: %s", memText(me));

    Tex *tex = texCreate(mem);
    if (!tex) fail("texCreate failed");
    g_tex = tex;

    // sampler_rows = 4: the static samplers must not reserve 8 rows up front.
    enum { QUEUES = 2, VIEW_ROWS = 64, SAMPLER_ROWS = 4 };
    ExecConfig ecfg = {
      .flags = EXEC_CHECK_FATAL,
      .queues = QUEUES,
      .view_rows = VIEW_ROWS,
      .sampler_rows = SAMPLER_ROWS,
      .ended = on_ended,
      .fault = on_exec_fault,
      .mapped = on_mapped,
    };
    ExecErr ee;
    Exec *exec = execCreate((__bridge void *)mtl_dev, mem, &ecfg, &ee);
    if (!exec) fail("execCreate: %d", ee);
    g_exec = exec;
    texSetRun(tex, on_tex_run, exec);
    execKernels(exec, texKernelSource());

    GfxConfig gcfg = {
      .reflect = reflect_hook,
      .link = link_hook,
      .fault = on_gfx_fault,
      .queues = QUEUES,
      .view_rows = VIEW_ROWS,
      .sampler_rows = SAMPLER_ROWS,
      .timestamp_hz = 1000000000ull,
    };
    ID3D12Device2 *dev = NULL;
    check_hr(gfxCreateDevice(mem, tex, exec, &gcfg, &IID_ID3D12Device2, (void **)&dev), "gfxCreateDevice");
    g_dev = dev;

    // Queues, Fence, Allocator, Command List
    g_op = "create_queues_and_sync";
    ID3D12CommandQueue *q0 = NULL;
    D3D12_COMMAND_QUEUE_DESC qd = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
    check_hr(C(dev, CreateCommandQueue, &qd, &IID_ID3D12CommandQueue, (void **)&q0), "CreateCommandQueue");

    ID3D12Fence *fence = NULL;
    check_hr(C(dev, CreateFence, 0, 0, &IID_ID3D12Fence, (void **)&fence), "CreateFence");

    ID3D12CommandAllocator *alloc = NULL;
    check_hr(C(dev, CreateCommandAllocator, D3D12_COMMAND_LIST_TYPE_DIRECT,
               &IID_ID3D12CommandAllocator, (void **)&alloc), "CreateCommandAllocator");

    ID3D12GraphicsCommandList6 *list = NULL;
    check_hr(C(dev, CreateCommandList, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, NULL,
               &IID_ID3D12GraphicsCommandList6, (void **)&list), "CreateCommandList");

    // Buffers (committed) + Placed RGBA8 Texture + Sampled RGBA8 Texture + D32S8 Depth-Stencil
    g_op = "create_resources";
    const D3D12_HEAP_PROPERTIES HP_DEFAULT = {.Type = D3D12_HEAP_TYPE_DEFAULT};
    const D3D12_HEAP_PROPERTIES HP_UPLOAD  = {.Type = D3D12_HEAP_TYPE_UPLOAD};
    const D3D12_HEAP_PROPERTIES HP_READBACK = {.Type = D3D12_HEAP_TYPE_READBACK};

    D3D12_RESOURCE_DESC buf_uav_desc = {
      .Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = 65536, .Height = 1,
      .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = {1, 0}, .Layout = 1,
      .Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
    };
    D3D12_RESOURCE_DESC buf_plain_desc = buf_uav_desc;
    buf_plain_desc.Flags = 0;

    ID3D12Resource *work_buf = NULL, *upload_buf = NULL, *readback_buf = NULL;
    check_hr(C(dev, CreateCommittedResource, &HP_DEFAULT, 0, &buf_uav_desc, 0, NULL,
               &IID_ID3D12Resource, (void **)&work_buf), "CreateCommittedResource(work)");
    check_hr(C(dev, CreateCommittedResource, &HP_UPLOAD, 0, &buf_plain_desc, 0xAC3, NULL,
               &IID_ID3D12Resource, (void **)&upload_buf), "CreateCommittedResource(upload)");
    check_hr(C(dev, CreateCommittedResource, &HP_READBACK, 0, &buf_plain_desc,
               D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&readback_buf),
             "CreateCommittedResource(readback)");

    enum { W = 16, H = 16 };
    D3D12_RESOURCE_DESC rt_desc = {
      .Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = W, .Height = H,
      .DepthOrArraySize = 1, .MipLevels = 1, .Format = DXGI_FORMAT_R8G8B8A8_UNORM,
      .SampleDesc = {1, 0},
      .Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
    };
    D3D12_RESOURCE_ALLOCATION_INFO ai;
    C(dev, GetResourceAllocationInfo, &ai, 0, 1, &rt_desc);
    D3D12_HEAP_DESC hd = {.SizeInBytes = ai.SizeInBytes + MEM_PAGE, .Properties = HP_DEFAULT, .Alignment = MEM_PAGE};
    ID3D12Heap *placed_heap = NULL;
    check_hr(C(dev, CreateHeap, &hd, &IID_ID3D12Heap, (void **)&placed_heap), "CreateHeap");

    ID3D12Resource *rt_tex = NULL;
    check_hr(C(dev, CreatePlacedResource, placed_heap, MEM_PAGE, &rt_desc,
               D3D12_RESOURCE_STATE_RENDER_TARGET, NULL, &IID_ID3D12Resource, (void **)&rt_tex),
             "CreatePlacedResource(rt)");

    D3D12_RESOURCE_DESC src_desc = rt_desc;
    src_desc.Flags = 0;
    ID3D12Resource *src_tex = NULL;
    check_hr(C(dev, CreateCommittedResource, &HP_DEFAULT, 0, &src_desc,
               D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&src_tex),
             "CreateCommittedResource(src_tex)");

    // D32_FLOAT_S8X24_UINT (DXGI 20): combined Metal format 260, no separate stencil format, planes 1 and 2.
    D3D12_RESOURCE_DESC ds_desc = {
      .Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = W, .Height = H,
      .DepthOrArraySize = 1, .MipLevels = 1, .Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT,
      .SampleDesc = {1, 0}, .Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
    };
    ID3D12Resource *ds_tex = NULL, *ds2_tex = NULL;
    check_hr(C(dev, CreateCommittedResource, &HP_DEFAULT, 0, &ds_desc,
               D3D12_RESOURCE_STATE_DEPTH_WRITE, NULL, &IID_ID3D12Resource, (void **)&ds_tex),
             "CreateCommittedResource(ds)");
    check_hr(C(dev, CreateCommittedResource, &HP_DEFAULT, 0, &ds_desc,
               D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&ds2_tex),
             "CreateCommittedResource(ds2)");

    // Descriptor Heaps
    g_op = "create_descriptors";
    ID3D12DescriptorHeap *view_heap = NULL, *samp_heap = NULL, *rtv_heap = NULL, *dsv_heap = NULL;
    D3D12_DESCRIPTOR_HEAP_DESC dhd_v = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    D3D12_DESCRIPTOR_HEAP_DESC dhd_s = {D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    D3D12_DESCRIPTOR_HEAP_DESC dhd_r = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 4, 0, 0};
    D3D12_DESCRIPTOR_HEAP_DESC dhd_d = {D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 4, 0, 0};
    check_hr(C(dev, CreateDescriptorHeap, &dhd_v, &IID_ID3D12DescriptorHeap, (void **)&view_heap), "CreateDescriptorHeap(view)");
    check_hr(C(dev, CreateDescriptorHeap, &dhd_s, &IID_ID3D12DescriptorHeap, (void **)&samp_heap), "CreateDescriptorHeap(samp)");
    check_hr(C(dev, CreateDescriptorHeap, &dhd_r, &IID_ID3D12DescriptorHeap, (void **)&rtv_heap), "CreateDescriptorHeap(rtv)");
    check_hr(C(dev, CreateDescriptorHeap, &dhd_d, &IID_ID3D12DescriptorHeap, (void **)&dsv_heap), "CreateDescriptorHeap(dsv)");

    // Slot 0: raw buffer UAV on work_buf (64 bytes = 16 dwords)
    D3D12_UNORDERED_ACCESS_VIEW_DESC buf_uav = {
      .Format = DXGI_FORMAT_R32_TYPELESS, .ViewDimension = D3D12_UAV_DIMENSION_BUFFER,
      .Buffer = {.FirstElement = 0, .NumElements = 16, .StructureByteStride = 0, .Flags = 1},
    };
    C(dev, CreateUnorderedAccessView, work_buf, NULL, &buf_uav, cpu_at(dev, view_heap, 0));

    // Slot 1: 2D RGBA8 UAV on placed rt_tex
    GfxResource *rt = (GfxResource *)rt_tex;
    uint32_t initial_usage = execTextureUsage(rt->tex);
    C(dev, CreateUnorderedAccessView, rt_tex, NULL, NULL, cpu_at(dev, view_heap, 1));
    if (execTextureUsage(rt->tex) != (initial_usage | MTLTextureUsageShaderWrite))
      fail("same-format UAV should add only ShaderWrite");

    // Slot 2: 2D RGBA8 SRV on src_tex
    C(dev, CreateShaderResourceView, src_tex, NULL, cpu_at(dev, view_heap, 2));

    // Slot 3: a stencil view (DXGI 22, plane 1) of the D32S8 texture makes a Metal X32_Stencil8 (261) view.
    D3D12_SHADER_RESOURCE_VIEW_DESC st_srv = {
      .Format = DXGI_FORMAT_X32_TYPELESS_G8X24_UINT, .ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D,
      .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
      .Texture2D = {.MostDetailedMip = 0, .MipLevels = 1, .PlaneSlice = 1},
    };
    C(dev, CreateShaderResourceView, ds_tex, &st_srv, cpu_at(dev, view_heap, 3));

    // Slot 4: CBV on upload_buf (exercises CBV descriptor creation)
    D3D12_CONSTANT_BUFFER_VIEW_DESC cbv_desc = {.BufferLocation = C(upload_buf, GetGPUVirtualAddress), .SizeInBytes = 256};
    C(dev, CreateConstantBufferView, &cbv_desc, cpu_at(dev, view_heap, 4));

    // Sampler slot 0, written by gfxSamplerWords: w0=rk, w1=~rk, w2=0, w3=W3
    D3D12_SAMPLER_DESC smp_desc = {
      .Filter = 0, // MIN_MAG_MIP_POINT
      .AddressU = 3, .AddressV = 3, .AddressW = 3, // CLAMP
      .MaxAnisotropy = 1, .ComparisonFunc = 1, .MinLOD = 0.0f, .MaxLOD = 0.0f,
    };
    C(dev, CreateSampler, &smp_desc, cpu_at(dev, samp_heap, 0));

    // RTV & DSV
    C(dev, CreateRenderTargetView, rt_tex, NULL, cpu_at(dev, rtv_heap, 0));
    C(dev, CreateDepthStencilView, ds_tex, NULL, cpu_at(dev, dsv_heap, 0));

    // Root Signature & Pipelines
    g_op = "create_pipelines";
    D3D12_DESCRIPTOR_RANGE rng_view[2] = {
      {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 4, 0, 0, 0xffffffff},
      {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 0, 0, 0xffffffff},
    };
    D3D12_DESCRIPTOR_RANGE rng_samp[1] = {
      {D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 0, 0, 0},
    };
    D3D12_ROOT_PARAMETER rparams[2] = {
      {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, .DescriptorTable = {2, rng_view}},
      {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, .DescriptorTable = {1, rng_samp}},
    };
    D3D12_ROOT_SIGNATURE_DESC rsd = {.NumParameters = 2, .pParameters = rparams};
    void *rs_blob = NULL; size_t rs_len = 0;
    check_hr(gfxSerializeRootSignature(&rsd, &rs_blob, &rs_len), "gfxSerializeRootSignature");
    ID3D12RootSignature *rs = NULL;
    check_hr(C(dev, CreateRootSignature, 0, rs_blob, rs_len, &IID_ID3D12RootSignature, (void **)&rs), "CreateRootSignature");
    free(rs_blob);

    // Real VQis buffer UAV compute pipeline (compiled through real shaderCompile -> gpuc -> metallib)
    ID3D12PipelineState *buf_cs_pso = NULL;
    D3D12_COMPUTE_PIPELINE_STATE_DESC cs_desc = {
      .pRootSignature = rs,
      .CS = {.pShaderBytecode = buf_cs_guest.bytes, .BytecodeLength = buf_cs_guest.length},
    };
    check_hr(C(dev, CreateComputePipelineState, &cs_desc, &IID_ID3D12PipelineState, (void **)&buf_cs_pso),
             "CreateComputePipelineState(buf_cs)");

    // Real VQis image UAV compute pipeline (compiled through real shaderCompile -> gpuc -> metallib)
    ID3D12PipelineState *img_cs_pso = NULL;
    cs_desc.CS = (D3D12_SHADER_BYTECODE){.pShaderBytecode = img_cs_guest.bytes, .BytecodeLength = img_cs_guest.length};
    check_hr(C(dev, CreateComputePipelineState, &cs_desc, &IID_ID3D12PipelineState, (void **)&img_cs_pso),
             "CreateComputePipelineState(img_cs)");

    // Graphics PSO: RGBA8 RT0 + D32S8 depth-stencil (depth test LESS, depth write enabled)
    D3D12_GRAPHICS_PIPELINE_STATE_DESC gpso_desc;
    memset(&gpso_desc, 0, sizeof gpso_desc);
    gpso_desc.pRootSignature = rs;
    gpso_desc.VS = (D3D12_SHADER_BYTECODE){vs_guest.bytes, vs_guest.length};
    gpso_desc.PS = (D3D12_SHADER_BYTECODE){ps_guest.bytes, ps_guest.length};
    for (int i = 0; i < 8; i++) gpso_desc.BlendState.RenderTarget[i].RenderTargetWriteMask = 0xF;
    gpso_desc.SampleMask = 0xffffffffu;
    gpso_desc.RasterizerState = (D3D12_RASTERIZER_DESC){.FillMode = 3, .CullMode = 1, .DepthClipEnable = 1};
    gpso_desc.DepthStencilState = (D3D12_DEPTH_STENCIL_DESC){
      .DepthEnable = 1, .DepthWriteMask = 1, .DepthFunc = 2, // LESS
      .StencilEnable = 1, .StencilReadMask = 0xff, .StencilWriteMask = 0xff,
      .FrontFace = {1, 1, 1, 8}, .BackFace = {1, 1, 1, 8},
    };
    gpso_desc.PrimitiveTopologyType = 3; // TRIANGLE
    gpso_desc.NumRenderTargets = 1;
    gpso_desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    gpso_desc.DSVFormat = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    gpso_desc.SampleDesc.Count = 1;
    ID3D12PipelineState *gfx_pso = NULL;
    check_hr(C(dev, CreateGraphicsPipelineState, &gpso_desc, &IID_ID3D12PipelineState, (void **)&gfx_pso),
             "CreateGraphicsPipelineState");

    // Seed upload buffer & work buffer
    g_op = "seed_buffers";
    uint64_t up_va = C(upload_buf, GetGPUVirtualAddress);
    uint64_t rb_va = C(readback_buf, GetGPUVirtualAddress);
    uint32_t init_work[16];
    for (int i = 0; i < 16; i++) init_work[i] = 0xA5A5A5A5u;
    mem_write_checked(mem, up_va, init_work, sizeof init_work);

    // Offset 512: 16x16 texture filled with 0xDEADBEEF (row pitch 256)
    uint32_t dead_img[H * 64]; // 64 dwords = 256 bytes per row
    memset(dead_img, 0, sizeof dead_img);
    for (int y = 0; y < H; y++)
      for (int x = 0; x < W; x++)
        dead_img[y * 64 + x] = 0xDEADBEEFu;
    mem_write_checked(mem, up_va + 512, dead_img, sizeof dead_img);

    // Offset 8192: 16x16 texture filled with 0xFF2288EE (R=0xEE, G=0x88, B=0x22, A=0xFF)
    const uint32_t kSampleColor = 0xFF2288EEu;
    uint32_t src_img[H * 64];
    memset(src_img, 0, sizeof src_img);
    for (int y = 0; y < H; y++)
      for (int x = 0; x < W; x++)
        src_img[y * 64 + x] = kSampleColor;
    mem_write_checked(mem, up_va + 8192, src_img, sizeof src_img);

    // Compute (buffer and image UAV), then a buffer copy
    g_op = "record_phase1_compute";
    void *bound_heaps[2] = {view_heap, samp_heap};
    C(list, SetDescriptorHeaps, 2, bound_heaps);

    // Copy guard pattern into work_buf, then dispatch real VQis buffer compute shader
    C(list, CopyBufferRegion, work_buf, 0, upload_buf, 0, 64);
    D3D12_RESOURCE_BARRIER b_uav = {.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV, .UAV = {work_buf}};
    C(list, ResourceBarrier, 1, &b_uav);

    C(list, SetComputeRootSignature, rs);
    C(list, SetPipelineState, buf_cs_pso);
    C(list, SetComputeRootDescriptorTable, 0, gpu_at(dev, view_heap, 0));
    C(list, Dispatch, 1, 1, 1);
    C(list, ResourceBarrier, 1, &b_uav);
    C(list, CopyBufferRegion, readback_buf, 0, work_buf, 0, 64);

    // Upload 0xDEADBEEF into placed rt_tex, then dispatch real VQis image UAV compute shader to clear it to 0
    D3D12_TEXTURE_COPY_LOCATION loc_dead = {.pResource = upload_buf, .Type = 1, .PlacedFootprint = {512, {DXGI_FORMAT_R8G8B8A8_UNORM, W, H, 1, 256}}};
    D3D12_TEXTURE_COPY_LOCATION loc_rt   = {.pResource = rt_tex, .Type = 0, .SubresourceIndex = 0};
    C(list, CopyTextureRegion, &loc_rt, 0, 0, 0, &loc_dead, NULL);
    D3D12_RESOURCE_BARRIER b_rt_uav = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
      .Transition = {rt_tex, 0xffffffffu, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS}};
    C(list, ResourceBarrier, 1, &b_rt_uav);

    C(list, SetPipelineState, img_cs_pso);
    C(list, SetComputeRootDescriptorTable, 0, gpu_at(dev, view_heap, 1));
    C(list, Dispatch, W / 8, H / 8, 1);
    D3D12_RESOURCE_BARRIER b_rt_src = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
      .Transition = {rt_tex, 0xffffffffu, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE}};
    C(list, ResourceBarrier, 1, &b_rt_src);

    // Copy cleared rt_tex to readback_buf offset 4096 so we verify compute image UAV clear
    D3D12_TEXTURE_COPY_LOCATION loc_rb_cs = {.pResource = readback_buf, .Type = 1, .PlacedFootprint = {4096, {DXGI_FORMAT_R8G8B8A8_UNORM, W, H, 1, 256}}};
    C(list, CopyTextureRegion, &loc_rb_cs, 0, 0, 0, &loc_rt, NULL);

    // Render pass (ClearRTV, ClearDSV, OMSetRenderTargets, DrawInstanced), then a D32S8 clear of a rectangle and a copy
    g_op = "record_phase2_render";
    D3D12_TEXTURE_COPY_LOCATION loc_src_up = {.pResource = upload_buf, .Type = 1, .PlacedFootprint = {8192, {DXGI_FORMAT_R8G8B8A8_UNORM, W, H, 1, 256}}};
    D3D12_TEXTURE_COPY_LOCATION loc_src    = {.pResource = src_tex, .Type = 0, .SubresourceIndex = 0};
    C(list, CopyTextureRegion, &loc_src, 0, 0, 0, &loc_src_up, NULL);
    D3D12_RESOURCE_BARRIER b_pre_draw[2] = {
      {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION, .Transition = {src_tex, 0xffffffffu, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE}},
      {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION, .Transition = {rt_tex, 0xffffffffu, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET}},
    };
    C(list, ResourceBarrier, 2, b_pre_draw);

    const float clear_rgba[4] = {0.25f, 0.5f, 0.75f, 1.0f}; // -> R=0x40, G=0x80, B=0xBF, A=0xFF => 0xFFBF8040
    D3D12_CPU_DESCRIPTOR_HANDLE rtv0 = cpu_at(dev, rtv_heap, 0);
    D3D12_CPU_DESCRIPTOR_HANDLE dsv0 = cpu_at(dev, dsv_heap, 0);
    C(list, ClearRenderTargetView, rtv0, clear_rgba, 0, NULL);
    C(list, ClearDepthStencilView, dsv0, 1 | 2, 1.0f, 0x5A, 0, NULL);
    C(list, OMSetRenderTargets, 1, &rtv0, 0, &dsv0);
    C(list, RSSetViewports, 1, &(D3D12_VIEWPORT){0, 0, (float)W, (float)H, 0.0f, 1.0f});
    C(list, RSSetScissorRects, 1, &(D3D12_RECT){0, 0, W / 2, H}); // draw left half only; right half keeps clear color
    C(list, SetGraphicsRootSignature, rs);
    C(list, SetPipelineState, gfx_pso);
    C(list, SetGraphicsRootDescriptorTable, 0, gpu_at(dev, view_heap, 2)); // src_tex SRV
    C(list, SetGraphicsRootDescriptorTable, 1, gpu_at(dev, samp_heap, 0)); // sampler
    C(list, IASetPrimitiveTopology, 4); // D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST -> ExecRaster.topology = 4
    C(list, DrawInstanced, 3, 1, 0, 0);

    // D32S8 sub-rect clear (depth=0.25f plane 1, stencil=0x77 plane 2) + D32S8 plane 1 & 2 copies ds -> ds2
    D3D12_RECT ds_rect = {0, 0, 4, 4};
    C(list, ClearDepthStencilView, dsv0, 1 | 2, 0.25f, 0x77, 1, &ds_rect);
    D3D12_TEXTURE_COPY_LOCATION ds_src_d = {.pResource = ds_tex,  .Type = 0, .SubresourceIndex = 0};
    D3D12_TEXTURE_COPY_LOCATION ds_dst_d = {.pResource = ds2_tex, .Type = 0, .SubresourceIndex = 0};
    D3D12_TEXTURE_COPY_LOCATION ds_src_s = {.pResource = ds_tex,  .Type = 0, .SubresourceIndex = 1};
    D3D12_TEXTURE_COPY_LOCATION ds_dst_s = {.pResource = ds2_tex, .Type = 0, .SubresourceIndex = 1};
    C(list, CopyTextureRegion, &ds_dst_d, 0, 0, 0, &ds_src_d, NULL);
    C(list, CopyTextureRegion, &ds_dst_s, 0, 0, 0, &ds_src_s, NULL);

    // Copy rendered rt_tex to readback_buf offset 16384
    D3D12_RESOURCE_BARRIER b_post_draw = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
      .Transition = {rt_tex, 0xffffffffu, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE}};
    C(list, ResourceBarrier, 1, &b_post_draw);
    D3D12_TEXTURE_COPY_LOCATION loc_rb_rt = {.pResource = readback_buf, .Type = 1, .PlacedFootprint = {16384, {DXGI_FORMAT_R8G8B8A8_UNORM, W, H, 1, 256}}};
    C(list, CopyTextureRegion, &loc_rb_rt, 0, 0, 0, &loc_rt, NULL);

    check_hr(C(list, Close), "Close");

    // Execute, Signal, Wait, Drain
    g_op = "execute_and_drain";
    void *lists[1] = {list};
    C(q0, ExecuteCommandLists, 1, lists);
    check_hr(C(q0, Signal, fence, 1), "Signal");
    check_hr(C(fence, SetEventOnCompletion, 1, NULL), "SetEventOnCompletion(blocking)");
    execDrain(exec);

    if (C(fence, GetCompletedValue) != 1)
      fail("fence completed value %llu != 1", (unsigned long long)C(fence, GetCompletedValue));

    // Verify 0 faults & memZeroClean
    g_op = "verify_faults";
    ExecCounts ec = execCount(exec);
    if (atomic_load(&g_exec_faults) != 0 || atomic_load(&g_gfx_faults) != 0 || ec.descriptor_faults != 0)
      fail("faults detected: exec=%d gfx=%d desc=%llu",
           atomic_load(&g_exec_faults), atomic_load(&g_gfx_faults), (unsigned long long)ec.descriptor_faults);
    if (memZeroClean(mem) != 1)
      fail("memZeroClean(mem) == 0 (stray GPU store to unmapped address!)");

    // Verify Compute #1 (real VQis buffer UAV output) via memHostBegin
    g_op = "verify_buf_compute";
    uint32_t got_buf[16] = {0};
    mem_read_checked(mem, rb_va, got_buf, sizeof got_buf);
    const uint32_t want_buf[6] = {0u, 0u, 1182793728u, 0u, 1182793728u, 0u};
    for (int i = 0; i < 6; i++) {
      if (got_buf[i] != want_buf[i])
        fail("buf_cs word %d: got 0x%08x want 0x%08x", i, got_buf[i], want_buf[i]);
    }
    for (int i = 6; i < 16; i++) {
      if (got_buf[i] != 0xA5A5A5A5u)
        fail("buf_cs guard word %d clobbered: 0x%08x", i, got_buf[i]);
    }

    // Verify Compute #2 (real VQis image UAV clear) via memHostBegin
    g_op = "verify_img_compute";
    uint32_t got_cs_img[H * 64];
    mem_read_checked(mem, rb_va + 4096, got_cs_img, sizeof got_cs_img);
    for (int y = 0; y < H; y++) {
      for (int x = 0; x < W; x++) {
        uint32_t px = got_cs_img[y * 64 + x];
        if (px != 0u) fail("img_cs pixel (%d,%d): got 0x%08x want 0x00000000", x, y, px);
      }
    }

    // The render pass result, through both memHostBegin and execReadTexture
    g_op = "verify_render_output";
    const uint32_t kClearColor = neg ? 0x11223344u : 0xFFBF8040u;
    uint32_t got_rt_buf[H * 64];
    mem_read_checked(mem, rb_va + 16384, got_rt_buf, sizeof got_rt_buf);

    uint32_t got_rt_tex[W * H];
    memset(got_rt_tex, 0xCC, sizeof got_rt_tex);
    uint32_t region[6] = {0, 0, 0, W, H, 1};
    if (!execReadTexture(exec, ((GfxResource *)rt_tex)->tex, 0, 0, region, got_rt_tex, sizeof got_rt_tex))
      fail("execReadTexture(rt_tex) failed");

    for (int y = 0; y < H; y++) {
      for (int x = 0; x < W; x++) {
        uint32_t want = (x < W / 2) ? kSampleColor : kClearColor;
        uint32_t p_buf = got_rt_buf[y * 64 + x];
        uint32_t p_tex = got_rt_tex[y * W + x];
        if (p_buf != want) fail("render readback (%d,%d): got 0x%08x want 0x%08x", x, y, p_buf, want);
        if (p_tex != want) fail("execReadTexture (%d,%d): got 0x%08x want 0x%08x", x, y, p_tex, want);
      }
    }

    // A late reinterpretation must preserve both the rendered image and existing views.
    g_op = "verify_late_pfv";
    gfxLock(rt->o.dev);
    ExecHandle srgb = gfxViewOfLocked(rt, 0, MTLPixelFormatRGBA8Unorm_sRGB, 0, 1, 0, 1);
    gfxUnlock(rt->o.dev);
    if (!srgb || execTextureUsage(srgb) != (initial_usage | MTLTextureUsageShaderWrite))
      fail("sRGB view changed UAV usage");
    gfxLock(rt->o.dev);
    ExecHandle bits = gfxViewOfLocked(rt, 0, MTLPixelFormatRGBA8Uint, 0, 1, 0, 1);
    gfxUnlock(rt->o.dev);
    uint32_t required = initial_usage | MTLTextureUsageShaderWrite | MTLTextureUsagePixelFormatView;
    if (!bits || execTextureUsage(bits) != required || execTextureUsage(srgb) != required || execTextureUsage(rt->tex) != required)
      fail("late uint view did not upgrade storage and child views");
    uint32_t after[W * H];
    if (!execReadTexture(exec, srgb, 0, 0, region, after, sizeof after) || memcmp(after, got_rt_tex, sizeof after))
      fail("rendered bytes changed across PFV upgrade");

    // Verify D32S8 Depth (ClearDSV + Draw z=0.5 + Rect Clear z=0.25 + D32S8 Copy plane 1) via execReadTexture
    g_op = "verify_d32s8_depth";
    float got_depth[W * H];
    memset(got_depth, 0, sizeof got_depth);
    if (!execReadTexture(exec, ((GfxResource *)ds2_tex)->tex, 0, 0, region, got_depth, sizeof got_depth))
      fail("execReadTexture(ds2_tex) failed");
    for (int y = 0; y < H; y++) {
      for (int x = 0; x < W; x++) {
        float want_z = (x < 4 && y < 4) ? 0.25f : (x < W / 2) ? 0.5f : 1.0f;
        if (fabsf(got_depth[y * W + x] - want_z) > 1e-5f)
          fail("D32S8 depth (%d,%d): got %f want %f", x, y, got_depth[y * W + x], want_z);
      }
    }

    // Teardown: the deferred gfxVaFree and the unmap come before memDestroy
    g_op = "teardown";
    check_hr(C(alloc, Reset), "CommandAllocator::Reset");
    C(list, Release);
    C(alloc, Release);
    C(gfx_pso, Release);
    C(img_cs_pso, Release);
    C(buf_cs_pso, Release);
    C(rs, Release);
    C(dsv_heap, Release);
    C(rtv_heap, Release);
    C(samp_heap, Release);
    C(view_heap, Release);
    C(ds2_tex, Release);
    C(ds_tex, Release);
    C(src_tex, Release);
    C(rt_tex, Release);
    C(placed_heap, Release);
    C(readback_buf, Release);
    C(upload_buf, Release);
    C(work_buf, Release);
    C(fence, Release);
    C(q0, Release);
    if (gfxLiveObjects(dev) != 0)
      fail("leaked COM objects before device release: %u", gfxLiveObjects(dev));
    g_dev = NULL;
    if (C(dev, Release) != 0) fail("device refcount not 0");

    if (atomic_load(&g_exec_faults) != 0 || atomic_load(&g_gfx_faults) != 0)
      fail("faults during teardown: exec=%d gfx=%d", atomic_load(&g_exec_faults), atomic_load(&g_gfx_faults));
    if (memZeroClean(mem) != 1)
      fail("memZeroClean(mem) == 0 at teardown");

    execDrain(exec);
    g_tex = NULL;
    execDestroy(exec);
    texDestroy(tex);
    memDestroy(mem);

    // A raw RDNA2 S# (00000092 00c00000 14000000 00000000)
    if (!neg) {
      g_op = "t18_raw_sampler";
      MemErr me2 = MEM_OK;
      Mem *mem2 = memCreate((__bridge void *)mtl_dev, &me2);
      if (!mem2) fail("t18 memCreate");
      Tex *tex2 = texCreate(mem2);
      ExecConfig ec2 = {.flags = EXEC_CHECK_FATAL, .queues = 2, .view_rows = 64, .sampler_rows = 512,
                        .ended = on_ended, .fault = on_exec_fault, .mapped = on_mapped};
      ExecErr ee2 = EXEC_OK;
      Exec *exec2 = execCreate((__bridge void *)mtl_dev, mem2, &ec2, &ee2);
      if (!exec2) fail("t18 execCreate");
      g_tex = tex2; g_exec = exec2;
      texSetRun(tex2, on_tex_run, exec2);
      execKernels(exec2, texKernelSource());
      GfxConfig gc2 = {.reflect = reflect_hook, .link = link_hook, .fault = on_gfx_fault,
                       .queues = 2, .view_rows = 64, .sampler_rows = 512, .timestamp_hz = 1000000000ull};
      ID3D12Device2 *d2 = NULL;
      check_hr(gfxCreateDevice(mem2, tex2, exec2, &gc2, &IID_ID3D12Device2, (void **)&d2), "t18 dev");
      g_dev = d2;
      ID3D12CommandQueue *q2 = NULL;
      ID3D12CommandAllocator *a2 = NULL;
      ID3D12GraphicsCommandList6 *l2 = NULL;
      ID3D12Fence *f2 = NULL;
      check_hr(C(d2, CreateCommandQueue, &qd, &IID_ID3D12CommandQueue, (void **)&q2), "t18 q");
      check_hr(C(d2, CreateFence, 0, 0, &IID_ID3D12Fence, (void **)&f2), "t18 fence");
      check_hr(C(d2, CreateCommandAllocator, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void **)&a2), "t18 alloc");
      check_hr(C(d2, CreateCommandList, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, a2, NULL, &IID_ID3D12GraphicsCommandList6, (void **)&l2), "t18 list");
      ID3D12Resource *up2 = NULL, *src2 = NULL, *rt2 = NULL;
      check_hr(C(d2, CreateCommittedResource, &HP_UPLOAD, 0, &buf_plain_desc, 0xAC3, NULL, &IID_ID3D12Resource, (void **)&up2), "t18 up");
      check_hr(C(d2, CreateCommittedResource, &HP_DEFAULT, 0, &src_desc, D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&src2), "t18 src");
      check_hr(C(d2, CreateCommittedResource, &HP_DEFAULT, 0, &rt_desc, D3D12_RESOURCE_STATE_RENDER_TARGET, NULL, &IID_ID3D12Resource, (void **)&rt2), "t18 rt");
      ID3D12DescriptorHeap *vh2 = NULL, *sh2 = NULL, *rh2 = NULL;
      check_hr(C(d2, CreateDescriptorHeap, &dhd_v, &IID_ID3D12DescriptorHeap, (void **)&vh2), "t18 vh");
      check_hr(C(d2, CreateDescriptorHeap, &dhd_s, &IID_ID3D12DescriptorHeap, (void **)&sh2), "t18 sh");
      check_hr(C(d2, CreateDescriptorHeap, &dhd_r, &IID_ID3D12DescriptorHeap, (void **)&rh2), "t18 rh");
      C(d2, CreateShaderResourceView, src2, NULL, cpu_at(d2, vh2, 0));
      C(d2, CreateRenderTargetView, rt2, NULL, cpu_at(d2, rh2, 0));
      // Written straight into sampler heap slot 0.
      const uint32_t raw_s[4] = {0x00000092u, 0x00c00000u, 0x14000000u, 0x00000000u};
      mem_write_checked(mem2, cpu_at(d2, sh2, 0).ptr, raw_s, sizeof raw_s);
      void *rsb2 = NULL; size_t rsl2 = 0;
      check_hr(gfxSerializeRootSignature(&rsd, &rsb2, &rsl2), "t18 ser rs");
      ID3D12RootSignature *rs2 = NULL;
      check_hr(C(d2, CreateRootSignature, 0, rsb2, rsl2, &IID_ID3D12RootSignature, (void **)&rs2), "t18 rs");
      free(rsb2);
      // A fragment shader with the real gpucImages (images.metal), so that the path g_sampler() -> g_raw_sampler() -> initRawSamplers() in
      // exec_metal.m is used.
      extern const char gpucImages[];
      NSString *t18_src = [NSString stringWithFormat:
        @"#include <metal_stdlib>\nusing namespace metal;\n"
         "#define XN_FAULT_TRAP 1\n"
         "#define G_UNIF(x) (x)\n"
         "struct gpuEnv { ulong user, window, views, samplers; uint nviews, nsamplers; ulong fault; uint addr_hi[2]; ulong reserved; uint dispatch[3], tag; uint group_base[3], pad1; };\n"
         "%s\n"
         "struct VsOut { float4 pos [[position]]; float2 uv; };\n"
         "static inline ulong tva(ulong va, constant gpuEnv &env) { va &= 0xfffffffffful; return va + ((constant ulong *)env.window)[va >> 30]; }\n"
         "fragment float4 main0(VsOut in [[stage_in]], constant gpuEnv &env [[buffer(0)]]) {\n"
         "  const device uint *u = (const device uint *)env.user;\n"
         "  const device uint *iw = (const device uint *)tva((ulong(env.addr_hi[0]) << 32) | ulong(u[0]), env);\n"
         "  const device uint *sw = (const device uint *)tva((ulong(env.addr_hi[1]) << 32) | ulong(u[1]), env);\n"
         "  uint vr = g_view(uint4(iw[0], iw[1], iw[2], iw[3]), uint4(iw[4], iw[5], iw[6], iw[7]), env, true);\n"
         "  uint sr = g_sampler(uint4(sw[0], sw[1], sw[2], sw[3]), env, true);\n"
         "  if (!vr || !sr) return float4(1.0f, 0.0f, 1.0f, 1.0f);\n"
         "  return READS(texture2d<float>, vr).sample(SAMPLER(sr), clamp(in.uv, 0.0f, 1.0f), level(0.0f));\n"
         "}\n", gpucImages];
      extern int metalCompile(const char *text, size_t n, int fast_math, int preserve_inv, uint8_t **lib, size_t *bytes, char why[160]);
      uint8_t *t18_ps_lib = NULL; size_t t18_ps_len = 0; char t18_why[160] = "";
      if (!metalCompile(t18_src.UTF8String, strlen(t18_src.UTF8String), 0, 0, &t18_ps_lib, &t18_ps_len, t18_why))
        fail("t18 metalCompile: %s", t18_why);
      NSData *saved_ps = g_ps_lib;
      g_ps_lib = [NSData dataWithBytesNoCopy:t18_ps_lib length:t18_ps_len freeWhenDone:YES];
      D3D12_GRAPHICS_PIPELINE_STATE_DESC gd2 = gpso_desc;
      gd2.pRootSignature = rs2; gd2.DSVFormat = 0; gd2.DepthStencilState.DepthEnable = 0; gd2.DepthStencilState.StencilEnable = 0;
      ID3D12PipelineState *pso2 = NULL;
      check_hr(C(d2, CreateGraphicsPipelineState, &gd2, &IID_ID3D12PipelineState, (void **)&pso2), "t18 pso");
      g_ps_lib = saved_ps;
      mem_write_checked(mem2, C(up2, GetGPUVirtualAddress), src_img, sizeof src_img);
      void *hs2[2] = {vh2, sh2};
      C(l2, SetDescriptorHeaps, 2, hs2);
      D3D12_TEXTURE_COPY_LOCATION ls_up = {.pResource = up2, .Type = 1, .PlacedFootprint = {0, {DXGI_FORMAT_R8G8B8A8_UNORM, W, H, 1, 256}}};
      D3D12_TEXTURE_COPY_LOCATION ls_dst = {.pResource = src2, .Type = 0, .SubresourceIndex = 0};
      C(l2, CopyTextureRegion, &ls_dst, 0, 0, 0, &ls_up, NULL);
      D3D12_RESOURCE_BARRIER b2 = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION, .Transition = {src2, 0xffffffffu, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE}};
      C(l2, ResourceBarrier, 1, &b2);
      D3D12_CPU_DESCRIPTOR_HANDLE rtv2 = cpu_at(d2, rh2, 0);
      const float zclr[4] = {0, 0, 0, 0};
      C(l2, ClearRenderTargetView, rtv2, zclr, 0, NULL);
      C(l2, OMSetRenderTargets, 1, &rtv2, 0, NULL);
      C(l2, RSSetViewports, 1, &(D3D12_VIEWPORT){0, 0, (float)W, (float)H, 0, 1});
      C(l2, RSSetScissorRects, 1, &(D3D12_RECT){0, 0, W, H});
      C(l2, SetGraphicsRootSignature, rs2);
      C(l2, SetPipelineState, pso2);
      C(l2, SetGraphicsRootDescriptorTable, 0, gpu_at(d2, vh2, 0));
      C(l2, SetGraphicsRootDescriptorTable, 1, gpu_at(d2, sh2, 0));
      C(l2, IASetPrimitiveTopology, 4);
      C(l2, DrawInstanced, 3, 1, 0, 0);
      check_hr(C(l2, Close), "t18 close");
      void *ls2[1] = {l2};
      C(q2, ExecuteCommandLists, 1, ls2);
      check_hr(C(q2, Signal, f2, 1), "t18 signal");
      execDrain(exec2);
      uint32_t t18_px[W * H]; memset(t18_px, 0, sizeof t18_px);
      if (!execReadTexture(exec2, ((GfxResource *)rt2)->tex, 0, 0, region, t18_px, sizeof t18_px))
        fail("t18 execReadTexture failed");
      for (int i = 0; i < W * H; i++)
        if (t18_px[i] != kSampleColor) fail("t18 raw S# pixel %d: got 0x%08x want 0x%08x", i, t18_px[i], kSampleColor);
      C(l2, Release); C(a2, Release); C(pso2, Release); C(rs2, Release);
      C(rh2, Release); C(sh2, Release); C(vh2, Release);
      C(rt2, Release); C(src2, Release); C(up2, Release); C(f2, Release); C(q2, Release);
      g_dev = NULL;
      if (C(d2, Release) != 0) fail("t18 dev refcount");
      if (atomic_load(&g_exec_faults) != 0 || atomic_load(&g_gfx_faults) != 0)
        fail("t18 faults: exec=%d gfx=%d", atomic_load(&g_exec_faults), atomic_load(&g_gfx_faults));
      execDrain(exec2); g_tex = NULL; execDestroy(exec2); texDestroy(tex2); memDestroy(mem2);
    }

    printf("test_j3_real: PASS (M5 Pro Metal 4: VQis buf+img compute, ClearRTV+ClearDSV+DrawInstanced A1/A2+T18 raw S# sample, D32S8 rect-clear+copy planes 1/2, tickets=%llu, faults=0, memZeroClean=1)\n",
           (unsigned long long)ec.tickets);
    return 0;
  }
}
