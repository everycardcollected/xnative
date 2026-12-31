// Rows of a slot's own that nobody names are taken back (gfxOwnRowReclaim), and never one that a descriptor still names,
// wherever it stands: each slot of a shader-visible heap, of one only the CPU sees and of small ones holds the only name of one row.
// CPU only: the real look through the heaps and the real row table on the mock backend. exit 1 = wrong.
// The look reads a heap's page in place, or a copy of it when the page cannot be pinned: everything here runs both ways.
#define memPagePinRead mock_pin_read
#include "gfx_mock_backend.c"
#undef memPagePinRead
#include <sys/wait.h>
#include <unistd.h>
#include "gfx_internal.h"
#define C(o, m, ...) (o)->v->m((o), ##__VA_ARGS__)
enum { ROWS = 32768, HEAPS = 5, MOST = 2500 };       // 2500 slots: more than a page of 64 KiB
static const struct { uint32_t n; int visible; } H_[HEAPS] = {{MOST, 1}, {1000, 0}, {1, 1}, {3, 0}, {513, 1}};
static ID3D12Device2 *dev;
static ID3D12DescriptorHeap *heap[HEAPS];
static uint64_t at[HEAPS];
static uint32_t named[HEAPS][MOST][2], frame = 1;     // row and generation; 0: the slot has been overwritten
static int fails;
static int in_place; static uint32_t pins;
const void *memPagePinRead(Mem *m, uint32_t p, uint32_t off, uint32_t bytes) { (void)m; (void)off; (void)bytes; pins += in_place; return in_place ? (const void *)(uintptr_t)(arena + (uint64_t)p * MEM_PAGE) : NULL; }
#define CHECK(x, ...) do { if (!(x)) { if (fails++ < 10) { fprintf(stderr, "FAIL: "); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } } while (0)
static void on_fault(void *ctx, const char *name, const char *detail) { (void)ctx; CHECK(0, "gfx fault %s: %s", name, detail); }
static uint32_t *slot(uint32_t h, uint32_t i) { return (uint32_t *)(uintptr_t)(at[h] + 32ull * i); }
static int alive(uint32_t h, uint32_t i) { return xn_ra_row_is_live(gfxDeviceRa(dev), named[h][i][0], named[h][i][1], NULL) != 0; }
// The app's step (rt_view_rows_step), 30 frames on: a look through all heaps, then the reclaiming. How many went.
static uint32_t step(uint32_t keep) {
  XnRa *ra = gfxDeviceRa(dev);
  int exact = 0;
  frame += 30;
  xn_ra_desc_census_begin(ra);
  (void)gfxDeviceTouchLiveDescRows(dev, NULL, &exact);
  xn_ra_desc_census_end(ra);
  CHECK(exact, "the look was not complete");
  (void)xn_ra_note_exact_census(ra, frame);
  return gfxOwnRowReclaim(dev, frame, keep);
}
static int all(void) {
  MemErr me = MEM_OK; ExecErr ee = EXEC_OK;
  Mem *mem = memCreate(NULL, &me); Tex *store = texCreate(mem);
  const ExecConfig ec = {.queues = 4, .view_rows = ROWS, .sampler_rows = 32, .clock_hz = 100000000ull};
  Exec *ex = execCreate(NULL, mem, &ec, &ee);
  const GfxConfig gc = {.fault = on_fault, .queues = 4, .view_rows = ROWS, .sampler_rows = 32, .timestamp_hz = 100000000ull, .lazy_pso = 1};
  if (gfxCreateDevice(mem, store, ex, &gc, &IID_ID3D12Device2, (void **)&dev) != S_OK) return 2;
  gfxOwnRows(dev, 1);
  for (uint32_t h = 0; h < HEAPS; h++) {
    const D3D12_DESCRIPTOR_HEAP_DESC d = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, H_[h].n, H_[h].visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : 0, 0};
    if (C(dev, CreateDescriptorHeap, &d, &IID_ID3D12DescriptorHeap, (void **)&heap[h]) != S_OK) return 2;
    D3D12_CPU_DESCRIPTOR_HANDLE start;
    at[h] = C(heap[h], GetCPUDescriptorHandleForHeapStart, &start)->ptr;
  }
  const D3D12_HEAP_PROPERTIES hp = {.Type = D3D12_HEAP_TYPE_DEFAULT};
  const D3D12_RESOURCE_DESC rd = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = 64, .Height = 64, .DepthOrArraySize = 1, .MipLevels = 1,
                                  .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc = {1, 0}, .Layout = 0x100 | 27};
  ID3D12Resource *res = NULL;
  if (C(dev, CreateCommittedResource, &hp, 0, &rd, 0, NULL, &IID_ID3D12Resource, (void **)&res) != S_OK) return 2;
  C(dev, CreateShaderResourceView, res, NULL, (D3D12_CPU_DESCRIPTOR_HANDLE){at[0]});
  uint32_t shared[8], rows = 0;
  memcpy(shared, slot(0, 0), sizeof shared);
  const ExecHandle tex = ((const GfxResource *)res)->tex;
  for (uint32_t h = 0; h < HEAPS; h++) for (uint32_t i = 0; i < H_[h].n; i++) {
    XnRaEffect fx[4]; XnRaOut out = {0};
    const int32_t rc = xn_ra_sibling_row(gfxDeviceRa(dev), shared[4], shared[5], 1, fx, 4, &out);
    if (rc != XN_RA_OK || !execViewRow(ex, out.row_id, out.row_gen, tex, 0, shared[1], shared[3])) { fprintf(stderr, "no row, %d\n", rc); return 2; }
    uint32_t w[8];
    memcpy(w, shared, sizeof w);
    w[4] = named[h][i][0] = out.row_id; w[5] = named[h][i][1] = out.row_gen; w[6] = ~out.row_id;
    memcpy(slot(h, i), w, sizeof w);
    xn_ra_out_free(&out);
    rows++;
  }
  for (int k = 0; k < 8; k++) { const uint32_t n = step(0); CHECK(!n, "look %d: %u rows taken that a slot names", k, n); }
  // A third of the slots at a time is overwritten: exactly their rows go, from the third look on, 256 at a time at most. The first time only 10 at first: then as many are left as are to be kept.
  for (uint32_t third = 0; third < 3; third++) {
    uint32_t want = 0, got = 0;
    for (uint32_t h = 0; h < HEAPS; h++) for (uint32_t i = third; i < H_[h].n; i += 3) { memset(slot(h, i), 0, 32); want++; }
    for (int k = 0; k < 12; k++) { const uint32_t n = step(!third && k < 5 ? rows - 10 : 0); CHECK(n <= 256, "%u rows at once", n); CHECK(k >= 2 || !n, "third %u: %u rows gone after %d looks", third, n, k + 1); got += n; CHECK(third || k != 4 || got == 10, "%u rows taken, not 10", got); }
    CHECK(got == want, "third %u: %u rows taken, %u are named by nobody", third, got, want);
    for (uint32_t h = 0; h < HEAPS; h++) for (uint32_t i = 0; i < H_[h].n; i++)
      CHECK(alive(h, i) == (i % 3 > third), "third %u: heap %u slot %u: its row is %s", third, h, i, alive(h, i) ? "kept" : "gone");
  }
  CHECK(!xn_ra_own_row_count(gfxDeviceRa(dev)), "%u own rows left", xn_ra_own_row_count(gfxDeviceRa(dev)));
  CHECK(xn_ra_row_is_live(gfxDeviceRa(dev), shared[4], shared[5], NULL) != 0, "the shared row is gone");
  CHECK(!mockErrors(), "the backend says: %s", mockErrorText());
  CHECK((pins != 0) == in_place, "%u pages read in place", pins);
  printf("own_row_heaps, pages %s: %u rows, each named by one slot of %d heaps: %s\n", in_place ? "read in place" : "copied", rows, HEAPS, fails ? "WRONG" : "right");
  return fails != 0;
}
int main(void) {
  int bad = 0, st = 0;
  for (in_place = 0; in_place < 2; in_place++) {
    fflush(stdout);
    const pid_t p = fork();
    if (!p) { const int r = all(); fflush(stdout); _exit(r); }
    if (p < 0 || waitpid(p, &st, 0) != p) return 2;
    if (!WIFEXITED(st) || WEXITSTATUS(st) > 1) return 2;
    bad |= WEXITSTATUS(st);
  }
  return bad;
}
