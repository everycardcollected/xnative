// The jobs that bring a texture's bytes back to guest memory before something reads them by address (src/gfx/gfx_raw_export.h): none may be dropped,
// or the reader (CopyBufferRegion, the input of a ray tracing build) gets old bytes. CPU only; stand-ins for texExportGpuRawRange / texJobsRange with
// the same contract: the full count, and the first min(n, max). --neg: a collector with fixed arrays, and the wrong order of questions; every loss
// must be seen (exit 1, "NEG CONTROL DETECTED ALL n/n").
#include "gfx_raw_export.h"
#include <stdio.h>
#include <string.h>

static int g_fail, g_checks;
#define CHECK(c) do { g_checks++; if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

// fake sources
typedef struct {
  uint32_t range_jobs;      // jobs reported for every raw range (texture id 1000 + k, va = range va + k * 256)
  uint32_t grow_once;       // extra jobs reported from the second call on (the source grew between the calls)
  uint32_t range_calls;
  uint32_t tex_jobs;        // jobs reported per written texture (va = tex * 4096 + k * 256), first `tex_dup` duplicate
  uint32_t tex_dup;         // of the range jobs (same texture / va / bytes): must be deduplicated
  uint32_t tex_calls;
} Src;

static void mk_job(GpuConvertJob *j, uint32_t tex, uint64_t va) {
  memset(j, 0, sizeof *j);
  j->texture = tex; j->va = va; j->bytes = 256;
}
static uint32_t range_src(void *ctx, uint64_t va, uint64_t bytes, GpuConvertJob *out, uint32_t max) {
  Src *s = ctx;
  (void)bytes;
  const uint32_t n = s->range_jobs + (s->range_calls++ ? s->grow_once : 0u);
  for (uint32_t k = 0; k < n && k < max; k++) mk_job(&out[k], 1000u + k, va + (uint64_t)k * 256u);
  return n;
}
static uint32_t tex_src(void *ctx, const GfxWrote *w, uint64_t lo, uint64_t hi, GpuConvertJob *out, uint32_t max) {
  Src *s = ctx;
  const uint32_t tex = w->tex;
  (void)hi;
  s->tex_calls++;
  for (uint32_t k = 0; k < s->tex_jobs && k < max; k++) {
    if (k < s->tex_dup) mk_job(&out[k], 1000u + k, lo + (uint64_t)k * 256u);   // == range_src job k
    else mk_job(&out[k], tex, (uint64_t)tex * 4096u + (uint64_t)k * 256u);
  }
  return s->tex_jobs;
}

// the planted fault: fixed arrays of 64 jobs and 128 ids, the rest is lost
static uint32_t legacy_collect(GpuConvertJob *out, uint32_t max, uint64_t va, uint64_t bytes, const GfxWrote *written,
                               uint32_t nwritten, Src *s) {
  uint32_t n = range_src(s, va, bytes, out, max);
  if (n > max) n = max;
  for (uint32_t k = 0; k < nwritten && n < max; k++) {
    GpuConvertJob tmp[64];
    uint32_t got = tex_src(s, &written[k], va, va + bytes, tmp, 64);
    if (got > 64) got = 64;
    for (uint32_t m = 0; m < got && n < max; m++) {
      int dup = 0;
      for (uint32_t p = 0; p < n && !dup; p++) dup = gfx_raw_job_same(&out[p], &tmp[m]);
      if (!dup) out[n++] = tmp[m];
    }
  }
  return n;
}
static uint32_t legacy_idset(uint32_t *at, uint32_t cap, const uint32_t *ids, uint32_t n) {
  uint32_t c = 0;
  for (uint32_t k = 0; k < n; k++) {
    int dup = 0;
    for (uint32_t m = 0; m < c && !dup; m++) dup = at[m] == ids[k];
    if (!dup && c < cap) at[c++] = ids[k];
  }
  return c;
}

// Every expected job present exactly once?
static int has_job(const GpuConvertJob *at, uint32_t n, uint32_t tex, uint64_t va) {
  uint32_t c = 0;
  for (uint32_t k = 0; k < n; k++) c += at[k].texture == tex && at[k].va == va && at[k].bytes == 256;
  return c == 1;
}
static int range_complete(const GpuConvertJob *at, uint32_t n, uint64_t va, uint32_t jobs) {
  for (uint32_t k = 0; k < jobs; k++) if (!has_job(at, n, 1000u + k, va + (uint64_t)k * 256u)) return 0;
  return 1;
}
static int tex_complete(const GpuConvertJob *at, uint32_t n, uint32_t tex, uint32_t jobs, uint32_t dup) {
  for (uint32_t k = dup; k < jobs; k++) if (!has_job(at, n, tex, (uint64_t)tex * 4096u + (uint64_t)k * 256u)) return 0;
  return 1;
}

// raw_export_over_64_jobs: one range over 200 parts that are on the GPU.
static int raw_export_over_64_jobs(int legacy) {
  Src s = {.range_jobs = 200};
  const uint64_t va = 0x8000000000ull;
  if (legacy) {
    GpuConvertJob out[64];
    const uint32_t n = legacy_collect(out, 64, va, 1u << 20, NULL, 0, &s);
    return n == 200 && range_complete(out, n, va, 200);
  }
  GpuConvertJob stack[64];
  GfxRawWb w;
  gfx_raw_wb_init(&w, stack, 64);
  gfx_raw_collect_range(&w, va, 1u << 20, NULL, 0, range_src, tex_src, &s);
  const int ok = w.n == 200 && range_complete(w.at, w.n, va, 200) && w.grew == 1 && w.heap && s.range_calls == 2;
  CHECK(w.n == 200); CHECK(w.grew == 1); CHECK(w.heap); CHECK(s.range_calls == 2);
  gfx_raw_wb_free(&w);
  return ok;
}

// Several ranges in one list (a BuildAS with many geometries): cumulative > 64 even though each range fits.
static int raw_export_many_ranges(int legacy) {
  Src s = {.range_jobs = 40};
  const uint64_t va[4] = {0x8000000000ull, 0x8000100000ull, 0x8000200000ull, 0x8000300000ull};
  if (legacy) {
    GpuConvertJob out[64];
    uint32_t n = 0;
    for (int r = 0; r < 4; r++) n += legacy_collect(out + n, 64 - n, va[r], 65536, NULL, 0, &s);
    int ok = n == 160;
    for (int r = 0; r < 4; r++) ok &= range_complete(out, n, va[r], 40);
    return ok;
  }
  GpuConvertJob stack[64];
  GfxRawWb w;
  gfx_raw_wb_init(&w, stack, 64);
  for (int r = 0; r < 4; r++) gfx_raw_collect_range(&w, va[r], 65536, NULL, 0, range_src, tex_src, &s);
  int ok = w.n == 160;
  for (int r = 0; r < 4; r++) ok &= range_complete(w.at, w.n, va[r], 40);
  CHECK(ok); CHECK(w.grew >= 1);
  gfx_raw_wb_free(&w);
  return ok;
}

// The batch's earlier writers: 70 jobs each over 3 textures, 5 of each duplicating the range's own jobs (dedup).
static int raw_export_batch_writers(int legacy) {
  Src s = {.range_jobs = 10, .tex_jobs = 70, .tex_dup = 5};
  const uint64_t va = 0x8000000000ull;
  const GfxWrote written[3] = {{7, {0}}, {8, {0}}, {9, {0}}};
  const uint32_t want = 10 + 3 * (70 - 5);
  if (legacy) {
    GpuConvertJob out[64];
    const uint32_t n = legacy_collect(out, 64, va, 1u << 20, written, 3, &s);
    int ok = n == want && range_complete(out, n, va, 10);
    for (int t = 0; t < 3; t++) ok &= tex_complete(out, n, written[t].tex, 70, 5);
    return ok;
  }
  GpuConvertJob stack[64];
  GfxRawWb w;
  gfx_raw_wb_init(&w, stack, 64);
  gfx_raw_collect_range(&w, va, 1u << 20, written, 3, range_src, tex_src, &s);
  int ok = w.n == want && range_complete(w.at, w.n, va, 10);
  for (int t = 0; t < 3; t++) ok &= tex_complete(w.at, w.n, written[t].tex, 70, 5);
  CHECK(w.n == want); CHECK(ok);
  gfx_raw_wb_free(&w);
  return ok;
}

// A source that grows between the sizing call and the fill call: the collector asks again (never takes a prefix).
static int raw_export_source_grows(int legacy) {
  Src s = {.range_jobs = 100, .grow_once = 30};
  const uint64_t va = 0x8000000000ull;
  if (legacy) {
    GpuConvertJob out[64];
    const uint32_t n = legacy_collect(out, 64, va, 1u << 20, NULL, 0, &s);
    return n == 130 && range_complete(out, n, va, 130);
  }
  GpuConvertJob stack[64];
  GfxRawWb w;
  gfx_raw_wb_init(&w, stack, 64);
  gfx_raw_collect_range(&w, va, 1u << 20, NULL, 0, range_src, tex_src, &s);
  const int ok = w.n == 130 && range_complete(w.at, w.n, va, 130);
  CHECK(ok); CHECK(w.grew == 2); CHECK(s.range_calls == 3);
  gfx_raw_wb_free(&w);
  return ok;
}

// written_over_128_ids: more than 128 different textures written in one batch.
static int written_over_128_ids(int legacy) {
  uint32_t ids[300];
  for (uint32_t k = 0; k < 300; k++) ids[k] = 1u + (k % 200u);   // 200 distinct, 100 repeats
  if (legacy) {
    uint32_t at[128];
    const uint32_t n = legacy_idset(at, 128, ids, 300);
    return n == 200;
  }
  GfxWrote stack[128];
  GfxWroteSet s;
  gfx_wrote_init(&s, stack, 128);
  for (uint32_t k = 0; k < 300; k++) gfx_wrote_add(&s, (GfxWrote){ids[k], {0}});
  int ok = s.n == 200 && s.grew == 1 && s.heap;
  for (uint32_t id = 1; id <= 200 && ok; id++) {
    uint32_t c = 0;
    for (uint32_t m = 0; m < s.n; m++) c += s.at[m].tex == id;
    ok = c == 1;
  }
  CHECK(ok);
  gfx_wrote_free(&s);
  return ok;
}

// A list's jobs and the parts that count as home afterwards, while the core changes between two questions (a write that ended is reported
// on another thread). A part that is listed without a job would count as home although nothing wrote it there.
typedef struct {
  uint32_t gpu;             // parts that the surface has newer, one bit each
  uint32_t after, on, off;  // behind the question number `after` these bits are set and cleared
  uint32_t asked, listed;
} Core;
static void core_asked(Core *c) { if (++c->asked == c->after) c->gpu = (c->gpu | c->on) & ~c->off; }
static void core_jobs(void *ctx, GfxRawWb *w) {
  Core *c = ctx;
  for (uint32_t k = 0; k < 32; k++) if (c->gpu >> k & 1) {
    gfx_raw_wb_reserve(w, w->n + 1);
    mk_job(&w->at[w->n++], 1 + k, (uint64_t)k * 16384u);
  }
  core_asked(c);
}
static int core_parts(void *ctx) {
  Core *c = ctx;
  c->listed = c->gpu;
  core_asked(c);
  return c->listed != 0;
}
static void legacy_home(GfxRawWb *w, GfxRawJobsFn jobs, GfxRawPartsFn parts, void *ctx) {   // the order before: jobs, then parts
  jobs(ctx, w);
  if (w->n) (void)parts(ctx);
}
static int home_case(int legacy, Core c, uint32_t want_jobs, uint32_t want_listed) {
  GpuConvertJob stack[2];
  GfxRawWb w;
  gfx_raw_wb_init(&w, stack, 2);
  (legacy ? legacy_home : gfx_raw_home)(&w, core_jobs, core_parts, &c);
  uint32_t jobs = 0, twice = 0;
  for (uint32_t k = 0; k < w.n; k++) { const uint32_t bit = 1u << (w.at[k].texture - 1u); twice |= jobs & bit; jobs |= bit; }
  gfx_raw_wb_free(&w);
  return !twice && jobs == want_jobs && c.listed == want_listed;
}
static int raw_export_late_report(int legacy) {
  int ok = home_case(legacy, (Core){.gpu = 1, .after = 1, .on = 6}, 7, 7);   // reported between the two questions: with its job
  if (legacy) return ok;
  ok &= home_case(0, (Core){.gpu = 1, .after = 2, .on = 6}, 7, 1);           // behind the listing: a job, and the surface keeps it
  ok &= home_case(0, (Core){.gpu = 7, .after = 1, .off = 7}, 7, 0);          // home by another way before the listing: the jobs do no harm
  ok &= home_case(0, (Core){.gpu = 7, .after = 2, .off = 7}, 0, 7);          // and behind it: nothing left to do
  ok &= home_case(0, (Core){.gpu = 0, .after = 1, .on = 6}, 0, 0);           // nothing at first: nothing is listed
  CHECK(ok);
  return ok;
}

// gfx_area_join never says less or more than the two together: every pair of areas of 3 levels and 4 slices, cell by cell.
static int covers(XnCohArea a, uint32_t level, uint32_t slice) {
  return (!a.levels || a.levels >> level & 1) && (!a.slices || (slice >= a.slice && slice < a.slice + a.slices));
}
static void areas_join_exactly(void) {
  XnCohArea all[256];
  uint32_t n = 0, joined = 0;
  for (uint32_t lv = 0; lv < 8; lv++) {
    all[n++] = (XnCohArea){lv, 0, 0};
    for (uint32_t s = 0; s < 4; s++) for (uint32_t k = 1; s + k <= 4; k++) all[n++] = (XnCohArea){lv, s, k};
  }
  int wrong = 0;
  for (uint32_t i = 0; i < n; i++) for (uint32_t j = 0; j < n; j++) {
    XnCohArea a = all[i];
    const int yes = gfx_area_join(&a, all[j]);
    joined += (uint32_t)yes;
    for (uint32_t lv = 0; lv < 4; lv++) for (uint32_t s = 0; s < 6; s++)
      wrong += covers(a, lv, s) != (covers(all[i], lv, s) || (yes && covers(all[j], lv, s)));
  }
  CHECK(!wrong); CHECK(joined > n);
  // A chain of levels, one after the other, stays one entry; two faces with different levels do not become one.
  GfxWrote stack[8];
  GfxWroteSet s;
  gfx_wrote_init(&s, stack, 8);
  for (uint32_t k = 0; k < 12; k++) gfx_wrote_add(&s, (GfxWrote){5, {1u << k, 0, 1}});
  CHECK(s.n == 1 && s.at[0].area.levels == 0xfff);
  gfx_wrote_add(&s, (GfxWrote){5, {1, 3, 1}});
  CHECK(s.n == 2);
}

// Small inputs stay on the caller's stack (no allocation on the common path) and empty ranges are no-ops.
static void raw_export_stack_path(void) {
  Src s = {.range_jobs = 12};
  GpuConvertJob stack[64];
  GfxRawWb w;
  gfx_raw_wb_init(&w, stack, 64);
  gfx_raw_collect_range(&w, 0, 4096, NULL, 0, range_src, tex_src, &s);   // va 0: no-op
  gfx_raw_collect_range(&w, 0x8000000000ull, 0, NULL, 0, range_src, tex_src, &s);   // 0 bytes: no-op
  CHECK(w.n == 0 && s.range_calls == 0);
  gfx_raw_collect_range(&w, 0x8000000000ull, 4096, NULL, 0, range_src, tex_src, &s);
  CHECK(w.n == 12 && !w.heap && w.at == stack && w.grew == 0 && s.range_calls == 1);
  gfx_raw_wb_free(&w);
}

int main(int argc, char **argv) {
  const int neg = argc > 1 && strcmp(argv[1], "--neg") == 0;
  static const struct { const char *name; int (*fn)(int); } T[] = {
      {"raw_export_over_64_jobs", raw_export_over_64_jobs},
      {"raw_export_many_ranges", raw_export_many_ranges},
      {"raw_export_batch_writers", raw_export_batch_writers},
      {"raw_export_source_grows", raw_export_source_grows},
      {"written_over_128_ids", written_over_128_ids},
      {"raw_export_late_report", raw_export_late_report},
  };
  const int nt = (int)(sizeof T / sizeof T[0]);
  if (neg) {
    int caught = 0;
    for (int i = 0; i < nt; i++) {
      const int lost = !T[i].fn(1);
      printf("  neg %-26s the old way %s\n", T[i].name, lost ? "LOSES jobs (caught)" : "complete (MISSED)");
      caught += lost;
    }
    if (caught == nt) { printf("test_gfx_raw_export --neg: NEG CONTROL DETECTED ALL %d/%d\n", caught, nt); return 1; }
    printf("test_gfx_raw_export --neg: only %d/%d detected\n", caught, nt);
    return 0;
  }
  for (int i = 0; i < nt; i++) {
    const int ok = T[i].fn(0);
    printf("%s %s\n", ok ? "PASS" : "FAIL", T[i].name);
    if (!ok) g_fail++;
  }
  raw_export_stack_path();
  areas_join_exactly();
  if (g_fail) { fprintf(stderr, "test_gfx_raw_export: %d failure(s)\n", g_fail); return 1; }
  printf("test_gfx_raw_export: all %d checks passed\n", g_checks + nt);
  return 0;
}
