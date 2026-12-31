// Test the console vtables, inline switches and shader reflection adapter.
#define _POSIX_C_SOURCE 200809L

#include "gfx_d3d12_xs.h"
#include "gfx_front.h"
#include "gfx_fssm_adapter.h"
#include "gfx_mock.h"
#include "gfx_internal.h"   // Utility / idle prewarm queues (test hooks)
#include "xn_prof.h"
#include "xn_tm_game.h"

#include <dirent.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "xn_alarm.h"
static uint64_t alarmed(XnAlarm a, const char *kind) {
  XnAlarmState s;
  xnAlarmGet(a, &s);
  for (uint32_t i = 0; i < s.nkinds; i++) if (!strncmp(s.kinds[i].kind, kind, strlen(kind))) return s.kinds[i].bad;
  return 0;
}

// Which alarms have counted a fault since the last call: one bit each. Known kinds do not count.
static uint32_t alarms_moved(void) {
  static uint64_t was[XN_ALARM_N];
  uint32_t moved = 0;
  for (int i = 0; i < XN_ALARM_N; i++) {
    XnAlarmState s;
    xnAlarmGet((XnAlarm)i, &s);
    if (s.bad != was[i]) moved |= 1u << i;
    was[i] = s.bad;
  }
  return moved;
}
static const char *tmp_dir(void) { const char *t = getenv("TMPDIR"); return t && *t ? t : "/tmp"; }
static const char *kShaderDir = "data/corpus/frames/vqis/shaders";

static unsigned g_checks = 0;
static unsigned g_fails  = 0;

#define CHECK(cond, ...) do { \
  g_checks++; \
  if (!(cond)) { \
    g_fails++; \
    fprintf(stderr, "FAIL [%s:%d]: ", __FILE__, __LINE__); \
    fprintf(stderr, __VA_ARGS__); \
    fprintf(stderr, "\n"); \
  } \
} while (0)

// Helpers for mock device & shader blobs

static uint8_t *read_file_all(const char *path, size_t *out_len) {
  FILE *f = fopen(path, "rb");
  if (!f) return NULL;
  if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
  long sz = ftell(f);
  if (sz < 0) { fclose(f); return NULL; }
  if (fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
  uint8_t *buf = (uint8_t *)malloc((size_t)sz + 1u);
  if (!buf) { fclose(f); return NULL; }
  size_t rd = fread(buf, 1, (size_t)sz, f);
  fclose(f);
  if (rd != (size_t)sz) { free(buf); return NULL; }
  buf[sz] = 0;
  *out_len = (size_t)sz;
  return buf;
}

typedef struct {
  Mem  *mem;
  Tex  *tex;
  Exec *exec;
  ID3D12Device2 *inner_dev;
  GfxXsDevice   *xs_dev;
  unsigned       faults;
  char           last_fault[128];
} TestEnv;

static void on_gfx_fault(void *ctx, const char *name, const char *detail) {
  TestEnv *e = (TestEnv *)ctx;
  e->faults++;
  snprintf(e->last_fault, sizeof e->last_fault, "%s: %s", name ? name : "", detail ? detail : "");
}

static void on_gfx_log(void *ctx, const char *line) {
  (void)ctx;
  (void)line; // silence expected refusal logs during tests
}

static int env_init(TestEnv *e) {
  memset(e, 0, sizeof *e);
  mockReset();
  MemErr me = MEM_OK;
  e->mem = memCreate(NULL, &me);
  if (!e->mem || me != MEM_OK) return 0;
  e->tex = texCreate(e->mem);
  if (!e->tex) return 0;
  ExecConfig ec;
  memset(&ec, 0, sizeof ec);
  ec.queues       = 4;
  ec.view_rows    = 64;
  ec.sampler_rows = 32;
  ec.clock_hz     = 100000000ull;
  ExecErr ee = EXEC_OK;
  e->exec = execCreate(NULL, e->mem, &ec, &ee);
  if (!e->exec || ee != EXEC_OK) return 0;

  GfxConfig gc;
  memset(&gc, 0, sizeof gc);
  gc.fault        = on_gfx_fault;
  gc.log          = on_gfx_log;
  gc.ctx          = e;
  gc.queues       = 4;
  gc.view_rows    = 64;
  gc.sampler_rows = 32;
  gc.timestamp_hz = 100000000ull;

  void *dev = NULL;
  if (gfxCreateDevice(e->mem, e->tex, e->exec, &gc, &IID_ID3D12Device2, &dev) != S_OK) return 0;
  e->inner_dev = (ID3D12Device2 *)dev;
  if (gfxXsWrapDevice(e->inner_dev, &e->xs_dev) != S_OK) return 0;
  return 1;
}

static void env_destroy(TestEnv *e) {
  if (e->xs_dev) {
    e->xs_dev->v->Release(e->xs_dev);
    e->xs_dev = NULL;
  }
  if (e->inner_dev) {
    CHECK(gfxLiveObjects(e->inner_dev) == 0, "leaked live COM objects: %u", gfxLiveObjects(e->inner_dev));
    e->inner_dev->v->Release(e->inner_dev);
    e->inner_dev = NULL;
  }
  if (e->exec) { execDrain(e->exec); execDestroy(e->exec); e->exec = NULL; }
  if (e->tex)  { texDestroy(e->tex); e->tex = NULL; }
  if (e->mem)  { memDestroy(e->mem); e->mem = NULL; }
  CHECK(mockErrors() == 0, "mock backend errors: %u (%s)", mockErrors(), mockErrorText());
}

static void make_mock_shader(MockShader *s, uint32_t stage, uint32_t user_words, uint32_t gx, uint32_t gy, uint32_t gz) {
  memset(s, 0, sizeof *s);
  s->magic      = MOCK_SHADER_MAGIC;
  s->stage      = stage;
  s->user_words = user_words;
  s->group[0]   = gx;
  s->group[1]   = gy;
  s->group[2]   = gz;
}

static ID3D12RootSignature *make_test_rs(GfxXsDevice *dev) {
  D3D12_DESCRIPTOR_RANGE srv_range = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 0, 0, 0 };
  D3D12_ROOT_PARAMETER params[4];
  memset(params, 0, sizeof params);
  // param 0: descriptor table (CBV/SRV/UAV)
  params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  params[0].DescriptorTable.NumDescriptorRanges = 1;
  params[0].DescriptorTable.pDescriptorRanges   = &srv_range;
  // param 1: 4 x 32-bit root constants
  params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  params[1].Constants.ShaderRegister = 0;
  params[1].Constants.Num32BitValues = 4;
  // param 2: root SRV
  params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
  params[2].Descriptor.ShaderRegister = 1;
  // param 3: root UAV
  params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  params[3].Descriptor.ShaderRegister = 0;

  D3D12_ROOT_SIGNATURE_DESC rsd = { 4, params, 0, NULL, 0 };
  void *blob = NULL;
  size_t blen = 0;
  if (gfxSerializeRootSignature(&rsd, &blob, &blen) != S_OK) return NULL;
  void *rs = NULL;
  HRESULT hr = dev->v->CreateRootSignature(dev, 0, blob, blen, &IID_ID3D12RootSignature, &rs);
  free(blob);
  return hr == S_OK ? (ID3D12RootSignature *)rs : NULL;
}

static void test_device_switch_and_methods(TestEnv *e) {
  GfxXsDevice *dev = e->xs_dev;
  uint8_t dev_kill = *((const uint8_t *)dev + 0x18);
  CHECK(dev_kill == 1u, "expected byte [dev + 0x18] == 1, got %u", dev_kill);

  // Test ID3D12Object::SetName at slot 6 (+0x30) and QueryInterface at slot 0
  const WCHAR wname[] = { 'X', 'S', 'D', 'e', 'v', 0 };
  CHECK(dev->v->SetName(dev, wname) == S_OK, "Device::SetName failed");
  void *qi_dev = NULL;
  CHECK(dev->v->QueryInterface(dev, &IID_ID3D12Device2, &qi_dev) == S_OK && qi_dev == dev, "Device::QI failed");
  dev->v->Release(qi_dev);
}

static void test_console_vtable_dispatch(TestEnv *e) {
  GfxXsDevice *dev = e->xs_dev;

  // CreateCommandQueueX (slot 48 / +0x180)
  D3D12XBOX_COMMAND_QUEUE_DESC qxd = { D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0, 0, 0 };
  GfxXsQueue *q = NULL;
  CHECK(dev->v->CreateCommandQueueX(dev, &qxd, &IID_ID3D12CommandQueue, (void **)&q) == S_OK && q != NULL,
        "CreateCommandQueueX @ slot 48 failed");

  // Verify Queue::GetTimestampFrequency @ slot 18 (+0x090, shifted +2)
  UINT64 freq = 0;
  CHECK(q->v->GetTimestampFrequency(q, &freq) == S_OK && freq == 100000000ull,
        "Queue::GetTimestampFrequency @ slot 18 failed (got %llu)", (unsigned long long)freq);

  // Verify Queue::SuspendX @ 23 & ResumeX @ 24 & PresentX @ 32
  CHECK(q->v->SuspendX(q, 0) == S_OK && dev->suspended == 1u, "Queue::SuspendX @ slot 23 failed");
  CHECK(q->v->ResumeX(q) == S_OK && dev->suspended == 0u, "Queue::ResumeX @ slot 24 failed");
  uint64_t present_tok = 0xCAFE1234ull;
  CHECK(q->v->PresentX(q, 1, NULL, &present_tok) == S_OK && dev->last_present_token == present_tok,
        "Queue::PresentX @ slot 32 failed");

  // CreateFence @ 36 & Fence::GetCpuAddressX @ 12 (+0x60) & Queue::Signal @ 16 (+0x80)
  GfxXsFence *fence = NULL;
  CHECK(dev->v->CreateFence(dev, 7, 0, &IID_ID3D12Fence, (void **)&fence) == S_OK && fence != NULL,
        "CreateFence @ slot 36 failed");
  CHECK(fence->v->GetCompletedValue(fence) == 7ull, "Fence::GetCompletedValue @ slot 8 failed");
  uint64_t *fence_cpu = fence->v->GetCpuAddressX(fence);
  CHECK(fence_cpu != NULL && *fence_cpu == 7ull, "Fence::GetCpuAddressX @ slot 12 initial value mismatch");
  CHECK(q->v->Signal(q, fence, 42ull) == S_OK, "Queue::Signal @ slot 16 failed");
  CHECK(fence->v->GetCompletedValue(fence) == 42ull && *fence_cpu == 42ull,
        "Fence value after Queue::Signal @ slot 16 mismatch (%llu)", (unsigned long long)*fence_cpu);

  // CreateCommandAllocator @ 9 & Allocator::SetCallbackX @ 9 (+0x48)
  GfxXsAllocator *alloc = NULL;
  CHECK(dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void **)&alloc) == S_OK,
        "CreateCommandAllocator @ slot 9 failed");
  CHECK(alloc->v->SetCallbackX(alloc, (void *)0x1234, (void *)0x5678) == S_OK && alloc->callback == (void *)0x1234,
        "CommandAllocator::SetCallbackX @ slot 9 failed");

  // CreateDescriptorHeap @ 14 & IncrementSize @ 15 & direct RAX handle returns
  D3D12_DESCRIPTOR_HEAP_DESC dhd_view = { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
  D3D12_DESCRIPTOR_HEAP_DESC dhd_cpu  = { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16, 0, 0 };
  D3D12_DESCRIPTOR_HEAP_DESC dhd_rtv  = { D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 4, 0, 0 };
  D3D12_DESCRIPTOR_HEAP_DESC dhd_dsv  = { D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 4, 0, 0 };
  GfxXsDescHeap *h_view = NULL, *h_cpu = NULL, *h_rtv = NULL, *h_dsv = NULL;
  CHECK(dev->v->CreateDescriptorHeap(dev, &dhd_view, &IID_ID3D12DescriptorHeap, (void **)&h_view) == S_OK, "CreateDescriptorHeap view");
  CHECK(dev->v->CreateDescriptorHeap(dev, &dhd_cpu,  &IID_ID3D12DescriptorHeap, (void **)&h_cpu) == S_OK, "CreateDescriptorHeap cpu");
  CHECK(dev->v->CreateDescriptorHeap(dev, &dhd_rtv,  &IID_ID3D12DescriptorHeap, (void **)&h_rtv) == S_OK, "CreateDescriptorHeap rtv");
  CHECK(dev->v->CreateDescriptorHeap(dev, &dhd_dsv,  &IID_ID3D12DescriptorHeap, (void **)&h_dsv) == S_OK, "CreateDescriptorHeap dsv");
  UINT inc_view = dev->v->GetDescriptorHandleIncrementSize(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  CHECK(inc_view == 32u, "GetDescriptorHandleIncrementSize @ slot 15 expected 32, got %u", inc_view);

  D3D12_CPU_DESCRIPTOR_HANDLE view_cpu0 = h_view->v->GetCPUDescriptorHandleForHeapStart(h_view);
  D3D12_GPU_DESCRIPTOR_HANDLE view_gpu0 = h_view->v->GetGPUDescriptorHandleForHeapStart(h_view);
  D3D12_CPU_DESCRIPTOR_HANDLE cpu_h0    = h_cpu->v->GetCPUDescriptorHandleForHeapStart(h_cpu);
  D3D12_CPU_DESCRIPTOR_HANDLE rtv_h0    = h_rtv->v->GetCPUDescriptorHandleForHeapStart(h_rtv);
  D3D12_CPU_DESCRIPTOR_HANDLE dsv_h0    = h_dsv->v->GetCPUDescriptorHandleForHeapStart(h_dsv);
  CHECK(view_cpu0.ptr != 0 && view_gpu0.ptr == view_cpu0.ptr, "DescHeap direct-RAX CPU/GPU handle mismatch");

  // CreateCommittedResource @ 27 + CreatePlacedResourceX @ 133 + Resource::Map/Unmap @ 8/9
  D3D12_HEAP_PROPERTIES hp_up  = { D3D12_HEAP_TYPE_UPLOAD, 0, 0, 1, 1 };
  D3D12_HEAP_PROPERTIES hp_def = { D3D12_HEAP_TYPE_DEFAULT, 0, 0, 1, 1 };
  D3D12_RESOURCE_DESC buf_desc = { D3D12_RESOURCE_DIMENSION_BUFFER, 0, 4096, 1, 1, 1, 0, {1, 0}, 1, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS };
  D3D12_RESOURCE_DESC up_desc  = { D3D12_RESOURCE_DIMENSION_BUFFER, 0, 4096, 1, 1, 1, 0, {1, 0}, 1, 0 };
  D3D12_RESOURCE_DESC rtv_desc = { D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 64, 64, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, 0, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET };
  D3D12_RESOURCE_DESC dsv_desc = { D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 64, 64, 1, 1, DXGI_FORMAT_D32_FLOAT, {1, 0}, 0, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL };

  GfxXsResource *res_up = NULL, *res_dst = NULL, *res_rtv = NULL, *res_dsv = NULL, *res_placedx = NULL;
  CHECK(dev->v->CreateCommittedResource(dev, &hp_up,  0, &up_desc,  0xAC3, NULL, &IID_ID3D12Resource, (void **)&res_up) == S_OK, "CreateCommittedResource upload");
  CHECK(dev->v->CreateCommittedResource(dev, &hp_def, 0, &buf_desc, D3D12_RESOURCE_STATE_COMMON, NULL, &IID_ID3D12Resource, (void **)&res_dst) == S_OK, "CreateCommittedResource dst");
  CHECK(dev->v->CreateCommittedResource(dev, &hp_def, 0, &rtv_desc, D3D12_RESOURCE_STATE_RENDER_TARGET, NULL, &IID_ID3D12Resource, (void **)&res_rtv) == S_OK, "CreateCommittedResource rtv");
  CHECK(dev->v->CreateCommittedResource(dev, &hp_def, 0, &dsv_desc, D3D12_RESOURCE_STATE_DEPTH_WRITE, NULL, &IID_ID3D12Resource, (void **)&res_dsv) == S_OK, "CreateCommittedResource dsv");
  // Planted: a layout nobody defined and a flag we do not know are reported; the four ordinary ones above are not.
  const char *const kLay = "texture: unknown layout", *const kFlag = "texture: flag 40000000 dropped";
  CHECK(!alarmed(XN_ALARM_REPLACED_AT_CREATION, kLay) && !alarmed(XN_ALARM_REPLACED_AT_CREATION, kFlag), "ordinary resources raise no alarm");
  D3D12_RESOURCE_DESC odd_desc = rtv_desc;
  odd_desc.Layout = 0x300u; odd_desc.Flags |= 0x40000000u;
  GfxXsResource *res_odd = NULL;
  CHECK(dev->v->CreateCommittedResource(dev, &hp_def, 0, &odd_desc, D3D12_RESOURCE_STATE_RENDER_TARGET, NULL, &IID_ID3D12Resource, (void **)&res_odd) == S_OK, "odd layout");
  CHECK(alarmed(XN_ALARM_REPLACED_AT_CREATION, kLay) == 1 && alarmed(XN_ALARM_REPLACED_AT_CREATION, kFlag) == 1, "an unknown layout and an unknown flag are reported once");
  if (res_odd) res_odd->v->Release(res_odd);
  (void)alarms_moved();
  D3D12_RESOURCE_DESC flag_desc = buf_desc;
  flag_desc.Flags |= 0x20000u;
  GfxXsResource *res_flag = NULL;
  CHECK(dev->v->CreateCommittedResource(dev, &hp_def, 0, &flag_desc, D3D12_RESOURCE_STATE_COMMON, NULL, &IID_ID3D12Resource, (void **)&res_flag) == S_OK, "buffer with bit 20000");
  CHECK(alarmed(XN_ALARM_REPLACED_AT_CREATION, "buffer: flag 00020000 dropped") == 1 && !alarms_moved(), "bit 20000 on a buffer is counted as known");
  if (res_flag) res_flag->v->Release(res_flag);
  res_flag = NULL; flag_desc.Flags |= 0x03000000u;
  CHECK(dev->v->CreateCommittedResource(dev, &hp_def, 0, &flag_desc, D3D12_RESOURCE_STATE_COMMON, NULL, &IID_ID3D12Resource, (void **)&res_flag) == S_OK, "buffer with three bits");
  CHECK(alarmed(XN_ALARM_REPLACED_AT_CREATION, "buffer: flag 01000000 dropped") == 1 && alarmed(XN_ALARM_REPLACED_AT_CREATION, "buffer: flag 02000000 dropped") == 1 &&
        alarmed(XN_ALARM_REPLACED_AT_CREATION, "buffer: flag 00020000 dropped") == 2 && alarms_moved() == 1u << XN_ALARM_REPLACED_AT_CREATION, "each dropped bit is counted by itself");
  if (res_flag) res_flag->v->Release(res_flag);
  res_flag = NULL;
  xnAlarmPlantForTest("create", 0);
  CHECK(dev->v->CreateCommittedResource(dev, &hp_def, 0, &buf_desc, D3D12_RESOURCE_STATE_COMMON, NULL, &IID_ID3D12Resource, (void **)&res_flag) == S_OK, "planted");
  xnAlarmPlantForTest(NULL, 0);
  CHECK(alarms_moved() == 1u << XN_ALARM_REPLACED_AT_CREATION, "plant create: its own alarm and no other");
  if (res_flag) res_flag->v->Release(res_flag);
  CHECK(dev->v->CreatePlacedResourceX(dev, 0x0000001080000000ull, &buf_desc, D3D12_RESOURCE_STATE_COMMON, NULL, &IID_ID3D12Resource, (void **)&res_placedx) == S_OK &&
        res_placedx != NULL && res_placedx->placed_va == 0x0000001080000000ull,
        "CreatePlacedResourceX @ slot 133 failed");

  void *mapped = NULL;
  CHECK(res_up->v->Map(res_up, 0, NULL, &mapped) == S_OK && mapped != NULL, "Resource::Map @ slot 8 failed");
  uint32_t indirect_args[4] = { 1, 1, 1, 0 }; // Dispatch(1, 1, 1)
  memcpy(mapped, indirect_args, sizeof indirect_args);
  res_up->v->Unmap(res_up, 0, NULL);

  // Views @ slots 17..21 & CopyDescriptorsSimple @ slot 24
  UINT64 dst_va = res_dst->v->GetGPUVirtualAddress(res_dst);
  UINT64 up_va  = res_up->v->GetGPUVirtualAddress(res_up);
  CHECK(dst_va != 0 && up_va != 0, "Resource GPU VA zero");

  D3D12_CONSTANT_BUFFER_VIEW_DESC cbvd = { dst_va, 256 };
  dev->v->CreateConstantBufferView(dev, &cbvd, cpu_h0);
  D3D12_SHADER_RESOURCE_VIEW_DESC srvd = { DXGI_FORMAT_R32_TYPELESS, D3D12_SRV_DIMENSION_BUFFER, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
                                           .Buffer = { 0, 16, 0, D3D12_BUFFER_SRV_FLAG_RAW } };
  dev->v->CreateShaderResourceView(dev, res_dst, &srvd, (D3D12_CPU_DESCRIPTOR_HANDLE){ cpu_h0.ptr + inc_view });
  D3D12_UNORDERED_ACCESS_VIEW_DESC uavd = { DXGI_FORMAT_R32_TYPELESS, D3D12_UAV_DIMENSION_BUFFER,
                                            .Buffer = { 0, 16, 0, 0, D3D12_BUFFER_UAV_FLAG_RAW } };
  dev->v->CreateUnorderedAccessView(dev, res_dst, NULL, &uavd, (D3D12_CPU_DESCRIPTOR_HANDLE){ cpu_h0.ptr + 2u * inc_view });
  dev->v->CreateRenderTargetView(dev, res_rtv, NULL, rtv_h0);
  dev->v->CreateDepthStencilView(dev, res_dsv, NULL, dsv_h0);
  dev->v->CopyDescriptorsSimple(dev, 3, view_cpu0, cpu_h0, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

  // CreateRootSignature @ 16 + Pipelines (slots 55, 57, 62, 67, 86, 101) + CommandSignature @ 41
  ID3D12RootSignature *rs = make_test_rs(dev);
  CHECK(rs != NULL, "CreateRootSignature @ slot 16 failed");

  MockShader cs_blob, vs_blob, ps_blob, ms_blob;
  make_mock_shader(&cs_blob, SHADER_STAGE_COMPUTE, 4, 8, 8, 1);
  make_mock_shader(&vs_blob, SHADER_STAGE_VERTEX,  4, 0, 0, 0);
  make_mock_shader(&ps_blob, SHADER_STAGE_PIXEL,   4, 0, 0, 0);
  make_mock_shader(&ms_blob, SHADER_STAGE_MESH,    4, 32, 1, 1);

  D3D12_COMPUTE_PIPELINE_STATE_DESC csd = { rs, { &cs_blob, sizeof cs_blob }, 0, { NULL, 0 }, 0 };
  ID3D12PipelineState *pso_cs = NULL;
  uint64_t sc_before[2] = {0}, sc_after[2] = {0};
  gfxStageCacheCounters(sc_before);
  CHECK(dev->v->CreateComputePipelineStateX(dev, &csd, 0, &IID_ID3D12PipelineState, (void **)&pso_cs) == S_OK && pso_cs != NULL,
        "CreateComputePipelineStateX @ slot 62 failed");
  gfxStageCacheCounters(sc_after);
  CHECK((sc_after[0] + sc_after[1]) > (sc_before[0] + sc_before[1]),
        "G0.5-1: CreateComputePipelineStateX did not increment gfxStageCacheCounters (before=%llu/%llu after=%llu/%llu)",
        (unsigned long long)sc_before[0], (unsigned long long)sc_before[1],
        (unsigned long long)sc_after[0], (unsigned long long)sc_after[1]);

  D3D12_GRAPHICS_PIPELINE_STATE_DESC gsd;
  memset(&gsd, 0, sizeof gsd);
  gsd.pRootSignature = rs;
  gsd.VS = (D3D12_SHADER_BYTECODE){ &vs_blob, sizeof vs_blob };
  gsd.PS = (D3D12_SHADER_BYTECODE){ &ps_blob, sizeof ps_blob };
  gsd.BlendState.RenderTarget[0].RenderTargetWriteMask = 0xF;
  gsd.SampleMask = 0xFFFFFFFFu;
  gsd.RasterizerState = (D3D12_RASTERIZER_DESC){ 3, 3, 0, 0, 0, 0, 1, 0, 0, 0, 0 };
  gsd.DepthStencilState = (D3D12_DEPTH_STENCIL_DESC){ 1, 1, 2, 0, 0xFF, 0xFF, {1, 1, 1, 8}, {1, 1, 1, 8} };
  gsd.PrimitiveTopologyType = 3; // triangle
  gsd.NumRenderTargets = 1;
  gsd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  gsd.DSVFormat = DXGI_FORMAT_D32_FLOAT;
  gsd.SampleDesc.Count = 1;

  ID3D12PipelineState *pso_g1 = NULL, *pso_g2 = NULL;
  CHECK(dev->v->CreatePipelineStateX_Graphics1(dev, &gsd, &IID_ID3D12PipelineState, (void **)&pso_g1) == S_OK,
        "CreatePipelineStateX_Graphics1 @ slot 55 failed");
  CHECK(dev->v->CreatePipelineStateX_Graphics2(dev, &gsd, &IID_ID3D12PipelineState, (void **)&pso_g2) == S_OK,
        "CreatePipelineStateX_Graphics2 @ slot 57 failed");

  // Stream PSO (slot 67 / +0x218 shifted +20) and mesh PSO (slot 86 / +0x2b0). D3D12_RT_FORMAT_ARRAY is 36 bytes and a type header of 4: 40 bytes,
  // already aligned to 8.
  struct {
    uint32_t t_rs; uint32_t pad0; void *rs;
    uint32_t t_ms; uint32_t pad1; D3D12_SHADER_BYTECODE ms;
    uint32_t t_ps; uint32_t pad2; D3D12_SHADER_BYTECODE ps;
    uint32_t t_rt; D3D12_RT_FORMAT_ARRAY rt;
    uint32_t t_dsv; UINT dsv;
  } mesh_stream;
  memset(&mesh_stream, 0, sizeof mesh_stream);
  mesh_stream.t_rs = D3D12_PSO_ROOT_SIGNATURE; mesh_stream.rs = rs;
  mesh_stream.t_ms = 24u; mesh_stream.ms = (D3D12_SHADER_BYTECODE){ &ms_blob, sizeof ms_blob }; // Scarlett MS = 24
  mesh_stream.t_ps = D3D12_PSO_PS; mesh_stream.ps = (D3D12_SHADER_BYTECODE){ &ps_blob, sizeof ps_blob };
  mesh_stream.t_rt = D3D12_PSO_RENDER_TARGET_FORMATS;
  mesh_stream.rt.NumRenderTargets = 1;
  mesh_stream.rt.RTFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  mesh_stream.t_dsv = D3D12_PSO_DEPTH_STENCIL_FORMAT;
  mesh_stream.dsv = DXGI_FORMAT_D32_FLOAT;
  D3D12_PIPELINE_STATE_STREAM_DESC sdesc = { sizeof mesh_stream, &mesh_stream };

  ID3D12PipelineState *pso_stream = NULL, *pso_mesh = NULL;
  CHECK(dev->v->CreatePipelineState_Stream(dev, &sdesc, &IID_ID3D12PipelineState, (void **)&pso_stream) == S_OK,
        "CreatePipelineState_Stream @ slot 67 (+20) failed");
  CHECK(dev->v->CreatePipelineStateX_MeshOrRT(dev, &sdesc, &IID_ID3D12PipelineState, (void **)&pso_mesh) == S_OK,
        "CreatePipelineStateX_MeshOrRT @ slot 86 failed");

  // CreateQueryHeap @ 39 (a missing description is refused) & CreateStateObject @ 101
  void *dummy_out = NULL;
  CHECK(dev->v->CreateQueryHeap(dev, NULL, &IID_IUnknown, &dummy_out) == E_INVALIDARG, "CreateQueryHeap @ slot 39");
  uint32_t so_desc = 1;
  CHECK(dev->v->CreateStateObject(dev, &so_desc, &IID_IUnknown, &dummy_out) == E_NOTIMPL, "CreateStateObject @ slot 101");

  // CreateCommandSignature @ 41
  D3D12_INDIRECT_ARGUMENT_DESC iad = { D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH, { { 0 } } };
  D3D12_COMMAND_SIGNATURE_DESC cmdsig_d = { 16, 1, &iad, 0 };
  ID3D12CommandSignature *cmdsig = NULL;
  CHECK(dev->v->CreateCommandSignature(dev, &cmdsig_d, NULL, &IID_ID3D12CommandSignature, (void **)&cmdsig) == S_OK,
        "CreateCommandSignature @ slot 41 failed");
  // Console indirect DISPATCH_MESH_X (107) maps to DISPATCH_MESH (the inner device refuses
  // unknown types with E_NOTIMPL).
  D3D12_INDIRECT_ARGUMENT_DESC iad_mx = { 107u, { { 0 } } };
  D3D12_COMMAND_SIGNATURE_DESC cmdsig_mx = { 16, 1, &iad_mx, 0 };
  ID3D12CommandSignature *cmdsig_m = NULL;
  CHECK(dev->v->CreateCommandSignature(dev, &cmdsig_mx, NULL, &IID_ID3D12CommandSignature, (void **)&cmdsig_m) == S_OK && cmdsig_m,
        "CreateCommandSignature DISPATCH_MESH_X (107) not mapped to DISPATCH_MESH");
  D3D12_INDIRECT_ARGUMENT_DESC iad_bad = { 106u, { { 0 } } };
  D3D12_COMMAND_SIGNATURE_DESC cmdsig_bd = { 16, 1, &iad_bad, 0 };
  ID3D12CommandSignature *cmdsig_b = NULL;
  CHECK(dev->v->CreateCommandSignature(dev, &cmdsig_bd, NULL, &IID_ID3D12CommandSignature, (void **)&cmdsig_b) != S_OK,
        "CreateCommandSignature accepted unmapped console type 106 (control)");

  // CreateCommandListX @ slot 73 (+0x248) & check PM4 kill switches +0x18/+0x28/+0x30
  D3D12XBOX_COMMAND_LIST_DESC clxd = { D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, alloc, pso_g1 };
  GfxXsCommandList *cl = NULL;
  CHECK(dev->v->CreateCommandListX(dev, &clxd, &IID_ID3D12GraphicsCommandList6, (void **)&cl) == S_OK && cl != NULL,
        "CreateCommandListX @ slot 73 failed");

  // Verify raw inline PM4 kill switches at exact byte offsets +0x18, +0x28, +0x30 are all 0.
  uint64_t pm4_18 = *(const uint64_t *)((const uint8_t *)cl + 0x18);
  uint64_t pm4_28 = *(const uint64_t *)((const uint8_t *)cl + 0x28);
  uint64_t pm4_30 = *(const uint64_t *)((const uint8_t *)cl + 0x30);
  CHECK(pm4_18 == 0 && pm4_28 == 0 && pm4_30 == 0,
        "CmdList PM4 kill switches not 0: +0x18=%llu +0x28=%llu +0x30=%llu",
        (unsigned long long)pm4_18, (unsigned long long)pm4_28, (unsigned long long)pm4_30);

  // Dispatch every verified GraphicsCommandList console slot
  void *heaps[1] = { h_view };
  cl->v->SetDescriptorHeaps(cl, 1, heaps);                                // slot 32 (+4)
  cl->v->SetGraphicsRootSignature(cl, rs);                                // slot 34 (+4)
  cl->v->SetGraphicsRootDescriptorTable(cl, 0, view_gpu0);                // slot 36 (+4)
  uint32_t gconsts[2] = { 0x11111111u, 0x22222222u };
  cl->v->SetGraphicsRoot32BitConstants(cl, 1, 2, gconsts, 0);             // slot 40 (+4)
  cl->v->SetGraphicsRootShaderResourceView(cl, 2, dst_va);                // slot 44 (+4)
  cl->v->SetGraphicsRootUnorderedAccessView(cl, 3, dst_va);               // slot 46 (+4)

  D3D12_VIEWPORT vp = { 0, 0, 64, 64, 0, 1 };
  D3D12_RECT sc = { 0, 0, 64, 64 };
  FLOAT blend[4] = { 1, 1, 1, 1 };
  cl->v->IASetPrimitiveTopology(cl, 4);                                   // slot 20
  cl->v->RSSetViewports(cl, 1, &vp);                                      // slot 21
  cl->v->RSSetScissorRects(cl, 1, &sc);                                   // slot 22
  cl->v->OMSetBlendFactor(cl, blend);                                     // slot 23
  cl->v->OMSetStencilRef(cl, 0x7f);                                       // slot 24
  cl->v->OMSetDepthBounds(cl, 0.1f, 0.9f);                                // slot 70 (+8)

  D3D12_INDEX_BUFFER_VIEW ibv = { dst_va, 64, DXGI_FORMAT_R32_UINT };
  D3D12_VERTEX_BUFFER_VIEW vbv = { dst_va, 256, 16 };
  cl->v->IASetIndexBuffer(cl, &ibv);                                      // slot 47 (+4)
  cl->v->IASetVertexBuffers(cl, 0, 1, &vbv);                              // slot 48 (+4)
  cl->v->OMSetRenderTargets(cl, 1, &rtv_h0, 0, &dsv_h0);                  // slot 50 (+4)
  FLOAT clear_col[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
  cl->v->ClearDepthStencilView(cl, dsv_h0, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, NULL); // slot 51 (+4)
  cl->v->ClearRenderTargetView(cl, rtv_h0, clear_col, 0, NULL);           // slot 52 (+4)

  cl->v->SetPipelineState(cl, pso_g1);                                    // slot 25
  cl->v->DrawInstanced(cl, 3, 1, 0, 0);                                   // slot 12
  cl->v->DrawIndexedInstanced(cl, 6, 1, 0, 0, 0);                         // slot 13

  // Mesh draw via DispatchMesh @ slot 129 (+0x408, shifted +50)
  cl->v->SetPipelineState(cl, pso_mesh);
  cl->v->DispatchMesh(cl, 2, 1, 1);                                       // slot 129 (+50)

  // Compute path: SetComputeRootSignature @ 33 .. UAV @ 45, Dispatch @ 14, DispatchX @ 80, ExecuteIndirect @ 61
  cl->v->SetPipelineState(cl, pso_cs);
  cl->v->SetComputeRootSignature(cl, rs);                                 // slot 33 (+4)
  cl->v->SetComputeRootDescriptorTable(cl, 0, view_gpu0);                 // slot 35 (+4)
  cl->v->SetComputeRoot32BitConstant(cl, 1, 0xABCD1234u, 0);              // slot 37 (+4)
  cl->v->SetComputeRoot32BitConstants(cl, 1, 2, gconsts, 1);              // slot 39 (+4)
  cl->v->SetComputeRootShaderResourceView(cl, 2, dst_va);                 // slot 43 (+4)
  cl->v->SetComputeRootUnorderedAccessView(cl, 3, dst_va);                // slot 45 (+4)
  cl->v->Dispatch(cl, 4, 1, 1);                                           // slot 14
  cl->v->DispatchX(cl, 2, 2, 1, 0x8020u);                                 // slot 80 (console-only)
  CHECK(cl->last_dispatchx_flags == 0x8020u, "DispatchX @ slot 80 flags not recorded");
  cl->v->ExecuteIndirect(cl, cmdsig, 1, res_up, 0, NULL, 0);              // slot 61 (+2)

  // ResourceBarrier @ 26, CopyBufferRegion @ 15, SetPredication @ 31, console label/event/timestamp @ 71/72/73/90
  D3D12_RESOURCE_BARRIER uav_b = { D3D12_RESOURCE_BARRIER_TYPE_UAV, 0, .UAV = { res_dst } };
  cl->v->ResourceBarrier(cl, 1, &uav_b);                                  // slot 26
  cl->v->CopyResource(cl, res_dst, res_dst); // Benign whole-resource self-copy must leave the list usable.
  cl->v->CopyBufferRegion(cl, res_dst, 256, res_up, 0, 16);               // slot 15
  cl->v->SetPredication(cl, NULL, 0, 0);                                  // slot 31 (-24)
  cl->v->WriteLabelX(cl, dst_va + 512, 0x1122334455667788ull, 0);         // slot 71
  cl->v->WriteTimestampX(cl, NULL, 0);                                    // slot 72
  cl->v->WaitLabelX(cl, dst_va + 512, 0x1122334455667788ull, ~0ull, 0);   // slot 73
  cl->v->WriteEventX(cl, 1, dst_va + 520, 0x99ull);                       // slot 90
  CHECK(cl->label_writes == 1 && cl->label_waits == 1 && cl->event_writes == 1 && cl->timestamp_writes == 1,
        "CmdList console label/event/timestamp counters mismatch");

  // Close @ slot 9
  CHECK(cl->v->Close(cl) == S_OK, "CmdList::Close @ slot 9 failed");

  // Submit via Queue::ExecuteCommandListsX @ slot 35 (+0x118).
  void *sub_lists[1] = { cl };
  q->v->ExecuteCommandListsX(q, 1, sub_lists, 0xFACEB00Cull, 0x15u);
  CHECK(dev->last_execx_token == 0xFACEB00Cull && dev->last_execx_flags == 0x15u,
        "Queue::ExecuteCommandListsX @ slot 35 token/flags mismatch");

  execDrain(e->exec);
  uint64_t ticket = mockLastTicket();
  const ExecStream *st = mockStream(ticket);
  CHECK(st != NULL, "mockStream returned NULL after ExecuteCommandListsX");
  if (st) {
    CHECK(st->ndraws == 3, "expected 3 draws (Instanced+Indexed+DispatchMesh), got %u", st->ndraws);
    CHECK(st->ndispatches == 3, "expected 3 dispatches (Dispatch+DispatchX+ExecuteIndirect), got %u", st->ndispatches);
    CHECK(st->ncopies == 1, "expected 1 CopyBufferRegion, got %u", st->ncopies);
    CHECK(st->nbarriers == 1, "expected 1 ResourceBarrier, got %u", st->nbarriers);
    if (st->nbarriers == 1) {
      CHECK((st->barriers[0].after & EXEC_STAGE_COMPUTE) && (st->barriers[0].before & EXEC_STAGE_COPY),
            "Dispatch -> UAV -> CopyBufferRegion must order Dispatch before Blit");
    }
    CHECK(st->nlabels == 2, "expected 2 labels (WriteLabelX+WriteEventX), got %u", st->nlabels);
  }
  // Verify WriteLabelX actually wrote into guest buffer memory via Task H's mock executor.
  uint64_t written_label = *(const uint64_t *)(uintptr_t)(dst_va + 512);
  CHECK(written_label == 0x1122334455667788ull, "WriteLabelX guest memory value mismatch: 0x%llx",
        (unsigned long long)written_label);

  // Verify Allocator::Reset @ slot 8 and CmdList::ResetX @ slot 139 (+0x458)
  CHECK(alloc->v->Reset(alloc) == S_OK, "CommandAllocator::Reset @ slot 8 failed");
  CHECK(cl->v->ResetX(cl, alloc, pso_cs, 0x3u) == S_OK && cl->last_resetx_flags == 0x3u,
        "CmdList::ResetX @ slot 139 failed");
  // Verify PM4 kill switches remain 0 after ResetX
  CHECK(*(const uint64_t *)((const uint8_t *)cl + 0x18) == 0 &&
        *(const uint64_t *)((const uint8_t *)cl + 0x28) == 0 &&
        *(const uint64_t *)((const uint8_t *)cl + 0x30) == 0,
        "CmdList PM4 kill switches corrupted after ResetX");

  // Verify moved query slots 28..30 (BeginQuery, EndQuery, ResolveQueryData) route to the real calls: a missing heap is reported ([QUERY_BAD]) and left out, the list stays good
  cl->v->BeginQuery(cl, NULL, 0, 0);
  cl->v->EndQuery(cl, NULL, 0, 0);
  cl->v->ResolveQueryData(cl, NULL, 0, 0, 1, res_dst, 0);
  CHECK(cl->v->Close(cl) == S_OK, "moved BeginQuery/EndQuery/ResolveQueryData @ slots 28..30 without a heap must not break the list");

  // Cleanup all objects cleanly
  if (cl) cl->v->Release(cl);
  if (alloc) alloc->v->Release(alloc);
  if (cmdsig) cmdsig->v->Release(cmdsig);
  if (cmdsig_m) cmdsig_m->v->Release(cmdsig_m);
  if (pso_mesh) pso_mesh->v->Release(pso_mesh);
  if (pso_stream) pso_stream->v->Release(pso_stream);
  if (pso_g2) pso_g2->v->Release(pso_g2);
  if (pso_g1) pso_g1->v->Release(pso_g1);
  if (pso_cs) pso_cs->v->Release(pso_cs);
  if (rs) rs->v->Release(rs);
  if (res_placedx) res_placedx->v->Release(res_placedx);
  if (res_dsv) res_dsv->v->Release(res_dsv);
  if (res_rtv) res_rtv->v->Release(res_rtv);
  if (res_dst) res_dst->v->Release(res_dst);
  if (res_up) res_up->v->Release(res_up);
  if (h_dsv) h_dsv->v->Release(h_dsv);
  if (h_rtv) h_rtv->v->Release(h_rtv);
  if (h_cpu) h_cpu->v->Release(h_cpu);
  if (h_view) h_view->v->Release(h_view);
  if (fence) fence->v->Release(fence);
  if (q) q->v->Release(q);
  CHECK(e->faults == 0, "unexpected gfx faults: %u (%s)", e->faults, e->last_fault);
}

static void test_allocation_and_heap_properties(TestEnv *e) {
  GfxXsDevice *dev = e->xs_dev;
  D3D12_RESOURCE_DESC rdesc = { D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 256, 256, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, 0, 0 };
  // More than 16 at once: the console layout of each is made ours all the same (0x40 is refused as it stands), and all count.
  D3D12_RESOURCE_DESC many[40], many_ref[40];
  for (int i = 0; i < 40; i++) { many[i] = many_ref[i] = rdesc; many[i].Layout = 0x40u; }
  const UINT ask[3] = { 16, 17, 40 };
  for (int i = 0; i < 3; i++) {
    D3D12_RESOURCE_ALLOCATION_INFO all = { 0, 0 }, all_ref = { 0, 0 };
    dev->v->GetResourceAllocationInfo(&all, dev, 0, ask[i], many);
    dev->inner->v->GetResourceAllocationInfo(dev->inner, &all_ref, 0, ask[i], many_ref);
    CHECK(all.SizeInBytes == all_ref.SizeInBytes && all.Alignment == all_ref.Alignment && all.SizeInBytes >= ask[i] * 256ull * 256ull * 4ull &&
          all.SizeInBytes != ~0ull, "GetResourceAllocationInfo of %u: %llu, not %llu", ask[i],
          (unsigned long long)all.SizeInBytes, (unsigned long long)all_ref.SizeInBytes);
  }

  D3D12_HEAP_PROPERTIES hp_abi = { 0 }, hp_ref = { 0 };
  dev->inner->v->GetCustomHeapProperties(dev->inner, &hp_ref, 0, D3D12_HEAP_TYPE_UPLOAD);
  dev->v->GetCustomHeapProperties(&hp_abi, dev, 0, D3D12_HEAP_TYPE_UPLOAD);
  CHECK(memcmp(&hp_abi, &hp_ref, sizeof hp_abi) == 0 && hp_abi.Type == D3D12_HEAP_TYPE_CUSTOM,
        "GetCustomHeapProperties struct mismatch");
}

// 3: the reflection adapter, the mask of a vertex shader's bit 10, and the low 32 bits of rt=5/6

// The game's shaders are not in the repository (data/ is ignored). Without the folder the checks on them cannot run and
// say so; a folder that is there but incomplete still fails.
static int shader_corpus_here(const char *what) {
  DIR *d = opendir(kShaderDir);
  if (d) { closedir(d); return 1; }
  printf("NOT CHECKED: %s, there is no %s\n", what, kShaderDir);
  return 0;
}

static void test_fssm_adapter_on_vqis(void) {
  if (!shader_corpus_here("reflection of the game's 2365 shaders")) return;
  GfxFssmAdapterCtx actx;
  memset(&actx, 0, sizeof actx);

  GfxConfig cfg;
  memset(&cfg, 0, sizeof cfg);
  cfg.reflect = gfxFssmReflectAdapter;
  cfg.ctx     = &actx;

  // 3a. VS with fetch-shader bit 10 (0299da0c995b17be.vertex.bin: w24=0x04090004, uw_raw=1033 -> masked=9)
  {
    char path[512];
    snprintf(path, sizeof path, "%s/0299da0c995b17be.vertex.bin", kShaderDir);
    size_t len = 0;
    uint8_t *buf = read_file_all(path, &len);
    CHECK(buf != NULL, "read VS fetch shader %s", path);
    if (buf) {
      ShaderReflect sr;
      memset(&sr, 0, sizeof sr);
      // Deliberately simulate unpatched open.c passing unmasked 1033 (0x409).
      sr.user_words = 0x409u;
      GfxBindMap bm;
      int ok = cfg.reflect(cfg.ctx, buf, len, &sr, &bm);
      CHECK(ok == 1, "VS fetch shader reflect failed: %s", actx.last_why);
      CHECK(actx.last_reflect.has_fetch_shader == 1u, "VS fetch shader flag not set");
      CHECK(actx.last_reflect.user_words_raw == 0x409u, "VS raw user_words != 0x409");
      CHECK(actx.last_reflect.user_words == 9u && bm.n == 9u, "VS masked user_words != 9 (got %u)", bm.n);
      CHECK(bm.w[8].src == GFX_SRC_TABLE && bm.w[8].param == 0u, "VS ud=8 expected TABLE param 0");
      free(buf);
    }
  }

  // 3b. CS with rt=5/6 heap bases + constants + tables (008f3e09ac72b1e0.compute.bin)
  {
    char path[512];
    snprintf(path, sizeof path, "%s/008f3e09ac72b1e0.compute.bin", kShaderDir);
    size_t len = 0;
    uint8_t *buf = read_file_all(path, &len);
    CHECK(buf != NULL, "read CS rt=5/6 shader %s", path);
    if (buf) {
      ShaderReflect sr;
      memset(&sr, 0, sizeof sr);
      sr.user_words = 12u;
      GfxBindMap bm;
      int ok = cfg.reflect(cfg.ctx, buf, len, &sr, &bm);
      CHECK(ok == 1 && bm.n == 12u, "CS rt=5/6 reflect failed (ok=%d n=%u)", ok, bm.n);
      CHECK(bm.w[4].src == GFX_SRC_TABLE && bm.w[4].param == 0u, "CS ud=4 expected TABLE p0");
      CHECK(bm.w[5].src == GFX_SRC_TABLE && bm.w[5].param == 1u, "CS ud=5 expected TABLE p1");
      for (uint32_t c = 0; c < 4; c++) {
        CHECK(bm.w[6 + c].src == GFX_SRC_CONST && bm.w[6 + c].param == 2u && bm.w[6 + c].index == c,
              "CS ud=%u expected CONST p2[%u]", 6 + c, c);
      }
      CHECK(bm.w[10].src == GFX_SRC_VIEW_LO,    "CS ud=10 expected GFX_SRC_VIEW_LO (rt=5)");
      CHECK(bm.w[11].src == GFX_SRC_SAMPLER_LO, "CS ud=11 expected GFX_SRC_SAMPLER_LO (rt=6)");
      free(buf);
    }
  }

  // 3c. PS with all 5 non-static root types (04c03f1fbca6e95a.pixel.bin: rt=0, 1, 3, 5, 6)
  {
    char path[512];
    snprintf(path, sizeof path, "%s/04c03f1fbca6e95a.pixel.bin", kShaderDir);
    size_t len = 0;
    uint8_t *buf = read_file_all(path, &len);
    CHECK(buf != NULL, "read PS rt=0,1,3,5,6 shader %s", path);
    if (buf) {
      GfxBindMap bm;
      int ok = cfg.reflect(cfg.ctx, buf, len, NULL, &bm);
      CHECK(ok == 1 && bm.n == 17u, "PS reflect failed (ok=%d n=%u)", ok, bm.n);
      CHECK(bm.w[8].src  == GFX_SRC_TABLE && bm.w[8].param  == 0u, "PS ud=8");
      CHECK(bm.w[9].src  == GFX_SRC_TABLE && bm.w[9].param  == 1u, "PS ud=9");
      CHECK(bm.w[10].src == GFX_SRC_TABLE && bm.w[10].param == 2u, "PS ud=10");
      CHECK(bm.w[11].src == GFX_SRC_VA_LO && bm.w[11].param == 3u, "PS ud=11 VA_LO");
      CHECK(bm.w[12].src == GFX_SRC_VA_HI && bm.w[12].param == 3u, "PS ud=12 VA_HI");
      CHECK(bm.w[13].src == GFX_SRC_CONST && bm.w[13].param == 4u && bm.w[13].index == 0u, "PS ud=13 CONST[0]");
      CHECK(bm.w[14].src == GFX_SRC_CONST && bm.w[14].param == 4u && bm.w[14].index == 1u, "PS ud=14 CONST[1]");
      CHECK(bm.w[15].src == GFX_SRC_VIEW_LO,    "PS ud=15 VIEW_LO");
      CHECK(bm.w[16].src == GFX_SRC_SAMPLER_LO, "PS ud=16 SAMPLER_LO");
      free(buf);
    }
  }

  // 3d. Full sweep over all 2,365 vqis shaders via GfxConfig.reflect adapter.
  GfxFssmAdapterCtx sweep;
  memset(&sweep, 0, sizeof sweep);
  DIR *d = opendir(kShaderDir);
  CHECK(d != NULL, "opendir %s", kShaderDir);
  if (d) {
    struct dirent *de;
    unsigned total = 0;
    while ((de = readdir(d)) != NULL) {
      size_t nlen = strlen(de->d_name);
      if (nlen < 5 || strcmp(de->d_name + nlen - 4, ".bin") != 0) continue;
      char path[512];
      snprintf(path, sizeof path, "%s/%s", kShaderDir, de->d_name);
      size_t len = 0;
      uint8_t *buf = read_file_all(path, &len);
      if (!buf) continue;
      GfxBindMap bm;
      int ok = gfxFssmReflectAdapter(&sweep, buf, len, NULL, &bm);
      CHECK(ok == 1, "corpus sweep reflect failed for %s: %s", de->d_name, sweep.last_why);
      total++;
      free(buf);
    }
    closedir(d);
    CHECK(total == 2365u && sweep.parsed_ok == 2365u && sweep.parsed_err == 0u,
          "corpus sweep count mismatch: total=%u ok=%u err=%u", total, sweep.parsed_ok, sweep.parsed_err);
    CHECK(sweep.vs_fetch_masked == 42u, "expected 42 VS fetch shaders, got %u", sweep.vs_fetch_masked);
    CHECK(sweep.rt5_seen == 1639u && sweep.rt6_seen == 1087u,
          "expected rt5=1639 rt6=1087, got rt5=%u rt6=%u", sweep.rt5_seen, sweep.rt6_seen);
    CHECK(sweep.spilled_root_seen == 34u, "expected 34 spilled-root CS, got %u", sweep.spilled_root_seen);
    printf("FSSM live adapter sweep: %u/2365 shaders OK (VS_fetch=%u, rt5=%u, rt6=%u, spilled=%u)\n",
           sweep.parsed_ok, sweep.vs_fetch_masked, sweep.rt5_seen, sweep.rt6_seen, sweep.spilled_root_seen);
  }
}

// No mesh is routed to our own translator by default; XNATIVE_R65_MESH_FALLBACK=1 (exactly "1") turns the rules on (gfx_pso.c gfxStageRouteFlags*).
// Default, "0" and other values route nothing. --neg: with the switch every rule must apply, exactly.
uint32_t gfxStageRouteFlags(ShaderStage stage, uint64_t guest_hash);
uint32_t gfxStageRouteFlagsOpts(ShaderStage stage, uint64_t guest_hash, const ShaderCompileOpts *opt);

static void test_r65_mesh_route(int neg) {
  static const uint64_t kR65[4] = {0x760d54e01171e71dull, 0x90f9b8f025e7b4e0ull, 0x0c3798fa2b9c67b4ull, 0x840e647ea69fffe3ull};
  const uint64_t other = 0x7bf0cb2dc35a1507ull;   // a live street 2_10_10_10 tangent mesh that never had the routing
  ShaderCompileOpts opt5, opt4;
  memset(&opt5, 0, sizeof opt5);
  memset(&opt4, 0, sizeof opt4);
  opt5.extra_attr_l_mask = opt5.extra_attr_h_mask = 0x1542u;   // 5 l&h pairs
  opt4.extra_attr_l_mask = opt4.extra_attr_h_mask = 0x0542u;   // 4
  const char *saved = getenv("XNATIVE_R65_MESH_FALLBACK");
  char saved_buf[64] = {0};
  if (saved) snprintf(saved_buf, sizeof saved_buf, "%s", saved);
  static const char *kOff[] = {NULL, "0", "", "11", "yes", "1 "};
  static const char *kOn[] = {"1"};
  const char *const *vals = neg ? kOn : kOff;
  size_t nvals = neg ? 1u : sizeof kOff / sizeof kOff[0];
  for (size_t v = 0; v < nvals; v++) {
    if (vals[v]) setenv("XNATIVE_R65_MESH_FALLBACK", vals[v], 1);
    else unsetenv("XNATIVE_R65_MESH_FALLBACK");
    const char *nm = vals[v] ? vals[v] : "(unset)";
    uint32_t want = neg ? (uint32_t)SHADER_OPT_NO_MSC : 0u;
    for (int i = 0; i < 4; i++) {
      CHECK(gfxStageRouteFlags(SHADER_STAGE_MESH, kR65[i]) == want, "R65=%s: mesh %016llx route 0x%x want 0x%x", nm,
            (unsigned long long)kR65[i], gfxStageRouteFlags(SHADER_STAGE_MESH, kR65[i]), want);
      CHECK(gfxStageRouteFlagsOpts(SHADER_STAGE_MESH, kR65[i], &opt4) == want, "R65=%s: mesh %016llx opts route", nm,
            (unsigned long long)kR65[i]);
      CHECK(gfxStageRouteFlags(SHADER_STAGE_PIXEL, kR65[i]) == 0u, "R65=%s: pixel %016llx routed", nm, (unsigned long long)kR65[i]);
    }
    CHECK(gfxStageRouteFlagsOpts(SHADER_STAGE_MESH, other, &opt5) == want, "R65=%s: 5-pair mesh route", nm);
    CHECK(gfxStageRouteFlagsOpts(SHADER_STAGE_MESH, other, &opt4) == 0u, "R65=%s: 4-pair mesh routed", nm);
    CHECK(gfxStageRouteFlagsOpts(SHADER_STAGE_MESH, other, NULL) == 0u, "R65=%s: mesh without opts routed", nm);
    CHECK(gfxStageRouteFlags(SHADER_STAGE_MESH, other) == 0u, "R65=%s: unrelated mesh routed", nm);
    CHECK(gfxStageRouteFlagsOpts(SHADER_STAGE_PIXEL, other, &opt5) == 0u, "R65=%s: 5-pair pixel routed", nm);
    CHECK(gfxStageRouteFlagsOpts(SHADER_STAGE_COMPUTE, kR65[0], &opt5) == 0u, "R65=%s: compute routed", nm);
  }
  if (saved) setenv("XNATIVE_R65_MESH_FALLBACK", saved_buf, 1);
  else unsetenv("XNATIVE_R65_MESH_FALLBACK");
}

// Negative Test Suite (--neg)

typedef struct {
  GfxXsTrapInfo last;
  unsigned      count;
} TrapCapture;

static void on_trap(void *ctx, const GfxXsTrapInfo *info) {
  TrapCapture *tc = (TrapCapture *)ctx;
  tc->last = *info;
  tc->count++;
}

static void check_trap_slot(TrapCapture *tc, void *obj, const void *vtbl, uint32_t slot, const char *expect_iface) {
  typedef HRESULT (*TrapSlotFn)(void *);
  TrapSlotFn fn = ((TrapSlotFn const *)vtbl)[slot];
  unsigned before = tc->count;
  memset(&tc->last, 0, sizeof tc->last);
  HRESULT hr = fn(obj);
  CHECK(hr == E_NOTIMPL, "%s slot %u returned 0x%08x instead of E_NOTIMPL", expect_iface, slot, (unsigned)hr);
  CHECK(tc->count == before + 1u, "%s slot %u did not trigger trap handler", expect_iface, slot);
  CHECK(tc->last.triggered == 1 && tc->last.slot == slot && tc->last.byte_offset == slot * 8u &&
        tc->last.iface != NULL && strcmp(tc->last.iface, expect_iface) == 0,
        "trap mismatch on %s slot %u: got (%s, %u, +0x%03x)",
        expect_iface, slot, tc->last.iface ? tc->last.iface : "NULL", tc->last.slot, tc->last.byte_offset);
}

static void run_negative_tests(void) {
  TestEnv e;
  CHECK(env_init(&e) == 1, "neg env_init failed");
  if (!e.xs_dev) return;

  GfxXsDevice *dev = e.xs_dev;
  TrapCapture tc = { { NULL, 0, 0, 0 }, 0 };
  gfxXsSetTrapHandler(dev, on_trap, &tc);

  // 1. Deterministic unimplemented console vtable slot traps across all 4 interfaces with reserved slots.
  D3D12XBOX_COMMAND_QUEUE_DESC qxd = { D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0, 0, 0 };
  GfxXsQueue *q = NULL;
  GfxXsAllocator *alloc = NULL;
  GfxXsCommandList *cl = NULL;
  GfxXsFence *fence = NULL;
  CHECK(dev->v->CreateCommandQueueX(dev, &qxd, &IID_ID3D12CommandQueue, (void **)&q) == S_OK, "neg queue");
  CHECK(dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void **)&alloc) == S_OK, "neg alloc");
  D3D12XBOX_COMMAND_LIST_DESC clxd = { D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, alloc, NULL };
  CHECK(dev->v->CreateCommandListX(dev, &clxd, &IID_ID3D12GraphicsCommandList6, (void **)&cl) == S_OK, "neg cmdlist");
  CHECK(dev->v->CreateFence(dev, 0, 0, &IID_ID3D12Fence, (void **)&fence) == S_OK, "neg fence");

  // DeviceX reserved slots (boundary + interior slots)
  uint32_t dev_traps[] = { 44, 47, 49, 56, 66, 74, 100, 132 };
  for (size_t i = 0; i < sizeof dev_traps / sizeof dev_traps[0]; i++) {
    check_trap_slot(&tc, dev, dev->v, dev_traps[i], "ID3D12DeviceX");
  }
  // QueueX reserved slots
  uint32_t q_traps[] = { 14, 15, 21, 25, 31, 33, 34 };
  for (size_t i = 0; i < sizeof q_traps / sizeof q_traps[0]; i++) {
    check_trap_slot(&tc, q, q->v, q_traps[i], "ID3D12CommandQueueX");
  }
  // CmdListX reserved slots
  uint32_t cl_traps[] = { 59, 60, 62, 69, 74, 81, 91, 128, 130, 138 };
  for (size_t i = 0; i < sizeof cl_traps / sizeof cl_traps[0]; i++) {
    check_trap_slot(&tc, cl, cl->v, cl_traps[i], "ID3D12GraphicsCommandListX");
  }
  // FenceX reserved slot
  check_trap_slot(&tc, fence, fence->v, 11, "ID3D12FenceX");
  CHECK(dev->trap_count == tc.count, "device trap_count mismatch");

  D3D12_RESOURCE_ALLOCATION_INFO rai = { 0 };
  D3D12_HEAP_PROPERTIES hp = { 0 };
  // Direct C vtable null guards
  CHECK(dev->v->GetResourceAllocationInfo(NULL, dev, 0, 0, NULL) == NULL, "direct RAI null ret");
  CHECK(dev->v->GetResourceAllocationInfo(&rai, NULL, 0, 0, NULL) == NULL, "direct RAI null This");
  CHECK(dev->v->GetCustomHeapProperties(NULL, dev, 0, 1) == NULL, "direct CustomHP null ret");
  CHECK(dev->v->GetCustomHeapProperties(&hp, NULL, 0, 1) == NULL, "direct CustomHP null This");

  // 3. Invalid wrapper & console-only method args
  GfxXsDevice *bad_dev = NULL;
  CHECK(gfxXsWrapDevice(NULL, &bad_dev) == E_INVALIDARG, "WrapDevice null inner");
  CHECK(gfxXsWrapDevice(e.inner_dev, NULL) == E_POINTER, "WrapDevice null out");
  void *dummy = NULL;
  CHECK(dev->v->CreateCommandQueueX(dev, NULL, &IID_ID3D12CommandQueue, &dummy) == E_INVALIDARG, "CreateCommandQueueX null desc");
  CHECK(dev->v->CreateCommandListX(dev, NULL, &IID_ID3D12GraphicsCommandList6, &dummy) == E_INVALIDARG, "CreateCommandListX null desc");
  CHECK(dev->v->CreatePlacedResourceX(dev, 0, NULL, 0, NULL, &IID_ID3D12Resource, &dummy) == E_INVALIDARG, "CreatePlacedResourceX zero va");
  CHECK(dev->v->CreateStateObject(dev, NULL, &IID_IUnknown, &dummy) == E_INVALIDARG, "CreateStateObject null desc");
  CHECK(q->v->PresentX(q, 99, NULL, NULL) == E_INVALIDARG, "PresentX bad plane count");

  // 4. Corrupt FSSM containers fail cleanly via gfxFssmReflectAdapter
  GfxFssmAdapterCtx actx;
  memset(&actx, 0, sizeof actx);
  GfxBindMap bm;
  uint8_t junk[64];
  memset(junk, 0xAA, sizeof junk);

  CHECK(gfxFssmReflectAdapter(&actx, NULL, 64, NULL, &bm) == 0 && actx.last_err == FSSM_ERR_BAD_ARG, "FSSM null guest");
  CHECK(gfxFssmReflectAdapter(&actx, junk, 0, NULL, &bm)  == 0 && actx.last_err == FSSM_ERR_BAD_ARG, "FSSM zero len");
  CHECK(gfxFssmReflectAdapter(&actx, junk, sizeof junk, NULL, NULL) == 0 && actx.last_err == FSSM_ERR_BAD_ARG, "FSSM null map");
  CHECK(gfxFssmReflectAdapter(&actx, junk, sizeof junk, NULL, &bm) == 0 && actx.last_err == FSSM_ERR_NOT_DXBC, "FSSM junk bytes");

  // Truncated real vqis container
  char path[512];
  snprintf(path, sizeof path, "%s/008f3e09ac72b1e0.compute.bin", kShaderDir);
  size_t slen = 0;
  const int here = shader_corpus_here("a cut and a damaged shader of the game");
  uint8_t *sbuf = here ? read_file_all(path, &slen) : NULL;
  CHECK(!here || sbuf != NULL, "read shader for truncation neg test");
  if (sbuf) {
    CHECK(gfxFssmReflectAdapter(&actx, sbuf, slen / 2, NULL, &bm) == 0 && actx.last_err != FSSM_OK,
          "FSSM half-truncated container unexpectedly succeeded");
    // Corrupt the actual XBCH zlib stream inside the valid DXBC container
    size_t xbch_pos = 0;
    for (size_t i = 0; i + 40 < slen; i++) {
      if (memcmp(sbuf + i, "XBCH", 4) == 0) { xbch_pos = i; break; }
    }
    CHECK(xbch_pos > 0, "failed to locate XBCH block in test shader");
    if (xbch_pos > 0) {
      sbuf[xbch_pos + 32] ^= 0xFFu;
      CHECK(gfxFssmReflectAdapter(&actx, sbuf, slen, NULL, &bm) == 0 && actx.last_err == FSSM_ERR_INFLATE,
            "FSSM corrupted XBCH zlib stream did not fail with FSSM_ERR_INFLATE (got %s)",
            fssm_err_name(actx.last_err));
    }
    free(sbuf);
  }
  CHECK(actx.parsed_err >= (here ? 6u : 4u) && actx.parsed_ok == 0u, "FSSM neg error counter mismatch");

  // Cleanup
  fence->v->Release(fence);
  cl->v->Release(cl);
  alloc->v->Release(alloc);
  q->v->Release(q);
  env_destroy(&e);
}

static void test_wave3_scarlett_mesh_and_resilience(void) {
  // the walker of PSO subobjects, console and PC layouts (22..29, 100..102)
  uint8_t sbuf[512];
  memset(sbuf, 0, sizeof sbuf);
  size_t off = 0;
  // Append Scarlett subobjects: 22(32B), 23=AS(24B), 24=MS(24B), 25=PSOpts(40B), 100(64B), 101(48B), 102(48B)
  const struct { uint32_t ty; size_t sz; GfxPsoSubKind kind; } seq[] = {
    {22u, 32u, GFX_PSO_SUB_IGNORE},
    {23u, 24u, GFX_PSO_SUB_AS},
    {24u, 24u, GFX_PSO_SUB_MS},
    {25u, 40u, GFX_PSO_SUB_IGNORE},
    {26u, 32u, GFX_PSO_SUB_IGNORE},
    {28u, 16u, GFX_PSO_SUB_IGNORE},
    // The walker takes the console's own subobjects 100/101/102 as real kinds (gfx_pso.c), not as IGNORE.
    {100u, 64u, GFX_PSO_SUB_DEPTH_STENCIL2},
    {101u, 48u, GFX_PSO_SUB_RASTERIZER1},
    {102u, 48u, GFX_PSO_SUB_RASTERIZER2},
  };
  for (size_t i = 0; i < sizeof seq / sizeof seq[0]; i++) {
    memcpy(sbuf + off, &seq[i].ty, 4);
    off += seq[i].sz;
  }
  size_t at = 0;
  for (size_t i = 0; i < sizeof seq / sizeof seq[0]; i++) {
    GfxPsoSub sub;
    int rc = gfxPsoStreamNext(sbuf, off, at, 1, &sub);
    CHECK(rc == 1 && sub.raw_type == seq[i].ty && sub.kind == seq[i].kind && sub.next_off == at + seq[i].sz,
          "T1 Scarlett subobject %u walk mismatch (rc=%d kind=%d next=%zu want=%zu)",
          seq[i].ty, rc, (int)sub.kind, sub.next_off, at + seq[i].sz);
    at = sub.next_off;
  }
  GfxPsoSub end_sub;
  CHECK(gfxPsoStreamNext(sbuf, off, at, 1, &end_sub) == 0, "T1 Scarlett walker end");

  // PC walker: 24=AS, 25=MS
  uint8_t pcbuf[48];
  memset(pcbuf, 0, sizeof pcbuf);
  uint32_t pc_as = D3D12_PSO_AS, pc_ms = D3D12_PSO_MS;
  memcpy(pcbuf + 0, &pc_as, 4);
  memcpy(pcbuf + 24, &pc_ms, 4);
  GfxPsoSub s0, s1;
  CHECK(gfxPsoStreamNext(pcbuf, sizeof pcbuf, 0, 0, &s0) == 1 && s0.kind == GFX_PSO_SUB_AS && s0.next_off == 24, "T1 PC AS");
  CHECK(gfxPsoStreamNext(pcbuf, sizeof pcbuf, 24, 0, &s1) == 1 && s1.kind == GFX_PSO_SUB_MS && s1.next_off == 48, "T1 PC MS");

  // with lazy_pso the console's calls go on: a placeholder for AS, DispatchMeshX, a mismatched RTV skipped, a null descriptor, barriers
  TestEnv e;
  memset(&e, 0, sizeof e);
  mockReset();
  MemErr me = MEM_OK;
  e.mem = memCreate(NULL, &me);
  e.tex = texCreate(e.mem);
  ExecConfig ec;
  memset(&ec, 0, sizeof ec);
  ec.queues = 4; ec.view_rows = 256; ec.sampler_rows = 64; ec.clock_hz = 100000000ull;
  ExecErr ee = EXEC_OK;
  e.exec = execCreate(NULL, e.mem, &ec, &ee);
  GfxConfig cfg;
  memset(&cfg, 0, sizeof cfg);
  cfg.fault = on_gfx_fault;
  cfg.log = on_gfx_log;
  cfg.ctx = &e;
  cfg.queues = 4;
  cfg.view_rows = 256;
  cfg.sampler_rows = 64;
  cfg.timestamp_hz = 100000000ull;
  cfg.lazy_pso = 1;
  CHECK(gfxCreateDevice(e.mem, e.tex, e.exec, &cfg, &IID_ID3D12Device2, (void **)&e.inner_dev) == S_OK, "W3 lazy dev");
  CHECK(gfxXsWrapDevice(e.inner_dev, &e.xs_dev) == S_OK, "W3 wrap dev");
  GfxXsDevice *dev = e.xs_dev;

  // Root signature
  D3D12_ROOT_SIGNATURE_DESC rsd;
  memset(&rsd, 0, sizeof rsd);
  void *rs_blob = NULL; size_t rs_len = 0;
  CHECK(gfxSerializeRootSignature(&rsd, &rs_blob, &rs_len) == S_OK, "W3 ser RS");
  ID3D12RootSignature *rs = NULL;
  CHECK(dev->v->CreateRootSignature(dev, 0, rs_blob, rs_len, &IID_ID3D12RootSignature, (void **)&rs) == S_OK, "W3 create RS");
  free(rs_blob);

  // a console AS+MS stream with lazy_pso -> S_OK and a placeholder that draws nothing; ty=100 twice -> E_INVALIDARG
  uint8_t as_bytes[16] = {1};
  struct {
    uint32_t t_rs; uint32_t pad0; void *rs;
    uint32_t t_as; uint32_t pad1; D3D12_SHADER_BYTECODE as;
    uint32_t t_psopts; uint8_t psopts[36];
    uint32_t t_100; uint8_t p100[60];
  } as_stream;
  memset(&as_stream, 0, sizeof as_stream);
  as_stream.t_rs = D3D12_PSO_ROOT_SIGNATURE; as_stream.rs = rs;
  as_stream.t_as = 23u; as_stream.as = (D3D12_SHADER_BYTECODE){ as_bytes, sizeof as_bytes };
  as_stream.t_psopts = 25u;
  as_stream.t_100 = 100u;
  D3D12_PIPELINE_STATE_STREAM_DESC as_sd = { sizeof as_stream, &as_stream };
  ID3D12PipelineState *pso_as = NULL;
  CHECK(dev->v->CreatePipelineStateX_MeshOrRT(dev, &as_sd, &IID_ID3D12PipelineState, (void **)&pso_as) == S_OK && pso_as != NULL,
        "T2 Scarlett AS placeholder PSO under lazy_pso failed");

  struct { uint32_t t0; uint8_t b0[60]; uint32_t t1; uint8_t b1[60]; } dup100;
  memset(&dup100, 0, sizeof dup100);
  dup100.t0 = 100u; dup100.t1 = 100u;
  D3D12_PIPELINE_STATE_STREAM_DESC dup_sd = { sizeof dup100, &dup100 };
  void *dup_out = NULL;
  CHECK(dev->v->CreatePipelineStateX_MeshOrRT(dev, &dup_sd, &IID_ID3D12PipelineState, &dup_out) == E_INVALIDARG,
        "T2 duplicate subobject 100 must fail with E_INVALIDARG");

  // Command list + DispatchMeshX @ slot 100 on AS dropped PSO increments drop_as_draw without poisoning list
  ID3D12CommandAllocator *alloc = NULL;
  GfxXsCommandList *cl = NULL;
  CHECK(dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void **)&alloc) == S_OK, "W3 alloc");
  CHECK(dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, pso_as, &IID_ID3D12GraphicsCommandList6, (void **)&cl) == S_OK, "W3 list");
  cl->v->SetGraphicsRootSignature(cl, rs);
  D3D12_VIEWPORT vp = {0, 0, 64, 64, 0, 1};
  D3D12_RECT sc = {0, 0, 64, 64};
  cl->v->RSSetViewports(cl, 1, &vp);
  cl->v->RSSetScissorRects(cl, 1, &sc);
  cl->v->DispatchMeshX(cl, 4u, 0ull, 0ull, 0ull);
  GfxDropCounts dc = gfxDropCounts(e.inner_dev);
  CHECK(dc.as_draw == 1u, "T2/T3 DispatchMeshX on dropped AS PSO should increment drop_as_draw (got %llu)", (unsigned long long)dc.as_draw);

  // ResourceBarrier with Before == After and the console's state bit 0x1000 succeeds with lazy_pso
  D3D12_HEAP_PROPERTIES hp_def = { 1, 0, 0, 0, 0 };
  D3D12_RESOURCE_DESC rdesc;
  memset(&rdesc, 0, sizeof rdesc);
  rdesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  rdesc.Width = 256; rdesc.Height = 1; rdesc.DepthOrArraySize = 1; rdesc.MipLevels = 1;
  rdesc.SampleDesc.Count = 1; rdesc.Layout = 1;
  ID3D12Resource *buf = NULL;
  CHECK(dev->v->CreateCommittedResource(dev, &hp_def, 0, &rdesc, 0, NULL, &IID_ID3D12Resource, (void **)&buf) == S_OK, "W3 buf");
  D3D12_RESOURCE_BARRIER b_noop = { .Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
    .Transition = { buf, D3D12_REQ_SUBRESOURCE_ALL, 0x40u, 0x40u } };
  D3D12_RESOURCE_BARRIER b_ext = { .Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
    .Transition = { buf, D3D12_REQ_SUBRESOURCE_ALL, 0x1000u, 0x40u } };
  cl->v->ResourceBarrier(cl, 1, &b_noop);
  cl->v->ResourceBarrier(cl, 1, &b_ext);
  CHECK(cl->v->Close(cl) == S_OK, "T3/T5 command list must close S_OK after AS drop + relaxed barriers");

  // a CreateShaderResourceView that fails with lazy_pso writes SLOT_NULL (zeros) over the slot
  D3D12_DESCRIPTOR_HEAP_DESC dhd = { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
  GfxXsDescHeap *dh = NULL;
  CHECK(dev->v->CreateDescriptorHeap(dev, &dhd, &IID_ID3D12DescriptorHeap, (void **)&dh) == S_OK, "M7 dheap");
  D3D12_CPU_DESCRIPTOR_HANDLE h0 = dh->v->GetCPUDescriptorHandleForHeapStart(dh);
  D3D12_CONSTANT_BUFFER_VIEW_DESC cbvd = { buf->v->GetGPUVirtualAddress(buf), 256 };
  dev->v->CreateConstantBufferView(dev, &cbvd, h0);
  // Now an invalid SRV (ViewDimension = 99) at h0: it must zero the slot and not leave the CBV there.
  D3D12_SHADER_RESOURCE_VIEW_DESC bad_srv;
  memset(&bad_srv, 0, sizeof bad_srv);
  bad_srv.ViewDimension = 99u;
  const char *const kNoView = "view: could not be made";
  const uint64_t noview = alarmed(XN_ALARM_REPLACED_AT_CREATION, kNoView);
  dev->v->CreateShaderResourceView(dev, buf, &bad_srv, h0);
  CHECK(alarmed(XN_ALARM_REPLACED_AT_CREATION, kNoView) == noview + 1, "a view that cannot be made is reported");
  uint32_t words[8] = {1, 1, 1, 1, 1, 1, 1, 1};
  uint64_t bad = 0;
  void *hp_rd = memHostBegin(e.mem, h0.ptr, sizeof words, MEM_R, &bad);
  CHECK(hp_rd != NULL, "T5 (M7) memHostBegin");
  if (hp_rd) {
    memcpy(words, hp_rd, sizeof words);
    memHostEnd(e.mem, h0.ptr, sizeof words);
  }
  CHECK(words[0] == 0 && words[1] == 0 && words[2] == 0 && words[3] == 0,
        "T5 (M7) failed SRV under lazy_pso must write SLOT_NULL zeros (got %08x %08x %08x %08x)",
        words[0], words[1], words[2], words[3]);
  // The game's own empty view, and a view of a texture we do not have: a shader sees the same, word 7 tells them apart.
  (void)alarms_moved();
  const D3D12_SHADER_RESOURCE_VIEW_DESC nsrv = {.Format = 28, .ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D};
  const D3D12_UNORDERED_ACCESS_VIEW_DESC nuav = {.Format = 28, .ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D};
  uint32_t own[8], ours[8];
  for (int uav = 0; uav < 2; uav++) {
    if (uav) dev->v->CreateUnorderedAccessView(dev, NULL, NULL, &nuav, h0);
    else dev->v->CreateShaderResourceView(dev, NULL, &nsrv, h0);
    CHECK(memHostRead(e.mem, h0.ptr, own, sizeof own, NULL) && own[0] == XN_DESC_IMAGE_W0 && !own[4] && own[7] == XN_DESC_IMAGE_W7 && !alarms_moved(), "an empty view on purpose is no fault");
    gfxFailedView(e.inner_dev, uav, uav ? (const void *)&nuav : (const void *)&nsrv, h0, "test");
    CHECK(memHostRead(e.mem, h0.ptr, ours, sizeof ours, NULL) && !memcmp(own, ours, 28) && ours[7] == XN_DESC_IMAGE_W7_FAILED &&
          alarms_moved() == 1u << XN_ALARM_REPLACED_AT_CREATION, "a view of a texture we do not have is reported and marked");
  }
  const D3D12_SHADER_RESOURCE_VIEW_DESC nbuf = {.ViewDimension = D3D12_SRV_DIMENSION_BUFFER};
  gfxFailedView(e.inner_dev, 0, &nbuf, h0, "test");
  CHECK(memHostRead(e.mem, h0.ptr, ours, sizeof ours, NULL) && !memcmp(ours, (uint32_t[8]){0}, 32), "a failed buffer view reads as zeros");
  // A quad list is refused with its whole command list, and says so.
  {
    ID3D12CommandAllocator *qa = NULL; GfxXsCommandList *ql = NULL;
    CHECK(dev->v->CreateCommandAllocator(dev, 0, &IID_ID3D12CommandAllocator, (void **)&qa) == S_OK &&
          dev->v->CreateCommandList(dev, 0, 0, qa, NULL, &IID_ID3D12GraphicsCommandList6, (void **)&ql) == S_OK, "list for the quad topology");
    if (ql) {
      (void)alarms_moved();
      ql->v->IASetPrimitiveTopology(ql, 4);
      CHECK(!alarms_moved(), "triangles raise nothing");
      ql->v->IASetPrimitiveTopology(ql, 19);
      CHECK(alarmed(XN_ALARM_DRAW_LEFT_OUT, "quad list") == 1 && alarms_moved() == 1u << XN_ALARM_DRAW_LEFT_OUT, "a quad list is reported");
      CHECK(ql->v->Close(ql) != S_OK, "and never drawn as triangles");
      ql->v->Release(ql);
    }
    if (qa) qa->v->Release(qa);
  }

  dh->v->Release(dh);
  buf->v->Release(buf);
  cl->v->Release(cl);
  alloc->v->Release(alloc);
  pso_as->v->Release(pso_as);
  rs->v->Release(rs);
  env_destroy(&e);
}

static void test_enhanced_texture_uav_layouts(void) {
  _Static_assert(D3D12_BARRIER_LAYOUT_UNDEFINED == UINT32_MAX &&
                 D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS == 3 && D3D12_BARRIER_LAYOUT_SHADER_RESOURCE == 6 &&
                 D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_UNORDERED_ACCESS == 20 && D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_SHADER_RESOURCE == 21 &&
                 D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_UNORDERED_ACCESS == 26 && D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_SHADER_RESOURCE == 27,
                 "console texture layouts");
  for (uint32_t layout = 0; layout <= 32; ++layout) {
    D3D12_TEXTURE_BARRIER b = {.LayoutAfter = layout};
    CHECK(gfxBarrierToUav(&b) == (layout == 3 || layout == 20 || layout == 26), "layout %u", layout);
    b.AccessAfter = D3D12_BARRIER_ACCESS_NO_ACCESS;
    CHECK(!gfxBarrierToUav(&b), "no access for layout %u", layout);
  }
  CHECK(gfxBarrierToUav(&(D3D12_TEXTURE_BARRIER){.AccessAfter = D3D12_BARRIER_ACCESS_UNORDERED_ACCESS}),
        "explicit UAV access with common layout");
}

// How the classes merge: RAR / COPY_ONLY / TEX_ONLY by AND, AFTER_WRITES by OR; an
// unclassified include (gfxBarrierInclude) counts as writing; stage bits are untouched.
static void test_barrier_cls(void) {
  ExecBarrier e = {.after = EXEC_STAGE_COMPUTE, .before = EXEC_STAGE_COMPUTE};
  gfxBarrierIncludeCls(&e, NULL, 0, EXEC_BARRIER_RAR | EXEC_BARRIER_COPY_ONLY);
  CHECK((e.after & (EXEC_BARRIER_RAR | EXEC_BARRIER_COPY_ONLY)) == (EXEC_BARRIER_RAR | EXEC_BARRIER_COPY_ONLY) &&
        !(e.after & (EXEC_BARRIER_AFTER_WRITES | EXEC_BARRIER_TEX_ONLY)) && (e.after & EXEC_STAGE_ALL) == EXEC_STAGE_COMPUTE,
        "r86_12 first include takes the record's classes (got 0x%x)", e.after);
  gfxBarrierIncludeCls(&e, NULL, 0, EXEC_BARRIER_RAR);
  CHECK((e.after & EXEC_BARRIER_RAR) && !(e.after & EXEC_BARRIER_COPY_ONLY), "r86_12 AND merge (got 0x%x)", e.after);
  gfxBarrierIncludeCls(&e, NULL, 0, EXEC_BARRIER_AFTER_WRITES);
  CHECK(!(e.after & EXEC_BARRIER_RAR) && (e.after & EXEC_BARRIER_AFTER_WRITES), "r86_12 OR merge (got 0x%x)", e.after);
  gfxBarrierIncludeCls(&e, NULL, 0, EXEC_BARRIER_RAR);
  CHECK(!(e.after & EXEC_BARRIER_RAR) && (e.after & EXEC_BARRIER_AFTER_WRITES), "r86_12 a write is never dropped (got 0x%x)", e.after);
  ExecBarrier u = {0};
  gfxBarrierInclude(&u, NULL, 0);
  CHECK((u.after & EXEC_BARRIER_AFTER_WRITES) && !(u.after & (EXEC_BARRIER_RAR | EXEC_BARRIER_COPY_ONLY)),
        "r86_12 unclassified include writes (got 0x%x)", u.after);
  CHECK(!(EXEC_BARRIER_FLAGS & EXEC_STAGE_ALL) && (EXEC_BARRIER_FLAGS & EXEC_BARRIER_TEX_ONLY) &&
        (EXEC_BARRIER_FLAGS & EXEC_BARRIER_RAR) && (EXEC_BARRIER_FLAGS & EXEC_BARRIER_COPY_ONLY) &&
        (EXEC_BARRIER_FLAGS & EXEC_BARRIER_AFTER_WRITES), "r86_12 flag mask");
}

// EXEC_BARRIER_EXPLICIT_ALIAS rides an ALIASING barrier through gfxBarrierInclude (same call) and mergeScope
// (pushBarrier), and nothing else sets it.
static void test_explicit_alias_flag(void) {
  ExecBarrier e = {0};
  // Neg: a buffer-less include is unknown scope only.
  gfxBarrierInclude(&e, NULL, 0);
  CHECK((e.after & EXEC_BARRIER_NEEDS_ALIAS) && !(e.after & EXEC_BARRIER_EXPLICIT_ALIAS), "null include: needs alias, not explicit");
  // A request already marked explicit keeps the mark through a fresh include (no pages yet) and a merge.
  ExecBarrier x = {.after = EXEC_BARRIER_EXPLICIT_ALIAS | EXEC_STAGE_COMPUTE, .before = EXEC_STAGE_COMPUTE};
  gfxBarrierInclude(&x, NULL, 0);
  CHECK(x.after & EXEC_BARRIER_EXPLICIT_ALIAS, "fresh include keeps the explicit mark");
  gfxBarrierInclude(&x, NULL, 0);
  CHECK((x.after & EXEC_BARRIER_EXPLICIT_ALIAS) && (x.after & EXEC_STAGE_COMPUTE), "merge keeps the explicit mark and stages");

  TestEnv env;
  CHECK(env_init(&env) == 1, "r85_4 env_init");
  if (!env.xs_dev) return;
  GfxXsDevice *dev = env.xs_dev;
  D3D12_COMMAND_QUEUE_DESC qd = { D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0 };
  ID3D12CommandQueue *queue = NULL;
  CHECK(dev->v->CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, (void **)&queue) == S_OK, "r85_4 queue");
  ID3D12CommandAllocator *alloc = NULL;
  GfxXsCommandList *cl = NULL;
  CHECK(dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void **)&alloc) == S_OK, "r85_4 alloc");
  CHECK(dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, NULL, &IID_ID3D12GraphicsCommandList6, (void **)&cl) == S_OK, "r85_4 cl");
  D3D12_HEAP_PROPERTIES hp_def = { 1, 0, 0, 0, 0 };
  D3D12_RESOURCE_DESC bdesc;
  memset(&bdesc, 0, sizeof bdesc);
  bdesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  bdesc.Width = 256; bdesc.Height = 1; bdesc.DepthOrArraySize = 1; bdesc.MipLevels = 1;
  bdesc.SampleDesc.Count = 1; bdesc.Layout = 1;
  ID3D12Resource *buf = NULL, *buf2 = NULL;
  CHECK(dev->v->CreateCommittedResource(dev, &hp_def, 0, &bdesc, 0, NULL, &IID_ID3D12Resource, (void **)&buf) == S_OK, "r85_4 buf");
  CHECK(dev->v->CreateCommittedResource(dev, &hp_def, 0, &bdesc, 0, NULL, &IID_ID3D12Resource, (void **)&buf2) == S_OK, "r85_4 buf2");
  // [0] a ranged UAV barrier: scoped, not explicit, with 1 exact bar_range.
  D3D12_RESOURCE_BARRIER uav = { .Type = D3D12_RESOURCE_BARRIER_TYPE_UAV, .UAV = { buf } };
  D3D12_RESOURCE_BARRIER uav2 = { .Type = D3D12_RESOURCE_BARRIER_TYPE_UAV, .UAV = { buf2 } };
  cl->v->ResourceBarrier(cl, 1, &uav);
  cl->v->CopyBufferRegion(cl, buf, 128, buf, 0, 64);
  // [1] ALIASING then a UAV in one call: gfxBarrierInclude merges into the aliasing request (range_n == 0).
  D3D12_RESOURCE_BARRIER pair[2] = { { .Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING, .Aliasing = { NULL, NULL } }, uav };
  cl->v->ResourceBarrier(cl, 2, pair);
  cl->v->CopyBufferRegion(cl, buf, 128, buf, 0, 64);
  // [2] a UAV in one call, then ALIASING in the next: pushBarrier's mergeScope ORs the request in (range_n == 0).
  cl->v->ResourceBarrier(cl, 1, &uav);
  D3D12_RESOURCE_BARRIER alias = { .Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING, .Aliasing = { NULL, NULL } };
  cl->v->ResourceBarrier(cl, 1, &alias);
  cl->v->CopyBufferRegion(cl, buf, 128, buf, 0, 64);
  // [3] Two disjoint buffers in two back-to-back coalesced UAV barriers preserve exact sub-ranges (no VA gap).
  cl->v->ResourceBarrier(cl, 1, &uav);
  cl->v->ResourceBarrier(cl, 1, &uav2);
  CHECK(cl->v->Close(cl) == S_OK, "r85_4 close");
  uint64_t t0 = mockLastTicket();
  void *lists[1] = { cl };
  queue->v->ExecuteCommandLists(queue, 1, lists);
  execDrain(env.exec);
  const ExecStream *st = mockStream(t0 + 1u);
  CHECK(st && st->nbarriers == 4u, "r85_4: 4 barriers (got %u)", st ? st->nbarriers : 0u);
  if (st && st->nbarriers == 4u) {
    CHECK(st->barriers[0].end_page > st->barriers[0].first_page && !(st->barriers[0].after & (EXEC_BARRIER_EXPLICIT_ALIAS | EXEC_BARRIER_NEEDS_ALIAS | EXEC_BARRIER_SL_TEX)),
          "r85_4: ranged UAV stays scoped and not explicit (0x%x)", st->barriers[0].after);
    CHECK(st->barriers[0].range_n == 1u, "r86_83a: single-buffer UAV has range_n==1");
    CHECK((st->barriers[0].before & EXEC_STAGE_COPY), "r85_4: R47 UAV barrier orders copies");
    CHECK((st->barriers[1].after & EXEC_BARRIER_EXPLICIT_ALIAS) && (st->barriers[1].after & EXEC_BARRIER_NEEDS_ALIAS) && !st->barriers[1].end_page && st->barriers[1].range_n == 0u,
          "r85_4: aliasing + UAV in one call stays explicit (0x%x)", st->barriers[1].after);
    CHECK((st->barriers[2].after & EXEC_BARRIER_EXPLICIT_ALIAS) && (st->barriers[2].after & EXEC_STAGE_ALL) == EXEC_STAGE_ALL && st->barriers[2].range_n == 0u,
          "r85_4: UAV then aliasing merges explicit (0x%x)", st->barriers[2].after);
    CHECK(st->barriers[3].range_n >= 1u && st->barriers[3].range_n <= 2u && st->bar_ranges &&
          st->barriers[3].range_off + st->barriers[3].range_n <= st->nbar_ranges,
          "r86_83a: coalesced 2-buffer UAV preserves exact bar_ranges (range_n=%u)", st->barriers[3].range_n);
  }
  buf2->v->Release(buf2);
  buf->v->Release(buf);
  cl->v->Release(cl);
  alloc->v->Release(alloc);
  queue->v->Release(queue);
  env_destroy(&env);
}

static void test_tbdr_barrier_coalesce_and_batch_submit(void) {
  TestEnv e;
  CHECK(env_init(&e) == 1, "tbdr env_init");
  if (!e.xs_dev) return;

  GfxXsDevice *dev = e.xs_dev;
  D3D12_COMMAND_QUEUE_DESC qd = { D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0 };
  ID3D12CommandQueue *queue = NULL;
  CHECK(dev->v->CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, (void **)&queue) == S_OK, "tbdr queue");

  ID3D12CommandAllocator *alloc = NULL;
  GfxXsCommandList *cl1 = NULL, *cl2 = NULL;
  CHECK(dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void **)&alloc) == S_OK, "tbdr alloc");
  CHECK(dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, NULL, &IID_ID3D12GraphicsCommandList6, (void **)&cl1) == S_OK, "tbdr cl1");

  D3D12_HEAP_PROPERTIES hp_def = { 1, 0, 0, 0, 0 };
  D3D12_RESOURCE_DESC bdesc;
  memset(&bdesc, 0, sizeof bdesc);
  bdesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  bdesc.Width = 256; bdesc.Height = 1; bdesc.DepthOrArraySize = 1; bdesc.MipLevels = 1;
  bdesc.SampleDesc.Count = 1; bdesc.Layout = 1;
  ID3D12Resource *buf = NULL;
  CHECK(dev->v->CreateCommittedResource(dev, &hp_def, 0, &bdesc, 0, NULL, &IID_ID3D12Resource, (void **)&buf) == S_OK, "tbdr buf");

  // 1. Back-to-back identical UAV barriers must coalesce into 1 EXEC_OP_BARRIER
  D3D12_RESOURCE_BARRIER uav1 = { .Type = D3D12_RESOURCE_BARRIER_TYPE_UAV, .UAV = { buf } };
  D3D12_RESOURCE_BARRIER uav2 = { .Type = D3D12_RESOURCE_BARRIER_TYPE_UAV, .UAV = { NULL } };
  cl1->v->ResourceBarrier(cl1, 1, &uav1);
  cl1->v->ResourceBarrier(cl1, 1, &uav2);
  cl1->v->ResourceBarrier(cl1, 1, &uav1);

  // 2. Disjoint cross-product barriers (PIXEL->COPY followed by COPY->GEOM) must not widen into one barrier.
  D3D12_RESOURCE_BARRIER pix_to_copy = { .Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
    .Transition = { buf, D3D12_REQ_SUBRESOURCE_ALL, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE } };
  D3D12_RESOURCE_BARRIER copy_to_idx = { .Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
    .Transition = { buf, D3D12_REQ_SUBRESOURCE_ALL, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDEX_BUFFER } };
  // Separate from UAV barrier with a CopyBufferRegion op so they are tested cleanly
  cl1->v->CopyBufferRegion(cl1, buf, 128, buf, 0, 64);
  cl1->v->ResourceBarrier(cl1, 1, &pix_to_copy);
  cl1->v->ResourceBarrier(cl1, 1, &copy_to_idx);

  // 3. Same-after union (COPY->GEOM followed by COPY->PIXEL) must coalesce into COPY->(GEOM|PIXEL)
  D3D12_RESOURCE_BARRIER copy_to_psr = { .Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
    .Transition = { buf, D3D12_REQ_SUBRESOURCE_ALL, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE } };
  cl1->v->ResourceBarrier(cl1, 1, &copy_to_psr);

  // 4. Reverse subsumption (COPY->(GEOM|PIXEL) followed by ALL->all) must coalesce into ALL->all
  D3D12_RESOURCE_BARRIER alias_all = { .Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING, .Aliasing = { NULL, NULL } };
  cl1->v->ResourceBarrier(cl1, 1, &alias_all);
  // 5. Subsumed barrier (ALL->all followed by UAV) stays 1 barrier (ALL->all)
  cl1->v->ResourceBarrier(cl1, 1, &uav1);
  CHECK(cl1->v->Close(cl1) == S_OK, "tbdr cl1 close");

  // Second list in the same ExecuteCommandLists(2, lists) batch
  CHECK(dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, NULL, &IID_ID3D12GraphicsCommandList6, (void **)&cl2) == S_OK, "tbdr cl2");
  cl2->v->CopyBufferRegion(cl2, buf, 128, buf, 0, 64);
  D3D12_RESOURCE_BARRIER war = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
    .Transition = {buf, D3D12_REQ_SUBRESOURCE_ALL, D3D12_RESOURCE_STATE_INDEX_BUFFER, D3D12_RESOURCE_STATE_COPY_DEST}};
  cl2->v->ResourceBarrier(cl2, 1, &war);
  CHECK(cl2->v->Close(cl2) == S_OK, "tbdr cl2 close");

  uint64_t t_before = mockLastTicket();
  void *lists[2] = { cl1, cl2 };
  queue->v->ExecuteCommandLists(queue, 2, lists);
  execDrain(e.exec);
  CHECK(mockLastTicket() == t_before + 2u, "expected 2 submitted streams in batch, got %llu", (unsigned long long)(mockLastTicket() - t_before));

  const ExecStream *st2 = mockStream(t_before + 2u);
  CHECK(st2 && st2->nbarriers == 1 && st2->barriers[0].end_page > st2->barriers[0].first_page &&
        st2->barriers[0].after == (EXEC_STAGE_GEOMETRY | EXEC_BARRIER_BUFFER_ONLY | EXEC_BARRIER_WAR_ONLY |
                                   EXEC_BARRIER_AFTER_WRITES),   // The after state writes
        "read to write carries the buffer span");
  const ExecStream *st1 = mockStream(t_before + 1u);
  CHECK(st1 != NULL, "tbdr st1 stream");
  if (st1) {
    // Expected barriers in cl1:
    //  [0] coalesced UAV (3 identical -> 1)
    //  [1] PIXEL -> COPY (kept separate from COPY -> GEOM)
    //  [2] all -> all (COPY->GEOM + COPY->PIXEL + ALIASING(ALL->all) + UAV(subsumed) -> 1)
    CHECK(st1->nbarriers == 3u, "expected 3 coalesced barriers in cl1, got %u", st1->nbarriers);
    if (st1->nbarriers == 3u) {
      CHECK(st1->barriers[0].after & EXEC_BARRIER_NEEDS_ALIAS, "global UAV survives coalescing");
      // A global UAV barrier is unknown scope, not an explicit alias or SL texture, and has range_n==0.
      CHECK(!(st1->barriers[0].after & (EXEC_BARRIER_EXPLICIT_ALIAS | EXEC_BARRIER_SL_TEX)), "global UAV is not explicit alias or SL_TEX");
      CHECK(st1->barriers[0].range_n == 0u, "global UAV falls back to range_n==0");
      CHECK(!(st1->barriers[1].after & (EXEC_BARRIER_EXPLICIT_ALIAS | EXEC_BARRIER_SL_TEX)), "transition is not explicit alias or SL_TEX");
      CHECK(st1->barriers[1].range_n == 1u && st1->bar_ranges &&
            st1->bar_ranges[st1->barriers[1].range_off].first_page == st1->barriers[1].first_page &&
            st1->bar_ranges[st1->barriers[1].range_off].end_page == st1->barriers[1].end_page,
            "scoped transition records exact bar_ranges entry");
      CHECK(!st1->barriers[0].end_page && !(st1->barriers[0].after & EXEC_BARRIER_BUFFER_ONLY),
            "global UAV has no resource proof");
      CHECK(st1->barriers[1].after == (EXEC_STAGE_PIXEL | EXEC_BARRIER_BUFFER_ONLY) && st1->barriers[1].before == EXEC_STAGE_COPY,
            "barrier[1] must stay exact PIXEL->COPY (got 0x%x->0x%x)", st1->barriers[1].after, st1->barriers[1].before);
      // The ALIASING request survives coalescing with the transitions before it and the UAV after it.
      CHECK(st1->barriers[2].after == (EXEC_STAGE_ALL | EXEC_BARRIER_NEEDS_ALIAS | EXEC_BARRIER_EXPLICIT_ALIAS |
                                       EXEC_BARRIER_AFTER_WRITES) &&   // ALIASING / UAV records write
            st1->barriers[2].before == EXEC_STAGE_ALL && st1->barriers[2].range_n == 0u,
            "barrier[2] must supersede to ALL->ALL (got 0x%x->0x%x)", st1->barriers[2].after, st1->barriers[2].before);
    }
  }

  buf->v->Release(buf);
  cl2->v->Release(cl2);
  cl1->v->Release(cl1);
  alloc->v->Release(alloc);
  queue->v->Release(queue);
  env_destroy(&e);
}

// WAIT_READS: compute wrote X, pixel work may read it, then compute may. The second barrier goes from reader to reader; it has to reach the
// executor, or the next compute job starts without waiting for the first. With 0 there is no op, only a record that is looked at.
extern uint32_t g_xn_wait_chain, g_xn_wait_reads;
static void test_readers_change_records(void) {
  const uint32_t chain0 = g_xn_wait_chain, reads0 = g_xn_wait_reads;
  TestEnv e;
  CHECK(env_init(&e) == 1, "readers env_init");
  if (!e.xs_dev) return;
  GfxXsDevice *dev = e.xs_dev;
  D3D12_COMMAND_QUEUE_DESC qd = { D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0 };
  ID3D12CommandQueue *queue = NULL;
  ID3D12CommandAllocator *alloc = NULL;
  CHECK(dev->v->CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, (void **)&queue) == S_OK, "readers queue");
  CHECK(dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void **)&alloc) == S_OK, "readers alloc");
  D3D12_HEAP_PROPERTIES hp_def = { 1, 0, 0, 0, 0 };
  D3D12_RESOURCE_DESC bdesc;
  memset(&bdesc, 0, sizeof bdesc);
  bdesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  bdesc.Width = 256; bdesc.Height = 1; bdesc.DepthOrArraySize = 1; bdesc.MipLevels = 1;
  bdesc.SampleDesc.Count = 1; bdesc.Layout = 1;
  ID3D12Resource *buf = NULL;
  CHECK(dev->v->CreateCommittedResource(dev, &hp_def, 0, &bdesc, 0, NULL, &IID_ID3D12Resource, (void **)&buf) == S_OK, "readers buf");
  const D3D12_RESOURCE_BARRIER to_pixel = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
    .Transition = {buf, D3D12_REQ_SUBRESOURCE_ALL, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE}};
  const D3D12_RESOURCE_BARRIER to_others = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
    .Transition = {buf, D3D12_REQ_SUBRESOURCE_ALL, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE}};
  for (uint32_t k = 0; k < 6; k++) {   // both styles of barrier; WAIT_READS 0, 1, and vertex work as the only new reader
    const int enhanced = (int)(k & 1u), vertex = k >= 4u;
    g_xn_wait_chain = 2u; g_xn_wait_reads = k >= 2u;
    GfxXsCommandList *cl = NULL;
    CHECK(dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, NULL, &IID_ID3D12GraphicsCommandList6, (void **)&cl) == S_OK, "readers cl");
    if (!cl) break;
    cl->v->CopyBufferRegion(cl, buf, 128, buf, 0, 64);
    cl->v->ResourceBarrier(cl, 1, &to_pixel);
    if (vertex || enhanced) {
      void *inner = gfxXsUnwrap(cl, GFX_XS_KIND_LIST), *res = gfxXsUnwrap(buf, GFX_XS_KIND_RESOURCE);
      gfxListBarrierCall(inner);
      gfxListReadersChange(inner, res ? res : buf, EXEC_STAGE_PIXEL, vertex ? EXEC_STAGE_GEOMETRY : EXEC_STAGE_GEOMETRY | EXEC_STAGE_COMPUTE);
    } else cl->v->ResourceBarrier(cl, 1, &to_others);
    cl->v->CopyBufferRegion(cl, buf, 128, buf, 0, 64);
    CHECK(cl->v->Close(cl) == S_OK, "readers close %u", k);
    const uint64_t t0 = mockLastTicket();
    void *lists[1] = { cl };
    queue->v->ExecuteCommandLists(queue, 1, lists);
    execDrain(e.exec);
    const ExecStream *st = mockStream(t0 + 1u);
    CHECK(st != NULL, "readers stream %u", k);
    uint32_t ops = 0, chained = 0, looks = 0;
    for (uint32_t i = 0; st && i < st->nops; i++) if (st->ops[i].op == EXEC_OP_BARRIER) {
      const ExecBarrier *b = &st->barriers[st->ops[i].at];
      ops++;
      if (b->after & EXEC_BARRIER_CHAIN_ONLY) {
        chained++;
        CHECK((b->after & EXEC_STAGE_ALL) == EXEC_STAGE_PIXEL && b->before == EXEC_STAGE_COMPUTE && !(b->after & EXEC_BARRIER_LOOK_ONLY) && b->end_page > b->first_page,
              "readers %u: from pixel to compute only (%#x -> %#x)", k, b->after, b->before);
      }
    }
    for (uint32_t i = 0; st && i < st->nbarriers; i++) if (st->barriers[i].after & EXEC_BARRIER_LOOK_ONLY) {
      looks++;
      CHECK(st->barriers[i].before == EXEC_STAGE_COMPUTE && st->barriers[i].range_off == 0u && st->barriers[i].range_n == 1u, "readers %u: the look stands behind one copy", k);
    }
    CHECK(ops == (k == 2u || k == 3u ? 2u : 1u) && chained == ops - 1u, "readers %u: %u barrier ops, %u of them from reader to reader", k, ops, chained);
    CHECK(looks == (k < 2u ? 1u : 0u), "readers %u: %u looks", k, looks);
    cl->v->Release(cl);
  }
  g_xn_wait_chain = chain0; g_xn_wait_reads = reads0;
  buf->v->Release(buf);
  alloc->v->Release(alloc);
  queue->v->Release(queue);
  env_destroy(&e);
}

typedef struct {
  uint64_t pool_va;
  uint64_t page_size;
  uint32_t pool_pages;
  uint32_t submit_calls;
  uint32_t last_n;
  uint64_t last_vas[16];
  uint32_t last_pgs[16];
  uint32_t log_calls;
  char last_log[256];
} F13MockCtx;

static int f13_read_guest(void *vctx, uint64_t va, void *dst, size_t len) {
  (void)vctx;
  if (!va) return -1;
  memcpy(dst, (const void *)(uintptr_t)va, len);
  return 0;
}
static uint32_t f13_page_at(void *vctx, uint64_t pool_va) {
  F13MockCtx *m = (F13MockCtx *)vctx;
  if (pool_va < m->pool_va || ((pool_va - m->pool_va) % m->page_size) != 0) return UINT32_MAX;
  uint64_t idx = (pool_va - m->pool_va) / m->page_size;
  if (idx >= m->pool_pages) return UINT32_MAX;
  return (uint32_t)(10u + idx);
}
static int f13_submit_scatter(void *vctx, const uint64_t *vas, const uint32_t *pgs, uint32_t n) {
  F13MockCtx *m = (F13MockCtx *)vctx;
  m->submit_calls++;
  m->last_n = n;
  for (uint32_t i = 0; i < n && i < 16u; i++) {
    m->last_vas[i] = vas[i];
    m->last_pgs[i] = pgs[i];
  }
  return 0;
}
static void f13_log_msg(void *vctx, const char *msg) {
  F13MockCtx *m = (F13MockCtx *)vctx;
  m->log_calls++;
  snprintf(m->last_log, sizeof m->last_log, "%s", msg ? msg : "");
}

static void test_f13_copy_page_mappings_batch_flags(int neg_only) {
  const uint64_t kPage = 65536ull;
  const uint32_t kNone = UINT32_MAX;
  const uint64_t kPoolVa = 0x10000000ull;
  const uint64_t kDstVa  = 0x20000000ull;

  GfxPageMapRange ranges[4] = {
    { .kind = 0u, .start = 0u, .count = 2u }, // copy pages 10, 11
    { .kind = 3u, .start = 0u, .count = 1u }, // skip 1 page
    { .kind = 2u, .start = 0u, .count = 1u }, // unmap 1 page (kNone)
    { .kind = 1u, .start = 2u, .count = 2u }, // reuse single page 12 twice
  };
  GfxPageMapBatch batch = {
    .destination = kDstVa,
    .count = 4u,
    ._pad = 0u,
    .ranges_va = (uint64_t)(uintptr_t)ranges,
  };

  F13MockCtx m;
  memset(&m, 0, sizeof m);
  m.pool_va = kPoolVa;
  m.page_size = kPage;
  m.pool_pages = 8u;
  GfxPageMapOps ops = {
    .ctx = &m,
    .read_guest = f13_read_guest,
    .page_at = f13_page_at,
    .submit_scatter = f13_submit_scatter,
    .log_msg = f13_log_msg,
  };
  GfxPageMapCounters ctr;
  memset(&ctr, 0, sizeof ctr);

  uint32_t mapped = 99u;
  uint64_t first_va = 99u;
  uint32_t first_pg = 99u;

  if (neg_only) {
    // flag 2 (2 MiB page mapping) must fail with E_NOTIMPL, count in refused_2mb, log the flag's name, and never submit a mapping of 64 KiB pages.
    HRESULT hr2 = gfxCopyPageMappingsBatch(1u, (uint64_t)(uintptr_t)&batch, kPoolVa, 8u,
                                           GFX_PAGE_MAP_FLAG_2MB_PAGES, kPage, kNone,
                                           &ctr, &ops, &mapped, &first_va, &first_pg);
    CHECK(hr2 == E_NOTIMPL, "F13 neg: flag=2 expected E_NOTIMPL, got 0x%x", (unsigned)hr2);
    CHECK(m.submit_calls == 0u && mapped == 0u, "F13 neg: flag=2 must submit 0 pages (got calls=%u mapped=%u)", m.submit_calls, mapped);
    CHECK(atomic_load(&ctr.refused_2mb) == 1u, "F13 neg: refused_2mb expected 1, got %llu", (unsigned long long)atomic_load(&ctr.refused_2mb));
    CHECK(strstr(m.last_log, "D3D12XBOX_PAGE_MAPPING_FLAG_2MB_PAGES") != NULL,
          "F13 neg: refusal log missing flag name (%s)", m.last_log);

    // Combined unknown bit + 2MB flag must count both and still refuse with E_NOTIMPL
    HRESULT hr_cu = gfxCopyPageMappingsBatch(1u, (uint64_t)(uintptr_t)&batch, kPoolVa, 8u,
                                             0x80000000u | GFX_PAGE_MAP_FLAG_2MB_PAGES, kPage, kNone,
                                             &ctr, &ops, &mapped, &first_va, &first_pg);
    CHECK(hr_cu == E_NOTIMPL, "F13 neg: unknown|2MB expected E_NOTIMPL, got 0x%x", (unsigned)hr_cu);
    CHECK(m.submit_calls == 0u, "F13 neg: unknown|2MB must not submit");
    CHECK(atomic_load(&ctr.refused_2mb) == 2u && atomic_load(&ctr.unknown_flags) == 1u,
          "F13 neg: expected refused_2mb=2 unknown_flags=1");

    // NULL ops -> E_INVALIDARG
    CHECK(gfxCopyPageMappingsBatch(1u, (uint64_t)(uintptr_t)&batch, kPoolVa, 8u,
                                   0u, kPage, kNone, &ctr, NULL, NULL, NULL, NULL) == E_INVALIDARG,
          "F13 neg: NULL ops must return E_INVALIDARG");
    return;
  }

  // 1. Flag 0 (none): same batch succeeds and maps exact 5 pages (skipping index 2)
  HRESULT hr0 = gfxCopyPageMappingsBatch(1u, (uint64_t)(uintptr_t)&batch, kPoolVa, 8u,
                                         GFX_PAGE_MAP_FLAG_NONE, kPage, kNone,
                                         &ctr, &ops, &mapped, &first_va, &first_pg);
  CHECK(hr0 == S_OK, "F13 flag=0 expected S_OK, got 0x%x", (unsigned)hr0);
  CHECK(m.submit_calls == 1u && m.last_n == 5u && mapped == 5u,
        "F13 flag=0 expected 5 mapped pages, got submit=%u n=%u mapped=%u", m.submit_calls, m.last_n, mapped);
  CHECK(first_va == kDstVa && first_pg == 10u, "F13 flag=0 first_va/pg mismatch");
  CHECK(m.last_vas[0] == kDstVa + 0 * kPage && m.last_pgs[0] == 10u, "F13 page[0]");
  CHECK(m.last_vas[1] == kDstVa + 1 * kPage && m.last_pgs[1] == 11u, "F13 page[1]");
  CHECK(m.last_vas[2] == kDstVa + 3 * kPage && m.last_pgs[2] == kNone, "F13 page[2] unmap after skip");
  CHECK(m.last_vas[3] == kDstVa + 4 * kPage && m.last_pgs[3] == 12u, "F13 page[3] reuse");
  CHECK(m.last_vas[4] == kDstVa + 5 * kPage && m.last_pgs[4] == 12u, "F13 page[4] reuse");
  CHECK(atomic_load(&ctr.calls) == 1u && atomic_load(&ctr.flag_none) == 1u &&
        atomic_load(&ctr.no_hazard) == 0u && atomic_load(&ctr.refused_2mb) == 0u &&
        atomic_load(&ctr.unknown_flags) == 0u && atomic_load(&ctr.skip_ranges) == 1u,
        "F13 flag=0 counter mismatch");

  // 2. Flag 2 (2MB_PAGES): exact same batch refused by name with E_NOTIMPL, 0 submissions
  m.last_log[0] = '\0';
  HRESULT hr2 = gfxCopyPageMappingsBatch(1u, (uint64_t)(uintptr_t)&batch, kPoolVa, 8u,
                                         GFX_PAGE_MAP_FLAG_2MB_PAGES, kPage, kNone,
                                         &ctr, &ops, &mapped, &first_va, &first_pg);
  CHECK(hr2 == E_NOTIMPL, "F13 flag=2 expected E_NOTIMPL, got 0x%x", (unsigned)hr2);
  CHECK(m.submit_calls == 1u && mapped == 0u, "F13 flag=2 must not submit");
  CHECK(atomic_load(&ctr.calls) == 2u && atomic_load(&ctr.refused_2mb) == 1u &&
        atomic_load(&ctr.flag_none) == 1u && atomic_load(&ctr.no_hazard) == 0u &&
        atomic_load(&ctr.unknown_flags) == 0u,
        "F13 flag=2 counter mismatch");
  CHECK(strstr(m.last_log, "D3D12XBOX_PAGE_MAPPING_FLAG_2MB_PAGES") != NULL,
        "F13 flag=2 refusal log missing flag name (%s)", m.last_log);

  // 3. Flag 1 (NO_HAZARD): counted and honoured -> S_OK
  HRESULT hr1 = gfxCopyPageMappingsBatch(1u, (uint64_t)(uintptr_t)&batch, kPoolVa, 8u,
                                         GFX_PAGE_MAP_FLAG_NO_HAZARD, kPage, kNone,
                                         &ctr, &ops, &mapped, &first_va, &first_pg);
  CHECK(hr1 == S_OK && m.submit_calls == 2u && mapped == 5u, "F13 flag=1 expected S_OK");
  CHECK(atomic_load(&ctr.no_hazard) == 1u && atomic_load(&ctr.refused_2mb) == 1u,
        "F13 flag=1 counter mismatch");

  // 4. Flag 3 (NO_HAZARD | 2MB_PAGES): counts both and refuses with E_NOTIMPL
  m.last_log[0] = '\0';
  HRESULT hr3 = gfxCopyPageMappingsBatch(1u, (uint64_t)(uintptr_t)&batch, kPoolVa, 8u,
                                         GFX_PAGE_MAP_FLAG_NO_HAZARD | GFX_PAGE_MAP_FLAG_2MB_PAGES,
                                         kPage, kNone, &ctr, &ops, &mapped, &first_va, &first_pg);
  CHECK(hr3 == E_NOTIMPL && m.submit_calls == 2u && mapped == 0u, "F13 flag=3 expected E_NOTIMPL");
  CHECK(atomic_load(&ctr.no_hazard) == 2u && atomic_load(&ctr.refused_2mb) == 2u,
        "F13 flag=3 counter mismatch");
  CHECK(strstr(m.last_log, "D3D12XBOX_PAGE_MAPPING_FLAG_2MB_PAGES") != NULL,
        "F13 flag=3 refusal log missing flag name");

  // 5. Unknown bit (0x10): counted in unknown_flags, logged, still honours valid 64 KiB mapping
  m.last_log[0] = '\0';
  HRESULT hru = gfxCopyPageMappingsBatch(1u, (uint64_t)(uintptr_t)&batch, kPoolVa, 8u,
                                         0x10u, kPage, kNone, &ctr, &ops, &mapped, &first_va, &first_pg);
  CHECK(hru == S_OK && m.submit_calls == 3u && mapped == 5u, "F13 unknown=0x10 expected S_OK");
  CHECK(atomic_load(&ctr.unknown_flags) == 1u && strstr(m.last_log, "unknown_flags=0x10") != NULL,
        "F13 unknown=0x10 counter/log mismatch (%s)", m.last_log);

  // 6. Empty batch (count=0) with flag=2 must still refuse with E_NOTIMPL; count=0 with flag=0 -> S_OK
  HRESULT hre2 = gfxCopyPageMappingsBatch(0u, 0ull, 0ull, 0u, GFX_PAGE_MAP_FLAG_2MB_PAGES,
                                          kPage, kNone, &ctr, &ops, &mapped, NULL, NULL);
  CHECK(hre2 == E_NOTIMPL && atomic_load(&ctr.refused_2mb) == 3u, "F13 empty+2MB must refuse");
  HRESULT hre0 = gfxCopyPageMappingsBatch(0u, 0ull, 0ull, 0u, GFX_PAGE_MAP_FLAG_NONE,
                                          kPage, kNone, &ctr, &ops, &mapped, NULL, NULL);
  CHECK(hre0 == S_OK && atomic_load(&ctr.flag_none) == 2u, "F13 empty+0 expected S_OK");
}

static void test_f12a_pacing_measurement(int neg_only) {
  GfxPacingTable t;
  memset(&t, 0, sizeof t);

  if (neg_only) {
    // Negative controls: unknown flag bits must always increment unknown_flags.
    (void)gfxPacingRecordSetInterval(&t, 33333u, 3u, 0x80u, 1u);
    (void)gfxPacingRecordScheduleEvent(&t, 99u, 0u, 0u, 0u, 0x10u);
    (void)gfxPacingRecordWaitEvent(&t, GFX_FRAME_EVENT_ORIGIN, 0u, 0u, 0u, 0x40u, 1u);
    (void)gfxPacingRecordPresentX(&t, 0x20u, 1u, 0u, NULL, 0x4u, 0u, 0u, 1u);
    CHECK(atomic_load(&t.total_calls) == 4u, "F12a neg: total_calls expected 4");
    CHECK(atomic_load(&t.unknown_flags) == 4u, "F12a neg: unknown_flags expected 4, got %llu",
          (unsigned long long)atomic_load(&t.unknown_flags));
    CHECK(atomic_load(&t.unknown_event_types) == 1u, "F12a neg: unknown_event_types expected 1");
    // Text log cap must stop after 100 calls even when more calls arrive.
    int logged_cnt = 4; // the 4 calls above already logged
    for (int i = 0; i < 120; i++) {
      logged_cnt += gfxPacingRecordWaitEvent(&t, GFX_FRAME_EVENT_ORIGIN, 0u, 0u, 0u, 0u, 1u);
    }
    CHECK(logged_cnt == (int)GFX_PACING_TEXT_LOG_CAP, "F12a neg: text log cap expected 100, got %d", logged_cnt);
    CHECK(atomic_load(&t.total_calls) == 124u, "F12a neg: total_calls expected 124");
    return;
  }

  // Feed every pacing call & argument tuple on a fake device table.
  int log_hits = 0;
  for (int i = 0; i < 3; i++) {
    log_hits += gfxPacingRecordSetInterval(&t, 33333u, 3u, 0u, 1u);
  }
  log_hits += gfxPacingRecordSetInterval(&t, 16667u, 2u, GFX_FRAME_INTERVAL_FLAG_60FPS_PLUS, 1u);
  log_hits += gfxPacingRecordSetInterval(&t, 33333u, 3u, 0x80u, 0u); // unknown flag

  log_hits += gfxPacingRecordScheduleEvent(&t, GFX_FRAME_EVENT_ORIGIN, 0u, 0u, 0u, 0u);
  log_hits += gfxPacingRecordScheduleEvent(&t, GFX_FRAME_EVENT_ORIGIN, 0u, 0u, 0u, 0u);
  log_hits += gfxPacingRecordScheduleEvent(&t, GFX_FRAME_EVENT_DISPLAY_FLIP, 500u, 1u, 2u, GFX_SCHED_EVENT_FLAG_DISABLE_SIGNAL);

  log_hits += gfxPacingRecordWaitEvent(&t, GFX_FRAME_EVENT_ORIGIN, 0u, 0u, 0u, GFX_WAIT_EVENT_FLAG_PROC_ON_TIMEOUT, 1u);
  log_hits += gfxPacingRecordWaitEvent(&t, GFX_FRAME_EVENT_ORIGIN, 0xFFFFFFFFu, 1u, 1u, GFX_WAIT_EVENT_FLAG_WAIT_ALL, 1u);
  log_hits += gfxPacingRecordWaitEvent(&t, GFX_FRAME_EVENT_DISPLAY_FLIP, 16u, 0u, 0u, 0x40u, 0u); // unknown flag

  const int32_t rect[4] = {10, 20, 1920, 1080};
  log_hits += gfxPacingRecordPresentX(&t, 0u, 1u, 0u, NULL, 0u, 0u, 0u, 1u);
  log_hits += gfxPacingRecordPresentX(&t, GFX_PRESENT_FLAG_IMMEDIATE | GFX_PRESENT_FLAG_DO_NOT_WAIT,
                                      2u, 1u, rect, 0u, 12u, 2u, 1u);
  log_hits += gfxPacingRecordPresentX(&t, 0x20u, 1u, 0u, NULL, 0x4u, 0u, 0u, 1u); // unknown flags

  CHECK(log_hits == 14, "F12a: first 14 calls should allow text log (got %d)", log_hits);
  CHECK(atomic_load(&t.total_calls) == 14u, "F12a: total_calls expected 14");
  CHECK(atomic_load(&t.unknown_flags) == 3u, "F12a: unknown_flags expected 3, got %llu",
        (unsigned long long)atomic_load(&t.unknown_flags));
  CHECK(atomic_load(&t.present_immediate) == 1u && atomic_load(&t.present_do_not_wait) == 1u &&
        atomic_load(&t.present_src_rect_calls) == 1u, "F12a: PresentX summary counters mismatch");
  CHECK(atomic_load(&t.sample_src_rect_seen) == 2u &&
        t.sample_src_rect[0] == 10 && t.sample_src_rect[1] == 20 &&
        t.sample_src_rect[2] == 1920 && t.sample_src_rect[3] == 1080,
        "F12a: sample_src_rect mismatch");

  // Push past 100 calls to confirm text log cap stops while counter still increments.
  for (int i = 0; i < 110; i++) {
    log_hits += gfxPacingRecordPresentX(&t, 0u, 1u, 0u, NULL, 0u, 0u, 0u, 1u);
  }
  CHECK(log_hits == (int)GFX_PACING_TEXT_LOG_CAP, "F12a: text log cap expected 100, got %d", log_hits);
}

static void test_t2_console_state_and_split_barriers(int neg_only) {
  GfxConsoleStateCounters cs;
  GfxSplitBarrierTracker tr;
  memset(&cs, 0, sizeof cs);
  memset(&tr, 0, sizeof tr);

  if (neg_only) {
    // Non-default / unknown console states must never be silently ignored.
    gfxConsoleNoteResetX(&cs, 0x100u);
    gfxConsoleNoteSampleMaskX(&cs, 0x0F0Full);
    gfxConsoleNoteShadingRate(&cs, 0u, 1u, 0u); // combiner override even when base=1x1
    gfxConsoleNoteClearRtvNumRects(&cs, 0xFFFFFFFFu);
    gfxSplitBarrierBegin(&tr, &cs, 0x1000ull, 0);
    gfxSplitBarrierCloseList(&tr, &cs, 0x1000ull);
    gfxSplitBarrierEnd(&tr, &cs, 0x2000ull, 0);
    CHECK(atomic_load(&cs.resetx_unknown_flags) == 1u, "T2 neg: ResetX unknown flag missed");
    CHECK(atomic_load(&cs.om_sample_mask_non_all_ones) == 1u, "T2 neg: OMSetSampleMaskX != ~0 missed");
    CHECK(atomic_load(&cs.rs_shading_rate_non_1x1) == 1u, "T2 neg: RSSetShadingRate combiner missed");
    CHECK(atomic_load(&cs.clear_rtv_numrects_all_ones) == 1u, "T2 neg: ClearRTV 0xFFFFFFFF missed");
    CHECK(atomic_load(&cs.split_legacy_cross_list_begins) == 1u &&
          atomic_load(&cs.split_legacy_cross_list_ends) == 1u &&
          atomic_load(&cs.split_legacy_same_list_pairs) == 0u,
          "T2 neg: cross-list split barrier mismatch");
    return;
  }

  // Zero-hit paths must not increment non-default counters.
  gfxConsoleNoteResetX(&cs, 0u);
  gfxConsoleNoteSampleMaskX(&cs, UINT64_MAX);
  gfxConsoleNoteShadingRate(&cs, 0u, 0u, 0u);
  gfxConsoleNoteShadingRateImage(&cs, 0ull);
  gfxConsoleNoteClearRtvNumRects(&cs, 0u);
  gfxConsoleNoteClearRtvNumRects(&cs, 4u);
  gfxConsoleNoteQueueFlags(&cs, 3u, 0u);
  gfxConsoleNoteCopyCmdFlags(&cs, 0u);
  gfxSplitBarrierCloseList(&tr, &cs, 0x1000ull);
  CHECK(atomic_load(&cs.resetx_nonzero_flags) == 0u &&
        atomic_load(&cs.om_sample_mask_non_all_ones) == 0u &&
        atomic_load(&cs.rs_shading_rate_non_1x1) == 0u &&
        atomic_load(&cs.rs_shading_rate_image_non_null) == 0u &&
        atomic_load(&cs.clear_rtv_numrects_all_ones) == 0u &&
        atomic_load(&cs.copy_queue_nonzero_flags) == 0u &&
        atomic_load(&cs.copy_cmd_nonzero_flags) == 0u &&
        atomic_load(&cs.split_legacy_cross_list_begins) == 0u,
        "T2: zero-hit paths incremented non-default counters");

  // Non-default hits
  gfxConsoleNoteResetX(&cs, GFX_RESETX_FLAG_MINIMAL_STATE | GFX_RESETX_FLAG_DONT_SYNC_ON_CLEAR);
  gfxConsoleNoteResetX(&cs, GFX_RESETX_FLAG_DONT_SYNC_ON_COPY | GFX_RESETX_FLAG_HIGH_PREC_GUARDBAND | 0x40u);
  gfxConsoleNoteDriverHint(&cs, 0, 7u, 99u);
  gfxConsoleNoteDriverHint(&cs, 1, 8u, 123u);
  CHECK(gfxQuadCoverage(UINT64_MAX) == 15 && gfxQuadCoverage(0x0000ffffffff0000ull) == 6 &&
        gfxQuadCoverage(0xffffff00ffffffffull) == 11 && gfxQuadCoverage(0xffff0000ffffffffull) == 11 &&
        gfxQuadCoverage(0xfffefffefffefffeull) == 0, "2x2 coverage uses only sample zero in row-major order");
  for (uint32_t k = 0; k < 4; k++)
    CHECK(gfxQuadCoverage(1ull << (16u * k)) == (1u << k), "one-hot coverage %u", k);
  gfxConsoleNoteSampleMaskX(&cs, 0xFFFFFFFFull);
  gfxConsoleNoteSampleMaskX(&cs, 0x5555ull);
  gfxConsoleNoteShadingRate(&cs, 5u, 0u, 0u); // 2x2
  gfxConsoleNoteShadingRateImage(&cs, 0x12340000ull);
  gfxConsoleNoteClearRtvNumRects(&cs, 0xFFFFFFFFu);
  gfxConsoleNoteQueueFlags(&cs, 0u, 1u);
  gfxConsoleNoteQueueFlags(&cs, 3u, 0x04000001u);
  gfxConsoleNoteCopyCmdFlags(&cs, 0x60u);

  CHECK(atomic_load(&cs.resetx_calls) == 3u && atomic_load(&cs.resetx_nonzero_flags) == 2u &&
        atomic_load(&cs.resetx_flag_minimal) == 1u && atomic_load(&cs.resetx_flag_dont_sync_clear) == 1u &&
        atomic_load(&cs.resetx_flag_dont_sync_copy) == 1u && atomic_load(&cs.resetx_flag_guardband) == 1u &&
        atomic_load(&cs.resetx_unknown_flags) == 1u && atomic_load(&cs.resetx_flags_or) == 0x4Fu,
        "T2: ResetX counters mismatch");
  CHECK(atomic_load(&cs.driver_hint_list_calls) == 1u && atomic_load(&cs.driver_hint_dev_calls) == 1u &&
        atomic_load(&cs.driver_hint_last_feature) == 8u && atomic_load(&cs.driver_hint_last_value) == 123u,
        "T2: DriverHintX counters mismatch");
  CHECK(atomic_load(&cs.om_sample_mask_calls) == 3u && atomic_load(&cs.om_sample_mask_non_all_ones) == 2u &&
        atomic_load(&cs.om_sample_mask_low32_all_ones) == 1u && atomic_load(&cs.om_sample_mask_last_non_all) == 0x5555ull,
        "T2: OMSetSampleMaskX counters mismatch");
  CHECK(atomic_load(&cs.rs_shading_rate_calls) == 2u && atomic_load(&cs.rs_shading_rate_non_1x1) == 1u &&
        atomic_load(&cs.rs_shading_rate_image_calls) == 2u && atomic_load(&cs.rs_shading_rate_image_non_null) == 1u,
        "T2: RSSetShadingRate counters mismatch");
  CHECK(atomic_load(&cs.clear_rtv_numrects_all_ones) == 1u, "T2: ClearRTV 0xFFFFFFFF mismatch");
  CHECK(atomic_load(&cs.copy_queue_creates) == 2u && atomic_load(&cs.copy_queue_nonzero_flags) == 1u &&
        atomic_load(&cs.copy_queue_flags_or) == 0x04000001u && atomic_load(&cs.any_queue_nonzero_flags) == 2u &&
        atomic_load(&cs.copy_cmd_nonzero_flags) == 1u && atomic_load(&cs.copy_cmd_flags_or) == 0x60u,
        "T2: copy flags counters mismatch");

  // Split barriers: same-list + cross-list for both legacy and enhanced
  gfxSplitBarrierBegin(&tr, &cs, 0xA000ull, 0);
  gfxSplitBarrierEnd(&tr, &cs, 0xA000ull, 0);   // same-list legacy pair
  gfxSplitBarrierBegin(&tr, &cs, 0xA000ull, 0); // left open at Close -> cross-list begin
  gfxSplitBarrierCloseList(&tr, &cs, 0xA000ull);
  gfxSplitBarrierCloseList(&tr, &cs, 0xA000ull); // idempotent second close (must not double-count)
  gfxSplitBarrierEnd(&tr, &cs, 0xB000ull, 0);   // cross-list end

  gfxSplitBarrierBegin(&tr, &cs, 0xC000ull, 1);
  gfxSplitBarrierBegin(&tr, &cs, 0xC000ull, 1);
  gfxSplitBarrierEnd(&tr, &cs, 0xC000ull, 1);   // 1 same-list enhanced pair, 1 left open
  gfxSplitBarrierCloseList(&tr, &cs, 0xC000ull);
  gfxSplitBarrierEnd(&tr, &cs, 0xD000ull, 1);   // cross-list enhanced end

  CHECK(atomic_load(&cs.split_legacy_begin) == 2u && atomic_load(&cs.split_legacy_end) == 2u &&
        atomic_load(&cs.split_legacy_same_list_pairs) == 1u &&
        atomic_load(&cs.split_legacy_cross_list_begins) == 1u &&
        atomic_load(&cs.split_legacy_cross_list_ends) == 1u,
        "T2: legacy split barrier counts mismatch");
  CHECK(atomic_load(&cs.split_enhanced_begin) == 2u && atomic_load(&cs.split_enhanced_end) == 2u &&
        atomic_load(&cs.split_enhanced_same_list_pairs) == 1u &&
        atomic_load(&cs.split_enhanced_cross_list_begins) == 1u &&
        atomic_load(&cs.split_enhanced_cross_list_ends) == 1u &&
        atomic_load(&tr.active_entries) == 0u,
        "T2: enhanced split barrier counts mismatch");
}

static void test_t5_pix_markers_and_cpu_clocks_and_outputs(int neg_only) {
  GfxPixCounters pix;
  memset(&pix, 0, sizeof pix);
  char lbl[GFX_PIX_LABEL_MAX];

  if (neg_only) {
    // PIX3 binary blob must not be decoded as text.
    const uint8_t blob[16] = {0x01, 0x02, 0x03, 0x04, 'B', 'I', 'N', 0};
    gfxPixRecordCall(&pix, 0, 57u, GFX_PIX_META_PIX3BLOB, blob, sizeof blob, lbl, sizeof lbl);
    CHECK(lbl[0] == '\0' && atomic_load(&pix.decoded_labels) == 0u &&
          atomic_load(&pix.meta_counts[2]) == 1u && atomic_load(&pix.list_slots[1]) == 1u,
          "T5 neg: PIX3 binary blob should be counted, not decoded");
    CHECK(gfxFrontCpuDeltaNs(500ull, 100ull) == 0ull, "T5 neg: non-monotonic CPU delta must clamp to 0");
    CHECK(gfxFrontWriteCountersFile("", NULL, NULL, NULL, NULL, NULL) != 0,
          "T5 neg: empty counters file path must fail");
    return;
  }

  // Queue slots 11..15 and list slots 56..58 (list 59/60 still 0 -> v2_decoder_needed == false)
  const char *ansi_lbl = "Shadow\"Pass\\1";
  const uint8_t u16_lbl[] = {'G', 0, 'B', 0, 'u', 0, 'f', 0, 0, 0};
  gfxPixRecordCall(&pix, 1, 11u, GFX_PIX_META_ANSI, ansi_lbl, (uint32_t)strlen(ansi_lbl) + 1u, lbl, sizeof lbl);
  CHECK(strcmp(lbl, "Shadow\"Pass\\1") == 0, "T5: ANSI PIX label decode failed (%s)", lbl);
  gfxPixRecordCall(&pix, 1, 12u, GFX_PIX_META_UNICODE, u16_lbl, sizeof u16_lbl, lbl, sizeof lbl);
  CHECK(strcmp(lbl, "GBuf") == 0, "T5: UTF-16LE PIX label decode failed (%s)", lbl);
  gfxPixRecordCall(&pix, 1, 13u, 0u, NULL, 0u, NULL, 0u);
  gfxPixRecordCall(&pix, 1, 14u, 0u, NULL, 0u, NULL, 0u);
  gfxPixRecordCall(&pix, 1, 15u, 0u, NULL, 0u, NULL, 0u);
  gfxPixRecordCall(&pix, 0, 56u, GFX_PIX_META_ANSI, "Lighting", 9u, lbl, sizeof lbl);
  gfxPixRecordCall(&pix, 0, 57u, GFX_PIX_META_PIX3BLOB, "BLOB", 4u, lbl, sizeof lbl);
  CHECK(lbl[0] == '\0', "T5: PIX3BLOB must not decode as text");
  gfxPixRecordCall(&pix, 0, 58u, 0u, NULL, 0u, NULL, 0u);

  for (int i = 0; i < 5; i++) {
    CHECK(atomic_load(&pix.queue_slots[i]) == 1u, "T5: queue slot %d expected 1", 11 + i);
  }
  CHECK(atomic_load(&pix.list_slots[0]) == 1u && atomic_load(&pix.list_slots[1]) == 1u &&
        atomic_load(&pix.list_slots[2]) == 1u && atomic_load(&pix.list_slots[3]) == 0u &&
        atomic_load(&pix.list_slots[4]) == 0u, "T5: list slots 56..60 mismatch");
  CHECK(atomic_load(&pix.decoded_labels) == 3u && atomic_load(&pix.meta_counts[2]) == 1u,
        "T5: PIX decoded/meta counts mismatch");

  // Real Mach THREAD_BASIC_INFO thread CPU clock must advance on real CPU work.
  uint64_t cpu0 = gfxFrontCurrentThreadCpuNs();
  volatile uint64_t acc = 0;
  for (uint32_t i = 0; i < 4000000u; i++) acc += (uint64_t)i * 2654435761ull;
  (void)acc;
  uint64_t cpu1 = gfxFrontCurrentThreadCpuNs();
  uint64_t dcpu = gfxFrontCpuDeltaNs(cpu0, cpu1);
  CHECK(cpu1 > cpu0 && dcpu > 0ull && dcpu < 5000000000ull,
        "T5: THREAD_BASIC_INFO thread CPU clock did not advance (cpu0=%llu cpu1=%llu)",
        (unsigned long long)cpu0, (unsigned long long)cpu1);

  // The JSON file of the T2 counters: written atomically, and valid
  GfxPacingTable pt; memset(&pt, 0, sizeof pt);
  const int32_t sr[4] = {0, 0, 1280, 720};
  (void)gfxPacingRecordSetInterval(&pt, 33333u, 3u, 0u, 1u);
  (void)gfxPacingRecordPresentX(&pt, GFX_PRESENT_FLAG_DO_NOT_WAIT, 2u, 1u, sr, 0u, 0u, 0u, 1u);
  GfxConsoleStateCounters cs; memset(&cs, 0, sizeof cs);
  gfxConsoleNoteClearRtvNumRects(&cs, 0xFFFFFFFFu);
  GfxPageMapCounters pm; memset(&pm, 0, sizeof pm);
  atomic_store(&pm.skip_ranges, 7u);
  GfxAlwaysOnSummary sum = {.frames_submitted = 42u, .frames_displayed = 40u, .frames_replaced = 2u,
                            .cold_pso_compiles = 0u, .stage_cache_misses = 17u, .metallib_compiles = 9u};
  uint64_t ml_probe[4] = {0}, sc_probe[2] = {0};
  shaderMetallibCounters(ml_probe);
  gfxStageCacheCounters(sc_probe);
  CHECK(sc_probe[0] + sc_probe[1] >= 0ull && ml_probe[0] + ml_probe[1] + ml_probe[2] + ml_probe[3] >= 0ull,
        "G0.5-1: counter getters callable");

  char jpath[512], tpath[512];
  snprintf(jpath, sizeof jpath, "%s/xn_test_t2_counters_%d.json", tmp_dir(), (int)getpid());
  snprintf(tpath, sizeof tpath, "%s/xn_test_frames_%d.tsv", tmp_dir(), (int)getpid());
  CHECK(gfxFrontWriteCountersFile(jpath, &pt, &cs, &pm, &pix, &sum) == 0, "T2: write counters JSON failed");

  FILE *jf = fopen(jpath, "rb");
  CHECK(jf != NULL, "T2: reopen counters JSON failed");
  if (jf) {
    char buf[8192];
    size_t n = fread(buf, 1, sizeof buf - 1u, jf);
    buf[n] = '\0';
    fclose(jf);
    CHECK(strstr(buf, "\"schema\": \"xnative.t2_counters/1\"") != NULL, "T2 JSON missing schema");
    CHECK(strstr(buf, "\"Shadow\\\"Pass\\\\1\"") != NULL, "T2 JSON missing escaped PIX label");
    CHECK(strstr(buf, "\"v2_decoder_needed\": false") != NULL, "T2 JSON v2_decoder_needed should be false");
    CHECK(strstr(buf, "\"sample_src_rect\": [0, 0, 1280, 720]") != NULL, "T2 JSON missing sample_src_rect");
    CHECK(strstr(buf, "\"clear_rtv_numrects_all_ones\": 1") != NULL, "T2 JSON missing clear_rtv counter");
    CHECK(strstr(buf, "\"skip_ranges\": 7") != NULL, "T2 JSON missing skip_ranges");
    CHECK(strstr(buf, "\"frames_displayed\": 40") != NULL, "T2 JSON missing frames_displayed");
    CHECK(strstr(buf, "\"cold_pso_compiles\": 0") != NULL, "T2 JSON missing cold_pso_compiles");
    CHECK(strstr(buf, "\"stage_cache_misses\": 17") != NULL, "G0.5-1 T2 JSON missing stage_cache_misses");
    CHECK(strstr(buf, "\"metallib_compiles\": 9") != NULL, "G0.5-1 T2 JSON missing metallib_compiles");
    CHECK(strstr(buf, "\"active_entries\": 0, \"overflow_events\": 0") != NULL,
          "T2 JSON missing split_barriers active_entries/overflow_events");
  }
  // A counter that nothing could raise must not read as 0, and one that something could raise must not hide its 0.
  for (int on = 0; on < 3; on++) {
    GfxAlwaysOnSummary m = sum;
    if (on) { m.tripwire_stages = 5u; m.fault_trap_stages = 3u; m.drops_measured = 1; }
    if (on == 2) { m.tripwire_dummy = 4u; m.exec_descriptor_faults = 6u; m.live_budget_skipped = 43u; m.live_budget_fallback_skipped = 8u; m.draws_not_drawn = 51u; }
    CHECK(gfxFrontWriteCountersFile(jpath, &pt, &cs, &pm, &pix, &m) == 0, "not measured: write");
    size_t mlen = 0;
    char *b = (char *)read_file_all(jpath, &mlen);
    CHECK(b != NULL, "not measured: read");
    if (!b) continue;
    static const char *const want[3][4] = {
      {"\"tripwires\": {\"gen_mis\": \"not measured\", \"dummy\": \"not measured\", \"foreign\": \"not measured\", \"uav_drop\": \"not measured\", \"stages\": 0}",
       "\"exec_descriptor_faults\": \"not measured\",", "\"draws_not_drawn\": \"not measured\",", "\"live_budget_skipped\": \"not measured\","},
      {"\"tripwires\": {\"gen_mis\": 0, \"dummy\": 0, \"foreign\": 0, \"uav_drop\": 0, \"stages\": 5}",
       "\"exec_descriptor_faults\": 0,", "\"draws_not_drawn\": 0,", "\"live_budget_skipped\": 0,"},
      {"\"dummy\": 4,", "\"exec_descriptor_faults\": 6,", "\"draws_not_drawn\": 51,", "\"live_budget_skipped\": 43,"}};
    for (int k = 0; k < 4; k++) CHECK(strstr(b, want[on][k]) != NULL, "not measured: case %d lacks %s", on, want[on][k]);
    CHECK(strstr(b, "always_on_measured") == NULL, "not measured: a summary was given");
    free(b);
  }
  CHECK(gfxFrontWriteCountersFile(jpath, &pt, &cs, &pm, &pix, NULL) == 0, "no summary: write");
  {
    size_t mlen = 0;
    char *b = (char *)read_file_all(jpath, &mlen);
    CHECK(b && strstr(b, "\"always_on_measured\": false,") != NULL, "no summary: the file must say so");
    free(b);
  }
  // Recording list slot 59 flips v2_decoder_needed to true
  gfxPixRecordCall(&pix, 0, 59u, 0u, NULL, 0u, NULL, 0u);
  CHECK(gfxFrontWriteCountersFile(jpath, &pt, &cs, &pm, &pix, &sum) == 0, "T2: rewrite counters JSON failed");
  jf = fopen(jpath, "rb");
  if (jf) {
    char buf[8192];
    size_t n = fread(buf, 1, sizeof buf - 1u, jf);
    buf[n] = '\0';
    fclose(jf);
    CHECK(strstr(buf, "\"v2_decoder_needed\": true") != NULL, "T2 JSON v2_decoder_needed should flip true on slot 59");
  }
  unlink(jpath);

  // frames.tsv header + headless & windowed rows
  FILE *tf = fopen(tpath, "wb");
  CHECK(tf != NULL, "T2: open frames.tsv failed");
  if (tf) {
    GfxFrameTsvRow r0 = {.f = 1u, .d = 120u, .wall_ms = 16.5, .ugpu_ms = 14.2, .render_cpu_ms = 2.1,
                         .guest_cpu_ms = 5.4, .enc = 10u, .bar = 40u, .disp = 50u, .flt = 3u,
                         .mtl_gb = 12.5, .rss_gb = 4.2, .has_displayed = 0};
    GfxFrameTsvRow r1 = r0;
    for (int i = 0; i < 6; i++) { r1.conv_jobs[i] = (uint64_t)i + 1; r1.conv_bytes[i] = 1048576u; }
    r1.f = 2u; r1.has_displayed = 1; r1.displayed = 1u; r1.cadence_ms = 16.67;
    r1.skip_draws = 7u; r1.skip_stipple = 2u; r1.skip_legacy = 5u;
    CHECK(gfxFrontWriteFramesTsvHeader(tf) == 0 &&
          gfxFrontWriteFramesTsvRow(tf, &r0) == 0 &&
          gfxFrontWriteFramesTsvRow(tf, &r1) == 0, "T2: frames.tsv write failed");
    fclose(tf);
    FILE *rf = fopen(tpath, "rb");
    if (rf) {
      char buf[4096];
      size_t n = fread(buf, 1, sizeof buf - 1u, rf);
      buf[n] = '\0';
      fclose(rf);
      int tabs[4] = {0}, at = 0;
      for (size_t i = 0; i < n && at < 4; i++) { tabs[at] += buf[i] == '\t'; at += buf[i] == '\n'; }
      CHECK(at == 3 && tabs[0] == tabs[1] && tabs[0] == tabs[2], "T2: frames.tsv rows as wide as the header");
      CHECK(strstr(buf, "\t1\t1.000\t2\t1.000\t3\t1.000\t4\t1.000\t5\t1.000\t6\t1.000\t") != NULL, "T2: conversions by source");
      CHECK(strstr(buf, "guest_cpu_ms\t") != NULL && strstr(buf, "displayed\tcadence_ms\t") != NULL,
            "T2: frames.tsv header mismatch");
      // The last three columns are the skipped draws.
      CHECK(strstr(buf, "\tconv_other_mib\tskip_draws\tskip_stipple\tskip_legacy\n") != NULL &&
            strstr(buf, "\t1.000\t7\t2\t5\n") != NULL, "T2: frames.tsv skip columns");
      CHECK(strstr(buf, "\t1\t16.670\t") != NULL, "T2: frames.tsv windowed row mismatch");
    }
    unlink(tpath);
  }
}

// frames.tsv skip_*: the rows add up to the run totals, whatever happens to single presents.
static void test_frame_skips(void) {
  static const uint64_t total[6][3] = {   // the totals read at each present, in the order the rows are written
    {4, 1, 0},      // before the first row: loading
    {4, 1, 0},      // nothing skipped
    {10, 3, 2},
    {8, 2, 1},      // an older present written late
    {15, 3, 2},     // only plain draws
    {15, 3, 9},     // only the other form, on the encoder thread
  };
  static const uint64_t want[6][3] = {{4, 1, 0}, {0, 0, 0}, {6, 2, 2}, {0, 0, 0}, {5, 0, 0}, {0, 0, 7}};
  GfxSkipsSeen seen = {0};
  uint64_t sum[3] = {0};
  for (int i = 0; i < 6; i++) {
    GfxDropCounts c = {.live_budget_skipped = total[i][0], .live_budget_stipple_skipped = total[i][1], .live_budget_fallback_skipped = total[i][2]};
    GfxFrameTsvRow r = {0};
    gfxFrontFrameSkips(&seen, &c, &r);
    CHECK(r.skip_draws == want[i][0] && r.skip_stipple == want[i][1] && r.skip_legacy == want[i][2], "skips of row %d: %llu %llu %llu", i,
          (unsigned long long)r.skip_draws, (unsigned long long)r.skip_stipple, (unsigned long long)r.skip_legacy);
    sum[0] += r.skip_draws; sum[1] += r.skip_stipple; sum[2] += r.skip_legacy;
  }
  CHECK(sum[0] == 15 && sum[1] == 3 && sum[2] == 9, "the rows add up to the run totals");
}

static void fill_thumb_y(uint8_t ycbcr[GFX_THUMB_PIXELS_BYTES], uint8_t y_val) {
  for (uint32_t i = 0; i < GFX_THUMB_WIDTH * GFX_THUMB_HEIGHT; i++) {
    ycbcr[i * 3u + 0u] = y_val;
    ycbcr[i * 3u + 1u] = 128u;
    ycbcr[i * 3u + 2u] = 128u;
  }
}

static void set_thumb_tile_y(uint8_t ycbcr[GFX_THUMB_PIXELS_BYTES], uint32_t tr, uint32_t tc, uint8_t y_val) {
  for (uint32_t dy = 0; dy < 10u; dy++) {
    for (uint32_t dx = 0; dx < 10u; dx++) {
      uint32_t y = tr * 10u + dy;
      uint32_t x = tc * 10u + dx;
      ycbcr[(y * GFX_THUMB_WIDTH + x) * 3u + 0u] = y_val;
    }
  }
}

static void test_t2_thumbs_and_flash_ring(int neg_only) {
  uint8_t *pix = (uint8_t *)malloc(GFX_THUMB_PIXELS_BYTES);
  uint8_t *pix2 = (uint8_t *)malloc(GFX_THUMB_PIXELS_BYTES);
  CHECK(pix != NULL && pix2 != NULL, "T2 thumbs: alloc pixel buffers");
  if (!pix || !pix2) { free(pix); free(pix2); return; }

  char tpath[512], edir[512];
  snprintf(tpath, sizeof tpath, "%s/xn_test_thumbs_%d_%d.bin", tmp_dir(), (int)getpid(), neg_only);
  snprintf(edir, sizeof edir, "%s/xn_test_events_%d_%d", tmp_dir(), (int)getpid(), neg_only);

  if (neg_only) {
    // 1. XNTB v1 file header fail-closed checks: bad magic, version, width, height, rec_bytes, colorspace, flags, trunc.
    uint8_t good_hdr[GFX_THUMB_FILE_HDR_SIZE];
    {
      FILE *wf = fopen(tpath, "wb");
      CHECK(wf != NULL && gfxThumbWriteFileHeader(wf) == 0, "T2 thumbs neg: write good header");
      if (wf) fclose(wf);
      FILE *rf = fopen(tpath, "rb");
      CHECK(rf != NULL && fread(good_hdr, 1, sizeof good_hdr, rf) == sizeof good_hdr, "T2 thumbs neg: read good header");
      if (rf) fclose(rf);
    }
    const size_t mut_offs[] = {0u, 4u, 8u, 12u, 16u, 20u, 24u};
    for (size_t i = 0; i < sizeof mut_offs / sizeof mut_offs[0]; i++) {
      uint8_t bad[GFX_THUMB_FILE_HDR_SIZE];
      memcpy(bad, good_hdr, sizeof bad);
      bad[mut_offs[i]] ^= 0x01u;
      FILE *wf = fopen(tpath, "wb");
      if (wf) { fwrite(bad, 1, sizeof bad, wf); fclose(wf); }
      FILE *rf = fopen(tpath, "rb");
      GfxThumbFileHeader fh;
      CHECK(rf != NULL && gfxThumbReadFileHeader(rf, &fh) != 0,
            "T2 thumbs neg: mutated header offset %zu unexpectedly accepted", mut_offs[i]);
      if (rf) fclose(rf);
    }
    // Truncated header
    {
      FILE *wf = fopen(tpath, "wb");
      if (wf) { fwrite(good_hdr, 1, 16u, wf); fclose(wf); }
      FILE *rf = fopen(tpath, "rb");
      GfxThumbFileHeader fh;
      CHECK(rf != NULL && gfxThumbReadFileHeader(rf, &fh) != 0, "T2 thumbs neg: truncated header accepted");
      if (rf) fclose(rf);
    }

    // 2. XNTB v1 record fail-closed checks: nonzero reserved[0..2], NaN/Inf floats, truncated payload.
    fill_thumb_y(pix, 100u);
    GfxThumbFrameHeader rh = {
      .frame_id = 1u, .displayed_frame_id = 1u, .ticket = 10u,
      .src_w = 1920u, .src_h = 1080u, .nan_inf_count = 0u,
      .saturated_frac = 0.0f, .mean_luma = 100.0f, .laplacian_var = 5.0f, .flags = 0u,
    };
    uint8_t good_rec_hdr[GFX_THUMB_REC_HDR_SIZE];
    {
      FILE *wf = fopen(tpath, "wb");
      CHECK(wf != NULL && gfxThumbWriteRecord(wf, &rh, pix) == 0, "T2 thumbs neg: write base record");
      if (wf) fclose(wf);
      FILE *rf = fopen(tpath, "rb");
      CHECK(rf != NULL && fread(good_rec_hdr, 1, sizeof good_rec_hdr, rf) == sizeof good_rec_hdr, "T2 thumbs neg: read base rec hdr");
      if (rf) fclose(rf);
    }
    // Nonzero reserved[0], reserved[1], reserved[2] (offsets 52, 56, 60)
    const size_t res_offs[3] = {52u, 56u, 60u};
    for (int r = 0; r < 3; r++) {
      uint8_t bad_rh[GFX_THUMB_REC_HDR_SIZE];
      memcpy(bad_rh, good_rec_hdr, sizeof bad_rh);
      bad_rh[res_offs[r]] = 0x5Au;
      FILE *wf = fopen(tpath, "wb");
      if (wf) { fwrite(bad_rh, 1, sizeof bad_rh, wf); fwrite(pix, 1, GFX_THUMB_PIXELS_BYTES, wf); fclose(wf); }
      FILE *rf = fopen(tpath, "rb");
      GfxThumbFrameHeader out_rh;
      CHECK(rf != NULL && gfxThumbReadRecord(rf, &out_rh, pix2) != 0,
            "T2 thumbs neg: nonzero reserved[%d] accepted", r);
      if (rf) fclose(rf);
    }
    // Non-finite floats in saturated_frac(36), mean_luma(40), laplacian_var(44)
    const size_t flt_offs[3] = {36u, 40u, 44u};
    for (int f = 0; f < 3; f++) {
      uint8_t bad_rh[GFX_THUMB_REC_HDR_SIZE];
      memcpy(bad_rh, good_rec_hdr, sizeof bad_rh);
      uint32_t nan_bits = (f == 0) ? 0x7FC00000u : ((f == 1) ? 0x7F800000u : 0xFF800000u);
      bad_rh[flt_offs[f] + 0] = (uint8_t)(nan_bits & 0xFFu);
      bad_rh[flt_offs[f] + 1] = (uint8_t)((nan_bits >> 8) & 0xFFu);
      bad_rh[flt_offs[f] + 2] = (uint8_t)((nan_bits >> 16) & 0xFFu);
      bad_rh[flt_offs[f] + 3] = (uint8_t)((nan_bits >> 24) & 0xFFu);
      FILE *wf = fopen(tpath, "wb");
      if (wf) { fwrite(bad_rh, 1, sizeof bad_rh, wf); fwrite(pix, 1, GFX_THUMB_PIXELS_BYTES, wf); fclose(wf); }
      FILE *rf = fopen(tpath, "rb");
      GfxThumbFrameHeader out_rh;
      CHECK(rf != NULL && gfxThumbReadRecord(rf, &out_rh, pix2) != 0,
            "T2 thumbs neg: non-finite float at offset %zu accepted", flt_offs[f]);
      if (rf) fclose(rf);
    }
    // Unknown record flags bit (offset 48) must be rejected.
    {
      uint8_t bad_rh[GFX_THUMB_REC_HDR_SIZE];
      memcpy(bad_rh, good_rec_hdr, sizeof bad_rh);
      _Static_assert(!(0x10u & GFX_THUMB_FLAG_ALL_KNOWN), "take a bit that has no meaning yet");
      bad_rh[48] = 0x10u;
      FILE *wf = fopen(tpath, "wb");
      if (wf) { fwrite(bad_rh, 1, sizeof bad_rh, wf); fwrite(pix, 1, GFX_THUMB_PIXELS_BYTES, wf); fclose(wf); }
      FILE *rf = fopen(tpath, "rb");
      GfxThumbFrameHeader out_rh;
      CHECK(rf != NULL && gfxThumbReadRecord(rf, &out_rh, pix2) != 0,
            "T2 thumbs neg: unknown record flags bit accepted");
      if (rf) fclose(rf);
    }
    // Truncated record payload
    {
      FILE *wf = fopen(tpath, "wb");
      if (wf) { fwrite(good_rec_hdr, 1, sizeof good_rec_hdr, wf); fwrite(pix, 1, 1024u, wf); fclose(wf); }
      FILE *rf = fopen(tpath, "rb");
      GfxThumbFrameHeader out_rh;
      CHECK(rf != NULL && gfxThumbReadRecord(rf, &out_rh, pix2) != 0, "T2 thumbs neg: truncated record accepted");
      if (rf) fclose(rf);
    }
    unlink(tpath);

    // 3. A cut to another scene (72 tiles exactly, and 144) must not report FLASH; black frames before the game proper don't count; +Inf must not set
    // gameplay_seen.
    GfxFlashRing ring;
    CHECK(gfxFlashRingInit(&ring) == 0, "T2 thumbs neg: ring init");
    GfxDetectResult imm = {0}, fl = {0};
    // +Inf or out-of-range (>255.01) mean_luma must not arm gameplay_seen.
    fill_thumb_y(pix, 0u);
    rh.frame_id = 1u; rh.mean_luma = INFINITY; rh.saturated_frac = 0.0f;
    CHECK(gfxFlashRingPush(&ring, &rh, pix, NULL, NULL, NULL, 100u, &imm, &fl) == 0 &&
          ring.gameplay_seen == 0,
          "T2 thumbs neg: +Inf mean_luma erroneously armed gameplay_seen");
    rh.frame_id = 2u; rh.mean_luma = 300.0f;
    CHECK(gfxFlashRingPush(&ring, &rh, pix, NULL, NULL, NULL, 100u, &imm, &fl) == 0 &&
          ring.gameplay_seen == 0,
          "T2 thumbs neg: >255.01 mean_luma erroneously armed gameplay_seen");
    // Frames of the start screens and menus (draws=4, 22 and 49) must not set gameplay_seen or report neon or black.
    fill_thumb_y(pix, 95u);
    rh.frame_id = 3u; rh.mean_luma = 95.4f; rh.saturated_frac = 0.00721f;
    CHECK(gfxFlashRingPush(&ring, &rh, pix, NULL, NULL, NULL, 4u, &imm, &fl) == 0 &&
          imm.hit_mask == GFX_DETECT_NONE && ring.gameplay_seen == 0,
          "T2 thumbs neg: pre-gameplay boot/menu neon (draws=4) falsely triggered");
    rh.frame_id = 4u; rh.mean_luma = 33.0f; rh.saturated_frac = 0.0f;
    CHECK(gfxFlashRingPush(&ring, &rh, pix, NULL, NULL, NULL, 22u, &imm, &fl) == 0 &&
          imm.hit_mask == GFX_DETECT_NONE && ring.gameplay_seen == 0,
          "T2 thumbs neg: 2D menu transition (draws=22) erroneously armed gameplay_seen");
    rh.frame_id = 5u; rh.mean_luma = 95.4f; rh.saturated_frac = 0.00721f;
    CHECK(gfxFlashRingPush(&ring, &rh, pix, NULL, NULL, NULL, GFX_THUMB_GAMEPLAY_MIN_DRAWS - 1u, &imm, &fl) == 0 &&
          imm.hit_mask == GFX_DETECT_NONE && ring.gameplay_seen == 0,
          "T2 thumbs neg: draws=49 boundary erroneously armed gameplay_seen or fired neon");
    // Loading fade-to-black frame (draws=1) after draws=22/49 frames -> still unarmed, must not fire BLACK.
    fill_thumb_y(pix, 0u);
    rh.frame_id = 6u; rh.mean_luma = 0.0f; rh.saturated_frac = 0.0f;
    CHECK(gfxFlashRingPush(&ring, &rh, pix, NULL, NULL, NULL, 1u, &imm, &fl) == 0 &&
          imm.hit_mask == GFX_DETECT_NONE && ring.gameplay_seen == 0,
          "T2 thumbs neg: black fade before gameplay (after draws=22/49) should not trigger");
    // Exact 72-tile cut boundary (72/144 tiles drop from 120 to 5 -> changed_tiles==72 >= 72 -> suppressed!).
    for (uint32_t i = 0; i < 5u; i++) {
      fill_thumb_y(pix, 120u);
      if (i == 2u) {
        for (uint32_t ti = 0; ti < 72u; ti++) set_thumb_tile_y(pix, ti / 16u, ti % 16u, 5u);
      }
      rh.frame_id = 10u + i;
      rh.mean_luma = (i == 2u) ? 62.5f : 120.0f;
      int hit = gfxFlashRingPush(&ring, &rh, pix, NULL, NULL, NULL, 50u, &imm, &fl);
      CHECK(hit == 0 && imm.hit_mask == GFX_DETECT_NONE && fl.hit_mask == GFX_DETECT_NONE,
            "T2 thumbs neg: 72-tile scene cut boundary falsely triggered flash at step %u", i);
    }
    // Full 144-tile cut.
    const uint8_t cut_seq[5] = {120u, 120u, 15u, 120u, 120u};
    for (uint32_t i = 0; i < 5u; i++) {
      fill_thumb_y(pix, cut_seq[i]);
      rh.frame_id = 20u + i;
      rh.mean_luma = (float)cut_seq[i];
      int hit = gfxFlashRingPush(&ring, &rh, pix, NULL, NULL, NULL, 50u, &imm, &fl);
      CHECK(hit == 0 && imm.hit_mask == GFX_DETECT_NONE && fl.hit_mask == GFX_DETECT_NONE,
            "T2 thumbs neg: full-frame cut (144 tiles) falsely triggered flash at step %u", i);
    }

    // 4. Non-contiguous frame_id gap must skip temporal flash trigger (no false trigger across dropped frames).
    GfxFlashRing gring;
    CHECK(gfxFlashRingInit(&gring) == 0, "T2 thumbs neg: gring init");
    const uint64_t gids[5] = {10u, 11u, 12u, 14u, 15u}; // missing frame 13.
    for (uint32_t i = 0; i < 5u; i++) {
      fill_thumb_y(pix, 120u);
      if (i == 2u) {
        set_thumb_tile_y(pix, 4u, 6u, 4u);
        set_thumb_tile_y(pix, 4u, 7u, 4u);
      }
      rh.frame_id = gids[i];
      rh.mean_luma = 118.0f;
      int hit = gfxFlashRingPush(&gring, &rh, pix, NULL, NULL, NULL, 50u, &imm, &fl);
      CHECK(hit == 0 && fl.hit_mask == GFX_DETECT_NONE,
            "T2 thumbs neg: temporal flash fired across non-contiguous frame_id gap at step %u", i);
    }

    // 5. gfxFlashDumpEvent fail-closed checks (hit_mask==0, unknown, mixed known+unknown, stale, bad dir, symlink dir).
    mkdir(edir, 0755);
    char slink[192];
    snprintf(slink, sizeof slink, "%s_symlink", edir);
    unlink(slink);
    int made_link = (symlink(edir, slink) == 0);
    GfxDetectResult bad_det = {.hit_mask = 0u, .hit_frame_id = ring.entries[0].hdr.frame_id, .hit_ring_pos = 0u};
    CHECK(gfxFlashDumpEvent(&ring, edir, &bad_det, NULL, NULL, 0, NULL, 0) != 0,
          "T2 thumbs neg: hit_mask==0 accepted");
    bad_det.hit_mask = 0x8000u;
    CHECK(gfxFlashDumpEvent(&ring, edir, &bad_det, NULL, NULL, 0, NULL, 0) != 0,
          "T2 thumbs neg: unknown hit_mask accepted");
    bad_det.hit_mask = GFX_DETECT_FLASH | 0x8000u; // mixed known + unknown bit.
    CHECK(gfxFlashDumpEvent(&ring, edir, &bad_det, NULL, NULL, 0, NULL, 0) != 0,
          "T2 thumbs neg: mixed known+unknown hit_mask accepted");
    bad_det.hit_mask = GFX_DETECT_FLASH;
    bad_det.hit_frame_id = 999999ull; // stale / mismatched frame_id
    CHECK(gfxFlashDumpEvent(&ring, edir, &bad_det, NULL, NULL, 0, NULL, 0) != 0,
          "T2 thumbs neg: stale frame_id accepted");
    bad_det.hit_frame_id = ring.entries[0].hdr.frame_id;
    CHECK(gfxFlashDumpEvent(&ring, "/nonexistent/xn_missing_dir_12345", &bad_det, NULL, NULL, 0, NULL, 0) != 0,
          "T2 thumbs neg: nonexistent dir accepted");
    if (made_link) {
      CHECK(gfxFlashDumpEvent(&ring, slink, &bad_det, NULL, NULL, 0, NULL, 0) != 0,
            "T2 thumbs neg: symlink events_dir accepted");
      unlink(slink);
    }
    rmdir(edir);

    // 6. Non-HDR DXGI formats (incl. Metal pixel format numbers 93/115/125) must return 0.
    CHECK(gfxDxgiFormatIsHdr(0u) == 0 && gfxDxgiFormatIsHdr(28u) == 0 &&
          gfxDxgiFormatIsHdr(87u) == 0 && gfxDxgiFormatIsHdr(91u) == 0 &&
          gfxDxgiFormatIsHdr(93u) == 0 && gfxDxgiFormatIsHdr(115u) == 0 &&
          gfxDxgiFormatIsHdr(125u) == 0,
          "T2 thumbs neg: SDR/non-HDR DXGI format misclassified as HDR");

    // 7. A dark flash is not reported: before the game proper, a cut by mean brightness, 72 tiles, mp<30, |t3-t1|>tol, cur>=0.45*lo, lo-cur<45, a gap
    // between the frames.
    {
      const float f8472_t39[5] = {58.9f, 76.1f, 22.1f, 80.5f, 78.7f};
      float tl[GFX_TILE_COUNT];
      fill_thumb_y(pix, 100u);

      // 7a. Pre-gameplay (draws < 50): exact f=8472 tile 39 V-dip must not fire.
      GfxFlashRing vr;
      CHECK(gfxFlashRingInit(&vr) == 0, "G0.5-3 neg: pre-gameplay ring init");
      for (uint32_t i = 0; i < 5u; i++) {
        for (uint32_t ti = 0; ti < GFX_TILE_COUNT; ti++) tl[ti] = 100.0f;
        tl[39] = f8472_t39[i];
        rh.frame_id = 8470u + i; rh.mean_luma = 99.0f; rh.saturated_frac = 0.0f;
        int hit = gfxFlashRingPush(&vr, &rh, pix, tl, NULL, NULL, 10u, &imm, &fl);
        CHECK(hit == 0 && fl.hit_mask == GFX_DETECT_NONE,
              "G0.5-3 neg: pre-gameplay V-dip falsely fired at step %u", i);
      }
      gfxFlashRingDestroy(&vr);

      // 7b. Scene cut mean-luma shift |mean(t+1) - mean(t-1)| = 15.5 > 15.0: must not fire.
      CHECK(gfxFlashRingInit(&vr) == 0, "G0.5-3 neg: mean-cut ring init");
      const float cut_means[5] = {80.0f, 80.0f, 85.0f, 95.5f, 95.5f};
      for (uint32_t i = 0; i < 5u; i++) {
        for (uint32_t ti = 0; ti < GFX_TILE_COUNT; ti++) tl[ti] = 100.0f;
        tl[39] = f8472_t39[i];
        rh.frame_id = 8470u + i; rh.mean_luma = cut_means[i]; rh.saturated_frac = 0.0f;
        int hit = gfxFlashRingPush(&vr, &rh, pix, tl, NULL, NULL, 200u, &imm, &fl);
        CHECK(hit == 0 && fl.hit_mask == GFX_DETECT_NONE,
              "G0.5-3 neg: |mean(t+1)-mean(t-1)|>15 V-dip falsely fired at step %u", i);
      }
      gfxFlashRingDestroy(&vr);

      // 7c. 72-tile scene cut via V-dip (changed_tiles == 72 >= 72): must not fire.
      CHECK(gfxFlashRingInit(&vr) == 0, "G0.5-3 neg: 72-tile vdip ring init");
      for (uint32_t i = 0; i < 5u; i++) {
        for (uint32_t ti = 0; ti < GFX_TILE_COUNT; ti++) {
          tl[ti] = (ti < 72u) ? f8472_t39[i] : 100.0f;
        }
        rh.frame_id = 8500u + i; rh.mean_luma = 90.0f; rh.saturated_frac = 0.0f;
        int hit = gfxFlashRingPush(&vr, &rh, pix, tl, NULL, NULL, 200u, &imm, &fl);
        CHECK(hit == 0 && fl.hit_mask == GFX_DETECT_NONE,
              "G0.5-3 neg: 72-tile V-dip scene cut falsely fired at step %u", i);
      }
      gfxFlashRingDestroy(&vr);

      // 7d. Each case fails one of the inequalities (and the test by 4 neighbours):
      const struct { const char *name; float seq[5]; } vneg_cases[] = {
        {"mp_lt_30",       { 0.0f,  29.0f,  0.0f,  29.0f,  60.0f}}, // mp=29 < 30
        {"t3_t1_unsteady", {40.0f,  60.0f, 10.0f,  80.0f, 100.0f}}, // |80-60|=20 > max(12,0.2*70)=14
        {"cur_ge_035_lo",  {100.0f, 150.0f, 53.0f, 150.0f, 150.0f}}, // 53 >= 0.35*150=52.5 (lo-cur=97)
        {"drop_lt_45",     {40.0f,  65.0f, 21.0f,  65.0f,  65.0f}}, // 21 < 0.35*65=22.75, but 65-21=44 < 45
        {"r1_f5462_pan",   {67.6f, 102.9f, 39.9f, 109.8f, 119.4f}}, // flash_tw_r1 f=5462 waitress turn (ratio=0.388)
        {"b2_f8254_pan",   {216.8f, 159.8f, 70.8f, 158.3f, 171.0f}}, // owner_review_baseline2 f=8254 doorway pan (ratio=0.447)
      };
      for (size_t ci = 0; ci < sizeof vneg_cases / sizeof vneg_cases[0]; ci++) {
        CHECK(gfxFlashRingInit(&vr) == 0, "G0.5-3 neg: boundary ring init");
        for (uint32_t i = 0; i < 5u; i++) {
          for (uint32_t ti = 0; ti < GFX_TILE_COUNT; ti++) tl[ti] = 100.0f;
          tl[39] = vneg_cases[ci].seq[i];
          rh.frame_id = 8600u + (uint64_t)ci * 10u + i;
          rh.mean_luma = 100.0f; rh.saturated_frac = 0.0f;
          int hit = gfxFlashRingPush(&vr, &rh, pix, tl, NULL, NULL, 200u, &imm, &fl);
          CHECK(hit == 0 && fl.hit_mask == GFX_DETECT_NONE,
                "G0.5-3 neg: boundary case %s falsely fired at step %u", vneg_cases[ci].name, i);
        }
        gfxFlashRingDestroy(&vr);
      }

      // 7e. Non-contiguous frame_id gap across f=8472 tile 39 V-dip: must not fire.
      CHECK(gfxFlashRingInit(&vr) == 0, "G0.5-3 neg: gap vdip ring init");
      const uint64_t vgap_ids[5] = {8470u, 8471u, 8472u, 8474u, 8475u};
      for (uint32_t i = 0; i < 5u; i++) {
        for (uint32_t ti = 0; ti < GFX_TILE_COUNT; ti++) tl[ti] = 100.0f;
        tl[39] = f8472_t39[i];
        rh.frame_id = vgap_ids[i]; rh.mean_luma = 99.0f; rh.saturated_frac = 0.0f;
        int hit = gfxFlashRingPush(&vr, &rh, pix, tl, NULL, NULL, 200u, &imm, &fl);
        CHECK(hit == 0 && fl.hit_mask == GFX_DETECT_NONE,
              "G0.5-3 neg: V-dip fired across non-contiguous frame gap at step %u", i);
      }
      gfxFlashRingDestroy(&vr);
    }

    gfxFlashRingDestroy(&gring);
    gfxFlashRingDestroy(&ring);
    free(pix); free(pix2);
    return;
  }

  // Positive Test Suite

  // 0. The float and HDR formats by their DXGI numbers (R32G32B32A32_FLOAT=2, R16G16B16A16_FLOAT=10, R10G10B10A2_UNORM=24, R11G11B10_FLOAT=26).
  CHECK(gfxDxgiFormatIsHdr(2u) == 1 && gfxDxgiFormatIsHdr(10u) == 1 &&
        gfxDxgiFormatIsHdr(24u) == 1 && gfxDxgiFormatIsHdr(26u) == 1 &&
        gfxDxgiFormatIsHdr(87u) == 0 && gfxDxgiFormatIsHdr(115u) == 0,
        "T2 thumbs: gfxDxgiFormatIsHdr classification mismatch");

  // 1. XNTB v1, little-endian, written and read back; reserved[3] must be zero.
  fill_thumb_y(pix, 123u);
  pix[0] = 42u; pix[1] = 100u; pix[2] = 200u;
  pix[GFX_THUMB_PIXELS_BYTES - 1u] = 211u;

  GfxThumbFrameHeader h0 = {
    .frame_id = 0x0102030405060708ull,
    .displayed_frame_id = 77u,
    .ticket = 999u,
    .src_w = 1920u,
    .src_h = 1080u,
    .nan_inf_count = 3u,
    .saturated_frac = 0.0125f,
    .mean_luma = 123.5f,
    .laplacian_var = 45.25f,
    .flags = GFX_THUMB_FLAG_HAS_UI | GFX_THUMB_FLAG_HDR,
    .reserved = {0xDEADBEEFu, 0xCAFEBABEu, 0x12345678u}, // dirty on input -> must be zeroed on wire.
  };
  {
    FILE *wf = fopen(tpath, "wb");
    CHECK(wf != NULL && gfxThumbWriteFileHeader(wf) == 0 && gfxThumbWriteRecord(wf, &h0, pix) == 0,
          "T2 thumbs: write XNTB v1 file");
    if (wf) fclose(wf);
  }
  {
    // Verify raw file size & little-endian bytes + reserved[3] == 0 on disk.
    struct stat st;
    CHECK(stat(tpath, &st) == 0 && (size_t)st.st_size == GFX_THUMB_FILE_HDR_SIZE + GFX_THUMB_REC_BYTES,
          "T2 thumbs: exact XNTB v1 file size mismatch");
    FILE *rf = fopen(tpath, "rb");
    CHECK(rf != NULL, "T2 thumbs: open XNTB for raw verify");
    if (rf) {
      uint8_t raw[GFX_THUMB_FILE_HDR_SIZE + GFX_THUMB_REC_HDR_SIZE];
      CHECK(fread(raw, 1, sizeof raw, rf) == sizeof raw, "T2 thumbs: read raw headers");
      CHECK(memcmp(raw, "XNTB", 4) == 0 && raw[4] == 1u && raw[5] == 0u &&
            raw[8] == 160u && raw[12] == 90u && raw[20] == 1u,
            "T2 thumbs: raw LE file header mismatch");
      // frame_id LE byte 0 = 0x08, byte 7 = 0x01; reserved bytes 52..63 all zero.
      CHECK(raw[32 + 0] == 0x08u && raw[32 + 7] == 0x01u, "T2 thumbs: frame_id not LE");
      for (size_t k = 52u; k < 64u; k++) {
        CHECK(raw[32u + k] == 0u, "T2 thumbs: reserved byte %zu was non-zero (0x%02x)", k, raw[32u + k]);
      }
      fseek(rf, 0, SEEK_SET);
      GfxThumbFileHeader fh;
      GfxThumbFrameHeader rh;
      CHECK(gfxThumbReadFileHeader(rf, &fh) == 0 &&
            fh.version == 1u && fh.width == 160u && fh.height == 90u &&
            fh.record_bytes == GFX_THUMB_REC_BYTES && fh.colorspace == 1u && fh.flags == 0u,
            "T2 thumbs: read file header mismatch");
      CHECK(gfxThumbReadRecord(rf, &rh, pix2) == 0 &&
            rh.frame_id == h0.frame_id && rh.displayed_frame_id == 77u && rh.ticket == 999u &&
            rh.src_w == 1920u && rh.src_h == 1080u && rh.nan_inf_count == 3u &&
            fabsf(rh.saturated_frac - 0.0125f) < 1e-6f &&
            fabsf(rh.mean_luma - 123.5f) < 1e-5f &&
            fabsf(rh.laplacian_var - 45.25f) < 1e-5f &&
            rh.flags == h0.flags &&
            rh.reserved[0] == 0u && rh.reserved[1] == 0u && rh.reserved[2] == 0u &&
            memcmp(pix, pix2, GFX_THUMB_PIXELS_BYTES) == 0,
            "T2 thumbs: read record mismatch");
      fclose(rf);
    }
    unlink(tpath);
  }

  // 2. gfxThumbComputeStats: active ROI excludes top/bottom 10-row letterbox bars + GPU tile_dark override.
  for (uint32_t y = 0; y < GFX_THUMB_HEIGHT; y++) {
    for (uint32_t x = 0; x < GFX_THUMB_WIDTH; x++) {
      uint8_t lv = 0u;
      if (y >= 10u && y < 80u) {
        lv = ((x + y) & 1u) ? 160u : 100u; // mean = 130.0, high Laplacian variance
      }
      size_t o = ((size_t)y * GFX_THUMB_WIDTH + x) * 3u;
      pix[o + 0] = lv; pix[o + 1] = 128u; pix[o + 2] = 128u;
    }
  }
  uint32_t gpu_dark[GFX_TILE_COUNT] = {0}, gpu_px[GFX_TILE_COUNT] = {0};
  for (uint32_t ti = 0; ti < GFX_TILE_COUNT; ti++) { gpu_px[ti] = 400u; gpu_dark[ti] = (ti == 20u) ? 100u : 0u; }
  gpu_dark[22] = 999u; // > gpu_px[22] -> must clamp to 1.0f.
  float mean_luma = 0.0f, lap_var = 0.0f;
  float tl[GFX_TILE_COUNT], td[GFX_TILE_COUNT];
  gfxThumbComputeStats(pix, gpu_dark, gpu_px, &mean_luma, &lap_var, tl, td);
  CHECK(fabsf(mean_luma - 130.0f) < 0.01f, "T2 thumbs: ROI mean_luma expected 130.0, got %.3f", mean_luma);
  CHECK(lap_var > 1000.0f, "T2 thumbs: checkerboard laplacian_var expected >1000, got %.2f", lap_var);
  CHECK(tl[0] == 0.0f && fabsf(tl[16] - 130.0f) < 0.01f && tl[143] == 0.0f,
        "T2 thumbs: letterbox vs active tile_luma mismatch (%.2f, %.2f, %.2f)", tl[0], tl[16], tl[143]);
  CHECK(fabsf(td[20] - 0.25f) < 1e-5f && td[21] == 0.0f && fabsf(td[22] - 1.0f) < 1e-5f,
        "T2 thumbs: GPU tile_dark_frac override/clamp mismatch (%.4f, %.4f)", td[20], td[22]);

  // 2b. Exact 71-tile boundary (< 72) must fire FLASH (paired with 72-tile suppression in --neg).
  {
    GfxFlashRing b71;
    CHECK(gfxFlashRingInit(&b71) == 0, "T2 thumbs: b71 init");
    GfxDetectResult b_imm = {0}, b_fl = {0};
    int saw_71 = 0;
    for (uint32_t i = 0; i < 5u; i++) {
      fill_thumb_y(pix, 120u);
      if (i == 2u) {
        for (uint32_t ti = 0; ti < 71u; ti++) set_thumb_tile_y(pix, ti / 16u, ti % 16u, 5u);
      }
      GfxThumbFrameHeader bh = {.frame_id = (uint64_t)i, .src_w = 1920u, .src_h = 1080u, .mean_luma = (i == 2u) ? 63.0f : 120.0f};
      (void)gfxFlashRingPush(&b71, &bh, pix, NULL, NULL, NULL, 50u, &b_imm, &b_fl);
      if (b_fl.hit_mask == GFX_DETECT_FLASH && b_fl.hit_frame_id == 2u && b_fl.flash_tiles == 71u && b_fl.changed_tiles == 71u) {
        saw_71 = 1;
      }
    }
    CHECK(saw_71 == 1, "T2 thumbs: exact 71-tile (<72) flash boundary did not fire");
    gfxFlashRingDestroy(&b71);
  }

  // 2c. draws == GFX_THUMB_GAMEPLAY_MIN_DRAWS (50) sets gameplay_seen, and neon and black count from that frame on.
  {
    GfxFlashRing gr;
    CHECK(gfxFlashRingInit(&gr) == 0, "T2 thumbs: gr init");
    GfxDetectResult g_imm = {0}, g_fl = {0};
    fill_thumb_y(pix, 95u);
    GfxThumbFrameHeader gh = {
      .frame_id = 1u, .src_w = 1920u, .src_h = 1080u,
      .mean_luma = 95.4f, .saturated_frac = 0.00721f,
    };
    // Pre-gameplay draws=49 does not arm or fire neon.
    CHECK(gfxFlashRingPush(&gr, &gh, pix, NULL, NULL, NULL, GFX_THUMB_GAMEPLAY_MIN_DRAWS - 1u, &g_imm, &g_fl) == 0 &&
          gr.gameplay_seen == 0 && g_imm.hit_mask == GFX_DETECT_NONE,
          "T2 thumbs: draws=49 must not arm or fire neon");
    // Exact draws=50 arms gameplay_seen AND fires neon on that frame.
    gh.frame_id = 2u;
    CHECK(gfxFlashRingPush(&gr, &gh, pix, NULL, NULL, NULL, GFX_THUMB_GAMEPLAY_MIN_DRAWS, &g_imm, &g_fl) == 1 &&
          gr.gameplay_seen == 1 && g_imm.hit_mask == GFX_DETECT_NEON,
          "T2 thumbs: draws=50 must arm gameplay_seen and fire neon");
    // Once armed, even a draws=1 black frame fires BLACK.
    fill_thumb_y(pix, 0u);
    gh.frame_id = 3u; gh.mean_luma = 0.0f; gh.saturated_frac = 0.0f;
    CHECK(gfxFlashRingPush(&gr, &gh, pix, NULL, NULL, NULL, 1u, &g_imm, &g_fl) == 1 &&
          g_imm.hit_mask == GFX_DETECT_BLACK,
          "T2 thumbs: black frame after gameplay_seen=1 must fire even with draws=1");
    gfxFlashRingDestroy(&gr);
  }

  // 3. 64-frame wraparound + all 5 detectors + atomic gfxFlashDumpEvent JSON & 16-frame XNTB window.
  mkdir(edir, 0755);
  GfxFlashRing ring;
  CHECK(gfxFlashRingInit(&ring) == 0, "T2 thumbs: ring init");
  GfxDetectResult imm = {0}, fl = {0};
  char jpath_flash[256] = {0}, tpath_flash[256] = {0};
  char jpath_tw[256] = {0}, tpath_tw[256] = {0};
  GfxAlwaysOnSummary sum = {.frames_submitted = 72u, .frames_displayed = 70u, .exec_faults = 0u,
                            .draws_dropped = 0u, .dispatches_dropped = 0u,
                            .metal_peak_bytes = 123456789ull, .max_exec_lag = 2u};

  for (uint64_t f = 1u; f <= 72u; f++) {
    GfxThumbFrameHeader h = {0};
    h.frame_id = f;
    h.displayed_frame_id = f;
    h.ticket = 100u + f;
    h.src_w = 1920u;
    h.src_h = 1080u;
    GfxFlashTripwireInfo tw = {0};
    uint64_t draws = 120u;

    if (f <= 3u) {
      fill_thumb_y(pix, 0u);
      draws = 5u; // loading screen before gameplay
    } else if (f == 66u) {
      // Seeded 1-frame localized flash (4 interior tiles drop from 128 to 5).
      fill_thumb_y(pix, 128u);
      set_thumb_tile_y(pix, 4u, 6u, 5u);
      set_thumb_tile_y(pix, 4u, 7u, 5u);
      set_thumb_tile_y(pix, 5u, 6u, 5u);
      set_thumb_tile_y(pix, 5u, 7u, 5u);
    } else if (f == 69u) {
      fill_thumb_y(pix, 128u);
      h.nan_inf_count = 7u;
    } else if (f == 70u) {
      fill_thumb_y(pix, 128u);
      h.saturated_frac = 0.01f;
    } else if (f == 71u) {
      fill_thumb_y(pix, 1u);
    } else if (f == 72u) {
      fill_thumb_y(pix, 128u);
      tw.counts[0] = 2u; tw.counts[2] = 1u;
      tw.first_op[0] = 11u; tw.first_op[2] = 22u;
      tw.first_row[0] = 42u; tw.first_aux0[0] = 7u; tw.first_aux1[0] = 9u;
      snprintf(tw.row_history, sizeof tw.row_history, "row=42 \"quoted\"\\ok\n");
    } else {
      fill_thumb_y(pix, 128u);
    }
    gfxThumbComputeStats(pix, NULL, NULL, &h.mean_luma, &h.laplacian_var, tl, td);
    int hit = gfxFlashRingPush(&ring, &h, pix, tl, td, &tw, draws, &imm, &fl);

    if (f <= 67u) {
      CHECK(hit == 0 && imm.hit_mask == GFX_DETECT_NONE && fl.hit_mask == GFX_DETECT_NONE,
            "T2 thumbs: unexpected hit at f=%llu (imm=0x%x fl=0x%x)", (unsigned long long)f, imm.hit_mask, fl.hit_mask);
    } else if (f == 68u) {
      CHECK(hit == 1 && imm.hit_mask == GFX_DETECT_NONE &&
            fl.hit_mask == GFX_DETECT_FLASH && fl.hit_frame_id == 66u &&
            fl.flash_tiles == 4u && fl.changed_tiles == 4u,
            "T2 thumbs: f=66 localized flash not detected at f=68 (mask=0x%x fid=%llu ft=%u ct=%u)",
            fl.hit_mask, (unsigned long long)fl.hit_frame_id, fl.flash_tiles, fl.changed_tiles);
      CHECK(gfxFlashDumpEvent(&ring, edir, &fl, &sum, jpath_flash, sizeof jpath_flash,
                              tpath_flash, sizeof tpath_flash) == 0,
            "T2 thumbs: dump flash event failed");
    } else if (f == 69u) {
      CHECK(imm.hit_mask == GFX_DETECT_NAN_INF && imm.hit_frame_id == 69u, "T2 thumbs: f=69 nan_inf missed");
    } else if (f == 70u) {
      CHECK(imm.hit_mask == GFX_DETECT_NEON && imm.hit_frame_id == 70u, "T2 thumbs: f=70 neon missed");
    } else if (f == 71u) {
      CHECK(imm.hit_mask == GFX_DETECT_BLACK && imm.hit_frame_id == 71u, "T2 thumbs: f=71 black missed");
    } else if (f == 72u) {
      CHECK(imm.hit_mask == GFX_DETECT_TRIPWIRE && imm.hit_frame_id == 72u, "T2 thumbs: f=72 tripwire missed");
      CHECK(gfxFlashDumpEvent(&ring, edir, &imm, &sum, jpath_tw, sizeof jpath_tw,
                              tpath_tw, sizeof tpath_tw) == 0,
            "T2 thumbs: dump tripwire event failed");
    }
  }
  CHECK(ring.total_pushed == 72u && ring.count == GFX_FLASH_RING_CAP && ring.gameplay_seen == 1,
        "T2 thumbs: ring wrap state mismatch (pushed=%llu count=%u)", (unsigned long long)ring.total_pushed, ring.count);

  // A brightness that is not a number is named in the report and flagged in the thumbnails, never written as a plain 0.
  {
    GfxFlashRing r2;
    char j2[256] = {0}, t2[256] = {0};
    CHECK(gfxFlashRingInit(&r2) == 0, "not finite: ring");
    GfxThumbFrameHeader h = {0};
    h.frame_id = 900u; h.src_w = 1920u; h.src_h = 1080u; h.nan_inf_count = 3u;
    h.mean_luma = NAN; h.laplacian_var = INFINITY; h.saturated_frac = 0.25f;
    float bl[GFX_TILE_COUNT], bd[GFX_TILE_COUNT];
    for (uint32_t i = 0; i < GFX_TILE_COUNT; i++) { bl[i] = 100.0f; bd[i] = 0.5f; }
    bl[1] = NAN; bd[0] = -INFINITY;
    fill_thumb_y(pix, 128u);
    GfxDetectResult i2 = {0}, f2 = {0};
    (void)gfxFlashRingPush(&r2, &h, pix, bl, bd, NULL, 100u, &i2, &f2);
    CHECK(i2.hit_mask & GFX_DETECT_NAN_INF, "not finite: detector");
    CHECK(gfxFlashDumpEvent(&r2, edir, &i2, &sum, j2, sizeof j2, t2, sizeof t2) == 0, "not finite: dump");
    size_t n2 = 0;
    char *b = (char *)read_file_all(j2, &n2);
    CHECK(b && strstr(b, "\"mean_luma\": \"nan\",") && strstr(b, "\"laplacian_var\": \"inf\",") &&
          strstr(b, "\"saturated_frac\": 0.250000,"), "not finite: metrics");
    CHECK(b && strstr(b, "\"luma\": [100.00,\"nan\",100.00,") && strstr(b, "\"dark_frac\": [\"nan\",0.5000,"), "not finite: tiles");
    CHECK(b && strstr(b, "\"draws_not_drawn\": \"not measured\""), "not finite: skipped draws");
    free(b);
    FILE *tf = fopen(t2, "rb");
    GfxThumbFileHeader fh; GfxThumbFrameHeader rh;
    CHECK(tf && gfxThumbReadFileHeader(tf, &fh) == 0 && gfxThumbReadRecord(tf, &rh, pix2) == 0 &&
          (rh.flags & GFX_THUMB_FLAG_NOT_FINITE) && rh.mean_luma == 0.0f && rh.nan_inf_count == 3u, "not finite: thumbnail flag");
    if (tf) fclose(tf);
    unlink(j2); unlink(t2);
    gfxFlashRingDestroy(&r2);
  }

  // Verify dumped flash event JSON + 16-record XNTB window.
  {
    size_t jlen = 0;
    uint8_t *jbuf = read_file_all(jpath_flash, &jlen);
    CHECK(jbuf != NULL, "T2 thumbs: read flash event JSON");
    if (jbuf) {
      const char *js = (const char *)jbuf;
      CHECK(strstr(js, "\"schema\": \"xnative.flash_event/1\"") != NULL, "T2 flash JSON missing schema");
      CHECK(strstr(js, "\"frame_id\": 66,") != NULL, "T2 flash JSON missing frame_id");
      CHECK(strstr(js, "\"displayed_frame_id\": 66,") != NULL, "T2 flash JSON missing displayed_frame_id");
      CHECK(strstr(js, "\"reason\": \"flash\",") != NULL, "T2 flash JSON missing reason");
      CHECK(strstr(js, "\"flash_tiles\": 4,") != NULL && strstr(js, "\"changed_tiles\": 4,") != NULL,
            "T2 flash JSON tile counts mismatch");
      CHECK(strstr(js, "\"thumbs_file\": \"event_f66_flash_thumbs.bin\"") != NULL,
            "T2 flash JSON missing thumbs_file");
      free(jbuf);
    }
    FILE *tf = fopen(tpath_flash, "rb");
    CHECK(tf != NULL, "T2 thumbs: open flash event thumbs.bin");
    if (tf) {
      GfxThumbFileHeader fh;
      CHECK(gfxThumbReadFileHeader(tf, &fh) == 0, "T2 thumbs: flash thumbs XNTB header");
      uint32_t rec_cnt = 0;
      uint64_t prev_id = 0;
      int saw_hit_flag = 0;
      GfxThumbFrameHeader rh;
      while (gfxThumbReadRecord(tf, &rh, pix2) == 0) {
        CHECK(rh.frame_id > prev_id, "T2 thumbs: non-chronological record order in event thumbs");
        if (rh.frame_id == 66u && (rh.flags & GFX_THUMB_FLAG_DETECTOR_HIT)) saw_hit_flag = 1;
        prev_id = rh.frame_id;
        rec_cnt++;
      }
      CHECK(rec_cnt == GFX_FLASH_EVENT_THUMBS_MAX && saw_hit_flag == 1,
            "T2 thumbs: expected 16 surrounding records with hit flag on f66 (got cnt=%u hit=%d)",
            rec_cnt, saw_hit_flag);
      fclose(tf);
    }
  }
  // Verify tripwire JSON escaping + first_op/delta fields.
  {
    size_t jlen = 0;
    uint8_t *jbuf = read_file_all(jpath_tw, &jlen);
    CHECK(jbuf != NULL, "T2 thumbs: read tripwire event JSON");
    if (jbuf) {
      const char *js = (const char *)jbuf;
      CHECK(strstr(js, "\"reason\": \"tripwire\",") != NULL, "T2 tw JSON missing reason");
      CHECK(strstr(js, "\"delta\": [2, 0, 1, 0],") != NULL, "T2 tw JSON missing delta");
      CHECK(strstr(js, "\"first_op\": [11, 0, 22, 0],") != NULL, "T2 tw JSON missing first_op");
      CHECK(strstr(js, "\"row_history\": \"row=42 \\\"quoted\\\"\\\\ok\\n\"") != NULL,
            "T2 tw JSON row_history escaping mismatch");
      free(jbuf);
    }
  }

  // gfxThumbFrameMetaTw(): has_tw=0 (not in the ring) gives NULL and keeps prev_tw_counts; a zeroed struct in its place would give a false hit.
  {
    GfxThumbFrameMeta m_hit, m_miss;
    memset(&m_hit, 0, sizeof m_hit);
    memset(&m_miss, 0, sizeof m_miss);
    m_hit.has_tw = 1u;
    m_hit.tw.counts[0] = 2u; m_hit.tw.counts[2] = 1u; // matches current baseline after tw_ev above
    m_miss.has_tw = 0u; // ring-miss: zeroed tw must not reset baseline
    CHECK(gfxThumbFrameMetaTw(&m_hit) == &m_hit.tw && gfxThumbFrameMetaTw(&m_miss) == NULL,
          "T2 gfxThumbFrameMetaTw must forward &tw on has_tw=1 and NULL on has_tw=0");
    GfxThumbFrameHeader hm = {0};
    hm.frame_id = 71u; hm.src_w = 1920u; hm.src_h = 1080u; hm.mean_luma = 128.0f;
    gfxFlashRingPush(&ring, &hm, pix, NULL, NULL, gfxThumbFrameMetaTw(&m_miss), 100u, &imm, &fl);
    CHECK((imm.hit_mask & GFX_DETECT_TRIPWIRE) == 0u && ring.prev_tw_counts[0] == 2u && ring.prev_tw_counts[2] == 1u,
          "T2 tw ring-miss via gfxThumbFrameMetaTw must preserve prev_tw_counts baseline");
    hm.frame_id = 72u;
    gfxFlashRingPush(&ring, &hm, pix, NULL, NULL, gfxThumbFrameMetaTw(&m_hit), 100u, &imm, &fl);
    CHECK((imm.hit_mask & GFX_DETECT_TRIPWIRE) == 0u,
          "T2 tw same count after ring-miss must not fire false tripwire event");
    // Contrast control: forwarding raw zeroed &m_miss.tw directly resets baseline to 0 and causes false hit on next frame.
    GfxFlashRing neg_r;
    CHECK(gfxFlashRingInit(&neg_r) == 0, "T2 tw contrast ring init");
    hm.frame_id = 1u;
    gfxFlashRingPush(&neg_r, &hm, pix, NULL, NULL, &m_hit.tw, 100u, &imm, &fl);
    hm.frame_id = 2u;
    gfxFlashRingPush(&neg_r, &hm, pix, NULL, NULL, &m_miss.tw, 100u, &imm, &fl);
    hm.frame_id = 3u;
    gfxFlashRingPush(&neg_r, &hm, pix, NULL, NULL, &m_hit.tw, 100u, &imm, &fl);
    CHECK((imm.hit_mask & GFX_DETECT_TRIPWIRE) != 0u,
          "T2 tw contrast: forwarding raw zeroed miss struct must trigger false tripwire hit");
    gfxFlashRingDestroy(&neg_r);
  }

  // 4. Dark flashes seen in the game: (a) tile 39 (t-2=58.9, t-1=76.1, cur=22.1, t+1=80.5, t+2=78.7) (b) tile 51 (125.7, 143.9, 41.7, 160.2, 166.2)
  {
    GfxFlashRing vr;
    CHECK(gfxFlashRingInit(&vr) == 0, "G0.5-3 pos: f=8472 ring init");
    const float f8472_t39[5] = {58.9f, 76.1f, 22.1f, 80.5f, 78.7f};
    float tl[GFX_TILE_COUNT];
    fill_thumb_y(pix, 100u);
    GfxDetectResult v_imm = {0}, v_fl = {0};
    int v_caught = 0;
    for (uint32_t i = 0; i < 5u; i++) {
      for (uint32_t ti = 0; ti < GFX_TILE_COUNT; ti++) tl[ti] = 100.0f;
      tl[39] = f8472_t39[i];
      GfxThumbFrameHeader vh = {0};
      vh.frame_id = 8470u + i;
      vh.displayed_frame_id = 8470u + i;
      vh.ticket = 9000u + i;
      vh.src_w = 1920u; vh.src_h = 1080u;
      vh.mean_luma = 99.0f;
      int hit = gfxFlashRingPush(&vr, &vh, pix, tl, NULL, NULL, 200u, &v_imm, &v_fl);
      if (i == 4u && hit == 1 && (v_fl.hit_mask & GFX_DETECT_FLASH) != 0u) {
        v_caught = 1;
        CHECK(v_fl.hit_frame_id == 8472u && v_fl.flash_tiles == 1u && v_fl.worst_tile == 39u,
              "G0.5-3 pos: f=8472 wrong frame/tile (f=%llu tiles=%u worst=%u)",
              (unsigned long long)v_fl.hit_frame_id, v_fl.flash_tiles, v_fl.worst_tile);
        CHECK(fabsf(v_fl.worst_tile_luma - 22.1f) < 0.05f && fabsf(v_fl.worst_tile_med - 78.3f) < 0.05f,
              "G0.5-3 pos: f=8472 wrong luma/ref (cur=%.2f ref=%.2f)",
              v_fl.worst_tile_luma, v_fl.worst_tile_med);
      }
    }
    CHECK(v_caught == 1, "G0.5-3 pos: owner_review_baseline2 f=8472 tile 39 V-dip was NOT caught");
    gfxFlashRingDestroy(&vr);

    CHECK(gfxFlashRingInit(&vr) == 0, "G0.5-3 pos: f=5087 ring init");
    const float f5087_t51[5] = {125.7f, 143.9f, 41.7f, 160.2f, 166.2f};
    v_caught = 0;
    for (uint32_t i = 0; i < 5u; i++) {
      for (uint32_t ti = 0; ti < GFX_TILE_COUNT; ti++) tl[ti] = 110.0f;
      tl[51] = f5087_t51[i];
      GfxThumbFrameHeader vh = {0};
      vh.frame_id = 5085u + i;
      vh.displayed_frame_id = 5085u + i;
      vh.ticket = 9100u + i;
      vh.src_w = 1920u; vh.src_h = 1080u;
      vh.mean_luma = 110.0f;
      int hit = gfxFlashRingPush(&vr, &vh, pix, tl, NULL, NULL, 200u, &v_imm, &v_fl);
      if (i == 4u && hit == 1 && (v_fl.hit_mask & GFX_DETECT_FLASH) != 0u) {
        v_caught = 1;
        CHECK(v_fl.hit_frame_id == 5087u && v_fl.flash_tiles == 1u && v_fl.worst_tile == 51u,
              "G0.5-3 pos: f=5087 wrong frame/tile (f=%llu tiles=%u worst=%u)",
              (unsigned long long)v_fl.hit_frame_id, v_fl.flash_tiles, v_fl.worst_tile);
      }
    }
    CHECK(v_caught == 1, "G0.5-3 pos: play_l2_6e165a8 f=5087 tile 51 V-dip was NOT caught");
    gfxFlashRingDestroy(&vr);
  }

  if (jpath_flash[0]) unlink(jpath_flash);
  if (tpath_flash[0]) unlink(tpath_flash);
  if (jpath_tw[0]) unlink(jpath_tw);
  if (tpath_tw[0]) unlink(tpath_tw);
  rmdir(edir);
  gfxFlashRingDestroy(&ring);
  free(pix); free(pix2);
}

typedef struct {
  GfxFramePacer *p;
  _Atomic uint64_t submitted_seq;
  _Atomic uint64_t submitted_fno;
  _Atomic int done;
  int windowed;
  uint32_t seed;
} PacerStressCtx;

static void *pacer_gpu_worker(void *arg) {
  PacerStressCtx *sc = (PacerStressCtx *)arg;
  uint64_t completed_seq = 0ull;
  uint64_t presented_fno = 0ull;
  uint32_t rng = sc->seed ? sc->seed : 0x12345678u;
  while (1) {
    uint64_t target_seq = atomic_load_explicit(&sc->submitted_seq, memory_order_acquire);
    uint64_t target_fno = atomic_load_explicit(&sc->submitted_fno, memory_order_acquire);
    int all_done = atomic_load_explicit(&sc->done, memory_order_acquire);
    if (completed_seq >= target_seq && (!sc->windowed || presented_fno >= target_fno)) {
      if (all_done) break;
      usleep(20);
      continue;
    }
    rng = rng * 1664525u + 1013904223u;
    usleep(20u + (rng % 180u));
    if (sc->windowed && (rng & 1u) && presented_fno < target_fno) {
      // Presenter handoff before GPU completion
      presented_fno++;
      gfxFramePacerMarkPresented(sc->p, presented_fno);
      usleep(10u + ((rng >> 8) % 60u));
      if (completed_seq < target_seq) {
        completed_seq++;
        gfxFramePacerMarkGpuDone(sc->p, completed_seq);
      }
    } else {
      // GPU completion before (or without) presenter handoff
      if (completed_seq < target_seq) {
        completed_seq++;
        gfxFramePacerMarkGpuDone(sc->p, completed_seq);
      }
      if (sc->windowed && presented_fno < target_fno) {
        usleep(10u + ((rng >> 12) % 60u));
        presented_fno++;
        gfxFramePacerMarkPresented(sc->p, presented_fno);
      }
    }
  }
  return NULL;
}

typedef struct {
  GfxFramePacer *p;
  int mode; // 0 = ORIGIN INFINITE, 1 = DISPLAY_FLIP INFINITE, 2 = BeginPresent
  uint64_t tok;
  _Atomic int started;
  _Atomic uint32_t hr_out;
  _Atomic uint64_t tok_out;
} PacerShutdownWaiter;

static void *pacer_shutdown_waiter_fn(void *arg) {
  PacerShutdownWaiter *w = (PacerShutdownWaiter *)arg;
  atomic_store_explicit(&w->started, 1, memory_order_release);
  char ubuf[128] = "";
  uint32_t hr = 0u;
  int tw = 0;
  if (w->mode == 0) {
    uint64_t tok = 0x55AAull;
    hr = gfxFramePacerWaitEvent(w->p, GFX_FRAME_EVENT_ORIGIN, GFX_PACER_TIMEOUT_INFINITE,
                                0, 0u, 0u, 1, &tok, &tw, ubuf, sizeof ubuf);
    atomic_store_explicit(&w->tok_out, (uint64_t)tw, memory_order_relaxed);
  } else if (w->mode == 1) {
    uint64_t tok = w->tok;
    hr = gfxFramePacerWaitEvent(w->p, GFX_FRAME_EVENT_DISPLAY_FLIP, GFX_PACER_TIMEOUT_INFINITE,
                                0, 0u, 0u, 1, &tok, &tw, ubuf, sizeof ubuf);
  } else {
    uint64_t seq = 0ull;
    hr = gfxFramePacerWaitPresentCapacity(w->p, 0u, ubuf, sizeof ubuf);
    if (hr == GFX_PACER_HR_S_OK) hr = gfxFramePacerTryBeginPresent(w->p, w->tok, 99u, 0u, 0, &seq, NULL, ubuf, sizeof ubuf);
    atomic_store_explicit(&w->tok_out, seq, memory_order_relaxed);
  }
  atomic_store_explicit(&w->hr_out, hr, memory_order_release);
  return NULL;
}

typedef struct {
  GfxFramePacer *p;
  pthread_mutex_t submit_mu;
  uint64_t next_fno;
  uint64_t last_seq;
  int windowed;
  uint32_t frames_per_prod;
  _Atomic uint64_t submitted_seq;
  _Atomic uint64_t submitted_fno;
  _Atomic int order_violations;
  _Atomic int done;
} PacerMultiProdCtx;

static void *pacer_multi_producer_fn(void *arg) {
  PacerMultiProdCtx *mp = (PacerMultiProdCtx *)arg;
  char ubuf[128];
  for (uint32_t k = 0; k < mp->frames_per_prod; k++) {
    for (;;) {
      uint32_t whr = gfxFramePacerWaitPresentCapacity(mp->p, 0u, ubuf, sizeof ubuf);
      if (whr != GFX_PACER_HR_S_OK) return NULL;
      pthread_mutex_lock(&mp->submit_mu);
      uint64_t fno_cand = mp->next_fno + 1ull;
      uint64_t seq = 0ull;
      uint32_t slot_idx = 0u;
      uint32_t thr = gfxFramePacerTryBeginPresent(mp->p, fno_cand, fno_cand, 0u, mp->windowed, &seq, &slot_idx, ubuf, sizeof ubuf);
      if (thr == GFX_PACER_HR_RETRY) {
        pthread_mutex_unlock(&mp->submit_mu);
        continue;
      }
      if (thr != GFX_PACER_HR_S_OK) {
        pthread_mutex_unlock(&mp->submit_mu);
        return NULL;
      }
      mp->next_fno = fno_cand;
      if (seq != mp->last_seq + 1ull || seq != fno_cand) {
        atomic_fetch_add_explicit(&mp->order_violations, 1, memory_order_relaxed);
      }
      mp->last_seq = seq;
      atomic_store_explicit(&mp->submitted_fno, fno_cand, memory_order_release);
      atomic_store_explicit(&mp->submitted_seq, seq, memory_order_release);
      pthread_mutex_unlock(&mp->submit_mu);
      if ((k & 3u) == 0u) {
        // Exercise wait-free atomic DO_NOT_WAIT drop accounting concurrently under TSan.
        gfxFramePacerNoteDoNotWaitDrop(mp->p);
      }
      break;
    }
  }
  return NULL;
}

static void *pacer_multi_gpu_worker(void *arg) {
  PacerMultiProdCtx *mp = (PacerMultiProdCtx *)arg;
  uint64_t cseq = 0ull, pfno = 0ull;
  uint32_t rng = mp->windowed ? 0xABCDEF01u : 0x10203040u;
  for (;;) {
    uint64_t tseq = atomic_load_explicit(&mp->submitted_seq, memory_order_acquire);
    uint64_t tfno = atomic_load_explicit(&mp->submitted_fno, memory_order_acquire);
    int all_done = atomic_load_explicit(&mp->done, memory_order_acquire);
    if (cseq >= tseq && (!mp->windowed || pfno >= tfno)) {
      if (all_done) break;
      usleep(10);
      continue;
    }
    rng = rng * 1664525u + 1013904223u;
    usleep(10u + (rng % 70u));
    if (mp->windowed && (rng & 1u) && pfno < tfno) {
      pfno++;
      gfxFramePacerMarkPresented(mp->p, pfno);
      if (cseq < tseq) {
        cseq++;
        gfxFramePacerMarkGpuDone(mp->p, cseq);
      }
    } else {
      if (cseq < tseq) {
        cseq++;
        gfxFramePacerMarkGpuDone(mp->p, cseq);
      }
      if (mp->windowed && pfno < tfno) {
        pfno++;
        gfxFramePacerMarkPresented(mp->p, pfno);
      }
    }
  }
  return NULL;
}

static void run_f12b_stress_suite(uint64_t single_frames, uint32_t multi_per_prod, int stop_iters) {
  char ubuf[256];
  // A. Single-producer multi-threaded randomized-completion stress (headless + windowed)
  for (int windowed = 0; windowed <= 1; windowed++) {
    GfxFramePacer p;
    CHECK(gfxFramePacerInit(&p, windowed) == 0, "F12b stress: init");
    PacerStressCtx sc = {.p = &p, .submitted_seq = 0ull, .submitted_fno = 0ull, .done = 0,
                         .windowed = windowed, .seed = windowed ? 0xCAFEBABEu : 0xDEADBEEFu};
    pthread_t gpu_thr;
    CHECK(pthread_create(&gpu_thr, NULL, pacer_gpu_worker, &sc) == 0, "F12b stress: spawn gpu worker");
    uint64_t *tok_hist = (uint64_t *)calloc((size_t)(single_frames + 2ull), sizeof(uint64_t));
    CHECK(tok_hist != NULL, "F12b stress: alloc tok_hist");
    for (uint64_t f = 1ull; f <= single_frames; f++) {
      uint64_t tok = 0ull;
      int tw = 0;
      if ((f % 3ull) == 0ull) {
        CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_ORIGIN, GFX_PACER_TIMEOUT_INFINITE,
                                     0, 0u, 0u, 1, &tok, &tw, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK && tok == f && tw == 1,
              "F12b stress(w=%d): blocking ORIGIN f=%llu tok=%llu", windowed, (unsigned long long)f, (unsigned long long)tok);
      } else {
        uint32_t hr = gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_ORIGIN, 0u, 0, 0u,
                                             GFX_WAIT_EVENT_FLAG_PROC_ON_TIMEOUT, 1, &tok, &tw, ubuf, sizeof ubuf);
        CHECK((hr == GFX_PACER_HR_S_OK || hr == GFX_PACER_HR_S_FALSE) && tok == f && tw == 1,
              "F12b stress(w=%d): title ORIGIN f=%llu hr=0x%x tok=%llu", windowed, (unsigned long long)f, hr, (unsigned long long)tok);
        if (f >= 3ull && (f % 3ull) == 1ull && tok_hist) {
          uint64_t ft = tok_hist[f - 2ull];
          CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_DISPLAY_FLIP, GFX_PACER_TIMEOUT_INFINITE,
                                       0, 0u, 0u, 1, &ft, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK,
                "F12b stress(w=%d): DISPLAY_FLIP(f-2) S_OK", windowed);
        }
      }
      if (tok_hist) tok_hist[f] = tok;
      uint64_t seq = 0ull;
      uint32_t slot_idx = GFX_PACER_RING_CAP;
      CHECK(gfxFramePacerWaitPresentCapacity(&p, 0u, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK &&
            gfxFramePacerTryBeginPresent(&p, tok, f, 0u, windowed, &seq, &slot_idx, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK && seq == f && slot_idx < GFX_PACER_RING_CAP,
            "F12b stress(w=%d): BeginPresent f=%llu seq=%llu slot=%u", windowed, (unsigned long long)f, (unsigned long long)seq, slot_idx);
      atomic_store_explicit(&sc.submitted_fno, f, memory_order_release);
      atomic_store_explicit(&sc.submitted_seq, seq, memory_order_release);
    }
    atomic_store_explicit(&sc.done, 1, memory_order_release);
    pthread_join(gpu_thr, NULL);
    free(tok_hist);
    GfxFramePacerStats st;
    gfxFramePacerGetStats(&p, &st);
    CHECK(st.max_in_flight_observed <= 2u && st.current_in_flight == 0u &&
          st.frames_completed == single_frames && st.tokens_minted == single_frames &&
          st.handoff_wedge_recoveries == 0ull && st.present_wedge_recoveries == 0ull &&
          st.ring_evictions == 0ull && st.unimpl_total == 0ull,
          "F12b stress(w=%d): lag strictly <= 2 (max=%u cur=%u done=%llu tok=%llu hw=%llu pw=%llu unimpl=%llu)",
          windowed, st.max_in_flight_observed, st.current_in_flight,
          (unsigned long long)st.frames_completed, (unsigned long long)st.tokens_minted,
          (unsigned long long)st.handoff_wedge_recoveries, (unsigned long long)st.present_wedge_recoveries,
          (unsigned long long)st.unimpl_total);
    gfxFramePacerDestroy(&p);
  }

  // B. Many producers at once (3 producers, submit_mu, a GPU worker)
  for (int windowed = 0; windowed <= 1; windowed++) {
    GfxFramePacer p;
    CHECK(gfxFramePacerInit(&p, windowed) == 0, "F12b mp: init");
    PacerMultiProdCtx mp;
    memset(&mp, 0, sizeof mp);
    mp.p = &p;
    pthread_mutex_init(&mp.submit_mu, NULL);
    mp.windowed = windowed;
    mp.frames_per_prod = multi_per_prod;
    pthread_t gpu_thr, prod[3];
    CHECK(pthread_create(&gpu_thr, NULL, pacer_multi_gpu_worker, &mp) == 0, "F12b mp: spawn gpu");
    for (int i = 0; i < 3; i++) {
      CHECK(pthread_create(&prod[i], NULL, pacer_multi_producer_fn, &mp) == 0, "F12b mp: spawn prod %d", i);
    }
    for (int i = 0; i < 3; i++) pthread_join(prod[i], NULL);
    atomic_store_explicit(&mp.done, 1, memory_order_release);
    pthread_join(gpu_thr, NULL);
    pthread_mutex_destroy(&mp.submit_mu);
    GfxFramePacerStats st;
    gfxFramePacerGetStats(&p, &st);
    uint64_t total = 3ull * (uint64_t)multi_per_prod;
    uint64_t expected_dnw = 3ull * (uint64_t)((multi_per_prod + 3u) / 4u);
    CHECK(atomic_load(&mp.order_violations) == 0 && st.max_in_flight_observed <= 2u &&
          st.current_in_flight == 0u && st.frames_completed == total &&
          st.do_not_wait_drops == expected_dnw && st.presents_do_not_wait == expected_dnw &&
          st.handoff_wedge_recoveries == 0ull && st.present_wedge_recoveries == 0ull &&
          st.ring_evictions == 0ull,
          "F12b mp(w=%d): strict monotonic submission, lock-free DNW & lag<=2 (viol=%d max=%u cur=%u done=%llu/%llu dnw=%llu/%llu)",
          windowed, atomic_load(&mp.order_violations), st.max_in_flight_observed, st.current_in_flight,
          (unsigned long long)st.frames_completed, (unsigned long long)total,
          (unsigned long long)st.do_not_wait_drops, (unsigned long long)expected_dnw);
    gfxFramePacerDestroy(&p);
  }

  // C. Repeated 3-thread shutdown wakeup stress
  for (int it = 0; it < stop_iters; it++) {
    GfxFramePacer ps;
    CHECK(gfxFramePacerInit(&ps, 1) == 0, "F12b sd stress: init %d", it);
    uint64_t t1 = 0, t2 = 0, s1 = 0, s2 = 0;
    CHECK(gfxFramePacerWaitEvent(&ps, GFX_FRAME_EVENT_ORIGIN, 0u, 0, 0u, 0u, 1, &t1, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK, "sd t1");
    CHECK(gfxFramePacerTryBeginPresent(&ps, t1, 1ull, 0u, 1, &s1, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK, "sd p1");
    CHECK(gfxFramePacerWaitEvent(&ps, GFX_FRAME_EVENT_ORIGIN, 0u, 0, 0u, 0u, 1, &t2, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK, "sd t2");
    CHECK(gfxFramePacerTryBeginPresent(&ps, t2, 2ull, 0u, 1, &s2, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK, "sd p2");
    PacerShutdownWaiter waiters[3] = {
      {.p = &ps, .mode = 0, .tok = 0ull, .started = 0, .hr_out = 99u, .tok_out = 99ull},
      {.p = &ps, .mode = 1, .tok = t1,   .started = 0, .hr_out = 99u, .tok_out = 99ull},
      {.p = &ps, .mode = 2, .tok = 3ull, .started = 0, .hr_out = 99u, .tok_out = 99ull},
    };
    pthread_t thrs[3];
    for (int i = 0; i < 3; i++) pthread_create(&thrs[i], NULL, pacer_shutdown_waiter_fn, &waiters[i]);
    for (int i = 0; i < 3; i++) {
      while (!atomic_load_explicit(&waiters[i].started, memory_order_acquire)) usleep(20);
    }
    usleep(1000);
    gfxFramePacerShutdown(&ps);
    for (int i = 0; i < 3; i++) pthread_join(thrs[i], NULL);
    CHECK(atomic_load(&waiters[0].hr_out) == GFX_PACER_HR_S_FALSE && atomic_load(&waiters[0].tok_out) == 0ull,
          "F12b sd: ORIGIN wakes S_FALSE without writing *pToken");
    CHECK(atomic_load(&waiters[1].hr_out) == GFX_PACER_HR_S_FALSE,
          "F12b sd: DISPLAY_FLIP wakes S_FALSE");
    CHECK(atomic_load(&waiters[2].hr_out) == GFX_PACER_HR_S_FALSE && atomic_load(&waiters[2].tok_out) == 0ull,
          "F12b sd: BeginPresent wakes S_FALSE + seq=0");
    gfxFramePacerDestroy(&ps);
  }
}

static void test_f12b_frame_pacer(int neg_only) {
  char ubuf[256];

  if (neg_only) {
    // 1. Unknown modes and flags in any of the 4 calls count in unimpl_total, set unimpl_mask, are logged once, and return S_OK (PresentX is never
    // dropped for an unknown flag, an unknown wait mode never gives S_FALSE).
    GfxFramePacer p;
    CHECK(gfxFramePacerInit(&p, 0) == 0, "F12b neg: init");
    CHECK(gfxFramePacerSetInterval(&p, 0u, 3u, 0u, 0, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK && ubuf[0] != '\0',
          "F12b neg: interval=0 counts UNIMPL + one-time log + S_OK");
    // Repeat must increment counter but suppress duplicate log line
    CHECK(gfxFramePacerSetInterval(&p, 33333u, 0u, 0u, 0, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK && ubuf[0] == '\0',
          "F12b neg: repeat invalid interval suppresses duplicate log + S_OK");
    CHECK(gfxFramePacerSetInterval(&p, 33333u, 3u, GFX_FRAME_INTERVAL_FLAG_60FPS_PLUS, 0, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK && ubuf[0] != '\0',
          "F12b neg: 60FPS_PLUS unobserved returns S_OK + one-time log");
    CHECK(gfxFramePacerSetInterval(&p, 33333u, 3u, 0u, 1, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK && ubuf[0] != '\0',
          "F12b neg: non-null output unobserved returns S_OK + one-time log");
    CHECK(gfxFramePacerSetInterval(&p, 33333u, 3u, 0x80u, 0, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK,
          "F12b neg: unknown interval flag counts UNIMPL + S_OK");

    CHECK(gfxFramePacerScheduleEvent(&p, GFX_FRAME_EVENT_DISPLAY_VBLANK, 0u, 0, 0u, 0u, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK && ubuf[0] != '\0',
          "F12b neg: Schedule VBLANK unobserved returns S_OK + one-time log");
    CHECK(gfxFramePacerScheduleEvent(&p, GFX_FRAME_EVENT_ORIGIN, 1000u, 1, 2u, GFX_SCHED_EVENT_FLAG_DISABLE_SIGNAL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK && ubuf[0] != '\0',
          "F12b neg: Schedule offset+ancil+DISABLE_SIGNAL unobserved returns S_OK + one-time log");
    CHECK(gfxFramePacerScheduleEvent(&p, 9u, 0u, 0, 0u, 0u, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK && ubuf[0] != '\0',
          "F12b neg: Schedule unknown event type counts UNIMPL + S_OK");
    CHECK(gfxFramePacerScheduleEvent(&p, GFX_FRAME_EVENT_ORIGIN, 0u, 0, 0u, 0x40u, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK,
          "F12b neg: Schedule unknown flag counts UNIMPL + S_OK");

    // N=2 frames, so that unsupported WaitFrameEventX modes are seen to return S_OK (not S_FALSE).
    uint64_t s1 = 0, s2 = 0;
    CHECK(gfxFramePacerWaitPresentCapacity(&p, 0x100u, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK && ubuf[0] != '\0' &&
          gfxFramePacerTryBeginPresent(&p, 1ull, 1ull, 0x100u, 0, &s1, NULL, NULL, 0) == GFX_PACER_HR_S_OK && s1 == 1ull,
          "F12b neg: PresentX unknown flag counts UNIMPL + one-time log + S_OK (never drops frame!)");
    CHECK(gfxFramePacerWaitPresentCapacity(&p, GFX_PRESENT_FLAG_IMMEDIATE | GFX_PRESENT_FLAG_PERSIST | GFX_PRESENT_FLAG_DISABLE_VRR, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK && ubuf[0] != '\0' &&
          gfxFramePacerTryBeginPresent(&p, 2ull, 2ull, GFX_PRESENT_FLAG_IMMEDIATE | GFX_PRESENT_FLAG_PERSIST | GFX_PRESENT_FLAG_DISABLE_VRR, 0, &s2, NULL, NULL, 0) == GFX_PACER_HR_S_OK && s2 == 2ull,
          "F12b neg: PresentX unobserved flags (IMMEDIATE/PERSIST/DISABLE_VRR) log once + count + S_OK");

    uint64_t tok = 0x1234ull;
    int tw = 99;
    CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_DISPLAY_VBLANK, 0u, 0, 0u, 0u, 1, &tok, &tw, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK && ubuf[0] != '\0' && tw == 0,
          "F12b neg: Wait VBLANK unobserved returns S_OK + one-time log");
    CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_ORIGIN, 0u, 1, 1u, GFX_WAIT_EVENT_FLAG_WAIT_ALL, 1, &tok, &tw, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK && ubuf[0] != '\0' && tw == 0,
          "F12b neg: Wait ancil+WAIT_ALL returns S_OK even at in_flight=2 (does NOT fall into S_FALSE)");
    CHECK(gfxFramePacerWaitEvent(&p, 7u, 0u, 0, 0u, 0u, 1, &tok, &tw, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK && ubuf[0] != '\0',
          "F12b neg: Wait unknown event type counts UNIMPL + S_OK");
    CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_ORIGIN, 0u, 0, 0u, 0x80u, 1, &tok, &tw, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK,
          "F12b neg: Wait unknown flag counts UNIMPL + S_OK");
    uint64_t proc_tok = 1ull;
    CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_DISPLAY_FLIP, 0u, 0, 0u, GFX_WAIT_EVENT_FLAG_PROC_ON_TIMEOUT, 1, &proc_tok, &tw, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK && ubuf[0] != '\0',
          "F12b neg: Wait DISPLAY_FLIP + PROCESS_TOKEN_ON_TIMEOUT counts UNIMPL + S_OK");

    // A DISPLAY_FLIP token that was never presented returns S_FALSE and counts as unimplemented
    uint64_t unpres_tok = 999ull;
    CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_DISPLAY_FLIP, 0u, 0, 0u, 0u, 1, &unpres_tok, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_FALSE && ubuf[0] != '\0',
          "F12b neg: Wait DISPLAY_FLIP with un-presented token fails loud + S_FALSE");
    // DISPLAY_FLIP with tok==0 and nothing in flight returns S_FALSE, counts as unimplemented and in flip_null_token_calls
    gfxFramePacerMarkGpuDone(&p, s1);
    gfxFramePacerMarkGpuDone(&p, s2);
    uint64_t null_tok = 0ull;
    CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_DISPLAY_FLIP, 0u, 0, 0u, 0u, 1, &null_tok, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_FALSE && ubuf[0] != '\0',
          "F12b neg: Idle DISPLAY_FLIP(tok=0) fails loud + S_FALSE");
    // What the bridge reports through gfxFramePacerNoteUnimpl (also color_space and scale_filter)
    gfxFramePacerNoteUnimpl(&p, GFX_PACER_UNIMPL_PRESENT_EXTRA_PLANES, "extra planes", ubuf, sizeof ubuf);
    CHECK(ubuf[0] != '\0', "F12b neg: extra planes one-time log");
    gfxFramePacerNoteUnimpl(&p, GFX_PACER_UNIMPL_PRESENT_ZERO_PLANES, "zero planes", ubuf, sizeof ubuf);
    CHECK(ubuf[0] != '\0', "F12b neg: zero planes one-time log");
    gfxFramePacerNoteUnimpl(&p, GFX_PACER_UNIMPL_PRESENT_PLANE_MODE, "plane mode", ubuf, sizeof ubuf);
    CHECK(ubuf[0] != '\0', "F12b neg: plane mode one-time log");
    // Passing NULL buffer must not swallow the one-time UNIMPL log for a subsequent caller.
    gfxFramePacerNoteUnimpl(&p, GFX_PACER_UNIMPL_PRESENT_COLOR_SCALE, "color/scale", NULL, 0u);
    gfxFramePacerNoteUnimpl(&p, GFX_PACER_UNIMPL_PRESENT_COLOR_SCALE, "color/scale", ubuf, sizeof ubuf);
    CHECK(ubuf[0] != '\0', "F12b neg: NULL buffer must NOT swallow one-time UNIMPL log");

    GfxFramePacerStats st;
    gfxFramePacerGetStats(&p, &st);
    const uint32_t expected_bits =
        GFX_PACER_UNIMPL_INTERVAL_INVALID | GFX_PACER_UNIMPL_INTERVAL_60FPS_PLUS |
        GFX_PACER_UNIMPL_INTERVAL_OUTPUT | GFX_PACER_UNIMPL_SCHED_VBLANK |
        GFX_PACER_UNIMPL_SCHED_OFFSET | GFX_PACER_UNIMPL_SCHED_ANCILLARY |
        GFX_PACER_UNIMPL_SCHED_DISABLE_SIGNAL | GFX_PACER_UNIMPL_SCHED_INVALID |
        GFX_PACER_UNIMPL_WAIT_VBLANK | GFX_PACER_UNIMPL_WAIT_ANCILLARY |
        GFX_PACER_UNIMPL_WAIT_ALL | GFX_PACER_UNIMPL_WAIT_INVALID |
        GFX_PACER_UNIMPL_WAIT_PROC_NON_ORIGIN | GFX_PACER_UNIMPL_WAIT_FLIP_UNPRESENTED |
        GFX_PACER_UNIMPL_PRESENT_UNKNOWN_FLAGS | GFX_PACER_UNIMPL_PRESENT_IMMEDIATE |
        GFX_PACER_UNIMPL_PRESENT_PERSIST | GFX_PACER_UNIMPL_PRESENT_DISABLE_VRR |
        GFX_PACER_UNIMPL_PRESENT_EXTRA_PLANES | GFX_PACER_UNIMPL_PRESENT_ZERO_PLANES |
        GFX_PACER_UNIMPL_PRESENT_PLANE_MODE | GFX_PACER_UNIMPL_WAIT_FLIP_NULL_IDLE |
        GFX_PACER_UNIMPL_PRESENT_COLOR_SCALE;
    CHECK((st.unimpl_mask & expected_bits) == expected_bits && st.unimpl_total >= 25ull &&
          st.flip_null_token_calls == 1ull,
          "F12b neg: all 23 unobserved/invalid categories counted (mask=0x%x total=%llu null_flip=%llu)",
          st.unimpl_mask, (unsigned long long)st.unimpl_total, (unsigned long long)st.flip_null_token_calls);
    gfxFramePacerDestroy(&p);

    // 2. Shutdown wakeup: 3 threads blocked in ORIGIN, DISPLAY_FLIP, and BeginPresent all wake cleanly.
    run_f12b_stress_suite(4ull, 2u, 1);
    return;
  }

  // The pacer

  // 1. The game's own rhythm; N=2 is fixed (not taken from period=3); timeout=0 only looks; *pToken stays as it is when ORIGIN times out without
  // PROCESS_TOKEN_ON_TIMEOUT.
  {
    GfxFramePacer p;
    CHECK(gfxFramePacerInit(&p, 0) == 0, "F12b: init headless");
    CHECK(gfxFramePacerSetInterval(&p, 33333u, 3u, 0u, 0, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK && ubuf[0] == '\0',
          "F12b: SetFrameIntervalX(33333, period=3, flags=0) S_OK clean");
    CHECK(gfxFramePacerScheduleEvent(&p, GFX_FRAME_EVENT_ORIGIN, 0u, 0, 0u, 0u, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK && ubuf[0] == '\0',
          "F12b: Schedule ORIGIN S_OK clean");
    CHECK(gfxFramePacerScheduleEvent(&p, GFX_FRAME_EVENT_DISPLAY_FLIP, 0u, 0, 0u, 0u, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK && ubuf[0] == '\0',
          "F12b: Schedule DISPLAY_FLIP S_OK clean");

    uint64_t tok1 = 0, tok2 = 0, tok3 = 0, seq1 = 0, seq2 = 0, seq3 = 0;
    int tw = 0;
    CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_ORIGIN, 0u, 0, 0u, GFX_WAIT_EVENT_FLAG_PROC_ON_TIMEOUT, 1, &tok1, &tw, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK && tok1 == 1ull && tw == 1,
          "F12b: f1 ORIGIN S_OK tok=1");
    CHECK(gfxFramePacerSetInterval(&p, 33333u, 3u, 0u, 0, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK, "F12b: repeat SetInterval");
    CHECK(gfxFramePacerTryBeginPresent(&p, tok1, 1ull, 0u, 0, &seq1, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK && seq1 == 1ull,
          "F12b: f1 PresentX accepted seq=1");

    CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_ORIGIN, 0u, 0, 0u, GFX_WAIT_EVENT_FLAG_PROC_ON_TIMEOUT, 1, &tok2, &tw, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK && tok2 == 2ull && tw == 1,
          "F12b: f2 ORIGIN S_OK tok=2");
    CHECK(gfxFramePacerTryBeginPresent(&p, tok2, 2ull, 0u, 0, &seq2, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK && seq2 == 2ull,
          "F12b: f2 PresentX accepted seq=2");

    // in_flight == 2 (the period was 3, N is 2): ORIGIN with timeout=0 and flags=0 must return S_FALSE at once, leave *pToken alone (tw==0) and make
    // no token.
    uint64_t t_poll = 777ull;
    tw = 99;
    CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_ORIGIN, 0u, 0, 0u, 0u, 1, &t_poll, &tw, ubuf, sizeof ubuf) == GFX_PACER_HR_S_FALSE && t_poll == 777ull && tw == 0,
          "F12b: ORIGIN timeout=0 flags=0 while in_flight=2 returns S_FALSE + preserves *pToken (got tok=%llu tw=%d)",
          (unsigned long long)t_poll, tw);
    // Title's observed mode: timeout=0 + PROCESS_TOKEN_ON_TIMEOUT returns S_FALSE + single premature token 3.
    CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_ORIGIN, 0u, 0, 0u, GFX_WAIT_EVENT_FLAG_PROC_ON_TIMEOUT, 1, &tok3, &tw, ubuf, sizeof ubuf) == GFX_PACER_HR_S_FALSE && tok3 == 3ull && tw == 1,
          "F12b: f3 ORIGIN timeout=0 PROCESS_TOKEN returns S_FALSE + premature tok=3");
    // Polling again before PresentX must reuse tok=3 (no token inflation!).
    uint64_t tok3_dup = 0ull;
    CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_ORIGIN, 0u, 0, 0u, GFX_WAIT_EVENT_FLAG_PROC_ON_TIMEOUT, 1, &tok3_dup, &tw, ubuf, sizeof ubuf) == GFX_PACER_HR_S_FALSE && tok3_dup == 3ull && tw == 1,
          "F12b: repeated ORIGIN poll reuses premature tok=3 (no token inflation)");
    // DISPLAY_FLIP poll (timeout=0) for tok1 while frame 1 incomplete -> S_FALSE
    uint64_t flip_tok = tok1;
    CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_DISPLAY_FLIP, 0u, 0, 0u, 0u, 1, &flip_tok, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_FALSE,
          "F12b: DISPLAY_FLIP poll for incomplete tok1 returns S_FALSE");
    // Complete GPU for seq1 (headless: GPU completion alone suffices)
    gfxFramePacerMarkGpuDone(&p, seq1);
    CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_DISPLAY_FLIP, 0u, 0, 0u, 0u, 1, &flip_tok, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK,
          "F12b: headless GPU completion alone satisfies DISPLAY_FLIP(tok1)");
    CHECK(gfxFramePacerTryBeginPresent(&p, tok3, 3ull, 0u, 0, &seq3, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK && seq3 == 3ull,
          "F12b: f3 PresentX accepted after f1 completed");
    gfxFramePacerMarkGpuDone(&p, seq2);
    gfxFramePacerMarkGpuDone(&p, seq3);

    GfxFramePacerStats st;
    gfxFramePacerGetStats(&p, &st);
    CHECK(st.max_in_flight_limit == 2u && st.max_in_flight_observed == 2u && st.current_in_flight == 0u &&
          st.tokens_minted == 3ull && st.frames_completed == 3ull && st.unimpl_total == 0ull,
          "F12b: headless cadence stats exact (max=%u cur=%u tok=%llu done=%llu unimpl=%llu)",
          st.max_in_flight_observed, st.current_in_flight, (unsigned long long)st.tokens_minted,
          (unsigned long long)st.frames_completed, (unsigned long long)st.unimpl_total);
    gfxFramePacerDestroy(&p);
  }

  // 2. Storm-style polling test: 200 frames, 1..7 ORIGIN timeout=0 polls per frame -> exactly 1 token/frame.
  {
    GfxFramePacer p;
    CHECK(gfxFramePacerInit(&p, 0) == 0, "F12b poll: init");
    uint64_t seqs[205] = {0};
    uint64_t next_done = 1ull;
    for (uint64_t f = 1ull; f <= 200ull; f++) {
      uint64_t tok = 0ull;
      int tw = 0;
      for (uint32_t k = 0; k < (uint32_t)(f % 7u + 1u); k++) {
        uint32_t hr = gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_ORIGIN, 0u, 0, 0u, 0u, 1, &tok, &tw, ubuf, sizeof ubuf);
        if (hr == GFX_PACER_HR_S_OK) break;
        CHECK(hr == GFX_PACER_HR_S_FALSE && tw == 0, "F12b poll: blocked poll returns S_FALSE + tw=0");
      }
      if (!tw) {
        gfxFramePacerMarkGpuDone(&p, seqs[next_done++]);
        CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_ORIGIN, 0u, 0, 0u, 0u, 1, &tok, &tw, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK && tok == f && tw == 1,
              "F12b poll: first S_OK after completion mints exact token f=%llu (got %llu)",
              (unsigned long long)f, (unsigned long long)tok);
      }
      uint64_t tok_again = 0ull;
      CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_ORIGIN, 0u, 0, 0u, 0u, 1, &tok_again, &tw, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK && tok_again == tok && tw == 1,
            "F12b poll: extra S_OK before PresentX reuses token");
      uint64_t seq = 0ull;
      CHECK(gfxFramePacerTryBeginPresent(&p, tok, f, 0u, 0, &seq, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK, "F12b poll: present");
      seqs[f] = seq;
    }
    while (next_done <= 200ull) gfxFramePacerMarkGpuDone(&p, seqs[next_done++]);
    GfxFramePacerStats st;
    gfxFramePacerGetStats(&p, &st);
    CHECK(st.tokens_minted == 200ull && st.max_in_flight_observed == 2u && st.frames_completed == 200ull && st.unimpl_total == 0ull,
          "F12b poll: 200 frames -> exact 200 tokens, max_in_flight=2 (got tok=%llu max=%u done=%llu)",
          (unsigned long long)st.tokens_minted, st.max_in_flight_observed, (unsigned long long)st.frames_completed);
    gfxFramePacerDestroy(&p);
  }

  // 3. In a window a frame is complete with its GPU work and the exact frame_no handed over; completions of two queues out of order; which drop
  // belongs to which frame; waiters already blocked wake up; the last resort in BeginPresent; DO_NOT_WAIT gives WAS_STILL_DRAWING; exact tokens;
  // CancelPresent.
  {
    GfxFramePacer p;
    CHECK(gfxFramePacerInit(&p, 0) == 0, "F12b win: init");
    gfxFramePacerSetHasWindow(&p, 1);
    uint64_t t1 = 0, t2 = 0, s1 = 0, s2 = 0;
    uint32_t sl1 = 99u, sl2 = 99u;
    CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_ORIGIN, 0u, 0, 0u, 0u, 1, &t1, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK, "F12b win: t1");
    CHECK(gfxFramePacerTryBeginPresent(&p, t1, 10ull, 0u, 1, &s1, &sl1, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK && sl1 < GFX_PACER_RING_CAP, "F12b win: p1");
    CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_ORIGIN, 0u, 0, 0u, 0u, 1, &t2, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK, "F12b win: t2");
    CHECK(gfxFramePacerTryBeginPresent(&p, t2, 11ull, 0u, 1, &s2, &sl2, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK && sl2 < GFX_PACER_RING_CAP && sl2 != sl1, "F12b win: p2 distinct slot");

    // The exact frame_no: MarkPresented(11) must not complete frame 10.
    gfxFramePacerMarkGpuDone(&p, s1);
    gfxFramePacerMarkPresented(&p, 11ull);
    uint64_t ft1 = t1;
    CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_DISPLAY_FLIP, 0u, 0, 0u, 0u, 1, &ft1, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_FALSE,
          "F12b win: MarkPresented(11) must NOT complete frame 10");
    // Exact MarkPresented(10) completes frame 10.
    gfxFramePacerMarkPresented(&p, 10ull);
    CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_DISPLAY_FLIP, 0u, 0, 0u, 0u, 1, &ft1, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK,
          "F12b win: exact MarkPresented(10) + GPU done completes frame 10");
    // Frame 11 already had MarkPresented(11) before GPU done -> completes as soon as GPU finishes.
    uint64_t ft2 = t2;
    CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_DISPLAY_FLIP, 0u, 0, 0u, 0u, 1, &ft2, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_FALSE,
          "F12b win: presenter handoff alone does NOT satisfy DISPLAY_FLIP before GPU done");
    gfxFramePacerMarkGpuDone(&p, s2);
    CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_DISPLAY_FLIP, 0u, 0, 0u, 0u, 1, &ft2, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK,
          "F12b win: reverse order (presented then GPU done) satisfies DISPLAY_FLIP");

    // Out of order: seq2 completes before seq1, and seq1 must stay active.
    uint64_t o1 = 0, o2 = 0, os1 = 0, os2 = 0;
    CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_ORIGIN, 0u, 0, 0u, 0u, 1, &o1, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK, "F12b ooo: o1");
    CHECK(gfxFramePacerTryBeginPresent(&p, o1, 1001ull, 0u, 0, &os1, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK, "F12b ooo: p1");
    CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_ORIGIN, 0u, 0, 0u, 0u, 1, &o2, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK, "F12b ooo: o2");
    CHECK(gfxFramePacerTryBeginPresent(&p, o2, 1002ull, 0u, 0, &os2, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK, "F12b ooo: p2");
    gfxFramePacerMarkGpuDone(&p, os2); // Queue B finishes before Queue A.
    uint64_t qo1 = o1, qo2 = o2;
    CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_DISPLAY_FLIP, 0u, 0, 0u, 0u, 1, &qo2, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK,
          "F12b ooo: seq2 completed cleanly");
    CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_DISPLAY_FLIP, 0u, 0, 0u, 0u, 1, &qo1, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_FALSE,
          "F12b ooo: MarkGpuDone(seq2) must NOT prematurely complete lower seq1 from another queue!");
    gfxFramePacerMarkGpuDone(&p, os1);
    CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_DISPLAY_FLIP, 0u, 0, 0u, 0u, 1, &qo1, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK,
          "F12b ooo: seq1 completes once its own per-slot fence fires");

    // In a window a frame never completes by the global drop counters: only by MarkPresented(frame_no) or the slot's handoff_timeout_ms.
    uint64_t t3 = 0, t4 = 0, s3 = 0, s4 = 0;
    CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_ORIGIN, 0u, 0, 0u, 0u, 1, &t3, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK, "F12b r3-1: t3");
    CHECK(gfxFramePacerTryBeginPresent(&p, t3, 12ull, 0u, 1, &s3, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK, "F12b r3-1: p3");
    CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_ORIGIN, 0u, 0, 0u, 0u, 1, &t4, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK, "F12b r3-1: t4");
    CHECK(gfxFramePacerTryBeginPresent(&p, t4, 13ull, 0u, 1, &s4, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK, "F12b r3-1: p4");
    gfxFramePacerMarkGpuDone(&p, s3);
    gfxFramePacerMarkGpuDone(&p, s4);
    uint64_t ft3 = t3, ft4 = t4;
    CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_DISPLAY_FLIP, 0u, 0, 0u, 0u, 1, &ft3, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_FALSE &&
          gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_DISPLAY_FLIP, 0u, 0, 0u, 0u, 1, &ft4, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_FALSE,
          "F12b r3-1: both windowed frames stay pending after MarkGpuDone until exact MarkPresented or handoff timeout");
    gfxFramePacerMarkPresented(&p, 13ull);
    CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_DISPLAY_FLIP, 0u, 0, 0u, 0u, 1, &ft4, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK &&
          gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_DISPLAY_FLIP, 0u, 0, 0u, 0u, 1, &ft3, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_FALSE,
          "F12b r3-1: exact MarkPresented(13) completes frame 13 without touching frame 12");
    gfxFramePacerMarkPresented(&p, 12ull);
    CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_DISPLAY_FLIP, 0u, 0, 0u, 0u, 1, &ft3, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK,
          "F12b r3-1: exact MarkPresented(12) completes frame 12");
    GfxFramePacerStats st;
    gfxFramePacerGetStats(&p, &st);
    CHECK(st.current_in_flight == 0u, "F12b r3-1: in_flight drained cleanly (cur=%u)", st.current_in_flight);

    // DO_NOT_WAIT with in_flight < 2 is accepted and followed in a window; with in_flight == 2 it returns DXGI_ERROR_WAS_STILL_DRAWING at once;
    // gfxFramePacerNoteDoNotWaitDrop, which takes no lock, counts a failed trylock.
    uint64_t da = 0, db = 0, dc = 0;
    CHECK(gfxFramePacerTryBeginPresent(&p, 100ull, 20ull, GFX_PRESENT_FLAG_DO_NOT_WAIT, 1, &da, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK && ubuf[0] == '\0',
          "F12b dnw: accepted when in_flight < 2");
    gfxFramePacerMarkGpuDone(&p, da);
    uint64_t dtok = 100ull;
    CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_DISPLAY_FLIP, 0u, 0, 0u, 0u, 1, &dtok, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_FALSE,
          "F12b dnw: accepted windowed DO_NOT_WAIT still requires handoff");
    CHECK(gfxFramePacerTryBeginPresent(&p, 101ull, 21ull, 0u, 0, &db, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK, "F12b dnw: slot 2");
    CHECK(gfxFramePacerTryBeginPresent(&p, 102ull, 22ull, GFX_PRESENT_FLAG_DO_NOT_WAIT, 1, &dc, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_DXGI_ERROR_WAS_STILL_DRAWING && dc == 0ull && ubuf[0] == '\0',
          "F12b dnw: DO_NOT_WAIT at in_flight==2 returns DXGI_ERROR_WAS_STILL_DRAWING without blocking");
    gfxFramePacerNoteDoNotWaitDrop(&p);
    gfxFramePacerMarkPresented(&p, 20ull);
    gfxFramePacerMarkGpuDone(&p, db);
    gfxFramePacerGetStats(&p, &st);
    CHECK(st.presents_do_not_wait == 3ull && st.do_not_wait_drops == 2ull &&
          st.max_in_flight_observed == 2u && st.unimpl_total == 0ull && st.current_in_flight == 0u,
          "F12b dnw: stats exact (dnw=%llu drops=%llu max=%u unimpl=%llu cur=%u)",
          (unsigned long long)st.presents_do_not_wait, (unsigned long long)st.do_not_wait_drops,
          st.max_in_flight_observed, (unsigned long long)st.unimpl_total, st.current_in_flight);

    // A BeginPresent that is already blocked when MarkGpuDone starts handoff_timeout_ms: two frames in a window, handoff=25ms, last resort=600ms; 10
    // ms later MarkGpuDone comes for both and the handoff never does: the waiter wakes after about 25 ms with handoff_wedge_recoveries==2 and
    // present_wedge_recoveries==0.
    {
      GfxFramePacer pw;
      CHECK(gfxFramePacerInit(&pw, 1) == 0, "F12b b1-live: init");
      gfxFramePacerSetTimeouts(&pw, 25u, 600u);
      uint64_t lw1 = 0, lw2 = 0;
      CHECK(gfxFramePacerTryBeginPresent(&pw, 201ull, 30ull, 0u, 1, &lw1, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK, "F12b b1-live: p1");
      CHECK(gfxFramePacerTryBeginPresent(&pw, 202ull, 31ull, 0u, 1, &lw2, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK, "F12b b1-live: p2");
      PacerShutdownWaiter bw = {.p = &pw, .mode = 2, .tok = 203ull, .started = 0, .hr_out = 99u, .tok_out = 0ull};
      pthread_t bthr;
      CHECK(pthread_create(&bthr, NULL, pacer_shutdown_waiter_fn, &bw) == 0, "F12b b1-live: spawn blocked waiter");
      while (!atomic_load_explicit(&bw.started, memory_order_acquire)) usleep(50);
      usleep(10000); // ensure waiter is already blocked on backstop while gpu_done == 0
      struct timespec ts0 = {0}, ts1 = {0};
      clock_gettime(CLOCK_MONOTONIC, &ts0);
      gfxFramePacerMarkGpuDone(&pw, lw1);
      gfxFramePacerMarkGpuDone(&pw, lw2); // the handoff never arrives
      pthread_join(bthr, NULL);
      clock_gettime(CLOCK_MONOTONIC, &ts1);
      uint64_t t0_ns = (uint64_t)ts0.tv_sec * 1000000000ull + (uint64_t)ts0.tv_nsec;
      uint64_t t1_ns = (uint64_t)ts1.tv_sec * 1000000000ull + (uint64_t)ts1.tv_nsec;
      uint64_t wake_ms = (t1_ns >= t0_ns) ? ((t1_ns - t0_ns) / 1000000ull) : 0ull;
      uint64_t lw3 = atomic_load(&bw.tok_out);
      CHECK(atomic_load(&bw.hr_out) == GFX_PACER_HR_S_OK && lw3 == 3ull && wake_ms < 400ull,
            "F12b b1-live: already-blocked waiter armed handoff_timeout_ms on MarkGpuDone (hr=%u seq=%llu wake=%llums)",
            atomic_load(&bw.hr_out), (unsigned long long)lw3, (unsigned long long)wake_ms);
      gfxFramePacerMarkGpuDone(&pw, lw3);
      // Verify NULL-buffer expiry in MarkGpuDone does not swallow deferred one-time diagnostic on next caller.
      uint64_t lw4 = 0;
      CHECK(gfxFramePacerTryBeginPresent(&pw, 204ull, 33ull, 0u, 1, &lw4, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK, "F12b b1-null: p4");
      gfxFramePacerMarkGpuDone(&pw, lw4);
      usleep(35000);
      // Expire via MarkGpuDone(NULL diag) first, then call WaitPresentCapacity with a real buffer on a fresh pacer:
      GfxFramePacer pn;
      CHECK(gfxFramePacerInit(&pn, 1) == 0, "F12b null-diag: init");
      gfxFramePacerSetTimeouts(&pn, 15u, 200u);
      uint64_t ns1 = 0;
      CHECK(gfxFramePacerTryBeginPresent(&pn, 1ull, 1ull, 0u, 1, &ns1, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK, "F12b null-diag: p1");
      gfxFramePacerMarkGpuDone(&pn, ns1);
      usleep(25000);
      gfxFramePacerMarkGpuDone(&pn, 999ull); // triggers expiry with NULL diag buffer.
      ubuf[0] = '\0';
      CHECK(gfxFramePacerWaitPresentCapacity(&pn, 0u, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK && ubuf[0] != '\0',
            "F12b null-diag: NULL expiry in MarkGpuDone MUST emit deferred one-time diag to next caller!");
      gfxFramePacerDestroy(&pn);

      GfxFramePacerStats wst;
      gfxFramePacerGetStats(&pw, &wst);
      CHECK(wst.handoff_wedge_recoveries >= 2ull && wst.present_wedge_recoveries == 0ull,
            "F12b b1-live: recovered via handoff wedge (hw=%llu pw=%llu)",
            (unsigned long long)wst.handoff_wedge_recoveries, (unsigned long long)wst.present_wedge_recoveries);
      gfxFramePacerDestroy(&pw);
    }

    // BeginPresent's last resort (the GPU never completes 2 frames, 25 ms): 1) it frees the oldest place without calling tok 301's DISPLAY_FLIP
    // complete; 2) b1's ExecFence slot stays taken (fence_in_flight==1), so neither b3 nor a wrap of the 64-frame ring uses sl1 while b1's signal is
    // pending; 3) a late MarkGpuDone(b1) frees sl1 and touches neither in_flight, frames_completed, DISPLAY_FLIP(301) nor b2 and b3.
    gfxFramePacerSetTimeouts(&p, 20u, 25u);
    uint64_t b1 = 0, b2 = 0, b3 = 0;
    uint32_t bsl1 = 99u, bsl2 = 99u, bsl3 = 99u;
    CHECK(gfxFramePacerTryBeginPresent(&p, 301ull, 40ull, 0u, 0, &b1, &bsl1, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK, "F12b backstop: p1");
    CHECK(gfxFramePacerTryBeginPresent(&p, 302ull, 41ull, 0u, 0, &b2, &bsl2, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK && bsl2 != bsl1, "F12b backstop: p2");
    CHECK(gfxFramePacerWaitPresentCapacity(&p, 0u, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK && ubuf[0] != '\0' &&
          gfxFramePacerTryBeginPresent(&p, 303ull, 42ull, 0u, 0, &b3, &bsl3, NULL, 0) == GFX_PACER_HR_S_OK &&
          bsl3 != bsl1 && bsl3 != bsl2,
          "F12b backstop/R3-4: BeginPresent releases oldest wedged slot, logs once, and assigns distinct fence slot (sl1=%u sl2=%u sl3=%u)",
          bsl1, bsl2, bsl3);
    uint64_t unflipped_tok = 301ull;
    CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_DISPLAY_FLIP, 0u, 0, 0u, 0u, 1, &unflipped_tok, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_FALSE,
          "F12b r2-5: backstop release (gpu_done==0) must NOT fabricate DISPLAY_FLIP completion for tok 301!");
    // b2 and b3 complete, then 64 frames go round the ring while b1's fence is in flight: bsl1 must not be used.
    gfxFramePacerMarkGpuDone(&p, b2);
    gfxFramePacerMarkGpuDone(&p, b3);
    int reused_while_inflight = 0;
    for (uint32_t w = 0u; w < GFX_PACER_RING_CAP; w++) {
      uint64_t ws = 0ull;
      uint32_t wsl = 99u;
      CHECK(gfxFramePacerTryBeginPresent(&p, 400ull + w, 400ull + w, 0u, 0, &ws, &wsl, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK, "F12b r3-4 wrap: present");
      if (wsl == bsl1) reused_while_inflight = 1;
      gfxFramePacerMarkGpuDone(&p, ws);
    }
    CHECK(!reused_while_inflight,
          "F12b r3-4: backstop-released slot %u MUST NOT be reused across full 64-frame wrap while fence_in_flight==1!", bsl1);
    // A new frame (b4), then the late MarkGpuDone(b1): it must not lower in_flight, complete b4 or call DISPLAY_FLIP(301) complete, and must free
    // bsl1.
    uint64_t b4 = 0ull;
    uint32_t bsl4 = 99u;
    CHECK(gfxFramePacerTryBeginPresent(&p, 304ull, 43ull, 0u, 0, &b4, &bsl4, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK && bsl4 != bsl1, "F12b r3-4: p4");
    GfxFramePacerStats st_before, st_after;
    gfxFramePacerGetStats(&p, &st_before);
    gfxFramePacerMarkGpuDone(&p, b1); // the late GPU signal frees bsl1
    gfxFramePacerGetStats(&p, &st_after);
    uint64_t b4_tok = 304ull;
    CHECK(st_after.current_in_flight == st_before.current_in_flight &&
          st_after.frames_completed == st_before.frames_completed &&
          st_after.ring_evictions == 0ull &&
          gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_DISPLAY_FLIP, 0u, 0, 0u, 0u, 1, &unflipped_tok, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_FALSE &&
          gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_DISPLAY_FLIP, 0u, 0, 0u, 0u, 1, &b4_tok, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_FALSE,
          "F12b r3-4: late MarkGpuDone(b1) retires fence_in_flight without touching in_flight/completed/b4 (cur=%u->%u done=%llu->%llu)",
          st_before.current_in_flight, st_after.current_in_flight,
          (unsigned long long)st_before.frames_completed, (unsigned long long)st_after.frames_completed);
    gfxFramePacerMarkGpuDone(&p, b4);
    // bsl1 can be used again.
    int reused_after_retire = 0;
    for (uint32_t w = 0u; w < GFX_PACER_RING_CAP; w++) {
      uint64_t ws = 0ull;
      uint32_t wsl = 99u;
      CHECK(gfxFramePacerTryBeginPresent(&p, 600ull + w, 600ull + w, 0u, 0, &ws, &wsl, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK, "F12b r3-4 reuse: present");
      if (wsl == bsl1) reused_after_retire = 1;
      gfxFramePacerMarkGpuDone(&p, ws);
    }
    CHECK(reused_after_retire, "F12b r3-4: slot %u becomes reusable once late MarkGpuDone retires fence_in_flight", bsl1);
    gfxFramePacerGetStats(&p, &st);
    CHECK(st.present_wedge_recoveries == 1ull && st.ring_evictions == 0ull && st.current_in_flight == 0u,
          "F12b backstop/R3-4: present_wedge_recoveries==1 ring_evictions==0 (got pw=%llu ev=%llu cur=%u)",
          (unsigned long long)st.present_wedge_recoveries, (unsigned long long)st.ring_evictions, st.current_in_flight);

    // All 64 slots with fence_in_flight (last resort 1 ms): submit 65 fails with S_FALSE and submit 66 (DO_NOT_WAIT) with
    // DXGI_ERROR_WAS_STILL_DRAWING, no taken slot is overwritten, and freeing slot 0 lets submits in again.
    {
      GfxFramePacer pe;
      CHECK(gfxFramePacerInit(&pe, 0) == 0, "F12b r3-4 exhaust: init");
      gfxFramePacerSetTimeouts(&pe, 5u, 1u);
      uint64_t eseq[GFX_PACER_RING_CAP] = {0};
      uint32_t esl[GFX_PACER_RING_CAP] = {0};
      uint64_t seen_slots = 0ull;
      for (uint32_t i = 0u; i < GFX_PACER_RING_CAP; i++) {
        CHECK(gfxFramePacerWaitPresentCapacity(&pe, 0u, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK &&
              gfxFramePacerTryBeginPresent(&pe, 1000ull + i, 1000ull + i, 0u, 0, &eseq[i], &esl[i], ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK &&
              esl[i] < GFX_PACER_RING_CAP,
              "F12b r3-4 exhaust: fill slot %u", i);
        seen_slots |= (1ull << esl[i]);
      }
      CHECK(seen_slots == ~0ull, "F12b r3-4 exhaust: all 64 distinct fence slots occupied (mask=0x%llx)",
            (unsigned long long)seen_slots);
      uint64_t s65 = 999ull, s66 = 999ull, s67 = 0ull;
      uint32_t sl65 = 99u, sl66 = 99u, sl67 = 99u;
      ubuf[0] = '\0';
      CHECK(gfxFramePacerWaitPresentCapacity(&pe, 0u, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK &&
            gfxFramePacerTryBeginPresent(&pe, 2000ull, 2000ull, 0u, 0, &s65, &sl65, ubuf, sizeof ubuf) == GFX_PACER_HR_S_FALSE &&
            s65 == 0ull && ubuf[0] != '\0',
            "F12b r3-4 exhaust: submit 65 fails closed with S_FALSE + one-time diag (never overwrites occupied slot)");
      CHECK(gfxFramePacerTryBeginPresent(&pe, 2001ull, 2001ull, GFX_PRESENT_FLAG_DO_NOT_WAIT, 0, &s66, &sl66, ubuf, sizeof ubuf) == GFX_PACER_HR_DXGI_ERROR_WAS_STILL_DRAWING &&
            s66 == 0ull,
            "F12b r3-4 exhaust: submit 66 DO_NOT_WAIT fails closed with WAS_STILL_DRAWING");
      GfxFramePacerStats est;
      gfxFramePacerGetStats(&pe, &est);
      CHECK(est.ring_evictions == 2ull && est.do_not_wait_drops == 1ull && est.presents_accepted == GFX_PACER_RING_CAP,
            "F12b r3-4 exhaust: stats exact (ev=%llu dnw_drop=%llu acc=%llu)",
            (unsigned long long)est.ring_evictions, (unsigned long long)est.do_not_wait_drops,
            (unsigned long long)est.presents_accepted);
      // Retiring slot 0 via delayed MarkGpuDone frees only slot 0 -> submit 67 succeeds on exact slot esl[0].
      gfxFramePacerMarkGpuDone(&pe, eseq[0]);
      CHECK(gfxFramePacerTryBeginPresent(&pe, 2002ull, 2002ull, 0u, 0, &s67, &sl67, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK &&
            sl67 == esl[0],
            "F12b r3-4 exhaust: after retiring slot 0, submit 67 succeeds on exact slot %u (got %u)", esl[0], sl67);
      gfxFramePacerDestroy(&pe);
    }

    // Exact tokens in DISPLAY_FLIP, and CancelPresent
    uint64_t pt = 0, sx = 0, s0 = 0, sc = 0;
    CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_ORIGIN, 0u, 0, 0u, 0u, 1, &pt, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK && pt > 0ull,
          "F12b b5: mint pending_token");
    CHECK(gfxFramePacerTryBeginPresent(&p, 99999ull, 50ull, 0u, 0, &sx, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK, "F12b b5: unrelated tok");
    gfxFramePacerMarkGpuDone(&p, sx);
    CHECK(gfxFramePacerTryBeginPresent(&p, 0ull, 51ull, 0u, 0, &s0, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK, "F12b b5: null tok");
    gfxFramePacerMarkGpuDone(&p, s0);
    uint64_t pt_check = 0;
    CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_ORIGIN, 0u, 0, 0u, 0u, 1, &pt_check, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK && pt_check == pt,
          "F12b b5: pending_token survived unrelated 99999 and null-token presents (expected %llu got %llu)",
          (unsigned long long)pt, (unsigned long long)pt_check);
    uint64_t unk500 = 500ull;
    CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_DISPLAY_FLIP, 0u, 0, 0u, 0u, 1, &unk500, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_FALSE,
          "F12b b5: unknown token 500 < 99999 returns S_FALSE (never silent S_OK)");
    uint64_t pend_q = pt;
    CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_DISPLAY_FLIP, 0u, 0, 0u, 0u, 1, &pend_q, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_FALSE,
          "F12b b5: pending token before PresentX returns S_FALSE");
    CHECK(gfxFramePacerTryBeginPresent(&p, 77777ull, 52ull, 0u, 0, &sc, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK, "F12b b6: reserve cancel");
    gfxFramePacerCancelPresent(&p, sc);
    uint64_t ctok = 77777ull;
    CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_DISPLAY_FLIP, 0u, 0, 0u, 0u, 1, &ctok, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_FALSE,
          "F12b b6: cancelled slot token is NOT reported as completed");
    gfxFramePacerDestroy(&p);
  }

  // 4. Random completions and many producers on several threads (without and with a window)
  run_f12b_stress_suite(60ull, 20u, 2);

  // 5. Verify gfxFrontWriteCountersJson emits structured present_dropped + full pacer telemetry cleanly.
  {
    char tmp_json[512];
    snprintf(tmp_json, sizeof tmp_json, "%s/xn_f12b_cnt_XXXXXX", tmp_dir());
    int fd = mkstemp(tmp_json);
    CHECK(fd >= 0, "F12b json: mkstemp");
    if (fd >= 0) {
      close(fd);
      GfxAlwaysOnSummary sum = {0};
      sum.frames_submitted = 42ull;
      sum.present_dropped = 3ull;
      sum.pacer_max_in_flight = 2u;
      sum.pacer_tokens_minted = 42ull;
      sum.pacer_do_not_wait_drops = 1ull;
      sum.pacer_handoff_wedge_recoveries = 2ull;
      sum.pacer_present_wedge_recoveries = 1ull;
      sum.pacer_ring_evictions = 0ull;
      sum.pacer_flip_null_token_calls = 4ull;
      sum.pacer_unimpl_total = 0ull;
      CHECK(gfxFrontWriteCountersFile(tmp_json, NULL, NULL, NULL, NULL, &sum) == 0, "F12b json: write");
      size_t jlen = 0;
      uint8_t *jbuf = read_file_all(tmp_json, &jlen);
      CHECK(jbuf != NULL && jlen > 100u && jbuf[0] == '{' && jbuf[jlen - 2u] == '}' &&
            strstr((const char *)jbuf, "\"present_dropped\": 3,\n") != NULL &&
            strstr((const char *)jbuf, "\"pacer\": {\"max_in_flight_limit\": 2, \"max_in_flight_observed\": 2, \"tokens_minted\": 42, \"do_not_wait_drops\": 1, \"handoff_wedge_recoveries\": 2, \"present_wedge_recoveries\": 1, \"ring_evictions\": 0, \"flip_null_token_calls\": 4, \"unimpl_total\": 0, \"unimpl_mask\": 0},\n") != NULL,
            "F12b json: exact structured present_dropped and pacer object present");
      free(jbuf);
      unlink(tmp_json);
    }
  }
}

static void test_t2_exec_lag_and_commit_gap(int neg_only) {
  const uint64_t MS = 1000000ull;
  if (neg_only) {
    // 1) The lag of one queue by its own count: queue 3 holds 3 items while 26,359 ran on other queues. The difference of arrivals (arr - run_arr)
    // would say 26,359, over the limit of 400; queued_count says 3 (and 0 while run_arr==0).
    uint64_t buggy_cross_queue_lag = 100000ull - 73641ull;
    CHECK(buggy_cross_queue_lag == 26359ull, "T2 lag neg: contrast pre-fix cross-queue drift = 26359");
    CHECK(gfxFrontExecLag(3ull, 51564ull, 51564ull) == 3ull,
          "T2 lag neg: exact queued_count=3 must NOT inflate to 26359");
    CHECK(gfxFrontExecActiveQueued(3ull, 0ull) == 0ull,
          "T2 lag neg: held future-label queue with run_arr==0 must report 0 active queued");
    CHECK(gfxFrontExecLag(0ull, 124890ull, 124890ull) == 0ull,
          "T2 lag neg: idle queued_count=0 reports 0 lag");

    // 2) Underflow / NULL / non-monotonic clock guards.
    CHECK(gfxFrontExecTicketLag(49ull, 50ull) == 0ull, "T2 lag neg: committed < ended clamps to 0");
    CHECK(gfxFrontCommitGapSampleMs(NULL, 10ull, 5ull, 1000ull * MS) == 0ull,
          "T2 lag neg: NULL tracker safe");
    GfxCommitGapTracker tr = {0};
    uint64_t act = gfxFrontExecActiveQueued(3ull, 50000ull);
    CHECK(act == 3ull && gfxFrontCommitGapSampleMs(&tr, 100ull, act, 5000ull * MS) == 0ull,
          "T2 lag neg: first active queued sample arms timer at 0ms");
    CHECK(gfxFrontCommitGapSampleMs(&tr, 100ull, act, 4000ull * MS) == 0ull,
          "T2 lag neg: non-monotonic timestamp never underflows");
    // 3) A real stop of more than 2000 ms in the commits while exec is active must be found.
    CHECK(gfxFrontCommitGapSampleMs(&tr, 100ull, act, 7500ull * MS) == 2500ull,
          "T2 lag neg: real 2500ms commit stall caught (> 2000ms gate budget)");
    return;
  }

  // Positive tests:
  // 1) Idle executor (or held-only queue 3 with run_arr==0) over 240s keeps lag<=3 and commit_gap=0ms.
  GfxCommitGapTracker tr = {0};
  uint64_t max_lag = 0ull, max_gap = 0ull;
  for (uint64_t sec = 0u; sec <= 240u; sec += 3u) {
    uint64_t q_depth = (sec >= 120u && sec <= 126u) ? 3ull : 0ull; // held future WAIT_LABEL (L11542)
    uint64_t lag = gfxFrontExecLag(q_depth, 124890ull, 124890ull);
    uint64_t act = gfxFrontExecActiveQueued(q_depth, 0ull);
    uint64_t g = gfxFrontCommitGapSampleMs(&tr, 124890ull, act, sec * 1000ull * MS);
    if (lag > max_lag) max_lag = lag;
    if (g > max_gap) max_gap = g;
  }
  CHECK(max_lag == 3ull && max_gap == 0ull,
        "T2 lag: 240s idle + 6s held queue 3 must report max_lag=3 max_gap=0ms (got lag=%llu gap=%llu)",
        (unsigned long long)max_lag, (unsigned long long)max_gap);

  // 2) First active queued sample right after 240s idle must not attribute preceding idle time.
  uint64_t g0 = gfxFrontCommitGapSampleMs(&tr, 124890ull, gfxFrontExecActiveQueued(4ull, 90000ull), 240500ull * MS);
  CHECK(g0 == 0ull, "T2 lag: first active queued tick after idle must be 0ms (got %llu)", (unsigned long long)g0);
  // The commit goes on at the next 500 ms tick -> still 0 ms.
  uint64_t g1 = gfxFrontCommitGapSampleMs(&tr, 124891ull, gfxFrontExecActiveQueued(2ull, 90001ull), 241000ull * MS);
  CHECK(g1 == 0ull, "T2 lag: advancing commit resets gap to 0ms (got %llu)", (unsigned long long)g1);

  // 3) Real active stall immediately after busy tick (q_depth=2 persisted when commit advanced to 124891)
  //    measures exact 500ms -> 1000ms -> 2500ms without dropping the first 500ms.
  CHECK(gfxFrontCommitGapSampleMs(&tr, 124891ull, gfxFrontExecActiveQueued(2ull, 90001ull), 241500ull * MS) == 500ull,
        "T2 lag: 500ms stall measured accurately");
  CHECK(gfxFrontCommitGapSampleMs(&tr, 124891ull, gfxFrontExecActiveQueued(2ull, 90001ull), 242000ull * MS) == 1000ull,
        "T2 lag: 1000ms stall measured accurately");
  CHECK(gfxFrontCommitGapSampleMs(&tr, 124891ull, gfxFrontExecActiveQueued(2ull, 90001ull), 243500ull * MS) == 2500ull,
        "T2 lag: 2500ms stall measured accurately");
  // Going idle (or capture-paused reset passing 0) clears active & gap_start_ns cleanly.
  CHECK(gfxFrontCommitGapSampleMs(&tr, 124891ull, 0ull, 244000ull * MS) == 0ull && !tr.active && tr.gap_start_ns == 0ull,
        "T2 lag: going idle clears active and gap_start_ns");

  // 4) Exact queue depth and ticket lag max semantics.
  CHECK(gfxFrontExecTicketLag(58ull, 50ull) == 8ull, "T2 lag: active t_lag=8");
  CHECK(gfxFrontExecLag(5ull, 52ull, 49ull) == 5ull, "T2 lag: queued_count wins when larger");
  CHECK(gfxFrontExecLag(1ull, 58ull, 50ull) == 8ull, "T2 lag: t_lag wins when larger");
  CHECK(gfxFrontExecLag(23ull, 52436ull, 52413ull) == 23ull, "T2 lag: matches live max t_lag=23");
}

static void test_t3_cap_msaa_publish_gate(int neg_only) {
  if (neg_only) {
    // Negative controls: ANY non-MSAA unchecked record or corrupted msaa > unchecked must fail closed.
    CHECK(gfxFrontCaptureUncheckedAllowed(1u, 0u) == 0, "T3 msaa-pub neg: 1 non-MSAA unchecked refused");
    CHECK(gfxFrontCaptureUncheckedAllowed(2u, 1u) == 0, "T3 msaa-pub neg: 2 unchecked with 1 MSAA refused");
    CHECK(gfxFrontCaptureUncheckedAllowed(3u, 2u) == 0, "T3 msaa-pub neg: 3 unchecked with 2 MSAA refused");
    CHECK(gfxFrontCaptureUncheckedAllowed(1u, 2u) == 0, "T3 msaa-pub neg: corrupted msaa > unchecked refused");
    CHECK(gfxFrontCaptureUncheckedAllowed(0u, 1u) == 0, "T3 msaa-pub neg: corrupted 0 unchecked with 1 MSAA refused");
    CHECK(gfxFrontCaptureUncheckedAllowed(UINT32_MAX, 0u) == 0, "T3 msaa-pub neg: UINT32_MAX non-MSAA refused");
    return;
  }
  // 0 unchecked, or only MSAA ones unchecked, is allowed.
  CHECK(gfxFrontCaptureUncheckedAllowed(0u, 0u) == 1, "T3 msaa-pub: (0,0) allowed");
  CHECK(gfxFrontCaptureUncheckedAllowed(2u, 2u) == 1, "T3 msaa-pub: (2,2) MSAA-only allowed");
  CHECK(gfxFrontCaptureUncheckedAllowed(4u, 4u) == 1, "T3 msaa-pub: (4,4) MSAA-only allowed");
  // unchecked==0u alone would refuse (2,2); the helper accepts it, MSAA only, and refuses (2,1).
  CHECK((2u == 0u) == 0 && gfxFrontCaptureUncheckedAllowed(2u, 2u) == 1 && gfxFrontCaptureUncheckedAllowed(2u, 1u) == 0,
        "T3 msaa-pub: contrast pre-fix unchecked==0u vs MSAA-only gate");
}

typedef struct {
  pthread_mutex_t mu;
  pthread_cond_t  cv;
  uint32_t        async_pending;
  uint32_t        title_queue_held;
  uint32_t        completed;
  uint32_t        target;
  int             stop;
} AsyncMapDrainSim;

static void *async_map_drain_worker(void *arg) {
  AsyncMapDrainSim *sim = (AsyncMapDrainSim *)arg;
  for (;;) {
    pthread_mutex_lock(&sim->mu);
    while (sim->async_pending == 0u && !sim->stop) {
      pthread_cond_wait(&sim->cv, &sim->mu);
    }
    if (sim->async_pending == 0u && sim->stop) {
      pthread_mutex_unlock(&sim->mu);
      break;
    }
    // Drain in small bursts to let the producer hit the 128-pending backpressure bound.
    uint32_t batch = sim->async_pending > 16u ? 16u : sim->async_pending;
    for (uint32_t k = 0; k < batch; k++) {
      sim->async_pending = gfxFrontAsyncMapDec(sim->async_pending);
      sim->completed++;
    }
    pthread_cond_broadcast(&sim->cv);
    pthread_mutex_unlock(&sim->mu);
    usleep(50);
  }
  return NULL;
}

typedef struct {
  pthread_mutex_t mu;
  pthread_cond_t  cv;
  uint32_t        async_pending;
  int             capture_paused;
  int             waiter_parked;
  int             waiter_exited;
} AsyncMapCaptureWakeSim;

static void *async_map_capture_waiter(void *arg) {
  AsyncMapCaptureWakeSim *w = (AsyncMapCaptureWakeSim *)arg;
  pthread_mutex_lock(&w->mu);
  while (gfxFrontAsyncMapShouldWait(w->async_pending, GFX_FRONT_ASYNC_MAP_MAX_PENDING,
                                    0, 0, w->capture_paused)) {
    w->waiter_parked = 1;
    pthread_cond_broadcast(&w->cv);
    pthread_cond_wait(&w->cv, &w->mu);
  }
  w->waiter_exited = 1;
  pthread_cond_broadcast(&w->cv);
  pthread_mutex_unlock(&w->mu);
  return NULL;
}

static void test_t2_async_map_backpressure(int neg_only) {
  if (neg_only) {
    // 1) Shutdown / dead-executor / capture-paused / zero-limit guards must abort waiting immediately.
    CHECK(gfxFrontAsyncMapShouldWait(GFX_FRONT_ASYNC_MAP_MAX_PENDING, GFX_FRONT_ASYNC_MAP_MAX_PENDING, 1, 0, 0) == 0,
          "T2 async-map neg: stopping=1 must NOT wait at limit");
    CHECK(gfxFrontAsyncMapShouldWait(26290u, GFX_FRONT_ASYNC_MAP_MAX_PENDING, 1, 0, 0) == 0,
          "T2 async-map neg: stopping=1 must NOT wait above limit");
    CHECK(gfxFrontAsyncMapShouldWait(GFX_FRONT_ASYNC_MAP_MAX_PENDING, GFX_FRONT_ASYNC_MAP_MAX_PENDING, 0, 1, 0) == 0,
          "T2 async-map neg: exec_dead=1 must NOT wait at limit");
    CHECK(gfxFrontAsyncMapShouldWait(26290u, GFX_FRONT_ASYNC_MAP_MAX_PENDING, 0, 1, 0) == 0,
          "T2 async-map neg: exec_dead=1 must NOT wait above limit");
    CHECK(gfxFrontAsyncMapShouldWait(GFX_FRONT_ASYNC_MAP_MAX_PENDING, GFX_FRONT_ASYNC_MAP_MAX_PENDING, 0, 0, 1) == 0,
          "T2 async-map neg: capture_paused=1 must bypass wait at limit (prevents capture-v2 gate deadlock)");
    CHECK(gfxFrontAsyncMapShouldWait(26290u, GFX_FRONT_ASYNC_MAP_MAX_PENDING, 0, 0, 1) == 0,
          "T2 async-map neg: capture_paused=1 must bypass wait above limit");
    CHECK(gfxFrontAsyncMapShouldWait(26290u, 0u, 0, 0, 0) == 0,
          "T2 async-map neg: limit=0 degenerate guard must NOT wait");
    // 2) Underflow guard on decrement.
    CHECK(gfxFrontAsyncMapDec(0u) == 0u,
          "T2 async-map neg: decrement at 0 clamps cleanly to 0");
    // 3) Without a limit 26,290 MAPS items at the start exceed the lag of 400.
    CHECK(26290u > 400u && GFX_FRONT_ASYNC_MAP_MAX_PENDING < 400u &&
          gfxFrontAsyncMapShouldWait(GFX_FRONT_ASYNC_MAP_MAX_PENDING, GFX_FRONT_ASYNC_MAP_MAX_PENDING, 0, 0, 0) == 1,
          "T2 async-map neg: pre-fix 26290 > 400 vs bounded backpressure engages at 128 < 400");
    return;
  }

  // Positive tests:
  // 1) Exact boundary behavior of predicate and decrement helper.
  CHECK(GFX_FRONT_ASYNC_MAP_MAX_PENDING == 128u && GFX_FRONT_ASYNC_MAP_MAX_PENDING < 400u,
        "T2 async-map: default MAPS cap is 128 (< 400 TA §2.6 budget)");
  CHECK(gfxFrontAsyncMapShouldWait(0u, GFX_FRONT_ASYNC_MAP_MAX_PENDING, 0, 0, 0) == 0,
        "T2 async-map: 0 pending does not wait");
  CHECK(gfxFrontAsyncMapShouldWait(127u, GFX_FRONT_ASYNC_MAP_MAX_PENDING, 0, 0, 0) == 0,
        "T2 async-map: 127 pending does not wait");
  CHECK(gfxFrontAsyncMapShouldWait(128u, GFX_FRONT_ASYNC_MAP_MAX_PENDING, 0, 0, 0) == 1,
        "T2 async-map: 128 pending engages backpressure");
  CHECK(gfxFrontAsyncMapShouldWait(26290u, GFX_FRONT_ASYNC_MAP_MAX_PENDING, 0, 0, 0) == 1,
        "T2 async-map: 26290 pending engages backpressure");
  CHECK(gfxFrontAsyncMapShouldWait(128u, GFX_FRONT_ASYNC_MAP_MAX_PENDING, 0, 0, 1) == 0 &&
        gfxFrontAsyncMapShouldWait(512u, GFX_FRONT_ASYNC_MAP_MAX_PENDING, 0, 0, 1) == 0,
        "T2 async-map: capture_paused=1 bypasses backpressure at/above limit");
  CHECK(gfxFrontAsyncMapDec(128u) == 127u && gfxFrontAsyncMapDec(1u) == 0u,
        "T2 async-map: decrement steps cleanly");

  // 2) 2,000 maps from several threads with 256 held CopyPageMappingsBatchX items on title queues: at most 128 MAPS pending (< 400), the limit does
  // hold callers up (wait_hits > 0), and the held items never stop it.
  AsyncMapDrainSim sim;
  memset(&sim, 0, sizeof sim);
  pthread_mutex_init(&sim.mu, NULL);
  pthread_cond_init(&sim.cv, NULL);
  sim.title_queue_held = 256u; // separate from async_pending (is_async_map == 0)
  sim.target = 2000u;

  pthread_t th;
  CHECK(pthread_create(&th, NULL, async_map_drain_worker, &sim) == 0,
        "T2 async-map: spawn drain worker");
  uint32_t peak_pending = 0u;
  uint32_t wait_hits = 0u;
  for (uint32_t i = 0; i < sim.target; i++) {
    pthread_mutex_lock(&sim.mu);
    while (gfxFrontAsyncMapShouldWait(sim.async_pending, GFX_FRONT_ASYNC_MAP_MAX_PENDING, 0, 0, 0)) {
      wait_hits++;
      pthread_cond_wait(&sim.cv, &sim.mu);
    }
    sim.async_pending++;
    if (sim.async_pending > peak_pending) peak_pending = sim.async_pending;
    pthread_cond_broadcast(&sim.cv);
    pthread_mutex_unlock(&sim.mu);
  }
  pthread_mutex_lock(&sim.mu);
  sim.stop = 1;
  pthread_cond_broadcast(&sim.cv);
  pthread_mutex_unlock(&sim.mu);
  pthread_join(th, NULL);

  CHECK(peak_pending <= GFX_FRONT_ASYNC_MAP_MAX_PENDING,
        "T2 async-map: peak MAPS pending %u must stay <= %u",
        peak_pending, GFX_FRONT_ASYNC_MAP_MAX_PENDING);
  CHECK(wait_hits > 0u,
        "T2 async-map: 2000-map burst must engage backpressure (wait_hits=%u)", wait_hits);
  CHECK(sim.completed == sim.target && sim.async_pending == 0u && sim.title_queue_held == 256u,
        "T2 async-map: all %u MAPS items drained to 0 despite 256 held title-queue items (done=%u rem=%u held=%u)",
        sim.target, sim.completed, sim.async_pending, sim.title_queue_held);
  pthread_cond_destroy(&sim.cv);
  pthread_mutex_destroy(&sim.mu);

  // 3) A capture pause while a caller waits at async_pending == 128 and nothing drains MAPS: capture_paused = 1 and the broadcast must wake it.
  AsyncMapCaptureWakeSim wsim;
  memset(&wsim, 0, sizeof wsim);
  pthread_mutex_init(&wsim.mu, NULL);
  pthread_cond_init(&wsim.cv, NULL);
  wsim.async_pending = GFX_FRONT_ASYNC_MAP_MAX_PENDING;

  pthread_t wth;
  CHECK(pthread_create(&wth, NULL, async_map_capture_waiter, &wsim) == 0,
        "T2 async-map: spawn mid-wait capture-paused waiter");
  pthread_mutex_lock(&wsim.mu);
  while (!wsim.waiter_parked) {
    pthread_cond_wait(&wsim.cv, &wsim.mu);
  }
  CHECK(!wsim.waiter_exited, "T2 async-map: waiter must remain parked while capture_paused=0 and MAPS full");
  wsim.capture_paused = 1;
  pthread_cond_broadcast(&wsim.cv);
  pthread_mutex_unlock(&wsim.mu);
  pthread_join(wth, NULL);

  CHECK(wsim.waiter_exited == 1 && wsim.async_pending == GFX_FRONT_ASYNC_MAP_MAX_PENDING,
        "T2 async-map: mid-wait capture_paused=1 unblocked waiter cleanly despite MAPS staying at %u",
        wsim.async_pending);
  pthread_cond_destroy(&wsim.cv);
  pthread_mutex_destroy(&wsim.mu);
}

typedef struct {
  GfxFramePacer *p;
  uint64_t tok;
  _Atomic int started;
  _Atomic int done;
  _Atomic uint32_t hr;
} D11PacerFlipArg;

static void *d11_pacer_flip_waiter(void *raw) {
  D11PacerFlipArg *a = (D11PacerFlipArg *)raw;
  atomic_store_explicit(&a->started, 1, memory_order_release);
  uint64_t tok = a->tok;
  int written = 0;
  uint32_t hr = gfxFramePacerWaitEvent(a->p, GFX_FRAME_EVENT_DISPLAY_FLIP, 2000u,
                                       0, 0, 0, a->tok != 0ull, a->tok ? &tok : NULL, &written, NULL, 0);
  atomic_store_explicit(&a->hr, hr, memory_order_release);
  atomic_store_explicit(&a->done, 1, memory_order_release);
  return NULL;
}

static void test_d11_c7_pacer_fail_and_backstop_reclaim(void) {
  GfxFramePacer p;
  CHECK(gfxFramePacerInit(&p, 0) == 0, "C7 pacer init");
  // Very short backstop (5 ms) so BeginPresent backstop expires slots cleanly.
  gfxFramePacerSetTimeouts(&p, 5u, 5u);

  // 1. The last resort clears active and leaves fence_in_flight=1; gfxFramePacerFailPresent must clear that on inactive slots too, so that 100 rounds
  // never use up the ring of 64.
  uint64_t seqs[100];
  for (uint32_t i = 0; i < 100u; i++) {
    uint64_t s = 0;
    uint32_t slot = 0;
    uint32_t hr = gfxFramePacerWaitPresentCapacity(&p, 0, NULL, 0);
    if (hr == GFX_PACER_HR_S_OK) hr = gfxFramePacerTryBeginPresent(&p, 0, i + 1ull, 0, 0, &s, &slot, NULL, 0);
    CHECK(hr == GFX_PACER_HR_S_OK && s > 0, "C7 backstop+fail iter %u BeginPresent hr=0x%x", i, hr);
    seqs[i] = s;
    if (i >= 2u) {
      // From i>=2 slot i-2 was already freed that way (active=0, fence_in_flight=1); failing it now must clear fence_in_flight.
      gfxFramePacerFailPresent(&p, seqs[i - 2u]);
    }
  }
  gfxFramePacerFailPresent(&p, seqs[98]);
  gfxFramePacerFailPresent(&p, seqs[99]);
  GfxFramePacerStats st;
  gfxFramePacerGetStats(&p, &st);
  CHECK(st.ring_evictions == 0, "C7 backstop+fail must not leak fence_in_flight slots (evictions=%llu)", (unsigned long long)st.ring_evictions);
  CHECK(st.presents_failed == 100ull, "C7 presents_failed=%llu expected 100", (unsigned long long)st.presents_failed);
  CHECK(st.current_in_flight == 0u, "C7 current_in_flight=%u expected 0", st.current_in_flight);

  // 2. DISPLAY_FLIP(tok=0) waits on an active slot: FailPresent must give it GFX_PACER_HR_DXGI_ERROR_DEVICE_REMOVED, not S_OK.
  gfxFramePacerSetTimeouts(&p, 2000u, 2000u);
  uint64_t s_fail = 0;
  CHECK(gfxFramePacerTryBeginPresent(&p, 0, 200ull, 0, 0, &s_fail, NULL, NULL, 0) == GFX_PACER_HR_S_OK, "C7 null-tok fail BeginPresent");
  D11PacerFlipArg w_null = {.p = &p, .tok = 0};
  pthread_t th;
  CHECK(pthread_create(&th, NULL, d11_pacer_flip_waiter, &w_null) == 0, "C7 null-tok waiter create");
  while (!atomic_load_explicit(&w_null.started, memory_order_acquire)) usleep(100);
  usleep(5000);
  gfxFramePacerFailPresent(&p, s_fail);
  pthread_join(th, NULL);
  CHECK(atomic_load(&w_null.hr) == GFX_PACER_HR_DXGI_ERROR_DEVICE_REMOVED,
        "C7 null-token DISPLAY_FLIP on FailPresent must return DEVICE_REMOVED (got 0x%x)", atomic_load(&w_null.hr));

  //    - CancelPresent must return GFX_PACER_HR_S_FALSE (never S_OK!).
  uint64_t s_cancel = 0;
  CHECK(gfxFramePacerTryBeginPresent(&p, 0, 201ull, 0, 0, &s_cancel, NULL, NULL, 0) == GFX_PACER_HR_S_OK, "C7 null-tok cancel BeginPresent");
  D11PacerFlipArg w_cancel = {.p = &p, .tok = 0};
  CHECK(pthread_create(&th, NULL, d11_pacer_flip_waiter, &w_cancel) == 0, "C7 cancel waiter create");
  while (!atomic_load_explicit(&w_cancel.started, memory_order_acquire)) usleep(100);
  usleep(5000);
  gfxFramePacerCancelPresent(&p, s_cancel);
  pthread_join(th, NULL);
  CHECK(atomic_load(&w_cancel.hr) == GFX_PACER_HR_S_FALSE,
        "C7 null-token DISPLAY_FLIP on CancelPresent must return S_FALSE (got 0x%x)", atomic_load(&w_cancel.hr));

  // 3. DISPLAY_FLIP(tok=T) waits on an active slot: FailPresent must wake it at once with DEVICE_REMOVED, and the next call returns the same.
  uint64_t tok = 0;
  int tw = 0;
  CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_ORIGIN, 100u, 0, 0, 0, 1, &tok, &tw, NULL, 0) == GFX_PACER_HR_S_OK && tw && tok > 0, "C7 mint tok");
  uint64_t s_tok = 0;
  CHECK(gfxFramePacerTryBeginPresent(&p, tok, 202ull, 0, 0, &s_tok, NULL, NULL, 0) == GFX_PACER_HR_S_OK, "C7 tok BeginPresent");
  D11PacerFlipArg w_tok = {.p = &p, .tok = tok};
  CHECK(pthread_create(&th, NULL, d11_pacer_flip_waiter, &w_tok) == 0, "C7 tok waiter create");
  while (!atomic_load_explicit(&w_tok.started, memory_order_acquire)) usleep(100);
  usleep(5000);
  gfxFramePacerFailPresent(&p, s_tok);
  pthread_join(th, NULL);
  CHECK(atomic_load(&w_tok.hr) == GFX_PACER_HR_DXGI_ERROR_DEVICE_REMOVED,
        "C7 tokenized DISPLAY_FLIP on FailPresent must return DEVICE_REMOVED (got 0x%x)", atomic_load(&w_tok.hr));
  uint32_t post_hr = gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_DISPLAY_FLIP, 0u, 0, 0, 0, 1, &tok, &tw, NULL, 0);
  CHECK(post_hr == GFX_PACER_HR_DXGI_ERROR_DEVICE_REMOVED,
        "C7 post-failure tokenized DISPLAY_FLIP must return DEVICE_REMOVED (got 0x%x)", post_hr);

  gfxFramePacerDestroy(&p);
}

static uint32_t step10_buf_uav_cksum(const uint32_t w[7]) {
  uint32_t c = ~(w[0] ^ w[1] ^ w[2] ^ w[3] ^ w[4] ^ w[5] ^ w[6]);
  return c == 0xABDCFFFEu ? (c ^ 1u) : c;
}

extern int g_mock_atomic64;
static void check_color_uav_usage(TestEnv *e, D3D12_CPU_DESCRIPTOR_HANDLE cpu,
                                  D3D12_CPU_DESCRIPTOR_HANDLE visible, D3D12_RESOURCE_DESC desc) {
  GfxXsDevice *dev = e->xs_dev;
  D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_DEFAULT, 0, 0, 0, 0 };
  // Look at the published row before any API copy. A guest memcpy can expose it immediately.
  // An R32G32_TYPELESS UAV resource gets an RG32Uint (103) twin only when the device
  // supports 64-bit texture atomics; its RG32 UINT UAV row then carries ShaderAtomic (0x20).
  static const struct { uint32_t base, view, usage, a64, backing; } cases[] = {
    {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, 7, 0, 0},
    {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_R8G8B8A8_UNORM, 7, 0, 0},
    {DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32_UINT, 55, 0, 0},
    {15u /* R32G32_TYPELESS */, 17u /* R32G32_UINT */, 55, 1, 103},
    {15u /* R32G32_TYPELESS */, 17u /* R32G32_UINT */, 7, 0, 105},
    {18u /* R32G32_SINT */, 18u /* R32G32_SINT */, 7, 1, 104},
  };
  for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
    GfxXsResource *tex = NULL;
    desc.Format = cases[i].base;
    g_mock_atomic64 = (int)cases[i].a64;
    CHECK(dev->v->CreateCommittedResource(dev, &hp, 0, &desc, 0, NULL, &IID_ID3D12Resource, (void **)&tex) == S_OK,
          "UAV texture %u", i);
    if (!tex) continue;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {cases[i].view, D3D12_UAV_DIMENSION_TEXTURE2D, .Texture2D = {0}};
    dev->v->CreateUnorderedAccessView(dev, tex, NULL, &uav, cpu);
    uint64_t bad = 0;
    const uint32_t *words = memHostBegin(e->mem, cpu.ptr, 32, MEM_R, &bad);
    CHECK(words != NULL, "read UAV descriptor %u", i);
    if (words) {
      MockViewRow row = mockView(words[4]);
      memHostEnd(e->mem, cpu.ptr, 32);
      CHECK(row.live && row.read && row.write == row.read, "UAV row %u missing read/write view", i);
      CHECK(execTextureUsage(row.write) == cases[i].usage, "CPU UAV %u usage %u", i, execTextureUsage(row.write));
      dev->v->CopyDescriptorsSimple(dev, 1, visible, cpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
      CHECK(execTextureUsage(row.write) == cases[i].usage, "visible UAV %u usage %u", i, execTextureUsage(row.write));
      CHECK(!cases[i].backing || execTextureFormat(row.write) == cases[i].backing, "UAV %u backing format %u", i,
            execTextureFormat(row.write));
    }
    tex->v->Release(tex);
  }
  g_mock_atomic64 = 0;
}

static void *release_descriptor_heap(void *arg) {
  ID3D12DescriptorHeap *heap = arg;
  heap->v->Release(heap);
  return NULL;
}

static void test_buffer_descriptor_ranges(void) {
  TestEnv e;
  CHECK(env_init(&e), "descriptor range fixture");
  if (!e.inner_dev) return;
  uint64_t va = 0;
  CHECK(memReserve(e.mem, 0, MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &va) == MEM_OK, "reserve descriptors");
  CHECK(memCommit(e.mem, va, MEM_PAGE, MEM_R | MEM_W, 0) == MEM_OK, "commit descriptors");
  ID3D12Device2 *d = e.inner_dev;
  ID3D12DescriptorHeap *view = NULL, *overlap = NULL;
  D3D12_DESCRIPTOR_HEAP_DESC hd = { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, 0, 0 };
  CHECK(gfxCreateDescHeapAtVa(d, &hd, va, &IID_ID3D12DescriptorHeap, (void **)&view) == S_OK, "external view heap");
  D3D12_CPU_DESCRIPTOR_HANDLE at = {va}, next = {va + 32};
  D3D12_CONSTANT_BUFFER_VIEW_DESC cb = {.BufferLocation = va + 1024, .SizeInBytes = 256};
  d->v->CreateConstantBufferView(d, &cb, at);
  D3D12_SHADER_RESOURCE_VIEW_DESC srv = {.ViewDimension = D3D12_SRV_DIMENSION_BUFFER,
      .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
  srv.Buffer.FirstElement = 1;
  srv.Buffer.NumElements = 64;
  srv.Buffer.StructureByteStride = 16;
  const uint64_t cut = alarmed(XN_ALARM_LIMIT_CUT, "buffer view cut to its buffer"), behind = alarmed(XN_ALARM_LIMIT_CUT, "buffer view starts behind");
  gfxPlacedBufferView(d, 0, va + 512, 256, (const uint32_t *)&srv, next);
  CHECK(alarmed(XN_ALARM_LIMIT_CUT, "buffer view cut to its buffer") == cut + 1, "a view longer than its buffer is reported");
  uint32_t w[16];
  CHECK(memHostRead(e.mem, va, w, sizeof w, NULL) && w[0] == (uint32_t)cb.BufferLocation &&
        w[2] == 256 && w[8] == (uint32_t)(va + 528) && w[10] == 15 && e.faults == 0, "CBV and clamped placed SRV");
  D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {.ViewDimension = D3D12_UAV_DIMENSION_BUFFER};
  uav.Buffer.StructureByteStride = 16;
  uav.Buffer.NumElements = 4;
  uint32_t words[8];
  gfxPlacedBufferView(d, 1, va + 512, 256, (const uint32_t *)&uav, next);
  CHECK(memHostRead(e.mem, next.ptr, words, sizeof words, NULL) && words[0] == (uint32_t)(va + 512) &&
        words[2] == 4, "placed UAV in cached range");
  CHECK(alarmed(XN_ALARM_LIMIT_CUT, "buffer view cut to its buffer") == cut + 1, "a view that fits is not reported");
  (void)alarms_moved();
  xnAlarmPlantForTest("limit", 0);
  gfxPlacedBufferView(d, 1, va + 512, 256, (const uint32_t *)&uav, next);
  xnAlarmPlantForTest(NULL, 0);
  CHECK(memHostRead(e.mem, next.ptr, words, sizeof words, NULL) && words[2] == 2 && alarms_moved() == 1u << XN_ALARM_LIMIT_CUT, "plant limit: half the view is gone, its own alarm and no other");
  gfxPlacedBufferView(d, 1, va + 512, 256, (const uint32_t *)&uav, next);
  CHECK(memHostRead(e.mem, next.ptr, words, sizeof words, NULL) && words[2] == 4 && !alarms_moved(), "without the plant it is whole again");
  uav.Buffer.FirstElement = UINT64_MAX;
  gfxPlacedBufferView(d, 1, va + 512, 256, (const uint32_t *)&uav, next);
  CHECK(memHostRead(e.mem, next.ptr, words, sizeof words, NULL) && !memcmp(words, (uint32_t[8]){0}, sizeof words),
        "overflowing placed UAV clears prior contents");
  CHECK(alarmed(XN_ALARM_LIMIT_CUT, "buffer view starts behind") == behind + 1, "a view behind its buffer is reported");
  gfxPlacedBufferView(d, 0, va + 512, 256, (const uint32_t *)&srv, next);
  d->v->CreateConstantBufferView(d, &cb, (D3D12_CPU_DESCRIPTOR_HANDLE){va + 1});
  d->v->CreateConstantBufferView(d, &cb, (D3D12_CPU_DESCRIPTOR_HANDLE){va + 64});
  CHECK(e.faults == 2, "cached range rejects unaligned and past-end handles");
  hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
  CHECK(gfxCreateDescHeapAtVa(d, &hd, va, &IID_ID3D12DescriptorHeap, (void **)&overlap) == S_OK, "overlapping sampler");
  d->v->CreateConstantBufferView(d, NULL, at);
  CHECK(e.faults == 3, "new heap takes precedence over cached view");
  overlap->v->Release(overlap);
  d->v->CreateConstantBufferView(d, &cb, at);
  CHECK(e.faults == 3, "view restored after overlap removed");
  // The writing thread has a valid hint when a different thread removes the heap.
  pthread_t releaser;
  int started = pthread_create(&releaser, NULL, release_descriptor_heap, view) == 0;
  CHECK(started, "spawn descriptor heap releaser");
  if (started) pthread_join(releaser, NULL);
  else view->v->Release(view);
  d->v->CreateConstantBufferView(d, NULL, at);
  uint32_t after[16];
  CHECK(e.faults == 4 && memHostRead(e.mem, va, after, sizeof after, NULL) && !memcmp(w, after, sizeof w),
        "removed heap stays unwritable even while external memory is live");
  CHECK(memDecommit(e.mem, va, MEM_PAGE) == MEM_OK && memRelease(e.mem, va, MEM_PAGE) == MEM_OK, "release descriptors");
  env_destroy(&e);
}

static void test_d2_step10_copy_descriptors_memcpy(int neg) {
  TestEnv e;
  CHECK(env_init(&e) == 1, "step10 env_init");
  if (!e.xs_dev) return;
  GfxXsDevice *dev = e.xs_dev;
  uint32_t inc_v = dev->v->GetDescriptorHandleIncrementSize(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  uint32_t inc_s = dev->v->GetDescriptorHandleIncrementSize(dev, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
  uint32_t inc_r = dev->v->GetDescriptorHandleIncrementSize(dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

  D3D12_DESCRIPTOR_HEAP_DESC hd_cpu  = { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 256, 0, 0 };
  D3D12_DESCRIPTOR_HEAP_DESC hd_sv   = { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 256, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
  D3D12_DESCRIPTOR_HEAP_DESC hd_scpu = { D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 64, 0, 0 };
  D3D12_DESCRIPTOR_HEAP_DESC hd_ssv  = { D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 64, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
  D3D12_DESCRIPTOR_HEAP_DESC hd_rtv  = { D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 16, 0, 0 };
  GfxXsDescHeap *hcpu = NULL, *hsv = NULL, *hscpu = NULL, *hssv = NULL, *hrtv = NULL;
  CHECK(dev->v->CreateDescriptorHeap(dev, &hd_cpu,  &IID_ID3D12DescriptorHeap, (void **)&hcpu)  == S_OK, "step10 hcpu");
  CHECK(dev->v->CreateDescriptorHeap(dev, &hd_sv,   &IID_ID3D12DescriptorHeap, (void **)&hsv)   == S_OK, "step10 hsv");
  CHECK(dev->v->CreateDescriptorHeap(dev, &hd_scpu, &IID_ID3D12DescriptorHeap, (void **)&hscpu) == S_OK, "step10 hscpu");
  CHECK(dev->v->CreateDescriptorHeap(dev, &hd_ssv,  &IID_ID3D12DescriptorHeap, (void **)&hssv)  == S_OK, "step10 hssv");
  CHECK(dev->v->CreateDescriptorHeap(dev, &hd_rtv,  &IID_ID3D12DescriptorHeap, (void **)&hrtv)  == S_OK, "step10 hrtv");

  D3D12_HEAP_PROPERTIES hp_def = { D3D12_HEAP_TYPE_DEFAULT, 0, 0, 0, 0 };
  D3D12_RESOURCE_DESC bd;
  memset(&bd, 0, sizeof bd);
  bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  bd.Width = 4096; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
  bd.SampleDesc.Count = 1; bd.Layout = 1; // D3D12_TEXTURE_LAYOUT_ROW_MAJOR
  bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  GfxXsResource *buf1 = NULL, *buf2 = NULL;
  CHECK(dev->v->CreateCommittedResource(dev, &hp_def, 0, &bd, 0, NULL, &IID_ID3D12Resource, (void **)&buf1) == S_OK, "step10 buf1");
  CHECK(dev->v->CreateCommittedResource(dev, &hp_def, 0, &bd, 0, NULL, &IID_ID3D12Resource, (void **)&buf2) == S_OK, "step10 buf2");
  UINT64 buf1_va = buf1->v->GetGPUVirtualAddress(buf1);

  D3D12_RESOURCE_DESC td;
  memset(&td, 0, sizeof td);
  td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  td.Width = 32; td.Height = 32; td.DepthOrArraySize = 1; td.MipLevels = 1;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
  td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  GfxXsResource *tex1 = NULL, *tex2 = NULL, *tex_dead = NULL;
  CHECK(dev->v->CreateCommittedResource(dev, &hp_def, 0, &td, 0, NULL, &IID_ID3D12Resource, (void **)&tex1) == S_OK, "step10 tex1");
  CHECK(dev->v->CreateCommittedResource(dev, &hp_def, 0, &td, 0, NULL, &IID_ID3D12Resource, (void **)&tex2) == S_OK, "step10 tex2");
  CHECK(dev->v->CreateCommittedResource(dev, &hp_def, 0, &td, 0, NULL, &IID_ID3D12Resource, (void **)&tex_dead) == S_OK, "step10 tex_dead");

  D3D12_CPU_DESCRIPTOR_HANDLE c0 = hcpu->v->GetCPUDescriptorHandleForHeapStart(hcpu);
  D3D12_CPU_DESCRIPTOR_HANDLE s0 = hsv->v->GetCPUDescriptorHandleForHeapStart(hsv);
  D3D12_GPU_DESCRIPTOR_HANDLE sg0 = hsv->v->GetGPUDescriptorHandleForHeapStart(hsv);
  D3D12_CPU_DESCRIPTOR_HANDLE sc0 = hscpu->v->GetCPUDescriptorHandleForHeapStart(hscpu);
  D3D12_CPU_DESCRIPTOR_HANDLE ss0 = hssv->v->GetCPUDescriptorHandleForHeapStart(hssv);
  D3D12_CPU_DESCRIPTOR_HANDLE r0 = hrtv->v->GetCPUDescriptorHandleForHeapStart(hrtv);

  if (!neg) check_color_uav_usage(&e, c0, s0, td);

  // Distinct non-overlapping regions on buf1:
  //   0: raw buffer UAV      [off=0,    256 B]
  //   1: structured buf UAV  [off=512,  512 B] (stride=16, first=32, num=32)
  //   2: typed R32_UINT UAV  [off=1024, 256 B] (first=256, num=64)
  //   3: typed RGBA32F UAV   [off=1536, 256 B] (first=96,  num=16)
  //   4: buffer SRV, 5: image SRV, 6: image UAV, 7: dead/stale image SRV, 8: custom raw guest payload
  D3D12_UNORDERED_ACCESS_VIEW_DESC u_raw = { DXGI_FORMAT_R32_TYPELESS, D3D12_UAV_DIMENSION_BUFFER,
                                             .Buffer = { 0, 64, 0, 0, D3D12_BUFFER_UAV_FLAG_RAW } };
  D3D12_UNORDERED_ACCESS_VIEW_DESC u_str = { 0, D3D12_UAV_DIMENSION_BUFFER, .Buffer = { 32, 32, 16, 0, 0 } };
  D3D12_UNORDERED_ACCESS_VIEW_DESC u_u32 = { DXGI_FORMAT_R32_UINT, D3D12_UAV_DIMENSION_BUFFER, .Buffer = { 256, 64, 0, 0, 0 } };
  D3D12_UNORDERED_ACCESS_VIEW_DESC u_f4  = { DXGI_FORMAT_R32G32B32A32_FLOAT, D3D12_UAV_DIMENSION_BUFFER, .Buffer = { 96, 16, 0, 0, 0 } };
  D3D12_SHADER_RESOURCE_VIEW_DESC  b_srv = { DXGI_FORMAT_R32_TYPELESS, D3D12_SRV_DIMENSION_BUFFER,
                                             D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
                                             .Buffer = { 0, 64, 0, D3D12_BUFFER_SRV_FLAG_RAW } };
  dev->v->CreateUnorderedAccessView(dev, buf1, NULL, &u_raw, (D3D12_CPU_DESCRIPTOR_HANDLE){ c0.ptr + 0u * inc_v });
  dev->v->CreateUnorderedAccessView(dev, buf1, NULL, &u_str, (D3D12_CPU_DESCRIPTOR_HANDLE){ c0.ptr + 1u * inc_v });
  dev->v->CreateUnorderedAccessView(dev, buf1, NULL, &u_u32, (D3D12_CPU_DESCRIPTOR_HANDLE){ c0.ptr + 2u * inc_v });
  dev->v->CreateUnorderedAccessView(dev, buf1, NULL, &u_f4,  (D3D12_CPU_DESCRIPTOR_HANDLE){ c0.ptr + 3u * inc_v });
  dev->v->CreateShaderResourceView (dev, buf1, &b_srv,       (D3D12_CPU_DESCRIPTOR_HANDLE){ c0.ptr + 4u * inc_v });
  dev->v->CreateShaderResourceView (dev, tex1, NULL,         (D3D12_CPU_DESCRIPTOR_HANDLE){ c0.ptr + 5u * inc_v });
  dev->v->CreateUnorderedAccessView(dev, tex1, NULL, NULL,   (D3D12_CPU_DESCRIPTOR_HANDLE){ c0.ptr + 6u * inc_v });
  dev->v->CreateShaderResourceView (dev, tex_dead, NULL,     (D3D12_CPU_DESCRIPTOR_HANDLE){ c0.ptr + 7u * inc_v });
  tex_dead->v->Release(tex_dead);
  tex_dead = NULL;
  execDrain(e.exec);

  uint32_t raw_pat[8] = { 0x11223344u, 0x55667788u, 0x99aabbccu, 0xddeeff00u, 0x12345678u, 0x9abcdef0u, 0xdeadbeefu, 0xcafebabeu };
  uint64_t bad = 0;
  void *mp = memHostBegin(e.mem, c0.ptr + 8u * inc_v, 32, MEM_W, &bad);
  CHECK(mp != NULL, "step10 write custom raw desc");
  if (mp) { memcpy(mp, raw_pat, 32); memHostEnd(e.mem, c0.ptr + 8u * inc_v, 32); }

  // Pending RO uploads gate creation and both copy paths when a slot
  // changes from a readable descriptor (even null) to a new image.
  extern int mock_upload_pending, mock_upload_waits;
  extern uint64_t mock_stage_shown;   // 0 for a row that is in no shader-visible slot yet; a CPU heap does not count
  GfxXsResource *ro = NULL;
  td.Flags = 0;
  CHECK(dev->v->CreateCommittedResource(dev, &hp_def, 0, &td, 0, NULL, &IID_ID3D12Resource, (void **)&ro) == S_OK, "RO texture");
  D3D12_CPU_DESCRIPTOR_HANDLE cpu = {c0.ptr + 250u * inc_v}, sv = {s0.ptr + 250u * inc_v};
  D3D12_CPU_DESCRIPTOR_HANDLE sv1 = {sv.ptr + inc_v}, sv2 = {sv.ptr + 2u * inc_v};
  D3D12_SHADER_RESOURCE_VIEW_DESC null_img = {td.Format, D3D12_SRV_DIMENSION_TEXTURE2D,
                                              D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, .Texture2D = {0}};
  dev->v->CreateShaderResourceView(dev, NULL, &null_img, sv);
  dev->v->CreateShaderResourceView(dev, tex1, NULL, sv1);
  dev->v->CreateShaderResourceView(dev, NULL, &null_img, sv2);
  mock_upload_pending = 1;
  mock_upload_waits = 0;
  dev->v->CreateShaderResourceView(dev, ro, NULL, cpu);
  CHECK(mock_upload_waits == 0, "CPU heap waited for upload");
  mock_stage_shown = 99;
  dev->v->CopyDescriptorsSimple(dev, 1, sv, cpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  CHECK(mock_stage_shown == 0, "the first slot of a row: in one since %llu", (unsigned long long)mock_stage_shown);
  dev->v->CopyDescriptors(dev, 1, &sv1, NULL, 1, &cpu, NULL, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  CHECK(mock_stage_shown == 1, "the second slot of a row, copied: in one since %llu", (unsigned long long)mock_stage_shown);
  mock_stage_shown = 0;
  dev->v->CreateShaderResourceView(dev, ro, NULL, sv2);
  CHECK(mock_stage_shown == 1, "the third slot of a row, created: in one since %llu", (unsigned long long)mock_stage_shown);
  CHECK(mock_upload_waits == 3, "pending RO descriptor waits %d", mock_upload_waits);
  dev->v->CopyDescriptorsSimple(dev, 1, sv, cpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  dev->v->CreateShaderResourceView(dev, ro, NULL, (D3D12_CPU_DESCRIPTOR_HANDLE){sv.ptr + 3u * inc_v});
  CHECK(mock_upload_waits == 3, "redundant or uninitialized slot waited");
  mock_upload_pending = 0;
  dev->v->CreateShaderResourceView(dev, NULL, &null_img, sv);
  dev->v->CopyDescriptorsSimple(dev, 1, sv, cpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  CHECK(mock_upload_waits == 3, "resident copy waited");
  ro->v->Release(ro);

  // Initialize shader-visible heap slots 0..8 from CPU heap before positive & negative paths so every GPU handle is initialized.
  unsigned faults_before = e.faults;
  dev->v->CopyDescriptorsSimple(dev, 9, s0, c0, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

  D3D12_COMMAND_QUEUE_DESC qd = { D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0 };
  ID3D12CommandQueue *q0 = NULL;
  ID3D12CommandAllocator *al = NULL;
  GfxXsCommandList *cl = NULL;
  CHECK(dev->v->CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, (void **)&q0) == S_OK, "step10 q0");
  CHECK(dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void **)&al) == S_OK, "step10 al");
  CHECK(dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, NULL, &IID_ID3D12GraphicsCommandList6, (void **)&cl) == S_OK, "step10 cl");

  if (!neg) {
    // 1. Bulk CopyDescriptorsSimple (incl. stale tex_dead slot 7 and custom raw slot 8) -> byte-exact & 0 faults.
    CHECK(e.faults == faults_before, "step10 CopyDescriptorsSimple over stale+custom descriptors must not fault (got +%u: %s)",
          e.faults - faults_before, e.last_fault);
    uint8_t src_bytes[9 * 32], dst_bytes[9 * 32];
    void *rp = memHostBegin(e.mem, c0.ptr, sizeof src_bytes, MEM_R, &bad);
    if (rp) { memcpy(src_bytes, rp, sizeof src_bytes); memHostEnd(e.mem, c0.ptr, sizeof src_bytes); }
    rp = memHostBegin(e.mem, s0.ptr, sizeof dst_bytes, MEM_R, &bad);
    if (rp) { memcpy(dst_bytes, rp, sizeof dst_bytes); memHostEnd(e.mem, s0.ptr, sizeof dst_bytes); }
    CHECK(memcmp(src_bytes, dst_bytes, sizeof src_bytes) == 0, "step10 CopyDescriptorsSimple must be byte-identical");

    // 2. Gather CopyDescriptors crossing the 128-entry batch boundary (150 single-slot sources -> contiguous dest)
    D3D12_CPU_DESCRIPTOR_HANDLE g_dst[1] = { { s0.ptr + 16u * inc_v } };
    UINT g_dn[1] = { 150u };
    D3D12_CPU_DESCRIPTOR_HANDLE g_src[150];
    for (uint32_t k = 0; k < 150u; k++) g_src[k].ptr = c0.ptr + (uint64_t)(k % 9u) * inc_v;
    dev->v->CopyDescriptors(dev, 1, g_dst, g_dn, 150, g_src, NULL, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    CHECK(e.faults == faults_before, "step10 150-slot gather CopyDescriptors faults=%u", e.faults - faults_before);
    uint32_t gw[8];
    int gather_ok = 1;
    for (uint32_t k = 0; k < 150u; k++) {
      rp = memHostBegin(e.mem, s0.ptr + (uint64_t)(16u + k) * inc_v, 32, MEM_R, &bad);
      if (!rp) { gather_ok = 0; break; }
      memcpy(gw, rp, 32);
      memHostEnd(e.mem, s0.ptr + (uint64_t)(16u + k) * inc_v, 32);
      if (memcmp(gw, src_bytes + (size_t)(k % 9u) * 32u, 32) != 0) { gather_ok = 0; break; }
    }
    CHECK(gather_ok, "step10 150-slot gather CopyDescriptors byte-identical across >128 batch");

    // 3. Multi-range overlapping CopyDescriptors (both scatter [0,1]->[1,2] AND overlapping gather [0,1]->[1..2].)
    uint32_t mr0[8] = { 0x10101010u, 1, 2, 3, 4, 5, 6, 7 };
    uint32_t mr1[8] = { 0x20202020u, 8, 9, 10, 11, 12, 13, 14 };
    uint32_t mr_chk[2][8];
    mp = memHostBegin(e.mem, c0.ptr + 240u * inc_v, 64, MEM_W, &bad);
    if (mp) { memcpy(mp, mr0, 32); memcpy((uint8_t *)mp + 32, mr1, 32); memHostEnd(e.mem, c0.ptr + 240u * inc_v, 64); }
    D3D12_CPU_DESCRIPTOR_HANDLE ov_ds[2] = { { c0.ptr + 241u * inc_v }, { c0.ptr + 242u * inc_v } };
    D3D12_CPU_DESCRIPTOR_HANDLE ov_ss[2] = { { c0.ptr + 240u * inc_v }, { c0.ptr + 241u * inc_v } };
    UINT ov_n[2] = { 1u, 1u };
    dev->v->CopyDescriptors(dev, 2, ov_ds, ov_n, 2, ov_ss, ov_n, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    rp = memHostBegin(e.mem, c0.ptr + 241u * inc_v, 64, MEM_R, &bad);
    if (rp) { memcpy(mr_chk, rp, 64); memHostEnd(e.mem, c0.ptr + 241u * inc_v, 64); }
    CHECK(memcmp(mr_chk[0], mr0, 32) == 0 && memcmp(mr_chk[1], mr1, 32) == 0,
          "step10 multi-range scatter overlap [0,1]->[1,2] must preserve original slot 1");
    // Now overlapping gather [241, 242] -> contiguous [242, 243]
    D3D12_CPU_DESCRIPTOR_HANDLE ovg_d[1] = { { c0.ptr + 242u * inc_v } };
    UINT ovg_dn[1] = { 2u };
    D3D12_CPU_DESCRIPTOR_HANDLE ovg_s[2] = { { c0.ptr + 241u * inc_v }, { c0.ptr + 242u * inc_v } };
    dev->v->CopyDescriptors(dev, 1, ovg_d, ovg_dn, 2, ovg_s, NULL, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    rp = memHostBegin(e.mem, c0.ptr + 242u * inc_v, 64, MEM_R, &bad);
    CHECK(rp != NULL, "step10 read ovg_d");
    if (rp) { memcpy(mr_chk, rp, 64); memHostEnd(e.mem, c0.ptr + 242u * inc_v, 64); }
    CHECK(memcmp(mr_chk[0], mr0, 32) == 0 && memcmp(mr_chk[1], mr1, 32) == 0,
          "step10 multi-range gather overlap [241,242]->[242..243] must preserve original slot 242");

    // 3b. >128-range (132-range!) overlapping CopyDescriptors exercising heap-allocated drefs/srefs cache.
    {
      uint8_t orig132[132 * 32], chk132[132 * 32];
      D3D12_CPU_DESCRIPTOR_HANDLE d132[132], s132[132];
      UINT n132[132];
      for (uint32_t k = 0; k < 132u; k++) {
        uint32_t p[8] = { 0xc0000000u + k, ~k, k * 31u, 0x33cc0000u | k, 0, k + 7u, 0x4242u, 0x9999u };
        memcpy(orig132 + (size_t)k * 32u, p, 32);
        s132[k].ptr = c0.ptr + (20u + k) * inc_v;
        d132[k].ptr = c0.ptr + (21u + k) * inc_v;
        n132[k] = 1u;
      }
      mp = memHostBegin(e.mem, c0.ptr + 20u * inc_v, sizeof orig132, MEM_W, &bad);
      CHECK(mp != NULL, "step10 write 132-range seed");
      if (mp) { memcpy(mp, orig132, sizeof orig132); memHostEnd(e.mem, c0.ptr + 20u * inc_v, sizeof orig132); }
      dev->v->CopyDescriptors(dev, 132u, d132, n132, 132u, s132, n132, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
      rp = memHostBegin(e.mem, c0.ptr + 21u * inc_v, sizeof chk132, MEM_R, &bad);
      CHECK(rp != NULL, "step10 read 132-range result");
      if (rp) { memcpy(chk132, rp, sizeof chk132); memHostEnd(e.mem, c0.ptr + 21u * inc_v, sizeof chk132); }
      CHECK(memcmp(orig132, chk132, sizeof orig132) == 0,
            "step10 132-range (>128) overlapping CopyDescriptors must preserve every slot");
    }

    // 4. Single-run overlapping intra-heap CopyDescriptorsSimple (>128 slots = 200 slots, forward & backward)
    uint8_t orig200[200 * 32], chk200[200 * 32];
    for (uint32_t k = 0; k < 200u; k++) {
      uint32_t p[8] = { 0xa0000000u + k, ~k, k * 17u, 0x55aa0000u | k, 0, k + 1u, 0x1357u, 0x2468u };
      memcpy(orig200 + (size_t)k * 32u, p, 32);
    }
    mp = memHostBegin(e.mem, c0.ptr + 16u * inc_v, sizeof orig200, MEM_W, &bad);
    if (mp) { memcpy(mp, orig200, sizeof orig200); memHostEnd(e.mem, c0.ptr + 16u * inc_v, sizeof orig200); }
    dev->v->CopyDescriptorsSimple(dev, 200,
                                  (D3D12_CPU_DESCRIPTOR_HANDLE){ c0.ptr + 21u * inc_v },
                                  (D3D12_CPU_DESCRIPTOR_HANDLE){ c0.ptr + 16u * inc_v },
                                  D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    rp = memHostBegin(e.mem, c0.ptr + 21u * inc_v, sizeof chk200, MEM_R, &bad);
    if (rp) { memcpy(chk200, rp, sizeof chk200); memHostEnd(e.mem, c0.ptr + 21u * inc_v, sizeof chk200); }
    CHECK(memcmp(orig200, chk200, sizeof orig200) == 0, "step10 200-slot forward overlapping CopyDescriptorsSimple");
    dev->v->CopyDescriptorsSimple(dev, 200,
                                  (D3D12_CPU_DESCRIPTOR_HANDLE){ c0.ptr + 16u * inc_v },
                                  (D3D12_CPU_DESCRIPTOR_HANDLE){ c0.ptr + 21u * inc_v },
                                  D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    rp = memHostBegin(e.mem, c0.ptr + 16u * inc_v, sizeof chk200, MEM_R, &bad);
    if (rp) { memcpy(chk200, rp, sizeof chk200); memHostEnd(e.mem, c0.ptr + 16u * inc_v, sizeof chk200); }
    CHECK(memcmp(orig200, chk200, sizeof orig200) == 0, "step10 200-slot backward overlapping CopyDescriptorsSimple");

    // 5. SAMPLER heap memcpy
    D3D12_SAMPLER_DESC smd;
    memset(&smd, 0, sizeof smd);
    smd.Filter = 0x15u; // D3D12_FILTER_MIN_MAG_MIP_LINEAR
    smd.AddressU = smd.AddressV = smd.AddressW = 1u; // D3D12_TEXTURE_ADDRESS_MODE_WRAP
    smd.MaxAnisotropy = 1; smd.MaxLOD = 15.0f;
    dev->v->CreateSampler(dev, &smd, sc0);
    smd.AddressU = 3u; // D3D12_TEXTURE_ADDRESS_MODE_CLAMP
    dev->v->CreateSampler(dev, &smd, (D3D12_CPU_DESCRIPTOR_HANDLE){ sc0.ptr + inc_s });
    dev->v->CopyDescriptorsSimple(dev, 2, ss0, sc0, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    uint8_t sm_src[32], sm_dst[32];
    rp = memHostBegin(e.mem, sc0.ptr, 32, MEM_R, &bad);
    if (rp) { memcpy(sm_src, rp, 32); memHostEnd(e.mem, sc0.ptr, 32); }
    rp = memHostBegin(e.mem, ss0.ptr, 32, MEM_R, &bad);
    if (rp) { memcpy(sm_dst, rp, 32); memHostEnd(e.mem, ss0.ptr, 32); }
    CHECK(memcmp(sm_src, sm_dst, 32) == 0, "step10 sampler CopyDescriptorsSimple byte-identical");

    // 6. ClearUnorderedAccessViewUint & Float on raw/structured/typed buffer UAVs via raw guest memcpy & CopyDescriptorsSimple
    //    with MATCHING initialized GPU handles + verify exact recorded ExecClear (to_va, bytes, words).
    uint8_t uav4[4 * 32];
    rp = memHostBegin(e.mem, c0.ptr, sizeof uav4, MEM_R, &bad);
    if (rp) { memcpy(uav4, rp, sizeof uav4); memHostEnd(e.mem, c0.ptr, sizeof uav4); }
    mp = memHostBegin(e.mem, c0.ptr + 10u * inc_v, sizeof uav4, MEM_W, &bad);
    if (mp) { memcpy(mp, uav4, sizeof uav4); memHostEnd(e.mem, c0.ptr + 10u * inc_v, sizeof uav4); }
    dev->v->CopyDescriptorsSimple(dev, 4, (D3D12_CPU_DESCRIPTOR_HANDLE){ c0.ptr + 224u * inc_v }, c0, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    void *heaps[1] = { hsv };
    cl->v->SetDescriptorHeaps(cl, 1, heaps);
    UINT uvals[4] = { 0x11223344u, 0x22u, 0x33u, 0x44u };
    FLOAT fvals[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
    uint32_t fbits[4];
    memcpy(fbits, fvals, sizeof fbits);
    // Matching GPU handles: sg0+0 (raw), sg0+1 (str), sg0+2 (u32), sg0+3 (f4), plus validated 0-element no-op clear.
    D3D12_UNORDERED_ACCESS_VIEW_DESC u_zero = { DXGI_FORMAT_R32_UINT, D3D12_UAV_DIMENSION_BUFFER, .Buffer = { 0, 0, 0, 0, 0 } };
    dev->v->CreateUnorderedAccessView(dev, buf1, NULL, &u_zero, (D3D12_CPU_DESCRIPTOR_HANDLE){ c0.ptr + 9u * inc_v });
    dev->v->CopyDescriptorsSimple(dev, 1, (D3D12_CPU_DESCRIPTOR_HANDLE){ s0.ptr + 9u * inc_v },
                                  (D3D12_CPU_DESCRIPTOR_HANDLE){ c0.ptr + 9u * inc_v }, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    cl->v->ClearUnorderedAccessViewUint (cl, (D3D12_GPU_DESCRIPTOR_HANDLE){ sg0.ptr + 0u * inc_v }, (D3D12_CPU_DESCRIPTOR_HANDLE){ c0.ptr + 10u * inc_v }, buf1, uvals, 0, NULL);
    cl->v->ClearUnorderedAccessViewUint (cl, (D3D12_GPU_DESCRIPTOR_HANDLE){ sg0.ptr + 1u * inc_v }, (D3D12_CPU_DESCRIPTOR_HANDLE){ c0.ptr + 11u * inc_v }, buf1, uvals, 0, NULL);
    cl->v->ClearUnorderedAccessViewUint (cl, (D3D12_GPU_DESCRIPTOR_HANDLE){ sg0.ptr + 2u * inc_v }, (D3D12_CPU_DESCRIPTOR_HANDLE){ c0.ptr + 12u * inc_v }, buf1, uvals, 0, NULL);
    cl->v->ClearUnorderedAccessViewFloat(cl, (D3D12_GPU_DESCRIPTOR_HANDLE){ sg0.ptr + 3u * inc_v }, (D3D12_CPU_DESCRIPTOR_HANDLE){ c0.ptr + 13u * inc_v }, buf1, fvals, 0, NULL);
    cl->v->ClearUnorderedAccessViewUint (cl, (D3D12_GPU_DESCRIPTOR_HANDLE){ sg0.ptr + 0u * inc_v }, (D3D12_CPU_DESCRIPTOR_HANDLE){ c0.ptr + 224u * inc_v }, buf1, uvals, 0, NULL);
    cl->v->ClearUnorderedAccessViewFloat(cl, (D3D12_GPU_DESCRIPTOR_HANDLE){ sg0.ptr + 3u * inc_v }, (D3D12_CPU_DESCRIPTOR_HANDLE){ c0.ptr + 227u * inc_v }, buf1, fvals, 0, NULL);
    cl->v->ClearUnorderedAccessViewUint (cl, (D3D12_GPU_DESCRIPTOR_HANDLE){ sg0.ptr + 9u * inc_v }, (D3D12_CPU_DESCRIPTOR_HANDLE){ c0.ptr + 9u * inc_v }, buf1, uvals, 0, NULL);

    // 7. RTV multi-range overlapping CopyDescriptors ([0,1]->[1,2] across tex1 & tex2) + ClearRenderTargetView
    dev->v->CreateRenderTargetView(dev, tex1, NULL, r0);
    dev->v->CreateRenderTargetView(dev, tex2, NULL, (D3D12_CPU_DESCRIPTOR_HANDLE){ r0.ptr + inc_r });
    D3D12_CPU_DESCRIPTOR_HANDLE rtv_ds[2] = { { r0.ptr + inc_r }, { r0.ptr + 2u * inc_r } };
    D3D12_CPU_DESCRIPTOR_HANDLE rtv_ss[2] = { r0, { r0.ptr + inc_r } };
    dev->v->CopyDescriptors(dev, 2, rtv_ds, ov_n, 2, rtv_ss, ov_n, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    FLOAT fvals_r1[4] = { 0.125f, 0.25f, 0.375f, 0.5f };
    FLOAT fvals_r2[4] = { 0.875f, 0.75f, 0.625f, 1.0f };
    cl->v->ClearRenderTargetView(cl, r0, fvals, 0, NULL);
    cl->v->ClearRenderTargetView(cl, (D3D12_CPU_DESCRIPTOR_HANDLE){ r0.ptr + inc_r }, fvals_r1, 0, NULL);
    cl->v->ClearRenderTargetView(cl, (D3D12_CPU_DESCRIPTOR_HANDLE){ r0.ptr + 2u * inc_r }, fvals_r2, 0, NULL);
    CHECK(cl->v->Close(cl) == S_OK, "step10 positive ClearUAV(raw+copied) + RTV overlap Close must return S_OK");

    // Submit and verify exact recorded ExecClear fields (to_va, bytes, words[0..3]) AND RTV pass handles in mockStream.
    uint64_t t_before = mockLastTicket();
    void *lists[1] = { cl };
    q0->v->ExecuteCommandLists(q0, 1, lists);
    execDrain(e.exec);
    uint64_t t_after = mockLastTicket();
    CHECK(t_after > t_before, "step10 ExecuteCommandLists must submit ticket");
    const ExecStream *st = mockStream(t_after);
    CHECK(st != NULL && st->nclears == 6u, "step10 expected 6 recorded buffer clears (got %u)", st ? st->nclears : 0u);
    // r0 (tex1) + r0+1 (copied tex1) coalesce into pass[0] with fvals_r1; r0+2 (preserved tex2) emits distinct pass[1] with fvals_r2.
    CHECK(st != NULL && st->npasses == 2u, "step10 expected 2 distinct RTV clear passes (got %u)", st ? st->npasses : 0u);
    if (st && st->npasses == 2u) {
      ExecHandle h0 = st->passes[0].color[0].texture;
      ExecHandle h1 = st->passes[1].color[0].texture;
      CHECK(h0 != 0 && h1 != 0 && h1 != h0 &&
            st->passes[0].color[0].clear[0] == 0.125f &&
            st->passes[1].color[0].clear[0] == 0.875f,
            "step10 RTV multi-range overlap [0,1]->[1,2] must copy tex1->slot1 and preserve tex2->slot2 (h0=%u h1=%u c0=%g c1=%g)",
            h0, h1, (double)st->passes[0].color[0].clear[0], (double)st->passes[1].color[0].clear[0]);
    }
    if (st && st->nclears == 6u) {
      const uint64_t exp_va[6]  = { buf1_va + 0, buf1_va + 512, buf1_va + 1024, buf1_va + 1536, buf1_va + 0, buf1_va + 1536 };
      const uint64_t exp_sz[6]  = { 256, 512, 256, 256, 256, 256 };
      for (uint32_t k = 0; k < 6u; k++) {
        CHECK(st->clears[k].to_va == exp_va[k] && st->clears[k].bytes == exp_sz[k],
              "step10 clear[%u] addr/bytes mismatch (got va=0x%llx sz=%llu want va=0x%llx sz=%llu)",
              k, (unsigned long long)st->clears[k].to_va, (unsigned long long)st->clears[k].bytes,
              (unsigned long long)exp_va[k], (unsigned long long)exp_sz[k]);
        if (k == 3 || k == 5) {
          CHECK(memcmp(st->clears[k].words, fbits, 16) == 0, "step10 clear[%u] float4 words mismatch", k);
        } else {
          CHECK(st->clears[k].words[0] == uvals[0] && st->clears[k].words[1] == uvals[0] &&
                st->clears[k].words[2] == uvals[0] && st->clears[k].words[3] == uvals[0],
                "step10 clear[%u] uint broadcast words mismatch", k);
        }
      }
    }
  } else {
    // ClearUnorderedAccessView* on buffer UAVs that must be refused. Each case checks that the setup worked, that the GPU handle matches, that
    // Close() != S_OK, and the whole text of gfxLastRefusal().why with the CPU handle.
    void *heaps[1] = { hsv };
    UINT uvals[4] = { 1, 2, 3, 4 };
    FLOAT fvals[4] = { 1.0f, 0.0f, 0.0f, 1.0f };
    GfxRefusal ref;
    char want_why[128];

    // Fault 1: a buffer SRV (slot 4) is refused by ClearUnorderedAccessViewUint
    uint64_t h1 = c0.ptr + 4u * inc_v;
    cl->v->SetDescriptorHeaps(cl, 1, heaps);
    cl->v->ClearUnorderedAccessViewUint(cl, (D3D12_GPU_DESCRIPTOR_HANDLE){ sg0.ptr + 4u * inc_v },
                                        (D3D12_CPU_DESCRIPTOR_HANDLE){ h1 }, buf1, uvals, 0, NULL);
    CHECK(cl->v->Close(cl) != S_OK, "step10 --neg 1: buffer SRV must be rejected by ClearUAV");
    ref = gfxLastRefusal(e.inner_dev);
    snprintf(want_why, sizeof want_why, "CPU handle %llx does not hold a live UAV of this resource", (unsigned long long)h1);
    CHECK(strcmp(ref.why, want_why) == 0, "step10 --neg 1 exact reason: got '%s' want '%s'", ref.why, want_why);

    // Fault 2: the wrong buffer (buf2 with buf1's raw UAV at slot 0) is refused
    CHECK(cl->v->Reset(cl, al, NULL) == S_OK, "step10 --neg reset 2");
    cl->v->SetDescriptorHeaps(cl, 1, heaps);
    cl->v->ClearUnorderedAccessViewUint(cl, (D3D12_GPU_DESCRIPTOR_HANDLE){ sg0.ptr + 0u * inc_v }, c0, buf2, uvals, 0, NULL);
    CHECK(cl->v->Close(cl) != S_OK, "step10 --neg 2: wrong buffer resource must be rejected by ClearUAV");
    ref = gfxLastRefusal(e.inner_dev);
    snprintf(want_why, sizeof want_why, "CPU handle %llx does not hold a live UAV of this resource", (unsigned long long)c0.ptr);
    CHECK(strcmp(ref.why, want_why) == 0, "step10 --neg 2 exact reason: got '%s' want '%s'", ref.why, want_why);

    // Fault 3: a changed V# word (w[0] ^= 4u, so the checksum does not match) is refused
    uint64_t h3 = c0.ptr + 12u * inc_v;
    uint32_t tam[8] = {0};
    void *rp = memHostBegin(e.mem, c0.ptr, 32, MEM_R, &bad);
    CHECK(rp != NULL, "step10 --neg 3 setup read");
    if (rp) { memcpy(tam, rp, 32); memHostEnd(e.mem, c0.ptr, 32); }
    tam[0] ^= 4u;
    mp = memHostBegin(e.mem, h3, 32, MEM_W, &bad);
    CHECK(mp != NULL, "step10 --neg 3 setup write");
    if (mp) { memcpy(mp, tam, 32); memHostEnd(e.mem, h3, 32); }
    CHECK(cl->v->Reset(cl, al, NULL) == S_OK, "step10 --neg reset 3");
    cl->v->SetDescriptorHeaps(cl, 1, heaps);
    cl->v->ClearUnorderedAccessViewUint(cl, (D3D12_GPU_DESCRIPTOR_HANDLE){ sg0.ptr + 0u * inc_v },
                                        (D3D12_CPU_DESCRIPTOR_HANDLE){ h3 }, buf1, uvals, 0, NULL);
    CHECK(cl->v->Close(cl) != S_OK, "step10 --neg 3: tampered V# checksum must be rejected by ClearUAV");
    ref = gfxLastRefusal(e.inner_dev);
    snprintf(want_why, sizeof want_why, "CPU handle %llx does not hold a live UAV of this resource", (unsigned long long)h3);
    CHECK(strcmp(ref.why, want_why) == 0, "step10 --neg 3 exact reason: got '%s' want '%s'", ref.why, want_why);

    // Faults 4a/4b: ClearUnorderedAccessViewFloat on a raw (slot 0) and a structured one (slot 1), refused with the exact reason
    CHECK(cl->v->Reset(cl, al, NULL) == S_OK, "step10 --neg reset 4a");
    cl->v->SetDescriptorHeaps(cl, 1, heaps);
    cl->v->ClearUnorderedAccessViewFloat(cl, (D3D12_GPU_DESCRIPTOR_HANDLE){ sg0.ptr + 0u * inc_v }, c0, buf1, fvals, 0, NULL);
    CHECK(cl->v->Close(cl) != S_OK, "step10 --neg 4a: float clear of raw buffer UAV must be rejected");
    ref = gfxLastRefusal(e.inner_dev);
    CHECK(strcmp(ref.why, "float clear of a raw or structured view") == 0, "step10 --neg 4a exact reason: '%s'", ref.why);

    CHECK(cl->v->Reset(cl, al, NULL) == S_OK, "step10 --neg reset 4b");
    cl->v->SetDescriptorHeaps(cl, 1, heaps);
    cl->v->ClearUnorderedAccessViewFloat(cl, (D3D12_GPU_DESCRIPTOR_HANDLE){ sg0.ptr + 1u * inc_v },
                                         (D3D12_CPU_DESCRIPTOR_HANDLE){ c0.ptr + inc_v }, buf1, fvals, 0, NULL);
    CHECK(cl->v->Close(cl) != S_OK, "step10 --neg 4b: float clear of structured buffer UAV must be rejected");
    ref = gfxLastRefusal(e.inner_dev);
    CHECK(strcmp(ref.why, "float clear of a raw or structured view") == 0, "step10 --neg 4b exact reason: '%s'", ref.why);

    // 5a: a typed R32_UINT descriptor with a valid checksum and the wrong 14-bit stride=16 (the format's is 4) is refused.
    uint64_t h5a = c0.ptr + 13u * inc_v;
    uint32_t bad_u32[8] = {0};
    rp = memHostBegin(e.mem, c0.ptr + 2u * inc_v, 32, MEM_R, &bad);
    CHECK(rp != NULL, "step10 --neg 5a setup read");
    if (rp) { memcpy(bad_u32, rp, 32); memHostEnd(e.mem, c0.ptr + 2u * inc_v, 32); }
    bad_u32[1] = (bad_u32[1] & 0xffffu) | (16u << 16);
    bad_u32[7] = step10_buf_uav_cksum(bad_u32);
    mp = memHostBegin(e.mem, h5a, 32, MEM_W, &bad);
    CHECK(mp != NULL, "step10 --neg 5a setup write");
    if (mp) { memcpy(mp, bad_u32, 32); memHostEnd(e.mem, h5a, 32); }
    CHECK(cl->v->Reset(cl, al, NULL) == S_OK, "step10 --neg reset 5a");
    cl->v->SetDescriptorHeaps(cl, 1, heaps);
    cl->v->ClearUnorderedAccessViewUint(cl, (D3D12_GPU_DESCRIPTOR_HANDLE){ sg0.ptr + 2u * inc_v },
                                        (D3D12_CPU_DESCRIPTOR_HANDLE){ h5a }, buf1, uvals, 0, NULL);
    CHECK(cl->v->Close(cl) != S_OK, "step10 --neg 5a: checksum-valid typed stride mismatch must be rejected");
    ref = gfxLastRefusal(e.inner_dev);
    snprintf(want_why, sizeof want_why, "CPU handle %llx does not hold a live UAV of this resource", (unsigned long long)h5a);
    CHECK(strcmp(ref.why, want_why) == 0, "step10 --neg 5a exact reason: got '%s' want '%s'", ref.why, want_why);

    // 5b: a descriptor with a valid checksum and bits above the 14-bit stride set (w[1] |= 1u<<30) is refused.
    uint64_t h5b = c0.ptr + 14u * inc_v;
    rp = memHostBegin(e.mem, c0.ptr + 1u * inc_v, 32, MEM_R, &bad);
    CHECK(rp != NULL, "step10 --neg 5b setup read");
    if (rp) { memcpy(bad_u32, rp, 32); memHostEnd(e.mem, c0.ptr + 1u * inc_v, 32); }
    bad_u32[1] |= (1u << 30);
    bad_u32[7] = step10_buf_uav_cksum(bad_u32);
    mp = memHostBegin(e.mem, h5b, 32, MEM_W, &bad);
    CHECK(mp != NULL, "step10 --neg 5b setup write");
    if (mp) { memcpy(mp, bad_u32, 32); memHostEnd(e.mem, h5b, 32); }
    CHECK(cl->v->Reset(cl, al, NULL) == S_OK, "step10 --neg reset 5b");
    cl->v->SetDescriptorHeaps(cl, 1, heaps);
    cl->v->ClearUnorderedAccessViewUint(cl, (D3D12_GPU_DESCRIPTOR_HANDLE){ sg0.ptr + 1u * inc_v },
                                        (D3D12_CPU_DESCRIPTOR_HANDLE){ h5b }, buf1, uvals, 0, NULL);
    CHECK(cl->v->Close(cl) != S_OK, "step10 --neg 5b: checksum-valid upper stride bits must be rejected");
    ref = gfxLastRefusal(e.inner_dev);
    snprintf(want_why, sizeof want_why, "CPU handle %llx does not hold a live UAV of this resource", (unsigned long long)h5b);
    CHECK(strcmp(ref.why, want_why) == 0, "step10 --neg 5b exact reason: got '%s' want '%s'", ref.why, want_why);

    // 5c: a raw descriptor with a valid checksum and an unaligned offset (buf1_va + 2) is refused.
    uint64_t h5c = c0.ptr + 15u * inc_v;
    rp = memHostBegin(e.mem, c0.ptr + 0u * inc_v, 32, MEM_R, &bad);
    CHECK(rp != NULL, "step10 --neg 5c setup read");
    if (rp) { memcpy(bad_u32, rp, 32); memHostEnd(e.mem, c0.ptr + 0u * inc_v, 32); }
    bad_u32[0] = (uint32_t)(buf1_va + 2u);
    bad_u32[1] = (uint32_t)((buf1_va + 2u) >> 32);
    bad_u32[7] = step10_buf_uav_cksum(bad_u32);
    mp = memHostBegin(e.mem, h5c, 32, MEM_W, &bad);
    CHECK(mp != NULL, "step10 --neg 5c setup write");
    if (mp) { memcpy(mp, bad_u32, 32); memHostEnd(e.mem, h5c, 32); }
    CHECK(cl->v->Reset(cl, al, NULL) == S_OK, "step10 --neg reset 5c");
    cl->v->SetDescriptorHeaps(cl, 1, heaps);
    cl->v->ClearUnorderedAccessViewUint(cl, (D3D12_GPU_DESCRIPTOR_HANDLE){ sg0.ptr + 0u * inc_v },
                                        (D3D12_CPU_DESCRIPTOR_HANDLE){ h5c }, buf1, uvals, 0, NULL);
    CHECK(cl->v->Close(cl) != S_OK, "step10 --neg 5c: checksum-valid unaligned raw offset must be rejected");
    ref = gfxLastRefusal(e.inner_dev);
    snprintf(want_why, sizeof want_why, "CPU handle %llx does not hold a live UAV of this resource", (unsigned long long)h5c);
    CHECK(strcmp(ref.why, want_why) == 0, "step10 --neg 5c exact reason: got '%s' want '%s'", ref.why, want_why);
  }

  cl->v->Release(cl);
  al->v->Release(al);
  q0->v->Release(q0);
  tex2->v->Release(tex2);
  tex1->v->Release(tex1);
  buf2->v->Release(buf2);
  buf1->v->Release(buf1);
  hrtv->v->Release(hrtv);
  hssv->v->Release(hssv);
  hscpu->v->Release(hscpu);
  hsv->v->Release(hsv);
  hcpu->v->Release(hcpu);
  env_destroy(&e);
}

static void test_r78_pacer_decouple_handoff(void) {
  GfxFramePacer p;
  char ubuf[256] = {0};
  CHECK(gfxFramePacerInit(&p, 1 /* has_window */) == 0, "R78 pacer: init");
  gfxFramePacerSetDecoupleHandoff(&p, 1);

  uint64_t t1 = 0, t2 = 0, t3 = 0, s1 = 0, s2 = 0, s3 = 0;
  CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_ORIGIN, 0u, 0, 0u, 0u, 1, &t1, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK, "R78 pacer: t1");
  CHECK(gfxFramePacerTryBeginPresent(&p, t1, 100ull, 0u, 1 /* need_handoff */, &s1, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK, "R78 pacer: p1");
  CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_ORIGIN, 0u, 0, 0u, 0u, 1, &t2, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK, "R78 pacer: t2");
  CHECK(gfxFramePacerTryBeginPresent(&p, t2, 101ull, 0u, 1 /* need_handoff */, &s2, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK, "R78 pacer: p2");
  // Strictly capped at GFX_PACER_MAX_IN_FLIGHT == 2 even with decouple_handoff enabled.
  CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_ORIGIN, 0u, 0, 0u, 0u, 1, &t3, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_FALSE,
        "R78 pacer: 3rd ORIGIN poll still blocked while 2 frames in flight");

  // With decouple_handoff=1, GPU completion ALONE frees the windowed slot without waiting for MarkPresented(100).
  gfxFramePacerMarkGpuDone(&p, s1);
  uint64_t ft1 = t1;
  CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_DISPLAY_FLIP, 0u, 0, 0u, 0u, 1, &ft1, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK,
        "R78 pacer: GPU-done alone satisfies DISPLAY_FLIP when decouple_handoff=1");
  CHECK(gfxFramePacerWaitEvent(&p, GFX_FRAME_EVENT_ORIGIN, 0u, 0, 0u, 0u, 1, &t3, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK,
        "R78 pacer: 3rd ORIGIN immediately unblocked after GPU-done (no presenter handoff stall)");
  CHECK(gfxFramePacerTryBeginPresent(&p, t3, 102ull, 0u, 1, &s3, NULL, ubuf, sizeof ubuf) == GFX_PACER_HR_S_OK, "R78 pacer: p3");
  gfxFramePacerMarkGpuDone(&p, s2);
  gfxFramePacerMarkGpuDone(&p, s3);

  GfxFramePacerStats st;
  gfxFramePacerGetStats(&p, &st);
  CHECK(st.max_in_flight_limit == 2u && st.max_in_flight_observed == 2u && st.current_in_flight == 0u &&
        st.frames_completed == 3ull && st.handoff_wedge_recoveries == 0ull,
        "R78 pacer: strict limit=2 observed=2 done=3 wedges=0 (lim=%u obs=%u cur=%u done=%llu)",
        st.max_in_flight_limit, st.max_in_flight_observed, st.current_in_flight, (unsigned long long)st.frames_completed);
  gfxFramePacerDestroy(&p);
}


// PSOs that the game waits for are built first, and an item can be moved to the front of the utility queues. Fake lazy PSOs (every worker is paused
// through gfxPwPauseForTest, gfxBgPsoStop drops the items) on a real device. neg = 1: with g_pw_strict_on 0 the queue stays in order, front does
// nothing, and a strict boot PSO is not handed out.
typedef struct { GfxPso p; GfxPsoLazy lz; } R8623Pso;
static void r8623_pso(R8623Pso *f, GfxDevice *d, uint64_t key, int live) {
  memset(f, 0, sizeof *f);
  f->p.o.dev = d;
  f->p.o.kind = K_PSO;
  atomic_store(&f->p.o.life, 1);   // ours: the queues' pins never take it to 0
  atomic_store(&f->p.o.refs, 1);
  f->p.lazy = &f->lz;
  f->lz.work_key = key;
  f->p.live_raster = live;
  atomic_store(&f->p.lazy_pending, 1);
}
static int r8623_order(int which, GfxPso *const *want, uint32_t n) {
  GfxPso *got[16];
  uint32_t m = gfxPwQueueSnapshotForTest(which, got, NULL, 16);
  if (m != n) return 0;
  for (uint32_t i = 0; i < n; i++) if (got[i] != want[i]) return 0;
  return 1;
}
static void test_strict_prewarm(int neg) {
  TestEnv e;
  CHECK(env_init(&e) == 1, "origin env");
  if (!e.inner_dev) return;
  GfxDevice *d = (GfxDevice *)e.inner_dev;
  CHECK(xnProf3dFrame() < 90, "runs before 3D frame 90 (boot gate)");
  gfxPwPauseForTest(1);
  gfxBgPsoGfxPrewarmConfigForTest(1, 4096u);
  gfxBgPsoStrictPrewarmConfigForTest(neg ? 0 : 1, 8192u);
  enum { N = 16 };
  R8623Pso *f = calloc(N, sizeof *f);
  CHECK(f != NULL, "alloc");
  if (!f) { gfxPwPauseForTest(0); env_destroy(&e); return; }
  for (int k = 0; k < N; k++) r8623_pso(&f[k], d, 0x8623000ull + (uint64_t)k, (k & 1) == 0);
#define P_(k_) (&f[(k_)].p)
  // Classification: a live-class PSO is QUERY (not prewarmed strict), a non-live one is NOT_LIVE (strict).
  CHECK(gfxPsoStrictReason(P_(0)) == GFX_STRICT_QUERY && gfxPsoStrictReason(P_(1)) == GFX_STRICT_NOT_LIVE,
        "strict reason (query / not_live)");

  // B: live queue (strict stipple waits): 0,2,4 queued at the back; front moves 4 to the head; a new front item
  // leads; a plain re-queue of a queued item does not move it.
  const unsigned ST = VARIANT_STIPPLE;
  CHECK(gfxQueueLiveVariant(d, P_(0), ST) == 1 && gfxQueueLiveVariant(d, P_(2), ST) == 1 &&
        gfxQueueLiveVariant(d, P_(4), ST) == 1, "B: three live stipple items queued");
  { GfxPso *w[] = {P_(0), P_(2), P_(4)}; CHECK(r8623_order(0, w, 3), "B: FIFO before any front"); }
  CHECK(gfxQueueLiveVariantFront(d, P_(4), ST) == 1, "B: front on a queued item");
  if (!neg) {
    GfxPso *w[] = {P_(4), P_(0), P_(2)};
    CHECK(r8623_order(0, w, 3), "B: the queued item moved to the head, rest in order");
  } else {
    GfxPso *w[] = {P_(0), P_(2), P_(4)};
    CHECK(r8623_order(0, w, 3), "B neg: strict prewarm off: front does not move it");
  }
  CHECK(gfxQueueLiveVariantFront(d, P_(6), ST) == 1, "B: front on a new item");
  CHECK(gfxQueueLiveVariant(d, P_(2), ST) == 1, "B: plain re-queue of a queued item");
  if (!neg) {
    GfxPso *w[] = {P_(6), P_(4), P_(0), P_(2)};
    CHECK(r8623_order(0, w, 4), "B: new front item leads; a plain re-queue stays put");
  } else {
    GfxPso *w[] = {P_(0), P_(2), P_(4), P_(6)};
    CHECK(r8623_order(0, w, 4), "B neg: new item at the back");
  }
  {
    unsigned v[4] = {0};
    CHECK(gfxPwQueueSnapshotForTest(0, NULL, v, 4) == 4 && v[0] == ST && v[3] == ST, "B: variants kept");
  }

  // ---- Versions without native binding: a queue of their own, draws before compute, nothing of it in the live queue.
  {
    const unsigned LG = VARIANT_LEGACY;
    f[13].p.compute = f[15].p.compute = 1;
    CHECK(gfxQueueLiveVariant(d, P_(13), LG) == 1 && gfxQueueLiveVariant(d, P_(15), LG) == 1 && gfxQueueLiveVariant(d, P_(8), LG) == 1 &&
          gfxQueueLiveVariant(d, P_(0), LG) == 1 && gfxQueueLiveVariant(d, P_(8), LG) == 1, "spares: two compute, two draws, one asked for twice");
    GfxPso *w[] = {P_(8), P_(0), P_(13), P_(15)};
    CHECK(r8623_order(3, w, 4), "spares: the draws' ones first, each kind in order");
    CHECK(gfxPwQueueSnapshotForTest(0, NULL, NULL, 16) == 4, "spares: none in the live queue");
  }

  // A: idle queue. N = not strict (live class), S = strict (not live). Mode 1 keeps the gate for boot PSOs (55,000 graphics PSOs that nobody uses
  // would go ahead of the compute ones); strict items made after the start lead. In mode 2 strict boot items may lead too.
  GfxIdleCsStats a, b;
  gfxBgPsoIdleCsStats(&a);
  CHECK(a.strict_on == (neg ? 0u : 1u) && a.strict_max == 8192u, "A: switch %u max %u", a.strict_on, a.strict_max);
  gfxBgPsoDeferGfxPrewarm(d, P_(8), 1, gfxPsoStrictReason(P_(8)) != GFX_STRICT_QUERY);    // N, boot: mode 1 skips it
  gfxBgPsoDeferGfxPrewarm(d, P_(1), 1, gfxPsoStrictReason(P_(1)) != GFX_STRICT_QUERY);    // S, boot: mode 1 also skips it
  gfxBgPsoDeferGfxPrewarm(d, P_(10), 0, gfxPsoStrictReason(P_(10)) != GFX_STRICT_QUERY);  // N, post-boot: tail
  gfxBgPsoDeferGfxPrewarm(d, P_(12), 0, gfxPsoStrictReason(P_(12)) != GFX_STRICT_QUERY);  // N, post-boot: tail
  gfxBgPsoDeferGfxPrewarm(d, P_(5), 0, gfxPsoStrictReason(P_(5)) != GFX_STRICT_QUERY);    // S, post-boot: head
  gfxBgPsoIdleCsStats(&b);
  if (!neg) {
    GfxPso *w0[] = {P_(5), P_(10), P_(12)};
    CHECK(r8623_order(2, w0, 3), "A: mode 1 skips boot S/N; post-boot S leads, N keep FIFO");
    CHECK(b.strict_queued - a.strict_queued == 1 && b.strict_depth == 1 && b.gfx_queued - a.gfx_queued == 2 &&
          b.gfx_boot == a.gfx_boot, "A: mode 1 strict queued %llu depth %u, gfx queued %llu",
          (unsigned long long)(b.strict_queued - a.strict_queued), b.strict_depth,
          (unsigned long long)(b.gfx_queued - a.gfx_queued));
    // Mode 2: strict boot PSOs lead too.
    gfxBgPsoGfxPrewarmConfigForTest(2, 4096u);
    gfxBgPsoDeferGfxPrewarm(d, P_(1), 1, 1);
    gfxBgPsoDeferGfxPrewarm(d, P_(3), 1, 1);
    gfxBgPsoIdleCsStats(&b);
    GfxPso *w[] = {P_(3), P_(1), P_(5), P_(10), P_(12)};
    CHECK(r8623_order(2, w, 5), "A: mode 2 strict items lead the idle queue (boot ones included), N keep FIFO");
    CHECK(b.strict_queued - a.strict_queued == 3 && b.strict_depth == 3 && b.gfx_queued - a.gfx_queued == 2 &&
          b.gfx_boot == a.gfx_boot, "A: strict queued %llu depth %u, gfx queued %llu (own cap, not charged)",
          (unsigned long long)(b.strict_queued - a.strict_queued), b.strict_depth,
          (unsigned long long)(b.gfx_queued - a.gfx_queued));
    unsigned v[5] = {0};
    CHECK(gfxPwQueueSnapshotForTest(2, NULL, v, 5) == 5 && v[0] && v[1] && v[2] && !v[3] && !v[4],
          "A: strict items tagged, plain ones not");
    // Strict cap reached: in mode 2, both boot and post-boot overflow to the plain tail path (counted capped).
    gfxBgPsoStrictPrewarmConfigForTest(1, b.strict_depth);
    gfxBgPsoDeferGfxPrewarm(d, P_(7), 1, 1);
    gfxBgPsoDeferGfxPrewarm(d, P_(9), 0, 1);
    GfxIdleCsStats c;
    gfxBgPsoIdleCsStats(&c);
    GfxPso *w2[] = {P_(3), P_(1), P_(5), P_(10), P_(12), P_(7), P_(9)};
    CHECK(c.strict_capped - b.strict_capped == 2 && c.strict_queued == b.strict_queued && c.strict_depth == 3 &&
          r8623_order(2, w2, 7), "A: strict cap (capped %llu): mode 2 falls back to plain tail",
          (unsigned long long)(c.strict_capped - b.strict_capped));
    // Full queue: the strict item still leads; the displaced tail item parks first in the overflow.
    gfxBgPsoStrictPrewarmConfigForTest(1, 8192u);
    gfxBgPsoIdleCsConfigForTest(7);
    gfxBgPsoDeferGfxPrewarm(d, P_(11), 1, 1);
    gfxBgPsoDeferGfxPrewarm(d, P_(14), 0, 0);   // plain: parks behind the displaced item
    gfxBgPsoIdleCsStats(&b);
    GfxPso *w3[] = {P_(11), P_(3), P_(1), P_(5), P_(10), P_(12), P_(7)};
    CHECK(r8623_order(2, w3, 7) && b.depth == 9 && b.overflowed - c.overflowed == 2 && b.strict_depth == 4,
          "A: full queue: strict head, tail displaced to the overflow (depth %u overflowed %llu)", b.depth,
          (unsigned long long)(b.overflowed - c.overflowed));
  } else {
    GfxPso *w[] = {P_(10), P_(12), P_(5)};
    CHECK(r8623_order(2, w, 3), "A neg: off: boot strict not handed, post-boot FIFO");
    CHECK(b.strict_queued == a.strict_queued && b.strict_depth == 0 && b.gfx_queued - a.gfx_queued == 3,
          "A neg: nothing counted strict");
  }
  gfxBgPsoStop(d);
  gfxBgPsoIdleCsStats(&b);
  CHECK(b.depth == 0 && b.strict_depth == 0 && gfxPwQueueSnapshotForTest(0, NULL, NULL, 16) == 0 &&
        gfxPwQueueSnapshotForTest(3, NULL, NULL, 16) == 0 && atomic_load(&d->idle_prewarm_inflight) == 0 && atomic_load(&d->idle_prewarm_underflow) == 0 &&
        atomic_load(&d->async_pso_inflight) == 0, "stop drops every item (depth %u strict %u)", b.depth,
        b.strict_depth);
  for (int k = 0; k < N; k++)
    CHECK(atomic_load(&f[k].p.o.life) == 1 && !atomic_load(&f[k].lz.utility_pending), "pin/bits released %d", k);
#undef P_
  gfxBgPsoIdleCsConfigForTest(0xffffffffu);
  gfxBgPsoStrictPrewarmConfigForTest(1, 8192u);
  gfxPwPauseForTest(0);
  free(f);
  env_destroy(&e);
}
// The limit holds for strict items that wait now. If it counted a whole session, no pipeline would come first once it is used up.
static void test_strict_limit_counts_waiting(void) {
  TestEnv e;
  CHECK(env_init(&e) == 1, "strict limit env");
  if (!e.inner_dev) return;
  GfxDevice *d = (GfxDevice *)e.inner_dev;
  GfxIdleCsStats a, b, c;
  gfxBgPsoIdleCsStats(&a);
  CHECK(a.strict_queued > 0 && a.strict_depth == 0, "strict limit: %llu queued before, %u wait", (unsigned long long)a.strict_queued, a.strict_depth);
  gfxPwPauseForTest(1);
  gfxBgPsoGfxPrewarmConfigForTest(1, 4096u);
  gfxBgPsoStrictPrewarmConfigForTest(1, 1u);
  R8623Pso *f = calloc(2, sizeof *f);
  CHECK(f != NULL, "strict limit alloc");
  if (f) {
    for (int k = 0; k < 2; k++) r8623_pso(&f[k], d, 0x8624000ull + (uint64_t)k, 0);
    gfxBgPsoDeferGfxPrewarm(d, &f[0].p, 0, 1);
    gfxBgPsoIdleCsStats(&b);
    CHECK(b.strict_queued == a.strict_queued + 1 && b.strict_capped == a.strict_capped && b.strict_depth == 1, "strict limit: earlier items used it up");
    gfxBgPsoDeferGfxPrewarm(d, &f[1].p, 0, 1);
    gfxBgPsoIdleCsStats(&c);
    CHECK(c.strict_queued == b.strict_queued && c.strict_capped == b.strict_capped + 1 && c.strict_depth == 1, "strict limit: one too many went on as strict");
    gfxBgPsoStop(d);
  }
  gfxBgPsoStrictPrewarmConfigForTest(1, 8192u);
  gfxPwPauseForTest(0);
  free(f);
  env_destroy(&e);
}

// Copies from read-only textures without a view still need their deferred uploads.
static void test_copy_texture_region_syncs_deferred_ro(void) {
  TestEnv env;
  CHECK(env_init(&env) == 1, "r86_72a env_init");
  if (!env.xs_dev) return;
  GfxXsDevice *dev = env.xs_dev;
  D3D12_COMMAND_QUEUE_DESC qd = { D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0 };
  ID3D12CommandQueue *queue = NULL;
  CHECK(dev->v->CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, (void **)&queue) == S_OK, "r86_72a queue");
  ID3D12CommandAllocator *alloc = NULL;
  GfxXsCommandList *cl = NULL;
  CHECK(dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void **)&alloc) == S_OK, "r86_72a alloc");
  CHECK(dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, NULL, &IID_ID3D12GraphicsCommandList6, (void **)&cl) == S_OK, "r86_72a cl");

  D3D12_HEAP_PROPERTIES hp_def = { 1, 0, 0, 0, 0 };
  D3D12_RESOURCE_DESC tdesc;
  memset(&tdesc, 0, sizeof tdesc);
  tdesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  tdesc.Width = 64; tdesc.Height = 64; tdesc.DepthOrArraySize = 1; tdesc.MipLevels = 1;
  tdesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; tdesc.SampleDesc.Count = 1;
  // RO source texture (Flags == 0 -> no RTV/DSV/UAV, never given an SRV!) + writable dst texture (ALLOW_RENDER_TARGET).
  ID3D12Resource *src_tex = NULL, *dst_tex = NULL;
  CHECK(dev->v->CreateCommittedResource(dev, &hp_def, 0, &tdesc, 0, NULL, &IID_ID3D12Resource, (void **)&src_tex) == S_OK, "r86_72a src_tex");
  tdesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  CHECK(dev->v->CreateCommittedResource(dev, &hp_def, 0, &tdesc, 0, NULL, &IID_ID3D12Resource, (void **)&dst_tex) == S_OK, "r86_72a dst_tex");
  GfxResource *src_inner = gfxAs(gfxXsUnwrap(src_tex, GFX_XS_KIND_RESOURCE), K_RESOURCE);
  GfxResource *dst_inner = gfxAs(gfxXsUnwrap(dst_tex, GFX_XS_KIND_RESOURCE), K_RESOURCE);
  CHECK(src_inner && src_inner->has_id && dst_inner && dst_inner->has_id, "r86_72a inner tex ids");

  // 1. CopyTextureRegion (EXEC_COPY_TEXTURE): src_tex -> dst_tex without any SRV on src_tex.
  mockTexSyncOneReset();
  D3D12_TEXTURE_COPY_LOCATION dloc = { .pResource = dst_tex, .Type = 0, .SubresourceIndex = 0 };
  D3D12_TEXTURE_COPY_LOCATION sloc = { .pResource = src_tex, .Type = 0, .SubresourceIndex = 0 };
  cl->v->CopyTextureRegion(cl, &dloc, 0, 0, 0, &sloc, NULL);
  CHECK(cl->v->Close(cl) == S_OK, "r86_72a close 1");
  void *lists1[1] = { cl };
  queue->v->ExecuteCommandLists(queue, 1, lists1);
  uint64_t t1 = mockLastTicket();
  CHECK(t1 > 0, "r86_72a submit 1 ticket");
  CHECK(mockTexSyncOneCalls() >= 1u && mockTexSyncOneSawBeforeTicket(src_inner->id, t1),
        "r86_72a CopyTextureRegion synced deferred RO src_tex (id=%u) BEFORE submit ticket %llu (calls=%u)",
        src_inner->id, (unsigned long long)t1, mockTexSyncOneCalls());

  // 2. CopyResource: src_tex -> dst_tex also syncs RO src_tex before submit.
  CHECK(cl->v->Reset(cl, alloc, NULL) == S_OK, "r86_72a reset 2");
  mockTexSyncOneReset();
  cl->v->CopyResource(cl, dst_tex, src_tex);
  CHECK(cl->v->Close(cl) == S_OK, "r86_72a close 2");
  queue->v->ExecuteCommandLists(queue, 1, lists1);
  uint64_t t2 = mockLastTicket();
  CHECK(t2 > t1, "r86_72a submit 2 ticket");
  CHECK(mockTexSyncOneCalls() >= 1u && mockTexSyncOneSawBeforeTicket(src_inner->id, t2),
        "r86_72a CopyResource synced deferred RO src_tex BEFORE submit ticket %llu", (unsigned long long)t2);

  src_tex->v->Release(src_tex);
  dst_tex->v->Release(dst_tex);
  cl->v->Release(cl);
  alloc->v->Release(alloc);
  queue->v->Release(queue);
  env_destroy(&env);
}

// A writable (RT / DS / UAV) texture used without a descriptor row (bound as target or depth, cleared, copied or blitted from or to) must reach
// texSyncOneMipsCause with GFX_SYNC_TEX_WRITABLE (bit 31, gfx_cmdlist.c == coherence.rs SYNC_ONE_WRITABLE_USE) before execSubmit, once a list; a
// read-only texture's call has no such bit.
#define W22B_TAG 0x80000000u
static int w22b_synced(TexId id, uint64_t ticket) { return mockTexSyncOneSawBeforeTicket(id, ticket); }
static void test_fix1b_writable_uses_sync_tagged(void) {
  TestEnv env;
  CHECK(env_init(&env) == 1, "w22b env_init");
  if (!env.xs_dev) return;
  GfxXsDevice *dev = env.xs_dev;
  D3D12_COMMAND_QUEUE_DESC qd = { D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0 };
  ID3D12CommandQueue *queue = NULL;
  CHECK(dev->v->CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, (void **)&queue) == S_OK, "w22b queue");
  ID3D12CommandAllocator *alloc = NULL;
  GfxXsCommandList *cl = NULL;
  CHECK(dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void **)&alloc) == S_OK, "w22b alloc");
  CHECK(dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, NULL, &IID_ID3D12GraphicsCommandList6, (void **)&cl) == S_OK, "w22b cl");

  D3D12_HEAP_PROPERTIES hp_def = { 1, 0, 0, 0, 0 };
  D3D12_RESOURCE_DESC td;
  memset(&td, 0, sizeof td);
  td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  td.Width = 64; td.Height = 64; td.DepthOrArraySize = 1; td.MipLevels = 1; td.SampleDesc.Count = 1;
  ID3D12Resource *rt = NULL, *ds = NULL, *uav = NULL, *ro = NULL;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  CHECK(dev->v->CreateCommittedResource(dev, &hp_def, 0, &td, 0, NULL, &IID_ID3D12Resource, (void **)&rt) == S_OK, "w22b rt");
  td.Flags = 0;
  CHECK(dev->v->CreateCommittedResource(dev, &hp_def, 0, &td, 0, NULL, &IID_ID3D12Resource, (void **)&ro) == S_OK, "w22b ro");
  td.Format = DXGI_FORMAT_D32_FLOAT; td.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
  CHECK(dev->v->CreateCommittedResource(dev, &hp_def, 0, &td, 0, NULL, &IID_ID3D12Resource, (void **)&ds) == S_OK, "w22b ds");
  td.Format = DXGI_FORMAT_R32_UINT; td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  CHECK(dev->v->CreateCommittedResource(dev, &hp_def, 0, &td, 0, NULL, &IID_ID3D12Resource, (void **)&uav) == S_OK, "w22b uav");
  GfxResource *rt_i = gfxAs(gfxXsUnwrap(rt, GFX_XS_KIND_RESOURCE), K_RESOURCE);
  GfxResource *ds_i = gfxAs(gfxXsUnwrap(ds, GFX_XS_KIND_RESOURCE), K_RESOURCE);
  GfxResource *uav_i = gfxAs(gfxXsUnwrap(uav, GFX_XS_KIND_RESOURCE), K_RESOURCE);
  GfxResource *ro_i = gfxAs(gfxXsUnwrap(ro, GFX_XS_KIND_RESOURCE), K_RESOURCE);
  CHECK(rt_i && rt_i->has_id && ds_i && ds_i->has_id && uav_i && uav_i->has_id && ro_i && ro_i->has_id, "w22b ids");
  if (!rt_i || !ds_i || !uav_i || !ro_i) return;
  CHECK(((rt_i->id | ds_i->id | uav_i->id | ro_i->id) & W22B_TAG) == 0, "w22b tex ids never carry the tag bit");

  D3D12_DESCRIPTOR_HEAP_DESC hd_rtv = { D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, 0, 0 };
  D3D12_DESCRIPTOR_HEAP_DESC hd_dsv = { D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, 0, 0 };
  D3D12_DESCRIPTOR_HEAP_DESC hd_cpu = { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, 0, 0 };
  D3D12_DESCRIPTOR_HEAP_DESC hd_sv  = { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
  GfxXsDescHeap *h_rtv = NULL, *h_dsv = NULL, *h_cpu = NULL, *h_sv = NULL;
  CHECK(dev->v->CreateDescriptorHeap(dev, &hd_rtv, &IID_ID3D12DescriptorHeap, (void **)&h_rtv) == S_OK, "w22b rtv heap");
  CHECK(dev->v->CreateDescriptorHeap(dev, &hd_dsv, &IID_ID3D12DescriptorHeap, (void **)&h_dsv) == S_OK, "w22b dsv heap");
  CHECK(dev->v->CreateDescriptorHeap(dev, &hd_cpu, &IID_ID3D12DescriptorHeap, (void **)&h_cpu) == S_OK, "w22b cpu heap");
  CHECK(dev->v->CreateDescriptorHeap(dev, &hd_sv,  &IID_ID3D12DescriptorHeap, (void **)&h_sv)  == S_OK, "w22b sv heap");
  D3D12_CPU_DESCRIPTOR_HANDLE rtv0 = h_rtv->v->GetCPUDescriptorHandleForHeapStart(h_rtv);
  D3D12_CPU_DESCRIPTOR_HANDLE dsv0 = h_dsv->v->GetCPUDescriptorHandleForHeapStart(h_dsv);
  D3D12_CPU_DESCRIPTOR_HANDLE cpu0 = h_cpu->v->GetCPUDescriptorHandleForHeapStart(h_cpu);
  D3D12_CPU_DESCRIPTOR_HANDLE sv0  = h_sv->v->GetCPUDescriptorHandleForHeapStart(h_sv);
  D3D12_GPU_DESCRIPTOR_HANDLE svg0 = h_sv->v->GetGPUDescriptorHandleForHeapStart(h_sv);
  dev->v->CreateRenderTargetView(dev, rt, NULL, rtv0);
  dev->v->CreateDepthStencilView(dev, ds, NULL, dsv0);
  D3D12_UNORDERED_ACCESS_VIEW_DESC ud = { DXGI_FORMAT_R32_UINT, D3D12_UAV_DIMENSION_TEXTURE2D, .Texture2D = {0} };
  dev->v->CreateUnorderedAccessView(dev, uav, NULL, &ud, cpu0);
  dev->v->CopyDescriptorsSimple(dev, 1, sv0, cpu0, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  void *lists[1] = { cl };

  // 1. OMSetRenderTargets (bound twice: one entry each) -> RT + DS tagged before submit.
  mockTexSyncOneReset();
  cl->v->OMSetRenderTargets(cl, 1, &rtv0, 0, &dsv0);
  cl->v->OMSetRenderTargets(cl, 1, &rtv0, 0, &dsv0);
  CHECK(cl->v->Close(cl) == S_OK, "w22b close 1");
  queue->v->ExecuteCommandLists(queue, 1, lists);
  uint64_t t1 = mockLastTicket();
  CHECK(t1 > 0 && w22b_synced(rt_i->id | W22B_TAG, t1) && w22b_synced(ds_i->id | W22B_TAG, t1),
        "w22b RT + DS binds synced tagged before submit %llu", (unsigned long long)t1);
  CHECK(!w22b_synced(rt_i->id, t1) && !w22b_synced(ds_i->id, t1), "w22b writable binds never use the untagged (revive) id");
  CHECK(mockTexSyncOneCalls() == 2u, "w22b bind entries deduped (calls=%u)", mockTexSyncOneCalls());

  // 2. ClearRenderTargetView + ClearDepthStencilView + ClearUnorderedAccessViewUint (texture) -> all tagged.
  CHECK(cl->v->Reset(cl, alloc, NULL) == S_OK, "w22b reset 2");
  mockTexSyncOneReset();
  const FLOAT cc[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
  const UINT uc[4] = { 7u, 7u, 7u, 7u };
  void *heaps[1] = { h_sv };
  cl->v->SetDescriptorHeaps(cl, 1, heaps);
  cl->v->ClearRenderTargetView(cl, rtv0, cc, 0, NULL);
  cl->v->ClearDepthStencilView(cl, dsv0, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, NULL);
  cl->v->ClearUnorderedAccessViewUint(cl, svg0, cpu0, uav, uc, 0, NULL);
  CHECK(cl->v->Close(cl) == S_OK, "w22b close 2");
  queue->v->ExecuteCommandLists(queue, 1, lists);
  uint64_t t2 = mockLastTicket();
  CHECK(t2 > t1 && w22b_synced(rt_i->id | W22B_TAG, t2) && w22b_synced(ds_i->id | W22B_TAG, t2) &&
        w22b_synced(uav_i->id | W22B_TAG, t2), "w22b RTV / DSV / UAV clears synced tagged before submit %llu (calls=%u)",
        (unsigned long long)t2, mockTexSyncOneCalls());

  // 3. CopyResource RT -> RO and RO -> RT: the writable side tagged, the read-only side untagged.
  CHECK(cl->v->Reset(cl, alloc, NULL) == S_OK, "w22b reset 3");
  mockTexSyncOneReset();
  cl->v->CopyResource(cl, ro, rt);
  CHECK(cl->v->Close(cl) == S_OK, "w22b close 3");
  queue->v->ExecuteCommandLists(queue, 1, lists);
  uint64_t t3 = mockLastTicket();
  CHECK(t3 > t2 && w22b_synced(rt_i->id | W22B_TAG, t3) && w22b_synced(ro_i->id, t3) &&
        !w22b_synced(ro_i->id | W22B_TAG, t3), "w22b copy RT -> RO: src tagged, dst untagged before submit %llu",
        (unsigned long long)t3);
  CHECK(cl->v->Reset(cl, alloc, NULL) == S_OK, "w22b reset 4");
  mockTexSyncOneReset();
  D3D12_TEXTURE_COPY_LOCATION dloc = { .pResource = rt, .Type = 0, .SubresourceIndex = 0 };
  D3D12_TEXTURE_COPY_LOCATION sloc = { .pResource = ro, .Type = 0, .SubresourceIndex = 0 };
  cl->v->CopyTextureRegion(cl, &dloc, 0, 0, 0, &sloc, NULL);
  CHECK(cl->v->Close(cl) == S_OK, "w22b close 4");
  queue->v->ExecuteCommandLists(queue, 1, lists);
  uint64_t t4 = mockLastTicket();
  CHECK(t4 > t3 && w22b_synced(rt_i->id | W22B_TAG, t4) && w22b_synced(ro_i->id, t4),
        "w22b CopyTextureRegion RO -> RT: dst tagged, src untagged before submit %llu", (unsigned long long)t4);
  CHECK(env.faults == 0, "w22b no gfx faults (%u: %s)", env.faults, env.last_fault);

  h_rtv->v->Release(h_rtv);
  h_dsv->v->Release(h_dsv);
  h_cpu->v->Release(h_cpu);
  h_sv->v->Release(h_sv);
  rt->v->Release(rt);
  ds->v->Release(ds);
  uav->v->Release(uav);
  ro->v->Release(ro);
  cl->v->Release(cl);
  alloc->v->Release(alloc);
  queue->v->Release(queue);
  env_destroy(&env);
}

// A list tells the texture memory which level and slice each command wrote; a draw into one level must not claim the others.
static int wrote_only(uint32_t from, TexId id, uint32_t levels, uint32_t slice, uint32_t slices) {
  int n = 0, ok = 1;
  for (uint32_t i = from; i < mock_nwrote; i++) {
    const MockWrote *w = &mock_wrote[i % 64];
    if (w->id != id) continue;
    n++;
    ok &= w->levels == levels && w->slice == slice && w->slices == slices;
    if (!ok) fprintf(stderr, "  marked levels %x slices %u+%u\n", w->levels, w->slice, w->slices);
  }
  return n == 1 && ok;
}
static void test_writes_name_their_level(void) {
  TestEnv env;
  CHECK(env_init(&env) == 1, "levels env_init");
  if (!env.xs_dev) return;
  GfxXsDevice *dev = env.xs_dev;
  D3D12_COMMAND_QUEUE_DESC qd = { D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0 };
  ID3D12CommandQueue *queue = NULL;
  ID3D12CommandAllocator *alloc = NULL;
  GfxXsCommandList *cl = NULL;
  CHECK(dev->v->CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, (void **)&queue) == S_OK, "levels queue");
  CHECK(dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void **)&alloc) == S_OK, "levels alloc");
  CHECK(dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, NULL, &IID_ID3D12GraphicsCommandList6, (void **)&cl) == S_OK, "levels cl");
  D3D12_HEAP_PROPERTIES hp = { 1, 0, 0, 0, 0 };
  D3D12_RESOURCE_DESC td;
  memset(&td, 0, sizeof td);
  td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; td.Format = DXGI_FORMAT_R32_UINT;
  td.Width = 64; td.Height = 64; td.DepthOrArraySize = 3; td.MipLevels = 4; td.SampleDesc.Count = 1;
  td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  ID3D12Resource *t = NULL, *src = NULL;
  CHECK(dev->v->CreateCommittedResource(dev, &hp, 0, &td, 0, NULL, &IID_ID3D12Resource, (void **)&t) == S_OK, "levels texture");
  CHECK(dev->v->CreateCommittedResource(dev, &hp, 0, &td, 0, NULL, &IID_ID3D12Resource, (void **)&src) == S_OK, "levels source");
  GfxResource *ti = gfxAs(gfxXsUnwrap(t, GFX_XS_KIND_RESOURCE), K_RESOURCE);
  CHECK(ti && ti->has_id, "levels id");
  if (!ti || !ti->has_id) return;
  D3D12_DESCRIPTOR_HEAP_DESC hr = { D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, 0, 0 }, hc = { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, 0, 0 },
                             hv = { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
  GfxXsDescHeap *h_rtv = NULL, *h_cpu = NULL, *h_sv = NULL;
  CHECK(dev->v->CreateDescriptorHeap(dev, &hr, &IID_ID3D12DescriptorHeap, (void **)&h_rtv) == S_OK &&
        dev->v->CreateDescriptorHeap(dev, &hc, &IID_ID3D12DescriptorHeap, (void **)&h_cpu) == S_OK &&
        dev->v->CreateDescriptorHeap(dev, &hv, &IID_ID3D12DescriptorHeap, (void **)&h_sv) == S_OK, "levels heaps");
  D3D12_CPU_DESCRIPTOR_HANDLE rtv = h_rtv->v->GetCPUDescriptorHandleForHeapStart(h_rtv), cpu = h_cpu->v->GetCPUDescriptorHandleForHeapStart(h_cpu),
                              sv = h_sv->v->GetCPUDescriptorHandleForHeapStart(h_sv);
  D3D12_RENDER_TARGET_VIEW_DESC rd = { DXGI_FORMAT_R32_UINT, D3D12_RTV_DIMENSION_TEXTURE2DARRAY, .Texture2DArray = {2, 1, 1, 0} };
  D3D12_UNORDERED_ACCESS_VIEW_DESC ud = { DXGI_FORMAT_R32_UINT, D3D12_UAV_DIMENSION_TEXTURE2DARRAY, .Texture2DArray = {1, 1, 2, 0} };
  dev->v->CreateRenderTargetView(dev, t, &rd, rtv);
  dev->v->CreateUnorderedAccessView(dev, t, NULL, &ud, cpu);
  dev->v->CopyDescriptorsSimple(dev, 1, sv, cpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  const FLOAT cc[4] = {0};
  const UINT uc[4] = {7u, 7u, 7u, 7u};
  void *lists[1] = { cl }, *heaps[1] = { h_sv };
  static const struct { const char *what; uint32_t levels, slice, slices; } want[] = {
      {"ClearRenderTargetView", 1u << 2, 1, 1}, {"ClearUnorderedAccessViewUint", 1u << 1, 1, 2}, {"CopyTextureRegion", 1u << 3, 1, 1},
      {"barrier for one subresource", 1u << 1, 2, 1}, {"barrier for all", 0, 0, 0}, {"CopyResource", 0, 0, 0}, {"enhanced barrier, a range", 6, 1, 2},
      {"enhanced barrier, one subresource", 1u << 1, 2, 1},
  };
  const uint64_t whole = gfxWholeMarks(0);
  for (uint32_t k = 0; k < sizeof want / sizeof *want; k++) {
    const uint32_t from = mock_nwrote;
    if (k) CHECK(cl->v->Reset(cl, alloc, NULL) == S_OK, "levels reset");
    D3D12_RESOURCE_BARRIER b = {0};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = (void *)t; b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET; b.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    b.Transition.Subresource = k == 3 ? 1 + 2 * 4 : D3D12_REQ_SUBRESOURCE_ALL;
    switch (k) {
    case 0: cl->v->ClearRenderTargetView(cl, rtv, cc, 0, NULL); break;
    case 1:
      cl->v->SetDescriptorHeaps(cl, 1, heaps);
      cl->v->ClearUnorderedAccessViewUint(cl, h_sv->v->GetGPUDescriptorHandleForHeapStart(h_sv), cpu, t, uc, 0, NULL); break;
    case 2: {
      D3D12_TEXTURE_COPY_LOCATION to = { .pResource = t, .Type = 0, .SubresourceIndex = 3 + 1 * 4 }, fr = { .pResource = src, .Type = 0, .SubresourceIndex = 3 };
      cl->v->CopyTextureRegion(cl, &to, 0, 0, 0, &fr, NULL); break;
    }
    case 3: case 4: cl->v->ResourceBarrier(cl, 1, &b); break;
    case 5: cl->v->CopyResource(cl, t, src); break;
    case 6: gfxListMarkWritten(gfxXsUnwrap(cl, GFX_XS_KIND_LIST), ti, 1, 2, 1, 2); break;
    default: gfxListMarkWritten(gfxXsUnwrap(cl, GFX_XS_KIND_LIST), ti, 1 + 2 * 4, 0, 0, 0); break;
    }
    CHECK(cl->v->Close(cl) == S_OK, "levels close (%s)", want[k].what);
    queue->v->ExecuteCommandLists(queue, 1, lists);
    CHECK(wrote_only(from, ti->id, want[k].levels, want[k].slice, want[k].slices), "%s marks what it writes", want[k].what);
  }
  CHECK(gfxWholeMarks(0) == whole + 1, "only the barrier for all counts as one without a level");
  CHECK(env.faults == 0, "levels: no gfx faults (%u: %s)", env.faults, env.last_fault);
  h_rtv->v->Release(h_rtv); h_cpu->v->Release(h_cpu); h_sv->v->Release(h_sv);
  t->v->Release(t); src->v->Release(src);
  cl->v->Release(cl); alloc->v->Release(alloc); queue->v->Release(queue);
  env_destroy(&env);
}

// A placed SRV found again in the cache (`gfxXsResourceReviveSrv`) must pass the mips it shows (MostDetailedMip=3, MipLevels=4 -> 0x78) and not
// UINT32_MAX. SRVs of the whole chain, UAVs (`gfxXsResourceRevive`) and the `texRevive` for a held texture (also a writable one) pass all.
static void test_placed_srv_revive_mip_mask(int neg) {
  TestEnv env;
  CHECK(env_init(&env) == 1, "w17a env_init");
  if (!env.xs_dev) return;
  GfxXsDevice *dev = env.xs_dev;

  // Create a 10-mip 1024x1024 RO texture and a 10-mip RW (RTV+UAV) texture.
  D3D12_HEAP_PROPERTIES hp_def = { 1, 0, 0, 0, 0 };
  D3D12_RESOURCE_DESC tdesc;
  memset(&tdesc, 0, sizeof tdesc);
  tdesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  tdesc.Width = 1024; tdesc.Height = 1024; tdesc.DepthOrArraySize = 1; tdesc.MipLevels = 10;
  tdesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; tdesc.SampleDesc.Count = 1;

  ID3D12Resource *ro_tex = NULL, *rw_tex = NULL;
  CHECK(dev->v->CreateCommittedResource(dev, &hp_def, 0, &tdesc, 0, NULL, &IID_ID3D12Resource, (void **)&ro_tex) == S_OK, "w17a ro_tex");
  tdesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  CHECK(dev->v->CreateCommittedResource(dev, &hp_def, 0, &tdesc, 0, NULL, &IID_ID3D12Resource, (void **)&rw_tex) == S_OK, "w17a rw_tex");

  D3D12_DESCRIPTOR_HEAP_DESC hd = { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8, 0, 0 };
  ID3D12DescriptorHeap *heap = NULL;
  CHECK(dev->v->CreateDescriptorHeap(dev, &hd, &IID_ID3D12DescriptorHeap, (void **)&heap) == S_OK, "w17a heap");
  D3D12_CPU_DESCRIPTOR_HANDLE h0 = {0};
  heap->v->GetCPUDescriptorHandleForHeapStart(heap, &h0);

  // SRV requesting MostDetailedMip=3, MipLevels=4 -> expected mip_mask = 0x78 (mips 3..6).
  D3D12_SHADER_RESOURCE_VIEW_DESC srv_3_4;
  memset(&srv_3_4, 0, sizeof srv_3_4);
  srv_3_4.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  srv_3_4.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
  srv_3_4.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  srv_3_4.Texture2D.MostDetailedMip = 3;
  srv_3_4.Texture2D.MipLevels = 4;

  // `gfxXsResourceRevive` does pass UINT32_MAX, which would upload mips 0..2 too.
  if (neg) {
    mockTexSyncOneReset();
    gfxXsResourceRevive(ro_tex);
    CHECK(mockTexSyncOneCalls() == 1u && mockTexSyncOneLastMipMask() == UINT32_MAX,
          "w17a neg: old gfxXsResourceRevive passes UINT32_MAX (got 0x%x)", mockTexSyncOneLastMipMask());
    CHECK(mockTexSyncOneLastMipMask() != 0x78u,
          "w17a neg: old path does NOT restrict to viewed mip_mask 0x78");
    heap->v->Release(heap);
    rw_tex->v->Release(rw_tex);
    ro_tex->v->Release(ro_tex);
    env_destroy(&env);
    return;
  }

  // 1. Placed SRV cache-hit revive with MostDetailedMip=3, MipLevels=4 -> mip_mask 0x78 + TEX_REVIVE_BRIDGE.
  mockTexSyncOneReset();
  gfxXsResourceReviveSrv(ro_tex, &srv_3_4);
  CHECK(mockTexReviveCalls() == 1u, "w17a bridge SRV called texRevive once (got %u)", mockTexReviveCalls());
  CHECK(mockTexSyncOneCalls() == 1u, "w17a bridge SRV called texSyncOneMipsCause once (got %u)", mockTexSyncOneCalls());
  CHECK(mockTexSyncOneLastMipMask() == 0x78u, "w17a bridge SRV mip_mask == 0x78 (got 0x%x)", mockTexSyncOneLastMipMask());
  CHECK(mockTexSyncOneLastCause() == TEX_REVIVE_BRIDGE, "w17a bridge SRV cause == TEX_REVIVE_BRIDGE (got %d)", (int)mockTexSyncOneLastCause());

  // 2. Subsequent CreateShaderResourceView passes the exact same mip_mask 0x78 with cause TEX_REVIVE_SRV.
  mockTexSyncOneReset();
  dev->v->CreateShaderResourceView(dev, ro_tex, &srv_3_4, h0);
  CHECK(mockTexReviveCalls() >= 1u && mockTexSyncOneCalls() >= 1u, "w17a gfxSRV revived & synced");
  CHECK(mockTexSyncOneLastMipMask() == 0x78u, "w17a gfxSRV mip_mask == 0x78 (got 0x%x)", mockTexSyncOneLastMipMask());
  CHECK(mockTexSyncOneLastCause() == TEX_REVIVE_SRV, "w17a gfxSRV cause == TEX_REVIVE_SRV (got %d)", (int)mockTexSyncOneLastCause());

  // 3. Subsequent SRV requesting MostDetailedMip=0, MipLevels=1 -> mip_mask 0x1.
  D3D12_SHADER_RESOURCE_VIEW_DESC srv_0_1 = srv_3_4;
  srv_0_1.Texture2D.MostDetailedMip = 0;
  srv_0_1.Texture2D.MipLevels = 1;
  mockTexSyncOneReset();
  gfxXsResourceReviveSrv(ro_tex, &srv_0_1);
  CHECK(mockTexSyncOneCalls() == 1u && mockTexSyncOneLastMipMask() == 0x1u,
        "w17a mip 0..0 SRV mip_mask == 0x1 (got 0x%x)", mockTexSyncOneLastMipMask());

  // 4. Full SRV (desc == NULL or MostDetailedMip=0, MipLevels=-1) -> UINT32_MAX.
  mockTexSyncOneReset();
  gfxXsResourceReviveSrv(ro_tex, NULL);
  CHECK(mockTexSyncOneCalls() == 1u && mockTexSyncOneLastMipMask() == UINT32_MAX,
        "w17a NULL SRV desc -> UINT32_MAX (got 0x%x)", mockTexSyncOneLastMipMask());

  D3D12_SHADER_RESOURCE_VIEW_DESC srv_full = srv_3_4;
  srv_full.Texture2D.MostDetailedMip = 0;
  srv_full.Texture2D.MipLevels = 0xffffffffu;
  mockTexSyncOneReset();
  gfxXsResourceReviveSrv(ro_tex, &srv_full);
  CHECK(mockTexSyncOneCalls() == 1u && mockTexSyncOneLastMipMask() == UINT32_MAX,
        "w17a MostDetailedMip=0 MipLevels=-1 -> UINT32_MAX (got 0x%x)", mockTexSyncOneLastMipMask());

  // 5. Partial tail SRV (MostDetailedMip=3, MipLevels=-1 on 10-mip tex) -> bits 3..9 = 0x3f8.
  D3D12_SHADER_RESOURCE_VIEW_DESC srv_3_all = srv_3_4;
  srv_3_all.Texture2D.MostDetailedMip = 3;
  srv_3_all.Texture2D.MipLevels = 0xffffffffu;
  mockTexSyncOneReset();
  gfxXsResourceReviveSrv(ro_tex, &srv_3_all);
  CHECK(mockTexSyncOneCalls() == 1u && mockTexSyncOneLastMipMask() == 0x3f8u,
        "w17a MostDetailedMip=3 MipLevels=-1 -> 0x3f8 (got 0x%x)", mockTexSyncOneLastMipMask());

  // 6. A placed UAV found again (`gfxXsResourceRevive`) -> UINT32_MAX for a read-only one; for a writable one `texRevive` must still run always, and
  // without lazy conversion it makes no sync jobs.
  mockTexSyncOneReset();
  gfxXsResourceRevive(ro_tex);
  CHECK(mockTexReviveCalls() == 1u && mockTexSyncOneCalls() == 1u && mockTexSyncOneLastMipMask() == UINT32_MAX,
        "w17a UAV/full revive passes UINT32_MAX (got 0x%x)", mockTexSyncOneLastMipMask());

  mockTexSyncOneReset();
  gfxXsResourceReviveSrv(rw_tex, &srv_3_4);
  CHECK(mockTexReviveCalls() == 1u && mockTexSyncOneCalls() == 0u,
        "w17a RW C3 safety: texRevive ran unconditionally (%u) without RO sync (%u)",
        mockTexReviveCalls(), mockTexSyncOneCalls());

  heap->v->Release(heap);
  rw_tex->v->Release(rw_tex);
  ro_tex->v->Release(ro_tex);
  env_destroy(&env);
}

static void test_mixed_bar_ranges_omit_priv_tex(void) {
  TestEnv env;
  CHECK(env_init(&env) == 1, "w17c env_init");
  if (!env.xs_dev) return;
  GfxXsDevice *dev = env.xs_dev;
  D3D12_COMMAND_QUEUE_DESC qd = { D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0 };
  ID3D12CommandQueue *queue = NULL;
  ID3D12CommandAllocator *alloc = NULL;
  GfxXsCommandList *cl = NULL;
  CHECK(dev->v->CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, (void **)&queue) == S_OK, "w17c queue");
  CHECK(dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void **)&alloc) == S_OK, "w17c alloc");
  CHECK(dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, NULL, &IID_ID3D12GraphicsCommandList6, (void **)&cl) == S_OK, "w17c cl");

  D3D12_HEAP_PROPERTIES hp_def = { 1, 0, 0, 0, 0 };
  D3D12_RESOURCE_DESC bdesc;
  memset(&bdesc, 0, sizeof bdesc);
  bdesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  bdesc.Width = 4096; bdesc.Height = 1; bdesc.DepthOrArraySize = 1; bdesc.MipLevels = 1;
  bdesc.SampleDesc.Count = 1; bdesc.Layout = 1;
  ID3D12Resource *buf = NULL, *tex = NULL;
  CHECK(dev->v->CreateCommittedResource(dev, &hp_def, 0, &bdesc, 0, NULL, &IID_ID3D12Resource, (void **)&buf) == S_OK, "w17c buf");

  D3D12_RESOURCE_DESC tdesc;
  memset(&tdesc, 0, sizeof tdesc);
  tdesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  tdesc.Width = 64; tdesc.Height = 64; tdesc.DepthOrArraySize = 1; tdesc.MipLevels = 1;
  tdesc.Format = 28; // DXGI_FORMAT_R8G8B8A8_UNORM
  tdesc.SampleDesc.Count = 1;
  tdesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  CHECK(dev->v->CreateCommittedResource(dev, &hp_def, 0, &tdesc, 0, NULL, &IID_ID3D12Resource, (void **)&tex) == S_OK, "w17c priv tex");

  const uint64_t buf_va = buf->v->GetGPUVirtualAddress(buf);
  const uint32_t buf_fp = (uint32_t)(buf_va / MEM_PAGE);
  const uint32_t buf_ep = (uint32_t)((buf_va + 4096ull - 1ull) / MEM_PAGE) + 1u;

  D3D12_RESOURCE_BARRIER uav_buf = { .Type = D3D12_RESOURCE_BARRIER_TYPE_UAV, .UAV = { buf } };
  D3D12_RESOURCE_BARRIER uav_tex = { .Type = D3D12_RESOURCE_BARRIER_TYPE_UAV, .UAV = { tex } };
  D3D12_RESOURCE_BARRIER uav_null = { .Type = D3D12_RESOURCE_BARRIER_TYPE_UAV, .UAV = { NULL } };

  // [0] Pure private texture barrier: TEX_ONLY, scoped hull, range_n == 0 (omits private tex VA from bar_ranges[]).
  cl->v->ResourceBarrier(cl, 1, &uav_tex);
  cl->v->CopyBufferRegion(cl, buf, 128, buf, 0, 64);

  // [1] Mixed batch {priv_tex, buf} in one call: bar_ranges[] contains only buf's exact range (range_n == 1).
  D3D12_RESOURCE_BARRIER mix_pair[2] = { uav_tex, uav_buf };
  cl->v->ResourceBarrier(cl, 2, mix_pair);
  cl->v->CopyBufferRegion(cl, buf, 128, buf, 0, 64);

  // [2] Coalesced back-to-back [priv_tex] then [buf]: preserves only buf's exact range (range_n == 1).
  cl->v->ResourceBarrier(cl, 1, &uav_tex);
  cl->v->ResourceBarrier(cl, 1, &uav_buf);
  cl->v->CopyBufferRegion(cl, buf, 128, buf, 0, 64);

  // [3] Coalesced back-to-back [buf] then [priv_tex]: preserves only buf's exact range (range_n == 1).
  cl->v->ResourceBarrier(cl, 1, &uav_buf);
  cl->v->ResourceBarrier(cl, 1, &uav_tex);
  cl->v->CopyBufferRegion(cl, buf, 128, buf, 0, 64);

  // [4] Negative control: mixed {priv_tex, buf, NULL UAV} must fail closed (NEEDS_ALIAS, range_n == 0).
  D3D12_RESOURCE_BARRIER mix_null[3] = { uav_tex, uav_buf, uav_null };
  cl->v->ResourceBarrier(cl, 3, mix_null);

  CHECK(cl->v->Close(cl) == S_OK, "w17c close");
  uint64_t t0 = mockLastTicket();
  void *lists[1] = { cl };
  queue->v->ExecuteCommandLists(queue, 1, lists);
  execDrain(env.exec);

  const ExecStream *st = mockStream(t0 + 1u);
  CHECK(st && st->nbarriers == 5u, "w17c: expected 5 barriers (got %u)", st ? st->nbarriers : 0u);
  if (st && st->nbarriers == 5u) {
    // [0] pure private texture
    CHECK((st->barriers[0].after & EXEC_BARRIER_TEX_ONLY) &&
          !(st->barriers[0].after & (EXEC_BARRIER_NEEDS_ALIAS | EXEC_BARRIER_SL_TEX | EXEC_BARRIER_BUFFER_ONLY)) &&
          st->barriers[0].end_page > st->barriers[0].first_page && st->barriers[0].range_n == 0u,
          "w17c[0]: pure priv tex has TEX_ONLY, hull, range_n==0 (after=0x%x rn=%u)",
          st->barriers[0].after, st->barriers[0].range_n);
    // [1], [2], [3] mixed (single call, tex->buf coalesce, buf->tex coalesce)
    for (uint32_t bi = 1u; bi <= 3u; bi++) {
      const ExecBarrier *eb = &st->barriers[bi];
      CHECK(!(eb->after & (EXEC_BARRIER_TEX_ONLY | EXEC_BARRIER_BUFFER_ONLY | EXEC_BARRIER_NEEDS_ALIAS | EXEC_BARRIER_SL_TEX)) &&
            eb->range_n == 1u && st->bar_ranges &&
            eb->range_off < st->nbar_ranges &&
            st->bar_ranges[eb->range_off].first_page == buf_fp &&
            st->bar_ranges[eb->range_off].end_page == buf_ep,
            "w17c[%u]: mixed barrier keeps ONLY buffer range [%u,%u) (after=0x%x rn=%u)",
            bi, buf_fp, buf_ep, eb->after, eb->range_n);
    }
    // [4] negative control: NULL UAV fails closed
    CHECK((st->barriers[4].after & EXEC_BARRIER_NEEDS_ALIAS) && st->barriers[4].range_n == 0u && !st->barriers[4].end_page,
          "w17c[4]: NULL UAV fails closed (after=0x%x rn=%u)", st->barriers[4].after, st->barriers[4].range_n);
  }

  tex->v->Release(tex);
  buf->v->Release(buf);
  cl->v->Release(cl);
  alloc->v->Release(alloc);
  queue->v->Release(queue);
  env_destroy(&env);
}

// A list that execute() cuts for XnTmOps.copied_next arrives whole and in order
// The owner is a stand-in that asks for a cut before every single op. All ops, with every barrier, binding and copy they name, must
// arrive as from the uncut list, the wait in the list must stay at its place, and copied_into must follow each piece at once.
static struct { Exec *exec; int cut; uint32_t next, pieces, wrong; uint64_t ticket; ExecHandle tex; uint32_t told, homes; TexId surface; int has_surface; uint64_t seen; char said[32]; } g_lc;
// What execute() does, in order: S a piece queued, Y the owner's textures held, M the surface marked as written, H its bytes brought home.
static void lc_made(XnTmGame *g, const TexDesc *d, uint64_t va) { (void)g; (void)d; (void)va; }
static void lc_say(char c) {
  const uint64_t now = mockLastTicket();
  for (; g_lc.seen < now; g_lc.seen++) if (strlen(g_lc.said) + 2 < sizeof g_lc.said) strcat(g_lc.said, "S");
  if (c && strlen(g_lc.said) + 2 < sizeof g_lc.said) g_lc.said[strlen(g_lc.said)] = c;
}
static int lc_take(XnTmGame *g, const TexDesc *d, uint64_t va, const ExecTextureDesc *t, uint32_t st, uint32_t *id, ExecHandle *tex, ExecHandle *stencil) {
  (void)g; (void)d; (void)va; (void)st; (void)stencil;
  *tex = g_lc.tex = execTexture(g_lc.exec, t);
  *id = 1;
  return *tex != 0;
}
static void lc_give(XnTmGame *g, uint32_t id) { (void)g; (void)id; }
static void lc_row(XnTmGame *g, uint32_t row, uint32_t gen, uint32_t id) { (void)g; (void)row; (void)gen; (void)id; }
static int lc_name(XnTmGame *g, const uint32_t *w, uint32_t n) { (void)g; (void)w; (void)n; return 0; }
static void lc_sync_words(XnTmGame *g, const uint32_t *w, uint32_t n) { (void)g; (void)w; (void)n; }
static void lc_device(XnTmGame *g, struct GfxDevice *d) { (void)g; (void)d; }
static void lc_ids(XnTmGame *g, const uint32_t *ids, uint32_t n) { (void)g; (void)ids; (void)n; }
static void lc_sync(XnTmGame *g) { (void)g; }
static void lc_wrote(XnTmGame *g, uint32_t q, uint64_t va, uint64_t n, uint32_t by, uint64_t at) { (void)g; (void)q; (void)va; (void)n; (void)by; (void)at; }
#ifdef XN_TM_CUT
static uint32_t lc_copied_next(XnTmGame *g, const uint32_t *ids, uint32_t n, const ExecStream *s, uint32_t from, uint32_t to) {
  (void)g; (void)ids; (void)n; (void)s;
  return g_lc.cut && from + 1 < to ? from + 1 : to;
}
#endif
static void lc_copied_into(XnTmGame *g, uint32_t q, const uint32_t *ids, uint32_t n, const ExecStream *s, uint32_t from, uint32_t to) {
  (void)g; (void)q; (void)ids; (void)n; (void)s;
  g_lc.wrong += from != g_lc.next || to <= from || mockLastTicket() != g_lc.ticket + 1;
  g_lc.next = to; g_lc.ticket = mockLastTicket(); g_lc.pieces++;
}
#ifdef XN_TM_CUT
static void lc_copied(XnTmGame *g, uint32_t q, const uint32_t *ids, uint32_t n, const ExecStream *s, uint64_t at) { (void)g; (void)q; (void)ids; (void)n; (void)s; (void)at; g_lc.told++; }
#endif
static void lc_home(XnTmGame *g, uint32_t id, uint32_t mips) { (void)mips; (void)g; g_lc.homes += id == 1; lc_say('H'); }
static void lc_barrier(XnTmGame *g, uint32_t id) { (void)g; if (id == 1) lc_say('B'); }
static void lc_hold(XnTmGame *g, const uint32_t *ids, uint32_t n) { (void)g; (void)ids; (void)n; lc_say('Y'); }
extern uint64_t mock_raw_up_lo, mock_raw_up_hi;
extern void (*mock_raw_up_queued)(void);
extern uint32_t mock_raw_told, mock_raw_later;
extern TexId mock_raw_tex;
extern int mock_tex_way;
void mockFailSubmit(int on);
extern uint32_t mock_join_h;
static void lc_up(void) { lc_say('U'); }
static int lc_over(XnTmGame *g, TexId s, uint32_t id) { (void)g; return g_lc.has_surface && s == g_lc.surface && id == 1; }
static void lc_surface(XnTmGame *g, TexId id, uint64_t va, uint64_t n) { (void)g; (void)id; (void)va; (void)n; }
static void lc_surface_wrote(XnTmGame *g, uint32_t q, TexId id, uint64_t at) { (void)g; (void)q; (void)at; if (g_lc.has_surface && id == g_lc.surface) lc_say('M'); }
// The ops of the streams (first, last]; *bad counts streams whose tables are not those of `whole`.
static uint32_t lc_ops(uint64_t first, uint64_t last, const ExecStream *whole, ExecOp *out, uint32_t max, uint32_t *bad) {
  uint32_t n = 0;
  for (uint64_t t = first + 1; t <= last; t++) {
    const ExecStream *s = mockStream(t);
    if (!s) { ++*bad; continue; }
#define SAME(count, table) (s->count == whole->count && (!s->count || !memcmp(s->table, whole->table, s->count * sizeof *s->table)))
    if (!SAME(nbarriers, barriers) || !SAME(nbar_ranges, bar_ranges) || !SAME(ncopies, copies) || !SAME(nlabels, labels) || !SAME(ndispatches, dispatches) ||
        !SAME(nbinds, binds) || !SAME(upload_bytes, upload)) ++*bad;
#undef SAME
    for (uint32_t i = 0; i < s->nops && n < max; i++) out[n++] = s->ops[i];
  }
  return n;
}
// Copies into the owner's texture t over a surface that lies on the same memory: what was drawn before the copy is marked and brought
// home between the two, what was drawn after it is marked behind the list.
static void list_cut_over_a_drawn_surface(TestEnv *e, ID3D12CommandQueue *q, ID3D12Resource *t, ID3D12Resource *buf) {
  ID3D12Device2 *dev = e->inner_dev;
  D3D12_RESOURCE_DESC sd = { .Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = 64, .Height = 64, .DepthOrArraySize = 1, .MipLevels = 1, .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc = {1, 0}, .Layout = 0, .Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET };
  D3D12_HEAP_PROPERTIES hp = { .Type = D3D12_HEAP_TYPE_DEFAULT };
  D3D12_RESOURCE_DESC md = { .Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = 65536, .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = {1, 0}, .Layout = 1 };
  ID3D12Resource *s = NULL, *mem = NULL;   // the stand-in for the store by hand wants memory below its textures
  CHECK(dev->v->CreateCommittedResource(dev, &hp, 0, &md, 0, NULL, &IID_ID3D12Resource, (void **)&mem) == S_OK, "cut over a surface: its memory (%s)", e->last_fault);
  if (!mem) return;
  CHECK(gfxCreatePlacedResourceAtVa(dev, mem->v->GetGPUVirtualAddress(mem), &sd, 0, NULL, &IID_ID3D12Resource, (void **)&s) == S_OK, "cut over a surface: the surface (%s)", e->last_fault);
  if (!s) { mem->v->Release(mem); return; }
  CHECK(((GfxResource *)s)->has_id && !((GfxResource *)s)->tm_id, "cut over a surface: the surface is not the old engine's");
  g_lc.surface = ((GfxResource *)s)->id;
  g_lc.has_surface = 1;
  g_lc.cut = 0;
  static const struct { const char *name, *list[2], *want; } T[] = {   // s: into the surface, t: into the texture, r: into the surface's memory by address
    {"drawn, then copied over", {"st"}, "YSMHS"},
    {"drawn again behind the copy", {"sts"}, "YSMHSM"},
    {"drawn between two copies", {"tst"}, "YSMHS"},
    {"two copies over one draw", {"stt"}, "YSMHS"},
    {"twice", {"stst"}, "YSMHSMHS"},
    {"drawn behind the copy only", {"ts"}, "YSM"},
    {"drawn in the list before", {"s", "t"}, "YSMYS"},
    {"copied in the list before", {"t", "s"}, "YYSSM"},
    // The surface takes what was written by address right behind the write, if a draw comes behind it.
    {"written, then drawn", {"rs"}, "YSUSM"},
    {"written twice, then drawn", {"rrs"}, "YSUSM"},
    {"written, drawn by the next list", {"r", "s"}, "YYSUSM"},
    {"drawn, then written", {"sr"}, "YSM"},
    {"written only", {"r"}, "YS"},
  };
  mock_raw_up_lo = mem->v->GetGPUVirtualAddress(mem); mock_raw_up_hi = mock_raw_up_lo + 65536; mock_raw_up_queued = lc_up;
  for (uint32_t i = 0; i < sizeof T / sizeof *T; i++) {
    ID3D12CommandAllocator *a[2] = {0}; ID3D12GraphicsCommandList6 *cl[2] = {0};
    uint32_t n = 0;
    int ok = 1;
    for (; n < 2 && T[i].list[n]; n++) {
      ok = ok && dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void **)&a[n]) == S_OK &&
           dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, a[n], NULL, &IID_ID3D12GraphicsCommandList6, (void **)&cl[n]) == S_OK;
      if (!ok) { n++; break; }
      for (const char *p = T[i].list[n]; *p; p++) {
        if (*p == 'r') { cl[n]->v->CopyBufferRegion(cl[n], mem, 1024, buf, 0, 256); continue; }
        D3D12_TEXTURE_COPY_LOCATION dst = { .pResource = *p == 's' ? s : t, .Type = 0, .SubresourceIndex = 0 }, from = { .pResource = buf, .Type = 1, .PlacedFootprint = {0, {DXGI_FORMAT_R8G8B8A8_UNORM, 64, 64, 1, 256}} };
        cl[n]->v->CopyTextureRegion(cl[n], &dst, 0, 0, 0, &from, NULL);
      }
      ok = cl[n]->v->Close(cl[n]) == S_OK;
    }
    CHECK(ok, "%s: the lists (%s)", T[i].name, e->last_fault);
    if (ok) {
      memset(g_lc.said, 0, sizeof g_lc.said);
      g_lc.seen = g_lc.ticket = mockLastTicket(); g_lc.next = 0;
      void *lists[2] = { cl[0], cl[1] };
      q->v->ExecuteCommandLists(q, n, lists);
      lc_say(0);
      CHECK(!strcmp(g_lc.said, T[i].want), "%s: %s, not %s", T[i].name, g_lc.said, T[i].want);
      execDrain(e->exec);
    }
    for (uint32_t k = 0; k < n; k++) { if (cl[k]) cl[k]->v->Release(cl[k]); if (a[k]) a[k]->v->Release(a[k]); }
  }
  mock_raw_up_hi = 0; mock_raw_up_queued = NULL;
  s->v->Release(s);
  mem->v->Release(mem);
  g_lc.has_surface = 0;
}
// The same with a surface of two levels, drawn on both sides of what stands between: a copy into t, or an aliasing barrier for it. Each
// level is marked once, at its place: the first one marked again behind the list would count as newer than what was written there since.
static void list_cut_between_two_levels(TestEnv *e, ID3D12CommandQueue *q, ID3D12Resource *t, ID3D12Resource *buf) {
  ID3D12Device2 *dev = e->inner_dev;
  D3D12_RESOURCE_DESC sd = { .Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = 64, .Height = 64, .DepthOrArraySize = 1, .MipLevels = 2, .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc = {1, 0}, .Layout = 0, .Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET };
  D3D12_HEAP_PROPERTIES hp = { .Type = D3D12_HEAP_TYPE_DEFAULT };
  D3D12_RESOURCE_DESC md = { .Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = 131072, .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = {1, 0}, .Layout = 1 };
  ID3D12Resource *s = NULL, *mem = NULL;
  const uint64_t lists0 = gfxNoted(GFX_N_LAST_LISTS), marks0 = gfxNoted(GFX_N_LAST_MARKS);
  CHECK(dev->v->CreateCommittedResource(dev, &hp, 0, &md, 0, NULL, &IID_ID3D12Resource, (void **)&mem) == S_OK &&
        gfxCreatePlacedResourceAtVa(dev, mem->v->GetGPUVirtualAddress(mem), &sd, 0, NULL, &IID_ID3D12Resource, (void **)&s) == S_OK, "one level each: the surface (%s)", e->last_fault);
  if (!s) { if (mem) mem->v->Release(mem); return; }
  g_lc.surface = ((GfxResource *)s)->id; g_lc.has_surface = 1; g_lc.cut = 0;
  static const struct { const char *list, *want; uint32_t n, levels[3]; } T[] = {   // 0, 1: into that level of s; t: into t; r: s is read next; b: the barrier, a piece of its own at the end of a list; w: a wait; |: the next list
    {"0t1", "YSMHSM", 2, {1, 2}}, {"0b1", "BYSMBSM", 2, {1, 2}}, {"01b", "BYSMBS", 1, {3}}, {"0b0", "BYSMBSM", 2, {1, 1}}, {"0b1b0", "BYSMBSMBSM", 3, {1, 2, 1}},
    // The barrier joins the one in front of it. At the end of a list its place is then behind all commands.
    {"0rb", "BYSMB", 1, {1}}, {"0rb1", "BYSMBSM", 2, {1, 2}}, {"0rbt", "BYSMBS", 1, {1}}, {"0rbb", "BYSMB", 1, {1}}, {"0rbrb", "BYSMB", 1, {1}}, {"0brb", "BYSMBSB", 1, {1}},
    {"01rb", "BYSMB", 1, {3}}, {"0rbw", "BYSMB", 1, {1}}, {"0rbw1", "BYSMBSM", 2, {1, 2}}, {"0rb|1", "BYYSMBSM", 2, {1, 2}},
  };
  for (uint32_t i = 0; i < sizeof T / sizeof *T; i++) {
    ID3D12CommandAllocator *a = NULL; ID3D12GraphicsCommandList6 *all[2] = {NULL, NULL}, *cl = NULL;
    UINT nl = 0;
    int ok = dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void **)&a) == S_OK &&
             dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, a, NULL, &IID_ID3D12GraphicsCommandList6, (void **)&cl) == S_OK;
    all[nl++] = cl;
    for (const char *p = T[i].list; ok && *p; p++) {
      const D3D12_RESOURCE_BARRIER alias = { .Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING, .Aliasing = {NULL, t} };
      if (*p == 'w') { const uint64_t va = buf->v->GetGPUVirtualAddress(buf); ok = gfxListWaitValue(cl, va + 32768, 8, 3, 0, 0) == S_OK; continue; }
      if (*p == '|') {
        ok = cl->v->Close(cl) == S_OK && dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, a, NULL, &IID_ID3D12GraphicsCommandList6, (void **)&all[1]) == S_OK;
        if (ok) cl = all[nl++];
        continue;
      }
      const D3D12_RESOURCE_BARRIER read = { .Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION, .Transition = {s, 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE} };
      if (*p == 'b' || *p == 'r') { cl->v->ResourceBarrier(cl, 1, *p == 'b' ? &alias : &read); continue; }
      const UINT level = *p == '1', side = 64u >> level;
      D3D12_TEXTURE_COPY_LOCATION dst = { .pResource = *p == 't' ? t : s, .Type = 0, .SubresourceIndex = level }, from = { .pResource = buf, .Type = 1, .PlacedFootprint = {0, {DXGI_FORMAT_R8G8B8A8_UNORM, side, side, 1, 256}} };
      cl->v->CopyTextureRegion(cl, &dst, 0, 0, 0, &from, NULL);
    }
    ok = ok && cl->v->Close(cl) == S_OK;
    CHECK(ok, "one level each: %s: the list (%s)", T[i].list, e->last_fault);
    if (ok) {
      memset(g_lc.said, 0, sizeof g_lc.said);
      g_lc.seen = g_lc.ticket = mockLastTicket(); g_lc.next = 0;
      const uint32_t first = mock_nwrote;
      void *lists[2] = { all[0], all[1] };
      q->v->ExecuteCommandLists(q, nl, lists);
      lc_say(0);
      CHECK(!strcmp(g_lc.said, T[i].want), "one level each: %s: %s, not %s", T[i].list, g_lc.said, T[i].want);
      uint32_t n = 0;
      for (uint32_t k = first; k < mock_nwrote; k++) {
        const MockWrote *w = &mock_wrote[k % 64];
        if (w->id != g_lc.surface) continue;
        CHECK(n < T[i].n && w->levels == T[i].levels[n], "one level each: %s: mark %u is for levels %x", T[i].list, n, w->levels);
        n++;
      }
      CHECK(n == T[i].n, "one level each: %s: %u marks, not %u", T[i].list, n, T[i].n);
      execDrain(e->exec);
    }
    for (UINT k = 0; k < 2; k++) if (all[k]) all[k]->v->Release(all[k]);
    if (a) a->v->Release(a);
  }
  // 0rb, 0rbb, 0rbrb, 01rb, 0rb|1 end on a barrier that joined the one before; in 0brb the first b has marked the surface already. 0rbw: the wait has a piece of its own.
  const uint64_t ends = gfxNoted(GFX_N_LAST_LISTS) - lists0, marks = gfxNoted(GFX_N_LAST_MARKS) - marks0;
  CHECK(ends == 6 && marks == 5, "one level each: counted %llu lists that end on a merged barrier and %llu marks there, not 6 and 5", (unsigned long long)ends, (unsigned long long)marks);
  s->v->Release(s);
  mem->v->Release(mem);
  g_lc.has_surface = 0;
}
// A barrier names the level that a shader is about to write, but the shader may write others too: an earlier list put them into that state,
// or no barrier has ever named them, and only the end of the GPU's work says so. A barrier for t, or a copy into it, that follows in the same list must
// count them as written. Without a shader that stores between the two, the named level alone counts.
static void list_cut_behind_a_store(TestEnv *e, ID3D12CommandQueue *q, ID3D12Resource *t, ID3D12Resource *buf, ID3D12RootSignature *rs, ID3D12PipelineState *pso) {
  gfxNoteUndefined(t, 0); gfxNoteUndefined(t, 1); gfxNoteUndefined(buf, 0);
  CHECK(gfxNoted(GFX_N_UNDEFINED) == 3 && gfxNoted(GFX_N_UNDEFINED_TM) == 2 && gfxNoted(GFX_N_UNDEFINED_TM_KEEPS) == 1, "barriers from layout UNDEFINED are not counted right");
  ID3D12Device2 *dev = e->inner_dev;
  D3D12_RESOURCE_DESC sd = { .Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = 64, .Height = 64, .DepthOrArraySize = 1, .MipLevels = 2, .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc = {1, 0}, .Layout = 0, .Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS };
  D3D12_HEAP_PROPERTIES hp = { .Type = D3D12_HEAP_TYPE_DEFAULT };
  D3D12_RESOURCE_DESC md = { .Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = 131072, .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = {1, 0}, .Layout = 1 };
  ID3D12Resource *s = NULL, *mem = NULL;
  CHECK(dev->v->CreateCommittedResource(dev, &hp, 0, &md, 0, NULL, &IID_ID3D12Resource, (void **)&mem) == S_OK &&
        gfxCreatePlacedResourceAtVa(dev, mem->v->GetGPUVirtualAddress(mem), &sd, 0, NULL, &IID_ID3D12Resource, (void **)&s) == S_OK, "behind a store: the surface (%s)", e->last_fault);
  if (!s) { if (mem) mem->v->Release(mem); return; }
  g_lc.surface = ((GfxResource *)s)->id; g_lc.has_surface = 1; g_lc.cut = 0;
  GfxPso *const p = (GfxPso *)pso;
  const uint8_t was = atomic_load(&p->stores_image);
  // u: level 0 goes to the shaders that store, U: level 1 does, o: level 0 leaves them, O: level 1 does; d: a dispatch that stores to images,
  // c: one that does not; b, t: as above. |: the next list, in a call of its own. at: the levels marked before the bytes are brought
  // home for the last list's first b or t; all: those marked by the whole last list, with so many marks (0: not looked at). New: the surface is made anew, no barrier has named it yet.
  static const struct { const char *list; int fresh; uint32_t at, all, marks, behind; } T[] = {   // behind: the levels marked behind that
    {"O|udtUd", 1, 3, 3, 2, 2}, {"O|udbUd", 1, 3, 3, 2, 2}, {"O|udtUdb", 1, 3, 3, 2, 2}, {"O|udtUdud", 1, 3, 3, 2, 3},   // handed over, then a barrier names another level, or both
    {"1udobd", 1, 1, 1, 1, 0}, {"1udotd", 1, 1, 1, 1, 0}, {"1udobtd", 1, 1, 1, 1, 0}, {"1ubud", 1, 1, 1, 2, 0},           // 1: a surface with one level, which has left the state before its memory went
    {"O|udobd", 1, 1, 1, 1, 0}, {"O|udbtdd", 1, 1, 1, 1, 0},
    {"udb", 1, 3, 3, 0, 0}, {"udt", 1, 3, 3, 0, 0}, {"dub", 1, 3, 3, 0, 0}, {"ud", 1, 0, 3, 0, 0},                      // nobody has ever said where level 1 is
    {"ub", 1, 1, 1, 0, 0}, {"ucb", 1, 1, 1, 0, 0}, {"uc", 1, 0, 1, 0, 0}, {"ubd", 1, 1, 1, 1, 0}, {"udbd", 1, 3, 3, 1, 0},    // no shader that stores, or only behind the barrier: the memory is t's by then
    {"O|udtd", 1, 1, 1, 1, 0}, {"O|udbtd", 1, 1, 1, 1, 0}, {"O|ubud", 1, 1, 1, 2, 0}, {"O|udtud", 1, 1, 1, 2, 0},     // unless a barrier names the surface again
    {"O|udb", 1, 1, 1, 0, 0}, {"O|udt", 0, 1, 1, 0, 0}, {"O|ud", 0, 0, 1, 0, 0},                                  // level 1 is known to be elsewhere
    {"U|udb", 0, 3, 3, 0, 0}, {"U|ud", 0, 0, 3, 0, 0}, {"UO|udb", 0, 1, 1, 0, 0}, {"OU|udb", 0, 3, 3, 0, 0},            // an earlier list put it there, or took it away again
    {"udO|udb", 0, 1, 1, 0, 0}, {"O|uUdb", 0, 3, 3, 0, 0}, {"O|udbod", 0, 1, 1, 1, 0},
  };
  for (uint32_t i = 0; i < sizeof T / sizeof *T; i++) {
    if (T[i].fresh) {
      sd.MipLevels = *T[i].list == '1' ? 1 : 2;
      s->v->Release(s); s = NULL;
      execDrain(e->exec);
      if (gfxCreatePlacedResourceAtVa(dev, mem->v->GetGPUVirtualAddress(mem), &sd, 0, NULL, &IID_ID3D12Resource, (void **)&s) != S_OK || !s) { CHECK(0, "behind a store: %s: the surface again", T[i].list); break; }
      g_lc.surface = ((GfxResource *)s)->id;
    }
    const uint64_t behind = gfxNoted(GFX_N_STORE_AFTER_OVER);   // counted while a list is recorded
    ID3D12CommandAllocator *a = NULL; ID3D12GraphicsCommandList6 *cl = NULL;
    int ok = dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void **)&a) == S_OK &&
             dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, a, NULL, &IID_ID3D12GraphicsCommandList6, (void **)&cl) == S_OK;
    if (ok) { cl->v->SetComputeRootSignature(cl, rs); cl->v->SetPipelineState(cl, pso); }
    for (const char *c = T[i].list; ok && *c; c++) {
      if (*c == '|') {
        void *lists[1] = { cl };
        ok = cl->v->Close(cl) == S_OK;
        if (ok) q->v->ExecuteCommandLists(q, 1, lists);
        execDrain(e->exec);
        ok = ok && a->v->Reset(a) == S_OK && cl->v->Reset(cl, a, NULL) == S_OK;
        if (ok) { cl->v->SetComputeRootSignature(cl, rs); cl->v->SetPipelineState(cl, pso); }
        continue;
      }
      const int into = *c == 'u' || *c == 'U', level1 = *c == 'U' || *c == 'O';
      const D3D12_RESOURCE_BARRIER alias = { .Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING, .Aliasing = {NULL, t} },
        move = { .Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION, .Transition = {s, (UINT)level1, into ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                                                 into ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE} };
      if (strchr("uUoO", *c)) cl->v->ResourceBarrier(cl, 1, &move);
      if (*c == 'b') cl->v->ResourceBarrier(cl, 1, &alias);
      if (*c == 'd' || *c == 'c') { atomic_store(&p->stores_image, *c == 'd'); cl->v->Dispatch(cl, 1, 1, 1); }
      if (*c == 't') {
        D3D12_TEXTURE_COPY_LOCATION dst = { .pResource = t, .Type = 0 }, from = { .pResource = buf, .Type = 1, .PlacedFootprint = {0, {DXGI_FORMAT_R8G8B8A8_UNORM, 64, 64, 1, 256}} };
        cl->v->CopyTextureRegion(cl, &dst, 0, 0, 0, &from, NULL);
      }
    }
    ok = ok && cl->v->Close(cl) == S_OK;
    CHECK(ok, "behind a store: %s: the list (%s)", T[i].list, e->last_fault);
    if (ok) {
      memset(g_lc.said, 0, sizeof g_lc.said);
      g_lc.seen = g_lc.ticket = mockLastTicket(); g_lc.next = 0;
      const uint32_t first = mock_nwrote;
      const uint64_t stores = gfxNoted(GFX_N_STORE_MARKS), wider = gfxNoted(GFX_N_STORE_WIDER);
      void *lists[1] = { cl };
      q->v->ExecuteCommandLists(q, 1, lists);
      lc_say(0);
      const char *mark = strchr(g_lc.said, 'M');
      const uint32_t before = mark ? (uint32_t)strspn(mark, "M") : 0;   // so many marks stand in front of the bytes that come home
      uint32_t n = 0, at = 0, all = 0, late = 0;
      for (uint32_t k = first; k < mock_nwrote; k++) {
        const MockWrote *w = &mock_wrote[k % 64];
        if (w->id != g_lc.surface) continue;
        const uint32_t levels = w->levels ? w->levels : 3;
        if (n++ < before) at |= levels; else late |= levels;
        all |= levels;
      }
      if (T[i].at) CHECK(at == T[i].at && mark && strspn(mark + before, "BH"), "behind a store: %s: %s marks levels %x before the bytes come home, not %x", T[i].list, g_lc.said, at, T[i].at);
      if (T[i].behind) CHECK(late == T[i].behind, "behind a store: %s: %s marks levels %x behind the hand-over, not %x", T[i].list, g_lc.said, late, T[i].behind);
      CHECK(all == T[i].all, "behind a store: %s: %s marks levels %x in all, not %x", T[i].list, g_lc.said, all, T[i].all);
      const uint64_t ns = gfxNoted(GFX_N_STORE_MARKS) - stores, nw = gfxNoted(GFX_N_STORE_WIDER) - wider;
      if (!strcmp(T[i].list, "udb") || !strcmp(T[i].list, "O|udb") || !strcmp(T[i].list, "ucb"))
        CHECK(ns == (*T[i].list == 'O' || T[i].list[1] == 'd') && nw == (T[i].at == 3), "behind a store: %s: counted %llu marks, %llu of them wider", T[i].list, (unsigned long long)ns, (unsigned long long)nw);
      // A store behind the hand-over, and no barrier has said since that what was handed over leaves the state, or that it is written again.
      const char *const no[] = {"ubd", "udbd", "O|udtd", "O|udbtd", "O|udbtdd", "O|udtUd", "O|udbUd", "O|udtUdb", "O|udtUdud"};
      int want = 0;
      for (uint32_t k = 0; k < sizeof no / sizeof *no; k++) want |= !strcmp(T[i].list, no[k]);
      const uint64_t nb = gfxNoted(GFX_N_STORE_AFTER_OVER) - behind;
      CHECK(nb == (uint64_t)want, "behind a store: %s: counted %llu lists with a store behind the hand-over, not %d", T[i].list, (unsigned long long)nb, want);
      if (T[i].marks) CHECK(n == T[i].marks, "behind a store: %s: %s has %u marks, not %u", T[i].list, g_lc.said, n, T[i].marks);
      execDrain(e->exec);
    }
    if (cl) cl->v->Release(cl);
    if (a) a->v->Release(a);
  }
  atomic_store(&p->stores_image, was);
  s->v->Release(s);
  mem->v->Release(mem);
  g_lc.has_surface = 0;
}
// A write by address into the surface's memory, and which levels this list stores behind it: those win, all others keep what was written.
// Letters as above, w: the write. up: the surface has to take the written bytes, because the list may store behind them.
static void raw_write_beside_a_store(TestEnv *e, ID3D12CommandQueue *q, ID3D12Resource *buf, ID3D12RootSignature *rs, ID3D12PipelineState *pso) {
  ID3D12Device2 *dev = e->inner_dev;
  D3D12_RESOURCE_DESC sd = { .Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = 64, .Height = 64, .DepthOrArraySize = 1, .MipLevels = 2, .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc = {1, 0}, .Layout = 0, .Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS };
  D3D12_HEAP_PROPERTIES hp = { .Type = D3D12_HEAP_TYPE_DEFAULT };
  D3D12_RESOURCE_DESC md = { .Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = 131072, .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = {1, 0}, .Layout = 1 };
  ID3D12Resource *mem = NULL;
  CHECK(dev->v->CreateCommittedResource(dev, &hp, 0, &md, 0, NULL, &IID_ID3D12Resource, (void **)&mem) == S_OK, "written beside a store: memory");
  if (!mem) return;
  GfxPso *const p = (GfxPso *)pso;
  const uint8_t was = atomic_load(&p->stores_image);
  // !: as |, but the list stands behind one that is refused, so its barriers never run.
  // n: the surface goes, and a new one gets its id, by way `way` (mock_tex_way): nothing is known of it, whatever the old one's barriers said.
  static const struct { const char *list; uint32_t later; int up, way; } T[] = {
    // 1: the surface has one level. a: an aliasing barrier to the buffer over the surface, v: to one elsewhere, A: one that names nobody, f: one that
    // only says it was the surface's; e: another surface takes the memory with a barrier from layout UNDEFINED, s: this one does.
    {"O|udawd", 0, 1, 0}, {"udawd", 0, 1, 0}, {"udAwd", 0, 1, 0}, {"udfwd", 0, 1, 0}, {"udewd", 0, 1, 0}, {"1udawd", 0, 0, 0},   // the memory was somebody else's when it was written: the write wins
    {"O|udvwd", 1, 1, 0}, {"udvwd", 3, 1, 0}, {"1udvwd", 1, 1, 0},                                          // nobody has taken it
    {"O|udauwd", 1, 1, 0}, {"O|udawud", 1, 1, 0}, {"udaswd", 3, 1, 0}, {"1udaswd", 1, 1, 0}, {"udawdsd", 3, 1, 0},   // it is the surface's again: a store behind that wins
    {"uwdad", 3, 1, 0}, {"1uwdad", 1, 1, 0}, {"udaowd", 0, 1, 0},                                          // the store came before the barrier; it left the state after it
    {"1uwd", 1, 1, 0}, {"1udow", 0, 0, 0}, {"1udowd", 0, 0, 0},
    {"O!uwd", 3, 1, 0}, {"O|o!uwd", 3, 1, 0}, {"O|nuwd", 3, 1, 0}, {"O|nuwd", 3, 1, 1}, {"O|nuwd", 3, 1, 2},
    {"O|uwd", 1, 1, 0}, {"O|udwd", 1, 1, 0},                      // the store behind it wins; level 1 is known to be elsewhere and keeps the bytes
    {"uwd", 3, 1, 0}, {"U|uwd", 3, 1, 0}, {"U|uowd", 2, 1, 0},       // no barrier here names level 1, and the shader may store there
    {"O|uw", 0, 0, 0}, {"O|udw", 0, 0, 0}, {"O|uwc", 0, 0, 0}, {"O|udow", 0, 0, 0}, {"O|udwod", 0, 1, 0},   // nothing stores behind it. The last: the surface takes the bytes for nothing
    {"O|uUwod", 2, 1, 0}, {"U|uwdO", 3, 1, 0}, {"U|uwOd", 1, 1, 0}, {"U|udwO", 0, 0, 0}, {"U|udw", 0, 0, 0},                // level 1 leaves behind the store, or before it
    {"O|wud", 1, 1, 0}, {"U|wud", 3, 1, 0},
  };
  ID3D12Resource *other = NULL;   // way 1 joins its picture
  CHECK(gfxCreatePlacedResourceAtVa(dev, mem->v->GetGPUVirtualAddress(mem), &sd, 0, NULL, &IID_ID3D12Resource, (void **)&other) == S_OK && other, "written beside a store: another surface");
  GfxDevice *const gd = ((GfxResource *)mem)->o.dev;
  const int linear = gd->shared_linear;
  for (uint32_t i = 0; other && i < sizeof T / sizeof *T; i++) {
    sd.MipLevels = *T[i].list == '1' ? 1 : 2;
    ID3D12Resource *s = NULL;
    ID3D12CommandAllocator *a = NULL; ID3D12GraphicsCommandList6 *cl = NULL;
    int ok = gfxCreatePlacedResourceAtVa(dev, mem->v->GetGPUVirtualAddress(mem), &sd, 0, NULL, &IID_ID3D12Resource, (void **)&s) == S_OK && s &&
             dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void **)&a) == S_OK &&
             dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, a, NULL, &IID_ID3D12GraphicsCommandList6, (void **)&cl) == S_OK;
    if (ok) { mock_raw_tex = g_lc.surface = ((GfxResource *)s)->id; g_lc.has_surface = 1; cl->v->SetComputeRootSignature(cl, rs); cl->v->SetPipelineState(cl, pso); }
    for (const char *c = T[i].list; ok && *c; c++) {
      if (*c == '!') {
        ID3D12GraphicsCommandList6 *front = NULL;
        ok = cl->v->Close(cl) == S_OK && dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, a, NULL, &IID_ID3D12GraphicsCommandList6, (void **)&front) == S_OK;
        if (ok) front->v->CopyBufferRegion(front, mem, 65536, buf, 0, 256);
        ok = ok && front->v->Close(front) == S_OK;
        CHECK(ok, "written beside a store: %s: the list in front (%s)", T[i].list, e->last_fault);
        const unsigned faults = e->faults;
        void *lists[2] = { front, cl };
        mockFailSubmit(1);
        if (ok) q->v->ExecuteCommandLists(q, 2, lists);
        mockFailSubmit(0);
        CHECK(e->faults > faults, "written beside a store: %s: nothing was refused", T[i].list);
        e->faults = faults;
        execDrain(e->exec);
        if (front) front->v->Release(front);
      }
      if (*c == '|') {
        void *lists[1] = { cl };
        ok = cl->v->Close(cl) == S_OK;
        if (ok) q->v->ExecuteCommandLists(q, 1, lists);
        execDrain(e->exec);
      }
      if (*c == '|' || *c == '!') {
        ok = ok && a->v->Reset(a) == S_OK && cl->v->Reset(cl, a, NULL) == S_OK;
        if (ok) { cl->v->SetComputeRootSignature(cl, rs); cl->v->SetPipelineState(cl, pso); }
        continue;
      }
      const int into = *c == 'u' || *c == 'U';
      const D3D12_RESOURCE_BARRIER move = { .Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION, .Transition = {s, (UINT)(*c == 'U' || *c == 'O'), into ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                                                                         into ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE} };
      if (strchr("uUoO", *c)) cl->v->ResourceBarrier(cl, 1, &move);
      if (*c == 'd' || *c == 'c') { atomic_store(&p->stores_image, *c == 'd'); cl->v->Dispatch(cl, 1, 1, 1); }
      if (*c == 'w') cl->v->CopyBufferRegion(cl, mem, 0, buf, 0, 256);
      if (*c == 'e' || *c == 's') gfxListTakesMemory(cl, *c == 's' ? s : other);
      if (strchr("avAf", *c)) {
        const D3D12_RESOURCE_BARRIER alias = { .Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING, .Aliasing = {*c == 'f' ? s : NULL, *c == 'a' ? mem : *c == 'v' ? buf : NULL} };
        cl->v->ResourceBarrier(cl, 1, &alias);
      }
      if (*c == 'n') {
        s->v->Release(s); s = NULL;
        execDrain(e->exec);
        mock_tex_way = T[i].way; mock_join_h = ((GfxResource *)other)->tex; gd->shared_linear = 1;
        ok = gfxCreatePlacedResourceAtVa(dev, mem->v->GetGPUVirtualAddress(mem), &sd, 0, NULL, &IID_ID3D12Resource, (void **)&s) == S_OK && s;
        const int shared = ok && texIsSharedLinear(gd->tex, ((GfxResource *)s)->id);
        mock_tex_way = 0; gd->shared_linear = linear;
        CHECK(ok && ((GfxResource *)s)->id == g_lc.surface && (T[i].way != 1 || ((GfxResource *)s)->tex == mock_join_h) && shared == (T[i].way == 2), "written beside a store: way %d: the new surface must have the id of the old one (%s)", T[i].way, e->last_fault);
        ok = ok && ((GfxResource *)s)->id == g_lc.surface;
      }
    }
    ok = ok && cl->v->Close(cl) == S_OK;
    CHECK(ok, "written beside a store: %s: the list (%s)", T[i].list, e->last_fault);
    if (ok) {
      memset(g_lc.said, 0, sizeof g_lc.said);
      g_lc.seen = g_lc.ticket = mockLastTicket(); g_lc.next = 0;
      const uint32_t told = mock_raw_told;
      mock_raw_up_lo = mem->v->GetGPUVirtualAddress(mem); mock_raw_up_hi = mock_raw_up_lo + 65536; mock_raw_up_queued = lc_up;
      void *lists[1] = { cl };
      q->v->ExecuteCommandLists(q, 1, lists);
      mock_raw_up_lo = mock_raw_up_hi = 0; mock_raw_up_queued = NULL;
      CHECK(mock_raw_told == told + 1 && (mock_raw_later & sd.MipLevels * 2 - 1) == T[i].later, "written beside a store: %s, way %d: told %u times, levels %x are stored behind it, not %x", T[i].list, T[i].way, mock_raw_told - told, mock_raw_later & 3, T[i].later);
      CHECK(!strchr(g_lc.said, 'U') == !T[i].up, "written beside a store: %s: %s, and the surface %s the bytes", T[i].list, g_lc.said, T[i].up ? "must take" : "has no use for");
      execDrain(e->exec);
    }
    if (cl) cl->v->Release(cl);
    if (a) a->v->Release(a);
    if (s) s->v->Release(s);
    execDrain(e->exec);
  }
  atomic_store(&p->stores_image, was);
  mem->v->Release(mem);
  if (other) other->v->Release(other);
  g_lc.has_surface = 0; mock_raw_tex = 0;
}
static void test_list_cut_for_the_texture_owner(void) {
  static const XnTmOps ops = {
    .take = lc_take, .give = lc_give, .row = lc_row, .name = lc_name, .sync_words = lc_sync_words, .device = lc_device, .hold = lc_hold, .let_go = lc_ids, .sync = lc_sync,
    .wrote = lc_wrote, .copied_into = lc_copied_into, .surface = lc_surface, .surface_wrote = lc_surface_wrote, .made = lc_made,
#ifdef XN_TM_HOME
    .home = lc_home, .barrier = lc_barrier,
#endif
#ifdef XN_TM_CUT
    .copied_next = lc_copied_next, .copied = lc_copied, .over = lc_over,
#endif
  };
  (void)lc_home;
  TestEnv e;
  memset(&g_lc, 0, sizeof g_lc);
  g_xn_tm_ops = &ops;
  const int up = env_init(&e);
  g_xn_tm_ops = NULL;
  CHECK(up == 1, "list cut: env_init");
  if (!up) return;
  g_lc.exec = e.exec;
  mock_pieces = 1;
  ID3D12Device2 *dev = e.inner_dev;
  D3D12_COMMAND_QUEUE_DESC qd = { D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0 };
  D3D12_HEAP_PROPERTIES hp = { .Type = D3D12_HEAP_TYPE_UPLOAD };
  D3D12_RESOURCE_DESC bd = { .Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = 65536, .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = {1, 0}, .Layout = 1 };
  D3D12_RESOURCE_DESC rd = { .Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = 64, .Height = 64, .DepthOrArraySize = 1, .MipLevels = 1, .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc = {1, 0}, .Layout = 0 };
  ID3D12CommandQueue *q = NULL; ID3D12CommandAllocator *a = NULL; ID3D12GraphicsCommandList6 *cl = NULL;
  ID3D12Resource *buf = NULL, *t = NULL; ID3D12RootSignature *rs = NULL; ID3D12PipelineState *pso = NULL;
  int ok = dev->v->CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, (void **)&q) == S_OK &&
           dev->v->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void **)&a) == S_OK &&
           dev->v->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, a, NULL, &IID_ID3D12GraphicsCommandList6, (void **)&cl) == S_OK &&
           dev->v->CreateCommittedResource(dev, &hp, 0, &bd, 0xAC3, NULL, &IID_ID3D12Resource, (void **)&buf) == S_OK &&
           gfxCreatePlacedResourceAtVa(dev, 0x0000001080000000ull, &rd, 0, NULL, &IID_ID3D12Resource, (void **)&t) == S_OK;
  CHECK(ok && ((GfxResource *)t)->tm_id == 1, "list cut: the objects (%s)", e.last_fault);
  if (ok) {   // a view of a texture, which the path without XnTmOps answers with texRevive
    D3D12_DESCRIPTOR_HEAP_DESC hd = { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, 0, 0 };
    ID3D12DescriptorHeap *heap = NULL;
    CHECK(dev->v->CreateDescriptorHeap(dev, &hd, &IID_ID3D12DescriptorHeap, (void **)&heap) == S_OK, "view: heap");
    if (heap) {
      g_lc.homes = 0;
      D3D12_CPU_DESCRIPTOR_HANDLE at = {0};
      dev->v->CreateShaderResourceView(dev, t, NULL, *heap->v->GetCPUDescriptorHandleForHeapStart(heap, &at));
      CHECK(g_lc.homes == 1, "a new view asked %u times for the bytes a surface has newer, not once", g_lc.homes);
      heap->v->Release(heap);
    }
  }
  D3D12_ROOT_PARAMETER par = { .ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, .Constants = {0, 0, 4} };
  D3D12_ROOT_SIGNATURE_DESC rsd = { .NumParameters = 1, .pParameters = &par };
  void *blob = NULL; size_t blen = 0;
  ok = ok && gfxSerializeRootSignature(&rsd, &blob, &blen) == S_OK && dev->v->CreateRootSignature(dev, 0, blob, blen, &IID_ID3D12RootSignature, (void **)&rs) == S_OK;
  free(blob);
  MockShader cs; make_mock_shader(&cs, SHADER_STAGE_COMPUTE, 4, 8, 8, 1);
  D3D12_COMPUTE_PIPELINE_STATE_DESC cd = { rs, { &cs, sizeof cs }, 0, { NULL, 0 }, 0 };
  ok = ok && dev->v->CreateComputePipelineState(dev, &cd, &IID_ID3D12PipelineState, (void **)&pso) == S_OK;
  CHECK(ok, "list cut: root signature and pipeline (%s)", e.last_fault);
  if (ok) {
    const uint64_t va = buf->v->GetGPUVirtualAddress(buf);
    const uint32_t c0[4] = {1, 2, 3, 4}, c1[4] = {5, 6, 7, 8};
    D3D12_TEXTURE_COPY_LOCATION dst = { .pResource = t, .Type = 0, .SubresourceIndex = 0 }, from = { .pResource = buf, .Type = 1, .PlacedFootprint = {0, {DXGI_FORMAT_R8G8B8A8_UNORM, 64, 64, 1, 256}} };
    const D3D12_RESOURCE_BARRIER to_read = { .Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION, .Transition = {t, 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE} },
                                 to_write = { .Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION, .Transition = {t, 0, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST} },
                                 uav = { .Type = D3D12_RESOURCE_BARRIER_TYPE_UAV }, alias = { .Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING };
    cl->v->SetComputeRootSignature(cl, rs);
    cl->v->SetPipelineState(cl, pso);
    cl->v->SetComputeRoot32BitConstants(cl, 0, 4, c0, 0);
    cl->v->Dispatch(cl, 1, 1, 1);
    cl->v->CopyTextureRegion(cl, &dst, 0, 0, 0, &from, NULL);
    cl->v->SetComputeRoot32BitConstants(cl, 0, 4, c1, 0);
    CHECK(gfxListWriteLabel(cl, va + 32768, 8, 1) == S_OK, "list cut: label");
    cl->v->ResourceBarrier(cl, 1, &to_read);
    cl->v->Dispatch(cl, 2, 1, 1);
    cl->v->ResourceBarrier(cl, 1, &uav);
    cl->v->Dispatch(cl, 3, 1, 1);
    CHECK(gfxListWaitValue(cl, va + 32768, 8, 3, ~0ull, 1) == S_OK, "list cut: wait");
    cl->v->ResourceBarrier(cl, 1, &to_write);
    cl->v->CopyTextureRegion(cl, &dst, 0, 0, 0, &from, NULL);
    cl->v->ResourceBarrier(cl, 1, &alias);
    cl->v->CopyBufferRegion(cl, buf, 40960, buf, 0, 256);
    CHECK(cl->v->Close(cl) == S_OK, "list cut: close (%s)", e.last_fault);

    ExecOp whole[64], cut[64];
    uint32_t n[2] = {0}, bad[2] = {0}, waits_at[2] = {0}, waits[2] = {0};
    for (int k = 0; k < 2; k++) {
      const uint64_t first = mockLastTicket();
      const MockEvent *ev = NULL;
      const uint32_t ev0 = mockEvents(&ev);
      g_lc.cut = k; g_lc.told = 0; g_lc.next = g_lc.pieces = g_lc.wrong = 0; g_lc.ticket = first;
      void *lists[1] = { cl };
      q->v->ExecuteCommandLists(q, 1, lists);
      execDrain(e.exec);
      const uint64_t last = mockLastTicket();
      const ExecStream *ref = mockStream(first + 1);
      CHECK(last > first && ref, "list cut %d: nothing was submitted (%s)", k, e.last_fault);
      if (last <= first || !ref) break;
      n[k] = lc_ops(first, last, ref, k ? cut : whole, 64, &bad[k]);
      uint32_t before = 0;   // ops submitted before the wait
      for (uint32_t i = ev0, m = mockEvents(&ev); i < m; i++) {
        if (ev[i].kind == MOCK_SUBMIT) before += mockStream(ev[i].ticket)->nops;
        if (ev[i].kind == MOCK_LABEL_WAIT) waits[k]++, waits_at[k] = before;
      }
      CHECK(!bad[k], "list cut %d: %u pieces do not carry the list's tables", k, bad[k]);
      CHECK(!g_lc.wrong && g_lc.pieces == last - first, "list cut %d: copied_into does not follow its piece (%u wrong, %u calls, %u pieces)", k, g_lc.wrong, g_lc.pieces, (uint32_t)(last - first));
      CHECK(g_lc.told == 1, "list cut %d: the copies of the list were reported %u times, not once behind all its pieces", k, g_lc.told);
      CHECK(k ? g_lc.pieces == n[k] : g_lc.pieces == 2, "list cut %d: %u pieces for %u ops", k, g_lc.pieces, n[k]);
    }
    uint32_t nbar = 0;
    for (uint32_t i = 0; i < n[0]; i++) nbar += whole[i].op == EXEC_OP_BARRIER;
    CHECK(nbar == 4, "list cut: the list has %u barriers, not 4", nbar);
    CHECK(n[0] && n[0] == n[1] && !memcmp(whole, cut, n[0] * sizeof *whole), "list cut: the ops of the cut list differ (%u, %u)", n[0], n[1]);
    CHECK(waits[0] == 1 && waits[1] == 1 && waits_at[0] == waits_at[1], "list cut: the wait moved (after %u, %u ops)", waits_at[0], waits_at[1]);
  }
  if (ok) list_cut_over_a_drawn_surface(&e, q, t, buf);
  if (ok) list_cut_between_two_levels(&e, q, t, buf);
  if (ok) list_cut_behind_a_store(&e, q, t, buf, rs, pso);
  if (ok) raw_write_beside_a_store(&e, q, buf, rs, pso);
  if (pso) pso->v->Release(pso);
  if (rs) rs->v->Release(rs);
  if (cl) cl->v->Release(cl);
  if (a) a->v->Release(a);
  if (q) q->v->Release(q);
  if (t) t->v->Release(t);
  if (buf) buf->v->Release(buf);
  mock_pieces = 0;
  CHECK(e.faults == 0, "list cut: unexpected faults: %u (%s)", e.faults, e.last_fault);
  env_destroy(&e);
}

int main(int argc, char **argv) {
  int neg_only = 0;
  int stress_only = 0;
  setenv("XNATIVE_MEMGATE", "1", 1);   // gfxNote counts
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--neg") == 0) neg_only = 1;
    else if (strcmp(argv[i], "--stress") == 0) stress_only = 1;
  }

  if (stress_only) {
    // The pacer and the limit on async maps under many threads (without gfx_mock_backend's fixed arena, for the sanitizers)
    run_f12b_stress_suite(200ull, 40u, 15);
    test_t2_async_map_backpressure(0);
    test_t2_async_map_backpressure(1);
    printf("[--stress] %u checks, %u failures\n", g_checks, g_fails);
    return g_fails ? 1 : 0;
  }

  if (neg_only) {
    run_negative_tests();
    test_f13_copy_page_mappings_batch_flags(1);
    test_f12a_pacing_measurement(1);
    test_t2_console_state_and_split_barriers(1);
    test_t5_pix_markers_and_cpu_clocks_and_outputs(1);
    test_t2_thumbs_and_flash_ring(1);
    test_f12b_frame_pacer(1);
    test_t2_exec_lag_and_commit_gap(1);
    test_t3_cap_msaa_publish_gate(1);
    test_t2_async_map_backpressure(1);
    test_d2_step10_copy_descriptors_memcpy(1);
    test_strict_prewarm(1);
    test_r65_mesh_route(1);
    test_placed_srv_revive_mip_mask(1);
    printf("[--neg] %u checks, %u failures\n", g_checks, g_fails);
  } else {
    TestEnv e;
    CHECK(env_init(&e) == 1, "env_init failed");
    if (e.xs_dev) {
      test_device_switch_and_methods(&e);
      test_console_vtable_dispatch(&e);
      test_allocation_and_heap_properties(&e);
      env_destroy(&e);
    }
    CHECK(gfxEarlyWriter(0x1200u) && gfxEarlyWriter(0x1400u) && !gfxEarlyWriter(0x1000u) && !gfxEarlyWriter(0x0600u) && !gfxEarlyWriter(0u), "a pixel shader that writes memory behind an early depth test");
    test_list_cut_for_the_texture_owner();
    test_fssm_adapter_on_vqis();
    test_wave3_scarlett_mesh_and_resilience();
    test_enhanced_texture_uav_layouts();
    test_tbdr_barrier_coalesce_and_batch_submit();
    test_readers_change_records();
    test_explicit_alias_flag();
    test_barrier_cls();
    test_f13_copy_page_mappings_batch_flags(0);
    test_f12a_pacing_measurement(0);
    test_t2_console_state_and_split_barriers(0);
    test_t5_pix_markers_and_cpu_clocks_and_outputs(0);
    test_frame_skips();
    test_t2_thumbs_and_flash_ring(0);
    test_f12b_frame_pacer(0);
    test_d11_c7_pacer_fail_and_backstop_reclaim();
    test_t2_exec_lag_and_commit_gap(0);
    test_t3_cap_msaa_publish_gate(0);
    test_t2_async_map_backpressure(0);
    test_buffer_descriptor_ranges();
    test_d2_step10_copy_descriptors_memcpy(0);
    test_r78_pacer_decouple_handoff();
    test_strict_prewarm(0);
    test_strict_limit_counts_waiting();
    test_r65_mesh_route(0);
    test_copy_texture_region_syncs_deferred_ro();
    test_fix1b_writable_uses_sync_tagged();
    test_writes_name_their_level();
    test_placed_srv_revive_mip_mask(0);
    test_mixed_bar_ranges_omit_priv_tex();
    printf("[positive] %u checks, %u failures\n", g_checks, g_fails);
  }
  return g_fails ? 1 : 0;
}
