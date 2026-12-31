// Part of test_conservative_gpu.m: what the widening of the distant car lights costs. "time <lights> <flag 0 or 1> <share behind the camera, %>" draws many of
// them as the game does (a strip of four corners for each light) into a picture of 1920 x 1080 and prints the GPU time of a draw, and what was drawn.
// car_light_time.py runs it in turns with several texts of the vertex shader. One text for each run: the program makes its shader once.
#include "xn_prof.h"
enum { CT_W = 1920, CT_H = 1080, CT_ROADS = 1024 };
static uint32_t ct_random(void) { static uint32_t s = 12345; s ^= s << 13; s ^= s >> 17; s ^= s << 5; return s; }
static float ct_unit(void) { return (float)(ct_random() >> 8) / 16777216.0f; }
static ID3D12Resource *ct_texture(Env *e, uint32_t format, uint32_t flags, uint32_t state) {
  D3D12_HEAP_PROPERTIES hp = {.Type = D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC d = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = CT_W, .Height = CT_H, .DepthOrArraySize = 1, .MipLevels = 1, .Format = format, .SampleDesc = {1, 0}, .Flags = flags};
  ID3D12Resource *r = NULL;
  OK(C(e->dev, CreateCommittedResource, &hp, 0, &d, state, NULL, &IID_ID3D12Resource, (void **)&r));
  return r;
}
static int ct_less(const void *a, const void *b) { const double x = *(const double *)a, y = *(const double *)b; return (x > y) - (x < y); }
static int car_time(Env *e, uint32_t lights, int flag, int behind) {
  if (lights < 1 || lights > 65536) die("1 to 65536 lights");
  ID3D12Resource *roads = buffer_(e, 2, 65536, 0), *ids = buffer_(e, 2, 262144, 0), *back = buffer_(e, 3, CT_W * CT_H * 8, 0);
  ID3D12Resource *rt = ct_texture(e, 10, 1, D3D12_RESOURCE_STATE_RENDER_TARGET), *ds = ct_texture(e, 20, 2, D3D12_RESOURCE_STATE_DEPTH_WRITE);
  C(e->dev, CreateRenderTargetView, rt, NULL, cpu_at(e, e->rtvs, 1));
  C(e->dev, CreateDepthStencilView, ds, NULL, cpu_at(e, e->dsvs, 1));
  struct { float a[3], b[3]; uint32_t lanes, width; } road[CT_ROADS];
  for (int i = 0; i < CT_ROADS; i++) {
    const float z = 100 + 1400 * ct_unit(), x = z * (1.1f * ct_unit() - .55f), y = z * (.6f * ct_unit() - .3f), to = (int)(ct_random() % 100) < behind ? -1 : 1;
    road[i].a[0] = x - 30; road[i].a[1] = y; road[i].a[2] = to * z; road[i].b[0] = x + 30; road[i].b[1] = y; road[i].b[2] = to * (z + 40);
    road[i].lanes = road[i].width = 0x00013c00;
  }
  uint32_t *id = malloc(4ull * lights);
  for (uint32_t i = 0; i < lights; i++) id[i] = i % CT_ROADS | 1u << 16 | (ct_random() & 255u) << 24;
  put(e, roads, 0, road, sizeof road); put(e, ids, 0, id, 4ull * lights); free(id);
  srv(e, CAR_TABLE, roads, 0, CT_ROADS, 32); srv(e, CAR_TABLE + 2, ids, 0, lights, 4);
  float k[128] = {0};
  for (int i = 0; i < 9; i++) k[i] = 1;
  k[0x34 / 4] = 1; k[0x38 / 4] = 1; k[0x48 / 4] = .8f; k[0x4c / 4] = .5f;   // 0.4 to 6 pixels wide
  float *m = k + 64;
  m[0] = m[5] = m[10] = m[15] = 1;
  m[16] = 1.5f * CT_H / CT_W; m[21] = 1.5f; m[27] = 1; m[30] = .1f;
  put(e, e->car_cb, 0, k, sizeof k);
  const uint32_t draws = lights > 100000 ? 1 : 100000 / lights;
  enum { ROUNDS = 25, WARM = 6 };
  double ms[ROUNDS];
  for (int n = 0; n < WARM + ROUNDS; n++) {
    begin(e); aim(e);
    D3D12_VIEWPORT vp = {0, 0, CT_W, CT_H, 0, 1}; D3D12_RECT sc = {0, 0, CT_W, CT_H};
    C(e->cl, RSSetViewports, 1, &vp); C(e->cl, RSSetScissorRects, 1, &sc);
    D3D12_CPU_DESCRIPTOR_HANDLE c = cpu_at(e, e->rtvs, 1), z = cpu_at(e, e->dsvs, 1);
    const float black[4] = {0};
    C(e->cl, OMSetRenderTargets, 1, &c, 0, &z);
    C(e->cl, ClearRenderTargetView, c, black, 0, NULL);
    C(e->cl, ClearDepthStencilView, z, 1, 0, 0, 0, NULL);
    D3D12_GPU_DESCRIPTOR_HANDLE g;
    C(e->views, GetGPUDescriptorHandleForHeapStart, &g);
    g.ptr += CAR_TABLE * (uint64_t)C(e->dev, GetDescriptorHandleIncrementSize, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    C(e->cl, SetGraphicsRootDescriptorTable, 1, g);
    C(e->cl, SetPipelineState, e->car[flag]);
    C(e->cl, IASetPrimitiveTopology, 5);
    const int last = n == WARM + ROUNDS - 1;   // the last one draws once and is read back; it is not timed
    for (uint32_t i = 0; i < (last ? 1 : draws); i++) C(e->cl, DrawInstanced, 4, lights, 0, 0);
    if (last) {
      barrier(e, rt, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
      D3D12_TEXTURE_COPY_LOCATION from = {.pResource = rt}, to = {.pResource = back, .Type = 1};
      to.PlacedFootprint.Footprint = (D3D12_SUBRESOURCE_FOOTPRINT){10, CT_W, CT_H, 1, CT_W * 8};
      C(e->cl, CopyTextureRegion, &to, 0, 0, 0, &from, NULL);
    }
    XnFrameProf p;
    execDrain(g_exec); xnProfSnapshotFrame(&p);
    go(e); execDrain(g_exec); xnProfSnapshotFrame(&p);
    if (n >= WARM && !last) ms[n - WARM] = (double)p.gpu_exec_ns / 1e6;
  }
  uint8_t *pic = malloc(CT_W * CT_H * 8); uint64_t bad = 0, hash = 0xcbf29ce484222325ull; double sum = 0; uint32_t lit = 0;
  if (!memHostRead(e->mem, C(back, GetGPUVirtualAddress), pic, CT_W * CT_H * 8, &bad)) die("read the picture");
  for (size_t i = 0; i < CT_W * CT_H; i++) {
    uint16_t v[4]; memcpy(v, pic + 8 * i, 8); lit += v[0] != 0; sum += (double)half_(v[0]);
    for (int j = 0; j < 4; j++) hash = (hash ^ v[j]) * 0x100000001b3ull;
  }
  const char *save = getenv("GPUC_LOOK");
  if (save) { char path[600]; snprintf(path, sizeof path, "%s/picture_%u_%d_%d.raw", save, lights, flag, behind); FILE *f = fopen(path, "wb"); if (f) { fwrite(pic, 8, CT_W * CT_H, f); fclose(f); } }
  free(pic);
  qsort(ms, ROUNDS - 1, sizeof *ms, ct_less);
  const double one = 1000.0 / draws;
  printf("[CAR_TIME] lights %u flag %d behind %d: us a draw, median %.2f lowest %.2f tenth %.2f ninetieth %.2f; %u pixels lit, sum %.4f, picture %016llx, %d faults\n", lights, flag, behind,
         ms[(ROUNDS - 1) / 2] * one, ms[0] * one, ms[2] * one, ms[ROUNDS - 4] * one, lit, sum, (unsigned long long)hash, g_faults);
  return g_faults != 0;
}

// "rule": lights at known places all over a picture of 1920 x 1080, every pixel against the rule worked out here in doubles: a triangle hits each pixel whose square it
// touches. Shares nothing with the shader. How far a wrong pixel is from the border: the smallest overlap or gap of a triangle and the square that explains it.
static double cr_overlap(const double t[3][2], int x, int y) {   // above 0 they overlap by that many pixels, below they are apart (separating axes)
  double best = 1e30;
  for (int k = 0; k < 5; k++) {
    double nx = k == 0, ny = k == 1;
    if (k > 1) { const int a = k - 2, b = (a + 1) % 3; nx = t[b][1] - t[a][1]; ny = t[a][0] - t[b][0]; const double l = hypot(nx, ny); nx /= l; ny /= l; }
    double lo = 1e30, hi = -1e30;
    for (int i = 0; i < 3; i++) { const double q = t[i][0] * nx + t[i][1] * ny; lo = fmin(lo, q); hi = fmax(hi, q); }
    const double c = (x + .5) * nx + (y + .5) * ny, r = .5 * (fabs(nx) + fabs(ny));
    best = fmin(best, fmin(hi - (c - r), (c + r) - lo));
  }
  return best;
}
enum { CR_NEAR = 6 };
typedef struct { uint16_t must, n; float near_in[CR_NEAR], near_out[CR_NEAR]; } CrPixel;   // the triangles closest to their border, that hit it and that miss it
static void cr_put(float *v, float d) { for (int i = 0; i < CR_NEAR; i++) if (d < v[i]) { const float o = v[i]; v[i] = d; d = o; } }
static int car_rule(Env *e, const char *folder) {
  static const struct { float width, stretch; uint32_t lights; } SET[] = {
    {.2f, 1, 1000}, {.6f, 1, 1000}, {1.3f, 1, 1000}, {2.7f, 1, 1000}, {6.1f, 1, 1000}, {.9f, .93f, 1000}, {4.3f, 1.07f, 1000}, {17.3f, 1, 300}, {41.7f, 1, 60}, {150.3f, 1, 8}};
  ID3D12Resource *roads = buffer_(e, 2, 65536, 0), *ids = buffer_(e, 2, 65536, 0), *back = buffer_(e, 3, CT_W * CT_H * 8, 0);
  ID3D12Resource *rt = ct_texture(e, 10, 1, D3D12_RESOURCE_STATE_RENDER_TARGET), *ds = ct_texture(e, 20, 2, D3D12_RESOURCE_STATE_DEPTH_WRITE);
  C(e->dev, CreateRenderTargetView, rt, NULL, cpu_at(e, e->rtvs, 1)); C(e->dev, CreateDepthStencilView, ds, NULL, cpu_at(e, e->dsvs, 1));
  srv(e, CAR_TABLE, roads, 0, 1024, 32); srv(e, CAR_TABLE + 2, ids, 0, 1024, 4);
  uint8_t *pic = malloc(CT_W * CT_H * 8); CrPixel *px = malloc(CT_W * CT_H * sizeof *px);
  int all_missing = 0, all_extra = 0, all_odd = 0; double worst = 0;
  for (size_t s = 0; s < sizeof SET / sizeof *SET; s++) {
    struct { float a[3], b[3]; uint32_t lanes, width; } road[1024] = {0};
    uint32_t id[1024] = {0};
    for (size_t i = 0; i < CT_W * CT_H; i++) { px[i].must = px[i].n = 0; for (int k = 0; k < CR_NEAR; k++) px[i].near_in[k] = px[i].near_out[k] = 1e9f; }
    const float w = SET[s].width; const double sx = SET[s].stretch, h = (double)w / 2;
    for (uint32_t i = 0; i < SET[s].lights; i++) {
      road[i].a[0] = road[i].b[0] = -8 + (CT_W + 16) * ct_unit(); road[i].a[1] = road[i].b[1] = -8 + (CT_H + 16) * ct_unit(); road[i].a[2] = 100000; road[i].b[2] = 200000;   // seen from this end each light is as bright as the next (from the other by chance 0.8 to 1)
   
      road[i].lanes = road[i].width = 0x00013c00; id[i] = i | 1u << 16;
      const double x = (double)road[i].a[0], y = (double)road[i].a[1], l = (x - h) * sx, r = (x + h) * sx, t = y - h, b = y + h;
      const double tri[2][3][2] = {{{r, t}, {r, b}, {l, t}}, {{l, t}, {r, b}, {l, b}}};
      for (int k = 0; k < 2; k++) for (int j = (int)floor(t) - 2; j <= (int)floor(b) + 2; j++) for (int c = (int)floor(l) - 2; c <= (int)floor(r) + 2; c++) {
        if (c < 0 || j < 0 || c >= CT_W || j >= CT_H) continue;
        CrPixel *p = &px[j * CT_W + c]; const double d = cr_overlap(tri[k], c, j);
        if (d > 0) { p->must++; cr_put(p->near_in, (float)d); } else cr_put(p->near_out, (float)-d);
      }
    }
    put(e, roads, 0, road, sizeof road); put(e, ids, 0, id, sizeof id);
    float k[128] = {0};
    for (int i = 0; i < 9; i++) k[i] = 1;
    k[0x34 / 4] = 1; k[0x38 / 4] = 1; k[0x48 / 4] = w; k[0x4c / 4] = .5f;   // with .5 every light seen from this end is exactly 1
    float *m = k + 64;
    m[0] = m[5] = m[15] = 1; m[16] = 2.0f / CT_W * SET[s].stretch; m[21] = -2.0f / CT_H; m[28] = -1; m[29] = 1; m[30] = .5f; m[31] = 1;
    put(e, e->car_cb, 0, k, sizeof k);
    begin(e); aim(e);
    D3D12_VIEWPORT vp = {0, 0, CT_W, CT_H, 0, 1}; D3D12_RECT sc = {0, 0, CT_W, CT_H};
    C(e->cl, RSSetViewports, 1, &vp); C(e->cl, RSSetScissorRects, 1, &sc);
    D3D12_CPU_DESCRIPTOR_HANDLE c = cpu_at(e, e->rtvs, 1), z = cpu_at(e, e->dsvs, 1); const float black[4] = {0};
    C(e->cl, OMSetRenderTargets, 1, &c, 0, &z); C(e->cl, ClearRenderTargetView, c, black, 0, NULL); C(e->cl, ClearDepthStencilView, z, 1, 0, 0, 0, NULL);
    D3D12_GPU_DESCRIPTOR_HANDLE g; C(e->views, GetGPUDescriptorHandleForHeapStart, &g);
    g.ptr += CAR_TABLE * (uint64_t)C(e->dev, GetDescriptorHandleIncrementSize, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    C(e->cl, SetGraphicsRootDescriptorTable, 1, g); C(e->cl, SetPipelineState, e->car[1]); C(e->cl, IASetPrimitiveTopology, 5);
    C(e->cl, DrawInstanced, 4, SET[s].lights, 0, 0);
    barrier(e, rt, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION from = {.pResource = rt}, to = {.pResource = back, .Type = 1};
    to.PlacedFootprint.Footprint = (D3D12_SUBRESOURCE_FOOTPRINT){10, CT_W, CT_H, 1, CT_W * 8};
    C(e->cl, CopyTextureRegion, &to, 0, 0, 0, &from, NULL);
    barrier(e, rt, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    go(e);
    uint64_t bad = 0; if (!memHostRead(e->mem, C(back, GetGPUVirtualAddress), pic, CT_W * CT_H * 8, &bad)) die("read the picture");
    if (folder) {   // the picture, and how often each pixel must be hit: two forms can be compared bit for bit
      char path[1024]; snprintf(path, sizeof path, "%s/rule_%zu.raw", folder, s);
      FILE *f = fopen(path, "wb"); if (!f || fwrite(pic, 8, CT_W * CT_H, f) != CT_W * CT_H || fclose(f)) die("write %s", path);
    }
    float dimmest = 1e9f, brightest = 0;
    int lit[2] = {0}, twice[2] = {0}, missing = 0, extra = 0, odd = 0, hits = 0, dark = 0, fresh = 0; double far_ = 0;
    for (size_t i = 0; i < CT_W * CT_H; i++) {
      uint16_t v[4]; memcpy(v, pic + 8 * i, 8);
      const float q = half_(v[0]); const int n = (int)lrintf(q), want = px[i].must;
      if (n) { dimmest = fminf(dimmest, q / (float)n); brightest = fmaxf(brightest, q / (float)n); }
      odd += q != (float)n || v[1] != v[0] || v[2] != v[0];
      lit[0] += want > 0; lit[1] += n > 0; twice[0] += want > 1; twice[1] += n > 1; hits += want; dark += want && !n; fresh += !want && n;
      const int diff = n - want, a = abs(diff);
      if (!diff) continue;
      *(diff < 0 ? &missing : &extra) += a;
      const double d = a > CR_NEAR ? 1e9 : (double)(diff < 0 ? px[i].near_in : px[i].near_out)[a - 1];
      far_ = fmax(far_, d);
    }
    printf("[CAR_RULE] %6.1f wide, stretched %.2f, %4u lights: rule %6d hits, %6d pixels lit, %5d twice or more | drawn %6d lit, %5d twice or more | hits missing %d, too many %d; pixels dark %d, needlessly lit %d; furthest from the border %.5f pixel; not exactly 1 a hit %d, a hit is %.5f to %.5f\n",
           (double)w, sx, SET[s].lights, hits, lit[0], twice[0], lit[1], twice[1], missing, extra, dark, fresh, far_, odd, (double)dimmest, (double)brightest);
    all_missing += missing; all_extra += extra; all_odd += odd; worst = fmax(worst, far_);
  }
  printf("[CAR_RULE] in all: %d hits missing, %d too many, furthest from the border %.5f pixel (1/256 is 0.00391), another colour %d, %d faults\n", all_missing, all_extra, worst, all_odd, g_faults);
  free(pic); free(px);
  return worst > 1.0 / 128 || all_odd || g_faults;
}
