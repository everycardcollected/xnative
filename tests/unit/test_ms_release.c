// A texture with more than one sample is in no store (gfx_resource.c, makeTwin), so the resource itself gives its Metal
// textures back when it ends. One with a single sample goes back through its store, and only once.
// Read-only volumes and flat images that only shaders write are made with PixelFormatView, other plain textures without it.
// CPU only, on the mock backend. `make ms_release`.
#include <stdio.h>

#include "gfx.h"
#include "gfx_internal.h"
#include "gfx_mock.h"

#define C(o, m, ...) (o)->v->m((o), ##__VA_ARGS__)
#define CHECK(c, ...) do { if (!(c)) { fails++; fprintf(stderr, "FAIL line %d: ", __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static int fails;
static void on_fault(void *ctx, const char *name, const char *detail) { (void)ctx; CHECK(0, "gfx fault %s: %s", name, detail); }
static GfxResource *makeDim(ID3D12Device2 *dev, uint32_t dim, uint32_t samples, uint32_t format, uint32_t flags) {
  const D3D12_HEAP_PROPERTIES hp = {.Type = D3D12_HEAP_TYPE_DEFAULT};
  const D3D12_RESOURCE_DESC d = {.Dimension = dim, .Width = 256, .Height = 256, .DepthOrArraySize = dim == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 8 : 1, .MipLevels = 1,
                                 .Format = format, .SampleDesc = {samples, 0}, .Flags = flags};
  ID3D12Resource *r = NULL;
  const HRESULT hr = C(dev, CreateCommittedResource, &hp, 0, &d, 0, NULL, &IID_ID3D12Resource, (void **)&r);
  CHECK(hr == S_OK && r, "no texture with %u samples: %x", samples, (unsigned)hr);
  return (GfxResource *)r;
}
static GfxResource *make(ID3D12Device2 *dev, uint32_t samples, uint32_t format, uint32_t flags) {
  return makeDim(dev, D3D12_RESOURCE_DIMENSION_TEXTURE2D, samples, format, flags);
}

int main(void) {
  mockReset();
  MemErr me = MEM_OK;
  ExecErr ee = EXEC_OK;
  Mem *mem = memCreate(NULL, &me);
  Tex *tex = texCreate(mem);
  const ExecConfig ec = {.queues = 4, .view_rows = 64, .sampler_rows = 32, .clock_hz = 100000000ull};
  Exec *exec = execCreate(NULL, mem, &ec, &ee);
  const GfxConfig gc = {.fault = on_fault, .queues = 4, .view_rows = 64, .sampler_rows = 32, .timestamp_hz = 100000000ull};
  ID3D12Device2 *dev = NULL;
  if (gfxCreateDevice(mem, tex, exec, &gc, &IID_ID3D12Device2, (void **)&dev) != S_OK) { fprintf(stderr, "no device\n"); return 2; }

  static const struct { uint32_t samples, format, flags; } T[] = {
    {4, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET}, {2, 40 /* D32_FLOAT */, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL},
    {1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET}, {1, 40, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL}};
  for (uint32_t i = 0; i < sizeof T / sizeof *T; i++) for (int parts = 0; parts < 3; parts++) {
    execDrain(exec);
    const uint32_t before = mockLiveHandles();
    GfxResource *r = make(dev, T[i].samples, T[i].format, T[i].flags);
    if (!r) continue;
    const int many = T[i].samples > 1;
    CHECK(r->tex && (r->has_id == 0) == many, "%u samples: in a store %d", T[i].samples, r->has_id);
    uint32_t want = before + 1u;
    if (parts > 0) {
      gfxLock(r->o.dev);
      ExecHandle view = gfxViewOfLocked(r, 0, r->tf.metal, 0, 1, 0, 1);
      gfxUnlock(r->o.dev);
      CHECK(view, "no view");
      want++;
    }
    if (parts > 1 && many) {   // the mock's depth formats have no second plane: one by hand
      const ExecTextureDesc sd = {253, 2, 256, 256, 1, 1, 1, T[i].samples, 5};
      CHECK(!r->stencil && (r->stencil = execTexture(exec, &sd)), "no second plane");
      want++;
    }
    CHECK(mockLiveHandles() == want, "%u handles, not %u", mockLiveHandles(), want);
    C((ID3D12Resource *)r, Release);
    execDrain(exec);
    CHECK(mockLiveHandles() == before, "%u samples, format %u, case %d: %u Metal textures are left behind", T[i].samples, T[i].format, parts, mockLiveHandles() - before);
  }
  enum { FLAT = D3D12_RESOURCE_DIMENSION_TEXTURE2D, VOLUME = D3D12_RESOURCE_DIMENSION_TEXTURE3D, RT = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, UAV = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS };
  static const struct { uint32_t dim, flags, views; } V[] = {{VOLUME, 0, 16}, {VOLUME, UAV, 0}, {FLAT, UAV, 16}, {FLAT, RT | UAV, 0}, {FLAT, RT, 0}, {FLAT, 0, 0}};
  for (uint32_t i = 0; i < sizeof V / sizeof *V; i++) {
    GfxResource *r = makeDim(dev, V[i].dim, 1, DXGI_FORMAT_R8G8B8A8_UNORM, V[i].flags);
    if (!r) continue;
    CHECK((execTextureUsage(r->tex) & 16u) == V[i].views, "dimension %u, flags %x: usage %x", V[i].dim, V[i].flags, execTextureUsage(r->tex));
    C((ID3D12Resource *)r, Release);
    execDrain(exec);
  }
  CHECK(!mockErrors(), "%s", mockErrorText());   // given back twice, for example
  C(dev, Release);
  execDestroy(exec); texDestroy(tex); memDestroy(mem);
  printf(fails ? "ms_release: %d FAILED\n" : "ms_release: ok\n", fails);
  return fails != 0;
}
