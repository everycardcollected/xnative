// xcap_replay.m: replays one capture fixture (src/replay/xcap.h) on the engine's own mem + exec. Loads the fixture, verifies every blob,
// rebuilds guest pages, textures, views, view/sampler rows and pipelines, runs the one dispatch or render pass, reads back every captured
// page and subresource and compares with the reference (exact, or the recorded per-format tolerance).
// xcap_replay <fixture>                      CPU only: validate manifest + blobs, print a summary (no Metal)
// xcap_replay <fixture> --gpu                replay on Metal and compare
// xcap_replay <fixture> --gpu --neg          negative control: drop the op (or mutate the reference); must fail
// xcap_replay <fixture> --gpu --repeat N     time N replays (inputs restored before each), GPU ms p50/p95/min
// kernel swap on identical captured inputs:
// --msl FILE [--stage S] [--pipe ID] [--metal-flags "..."]   compile FILE, replace that stage's library
// --metallib FILE [--stage S] [--pipe ID]                     replace with a prebuilt library
// --from-msl [--metal-flags "..."]                            recompile the fixture's own MSL
// --expect-diff                                               report output differences, do not fail on them
// --attach-msl FILE --pipe ID --stage S [--fm N]  CPU: add MSL source to the fixture (rewrites the manifest)
// --make-synthetic DIR                            write a labelled synthetic compute fixture (needs the Metal compiler), reference
// computed on the CPU
// --cache DIR                                     pipeline archive directory (default: <fixture>/.pcache)
// Exit: 0 match; 1 output mismatch; 2 fixture refused; 3 replay could not be set up; 4 watchdog.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "exec.h"
#include "gpu_abi.h"
#include "mem.h"
#include "xcap.h"
#include <glob.h>
#include <math.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

_Static_assert(XCAP_PAGE == MEM_PAGE, "fixture pages are mem pages");

static const char *g_op = "init";
static _Atomic int g_faults = 0;
static char g_fault[320];

static void die(int code, const char *fmt, ...) __attribute__((noreturn, format(printf, 2, 3)));
static void die(int code, const char *fmt, ...) {
  fprintf(stderr, "xcap_replay FAIL [%s]: ", g_op);
  va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap);
  fputc('\n', stderr); fflush(stderr); exit(code);
}
static void watchdog(int sig) { (void)sig; const char m[] = "xcap_replay FAIL: watchdog timeout\n"; (void)!write(2, m, sizeof m - 1); _exit(4); }
static void on_fault(void *ctx, const char *name, const char *detail) {
  (void)ctx;
  if (atomic_fetch_add(&g_faults, 1) == 0) snprintf(g_fault, sizeof g_fault, "%s: %s", name ? name : "", detail ? detail : "");
  fprintf(stderr, "xcap_replay exec fault [%s]: %s\n", name, detail);
}
static void *blob(const XcapFixture *fx, const XcapHash *h, uint64_t bytes, size_t *n) {
  void *p; size_t k; XcapErr e;
  if (xcapBlobGet(fx->dir, h, bytes, &p, &k, &e) != XCAP_OK) die(2, "%s", e.what);
  if (n) *n = k; return p;
}

// Metal compiler (for --msl, --from-msl and --make-synthetic).
static NSString *metal_tool(void) {
  glob_t g = {0}; NSString *found = nil;
  if (!glob("/var/run/com.apple.security.cryptexd/mnt/com.apple.MobileAsset.MetalToolchain*/Metal.xctoolchain/usr/bin/metal", 0, 0, &g) && g.gl_pathc) found = @(g.gl_pathv[g.gl_pathc - 1]);
  globfree(&g);
  if (found) return found;
  NSArray *c = @[@"/Applications/Xcode-27.1.0.app/Contents/Developer/Toolchains/XcodeDefault.xctoolchain/usr/bin/metal",
                 @"/Applications/Xcode.app/Contents/Developer/Toolchains/XcodeDefault.xctoolchain/usr/bin/metal"];
  for (NSString *p in c) if (access(p.UTF8String, X_OK) == 0) return p;
  return nil;
}
// The flags metalCompile used for a given flag byte (0x80 | fast 1 | big 2 | giant 8 | preserve_inv 16).
static NSString *fm_flags(uint32_t fm) {
  if (!(fm & 0x80)) return nil;
  BOOL fast = fm & 1, big = (fm & 2) != 0, giant = (fm & 8) != 0, inv = (fm & 16) != 0;
  NSMutableString *s = [NSMutableString stringWithString:giant ? @"-Oz" : big ? @"-Os" : fast ? @"-O2" : @"-O1"];
  [s appendString:fast ? @" -fmetal-math-mode=relaxed" : @" -fno-fast-math -ffp-contract=off"];
  if (inv) [s appendString:@" -fpreserve-invariance"];
  return s;
}
static NSData *compile_msl(NSData *text, NSString *flags, const char *tag) {
  NSString *tool = metal_tool(); if (!tool) die(3, "no Metal compiler found (set GPU_METAL)");
  NSString *dir = NSTemporaryDirectory();
  NSString *in = [dir stringByAppendingPathComponent:[NSString stringWithFormat:@"xcap_%s_%d.metal", tag, (int)getpid()]];
  NSString *out = [in stringByAppendingString:@".metallib"];
  if (![text writeToFile:in atomically:YES]) die(3, "write %s", in.UTF8String);
  NSMutableArray *args = [NSMutableArray arrayWithArray:@[@"-x", @"metal", @"-std=metal4.0", @"-fbracket-depth=4096", @"-w"]];
  for (NSString *f in [flags componentsSeparatedByCharactersInSet:[NSCharacterSet whitespaceCharacterSet]]) if (f.length) [args addObject:f];
  [args addObjectsFromArray:@[in, @"-o", out]];
  NSTask *t = [NSTask new]; t.executableURL = [NSURL fileURLWithPath:tool]; t.arguments = args;
  NSPipe *ep = [NSPipe pipe]; t.standardError = ep; NSError *err = nil;
  if (![t launchAndReturnError:&err]) die(3, "launch %s: %s", tool.UTF8String, err.localizedDescription.UTF8String);
  NSData *ed = [ep.fileHandleForReading readDataToEndOfFile]; [t waitUntilExit];
  unlink(in.UTF8String);
  if (t.terminationStatus) die(3, "metal %s (%s) exit %d: %.*s", tag, flags.UTF8String, t.terminationStatus, (int)MIN(ed.length, 600u), (const char *)ed.bytes);
  NSData *lib = [NSData dataWithContentsOfFile:out]; unlink(out.UTF8String);
  if (!lib.length) die(3, "metal %s produced nothing", tag);
  return lib;
}

// Replay state.
typedef struct { uint32_t cap, live; } HMap;
typedef struct {
  const XcapFixture *fx; Mem *mem; Exec *exec;
  uint32_t *page_of;            // physical page per fixture page
  uint8_t *page_owned;          // 1 on first VA owning that physical page (0 on aliases sharing backing)
  uint64_t stage_va; uint32_t stage_bytes, stage_first;
  HMap *h; uint32_t nh;         // capture handle -> live handle
  ExecHandle *pipes;            // per fixture pipe
  uint8_t *upload; uint64_t upload_bytes;
  ExecBind *binds; ExecDispatch disp; ExecDraw *draws; ExecPass pass;
  void *buf;                    // getter scratch
  int flip_ref;                 // --neg on unchanged outputs: compare against a mutated reference
} Replay;

static ExecHandle live(const Replay *r, uint32_t cap) {
  if (!cap) return 0;
  for (uint32_t i = 0; i < r->nh; i++) if (r->h[i].cap == cap) return r->h[i].live;
  die(2, "capture handle %u was not created", cap);
}
static void submit_drain(Exec *exec, ExecStream *s) {
  s->version = EXEC_VERSION;
  ExecRefusal ref = {0};
  if (execCheckWith(exec, s, &ref, 1)) die(3, "execCheckWith op %u: %s", ref.op, ref.what);
  if (!execSubmit(exec, 0, s)) die(3, "execSubmit");
  execDrain(exec);
}
static void mem_write(Mem *mem, uint64_t va, const void *src, size_t n) {
  uint64_t bad = 0; void *p = memHostBegin(mem, va, n, MEM_W, &bad);
  if (!p) die(3, "memHostBegin write 0x%llx (%zu) bad=0x%llx", (unsigned long long)va, n, (unsigned long long)bad);
  memcpy(p, src, n); memHostEnd(mem, va, n);
}
static void mem_read(Mem *mem, uint64_t va, void *dst, size_t n) {
  uint64_t bad = 0; void *p = memHostBegin(mem, va, n, MEM_R, &bad);
  if (!p) die(3, "memHostBegin read 0x%llx (%zu) bad=0x%llx", (unsigned long long)va, n, (unsigned long long)bad);
  memcpy(dst, p, n); memHostEnd(mem, va, n);
}
static void map_gpu(Exec *exec, uint64_t va, const uint32_t *pages, uint32_t n) {
  ExecOp op = {EXEC_OP_MAP, 0}; ExecMap em = {.va = va, .pages = n};
  ExecStream s = {.nops = 1, .ops = &op, .nmaps = 1, .maps = &em, .npage_list = n, .page_list = pages};
  submit_drain(exec, &s);
}

static void setup_pages(Replay *r) {
  const XcapFixture *fx = r->fx; g_op = "pages";
  r->page_of = calloc(fx->npages + 1, sizeof *r->page_of);
  r->page_owned = calloc(fx->npages + 1, 1);
  // First allocate physical backing pages, reusing the same physical page when two VAs share backing > 0.
  for (uint32_t i = 0; i < fx->npages; i++) {
    uint32_t bid = fx->pages[i].backing;
    int alias = -1;
    if (bid) {
      for (uint32_t p = 0; p < i; p++) if (fx->pages[p].backing == bid) { alias = (int)p; break; }
    }
    if (alias >= 0) {
      r->page_of[i] = r->page_of[alias];
      r->page_owned[i] = 0;
    } else {
      uint32_t pg = 0; MemErr me = memPages(r->mem, 1, 1, &pg);
      if (me != MEM_OK) die(3, "memPages 1 (va=0x%llx): %s", (unsigned long long)fx->pages[i].va, memText(me));
      r->page_of[i] = pg;
      r->page_owned[i] = 1;
    }
  }
  for (uint32_t i = 0; i < fx->npages;) {
    uint32_t j = i + 1; while (j < fx->npages && fx->pages[j].va == fx->pages[j - 1].va + MEM_PAGE) j++;   // contiguous run
    uint64_t va = fx->pages[i].va, bytes = (uint64_t)(j - i) * MEM_PAGE, got = 0;
    if (va < MEM_LO || va + bytes > MEM_HI) die(2, "page va=0x%llx is outside the title aperture [0x%llx, 0x%llx)", (unsigned long long)va, MEM_LO, MEM_HI);
    MemErr me = memReserve(r->mem, va, bytes, MEM_PAGE, MEM_LO, MEM_HI, &got);
    if (me != MEM_OK) die(3, "memReserve 0x%llx +%llu: %s", (unsigned long long)va, (unsigned long long)bytes, memText(me));
    if ((me = memMap(r->mem, va, &r->page_of[i], j - i, MEM_R | MEM_W)) != MEM_OK) die(3, "memMap 0x%llx: %s", (unsigned long long)va, memText(me));
    map_gpu(r->exec, va, &r->page_of[i], j - i);
    i = j;
  }
  // Staging for texture uploads, placed by mem away from the fixture's pages.
  r->stage_bytes = 16u << 20; uint64_t sva = 0; uint32_t n = r->stage_bytes / MEM_PAGE, first = 0;
  MemErr me = memReserve(r->mem, 0, r->stage_bytes, MEM_PAGE, MEM_LO, MEM_HI, &sva);
  if (me != MEM_OK) die(3, "memReserve staging: %s", memText(me));
  if ((me = memPages(r->mem, n, 1, &first)) != MEM_OK) die(3, "memPages staging: %s", memText(me));
  uint32_t *pl = malloc(n * sizeof *pl); for (uint32_t k = 0; k < n; k++) pl[k] = first + k;
  if ((me = memMap(r->mem, sva, pl, n, MEM_R | MEM_W)) != MEM_OK) die(3, "memMap staging: %s", memText(me));
  map_gpu(r->exec, sva, pl, n); free(pl);
  r->stage_va = sva; r->stage_first = first;
}
static void restore_pages(Replay *r, int changed_only) {
  for (uint32_t i = 0; i < r->fx->npages; i++) {
    if (!r->page_owned[i]) continue; // alias already populated via its primary VA
    if (changed_only && !memcmp(&r->fx->pages[i].pre, &r->fx->pages[i].post, 32)) continue;
    void *b = blob(r->fx, &r->fx->pages[i].pre, MEM_PAGE, NULL);
    mem_write(r->mem, r->fx->pages[i].va, b, MEM_PAGE); free(b);
  }
}
// mem refuses to be destroyed with GPU mappings in place: unmap every run, then release and free owned pages.
static void unmap_va_run(Replay *r, uint64_t va, uint32_t n) {
  uint32_t *none = malloc(n * sizeof *none); for (uint32_t k = 0; k < n; k++) none[k] = MEM_NONE;
  map_gpu(r->exec, va, none, n); free(none);
  memRelease(r->mem, va, (uint64_t)n * MEM_PAGE);
}
static void teardown_pages(Replay *r) {
  g_op = "teardown";
  for (uint32_t i = 0; i < r->fx->npages;) {
    uint32_t j = i + 1; while (j < r->fx->npages && r->fx->pages[j].va == r->fx->pages[j - 1].va + MEM_PAGE) j++;
    unmap_va_run(r, r->fx->pages[i].va, j - i);
    i = j;
  }
  for (uint32_t i = 0; i < r->fx->npages; i++) if (r->page_owned[i]) memFree(r->mem, r->page_of[i], 1);
  if (r->stage_va) {
    uint32_t n = r->stage_bytes / MEM_PAGE;
    unmap_va_run(r, r->stage_va, n);
    memFree(r->mem, r->stage_first, n);
  }
}

static void setup_textures(Replay *r) {
  const XcapFixture *fx = r->fx; g_op = "textures";
  r->h = calloc(fx->ntexs + fx->nviews + 1, sizeof *r->h);
  for (uint32_t i = 0; i < fx->ntexs; i++) {
    const XcapTex *t = &fx->texs[i];
    ExecTextureDesc d = {.format = t->format, .type = t->type, .width = t->width, .height = t->height, .depth = t->depth ? t->depth : 1,
                         .levels = t->levels, .slices = t->slices ? t->slices : 1, .samples = t->samples ? t->samples : 1, .usage = t->usage};
    ExecHandle h = (t->flags & XCAP_TEX_LAZY) ? execTextureLazy(r->exec, &d) : execTexture(r->exec, &d);
    if (!h) die(3, "execTexture %u (format %u %ux%u)", t->handle, t->format, t->width, t->height);
    r->h[r->nh++] = (HMap){t->handle, h};
  }
  for (uint32_t i = 0; i < fx->nviews; i++) {
    const XcapView *v = &fx->views[i];
    ExecHandle h = execTextureViewTyped(r->exec, live(r, v->parent), v->format, v->type, v->level, v->levels, v->slice, v->slices);
    if (!h) die(3, "execTextureViewTyped %u of %u (format %u)", v->handle, v->parent, v->format);
    r->h[r->nh++] = (HMap){v->handle, h};
  }
}
static void upload_sub(Replay *r, uint32_t i) {
  const XcapFixture *fx = r->fx; const XcapSub *s = &fx->subs[i]; const XcapTex *t = xcapFindTex(fx, s->handle);
  if (t->flags & XCAP_TEX_LAZY) return;   // never written, never read live: exec shows its dummy
  size_t n; uint8_t *b = blob(fx, &s->pre, s->bytes, &n);
  uint32_t block = 1u;
  uint32_t elem = execCaptureFormatBytes(t->format, s->plane, &block);
  if (!elem || !block) { free(b); die(2, "upload_sub: unsupported texture %u format %u plane %u", s->handle, t->format, s->plane); }
  uint32_t total_block_rows = 0; uint64_t row = 0;
  uint32_t depth = MAX(s->depth, 1u);
  if (!xcapSubUploadGeom(block, elem, s->width, s->height, depth, s->row_bytes, s->bytes, &row, &total_block_rows)) {
    free(b);
    die(2, "upload_sub: texture %u invalid BC/row geometry (w=%u h=%u d=%u block=%u row=%llu bytes=%llu)",
        s->handle, s->width, s->height, depth, block, (unsigned long long)s->row_bytes, (unsigned long long)s->bytes);
  }
  uint32_t brows_per = (uint32_t)(r->stage_bytes / (row * depth));
  if (!brows_per) { free(b); die(3, "texture %u block row (%llu bytes * depth %u) exceeds staging", s->handle, (unsigned long long)row, depth); }
  for (uint32_t by = 0; by < total_block_rows; by += brows_per) {
    uint32_t bh = MIN(brows_per, total_block_rows - by);
    uint64_t bytes = row * bh * depth;
    uint32_t y_px = by * block;
    uint32_t h_px = MIN(bh * block, s->height - y_px);
    if (depth > 1) {
      if (by) { free(b); die(3, "3D texture %u larger than staging", s->handle); }
      mem_write(r->mem, r->stage_va, b, (size_t)s->bytes);
    } else {
      mem_write(r->mem, r->stage_va, b + row * by, (size_t)bytes);
    }
    ExecOp op = {EXEC_OP_COPY, 0};
    ExecCopy c = {.kind = EXEC_COPY_TO_TEXTURE, .to_texture = live(r, s->handle), .to_level = (uint16_t)s->level, .to_slice = (uint16_t)s->slice,
                  .plane = s->plane, .from_va = r->stage_va, .bytes = bytes, .row_bytes = row,
                  .to_origin = {0, y_px, 0}, .size = {s->width, h_px, depth}};
    ExecStream st = {.nops = 1, .ops = &op, .ncopies = 1, .copies = &c};
    submit_drain(r->exec, &st);
  }
  free(b);
}
static void restore_textures(Replay *r, int changed_only) {
  g_op = "upload";
  for (uint32_t i = 0; i < r->fx->nsubs; i++) {
    const XcapSub *s = &r->fx->subs[i];
    if (changed_only && (xcapHashIsZero(&s->post) || !memcmp(&s->pre, &s->post, 32))) continue;
    upload_sub(r, i);
  }
}

static void setup_rows(Replay *r) {
  const XcapFixture *fx = r->fx; g_op = "rows";
  for (uint32_t i = 0; i < fx->nrows; i++) {
    const XcapRow *w = &fx->rows[i];
    if (!execViewRow(r->exec, w->row, w->generation, live(r, w->read), live(r, w->write), w->word1, w->word3)) die(3, "execViewRow %u", w->row);
  }
  for (uint32_t i = 0; i < fx->nsamplers; i++) {
    char why[96] = {0};
    if (execSamplerRow(r->exec, fx->samplers[i].row, fx->samplers[i].w, why) != EXEC_OK) die(3, "execSamplerRow %u: %s", fx->samplers[i].row, why);
  }
}

typedef struct { int set; uint32_t pipe; int stage; NSData *lib; } Swap;
static void setup_pipes(Replay *r, const Swap *sw) {
  const XcapFixture *fx = r->fx; g_op = "pipelines";
  r->pipes = calloc(fx->npipes + 1, sizeof *r->pipes);
  for (uint32_t i = 0; i < fx->npipes; i++) {
    const XcapPipe *p = &fx->pipes[i]; void *lib[XCAP_STAGES] = {0}; size_t n[XCAP_STAGES] = {0};
    for (int s = 0; s < XCAP_STAGES; s++) {
      if (sw->set && sw->pipe == p->id && sw->stage == s) { n[s] = sw->lib.length; lib[s] = malloc(n[s]); memcpy(lib[s], sw->lib.bytes, n[s]); }
      else if (!xcapHashIsZero(&p->lib[s])) lib[s] = blob(fx, &p->lib[s], p->lib_bytes[s], &n[s]);
    }
    ExecPipelineDesc d = {.compute_lib = lib[XCAP_STAGE_COMPUTE], .compute_bytes = n[XCAP_STAGE_COMPUTE], .geometry_lib = lib[XCAP_STAGE_GEOMETRY], .geometry_bytes = n[XCAP_STAGE_GEOMETRY],
                          .pixel_lib = lib[XCAP_STAGE_PIXEL], .pixel_bytes = n[XCAP_STAGE_PIXEL], .simd = p->simd, .mesh = p->mesh, .targets = p->targets,
                          .depth_format = p->depth_format, .samples = p->samples, .strip_cut = p->strip_cut};
    memcpy(d.key, p->key, 32); memcpy(d.group, p->group, sizeof d.group); memcpy(d.guest_group, p->guest_group, sizeof d.guest_group);
    memcpy(d.format, p->format, sizeof d.format); memcpy(d.blend, p->blend, sizeof d.blend); memcpy(d.depth, p->depth, sizeof d.depth);
    memcpy(d.stencil_front, p->stencil_front, 4); memcpy(d.stencil_back, p->stencil_back, 4); memcpy(d.write_mask, p->write_mask, sizeof d.write_mask);
    char why[160] = {0};
    r->pipes[i] = execPipeline(r->exec, &d, why);
    for (int s = 0; s < XCAP_STAGES; s++) free(lib[s]);
    if (!r->pipes[i]) die(3, "execPipeline id=%u: %s", p->id, why);
  }
}
static ExecHandle pipe_of(const Replay *r, uint32_t id) { for (uint32_t i = 0; i < r->fx->npipes; i++) if (r->fx->pipes[i].id == id) return r->pipes[i]; die(2, "pipe %u", id); }
static uint32_t bind_of(const Replay *r, uint32_t id) { for (uint32_t i = 0; i < r->fx->nbinds; i++) if (r->fx->binds[i].id == id) return i; die(2, "bind %u", id); }

static void setup_stream(Replay *r) {
  const XcapFixture *fx = r->fx; g_op = "stream";
  uint64_t total = 0;
  for (uint32_t i = 0; i < fx->nbinds; i++) for (int s = 0; s < XCAP_STAGES; s++) total += ((uint64_t)fx->binds[i].user_words[s] * 4u + 255u) & ~255ull;
  r->upload = calloc(1, total + 256); r->upload_bytes = total; r->binds = calloc(fx->nbinds + 1, sizeof *r->binds);
  uint64_t at = 0;
  for (uint32_t i = 0; i < fx->nbinds; i++) {
    const XcapBind *b = &fx->binds[i]; ExecBind *x = &r->binds[i];
    x->view_heap = b->view_heap; x->sampler_heap = b->sampler_heap; x->nviews = b->nviews; x->nsamplers = b->nsamplers;
    ExecStageData *sd[XCAP_STAGES] = {&x->compute, &x->geometry, &x->pixel};
    for (int s = 0; s < XCAP_STAGES; s++) {
      if (!b->user_words[s]) continue;
      void *w = blob(fx, &b->user[s], (uint64_t)b->user_words[s] * 4u, NULL);
      memcpy(r->upload + at, w, (size_t)b->user_words[s] * 4u); free(w);
      sd[s]->user_at = (uint32_t)at; sd[s]->user_words = b->user_words[s];
      at += ((uint64_t)b->user_words[s] * 4u + 255u) & ~255ull;
    }
  }
  if (fx->kind == XCAP_KIND_COMPUTE) {
    r->disp = fx->dispatches[0].d; r->disp.pipeline = pipe_of(r, fx->dispatches[0].pipe); r->disp.bind = bind_of(r, fx->dispatches[0].bind);
  } else {
    r->draws = calloc(fx->ndraws + 1, sizeof *r->draws);
    for (uint32_t i = 0; i < fx->ndraws; i++) { r->draws[i] = fx->draws[i].d; r->draws[i].pipeline = pipe_of(r, fx->draws[i].pipe); r->draws[i].bind = bind_of(r, fx->draws[i].bind); }
    r->pass = fx->pass;
    for (int k = 0; k < 10; k++) {
      ExecTarget *t = k < 8 ? &r->pass.color[k] : k == 8 ? &r->pass.depth : &r->pass.stencil;
      t->texture = live(r, t->texture);
    }
  }
}
static void run_op(Replay *r, uint32_t flags) {
  g_op = "run";
  ExecOp op = {r->fx->kind == XCAP_KIND_COMPUTE ? EXEC_OP_DISPATCH : EXEC_OP_PASS, 0};
  ExecStream s = {.flags = flags, .nops = 1, .ops = &op, .nbinds = r->fx->nbinds, .binds = r->binds, .upload = r->upload, .upload_bytes = r->upload_bytes,
                  .nrasters = r->fx->nrasters, .rasters = r->fx->rasters};
  if (r->fx->kind == XCAP_KIND_COMPUTE) { s.ndispatches = 1; s.dispatches = &r->disp; }
  else { s.npasses = 1; s.passes = &r->pass; s.ndraws = r->fx->ndraws; s.draws = r->draws; }
  submit_drain(r->exec, &s);
}

static int get_replayed(void *ctx, int is_sub, uint32_t i, const void **bytes, size_t *n) {
  Replay *r = ctx; free(r->buf); r->buf = NULL;
  if (!is_sub) {
    r->buf = malloc(MEM_PAGE); mem_read(r->mem, r->fx->pages[i].va, r->buf, MEM_PAGE);
    if (r->flip_ref == 1) { ((uint8_t *)r->buf)[7] ^= 1; r->flip_ref = 2; }
    *bytes = r->buf; *n = MEM_PAGE; return 1;
  }
  const XcapSub *s = &r->fx->subs[i];
  r->buf = malloc((size_t)s->bytes);
  uint32_t region[6] = {0, 0, 0, s->width, s->height, MAX(s->depth, 1u)};
  if (!execReadTexturePlane(r->exec, live(r, s->handle), s->level, s->slice, s->plane, region, r->buf, (size_t)s->bytes)) return 0;
  if (r->flip_ref == 1) { ((uint8_t *)r->buf)[7] ^= 1; r->flip_ref = 2; }
  *bytes = r->buf; *n = (size_t)s->bytes; return 1;
}
static int outputs_change(const XcapFixture *fx) {
  for (uint32_t i = 0; i < fx->npages; i++) if (!xcapHashIsZero(&fx->pages[i].post) && memcmp(&fx->pages[i].post, &fx->pages[i].pre, 32)) return 1;
  for (uint32_t i = 0; i < fx->nsubs; i++) if (!xcapHashIsZero(&fx->subs[i].post) && memcmp(&fx->subs[i].post, &fx->subs[i].pre, 32) && fx->subs[i].cmp != XCAP_CMP_NONE) return 1;
  return 0;
}
static int cmp_d(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }

// The synthetic fixture: tests the replay path, not anything a title does.
static const char kSynth[] =
  "#include <metal_stdlib>\nusing namespace metal;\n"
  "struct gpuEnv { ulong user, window, views, samplers; uint nviews, nsamplers; ulong fault; uint addr_hi[2]; ulong scratch; uint dispatch[3], tag; uint group_base[3], pad1; };\n"
  "static inline ulong host(ulong t, constant gpuEnv &e) { t &= 0xfffffffffful; return t + ((constant ulong *)e.window)[uint(t >> 30)]; }\n"
  "kernel void xcap_synth(constant gpuEnv &env [[buffer(0)]], uint tid [[thread_position_in_grid]]) {\n"
  "  device const uint *u = (device const uint *)env.user;\n"
  "  ulong src = ulong(u[0]) | (ulong(u[1]) << 32), dst = ulong(u[2]) | (ulong(u[3]) << 32);\n"
  "  uint v = *(device const uint *)host(src + 4ul * tid, env);\n"
  "  *(device uint *)host(dst + 4ul * tid, env) = (v * 2654435761u) ^ tid ^ u[4];\n"
  "}\n";
static int make_synthetic(const char *dir) {
  g_op = "make-synthetic";
  NSData *lib = compile_msl([NSData dataWithBytes:kSynth length:strlen(kSynth)], @"-O2", "synth");
  XcapFixture fx; xcapInit(&fx); XcapErr e;
  fx.kind = XCAP_KIND_COMPUTE; fx.synthetic = 1; fx.view_rows = 1024; fx.sampler_rows = 64;
  snprintf(fx.source, sizeof fx.source, "xcap_replay --make-synthetic: hand-written MSL kernel, CPU-computed reference (synthetic, not a capture)");
  XcapPipe *p = xcapAddPipe(&fx); p->id = 1; p->kind = XCAP_PIPE_COMPUTE; p->simd = 32; p->group[0] = 64; p->group[1] = p->group[2] = 1;
  memcpy(p->guest_group, p->group, sizeof p->group);
  if (xcapBlobPut(dir, lib.bytes, lib.length, &p->lib[0], &e)) die(3, "%s", e.what); p->lib_bytes[0] = lib.length;
  if (xcapBlobPut(dir, kSynth, strlen(kSynth), &p->msl[0], &e)) die(3, "%s", e.what); p->msl_bytes[0] = strlen(kSynth); p->msl_fm[0] = 0;
  const uint64_t src = 0x9000000000ull, dst = 0x9000020000ull; const uint32_t n = 2 * 16384;   // 2 source pages, 2 destination pages
  uint32_t words[5] = {(uint32_t)src, (uint32_t)(src >> 32), (uint32_t)dst, (uint32_t)(dst >> 32), 0x5eed1234u};
  XcapBind *b = xcapAddBind(&fx); b->id = 1; b->user_words[0] = 5;
  if (xcapBlobPut(dir, words, sizeof words, &b->user[0], &e)) die(3, "%s", e.what);
  XcapDispatch *d = xcapAddDispatch(&fx); d->pipe = 1; d->bind = 1; d->d.count[0] = n / 64; d->d.count[1] = d->d.count[2] = 1;
  uint32_t *in = malloc(n * 4), *pre = malloc(n * 4), *post = malloc(n * 4); uint32_t x = 0x1234567u;
  for (uint32_t i = 0; i < n; i++) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; in[i] = x; pre[i] = 0xa5a5a5a5u; post[i] = (in[i] * 2654435761u) ^ i ^ words[4]; }
  for (uint32_t k = 0; k < 4; k++) {
    XcapPage *g = xcapAddPage(&fx); g->va = (k < 2 ? src : dst) + (uint64_t)(k & 1) * MEM_PAGE;
    const uint8_t *a = (const uint8_t *)(k < 2 ? in : pre) + (size_t)(k & 1) * MEM_PAGE;
    if (xcapBlobPut(dir, a, MEM_PAGE, &g->pre, &e)) die(3, "%s", e.what);
    if (k < 2) g->post = g->pre;
    else if (xcapBlobPut(dir, (const uint8_t *)post + (size_t)(k & 1) * MEM_PAGE, MEM_PAGE, &g->post, &e)) die(3, "%s", e.what);
  }
  if (xcapWrite(dir, &fx, &e)) die(2, "%s", e.what);
  printf("synthetic fixture written to %s (%u pages, compute %u groups)\n", dir, fx.npages, d->d.count[0]);
  free(in); free(pre); free(post); xcapFree(&fx);
  return 0;
}

static void summary(const XcapFixture *fx) {
  uint64_t lib = 0, sub = 0; uint32_t outs = 0;
  for (uint32_t i = 0; i < fx->npipes; i++) for (int s = 0; s < XCAP_STAGES; s++) lib += fx->pipes[i].lib_bytes[s];
  for (uint32_t i = 0; i < fx->nsubs; i++) { sub += fx->subs[i].bytes; outs += !xcapHashIsZero(&fx->subs[i].post); }
  for (uint32_t i = 0; i < fx->npages; i++) outs += !xcapHashIsZero(&fx->pages[i].post) && memcmp(&fx->pages[i].post, &fx->pages[i].pre, 32);
  printf("{\"fixture\":\"%s\",\"kind\":\"%s\",\"synthetic\":%u,\"source\":\"%s\",\"queue\":%llu,\"submission\":%llu,\"op\":%u,\"frame\":%llu,"
         "\"pipes\":%u,\"lib_bytes\":%llu,\"binds\":%u,\"pages\":%u,\"textures\":%u,\"views\":%u,\"subresources\":%u,\"tex_bytes\":%llu,\"rows\":%u,\"samplers\":%u,"
         "\"draws\":%u,\"pixels\":%u,\"changed_outputs\":%u}\n",
         fx->dir, fx->kind == XCAP_KIND_COMPUTE ? "compute" : "raster", fx->synthetic, fx->source, (unsigned long long)fx->queue, (unsigned long long)fx->submission, fx->op,
         (unsigned long long)fx->frame, fx->npipes, (unsigned long long)lib, fx->nbinds, fx->npages, fx->ntexs, fx->nviews, fx->nsubs, (unsigned long long)sub, fx->nrows,
         fx->nsamplers, fx->ndraws, fx->npixels, outs);
}

int main(int argc, char **argv) { @autoreleasepool {
  const char *dir = NULL, *msl = NULL, *mlib = NULL, *mflags = NULL, *cache = NULL, *attach = NULL, *synth = NULL;
  int gpu = 0, neg = 0, repeat = 0, from_msl = 0, expect_diff = 0, stage = -1; long pipe = -1, fm = 0;
  for (int i = 1; i < argc; i++) {
    const char *a = argv[i]; const char *v = i + 1 < argc ? argv[i + 1] : NULL;
#define ARG(name) (!strcmp(a, name) && v && (++i, 1))
    if (!strcmp(a, "--gpu")) gpu = 1;
    else if (!strcmp(a, "--neg")) neg = 1;
    else if (!strcmp(a, "--from-msl")) from_msl = 1;
    else if (!strcmp(a, "--expect-diff")) expect_diff = 1;
    else if (ARG("--repeat")) repeat = atoi(v);
    else if (ARG("--msl")) msl = v;
    else if (ARG("--metallib")) mlib = v;
    else if (ARG("--metal-flags")) mflags = v;
    else if (ARG("--cache")) cache = v;
    else if (ARG("--pipe")) pipe = strtol(v, NULL, 0);
    else if (ARG("--fm")) fm = strtol(v, NULL, 0);
    else if (ARG("--attach-msl")) attach = v;
    else if (ARG("--make-synthetic")) synth = v;
    else if (ARG("--stage")) stage = !strcmp(v, "compute") ? 0 : !strcmp(v, "geometry") ? 1 : !strcmp(v, "pixel") ? 2 : -2;
    else if (a[0] != '-' && !dir) dir = a;
    else die(2, "unknown argument %s (see the header of src/replay/xcap_replay.m)", a);
#undef ARG
  }
  if (synth) return make_synthetic(synth);
  if (!dir) die(2, "usage: xcap_replay <fixture> [--gpu] [--neg] [--repeat N] [--msl F|--metallib F|--from-msl] [--stage S] [--pipe ID] [--metal-flags F]");
  if (stage == -2) die(2, "--stage is compute, geometry or pixel");

  g_op = "load";
  XcapFixture fx; XcapErr e; XcapStatus st = xcapRead(dir, &fx, &e);
  if (st) die(2, "%s", e.what);
  if ((st = xcapVerifyBlobs(&fx, &e))) die(2, "%s", e.what);

  if (attach) {   // CPU: add MSL source to a pipeline stage.
    g_op = "attach-msl";
    if (pipe < 0 || stage < 0) die(2, "--attach-msl needs --pipe and --stage");
    NSData *t = [NSData dataWithContentsOfFile:@(attach)]; if (!t.length) die(2, "read %s", attach);
    XcapPipe *p = NULL; for (uint32_t i = 0; i < fx.npipes; i++) if (fx.pipes[i].id == (uint32_t)pipe) p = &fx.pipes[i];
    if (!p) die(2, "no pipe %ld", pipe);
    if (xcapBlobPut(dir, t.bytes, t.length, &p->msl[stage], &e)) die(3, "%s", e.what);
    p->msl_bytes[stage] = t.length; p->msl_fm[stage] = (uint32_t)fm;
    if (xcapWrite(dir, &fx, &e)) die(2, "%s", e.what);
    printf("attached %s (%lu bytes) to pipe %ld stage %d\n", attach, (unsigned long)t.length, pipe, stage);
    return 0;
  }
  if (!gpu) { summary(&fx); printf("xcap_replay: fixture OK (CPU check only; --gpu replays it)\n"); return 0; }

  signal(SIGALRM, watchdog); alarm(repeat > 0 ? 600 : 120);
  Swap sw = {0};
  if (msl || mlib || from_msl) {
    g_op = "swap";
    sw.set = 1;
    if (pipe < 0) {
      if (fx.kind != XCAP_KIND_COMPUTE) die(2, "a raster fixture needs --pipe for a kernel swap");
      pipe = fx.dispatches[0].pipe;
    }
    sw.pipe = (uint32_t)pipe; sw.stage = stage >= 0 ? stage : fx.kind == XCAP_KIND_COMPUTE ? XCAP_STAGE_COMPUTE : XCAP_STAGE_PIXEL;
    const XcapPipe *p = NULL; for (uint32_t i = 0; i < fx.npipes; i++) if (fx.pipes[i].id == sw.pipe) p = &fx.pipes[i];
    if (!p) die(2, "no pipe %u", sw.pipe);
    NSString *flags = mflags ? @(mflags) : fm_flags(p->msl_fm[sw.stage]);
    if (!flags) flags = @"-O1 -fno-fast-math -ffp-contract=off";
    if (mlib) sw.lib = [NSData dataWithContentsOfFile:@(mlib)];
    else if (msl) sw.lib = compile_msl([NSData dataWithContentsOfFile:@(msl)], flags, "alt");
    else {
      if (xcapHashIsZero(&p->msl[sw.stage])) die(2, "pipe %u has no MSL for that stage (use --attach-msl first)", sw.pipe);
      size_t n; void *t = blob(&fx, &p->msl[sw.stage], p->msl_bytes[sw.stage], &n);
      sw.lib = compile_msl([NSData dataWithBytesNoCopy:t length:n freeWhenDone:YES], flags, "own");
      XcapHash h; xcapHashBytes(sw.lib.bytes, sw.lib.length, &h);
      printf("{\"from_msl\":true,\"flags\":\"%s\",\"reproduces_captured_metallib\":%s}\n", flags.UTF8String, !memcmp(&h, &p->lib[sw.stage], 32) ? "true" : "false");
    }
    if (!sw.lib.length) die(2, "empty replacement library");
    fprintf(stderr, "xcap_replay: pipe %u stage %d library replaced (%lu bytes, flags \"%s\")\n", sw.pipe, sw.stage, (unsigned long)sw.lib.length, mlib ? "prebuilt" : flags.UTF8String);
  }

  g_op = "engine";
  id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
  if (!dev || ![dev supportsFamily:MTLGPUFamilyMetal4]) die(3, "Metal 4 device required");
  MemErr me; Mem *mem = memCreate((__bridge void *)dev, &me); if (!mem) die(3, "memCreate: %s", memText(me));
  char cdir[1100]; snprintf(cdir, sizeof cdir, "%s/.pcache", dir);
  ExecConfig cfg = {.flags = EXEC_CHECK_FATAL, .queues = 1, .view_rows = MAX(fx.view_rows, 1024u), .sampler_rows = MAX(fx.sampler_rows, 64u), .archive = cache ? cache : cdir, .fault = on_fault};
  ExecErr ee; Exec *exec = execCreate((__bridge void *)dev, mem, &cfg, &ee); if (!exec) die(3, "execCreate: %d", ee);
  Replay r = {.fx = &fx, .mem = mem, .exec = exec};
  setup_pages(&r); setup_textures(&r); setup_rows(&r); setup_pipes(&r, &sw); setup_stream(&r);

  // Timing: restore inputs, run with GPU timestamps, repeat.
  double *ms = repeat > 0 ? calloc((size_t)repeat, sizeof *ms) : NULL;
  int runs = repeat > 0 ? repeat : 1;
  for (int k = 0; k < runs; k++) {
    restore_pages(&r, k > 0); restore_textures(&r, k > 0);
    ExecTime drop[256]; while (execTimes(exec, drop, 256) == 256) {}
    if (!(neg && outputs_change(&fx))) run_op(&r, repeat > 0 ? EXEC_TIMES : 0);
    if (repeat > 0) {
      ExecTime t[256]; uint32_t n = execTimes(exec, t, 256); double s = 0;
      for (uint32_t i = 0; i < n && i < 256; i++) if (t[i].end > t[i].begin) s += t[i].end - t[i].begin;
      ms[k] = s * 1e3;
    }
  }
  if (atomic_load(&g_faults)) die(3, "exec reported %d fault(s), first: %s", atomic_load(&g_faults), g_fault);

  g_op = "compare";
  if (neg && !outputs_change(&fx)) r.flip_ref = 1;
  uint32_t compared = 0; st = xcapCheckOutputs(&fx, get_replayed, &r, &compared, &e);
  if (repeat > 0) {
    qsort(ms, (size_t)repeat, sizeof *ms, cmp_d);
    printf("{\"timing\":{\"runs\":%d,\"gpu_ms_min\":%.4f,\"gpu_ms_p50\":%.4f,\"gpu_ms_p95\":%.4f,\"gpu_ms_max\":%.4f}}\n", repeat, ms[0], ms[repeat / 2],
           ms[MIN(repeat - 1, (int)ceil(repeat * 0.95) - 1)], ms[repeat - 1]);
  }
  printf("{\"fixture\":\"%s\",\"kind\":\"%s\",\"synthetic\":%u,\"swapped\":%s,\"neg\":%s,\"compared\":%u,\"status\":\"%s\",\"detail\":\"%s\"}\n", dir,
         fx.kind == XCAP_KIND_COMPUTE ? "compute" : "raster", fx.synthetic, sw.set ? "true" : "false", neg ? (outputs_change(&fx) ? "\"dropped-op\"" : "\"mutated-reference\"") : "false",
         compared, xcapStatusName(st), st ? e.what : "");
  teardown_pages(&r);
  execDestroy(exec); memDestroy(mem);
  alarm(0);
  if (st == XCAP_E_OUTPUT_MISMATCH) {
    if (neg) { fprintf(stderr, "xcap_replay --neg: caught expected %s\n", e.what); return 1; }
    if (expect_diff) { fprintf(stderr, "xcap_replay: outputs differ (expected with --expect-diff): %s\n", e.what); return 0; }
    fprintf(stderr, "xcap_replay FAIL: %s\n", e.what); return 1;
  }
  if (st) die(2, "%s", e.what);
  if (neg) { fprintf(stderr, "xcap_replay --neg FAIL: negative control passed\n"); return 0; }
  printf("xcap_replay: PASS (%u outputs identical to the capture)\n", compared);
  return 0;
} }
