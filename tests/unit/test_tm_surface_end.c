// What gfx tells the texture memory owner (XnTmOps.surface) about the old engine's textures. A texture
// that ends takes its address with it: its id is used again, and a report for the id must never mark the dead one's bytes.
// CPU only, on the mock backend. `make tm_surface_end`.
#include <stdio.h>
#include <string.h>

#include "gfx.h"
#include "gfx_internal.h"
#include "gfx_mock.h"
#include "xn_tm_game.h"

#define C(o, m, ...) (o)->v->m((o), ##__VA_ARGS__)
#define CHECK(c, ...) do { if (!(c)) { fails++; fprintf(stderr, "FAIL line %d: ", __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static int fails;
static struct { uint64_t va, bytes; } surf[64];   // the owner's table
static void t_surface(XnTmGame *g, TexId id, uint64_t va, uint64_t bytes) { (void)g; if (id < 64) { surf[id].va = va; surf[id].bytes = bytes; } }
static int t_take(XnTmGame *g, const TexDesc *d, uint64_t va, const ExecTextureDesc *t, uint32_t m, uint32_t *id, ExecHandle *x, ExecHandle *s) {
  (void)g; (void)d; (void)va; (void)t; (void)m; (void)id; (void)x; (void)s;
  return 0;   // not one for the owner
}
static void t_give(XnTmGame *g, uint32_t id) { (void)g; (void)id; }
static void t_row(XnTmGame *g, uint32_t row, uint32_t gen, uint32_t id) { (void)g; (void)row; (void)gen; (void)id; }
static int t_name(XnTmGame *g, const uint32_t *w, uint32_t n) { (void)g; (void)w; (void)n; return 0; }
static void t_words(XnTmGame *g, const uint32_t *w, uint32_t n) { (void)g; (void)w; (void)n; }
static void t_device(XnTmGame *g, struct GfxDevice *d) { (void)g; (void)d; }
static void t_ids(XnTmGame *g, const uint32_t *ids, uint32_t n) { (void)g; (void)ids; (void)n; }
static void t_sync(XnTmGame *g) { (void)g; }
static void t_wrote(XnTmGame *g, uint32_t q, uint64_t va, uint64_t n, uint32_t by, uint64_t at) { (void)g; (void)q; (void)va; (void)n; (void)by; (void)at; }
static void t_into(XnTmGame *g, uint32_t q, const uint32_t *ids, uint32_t n, const ExecStream *s, uint32_t from, uint32_t to) { (void)g; (void)q; (void)ids; (void)n; (void)s; (void)from; (void)to; }
static void t_surface_wrote(XnTmGame *g, uint32_t q, TexId id, uint64_t at) { (void)g; (void)q; (void)id; (void)at; }
static void t_made(XnTmGame *g, const TexDesc *d, uint64_t va) { (void)g; (void)d; (void)va; }
static const XnTmOps ops = {.take = t_take, .give = t_give, .row = t_row, .name = t_name, .sync_words = t_words, .device = t_device, .hold = t_ids,
                            .let_go = t_ids, .sync = t_sync, .wrote = t_wrote, .copied_begin = t_sync, .copied_into = t_into, .surface = t_surface, .surface_wrote = t_surface_wrote, .made = t_made};

static void on_fault(void *ctx, const char *name, const char *detail) { (void)ctx; CHECK(0, "gfx fault %s: %s", name, detail); }
static GfxResource *make(ID3D12Device2 *dev, uint32_t side, uint32_t flags) {
  const D3D12_HEAP_PROPERTIES hp = {.Type = D3D12_HEAP_TYPE_DEFAULT};
  const D3D12_RESOURCE_DESC d = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = side, .Height = side, .DepthOrArraySize = 1, .MipLevels = 1,
                                 .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc = {1, 0}, .Flags = flags};
  ID3D12Resource *r = NULL;
  const HRESULT hr = C(dev, CreateCommittedResource, &hp, 0, &d, 0, NULL, &IID_ID3D12Resource, (void **)&r);
  CHECK(hr == S_OK && r, "no texture: %x", (unsigned)hr);
  return (GfxResource *)r;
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
  g_xn_tm_ops = &ops;
  ID3D12Device2 *dev = NULL;
  if (gfxCreateDevice(mem, tex, exec, &gc, &IID_ID3D12Device2, (void **)&dev) != S_OK) { fprintf(stderr, "no device\n"); return 2; }

  GfxResource *a = make(dev, 256, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
  if (!a || !a->has_id || a->id >= 64) { fprintf(stderr, "no surface\n"); return 2; }
  const TexId id = a->id;
  CHECK(surf[id].va == a->va && surf[id].bytes == a->bytes, "a surface is not announced");
  C((ID3D12Resource *)a, Release);
  execDrain(exec);
  CHECK(!surf[id].bytes, "the surface has ended, and a late report still marks its %llu bytes", (unsigned long long)surf[id].bytes);

  // Something else at the front, so that the next texture lies elsewhere; it gets the id back all the same.
  GfxResource *b = make(dev, 64, 0);
  if (b) {
    CHECK(b->has_id && b->id == id, "the id is not used again: the test proves nothing");
    // Read-only textures need not be announced, but the id must not name the bytes of the dead one.
    CHECK(!surf[id].bytes || (surf[id].va == b->va && surf[id].bytes == b->bytes), "a write into the read-only texture %u is reported at %llx+%llx, but it lies at %llx+%llx", id,
          (unsigned long long)surf[id].va, (unsigned long long)surf[id].bytes, (unsigned long long)b->va, (unsigned long long)b->bytes);
    C((ID3D12Resource *)b, Release);
  }
  execDrain(exec);
  C(dev, Release);
  execDestroy(exec); texDestroy(tex); memDestroy(mem);
  printf(fails ? "tm_surface_end: %d FAILED\n" : "tm_surface_end: ok\n", fails);
  return fails != 0;
}
