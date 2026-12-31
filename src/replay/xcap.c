// xcap.c: reads, writes, checks and compares capture fixtures (xcap.h).
#include "xcap.h"
#include <CommonCrypto/CommonDigest.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *const kStatus[XCAP_E_COUNT] = {
  "XCAP_OK", "XCAP_E_IO", "XCAP_E_NO_MANIFEST", "XCAP_E_VERSION", "XCAP_E_SYNTAX", "XCAP_E_MANIFEST_HASH",
  "XCAP_E_BLOB_MISSING", "XCAP_E_BLOB_HASH", "XCAP_E_BLOB_SIZE", "XCAP_E_INCOMPLETE", "XCAP_E_OUTPUT_MISMATCH",
  "XCAP_E_REFUSED", "XCAP_E_NOMEM",
};
const char *xcapStatusName(XcapStatus s) { return (unsigned)s < XCAP_E_COUNT ? kStatus[s] : "?"; }

static XcapStatus fail(XcapErr *err, XcapStatus s, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static XcapStatus fail(XcapErr *err, XcapStatus s, const char *fmt, ...) {
  if (err) {
    err->status = s;
    int k = snprintf(err->what, sizeof err->what, "%s: ", xcapStatusName(s));
    va_list ap; va_start(ap, fmt);
    if (k > 0 && (size_t)k < sizeof err->what) vsnprintf(err->what + k, sizeof err->what - (size_t)k, fmt, ap);
    va_end(ap);
  }
  return s;
}
static XcapStatus ok(XcapErr *err) { if (err) { err->status = XCAP_OK; err->what[0] = 0; } return XCAP_OK; }

int xcapHashIsZero(const XcapHash *h) { for (int i = 0; i < 32; i++) if (h->b[i]) return 0; return 1; }
const char *xcapHashHex(const XcapHash *h, char out[65]) {
  static const char H[] = "0123456789abcdef";
  for (int i = 0; i < 32; i++) { out[2 * i] = H[h->b[i] >> 4]; out[2 * i + 1] = H[h->b[i] & 15]; }
  out[64] = 0; return out;
}
void xcapHashBytes(const void *p, size_t n, XcapHash *out) {
  CC_SHA256_CTX c; CC_SHA256_Init(&c);
  for (size_t off = 0; off < n; off += 1u << 30) CC_SHA256_Update(&c, (const uint8_t *)p + off, (CC_LONG)((n - off) < (1u << 30) ? (n - off) : (1u << 30)));
  CC_SHA256_Final(out->b, &c);
}
static int unhex(const char *s, size_t len, XcapHash *h) {
  if (len != 64) return 0;
  for (int i = 0; i < 32; i++) {
    int v = 0;
    for (int k = 0; k < 2; k++) {
      char c = s[2 * i + k]; int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
      if (d < 0) return 0; v = v * 16 + d;
    }
    h->b[i] = (uint8_t)v;
  }
  return 1;
}

void xcapInit(XcapFixture *fx) { memset(fx, 0, sizeof *fx); fx->version = XCAP_VERSION; }
void xcapFree(XcapFixture *fx) {
  free(fx->pipes); free(fx->binds); free(fx->dispatches); free(fx->draws); free(fx->rasters); free(fx->pages);
  free(fx->texs); free(fx->views); free(fx->subs); free(fx->rows); free(fx->samplers); free(fx->pixels);
  memset(fx, 0, sizeof *fx);
}
static void *grow(void **p, uint32_t *n, uint32_t *cap, size_t sz) {
  if (*n == *cap) {
    uint32_t c = *cap ? *cap * 2 : 8; void *q = realloc(*p, (size_t)c * sz);
    if (!q) return NULL; *p = q; *cap = c;
  }
  void *e = (uint8_t *)*p + (size_t)(*n)++ * sz; memset(e, 0, sz); return e;
}
#define ADDER(T, fn, name) T *fn(XcapFixture *fx) { return grow((void **)&fx->name, &fx->n##name, &fx->cap_##name, sizeof(T)); }
ADDER(XcapPipe, xcapAddPipe, pipes)
ADDER(XcapBind, xcapAddBind, binds)
ADDER(XcapDispatch, xcapAddDispatch, dispatches)
ADDER(XcapDraw, xcapAddDraw, draws)
ADDER(ExecRaster, xcapAddRaster, rasters)
ADDER(XcapPage, xcapAddPage, pages)
ADDER(XcapTex, xcapAddTex, texs)
ADDER(XcapView, xcapAddView, views)
ADDER(XcapSub, xcapAddSub, subs)
ADDER(XcapRow, xcapAddRow, rows)
ADDER(XcapSampler, xcapAddSampler, samplers)
ADDER(XcapPixel, xcapAddPixel, pixels)

const XcapTex *xcapFindTex(const XcapFixture *fx, uint32_t h) { for (uint32_t i = 0; i < fx->ntexs; i++) if (fx->texs[i].handle == h) return &fx->texs[i]; return NULL; }
const XcapView *xcapFindView(const XcapFixture *fx, uint32_t h) { for (uint32_t i = 0; i < fx->nviews; i++) if (fx->views[i].handle == h) return &fx->views[i]; return NULL; }
static const XcapPipe *find_pipe(const XcapFixture *fx, uint32_t id) { for (uint32_t i = 0; i < fx->npipes; i++) if (fx->pipes[i].id == id) return &fx->pipes[i]; return NULL; }
static const XcapBind *find_bind(const XcapFixture *fx, uint32_t id) { for (uint32_t i = 0; i < fx->nbinds; i++) if (fx->binds[i].id == id) return &fx->binds[i]; return NULL; }
static int handle_known(const XcapFixture *fx, uint32_t h) { return xcapFindTex(fx, h) || xcapFindView(fx, h); }

static void blob_path(const char *dir, const XcapHash *h, char *out, size_t max) { char hex[65]; snprintf(out, max, "%s/blobs/%s", dir, xcapHashHex(h, hex)); }
XcapStatus xcapBlobPut(const char *dir, const void *p, size_t n, XcapHash *out, XcapErr *err) {
  xcapHashBytes(p, n, out);
  char path[1100], tmp[1200];
  snprintf(path, sizeof path, "%s/blobs", dir);
  if (mkdir(dir, 0755) && errno != EEXIST) return fail(err, XCAP_E_IO, "mkdir %s: %s", dir, strerror(errno));
  if (mkdir(path, 0755) && errno != EEXIST) return fail(err, XCAP_E_IO, "mkdir %s: %s", path, strerror(errno));
  blob_path(dir, out, path, sizeof path);
  struct stat st;
  if (!stat(path, &st) && (uint64_t)st.st_size == (uint64_t)n) return ok(err);
  snprintf(tmp, sizeof tmp, "%s.%d.tmp", path, (int)getpid());
  FILE *f = fopen(tmp, "wb");
  if (!f) return fail(err, XCAP_E_IO, "create %s: %s", tmp, strerror(errno));
  size_t w = n ? fwrite(p, 1, n, f) : 0;
  if (fclose(f) || w != n) { unlink(tmp); return fail(err, XCAP_E_IO, "write %s", tmp); }
  if (rename(tmp, path)) { unlink(tmp); return fail(err, XCAP_E_IO, "rename %s: %s", path, strerror(errno)); }
  return ok(err);
}
XcapStatus xcapBlobGet(const char *dir, const XcapHash *h, uint64_t expect_bytes, void **p, size_t *n, XcapErr *err) {
  char path[1100], hex[65]; blob_path(dir, h, path, sizeof path); *p = NULL; if (n) *n = 0;
  FILE *f = fopen(path, "rb");
  if (!f) return fail(err, XCAP_E_BLOB_MISSING, "blob %s", xcapHashHex(h, hex));
  fseeko(f, 0, SEEK_END); off_t k = ftello(f); fseeko(f, 0, SEEK_SET);
  if (k < 0) { fclose(f); return fail(err, XCAP_E_IO, "size of %s", path); }
  if (expect_bytes && (uint64_t)k != expect_bytes) { fclose(f); return fail(err, XCAP_E_BLOB_SIZE, "blob %s is %lld bytes, record says %llu", xcapHashHex(h, hex), (long long)k, (unsigned long long)expect_bytes); }
  uint8_t *b = malloc(k ? (size_t)k : 1);
  if (!b) { fclose(f); return fail(err, XCAP_E_NOMEM, "%lld bytes for blob", (long long)k); }
  size_t r = k ? fread(b, 1, (size_t)k, f) : 0; fclose(f);
  if (r != (size_t)k) { free(b); return fail(err, XCAP_E_IO, "read %s", path); }
  XcapHash got; xcapHashBytes(b, r, &got);
  if (memcmp(got.b, h->b, 32)) { free(b); return fail(err, XCAP_E_BLOB_HASH, "blob %s hashes to something else", xcapHashHex(h, hex)); }
  *p = b; if (n) *n = r; return ok(err);
}

static const char *const kStage[XCAP_STAGES] = {"compute", "geometry", "pixel"};
XcapStatus xcapValidate(const XcapFixture *fx, XcapErr *err) {
  if (fx->version != XCAP_VERSION) return fail(err, XCAP_E_VERSION, "version %u, this reader is %u", fx->version, XCAP_VERSION);
  if (fx->kind != XCAP_KIND_COMPUTE && fx->kind != XCAP_KIND_RASTER) return fail(err, XCAP_E_INCOMPLETE, "fixture kind %u", fx->kind);
  for (uint32_t i = 0; i < fx->npipes; i++) {
    const XcapPipe *p = &fx->pipes[i];
    if (find_pipe(fx, p->id) != p) return fail(err, XCAP_E_INCOMPLETE, "pipe id=%u appears twice", p->id);
    if (p->kind == XCAP_PIPE_COMPUTE) {
      if (xcapHashIsZero(&p->lib[XCAP_STAGE_COMPUTE]) || !p->lib_bytes[XCAP_STAGE_COMPUTE]) return fail(err, XCAP_E_INCOMPLETE, "pipe id=%u: no compute library", p->id);
    } else if (p->kind == XCAP_PIPE_RENDER) {
      if (xcapHashIsZero(&p->lib[XCAP_STAGE_GEOMETRY]) || !p->lib_bytes[XCAP_STAGE_GEOMETRY]) return fail(err, XCAP_E_INCOMPLETE, "pipe id=%u: no geometry library", p->id);
      if (p->targets > 8) return fail(err, XCAP_E_INCOMPLETE, "pipe id=%u: %u targets", p->id, p->targets);
    } else return fail(err, XCAP_E_INCOMPLETE, "pipe id=%u: kind %u", p->id, p->kind);
    for (int s = 0; s < XCAP_STAGES; s++) if (!xcapHashIsZero(&p->msl[s]) && xcapHashIsZero(&p->lib[s])) return fail(err, XCAP_E_INCOMPLETE, "pipe id=%u: MSL for %s without its library", p->id, kStage[s]);
  }
  for (uint32_t i = 0; i < fx->nbinds; i++) if (find_bind(fx, fx->binds[i].id) != &fx->binds[i]) return fail(err, XCAP_E_INCOMPLETE, "bind id=%u appears twice", fx->binds[i].id);
  if (fx->kind == XCAP_KIND_COMPUTE) {
    if (fx->ndispatches != 1) return fail(err, XCAP_E_INCOMPLETE, "a compute fixture has exactly one dispatch, this has %u", fx->ndispatches);
    if (fx->ndraws) return fail(err, XCAP_E_INCOMPLETE, "a compute fixture has no draws");
    const XcapDispatch *d = &fx->dispatches[0]; const XcapPipe *p = find_pipe(fx, d->pipe);
    if (!p) return fail(err, XCAP_E_INCOMPLETE, "dispatch: pipe id=%u not in the fixture", d->pipe);
    if (p->kind != XCAP_PIPE_COMPUTE) return fail(err, XCAP_E_INCOMPLETE, "dispatch: pipe id=%u is not compute", d->pipe);
    if (!find_bind(fx, d->bind)) return fail(err, XCAP_E_INCOMPLETE, "dispatch: bind id=%u not in the fixture", d->bind);
  } else {
    if (fx->ndispatches) return fail(err, XCAP_E_INCOMPLETE, "a raster fixture has no dispatches");
    if (fx->pass.draws != fx->ndraws || fx->pass.first_draw) return fail(err, XCAP_E_INCOMPLETE, "pass draws %u..+%u, fixture has %u draws", fx->pass.first_draw, fx->pass.draws, fx->ndraws);
    if (!fx->pass.width || !fx->pass.height) return fail(err, XCAP_E_INCOMPLETE, "pass size %ux%u", fx->pass.width, fx->pass.height);
    for (int k = 0; k < 10; k++) {
      const ExecTarget *t = k < 8 ? &fx->pass.color[k] : k == 8 ? &fx->pass.depth : &fx->pass.stencil;
      if (t->texture && !handle_known(fx, t->texture)) return fail(err, XCAP_E_INCOMPLETE, "pass target %d: texture %u not in the fixture", k, t->texture);
    }
    for (uint32_t i = 0; i < fx->ndraws; i++) {
      const XcapDraw *d = &fx->draws[i]; const XcapPipe *p = find_pipe(fx, d->pipe);
      if (!p) return fail(err, XCAP_E_INCOMPLETE, "draw %u: pipe id=%u not in the fixture", i, d->pipe);
      if (p->kind != XCAP_PIPE_RENDER) return fail(err, XCAP_E_INCOMPLETE, "draw %u: pipe id=%u is not a render pipeline", i, d->pipe);
      if (!find_bind(fx, d->bind)) return fail(err, XCAP_E_INCOMPLETE, "draw %u: bind id=%u not in the fixture", i, d->bind);
      if (d->d.raster >= fx->nrasters) return fail(err, XCAP_E_INCOMPLETE, "draw %u: raster %u of %u", i, d->d.raster, fx->nrasters);
    }
  }
  for (uint32_t i = 0; i < fx->npages; i++) {
    const XcapPage *g = &fx->pages[i];
    if (g->va % XCAP_PAGE) return fail(err, XCAP_E_INCOMPLETE, "page va=0x%llx is not 64 KiB aligned", (unsigned long long)g->va);
    if (xcapHashIsZero(&g->pre)) return fail(err, XCAP_E_INCOMPLETE, "page va=0x%llx has no contents", (unsigned long long)g->va);
    if (i && fx->pages[i - 1].va >= g->va) return fail(err, XCAP_E_INCOMPLETE, "page va=0x%llx is out of order or repeated", (unsigned long long)g->va);
  }
  for (uint32_t i = 0; i < fx->ntexs; i++) {
    const XcapTex *t = &fx->texs[i];
    if (!t->handle || xcapFindTex(fx, t->handle) != t || xcapFindView(fx, t->handle)) return fail(err, XCAP_E_INCOMPLETE, "texture handle %u is zero or repeated", t->handle);
    if (!t->width || !t->height || !t->levels) return fail(err, XCAP_E_INCOMPLETE, "texture %u: size %ux%u levels %u", t->handle, t->width, t->height, t->levels);
    if (!(t->flags & XCAP_TEX_LAZY)) {
      int have_sub = 0;
      for (uint32_t j = 0; j < fx->nsubs; j++) if (fx->subs[j].handle == t->handle) { have_sub = 1; break; }
      if (!have_sub) return fail(err, XCAP_E_INCOMPLETE, "non-lazy texture %u has no captured subresources", t->handle);
    }
  }
  for (uint32_t i = 0; i < fx->nviews; i++) {
    const XcapView *v = &fx->views[i];
    if (!v->handle || xcapFindView(fx, v->handle) != v) return fail(err, XCAP_E_INCOMPLETE, "view handle %u is zero or repeated", v->handle);
    const XcapTex *t = xcapFindTex(fx, v->parent);
    if (!t) return fail(err, XCAP_E_INCOMPLETE, "view %u: parent texture %u not in the fixture", v->handle, v->parent);
  }
  for (uint32_t i = 0; i < fx->nsubs; i++) {
    const XcapSub *s = &fx->subs[i]; const XcapTex *t = xcapFindTex(fx, s->handle);
    if (!t) return fail(err, XCAP_E_INCOMPLETE, "subresource %u: texture %u not in the fixture", i, s->handle);
    if (s->level >= t->levels || s->slice >= (t->type == 7 ? (t->depth ? t->depth : 1) : (t->slices ? t->slices : 1))) return fail(err, XCAP_E_INCOMPLETE, "subresource %u: level %u slice %u outside texture %u", i, s->level, s->slice, s->handle);
    if (xcapHashIsZero(&s->pre) || !s->bytes) return fail(err, XCAP_E_INCOMPLETE, "subresource %u (texture %u level %u slice %u) has no contents", i, s->handle, s->level, s->slice);
    if (s->cmp > XCAP_CMP_NONE) return fail(err, XCAP_E_INCOMPLETE, "subresource %u: comparison %u", i, s->cmp);
    if (s->plane > 2) return fail(err, XCAP_E_INCOMPLETE, "subresource %u: plane %u", i, s->plane);
    for (uint32_t j = 0; j < i; j++) if (fx->subs[j].handle == s->handle && fx->subs[j].level == s->level && fx->subs[j].slice == s->slice && fx->subs[j].plane == s->plane)
      return fail(err, XCAP_E_INCOMPLETE, "subresource texture %u level %u slice %u plane %u appears twice", s->handle, s->level, s->slice, s->plane);
  }
  for (uint32_t i = 0; i < fx->nrows; i++) {
    const XcapRow *r = &fx->rows[i];
    if (!r->row || r->row >= fx->view_rows) return fail(err, XCAP_E_INCOMPLETE, "row %u outside 1..%u", r->row, fx->view_rows);
    if ((r->read && !handle_known(fx, r->read)) || (r->write && !handle_known(fx, r->write)) || (!r->read && !r->write))
      return fail(err, XCAP_E_INCOMPLETE, "row %u: textures %u/%u not in the fixture", r->row, r->read, r->write);
  }
  for (uint32_t i = 0; i < fx->nsamplers; i++) if (!fx->samplers[i].row || fx->samplers[i].row >= fx->sampler_rows) return fail(err, XCAP_E_INCOMPLETE, "sampler row %u outside 1..%u", fx->samplers[i].row, fx->sampler_rows);
  for (uint32_t i = 0; i < fx->npixels; i++) {
    const XcapPixel *p = &fx->pixels[i];
    if (fx->kind != XCAP_KIND_RASTER || p->x >= fx->pass.width || p->y >= fx->pass.height) return fail(err, XCAP_E_INCOMPLETE, "pixel %u (%u,%u) outside the pass", i, p->x, p->y);
    if ((p->flags & XCAP_PIXEL_HAS_GEOM) && p->draw >= fx->ndraws) return fail(err, XCAP_E_INCOMPLETE, "pixel %u: draw %u of %u", i, p->draw, fx->ndraws);
    if (!(p->flags & (XCAP_PIXEL_UNCHANGED | XCAP_PIXEL_HAS_GEOM | XCAP_PIXEL_RAW_SAMPLE)) && p->draw >= fx->ndraws)
      return fail(err, XCAP_E_INCOMPLETE, "pixel %u: draw %u of %u", i, p->draw, fx->ndraws);
  }
  return ok(err);
}

typedef struct { char *b; size_t n, cap; int oom; } Buf;
static void bput(Buf *o, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void bput(Buf *o, const char *fmt, ...) {
  for (;;) {
    va_list ap; va_start(ap, fmt);
    int k = vsnprintf(o->b ? o->b + o->n : NULL, o->b ? o->cap - o->n : 0, fmt, ap);
    va_end(ap);
    if (k < 0) { o->oom = 1; return; }
    if (o->b && o->n + (size_t)k < o->cap) { o->n += (size_t)k; return; }
    size_t c = o->cap ? o->cap * 2 : 4096; while (c < o->n + (size_t)k + 1) c *= 2;
    char *q = realloc(o->b, c); if (!q) { o->oom = 1; return; } o->b = q; o->cap = c;
  }
}
static void bhash(Buf *o, const char *key, const XcapHash *h) { char hex[65]; bput(o, " %s=%s", key, xcapHashIsZero(h) ? "-" : xcapHashHex(h, hex)); }
static void blist(Buf *o, const char *key, const uint32_t *v, int n) { bput(o, " %s=", key); for (int i = 0; i < n; i++) bput(o, i ? ",%u" : "%u", v[i]); }
static void blist8(Buf *o, const char *key, const uint8_t *v, int n) { bput(o, " %s=", key); for (int i = 0; i < n; i++) bput(o, i ? ",%u" : "%u", v[i]); }
static uint32_t fbits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static float bitsf(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static void bflist(Buf *o, const char *key, const float *v, int n) { bput(o, " %s=", key); for (int i = 0; i < n; i++) bput(o, i ? ",0x%08x" : "0x%08x", fbits(v[i])); }

XcapStatus xcapWrite(const char *dir, const XcapFixture *fx, XcapErr *err) {
  XcapStatus st = xcapValidate(fx, err); if (st) return st;
  for (const char *c = fx->source; *c; c++) if (*c == '\n' || *c == '\r') return fail(err, XCAP_E_SYNTAX, "source text has a line break");
  Buf o = {0};
  bput(&o, "xcap version=%u\n", fx->version);
  bput(&o, "fixture kind=%s synthetic=%u view_rows=%u sampler_rows=%u queue=%llu submission=%llu frame=%llu op=%u\n",
       fx->kind == XCAP_KIND_COMPUTE ? "compute" : "raster", fx->synthetic, fx->view_rows, fx->sampler_rows,
       (unsigned long long)fx->queue, (unsigned long long)fx->submission, (unsigned long long)fx->frame, fx->op);
  bput(&o, "source %s\n", fx->source);
  for (uint32_t i = 0; i < fx->npipes; i++) {
    const XcapPipe *p = &fx->pipes[i]; char kh[65];
    xcapHashHex((const XcapHash *)p->key, kh);
    bput(&o, "pipe id=%u kind=%s simd=%u mesh=%u targets=%u depth_format=%u samples=%u strip_cut=%u key=%s", p->id, p->kind == XCAP_PIPE_COMPUTE ? "compute" : "render",
         p->simd, p->mesh, p->targets, p->depth_format, p->samples, p->strip_cut, kh);
    blist(&o, "group", p->group, 3); blist(&o, "guest_group", p->guest_group, 3); blist(&o, "format", p->format, 8); blist(&o, "write_mask", p->write_mask, 8);
    blist8(&o, "depth", p->depth, 8); blist8(&o, "stencil_front", p->stencil_front, 4); blist8(&o, "stencil_back", p->stencil_back, 4);
    for (int k = 0; k < 8; k++) blist8(&o, (const char *[]){"blend0", "blend1", "blend2", "blend3", "blend4", "blend5", "blend6", "blend7"}[k], p->blend[k], 8);
    bput(&o, "\n");
    for (int s = 0; s < XCAP_STAGES; s++) {
      if (!xcapHashIsZero(&p->lib[s])) { bput(&o, "lib pipe=%u stage=%s bytes=%llu", p->id, kStage[s], (unsigned long long)p->lib_bytes[s]); bhash(&o, "blob", &p->lib[s]); bput(&o, "\n"); }
      if (!xcapHashIsZero(&p->msl[s])) { bput(&o, "msl pipe=%u stage=%s bytes=%llu fm=%u", p->id, kStage[s], (unsigned long long)p->msl_bytes[s], p->msl_fm[s]); bhash(&o, "blob", &p->msl[s]); bput(&o, "\n"); }
    }
  }
  for (uint32_t i = 0; i < fx->nbinds; i++) {
    const XcapBind *b = &fx->binds[i];
    bput(&o, "bind id=%u view_heap=0x%llx sampler_heap=0x%llx nviews=%u nsamplers=%u\n", b->id, (unsigned long long)b->view_heap, (unsigned long long)b->sampler_heap, b->nviews, b->nsamplers);
    for (int s = 0; s < XCAP_STAGES; s++) if (!xcapHashIsZero(&b->user[s])) { bput(&o, "user bind=%u stage=%s words=%u", b->id, kStage[s], b->user_words[s]); bhash(&o, "blob", &b->user[s]); bput(&o, "\n"); }
  }
  for (uint32_t i = 0; i < fx->ndispatches; i++) {
    const XcapDispatch *d = &fx->dispatches[i];
    bput(&o, "dispatch pipe=%u bind=%u flags=0x%x args_va=0x%llx args_stride=%u args_max=%u", d->pipe, d->bind, d->d.flags, (unsigned long long)d->d.args_va, d->d.args_stride, d->d.args_max);
    blist(&o, "count", d->d.count, 3); blist(&o, "launch", d->d.launch, 2); bput(&o, "\n");
  }
  if (fx->kind == XCAP_KIND_RASTER) {
    bput(&o, "pass width=%u height=%u layers=%u draws=%u\n", fx->pass.width, fx->pass.height, fx->pass.layers, fx->pass.draws);
    for (int k = 0; k < 10; k++) {
      const ExecTarget *t = k < 8 ? &fx->pass.color[k] : k == 8 ? &fx->pass.depth : &fx->pass.stencil;
      if (!t->texture) continue;
      bput(&o, "target slot=%d texture=%u level=%u slice=%u load=%u discard_after=%u read_only=%u", k, t->texture, t->level, t->slice, t->load, t->discard_after, t->read_only);
      bflist(&o, "clear", t->clear, 4); bput(&o, "\n");
    }
  }
  for (uint32_t i = 0; i < fx->nrasters; i++) {
    const ExecRaster *r = &fx->rasters[i];
    bput(&o, "raster id=%u", i); bflist(&o, "viewport", r->viewport, 6); blist(&o, "scissor", (const uint32_t *)r->scissor, 4);
    bput(&o, " depth_bias=0x%08x depth_bias_slope=0x%08x depth_bias_clamp=0x%08x", fbits(r->depth_bias), fbits(r->depth_bias_slope), fbits(r->depth_bias_clamp));
    bflist(&o, "blend", r->blend, 4); bflist(&o, "depth_bounds", r->depth_bounds, 2);
    bput(&o, " stencil_ref_front=%u stencil_ref_back=%u cull=%u front_ccw=%u depth_clip=%u topology=%u shading_rate=%u,%u\n", r->stencil_ref_front, r->stencil_ref_back,
         r->cull, r->front_ccw, r->depth_clip, r->topology, r->shading_rate[0], r->shading_rate[1]);
  }
  for (uint32_t i = 0; i < fx->ndraws; i++) {
    const XcapDraw *d = &fx->draws[i]; const ExecDraw *x = &d->d;
    bput(&o, "draw pipe=%u bind=%u raster=%u flags=0x%x instances=%u first=%u base_vertex=%u base_instance=%u index_va=0x%llx index_bytes=%u query=%u args_va=0x%llx args_stride=%u args_max=%u count_va=0x%llx",
         d->pipe, d->bind, x->raster, x->flags, x->instances, x->first, x->base_vertex, x->base_instance, (unsigned long long)x->index_va, x->index_bytes, x->query,
         (unsigned long long)x->args_va, x->args_stride, x->args_max, (unsigned long long)x->count_va);
    blist(&o, "count", x->count, 3); bput(&o, "\n");
  }
  for (uint32_t i = 0; i < fx->ntexs; i++) {
    const XcapTex *t = &fx->texs[i];
    bput(&o, "tex handle=%u format=%u type=%u width=%u height=%u depth=%u levels=%u slices=%u samples=%u usage=%u flags=%u\n", t->handle, t->format, t->type, t->width, t->height, t->depth, t->levels, t->slices, t->samples, t->usage, t->flags);
  }
  for (uint32_t i = 0; i < fx->nviews; i++) {
    const XcapView *v = &fx->views[i];
    bput(&o, "view handle=%u parent=%u format=%u type=%u level=%u levels=%u slice=%u slices=%u\n", v->handle, v->parent, v->format, v->type, v->level, v->levels, v->slice, v->slices);
  }
  for (uint32_t i = 0; i < fx->nsubs; i++) {
    const XcapSub *s = &fx->subs[i];
    bput(&o, "sub handle=%u level=%u slice=%u plane=%u width=%u height=%u depth=%u bytes=%llu row_bytes=%llu cmp=%s tol=%u", s->handle, s->level, s->slice, s->plane, s->width, s->height, s->depth,
         (unsigned long long)s->bytes, (unsigned long long)s->row_bytes, s->cmp == XCAP_CMP_EXACT ? "exact" : s->cmp == XCAP_CMP_TOL ? "tol" : "none", s->tol);
    bhash(&o, "pre", &s->pre); bhash(&o, "post", &s->post); bput(&o, "\n");
  }
  for (uint32_t i = 0; i < fx->nrows; i++) {
    const XcapRow *r = &fx->rows[i];
    bput(&o, "row row=%u generation=%u read=%u write=%u word1=0x%x word3=0x%x\n", r->row, r->generation, r->read, r->write, r->word1, r->word3);
  }
  for (uint32_t i = 0; i < fx->nsamplers; i++) { bput(&o, "sampler row=%u", fx->samplers[i].row); blist(&o, "w", fx->samplers[i].w, 4); bput(&o, "\n"); }
  for (uint32_t i = 0; i < fx->npages; i++) {
    const XcapPage *g = &fx->pages[i];
    bput(&o, "page va=0x%llx backing=%u", (unsigned long long)g->va, g->backing); bhash(&o, "pre", &g->pre); bhash(&o, "post", &g->post); bput(&o, "\n");
  }
  for (uint32_t i = 0; i < fx->npixels; i++) {
    const XcapPixel *p = &fx->pixels[i];
    bput(&o, "pixel x=%u y=%u sample=%u draw=%u prim=%u front=%u flags=0x%x", p->x, p->y, p->sample, p->draw, p->prim, p->front, p->flags); bflist(&o, "bary", p->bary, 2); bput(&o, "\n");
  }
  if (o.oom) { free(o.b); return fail(err, XCAP_E_NOMEM, "manifest"); }
  XcapHash h; char hex[65]; xcapHashBytes(o.b, o.n, &h);
  bput(&o, "end sha256=%s\n", xcapHashHex(&h, hex));
  if (o.oom) { free(o.b); return fail(err, XCAP_E_NOMEM, "manifest"); }
  char path[1100], tmp[1200];
  if (mkdir(dir, 0755) && errno != EEXIST) { free(o.b); return fail(err, XCAP_E_IO, "mkdir %s: %s", dir, strerror(errno)); }
  snprintf(path, sizeof path, "%s/manifest.txt", dir); snprintf(tmp, sizeof tmp, "%s.%d.tmp", path, (int)getpid());
  FILE *f = fopen(tmp, "wb");
  if (!f) { free(o.b); return fail(err, XCAP_E_IO, "create %s: %s", tmp, strerror(errno)); }
  size_t w = fwrite(o.b, 1, o.n, f); free(o.b);
  if (fclose(f) || w != o.n) { unlink(tmp); return fail(err, XCAP_E_IO, "write %s", tmp); }
  if (rename(tmp, path)) { unlink(tmp); return fail(err, XCAP_E_IO, "rename %s", path); }
  return ok(err);
}

typedef struct { const char *k, *v; size_t kn, vn; } Kv;
typedef struct { Kv kv[48]; int n; uint32_t line; const char *type; size_t tn; } Rec;
static const Kv *kv_find(const Rec *r, const char *k) { size_t n = strlen(k); for (int i = 0; i < r->n; i++) if (r->kv[i].kn == n && !memcmp(r->kv[i].k, k, n)) return &r->kv[i]; return NULL; }
static int parse_u64(const char *s, size_t n, uint64_t *out) {
  char b[40]; if (!n || n >= sizeof b) return 0; memcpy(b, s, n); b[n] = 0;
  char *e; errno = 0; unsigned long long v = strtoull(b, &e, 0); if (errno || *e || b[0] == '-') return 0; *out = v; return 1;
}
#define REQ(r, key) ({ const Kv *kv_ = kv_find(r, key); if (!kv_) return fail(err, XCAP_E_SYNTAX, "line %u (%.*s): no %s=", (r)->line, (int)(r)->tn, (r)->type, key); kv_; })
static XcapStatus get_u64(const Rec *r, const char *key, uint64_t *out, XcapErr *err) {
  const Kv *kv = REQ(r, key);
  if (!parse_u64(kv->v, kv->vn, out)) return fail(err, XCAP_E_SYNTAX, "line %u: %s=%.*s is not a number", r->line, key, (int)kv->vn, kv->v);
  return XCAP_OK;
}
static XcapStatus get_u32(const Rec *r, const char *key, uint32_t *out, XcapErr *err) {
  uint64_t v; XcapStatus s = get_u64(r, key, &v, err); if (s) return s;
  if (v > 0xffffffffull) return fail(err, XCAP_E_SYNTAX, "line %u: %s=%llu does not fit 32 bits", r->line, key, (unsigned long long)v);
  *out = (uint32_t)v; return XCAP_OK;
}
static XcapStatus get_list(const Rec *r, const char *key, uint32_t *out, int n, uint32_t maxv, XcapErr *err) {
  const Kv *kv = REQ(r, key); const char *s = kv->v, *end = kv->v + kv->vn;
  for (int i = 0; i < n; i++) {
    const char *c = s; while (c < end && *c != ',') c++;
    uint64_t v; if (!parse_u64(s, (size_t)(c - s), &v) || v > maxv) return fail(err, XCAP_E_SYNTAX, "line %u: %s item %d", r->line, key, i);
    out[i] = (uint32_t)v;
    if (i + 1 < n) { if (c >= end) return fail(err, XCAP_E_SYNTAX, "line %u: %s has fewer than %d items", r->line, key, n); s = c + 1; }
    else if (c != end) return fail(err, XCAP_E_SYNTAX, "line %u: %s has more than %d items", r->line, key, n);
  }
  return XCAP_OK;
}
static XcapStatus get_list8(const Rec *r, const char *key, uint8_t *out, int n, XcapErr *err) {
  uint32_t v[8]; XcapStatus s = get_list(r, key, v, n, 255, err); if (s) return s; for (int i = 0; i < n; i++) out[i] = (uint8_t)v[i]; return XCAP_OK;
}
static XcapStatus get_flist(const Rec *r, const char *key, float *out, int n, XcapErr *err) {
  uint32_t v[8]; XcapStatus s = get_list(r, key, v, n, 0xffffffffu, err); if (s) return s; for (int i = 0; i < n; i++) out[i] = bitsf(v[i]); return XCAP_OK;
}
static XcapStatus get_hash(const Rec *r, const char *key, XcapHash *out, int required, XcapErr *err) {
  const Kv *kv = REQ(r, key);
  if (kv->vn == 1 && kv->v[0] == '-') { if (required) return fail(err, XCAP_E_SYNTAX, "line %u: %s is required", r->line, key); memset(out, 0, sizeof *out); return XCAP_OK; }
  if (!unhex(kv->v, kv->vn, out)) return fail(err, XCAP_E_SYNTAX, "line %u: %s is not a SHA-256", r->line, key);
  return XCAP_OK;
}
static int stage_of(const Kv *kv) { for (int s = 0; s < XCAP_STAGES; s++) if (kv->vn == strlen(kStage[s]) && !memcmp(kv->v, kStage[s], kv->vn)) return s; return -1; }
static int is(const Rec *r, const char *t) { return r->tn == strlen(t) && !memcmp(r->type, t, r->tn); }
static int veq(const Kv *kv, const char *s) { return kv->vn == strlen(s) && !memcmp(kv->v, s, kv->vn); }

#define TRY(x) do { XcapStatus s_ = (x); if (s_) return s_; } while (0)
static XcapStatus parse_rec(XcapFixture *fx, const Rec *r, XcapErr *err) {
  uint32_t v32;
  if (is(r, "fixture")) {
    const Kv *k = REQ(r, "kind"); fx->kind = veq(k, "compute") ? XCAP_KIND_COMPUTE : veq(k, "raster") ? XCAP_KIND_RASTER : 0;
    if (!fx->kind) return fail(err, XCAP_E_SYNTAX, "line %u: kind=%.*s", r->line, (int)k->vn, k->v);
    TRY(get_u32(r, "synthetic", &fx->synthetic, err)); TRY(get_u32(r, "view_rows", &fx->view_rows, err)); TRY(get_u32(r, "sampler_rows", &fx->sampler_rows, err));
    TRY(get_u64(r, "queue", &fx->queue, err)); TRY(get_u64(r, "submission", &fx->submission, err)); TRY(get_u64(r, "frame", &fx->frame, err)); TRY(get_u32(r, "op", &fx->op, err));
  } else if (is(r, "pipe")) {
    XcapPipe *p = xcapAddPipe(fx); if (!p) return fail(err, XCAP_E_NOMEM, "pipe");
    TRY(get_u32(r, "id", &p->id, err));
    const Kv *k = REQ(r, "kind"); p->kind = veq(k, "compute") ? XCAP_PIPE_COMPUTE : veq(k, "render") ? XCAP_PIPE_RENDER : 0;
    if (!p->kind) return fail(err, XCAP_E_SYNTAX, "line %u: pipe kind", r->line);
    TRY(get_u32(r, "simd", &p->simd, err)); TRY(get_u32(r, "mesh", &p->mesh, err)); TRY(get_u32(r, "targets", &p->targets, err));
    TRY(get_u32(r, "depth_format", &p->depth_format, err)); TRY(get_u32(r, "samples", &p->samples, err)); TRY(get_u32(r, "strip_cut", &p->strip_cut, err));
    XcapHash kh; TRY(get_hash(r, "key", &kh, 0, err)); memcpy(p->key, kh.b, 32);
    TRY(get_list(r, "group", p->group, 3, 0xffffffffu, err)); TRY(get_list(r, "guest_group", p->guest_group, 3, 0xffffffffu, err));
    TRY(get_list(r, "format", p->format, 8, 0xffffffffu, err)); TRY(get_list(r, "write_mask", p->write_mask, 8, 0xffffffffu, err));
    TRY(get_list8(r, "depth", p->depth, 8, err)); TRY(get_list8(r, "stencil_front", p->stencil_front, 4, err)); TRY(get_list8(r, "stencil_back", p->stencil_back, 4, err));
    for (int b = 0; b < 8; b++) { char key[8]; snprintf(key, sizeof key, "blend%d", b); TRY(get_list8(r, key, p->blend[b], 8, err)); }
  } else if (is(r, "lib") || is(r, "msl")) {
    TRY(get_u32(r, "pipe", &v32, err));
    XcapPipe *p = NULL; for (uint32_t i = 0; i < fx->npipes; i++) if (fx->pipes[i].id == v32) p = &fx->pipes[i];
    if (!p) return fail(err, XCAP_E_INCOMPLETE, "line %u: pipe %u not declared before it", r->line, v32);
    int s = stage_of(REQ(r, "stage")); if (s < 0) return fail(err, XCAP_E_SYNTAX, "line %u: stage", r->line);
    if (is(r, "lib")) { TRY(get_u64(r, "bytes", &p->lib_bytes[s], err)); TRY(get_hash(r, "blob", &p->lib[s], 1, err)); }
    else { TRY(get_u64(r, "bytes", &p->msl_bytes[s], err)); TRY(get_u32(r, "fm", &p->msl_fm[s], err)); TRY(get_hash(r, "blob", &p->msl[s], 1, err)); }
  } else if (is(r, "bind")) {
    XcapBind *b = xcapAddBind(fx); if (!b) return fail(err, XCAP_E_NOMEM, "bind");
    TRY(get_u32(r, "id", &b->id, err)); TRY(get_u64(r, "view_heap", &b->view_heap, err)); TRY(get_u64(r, "sampler_heap", &b->sampler_heap, err));
    TRY(get_u32(r, "nviews", &b->nviews, err)); TRY(get_u32(r, "nsamplers", &b->nsamplers, err));
  } else if (is(r, "user")) {
    TRY(get_u32(r, "bind", &v32, err));
    XcapBind *b = NULL; for (uint32_t i = 0; i < fx->nbinds; i++) if (fx->binds[i].id == v32) b = &fx->binds[i];
    if (!b) return fail(err, XCAP_E_INCOMPLETE, "line %u: bind %u not declared before it", r->line, v32);
    int s = stage_of(REQ(r, "stage")); if (s < 0) return fail(err, XCAP_E_SYNTAX, "line %u: stage", r->line);
    TRY(get_u32(r, "words", &b->user_words[s], err)); TRY(get_hash(r, "blob", &b->user[s], 1, err));
  } else if (is(r, "dispatch")) {
    XcapDispatch *d = xcapAddDispatch(fx); if (!d) return fail(err, XCAP_E_NOMEM, "dispatch");
    TRY(get_u32(r, "pipe", &d->pipe, err)); TRY(get_u32(r, "bind", &d->bind, err)); TRY(get_u32(r, "flags", &d->d.flags, err));
    TRY(get_u64(r, "args_va", &d->d.args_va, err)); TRY(get_u32(r, "args_stride", &d->d.args_stride, err)); TRY(get_u32(r, "args_max", &d->d.args_max, err));
    TRY(get_list(r, "count", d->d.count, 3, 0xffffffffu, err)); TRY(get_list(r, "launch", d->d.launch, 2, 0xffffffffu, err));
  } else if (is(r, "pass")) {
    TRY(get_u32(r, "width", &fx->pass.width, err)); TRY(get_u32(r, "height", &fx->pass.height, err)); TRY(get_u32(r, "layers", &fx->pass.layers, err)); TRY(get_u32(r, "draws", &fx->pass.draws, err));
  } else if (is(r, "target")) {
    uint32_t slot, l, s, load, da, ro; TRY(get_u32(r, "slot", &slot, err)); if (slot > 9) return fail(err, XCAP_E_SYNTAX, "line %u: slot %u", r->line, slot);
    ExecTarget *t = slot < 8 ? &fx->pass.color[slot] : slot == 8 ? &fx->pass.depth : &fx->pass.stencil;
    TRY(get_u32(r, "texture", &t->texture, err)); TRY(get_u32(r, "level", &l, err)); TRY(get_u32(r, "slice", &s, err)); TRY(get_u32(r, "load", &load, err));
    TRY(get_u32(r, "discard_after", &da, err)); TRY(get_u32(r, "read_only", &ro, err)); TRY(get_flist(r, "clear", t->clear, 4, err));
    if (l > 0xffff || s > 0xffff || load > 255 || da > 255 || ro > 255) return fail(err, XCAP_E_SYNTAX, "line %u: target field range", r->line);
    t->level = (uint16_t)l; t->slice = (uint16_t)s; t->load = (uint8_t)load; t->discard_after = (uint8_t)da; t->read_only = (uint8_t)ro;
  } else if (is(r, "raster")) {
    ExecRaster *x = xcapAddRaster(fx); if (!x) return fail(err, XCAP_E_NOMEM, "raster");
    TRY(get_u32(r, "id", &v32, err)); if (v32 != fx->nrasters - 1) return fail(err, XCAP_E_SYNTAX, "line %u: raster id %u out of order", r->line, v32);
    TRY(get_flist(r, "viewport", x->viewport, 6, err)); TRY(get_list(r, "scissor", (uint32_t *)x->scissor, 4, 0xffffffffu, err));
    uint32_t u; TRY(get_u32(r, "depth_bias", &u, err)); x->depth_bias = bitsf(u); TRY(get_u32(r, "depth_bias_slope", &u, err)); x->depth_bias_slope = bitsf(u);
    TRY(get_u32(r, "depth_bias_clamp", &u, err)); x->depth_bias_clamp = bitsf(u);
    TRY(get_flist(r, "blend", x->blend, 4, err)); TRY(get_flist(r, "depth_bounds", x->depth_bounds, 2, err));
    TRY(get_u32(r, "stencil_ref_front", &x->stencil_ref_front, err)); TRY(get_u32(r, "stencil_ref_back", &x->stencil_ref_back, err));
    uint32_t c[4]; TRY(get_u32(r, "cull", &c[0], err)); TRY(get_u32(r, "front_ccw", &c[1], err)); TRY(get_u32(r, "depth_clip", &c[2], err)); TRY(get_u32(r, "topology", &c[3], err));
    for (int i = 0; i < 4; i++) if (c[i] > 255) return fail(err, XCAP_E_SYNTAX, "line %u: raster byte field", r->line);
    x->cull = (uint8_t)c[0]; x->front_ccw = (uint8_t)c[1]; x->depth_clip = (uint8_t)c[2]; x->topology = (uint8_t)c[3];
    uint32_t sr[2]; TRY(get_list(r, "shading_rate", sr, 2, 0xffff, err)); x->shading_rate[0] = (uint16_t)sr[0]; x->shading_rate[1] = (uint16_t)sr[1];
  } else if (is(r, "draw")) {
    XcapDraw *d = xcapAddDraw(fx); if (!d) return fail(err, XCAP_E_NOMEM, "draw"); ExecDraw *x = &d->d;
    TRY(get_u32(r, "pipe", &d->pipe, err)); TRY(get_u32(r, "bind", &d->bind, err)); TRY(get_u32(r, "raster", &x->raster, err)); TRY(get_u32(r, "flags", &x->flags, err));
    TRY(get_u32(r, "instances", &x->instances, err)); TRY(get_u32(r, "first", &x->first, err)); TRY(get_u32(r, "base_vertex", &x->base_vertex, err));
    TRY(get_u32(r, "base_instance", &x->base_instance, err)); TRY(get_u64(r, "index_va", &x->index_va, err)); TRY(get_u32(r, "index_bytes", &x->index_bytes, err));
    TRY(get_u32(r, "query", &x->query, err)); TRY(get_u64(r, "args_va", &x->args_va, err)); TRY(get_u32(r, "args_stride", &x->args_stride, err));
    TRY(get_u32(r, "args_max", &x->args_max, err)); TRY(get_u64(r, "count_va", &x->count_va, err)); TRY(get_list(r, "count", x->count, 3, 0xffffffffu, err));
  } else if (is(r, "tex")) {
    XcapTex *t = xcapAddTex(fx); if (!t) return fail(err, XCAP_E_NOMEM, "tex");
    TRY(get_u32(r, "handle", &t->handle, err)); TRY(get_u32(r, "format", &t->format, err)); TRY(get_u32(r, "type", &t->type, err)); TRY(get_u32(r, "width", &t->width, err));
    TRY(get_u32(r, "height", &t->height, err)); TRY(get_u32(r, "depth", &t->depth, err)); TRY(get_u32(r, "levels", &t->levels, err)); TRY(get_u32(r, "slices", &t->slices, err));
    TRY(get_u32(r, "samples", &t->samples, err)); TRY(get_u32(r, "usage", &t->usage, err)); TRY(get_u32(r, "flags", &t->flags, err));
  } else if (is(r, "view")) {
    XcapView *v = xcapAddView(fx); if (!v) return fail(err, XCAP_E_NOMEM, "view");
    TRY(get_u32(r, "handle", &v->handle, err)); TRY(get_u32(r, "parent", &v->parent, err)); TRY(get_u32(r, "format", &v->format, err)); TRY(get_u32(r, "type", &v->type, err));
    TRY(get_u32(r, "level", &v->level, err)); TRY(get_u32(r, "levels", &v->levels, err)); TRY(get_u32(r, "slice", &v->slice, err)); TRY(get_u32(r, "slices", &v->slices, err));
  } else if (is(r, "sub")) {
    XcapSub *s = xcapAddSub(fx); if (!s) return fail(err, XCAP_E_NOMEM, "sub");
    TRY(get_u32(r, "handle", &s->handle, err)); TRY(get_u32(r, "level", &s->level, err)); TRY(get_u32(r, "slice", &s->slice, err)); TRY(get_u32(r, "plane", &s->plane, err)); TRY(get_u32(r, "width", &s->width, err));
    TRY(get_u32(r, "height", &s->height, err)); TRY(get_u32(r, "depth", &s->depth, err)); TRY(get_u64(r, "bytes", &s->bytes, err)); TRY(get_u64(r, "row_bytes", &s->row_bytes, err));
    const Kv *c = REQ(r, "cmp"); s->cmp = veq(c, "exact") ? XCAP_CMP_EXACT : veq(c, "tol") ? XCAP_CMP_TOL : veq(c, "none") ? XCAP_CMP_NONE : 99;
    if (s->cmp == 99) return fail(err, XCAP_E_SYNTAX, "line %u: cmp=%.*s", r->line, (int)c->vn, c->v);
    TRY(get_u32(r, "tol", &s->tol, err)); TRY(get_hash(r, "pre", &s->pre, 1, err)); TRY(get_hash(r, "post", &s->post, 0, err));
  } else if (is(r, "row")) {
    XcapRow *x = xcapAddRow(fx); if (!x) return fail(err, XCAP_E_NOMEM, "row");
    TRY(get_u32(r, "row", &x->row, err)); TRY(get_u32(r, "generation", &x->generation, err)); TRY(get_u32(r, "read", &x->read, err)); TRY(get_u32(r, "write", &x->write, err));
    TRY(get_u32(r, "word1", &x->word1, err)); TRY(get_u32(r, "word3", &x->word3, err));
  } else if (is(r, "sampler")) {
    XcapSampler *x = xcapAddSampler(fx); if (!x) return fail(err, XCAP_E_NOMEM, "sampler");
    TRY(get_u32(r, "row", &x->row, err)); TRY(get_list(r, "w", x->w, 4, 0xffffffffu, err));
  } else if (is(r, "page")) {
    XcapPage *g = xcapAddPage(fx); if (!g) return fail(err, XCAP_E_NOMEM, "page");
    TRY(get_u64(r, "va", &g->va, err));
    if (kv_find(r, "backing")) TRY(get_u32(r, "backing", &g->backing, err));
    TRY(get_hash(r, "pre", &g->pre, 1, err)); TRY(get_hash(r, "post", &g->post, 0, err));
  } else if (is(r, "pixel")) {
    XcapPixel *p = xcapAddPixel(fx); if (!p) return fail(err, XCAP_E_NOMEM, "pixel");
    TRY(get_u32(r, "x", &p->x, err)); TRY(get_u32(r, "y", &p->y, err)); TRY(get_u32(r, "sample", &p->sample, err)); TRY(get_u32(r, "draw", &p->draw, err));
    TRY(get_u32(r, "prim", &p->prim, err)); TRY(get_u32(r, "front", &p->front, err)); TRY(get_u32(r, "flags", &p->flags, err)); TRY(get_flist(r, "bary", p->bary, 2, err));
  } else {
    return fail(err, XCAP_E_SYNTAX, "line %u: unknown record %.*s", r->line, (int)r->tn, r->type);
  }
  return XCAP_OK;
}

XcapStatus xcapRead(const char *dir, XcapFixture *fx, XcapErr *err) {
  xcapInit(fx); fx->version = 0;
  snprintf(fx->dir, sizeof fx->dir, "%s", dir);
  char path[1100]; snprintf(path, sizeof path, "%s/manifest.txt", dir);
  FILE *f = fopen(path, "rb");
  if (!f) return fail(err, errno == ENOENT ? XCAP_E_NO_MANIFEST : XCAP_E_IO, "%s: %s", path, strerror(errno));
  fseeko(f, 0, SEEK_END); off_t k = ftello(f); fseeko(f, 0, SEEK_SET);
  if (k < 0 || k > (64ll << 20)) { fclose(f); return fail(err, XCAP_E_IO, "%s: size %lld", path, (long long)k); }
  char *b = malloc((size_t)k + 1); if (!b) { fclose(f); return fail(err, XCAP_E_NOMEM, "manifest"); }
  size_t n = fread(b, 1, (size_t)k, f); fclose(f); b[n] = 0;
  if (n != (size_t)k) { free(b); return fail(err, XCAP_E_IO, "read %s", path); }
  // The last line is `end sha256=<hash of everything before it>`.
  const char *endl = NULL;
  if (n >= 2 && b[n - 1] == '\n') { for (size_t i = n - 1; i > 0; i--) if (b[i - 1] == '\n') { endl = b + i; break; } }
  if (!endl || strncmp(endl, "end sha256=", 11) || (size_t)(b + n - 1 - (endl + 11)) != 64) { free(b); return fail(err, XCAP_E_MANIFEST_HASH, "%s has no end record", path); }
  XcapHash want, got;
  if (!unhex(endl + 11, 64, &want)) { free(b); return fail(err, XCAP_E_MANIFEST_HASH, "end record is not a SHA-256"); }
  xcapHashBytes(b, (size_t)(endl - b), &got);
  if (memcmp(want.b, got.b, 32)) { free(b); return fail(err, XCAP_E_MANIFEST_HASH, "%s was changed after it was written", path); }
  XcapStatus st = XCAP_OK; uint32_t line = 0;
  for (char *s = b; s < endl && !st;) {
    char *e = memchr(s, '\n', (size_t)(endl - s)); if (!e) e = (char *)endl; *e = 0; line++;
    Rec r = {.line = line};
    char *c = s; while (*c == ' ') c++;
    r.type = c; while (*c && *c != ' ') c++; r.tn = (size_t)(c - r.type);
    if (line == 1) {
      uint64_t v = 0;
      if (r.tn != 4 || memcmp(r.type, "xcap", 4) || strncmp(c, " version=", 9) || !parse_u64(c + 9, strlen(c + 9), &v)) { st = fail(err, XCAP_E_VERSION, "first record is not `xcap version=N`"); break; }
      if (v != XCAP_VERSION) { st = fail(err, XCAP_E_VERSION, "version %llu, this reader is %u", (unsigned long long)v, XCAP_VERSION); break; }
      fx->version = (uint32_t)v;
    } else if (is(&r, "source")) {
      snprintf(fx->source, sizeof fx->source, "%s", *c == ' ' ? c + 1 : c);
    } else {
      while (*c && !st) {
        while (*c == ' ') c++; if (!*c) break;
        if (r.n == (int)(sizeof r.kv / sizeof r.kv[0])) { st = fail(err, XCAP_E_SYNTAX, "line %u: too many fields", line); break; }
        Kv *kv = &r.kv[r.n++]; kv->k = c; while (*c && *c != '=' && *c != ' ') c++;
        if (*c != '=') { st = fail(err, XCAP_E_SYNTAX, "line %u: field without =", line); break; }
        kv->kn = (size_t)(c - kv->k); kv->v = ++c; while (*c && *c != ' ') c++; kv->vn = (size_t)(c - kv->v);
      }
      if (!st) st = parse_rec(fx, &r, err);
    }
    s = e + 1;
  }
  free(b);
  if (st) return st;
  if (!fx->version) return fail(err, XCAP_E_VERSION, "no version record");
  return xcapValidate(fx, err);
}

XcapStatus xcapVerifyBlobs(const XcapFixture *fx, XcapErr *err) {
  char what[160];
  XcapStatus st = XCAP_OK;
#define VB(h, bytes, ...) do { if (!xcapHashIsZero(h)) { void *p_; size_t n_; st = xcapBlobGet(fx->dir, h, bytes, &p_, &n_, err); free(p_); \
    if (st) { if (err) { snprintf(what, sizeof what, __VA_ARGS__); size_t l_ = strlen(err->what); snprintf(err->what + l_, sizeof err->what - l_, " (%s)", what); } return st; } } } while (0)
  for (uint32_t i = 0; i < fx->npipes; i++) for (int s = 0; s < XCAP_STAGES; s++) {
    VB(&fx->pipes[i].lib[s], fx->pipes[i].lib_bytes[s], "pipe id=%u %s library", fx->pipes[i].id, kStage[s]);
    VB(&fx->pipes[i].msl[s], fx->pipes[i].msl_bytes[s], "pipe id=%u %s MSL", fx->pipes[i].id, kStage[s]);
  }
  for (uint32_t i = 0; i < fx->nbinds; i++) for (int s = 0; s < XCAP_STAGES; s++) VB(&fx->binds[i].user[s], (uint64_t)fx->binds[i].user_words[s] * 4u, "bind id=%u %s user words", fx->binds[i].id, kStage[s]);
  for (uint32_t i = 0; i < fx->npages; i++) { VB(&fx->pages[i].pre, XCAP_PAGE, "page va=0x%llx pre", (unsigned long long)fx->pages[i].va); VB(&fx->pages[i].post, XCAP_PAGE, "page va=0x%llx post", (unsigned long long)fx->pages[i].va); }
  for (uint32_t i = 0; i < fx->nsubs; i++) {
    const XcapSub *s = &fx->subs[i];
    VB(&s->pre, s->bytes, "texture %u level %u slice %u pre", s->handle, s->level, s->slice);
    VB(&s->post, s->bytes, "texture %u level %u slice %u post", s->handle, s->level, s->slice);
  }
#undef VB
  return ok(err);
}

XcapFormat xcapFormat(uint32_t f) {
#define F(b, c, k, b0, b1, b2, b3) (XcapFormat){b, c, k, {b0, b1, b2, b3}}
  switch (f) {
  case 10: return F(1, 1, XCAP_FMT_UNORM, 8, 0, 0, 0);    case 11: return F(1, 1, XCAP_FMT_UNORM, 8, 0, 0, 0);
  case 12: return F(1, 1, XCAP_FMT_SNORM, 8, 0, 0, 0);    case 13: return F(1, 1, XCAP_FMT_UINT, 8, 0, 0, 0);    case 14: return F(1, 1, XCAP_FMT_SINT, 8, 0, 0, 0);
  case 20: return F(2, 1, XCAP_FMT_UNORM, 16, 0, 0, 0);   case 22: return F(2, 1, XCAP_FMT_SNORM, 16, 0, 0, 0);
  case 23: return F(2, 1, XCAP_FMT_UINT, 16, 0, 0, 0);    case 24: return F(2, 1, XCAP_FMT_SINT, 16, 0, 0, 0);   case 25: return F(2, 1, XCAP_FMT_FLOAT, 16, 0, 0, 0);
  case 30: case 31: return F(2, 2, XCAP_FMT_UNORM, 8, 8, 0, 0); case 32: return F(2, 2, XCAP_FMT_SNORM, 8, 8, 0, 0);
  case 33: return F(2, 2, XCAP_FMT_UINT, 8, 8, 0, 0);     case 34: return F(2, 2, XCAP_FMT_SINT, 8, 8, 0, 0);
  case 53: return F(4, 1, XCAP_FMT_UINT, 32, 0, 0, 0);    case 54: return F(4, 1, XCAP_FMT_SINT, 32, 0, 0, 0);   case 55: return F(4, 1, XCAP_FMT_FLOAT, 32, 0, 0, 0);
  case 60: return F(4, 2, XCAP_FMT_UNORM, 16, 16, 0, 0);  case 62: return F(4, 2, XCAP_FMT_SNORM, 16, 16, 0, 0);
  case 63: return F(4, 2, XCAP_FMT_UINT, 16, 16, 0, 0);   case 64: return F(4, 2, XCAP_FMT_SINT, 16, 16, 0, 0);  case 65: return F(4, 2, XCAP_FMT_FLOAT, 16, 16, 0, 0);
  case 70: case 71: case 80: case 81: return F(4, 4, XCAP_FMT_UNORM, 8, 8, 8, 8);
  case 72: return F(4, 4, XCAP_FMT_SNORM, 8, 8, 8, 8);    case 73: return F(4, 4, XCAP_FMT_UINT, 8, 8, 8, 8);    case 74: return F(4, 4, XCAP_FMT_SINT, 8, 8, 8, 8);
  case 90: case 94: return F(4, 4, XCAP_FMT_UNORM, 10, 10, 10, 2); case 91: return F(4, 4, XCAP_FMT_UINT, 10, 10, 10, 2);
  case 92: return F(4, 3, XCAP_FMT_UFLOAT_PACKED, 11, 11, 10, 0);
  case 103: return F(8, 2, XCAP_FMT_UINT, 32, 32, 0, 0);  case 104: return F(8, 2, XCAP_FMT_SINT, 32, 32, 0, 0); case 105: return F(8, 2, XCAP_FMT_FLOAT, 32, 32, 0, 0);
  case 110: return F(8, 4, XCAP_FMT_UNORM, 16, 16, 16, 16); case 112: return F(8, 4, XCAP_FMT_SNORM, 16, 16, 16, 16);
  case 113: return F(8, 4, XCAP_FMT_UINT, 16, 16, 16, 16);  case 114: return F(8, 4, XCAP_FMT_SINT, 16, 16, 16, 16); case 115: return F(8, 4, XCAP_FMT_FLOAT, 16, 16, 16, 16);
  case 123: return F(16, 4, XCAP_FMT_UINT, 32, 32, 32, 32); case 124: return F(16, 4, XCAP_FMT_SINT, 32, 32, 32, 32); case 125: return F(16, 4, XCAP_FMT_FLOAT, 32, 32, 32, 32);
  case 250: return F(2, 1, XCAP_FMT_UNORM, 16, 0, 0, 0);  case 252: return F(4, 1, XCAP_FMT_FLOAT, 32, 0, 0, 0);  case 253: return F(1, 1, XCAP_FMT_UINT, 8, 0, 0, 0);
  default: return F(0, 0, XCAP_FMT_UNKNOWN, 0, 0, 0, 0);
  }
#undef F
}
static uint64_t field(const uint8_t *p, uint32_t bytes, uint32_t bit, uint32_t width) {
  uint64_t v = 0; memcpy(&v, p, bytes < 8 ? bytes : 8); return (v >> bit) & (width == 64 ? ~0ull : ((1ull << width) - 1));
}
// Distance between two components. Floats: ordered-integer distance (ULP), so -0 and +0 are 1 apart. NaN payloads are free: any two NaNs
// have distance 0; NaN vs finite is UINT64_MAX.
static int is_nan_bits(uint32_t kind, uint32_t width, uint64_t v) {
  if (kind == XCAP_FMT_FLOAT) {
    if (width == 32) return ((v & 0x7f800000u) == 0x7f800000u) && ((v & 0x007fffffu) != 0);
    if (width == 16) return ((v & 0x7c00u) == 0x7c00u) && ((v & 0x03ffu) != 0);
  } else if (kind == XCAP_FMT_UFLOAT_PACKED) {
    uint64_t emask = 0x1full << (width - 5u);
    uint64_t mmask = (1ull << (width - 5u)) - 1ull;
    return ((v & emask) == emask) && ((v & mmask) != 0);
  }
  return 0;
}
static uint64_t dist(uint32_t kind, uint32_t width, uint64_t a, uint64_t b) {
  if (kind == XCAP_FMT_FLOAT || kind == XCAP_FMT_UFLOAT_PACKED) {
    int na = is_nan_bits(kind, width, a), nb = is_nan_bits(kind, width, b);
    if (na && nb) return 0;
    if (na || nb) return UINT64_MAX;
  }
  if (kind == XCAP_FMT_FLOAT) {
    uint64_t sign = 1ull << (width - 1);
    int64_t ia = (a & sign) ? -(int64_t)(a & (sign - 1)) - 1 : (int64_t)a, ib = (b & sign) ? -(int64_t)(b & (sign - 1)) - 1 : (int64_t)b;
    return ia > ib ? (uint64_t)(ia - ib) : (uint64_t)(ib - ia);
  }
  if (kind == XCAP_FMT_SNORM) {
    int64_t sa = (int64_t)(a << (64 - width)) >> (64 - width), sb = (int64_t)(b << (64 - width)) >> (64 - width);
    return sa > sb ? (uint64_t)(sa - sb) : (uint64_t)(sb - sa);
  }
  return a > b ? a - b : b - a;   // unorm, packed unsigned float (monotonic in its bits)
}
XcapStatus xcapCompare(uint32_t cmp, uint32_t mtl_format, uint32_t tol, const void *expect, const void *got, size_t n, XcapDiff *diff, XcapErr *err) {
  XcapDiff d = {0}; const uint8_t *a = expect, *b = got;
  if (diff) *diff = d;
  if (cmp == XCAP_CMP_NONE) return ok(err);
  if (cmp == XCAP_CMP_EXACT) {
    for (size_t i = 0; i < n; i++) if (a[i] != b[i]) { if (!d.bad) d.first_bad = i; d.bad++; }
    if (diff) *diff = d;
    if (d.bad) return fail(err, XCAP_E_OUTPUT_MISMATCH, "%llu bytes differ, first at byte %llu", (unsigned long long)d.bad, (unsigned long long)d.first_bad);
    return ok(err);
  }
  if (cmp != XCAP_CMP_TOL) return fail(err, XCAP_E_REFUSED, "comparison %u", cmp);
  XcapFormat f = xcapFormat(mtl_format);
  if (!f.bytes) return fail(err, XCAP_E_REFUSED, "no tolerance rule for format %u", mtl_format);
  if (f.kind == XCAP_FMT_UINT || f.kind == XCAP_FMT_SINT) return fail(err, XCAP_E_REFUSED, "integer format %u compares exactly, not within a tolerance", mtl_format);
  if (n % f.bytes) return fail(err, XCAP_E_REFUSED, "%zu bytes is not a whole number of %u-byte texels", n, f.bytes);
  for (size_t t = 0; t < n; t += f.bytes) {
    uint32_t bit = 0;
    for (uint32_t c = 0; c < f.comps; c++) {
      uint32_t w = f.bits[c]; uint64_t x, y;
      if (f.bytes > 8) { x = field(a + t + bit / 8, 4, 0, w); y = field(b + t + bit / 8, 4, 0, w); }
      else { x = field(a + t, f.bytes, bit, w); y = field(b + t, f.bytes, bit, w); }
      uint32_t kind = f.kind == XCAP_FMT_UNORM && c == 3 && w == 2 ? XCAP_FMT_UNORM : f.kind;
      uint64_t k = dist(kind, w, x, y);
      if (k > d.max_dist) d.max_dist = k > 0xffffffffu ? 0xffffffffu : (uint32_t)k;
      if (k > tol) { if (!d.bad) d.first_bad = t; d.bad++; }
      bit += w;
    }
  }
  if (diff) *diff = d;
  if (d.bad) return fail(err, XCAP_E_OUTPUT_MISMATCH, "%llu components beyond %u, first in the texel at byte %llu, largest distance %u", (unsigned long long)d.bad, tol, (unsigned long long)d.first_bad, d.max_dist);
  return ok(err);
}

int xcapSubUploadGeom(uint32_t block, uint32_t elem_bytes, uint32_t width, uint32_t height, uint32_t depth,
                      uint64_t row_bytes, uint64_t total_bytes, uint64_t *out_row, uint32_t *out_block_rows) {
  if (!block || !elem_bytes || !width || !height) return 0;
  uint32_t d = depth ? depth : 1u;
  uint32_t bcols = (width + block - 1u) / block;
  uint32_t brows = (height + block - 1u) / block;
  uint64_t row = row_bytes ? row_bytes : (uint64_t)bcols * elem_bytes;
  if (row < (uint64_t)bcols * elem_bytes) return 0;
  if (row * brows * d != total_bytes) return 0;
  if (out_row) *out_row = row;
  if (out_block_rows) *out_block_rows = brows;
  return 1;
}

static uint32_t sub_effective_format(const XcapTex *t, const XcapSub *s) {
  if (!t) return 0;
  if (t->format == 260) {   // MTLPixelFormatDepth32Float_Stencil8
    if (s->plane == 1) return 252; // MTLPixelFormatDepth32Float
    if (s->plane == 2) return 253; // MTLPixelFormatStencil8
  }
  return t->format;
}

XcapStatus xcapCheckOutputs(const XcapFixture *fx, XcapGetFn get, void *ctx, uint32_t *compared, XcapErr *err) {
  uint32_t nc = 0; if (compared) *compared = 0;
  for (uint32_t i = 0; i < fx->npages; i++) {
    const XcapPage *g = &fx->pages[i]; const XcapHash *h = xcapHashIsZero(&g->post) ? &g->pre : &g->post;
    void *ref; size_t rn; XcapStatus st = xcapBlobGet(fx->dir, h, XCAP_PAGE, &ref, &rn, err);
    if (st) { if (err) { size_t l = strlen(err->what); snprintf(err->what + l, sizeof err->what - l, " (page va=0x%llx reference)", (unsigned long long)g->va); } return st; }
    const void *rp; size_t n;
    if (!get(ctx, 0, i, &rp, &n) || n != XCAP_PAGE) { free(ref); return fail(err, XCAP_E_OUTPUT_MISMATCH, "page va=0x%llx: the replay produced no bytes", (unsigned long long)g->va); }
    XcapDiff d; XcapErr e2; st = xcapCompare(XCAP_CMP_EXACT, 0, 0, ref, rp, XCAP_PAGE, &d, &e2); free(ref);
    if (st) return fail(err, st, "page va=0x%llx: %llu bytes differ, first at byte %llu (va 0x%llx)", (unsigned long long)g->va, (unsigned long long)d.bad,
                        (unsigned long long)d.first_bad, (unsigned long long)(g->va + d.first_bad));
    nc++;
  }
  for (uint32_t i = 0; i < fx->nsubs; i++) {
    const XcapSub *s = &fx->subs[i]; if (xcapHashIsZero(&s->post) || s->cmp == XCAP_CMP_NONE) continue;
    const XcapTex *t = xcapFindTex(fx, s->handle);
    uint32_t eff_fmt = sub_effective_format(t, s);
    void *ref; size_t rn; XcapStatus st = xcapBlobGet(fx->dir, &s->post, s->bytes, &ref, &rn, err);
    if (st) { if (err) { size_t l = strlen(err->what); snprintf(err->what + l, sizeof err->what - l, " (texture %u level %u slice %u reference)", s->handle, s->level, s->slice); } return st; }
    const void *rp; size_t n;
    if (!get(ctx, 1, i, &rp, &n) || n != rn) { free(ref); return fail(err, XCAP_E_OUTPUT_MISMATCH, "texture %u level %u slice %u: the replay produced no bytes", s->handle, s->level, s->slice); }
    XcapDiff d; XcapErr e2; st = xcapCompare(s->cmp, eff_fmt, s->tol, ref, rp, rn, &d, &e2); free(ref);
    if (st) {
      uint64_t px = s->row_bytes ? d.first_bad % s->row_bytes : 0, py = s->row_bytes ? d.first_bad / s->row_bytes : 0; XcapFormat f = xcapFormat(eff_fmt);
      return fail(err, st, "texture %u level %u slice %u: %s (pixel %llu,%llu)", s->handle, s->level, s->slice, e2.what,
                  (unsigned long long)(f.bytes ? px / f.bytes : px), (unsigned long long)py);
    }
    nc++;
  }
  if (compared) *compared = nc;
  return ok(err);
}
