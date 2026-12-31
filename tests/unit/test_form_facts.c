// Check the requirements for fast compute shaders against simulated memory and, optionally, recorded bindings.
#include "exec_form_facts.h"
#include "mem.h"
#include <time.h>
enum { MAX_PAGES = 64 };
struct Mem { uint32_t n; uint64_t va[MAX_PAGES]; uint8_t *page[MAX_PAGES]; uint64_t win[1024]; } mem;
static uint32_t failures, checks, first_page, end_page;
#define CHECK(c) do { checks++; if (!(c)) { failures++; fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); } } while (0)
uint32_t memGpuPageAt(Mem *m, uint64_t va) { for (uint32_t i = first_page; i < end_page; i++) if (m->va[i] == (va & ~(uint64_t)(MEM_PAGE - 1ull))) return i; return MEM_NONE; }
const void *memPagePinRead(Mem *m, uint32_t p, uint32_t off, uint32_t bytes) { (void)off; (void)bytes; return m->page[p]; }
void memPageUnpin(Mem *m, uint32_t p) { (void)m; (void)p; }
const uint64_t *memGpuWindowTableHost(Mem *m) { return m->win; }

static uint32_t user[16], w[XN_FORM_FACTS][8], at;
static ExecStream st = {.upload = (const uint8_t *)user, .upload_bytes = sizeof user};
static ExecStageData sd = {.user_words = 16};
static ExecNbDirtyTracker dirty;
static XnFormRow row;
static uint32_t check(void) { const ExecBind b = {.view_heap = MEM_LO}; return xnFormCheck(&row, &mem, &dirty, 5u, &b, &sd, &st, w, &at); }
static void put(uint32_t off, uint64_t base, uint32_t stride, uint32_t n, uint32_t w3, uint32_t hi) { const uint32_t d[4] = {(uint32_t)base, (uint32_t)(base >> 32) | stride << 16 | hi, n, w3}; memcpy(mem.page[0] + 0x2000 + off, d, 16); }
static int parse(const char *s) { static XnFormRow r; return xnFormParse(s, &r); }

static void made_up(void) {
  static uint8_t page[MEM_PAGE];
  mem.n = end_page = 1; mem.va[0] = MEM_LO; mem.page[0] = page;
  user[5] = 0x2000u; user[4] = 0x3000u;
  const uint64_t A = 600ull << 30, B = 601ull << 30;
  const uint32_t X = 0xfacu, W = 20u << 12 | X, U8 = 5u << 12 | X, OOB1 = 1u << 28;
  CHECK(xnFormParse("00000000000012ab allwrites t5+0:fmt=20|21|22,x,stride=4,plain t5+64:fmt=5,x,stride=1,plain,write,min=100 t5+128:fmt=62,xy,read t5+160:kind=1 t5+192:not=1 t5:read=464 u8:stride=16 # end\n", &row));
  CHECK(row.guest == 0x12abu && row.n == 7u && row.consts && row.f[0].fmt[0] == 7ull << 20 && row.f[2].channels == 2u && row.f[4].not_as == 2u && row.f[4].flags == 0u && row.f[5].min == 464u && !row.f[6].in_table);
#define GOOD() do { memset(&dirty, 0, sizeof dirty); put(0, A, 4, 1000, W | OOB1, 0); put(64, B, 1, 100, U8, 0); put(128, A + 0x100000u, 8, 10, 62u << 12 | X | OOB1, 0); put(160, 0x1234, 0, 0, 0, 5u << 20); put(192, A, 4, 9, W, 0); \
    user[8] = 0; user[9] = 16u << 16; user[10] = 1; user[11] = 0; user[5] = 0x2000u; } while (0)
  GOOD(); CHECK(check() == XN_FF_OK);
#define BAD(why, i, ...) do { GOOD(); __VA_ARGS__; CHECK(check() == (why) && at == (i)); } while (0)
#define FINE(...) do { GOOD(); __VA_ARGS__; CHECK(check() == XN_FF_OK); } while (0)
  for (uint32_t f = 0; f < 128u; f++) { GOOD(); put(0, A, 4, 1000, f << 12 | X | OOB1, 0); CHECK(check() == (f >= 20u && f <= 22u ? XN_FF_OK : XN_FF_FORMAT)); }
  for (uint32_t c = 0; c < 8u; c++) { GOOD(); put(0, A, 4, 1000, 20u << 12 | (X & ~7u) | c | OOB1, 0); CHECK(check() == (c == 4u ? XN_FF_OK : XN_FF_CHANNEL)); }
  FINE(put(0, A, 4, 1000, 20u << 12 | 4u | OOB1, 0));                                             // only the first channel is asked
  BAD(XN_FF_CHANNEL, 2, put(128, A + 0x100000u, 8, 10, 62u << 12 | (4u | 4u << 3) | OOB1, 0));    // the second one too
  BAD(XN_FF_STRIDE, 0, put(0, A, 8, 1000, W, 0));
  BAD(XN_FF_STRIDE, 6, user[9] = 0);
  BAD(XN_FF_ROWS, 0, put(0, A, 4, 1000, W, 1u << 31));
  BAD(XN_FF_ROWS, 0, put(0, A, 4, 1000, W, 1u << 30));
  BAD(XN_FF_ROWS, 0, put(0, A, 4, 1000, W | 1u << 23, 0));
  BAD(XN_FF_ROWS, 0, put(0, A, 4, 1000, W | 2u << 28, 0));
  BAD(XN_FF_ROWS, 0, put(0, A, 4, 1000, W | 3u << 28, 0));
  BAD(XN_FF_SIZE, 1, put(64, B, 1, 99, U8, 0));
  BAD(XN_FF_ALIGN, 0, put(0, A + 2u, 4, 1000, W, 0));
  FINE(put(64, B + 1u, 1, 100, U8, 0));
  BAD(XN_FF_BAND, 0, put(0, A - 4u, 4, 2, W, 0));
  FINE(put(0, A - 8u, 4, 2, W, 0));
  BAD(XN_FF_BAND, 0, put(0, 0, 4, 1000, W, 0));                                                   // no buffer: today's form knows what to do
  BAD(XN_FF_BAND, 0, put(0, A, 4, 1000, W, 0xc500u));                                             // the shader's own code, not an address of the game
  BAD(XN_FF_BAND, 0, put(0, 1020ull << 30, 4, 1000, W, 0));
  FINE(put(0, 1019ull << 30, 4, 1000, W, 0));
  BAD(XN_FF_KIND, 3, put(160, 0x1234, 0, 0, 0, 1u << 20));
  BAD(XN_FF_KIND, 3, put(160, 0x1234, 0, 0, 0, 0));
  { XnFormRow t; CHECK(xnFormParse("00000000000012ab t5+0:kind=0", &t)); uint32_t d[XN_FORM_FACTS][8] = {{0}}; const uint64_t tab[1] = {A};
    CHECK(xnFormHolds(&t, d, tab, &at) == XN_FF_OK); d[0][0] = 1u; CHECK(xnFormHolds(&t, d, tab, &at) == XN_FF_KIND); d[0][1] = 1u << 20; CHECK(xnFormHolds(&t, d, tab, &at) == XN_FF_OK); d[0][1] = 5u << 20; CHECK(xnFormHolds(&t, d, tab, &at) == XN_FF_KIND); }
  BAD(XN_FF_SAME, 4, put(192, B, 4, 9, W, 0));
  BAD(XN_FF_WRITTEN, 2, put(64, A + 0x100000u + 79u, 1, 100, U8, 0));                             // the last byte of what is read as constant memory
  FINE(put(64, A + 0x100000u + 80u, 1, 100, U8, 0));
  BAD(XN_FF_WRITTEN, 2, put(64, A + 0x100000u - 99u, 1, 100, U8, 0));
  FINE(put(64, A + 0x100000u - 100u, 1, 100, U8, 0));
  { XnFormRow t; CHECK(xnFormParse("00000000000012ab allwrites t5+64:plain,write t5:read=464", &t)); const uint64_t tab[2] = {A, A}; uint32_t d[XN_FORM_FACTS][8] = {{(uint32_t)A + 463u, (uint32_t)(A >> 32) | 1u << 16, 1u, 0}};
    CHECK(xnFormHolds(&t, d, tab, &at) == XN_FF_WRITTEN && at == 1u); d[0][0]++; CHECK(xnFormHolds(&t, d, tab, &at) == XN_FF_OK); }
  BAD(XN_FF_UNREAD, 0, execNbNoteGpuWrite(&dirty, MEM_LO + 0x2000u + 64u, 4u, 9u, 0u));                // a job of the GPU that is not done yet writes the description
  FINE(execNbNoteGpuWrite(&dirty, MEM_LO + 0x2000u + 64u, 4u, 5u, 0u));                                // done
  FINE(execNbNoteGpuWrite(&dirty, MEM_LO + 0x4000u, 4u, 9u, 0u));                                      // beside it
  GOOD(); sd.user_words = 11; CHECK(check() == XN_FF_UNREAD && at == 6u); sd.user_words = 16;
  { XnFormRow t; CHECK(xnFormParse("00000000000012ab t5+0:plain", &t)); uint32_t d[XN_FORM_FACTS][8] = {{(uint32_t)A, (uint32_t)(A >> 32), 1000u, 0}}; const uint64_t tab[1] = {A};   // rows of no length: a list of bytes, not of rows
    CHECK(xnFormHolds(&t, d, tab, &at) == XN_FF_ROWS); d[0][1] |= 4u << 16; CHECK(xnFormHolds(&t, d, tab, &at) == XN_FF_OK); }
  // buffers without an order between them: every pair, in both orders, first and last word
  { XnFormRow t; CHECK(xnFormParse("00000000000012ab t5+0:plain,write,apart t5+64:plain,write,apart t5+128:plain,write t5+160:plain,apart t5+192:plain,apart", &t)); CHECK(t.apart && !t.consts);
    const uint64_t tab[5] = {0}; uint32_t d[XN_FORM_FACTS][8];
#define AT(i, base, stride, rows) do { const uint64_t v_ = (base); d[i][0] = (uint32_t)v_; d[i][1] = (uint32_t)(v_ >> 32) | (uint32_t)(stride) << 16; d[i][2] = (rows); d[i][3] = 0; } while (0)
#define SPREAD() do { for (uint32_t q_ = 0; q_ < 5u; q_++) AT(q_, A + 0x10000u * (q_ + 1u), 4, 100); } while (0)
    SPREAD(); CHECK(xnFormHolds(&t, d, tab, &at) == XN_FF_OK);
    for (uint32_t i = 0; i < 5u; i++) for (uint32_t k = 0; k < 5u; k++) if (i != k) {
      const int bad = i != 2u && k != 2u && (i < 2u || k < 2u);   // both say apart and one of them is written
      const uint64_t base = A + 0x10000u * (k + 1u);
      const uint32_t last = i > k ? i : k;
#define ONE(place, hit) do { SPREAD(); AT(i, base + (place), 4, 100); const uint32_t y_ = xnFormHolds(&t, d, tab, &at); CHECK(y_ == (bad && (hit) ? XN_FF_OVERLAP : XN_FF_OK) && (!y_ || at == last)); } while (0)
      ONE(0, 1); ONE(396, 1); ONE(400, 0); ONE(-396ll, 1); ONE(-400ll, 0);
      SPREAD(); AT(i, base + 40u, 4, 0); CHECK(xnFormHolds(&t, d, tab, &at) == XN_FF_OK);                 // no rows, no memory
      SPREAD(); AT(i, base + 40u, 4, 1); CHECK(xnFormHolds(&t, d, tab, &at) == (bad ? XN_FF_OVERLAP : XN_FF_OK));   // inside the other one
      SPREAD(); AT(k, base, 1, 5); AT(i, base + 5u, 1, 8); CHECK(xnFormHolds(&t, d, tab, &at) == (bad ? XN_FF_OVERLAP : XN_FF_OK));   // other bytes, the same word
      SPREAD(); AT(k, base, 1, 5); AT(i, base + 8u, 1, 8); CHECK(xnFormHolds(&t, d, tab, &at) == XN_FF_OK);
    }
    SPREAD(); d[1][3] = 2u << 28; CHECK(xnFormHolds(&t, d, tab, &at) == XN_FF_ROWS && at == 1u); SPREAD(); d[1][3] = 3u << 28; CHECK(xnFormHolds(&t, d, tab, &at) == XN_FF_ROWS && at == 1u); }   // its size would bound nothing
  CHECK(!parse("00000000000012ab t5+0:write,apart")); CHECK(!parse("00000000000012ab t5:apart")); CHECK(!parse("00000000000012ab t5+0:apart")); CHECK(!parse("00000000000012ab t5+0:plain,write,apart t5+64:write"));
  CHECK(!parse("00000000000012ab allwrites t5+0:write t5:read=464")); CHECK(parse("00000000000012ab allwrites t5+0:write,plain t5:read=464")); CHECK(parse("00000000000012ab t5+0:write"));
  // lines that must not be read
  CHECK(!parse("12ab t5+0:x")); CHECK(!parse("00000000000012ab")); CHECK(!parse("00000000000012ab t5+0")); CHECK(!parse("00000000000012ab t5+0:fnt=5")); CHECK(!parse("00000000000012ab t5+2:x"));
  CHECK(!parse("00000000000012ab t5+0:fmt=128")); CHECK(!parse("00000000000012ab t5:plain")); CHECK(!parse("00000000000012ab t5+0:not=0")); CHECK(!parse("00000000000012ab t5+0:x;y"));
  CHECK(!parse("00000000000012ab t5+0:read")); CHECK(parse("00000000000012ab allwrites t5+0:read"));  // constant memory without a word on the writes
}
static uint64_t now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static void recorded(const char *path, XnFormRow *rows, uint32_t nrows) {
  FILE *f = fopen(path, "rb"); uint32_t n[2];
  if (!f || fread(n, 4, 2, f) != 2 || n[1] > MAX_PAGES) { failures++; fprintf(stderr, "cannot read %s\n", path); return; }
  struct { uint64_t guest, heap[2]; uint32_t user[16], first, end; char rec[16]; } j[64];
  if (n[0] > 64u || fread(j, sizeof j[0], n[0], f) != n[0]) { failures++; fclose(f); return; }
  for (uint32_t i = 0; i < n[1]; i++) { mem.page[i] = malloc(MEM_PAGE); if (fread(&mem.va[i], 8, 1, f) != 1 || fread(mem.page[i], 1, MEM_PAGE, f) != MEM_PAGE) failures++; }
  fclose(f);
  memset(&dirty, 0, sizeof dirty);
  for (uint32_t i = 0; i < 300u; i++) execNbNoteGpuWrite(&dirty, MEM_LO + 0x700000000ull + i * 0x100000ull, 4096u, 9u, 0u);   // GPU writes under way elsewhere, as in a game
  for (uint32_t i = 0; i < n[0]; i++) for (uint32_t k = 0; k < nrows; k++) if (rows[k].guest == j[i].guest) {
    memcpy(user, j[i].user, sizeof user); first_page = j[i].first; end_page = j[i].end;
    const ExecBind b = {.view_heap = j[i].heap[0], .sampler_heap = j[i].heap[1]};
    const uint32_t why = xnFormCheck(&rows[k], &mem, &dirty, 5u, &b, &sd, &st, w, &at);
    checks++; char name[24]; xnFormName(&rows[k].f[at], name);
    if (why) { failures++; fprintf(stderr, "FAIL %016llx in %s: %s, %s [%08x %08x %08x %08x]\n", (unsigned long long)j[i].guest, j[i].rec, name, kXnFormWhy[why], w[at][0], w[at][1], w[at][2], w[at][3]); }
    double best = 1e9; uint32_t sum = 0;
    for (uint32_t r = 0; r < 20u; r++) { const uint64_t t0 = now(); for (uint32_t q = 0; q < 20000u; q++) { user[15] = q; sum += xnFormCheck(&rows[k], &mem, &dirty, 5u, &b, &sd, &st, w, &at); } const double t = (double)(now() - t0) / 20000.0; if (t < best) best = t; }
    printf("%016llx %-9s %2u facts: %s, %.0f ns a check%s\n", (unsigned long long)j[i].guest, j[i].rec, rows[k].n, why ? "does NOT hold" : "holds", best, sum == 1u ? "!" : "");
  }
}
int main(int argc, char **argv) {
  static XnFormRow rows[XN_FORM_ROWS];
  made_up();
  { int g, c, f; void *const G = &g, *const C = &c, *const S = &f;   // the pick: general, a folder's copy, the row's second form
    CHECK(xnFormPick(G, G, S, 1u, 1, 0) == S);      // the facts hold
    CHECK(xnFormPick(G, G, S, 1u, 0, 0) == G);      // one doesn't
    CHECK(xnFormPick(G, G, NULL, 1u, 1, 0) == G);   // not ready yet
    CHECK(xnFormPick(G, G, S, 0u, 1, 0) == G);      // never without the check
    CHECK(xnFormPick(G, G, S, 1u, 1, 1) == G);      // a shader pack's shader runs: not ours to replace
    CHECK(xnFormPick(G, C, S, 1u, 1, 0) == C);      // a copy laid there goes first
    CHECK(xnFormPick(G, C, S, 1u, 0, 0) == G);
    CHECK(xnFormPick(G, C, NULL, 0u, 0, 0) == C); }   // a shader without a line, as before
  uint32_t n = 0; char line[4096];
  FILE *f = fopen("src/gfx/form_facts.tsv", "r"); CHECK(f != NULL);
  while (f && fgets(line, sizeof line, f)) if (*line != '#' && *line != '\n') { const int ok = xnFormParse(line, &rows[n]); CHECK(ok); if (!ok) fprintf(stderr, "%.60s\n", line); else n++; }
  if (f) fclose(f);
  CHECK(n >= 5u);
  if (argc > 1) recorded(argv[1], rows, n);
  printf("test_form_facts: %u checks, %u wrong: %s\n", checks, failures, failures ? "FAIL" : "PASS");
  return failures != 0;
}
