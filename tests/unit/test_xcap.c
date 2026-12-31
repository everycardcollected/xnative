// The capture format (src/replay/xcap.c), CPU only. Compute and raster captures come back byte for byte, their blobs verify, their outputs compare.
// Each of these must be refused with its named status: deleted blob, corrupted blob, edited manifest, missing end record, wrong version, changed
// expected output, a flipped bit in the replay's output, dangling references, missing pipeline library, a tolerance on an integer format, unknown
// format. --neg: asserts that a capture with a deleted blob verifies; must exit non-zero.
#include "../../src/replay/xcap.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int g_fail = 0, g_checks = 0;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)
#define EXPECT_ST(got, want, err) CHECK((got) == (want), "status %s (want %s): %s", xcapStatusName(got), xcapStatusName(want), (err).what)

static int true_get(void *ctx, int is_sub, uint32_t i, const void **bytes, size_t *n);
static uint32_t g_rng = 12345u;
static uint32_t rnd(void) { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 17; g_rng ^= g_rng << 5; return g_rng; }
static void fill(uint8_t *p, size_t n) { for (size_t i = 0; i < n; i++) p[i] = (uint8_t)rnd(); }

static void rm_rf(const char *dir) {
  char cmd[1200]; snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
  if (system(cmd) != 0) fprintf(stderr, "warning: %s\n", cmd);
}
static char *slurp(const char *path, size_t *n) {
  FILE *f = fopen(path, "rb"); if (!f) return NULL;
  fseek(f, 0, SEEK_END); long k = ftell(f); fseek(f, 0, SEEK_SET);
  char *b = malloc((size_t)k + 1); if (!b) { fclose(f); return NULL; }
  size_t r = fread(b, 1, (size_t)k, f); fclose(f); b[r] = 0; if (n) *n = r; return b;
}
static int spit(const char *path, const void *b, size_t n) {
  FILE *f = fopen(path, "wb"); if (!f) return 0; size_t w = fwrite(b, 1, n, f); fclose(f); return w == n;
}
static void blob_path(const char *dir, const XcapHash *h, char out[1024]) { char hex[65]; snprintf(out, 1024, "%s/blobs/%s", dir, xcapHashHex(h, hex)); }
static void copy_dir(const char *from, const char *to) {
  char cmd[2200]; rm_rf(to); snprintf(cmd, sizeof cmd, "cp -R '%s' '%s'", from, to);
  if (system(cmd) != 0) fprintf(stderr, "warning: %s\n", cmd);
}

static XcapHash put(const char *dir, const void *p, size_t n) {
  XcapHash h; XcapErr e; XcapStatus s = xcapBlobPut(dir, p, n, &h, &e);
  CHECK(s == XCAP_OK, "blob put: %s", e.what); return h;
}

// Pages: 3 guest pages; the second is written by the dispatch (post differs). Texture: 64x32 RGBA8, 2 levels.
typedef struct { uint8_t pre[3][XCAP_PAGE], post[3][XCAP_PAGE]; uint8_t sub_pre[2][64 * 32 * 4], sub_post[2][64 * 32 * 4]; } Bytes;
static Bytes g_b;

static void make_compute(const char *dir, XcapFixture *fx) {
  rm_rf(dir); mkdir(dir, 0755);
  xcapInit(fx);
  fx->version = XCAP_VERSION; fx->kind = XCAP_KIND_COMPUTE; fx->synthetic = 1;
  snprintf(fx->source, sizeof fx->source, "test_xcap synthetic compute (random bytes, not a capture)");
  fx->view_rows = 1024; fx->sampler_rows = 64; fx->queue = 2; fx->submission = 77; fx->op = 5; fx->frame = 6200;
  uint8_t lib[1000]; fill(lib, sizeof lib);
  XcapPipe *p = xcapAddPipe(fx); p->id = 1; p->kind = XCAP_PIPE_COMPUTE;
  p->lib[XCAP_STAGE_COMPUTE] = put(dir, lib, sizeof lib); p->lib_bytes[XCAP_STAGE_COMPUTE] = sizeof lib;
  const char *msl = "kernel void k(device uint *o [[buffer(0)]]) { o[0] = 1; }\n";
  p->msl[XCAP_STAGE_COMPUTE] = put(dir, msl, strlen(msl)); p->msl_bytes[XCAP_STAGE_COMPUTE] = strlen(msl); p->msl_fm[XCAP_STAGE_COMPUTE] = 0x81;
  for (int k = 0; k < 32; k++) p->key[k] = (uint8_t)(k * 7);
  p->simd = 32; p->group[0] = 64; p->group[1] = p->group[2] = 1; p->guest_group[0] = 64; p->guest_group[1] = p->guest_group[2] = 1;
  XcapBind *b = xcapAddBind(fx); b->id = 3; b->view_heap = 0x8100000000ull; b->sampler_heap = 0x8100100000ull; b->nviews = 4096; b->nsamplers = 256;
  uint32_t words[16]; fill((uint8_t *)words, sizeof words);
  b->user[XCAP_STAGE_COMPUTE] = put(dir, words, sizeof words); b->user_words[XCAP_STAGE_COMPUTE] = 16;
  XcapDispatch *d = xcapAddDispatch(fx); d->pipe = 1; d->bind = 3; d->d.count[0] = 120; d->d.count[1] = 68; d->d.count[2] = 1;
  for (int i = 0; i < 3; i++) {
    fill(g_b.pre[i], XCAP_PAGE); memcpy(g_b.post[i], g_b.pre[i], XCAP_PAGE);
    if (i == 1) for (int k = 0; k < 4096; k++) g_b.post[i][k * 16] ^= 0x5a;
    XcapPage *pg = xcapAddPage(fx); pg->va = 0x8000000000ull + (uint64_t)i * 0x10000ull * 3;
    pg->backing = (i == 2) ? 1u : (uint32_t)(i + 1u); // page 2 aliases page 0's physical backing
    pg->pre = put(dir, g_b.pre[i], XCAP_PAGE);
    if (i == 1) pg->post = put(dir, g_b.post[i], XCAP_PAGE); else pg->post = pg->pre;
  }
  XcapTex *t = xcapAddTex(fx); t->handle = 10; t->format = 70; t->type = 2; t->width = 64; t->height = 32; t->depth = 1; t->levels = 2; t->slices = 1; t->samples = 1; t->usage = 3; t->flags = XCAP_TEX_LAZY;
  XcapView *v = xcapAddView(fx); v->handle = 11; v->parent = 10; v->format = 71; v->type = 2; v->level = 0; v->levels = 2; v->slice = 0; v->slices = 1;
  for (uint32_t l = 0; l < 2; l++) {
    uint32_t w = 64 >> l, h = 32 >> l; size_t n = (size_t)w * h * 4;
    fill(g_b.sub_pre[l], n); memcpy(g_b.sub_post[l], g_b.sub_pre[l], n); if (l == 0) g_b.sub_post[l][17] ^= 1;
    XcapSub *s = xcapAddSub(fx); s->handle = 10; s->level = l; s->slice = 0; s->width = w; s->height = h; s->depth = 1; s->bytes = n; s->row_bytes = w * 4;
    s->pre = put(dir, g_b.sub_pre[l], n); s->post = put(dir, g_b.sub_post[l], n); s->cmp = l ? XCAP_CMP_TOL : XCAP_CMP_EXACT; s->tol = l ? 1 : 0;
  }
  XcapRow *r = xcapAddRow(fx); r->row = 802; r->generation = 9; r->read = 11; r->write = 10; r->word1 = 0x1234; r->word3 = 0xfac688;
  XcapSampler *sm = xcapAddSampler(fx); sm->row = 5; sm->w[0] = 0x12; sm->w[1] = 0xfff000; sm->w[2] = 0x5500000; sm->w[3] = 0x53230001u;
}

static void make_raster(const char *dir, XcapFixture *fx) {
  rm_rf(dir); mkdir(dir, 0755);
  xcapInit(fx);
  fx->version = XCAP_VERSION; fx->kind = XCAP_KIND_RASTER; fx->synthetic = 1;
  snprintf(fx->source, sizeof fx->source, "test_xcap synthetic raster");
  fx->view_rows = 1024; fx->sampler_rows = 64;
  uint8_t vs[300], ps[400]; fill(vs, sizeof vs); fill(ps, sizeof ps);
  for (uint32_t k = 0; k < 2; k++) {
    XcapPipe *p = xcapAddPipe(fx); p->id = 20 + k; p->kind = XCAP_PIPE_RENDER; p->mesh = k;
    p->lib[XCAP_STAGE_GEOMETRY] = put(dir, vs, sizeof vs); p->lib_bytes[XCAP_STAGE_GEOMETRY] = sizeof vs;
    p->lib[XCAP_STAGE_PIXEL] = put(dir, ps, sizeof ps); p->lib_bytes[XCAP_STAGE_PIXEL] = sizeof ps;
    p->targets = 2; p->format[0] = 115; p->format[1] = 70; p->depth_format = 260; p->samples = 1;
    p->blend[0][0] = 1; p->blend[0][1] = 4; p->blend[0][2] = 5; p->blend[1][6] = 2; p->write_mask[0] = 15; p->write_mask[1] = 7;
    p->depth[0] = 1; p->depth[1] = 1; p->depth[2] = 3; p->stencil_front[0] = 1; p->stencil_back[3] = 7; p->strip_cut = 0xffff;
  }
  XcapBind *b = xcapAddBind(fx); b->id = 1; b->view_heap = 0x8200000000ull; b->nviews = 100;
  uint32_t gw[8] = {1, 2, 3, 4, 5, 6, 7, 8}, pw[4] = {9, 10, 11, 12};
  b->user[XCAP_STAGE_GEOMETRY] = put(dir, gw, sizeof gw); b->user_words[XCAP_STAGE_GEOMETRY] = 8;
  b->user[XCAP_STAGE_PIXEL] = put(dir, pw, sizeof pw); b->user_words[XCAP_STAGE_PIXEL] = 4;
  ExecRaster *ra = xcapAddRaster(fx); ra->viewport[2] = 1280.0f; ra->viewport[3] = 720.0f; ra->viewport[5] = 1.0f; ra->scissor[2] = 1280; ra->scissor[3] = 720;
  ra->depth_bias = -0.5f; ra->blend[3] = 1.0f; ra->depth_bounds[1] = 1.0f; ra->stencil_ref_front = 3; ra->cull = 2; ra->front_ccw = 1; ra->depth_clip = 1; ra->topology = 3; ra->shading_rate[0] = 1;
  for (uint32_t k = 0; k < 3; k++) {
    XcapDraw *d = xcapAddDraw(fx); d->pipe = 20 + (k & 1); d->bind = 1; d->d.raster = 0; d->d.flags = k == 1 ? EXEC_DRAW_INDEXED | EXEC_DRAW_INDEX32 : 0;
    d->d.count[0] = 36 * (k + 1); d->d.instances = 1 + k; d->d.index_va = k == 1 ? 0x8300000000ull : 0; d->d.index_bytes = k == 1 ? 4096 : 0;
  }
  fx->pass.width = 64; fx->pass.height = 32; fx->pass.layers = 1; fx->pass.draws = 3;
  fx->pass.color[0].texture = 30; fx->pass.color[0].load = EXEC_LOAD; fx->pass.color[1].texture = 31; fx->pass.color[1].load = EXEC_CLEAR;
  fx->pass.color[1].clear[0] = 0.25f; fx->pass.color[1].clear[3] = 1.0f; fx->pass.depth.texture = 32; fx->pass.depth.read_only = 1;
  uint32_t fmts[3] = {115, 70, 252}, bpp[3] = {8, 4, 4};
  for (uint32_t k = 0; k < 3; k++) {
    XcapTex *t = xcapAddTex(fx); t->handle = 30 + k; t->format = fmts[k]; t->type = 2; t->width = 64; t->height = 32; t->depth = 1; t->levels = 1; t->slices = 1; t->samples = 1; t->usage = 5;
    size_t n = 64u * 32u * bpp[k]; uint8_t *pre = malloc(n), *post = malloc(n); fill(pre, n); memcpy(post, pre, n); post[3] ^= 0x10;
    XcapSub *s = xcapAddSub(fx); s->handle = 30 + k; s->plane = k == 2 ? 1 : 0; s->width = 64; s->height = 32; s->depth = 1; s->bytes = n; s->row_bytes = 64 * bpp[k];
    s->pre = put(dir, pre, n); s->post = k == 2 ? (XcapHash){{0}} : put(dir, post, n); s->cmp = k == 0 ? XCAP_CMP_TOL : XCAP_CMP_EXACT; s->tol = k == 0 ? 2 : 0;
    free(pre); free(post);
  }
  XcapPixel *px = xcapAddPixel(fx); px->x = 10; px->y = 20; px->draw = 2; px->prim = 7; px->front = 1; px->bary[0] = 0.25f; px->bary[1] = 0.5f;
  px = xcapAddPixel(fx); px->x = 63; px->y = 31; px->draw = 0; px->prim = 0; px->flags = 1;
}

// Getter that returns the reference bytes (post, else pre), optionally with one bit flipped in page 1.
typedef struct { const XcapFixture *fx; int flip; void *buf; } Getter;
static int get_ref(void *ctx, int is_sub, uint32_t i, const void **bytes, size_t *n) {
  Getter *g = ctx; XcapErr e; free(g->buf); g->buf = NULL;
  const XcapHash *h; uint64_t want;
  if (is_sub) { h = xcapHashIsZero(&g->fx->subs[i].post) ? &g->fx->subs[i].pre : &g->fx->subs[i].post; want = g->fx->subs[i].bytes; }
  else { h = xcapHashIsZero(&g->fx->pages[i].post) ? &g->fx->pages[i].pre : &g->fx->pages[i].post; want = XCAP_PAGE; }
  size_t k; if (xcapBlobGet(g->fx->dir, h, want, &g->buf, &k, &e) != XCAP_OK) return 0;
  if (g->flip && !is_sub && i == 1) ((uint8_t *)g->buf)[1000] ^= 4;
  *bytes = g->buf; *n = k; return 1;
}

static void roundtrip(const char *dir, const char *dir2, XcapFixture *fx) {
  XcapErr e; XcapStatus s = xcapWrite(dir, fx, &e); EXPECT_ST(s, XCAP_OK, e);
  XcapFixture rd; s = xcapRead(dir, &rd, &e); EXPECT_ST(s, XCAP_OK, e);
  if (s != XCAP_OK) return;
  s = xcapVerifyBlobs(&rd, &e); EXPECT_ST(s, XCAP_OK, e);
  // Identity: what was read writes the same manifest.
  copy_dir(dir, dir2);
  s = xcapWrite(dir2, &rd, &e); EXPECT_ST(s, XCAP_OK, e);
  char p1[1100], p2[1100]; snprintf(p1, sizeof p1, "%s/manifest.txt", dir); snprintf(p2, sizeof p2, "%s/manifest.txt", dir2);
  size_t n1 = 0, n2 = 0; char *m1 = slurp(p1, &n1), *m2 = slurp(p2, &n2);
  CHECK(m1 && m2 && n1 == n2 && !memcmp(m1, m2, n1), "manifest round trip differs (%zu vs %zu bytes)", n1, n2);
  free(m1); free(m2);
  // Field spot checks.
  CHECK(rd.kind == fx->kind && rd.synthetic == fx->synthetic && !strcmp(rd.source, fx->source), "header");
  CHECK(rd.npipes == fx->npipes && rd.nbinds == fx->nbinds && rd.npages == fx->npages && rd.nsubs == fx->nsubs && rd.ndraws == fx->ndraws &&
        rd.nrasters == fx->nrasters && rd.ntexs == fx->ntexs && rd.nviews == fx->nviews && rd.nrows == fx->nrows && rd.nsamplers == fx->nsamplers &&
        rd.npixels == fx->npixels && rd.ndispatches == fx->ndispatches, "counts");
  for (uint32_t i = 0; i < rd.npipes && i < fx->npipes; i++) CHECK(!memcmp(&rd.pipes[i], &fx->pipes[i], sizeof rd.pipes[i]), "pipe %u", i);
  for (uint32_t i = 0; i < rd.nbinds && i < fx->nbinds; i++) CHECK(!memcmp(&rd.binds[i], &fx->binds[i], sizeof rd.binds[i]), "bind %u", i);
  for (uint32_t i = 0; i < rd.npages && i < fx->npages; i++) CHECK(!memcmp(&rd.pages[i], &fx->pages[i], sizeof rd.pages[i]), "page %u", i);
  for (uint32_t i = 0; i < rd.nsubs && i < fx->nsubs; i++) CHECK(!memcmp(&rd.subs[i], &fx->subs[i], sizeof rd.subs[i]), "sub %u", i);
  for (uint32_t i = 0; i < rd.nrasters && i < fx->nrasters; i++) CHECK(!memcmp(&rd.rasters[i], &fx->rasters[i], sizeof rd.rasters[i]), "raster %u", i);
  for (uint32_t i = 0; i < rd.npixels && i < fx->npixels; i++) CHECK(!memcmp(&rd.pixels[i], &fx->pixels[i], sizeof rd.pixels[i]), "pixel %u", i);
  for (uint32_t i = 0; i < rd.ndraws && i < fx->ndraws; i++) CHECK(!memcmp(&rd.draws[i], &fx->draws[i], sizeof rd.draws[i]), "draw %u", i);
  for (uint32_t i = 0; i < rd.ndispatches && i < fx->ndispatches; i++) CHECK(!memcmp(&rd.dispatches[i], &fx->dispatches[i], sizeof rd.dispatches[i]), "dispatch %u", i);
  CHECK(!memcmp(&rd.pass, &fx->pass, sizeof rd.pass), "pass");
  // Reference outputs check against themselves; a flipped bit in a replayed page is named.
  Getter g = {&rd, 0, NULL}; uint32_t cmpd = 0;
  s = xcapCheckOutputs(&rd, get_ref, &g, &cmpd, &e); EXPECT_ST(s, XCAP_OK, e);
  CHECK(cmpd == rd.npages + (rd.kind == XCAP_KIND_COMPUTE ? rd.nsubs : rd.nsubs - 1u), "compared %u", cmpd);
  if (rd.kind == XCAP_KIND_COMPUTE) {
    g.flip = 1; s = xcapCheckOutputs(&rd, get_ref, &g, &cmpd, &e); EXPECT_ST(s, XCAP_E_OUTPUT_MISMATCH, e);
    CHECK(strstr(e.what, "page") != NULL && strstr(e.what, "0x8000030000") != NULL, "mismatch names the page: %s", e.what);
  }
  free(g.buf);
  xcapFree(&rd);
}

static void negatives(const char *dir, const char *scratch, const XcapFixture *fx) {
  XcapErr e; XcapFixture rd; XcapStatus s; char path[1024], mpath[1100];
  // 1. deleted blob: the page blob of page 1 post.
  copy_dir(dir, scratch);
  blob_path(scratch, &fx->pages[1].post, path); unlink(path);
  s = xcapRead(scratch, &rd, &e); EXPECT_ST(s, XCAP_OK, e);
  s = xcapVerifyBlobs(&rd, &e); EXPECT_ST(s, XCAP_E_BLOB_MISSING, e);
  CHECK(strstr(e.what, "page") != NULL, "missing blob names its record: %s", e.what);
  xcapFree(&rd);
  // 2. corrupted blob (one byte).
  copy_dir(dir, scratch);
  blob_path(scratch, &fx->subs[0].pre, path); { size_t n; char *b = slurp(path, &n); b[5] ^= 1; chmod(path, 0644); spit(path, b, n); free(b); }
  s = xcapRead(scratch, &rd, &e); EXPECT_ST(s, XCAP_OK, e);
  s = xcapVerifyBlobs(&rd, &e); EXPECT_ST(s, XCAP_E_BLOB_HASH, e);
  xcapFree(&rd);
  // 3. truncated blob.
  copy_dir(dir, scratch);
  blob_path(scratch, &fx->pages[0].pre, path); { size_t n; char *b = slurp(path, &n); chmod(path, 0644); spit(path, b, n - 1); free(b); }
  s = xcapRead(scratch, &rd, &e); EXPECT_ST(s, XCAP_OK, e);
  s = xcapVerifyBlobs(&rd, &e); EXPECT_ST(s, XCAP_E_BLOB_SIZE, e);
  xcapFree(&rd);
  // 4. edited manifest (one digit of a count).
  copy_dir(dir, scratch); snprintf(mpath, sizeof mpath, "%s/manifest.txt", scratch);
  { size_t n; char *m = slurp(mpath, &n); char *q = strstr(m, "count=120"); CHECK(q != NULL, "fixture has count=120"); if (q) q[6] = '9'; spit(mpath, m, n); free(m); }
  s = xcapRead(scratch, &rd, &e); EXPECT_ST(s, XCAP_E_MANIFEST_HASH, e);
  // 5. end record removed.
  copy_dir(dir, scratch);
  { size_t n; char *m = slurp(mpath, &n); char *q = strstr(m, "\nend "); if (q) { q[1] = 0; spit(mpath, m, strlen(m)); } free(m); }
  s = xcapRead(scratch, &rd, &e); EXPECT_ST(s, XCAP_E_MANIFEST_HASH, e);
  // 6. no manifest.
  copy_dir(dir, scratch); unlink(mpath);
  s = xcapRead(scratch, &rd, &e); EXPECT_ST(s, XCAP_E_NO_MANIFEST, e);
  // 7. wrong version (re-hashed so only the version is wrong).
  copy_dir(dir, scratch);
  { XcapFixture f2; XcapErr e2; xcapRead(dir, &f2, &e2); f2.version = 2; XcapStatus s2 = xcapWrite(scratch, &f2, &e2); EXPECT_ST(s2, XCAP_E_VERSION, e2); xcapFree(&f2); }
  // 7b. a version-2 manifest with a valid end hash is refused by this reader.
  {
    size_t n; char *m = slurp(mpath, &n); char *q = strstr(m, "\nend sha256="); CHECK(m && q && !strncmp(m, "xcap version=1\n", 15), "manifest layout");
    if (m && q) {
      m[13] = '2'; XcapHash h; char hex[65]; xcapHashBytes(m, (size_t)(q + 1 - m), &h);
      snprintf(q + 1, n - (size_t)(q + 1 - m) + 1, "end sha256=%s\n", xcapHashHex(&h, hex)); spit(mpath, m, strlen(m));
      s = xcapRead(scratch, &rd, &e); EXPECT_ST(s, XCAP_E_VERSION, e);
    }
    free(m);
  }
  // 8. A changed expected output: page 1's after-image replaced; the replay (true bytes) must now mismatch.
  copy_dir(dir, scratch);
  {
    XcapFixture f2; XcapErr e2; xcapRead(scratch, &f2, &e2);
    uint8_t *alt = malloc(XCAP_PAGE); memcpy(alt, g_b.post[1], XCAP_PAGE); alt[123] ^= 0x80;
    XcapStatus s2 = xcapBlobPut(scratch, alt, XCAP_PAGE, &f2.pages[1].post, &e2); EXPECT_ST(s2, XCAP_OK, e2);
    s2 = xcapWrite(scratch, &f2, &e2); EXPECT_ST(s2, XCAP_OK, e2); xcapFree(&f2);
    XcapFixture f3; s2 = xcapRead(scratch, &f3, &e2); EXPECT_ST(s2, XCAP_OK, e2);
    // the replay returns the true post bytes
    uint32_t c = 0; XcapErr e3;
    XcapStatus s3 = xcapCheckOutputs(&f3, true_get, &f3, &c, &e3);
    EXPECT_ST(s3, XCAP_E_OUTPUT_MISMATCH, e3);
    CHECK(strstr(e3.what, "byte 123") != NULL, "mismatch names first bad byte: %s", e3.what);
    free(alt); xcapFree(&f3);
  }
  // 9. dangling references and missing library are refused at write time.
  {
    XcapFixture f2; XcapErr e2; xcapRead(dir, &f2, &e2);
    f2.dispatches[0].pipe = 999; XcapStatus s2 = xcapWrite(scratch, &f2, &e2); EXPECT_ST(s2, XCAP_E_INCOMPLETE, e2);
    f2.dispatches[0].pipe = 1; f2.dispatches[0].bind = 999; s2 = xcapWrite(scratch, &f2, &e2); EXPECT_ST(s2, XCAP_E_INCOMPLETE, e2);
    f2.dispatches[0].bind = 3; memset(&f2.pipes[0].lib[XCAP_STAGE_COMPUTE], 0, sizeof(XcapHash)); s2 = xcapWrite(scratch, &f2, &e2); EXPECT_ST(s2, XCAP_E_INCOMPLETE, e2);
    xcapFree(&f2); xcapRead(dir, &f2, &e2);
    f2.rows[0].read = 4242; s2 = xcapWrite(scratch, &f2, &e2); EXPECT_ST(s2, XCAP_E_INCOMPLETE, e2);
    xcapFree(&f2); xcapRead(dir, &f2, &e2);
    f2.views[0].parent = 4242; s2 = xcapWrite(scratch, &f2, &e2); EXPECT_ST(s2, XCAP_E_INCOMPLETE, e2);
    xcapFree(&f2); xcapRead(dir, &f2, &e2);
    f2.subs[0].handle = 4242; s2 = xcapWrite(scratch, &f2, &e2); EXPECT_ST(s2, XCAP_E_INCOMPLETE, e2);
    xcapFree(&f2); xcapRead(dir, &f2, &e2);
    f2.ndispatches = 0; s2 = xcapWrite(scratch, &f2, &e2); EXPECT_ST(s2, XCAP_E_INCOMPLETE, e2);
    xcapFree(&f2); xcapRead(dir, &f2, &e2);
    f2.pages[2].va = f2.pages[0].va; s2 = xcapWrite(scratch, &f2, &e2); EXPECT_ST(s2, XCAP_E_INCOMPLETE, e2);   // duplicate page
    xcapFree(&f2); xcapRead(dir, &f2, &e2);
    f2.pages[2].va += 4096; s2 = xcapWrite(scratch, &f2, &e2); EXPECT_ST(s2, XCAP_E_INCOMPLETE, e2);           // unaligned page
    xcapFree(&f2); xcapRead(dir, &f2, &e2);
    f2.subs[1].level = 0; s2 = xcapWrite(scratch, &f2, &e2); EXPECT_ST(s2, XCAP_E_INCOMPLETE, e2);              // duplicate subresource
    xcapFree(&f2); xcapRead(dir, &f2, &e2);
    f2.subs[1].level = 2; s2 = xcapWrite(scratch, &f2, &e2); EXPECT_ST(s2, XCAP_E_INCOMPLETE, e2);              // level outside the texture
    xcapFree(&f2); xcapRead(dir, &f2, &e2);
    // A texture that is not lazy and has no subresources must be refused as XCAP_E_INCOMPLETE.
    f2.texs[0].flags = 0; f2.nsubs = 0; s2 = xcapWrite(scratch, &f2, &e2); EXPECT_ST(s2, XCAP_E_INCOMPLETE, e2);
    xcapFree(&f2);
    // Low: NULL err pointer must not crash xcapVerifyBlobs or xcapCheckOutputs.
    xcapRead(dir, &f2, NULL);
    CHECK(xcapVerifyBlobs(&f2, NULL) == XCAP_OK, "xcapVerifyBlobs NULL err");
    xcapFree(&f2);
  }
}

static int true_get(void *ctx, int is_sub, uint32_t i, const void **bytes, size_t *n) {
  const XcapFixture *fx = ctx; (void)fx;
  if (is_sub) { *bytes = g_b.sub_post[i]; *n = (size_t)fx->subs[i].bytes; return 1; }
  *bytes = g_b.post[i]; *n = XCAP_PAGE; return 1;
}

static void raster_negatives(const char *dir, const char *scratch) {
  XcapFixture f2; XcapErr e; xcapRead(dir, &f2, &e);
  f2.draws[1].d.raster = 5; XcapStatus s = xcapWrite(scratch, &f2, &e); EXPECT_ST(s, XCAP_E_INCOMPLETE, e);
  f2.draws[1].d.raster = 0; f2.pass.color[0].texture = 4242; s = xcapWrite(scratch, &f2, &e); EXPECT_ST(s, XCAP_E_INCOMPLETE, e);
  f2.pass.color[0].texture = 30; f2.pass.draws = 2; s = xcapWrite(scratch, &f2, &e); EXPECT_ST(s, XCAP_E_INCOMPLETE, e);
  f2.pass.draws = 3; memset(&f2.pipes[1].lib[XCAP_STAGE_GEOMETRY], 0, sizeof(XcapHash)); s = xcapWrite(scratch, &f2, &e); EXPECT_ST(s, XCAP_E_INCOMPLETE, e);
  xcapFree(&f2);
}

static int mem_get(void *ctx, int is_sub, uint32_t i, const void **bytes, size_t *n) {
  (void)is_sub; (void)i;
  const struct { const void *p; size_t n; } *m = ctx;
  *bytes = m->p; *n = m->n; return 1;
}
static void comparator(void) {
  XcapErr e; XcapDiff d; XcapStatus s;
  uint8_t a[16], b[16]; for (int i = 0; i < 16; i++) a[i] = b[i] = (uint8_t)(i * 9);
  s = xcapCompare(XCAP_CMP_EXACT, 70, 0, a, b, 16, &d, &e); EXPECT_ST(s, XCAP_OK, e);
  b[6] = (uint8_t)(b[6] + 1);
  s = xcapCompare(XCAP_CMP_EXACT, 70, 0, a, b, 16, &d, &e); EXPECT_ST(s, XCAP_E_OUTPUT_MISMATCH, e); CHECK(d.first_bad == 6 && d.bad == 1, "exact diff %llu %llu", (unsigned long long)d.first_bad, (unsigned long long)d.bad);
  s = xcapCompare(XCAP_CMP_TOL, 70, 1, a, b, 16, &d, &e); EXPECT_ST(s, XCAP_OK, e); CHECK(d.max_dist == 1, "max dist %u", d.max_dist);
  s = xcapCompare(XCAP_CMP_TOL, 70, 0, a, b, 16, &d, &e); EXPECT_ST(s, XCAP_E_OUTPUT_MISMATCH, e);
  b[6] = (uint8_t)(b[6] + 2);
  s = xcapCompare(XCAP_CMP_TOL, 70, 2, a, b, 16, &d, &e); EXPECT_ST(s, XCAP_E_OUTPUT_MISMATCH, e);
  // float32: 1 ULP apart, and signed zero.
  float fa[4] = {1.0f, -2.5f, 0.0f, 100.0f}, fb[4]; memcpy(fb, fa, sizeof fa);
  uint32_t u; memcpy(&u, &fb[1], 4); u += 1; memcpy(&fb[1], &u, 4);
  s = xcapCompare(XCAP_CMP_TOL, 125, 1, fa, fb, 16, &d, &e); EXPECT_ST(s, XCAP_OK, e);
  s = xcapCompare(XCAP_CMP_TOL, 125, 0, fa, fb, 16, &d, &e); EXPECT_ST(s, XCAP_E_OUTPUT_MISMATCH, e);
  memcpy(fb, fa, sizeof fa); fb[2] = -0.0f;
  s = xcapCompare(XCAP_CMP_TOL, 125, 0, fa, fb, 16, &d, &e); EXPECT_ST(s, XCAP_E_OUTPUT_MISMATCH, e);   // -0 is not +0 at tol 0
  s = xcapCompare(XCAP_CMP_TOL, 125, 1, fa, fb, 16, &d, &e); EXPECT_ST(s, XCAP_OK, e);
  // half: 2 ULP
  uint16_t ha[4] = {0x3c00, 0xc100, 0x0001, 0x7bff}, hb[4]; memcpy(hb, ha, 8); hb[1] += 2;
  s = xcapCompare(XCAP_CMP_TOL, 115, 2, ha, hb, 8, &d, &e); EXPECT_ST(s, XCAP_OK, e);
  s = xcapCompare(XCAP_CMP_TOL, 115, 1, ha, hb, 8, &d, &e); EXPECT_ST(s, XCAP_E_OUTPUT_MISMATCH, e);
  // RGB10A2 unorm: component 1 off by 1 LSB
  uint32_t pa = 0x3ff | (512u << 10) | (7u << 20) | (2u << 30), pb = pa + (1u << 10);
  s = xcapCompare(XCAP_CMP_TOL, 90, 1, &pa, &pb, 4, &d, &e); EXPECT_ST(s, XCAP_OK, e);
  s = xcapCompare(XCAP_CMP_TOL, 90, 0, &pa, &pb, 4, &d, &e); EXPECT_ST(s, XCAP_E_OUTPUT_MISMATCH, e);
  // RG11B10F: B channel 1 ULP
  pb = pa + (1u << 22); s = xcapCompare(XCAP_CMP_TOL, 92, 1, &pa, &pb, 4, &d, &e); EXPECT_ST(s, XCAP_OK, e);
  // NaN payloads are free: two NaNs with different payloads match; NaN against a finite value does not.
  uint32_t nan_a = 0x7fc00001u, nan_b = 0xffc01234u, fin = 0x3f800000u;
  s = xcapCompare(XCAP_CMP_TOL, 55, 0, &nan_a, &nan_b, 4, &d, &e); EXPECT_ST(s, XCAP_OK, e);
  s = xcapCompare(XCAP_CMP_TOL, 55, 100, &nan_a, &fin, 4, &d, &e); EXPECT_ST(s, XCAP_E_OUTPUT_MISMATCH, e);
  uint16_t hnan_a = 0x7e01u, hnan_b = 0xfe55u, hfin = 0x3c00u;
  s = xcapCompare(XCAP_CMP_TOL, 25, 0, &hnan_a, &hnan_b, 2, &d, &e); EXPECT_ST(s, XCAP_OK, e);
  s = xcapCompare(XCAP_CMP_TOL, 25, 10, &hnan_a, &hfin, 2, &d, &e); EXPECT_ST(s, XCAP_E_OUTPUT_MISMATCH, e);
  // D32S8 plane 1 (depth float32) uses plane format 252 under XCAP_CMP_TOL in xcapCheckOutputs.
  {
    char ddir[600]; snprintf(ddir, sizeof ddir, "%s/test_xcap_d32s8.%d", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp", (int)getpid());
    rm_rf(ddir); mkdir(ddir, 0755);
    XcapFixture dfx; xcapInit(&dfx); dfx.kind = XCAP_KIND_COMPUTE; dfx.synthetic = 1;
    uint8_t lib[16] = {1}; XcapPipe *dp = xcapAddPipe(&dfx); dp->id = 1; dp->kind = XCAP_PIPE_COMPUTE;
    dp->lib[0] = put(ddir, lib, sizeof lib); dp->lib_bytes[0] = sizeof lib;
    XcapBind *db = xcapAddBind(&dfx); db->id = 1;
    XcapDispatch *dd = xcapAddDispatch(&dfx); dd->pipe = 1; dd->bind = 1; dd->d.count[0] = dd->d.count[1] = dd->d.count[2] = 1;
    XcapTex *dt = xcapAddTex(&dfx); dt->handle = 1; dt->format = 260; dt->type = 2; dt->width = 2; dt->height = 2; dt->depth = 1; dt->levels = 1; dt->slices = 1; dt->samples = 1; dt->usage = 4;
    float dp_ref[4] = {0.5f, 0.5f, 0.5f, 0.5f}, dp_got[4] = {0.5f, 0.5f, 0.5f, 0.5f};
    uint32_t u2; memcpy(&u2, &dp_got[0], 4); u2 += 1; memcpy(&dp_got[0], &u2, 4);
    XcapSub *ds = xcapAddSub(&dfx); ds->handle = 1; ds->plane = 1; ds->width = 2; ds->height = 2; ds->depth = 1; ds->bytes = 16; ds->row_bytes = 8;
    ds->cmp = XCAP_CMP_TOL; ds->tol = 1; ds->pre = put(ddir, dp_ref, 16); ds->post = ds->pre;
    CHECK(xcapWrite(ddir, &dfx, &e) == XCAP_OK, "write d32s8: %s", e.what);
    XcapFixture drd; CHECK(xcapRead(ddir, &drd, &e) == XCAP_OK, "read d32s8: %s", e.what);
    uint32_t cmpd = 0;
    struct { const void *p; size_t n; } m = {dp_got, 16};
    s = xcapCheckOutputs(&drd, mem_get, &m, &cmpd, &e); EXPECT_ST(s, XCAP_OK, e); CHECK(cmpd == 1, "d32s8 plane1 cmpd=%u", cmpd);
    CHECK(xcapCheckOutputs(&drd, mem_get, &m, &cmpd, NULL) == XCAP_OK, "xcapCheckOutputs NULL err");
    // Plane 2 (stencil, uint8) must refuse tolerance comparison (integer format).
    drd.subs[0].plane = 2;
    s = xcapCheckOutputs(&drd, mem_get, &m, &cmpd, &e); EXPECT_ST(s, XCAP_E_REFUSED, e);
    xcapFree(&drd); xcapFree(&dfx); rm_rf(ddir);
  }
  // refusals
  s = xcapCompare(XCAP_CMP_TOL, 53, 1, a, b, 16, &d, &e); EXPECT_ST(s, XCAP_E_REFUSED, e);       // R32Uint
  s = xcapCompare(XCAP_CMP_TOL, 99999, 1, a, b, 16, &d, &e); EXPECT_ST(s, XCAP_E_REFUSED, e);    // unknown
  s = xcapCompare(XCAP_CMP_TOL, 70, 1, a, b, 15, &d, &e); EXPECT_ST(s, XCAP_E_REFUSED, e);       // not whole texels
  s = xcapCompare(XCAP_CMP_NONE, 70, 0, a, b, 16, &d, &e); EXPECT_ST(s, XCAP_OK, e);
  s = xcapCompare(7, 70, 0, a, b, 16, &d, &e); EXPECT_ST(s, XCAP_E_REFUSED, e);
  // Uploads of BC formats count in rows of blocks, (height+3)/4, never in rows of pixels.
  {
    uint64_t row = 0; uint32_t brows = 0;
    // 64x64 BC7 (block=4, elem=16B): 16x16 blocks -> row=256, brows=16, total=4096 (not 256*64=16384)
    CHECK(xcapSubUploadGeom(4, 16, 64, 64, 1, 256, 4096, &row, &brows) && row == 256 && brows == 16, "BC7 64x64 geom");
    CHECK(!xcapSubUploadGeom(4, 16, 64, 64, 1, 256, 16384, &row, &brows), "BC7 pixel-row size rejected");
    // Odd mip 6x5 BC1 (block=4, elem=8B): 2x2 blocks -> row=16, brows=2, total=32
    CHECK(xcapSubUploadGeom(4, 8, 6, 5, 1, 0, 32, &row, &brows) && row == 16 && brows == 2, "BC1 6x5 odd mip geom");
  }
  // every status has a name
  for (int k = 0; k < XCAP_E_COUNT; k++) CHECK(strcmp(xcapStatusName((XcapStatus)k), "?") != 0, "status %d has a name", k);
}

int main(int argc, char **argv) {
  int neg = argc > 1 && !strcmp(argv[1], "--neg");
  char base[512]; snprintf(base, sizeof base, "%s/test_xcap.%d", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp", (int)getpid());
  mkdir(base, 0755);
  char dc[600], dc2[600], dr[600], dr2[600], sc[600];
  snprintf(dc, sizeof dc, "%s/compute", base); snprintf(dc2, sizeof dc2, "%s/compute2", base);
  snprintf(dr, sizeof dr, "%s/raster", base); snprintf(dr2, sizeof dr2, "%s/raster2", base); snprintf(sc, sizeof sc, "%s/scratch", base);
  XcapFixture fc, fr;
  make_compute(dc, &fc);
  if (neg) {
    // Negative control of the harness: a deleted blob is asserted to verify. Must fail.
    XcapErr e; xcapWrite(dc, &fc, &e);
    char path[1024]; blob_path(dc, &fc.pages[0].pre, path); unlink(path);
    XcapFixture rd; XcapStatus s = xcapRead(dc, &rd, &e); if (s == XCAP_OK) s = xcapVerifyBlobs(&rd, &e);
    EXPECT_ST(s, XCAP_OK, e);
    rm_rf(base);
    printf("test_xcap --neg: %d/%d checks failed (expected failure)\n", g_fail, g_checks);
    return g_fail ? 1 : 0;
  }
  roundtrip(dc, dc2, &fc);
  negatives(dc, sc, &fc);
  make_raster(dr, &fr);
  roundtrip(dr, dr2, &fr);
  raster_negatives(dr, sc);
  comparator();
  xcapFree(&fc); xcapFree(&fr);
  rm_rf(base);
  printf("test_xcap: %d checks, %d failed\n", g_checks, g_fail);
  return g_fail ? 1 : 0;
}
