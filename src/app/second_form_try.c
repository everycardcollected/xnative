// second_form_try.c: the dispatches of xnative_run --second-form (gfxSecondFormFile, gfx_pso_live.inc). A file of its own, linked by the program alone: it needs the engine and the memory, which many tests of the pipelines do without.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "exec.h"
#include "mem.h"
#include "gfx_front.h"

// The dispatches of gfxSecondFormFile, as the game gives them: indirect and with 0 groups, so everything up to the choice of the pipeline is real and the GPU has nothing to do. The buffers' descriptions are made up
// from the shader's own line in form_facts.tsv, each buffer in a place of its own. wrong: the first one with a stated stride has another.
enum { ST_PAGES = 8 };
typedef struct { Exec *exec; Mem *mem; uint64_t io, guest; uint32_t pages[ST_PAGES]; } SecondTry;
extern const char xn_form_facts_beg[];
extern uint32_t g_xn_form_facts;
static void stPut(const SecondTry *t, uint64_t va, const void *p, size_t n) { uint64_t bad = 0; void *h = memHostBegin(t->mem, va, n, MEM_W, &bad); if (h) { memcpy(h, p, n); memHostEnd(t->mem, va, n); } }
static void stSubmit(const SecondTry *t, ExecStream *s) { s->version = EXEC_VERSION; (void)execSubmit(t->exec, 0, s); execDrain(t->exec); }
static int stFacts(const SecondTry *t, int wrong) {   // 0: no line
  char id[20]; snprintf(id, sizeof id, "%016llx ", (unsigned long long)t->guest);
  const char *s = strstr(xn_form_facts_beg, id); if (!s) return 0;
  int n = 0, planted = 0;
  for (s += 17; *s && *s != '\n'; n++) {
    unsigned table = 0, off = 0, fmt = 0, stride = 4;
    if (sscanf(s, "t%u+%u", &table, &off) == 2) {
      const char *const e = s + strcspn(s, " \n"), *f = strstr(s, "fmt="), *r = strstr(s, "stride="), *k = strstr(s, "kind=");
      if (f && f < e) fmt = (unsigned)atoi(f + 4);
      if (r && r < e) stride = (unsigned)atoi(r + 7);
      const int plant = wrong && !planted && r && r < e; planted |= plant;
      const uint32_t view = k && k < e ? (uint32_t []){1u, 5u, 6u}[(k[5] - '0') % 3] : 0u;   // a picture: a format of the kind the line names (xnFormKind)
      const uint64_t at = (600ull << 30) + (uint64_t)(n + 1) * (1u << 20);
      const uint32_t d[4] = {(uint32_t)at, (uint32_t)(at >> 32) | (view ? view << 20 : (stride + (uint32_t)plant) << 16), 16u, fmt << 12 | 0xfacu | 1u << 28};
      stPut(t, t->io + table * 0x2000ull + off, d, sizeof d);
    }
    s += strcspn(s, " \n"); while (*s == ' ') s++;
  }
  return n;
}
static void stRun(const SecondTry *t, ExecHandle h) {
  static uint32_t user[64], none[3];
  for (uint32_t i = 0; i < 8u; i++) user[i] = (uint32_t)t->io + i * 0x2000u;
  const uint64_t args = t->io + 0x18000u; stPut(t, args, none, sizeof none);
  ExecBind b = {.compute = {.user_at = 0, .user_words = 64}, .view_heap = t->io, .sampler_heap = t->io};
  ExecDispatch d = {.pipeline = h, .flags = EXEC_DRAW_INDIRECT, .args_va = args, .args_stride = 12, .args_max = 1};
  ExecOp op = {EXEC_OP_DISPATCH, 0};
  stSubmit(t, &(ExecStream){.nops = 1, .ops = &op, .ndispatches = 1, .dispatches = &d, .nbinds = 1, .binds = &b, .upload = (const uint8_t *)user, .upload_bytes = sizeof user});
}
// h: the general pipeline of our own text; both: the converter's, with h to fall back to, as in the game. What each kind of dispatch adds to the counts; 1: all as it must be.
static int stLook(void *of, ExecHandle h, ExecHandle both, int ready, char out[400]) {
  static const char *const name[4] = {"facts hold", "a fact fails", "switched off", "facts hold again"};
  const SecondTry *const t = of;
  int ok = 1, n = 0;
  for (int k = 0; k < 4; k++) for (int w = 0; w < 2; w++) {
    uint64_t a[6], b[6]; const uint32_t mode = g_xn_form_facts;
    if (!stFacts(t, k == 1)) { snprintf(out, 400, "no line in form_facts.tsv"); return 0; }
    if (k == 2) __atomic_store_n(&g_xn_form_facts, 0u, __ATOMIC_RELAXED);
    execFormCounts(t->guest, a); stRun(t, w ? both : h); execFormCounts(t->guest, b);
    __atomic_store_n(&g_xn_form_facts, mode, __ATOMIC_RELAXED);
    const uint64_t held = b[0] - a[0], not = b[1] - a[1], ran = b[2] - a[2], second = b[5] - a[5], want = k == 0 || k == 3;
    const int good = held == want && not == (k == 1) && ran == (want && ready) && second == ran;
    ok &= good; n += snprintf(out + n, n < 380 ? (size_t)(400 - n) : 0u, "%s%s%s %llu/%llu/%llu%s", n ? ", " : "", w ? "" : name[k], w ? "converter's" : ":", (unsigned long long)held, (unsigned long long)not, (unsigned long long)second, good ? "" : " WRONG");
    if (n > 380) n = 380;
  }
  return ok;
}

static void stMap(const SecondTry *t, const uint32_t *pages) {
  ExecOp op = {EXEC_OP_MAP, 0}; ExecMap mp = {.va = t->io, .pages = ST_PAGES};
  stSubmit(t, &(ExecStream){.nops = 1, .ops = &op, .nmaps = 1, .maps = &mp, .npage_list = ST_PAGES, .page_list = pages});
}
static void *stOpen(Exec *exec, Mem *mem, uint64_t guest) {
  SecondTry *const t = calloc(1, sizeof *t); if (!t) return NULL;
  t->exec = exec; t->mem = mem; t->guest = guest;
  memSetGpuFallback(mem, 1);
  if (memReserve(mem, 0, (uint64_t)ST_PAGES * MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &t->io) != MEM_OK || memPages(mem, ST_PAGES, 1, t->pages) != MEM_OK) { free(t); return NULL; }   // the program ends soon
  for (uint32_t i = 1; i < ST_PAGES; i++) t->pages[i] = t->pages[0] + i;
  if (memMap(mem, t->io, t->pages, ST_PAGES, MEM_W) != MEM_OK) { free(t); return NULL; }
  stMap(t, t->pages);
  return t;
}
static void stUnmap(void *of) { uint32_t gone[ST_PAGES]; for (uint32_t i = 0; i < ST_PAGES; i++) gone[i] = MEM_NONE; stMap(of, gone); }
static void stClose(void *of) { SecondTry *const t = of; memRelease(t->mem, t->io, (uint64_t)ST_PAGES * MEM_PAGE); memFree(t->mem, t->pages[0], ST_PAGES); free(t); }
const GfxSecondTry g_second_try = {stOpen, stLook, stUnmap, stClose};
