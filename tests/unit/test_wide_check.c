// Processor tests for set WIDE_CHECK. No Metal device or recording.
#define _DARWIN_C_SOURCE
#include "exec_wide_check.h"
#include <assert.h>

static unsigned cases;
#define CHECK(x) do { cases++; assert(x); } while (0)

static void choice(void) {
  uint32_t left = 2;
  CHECK(xnWcClaim(&left, 2) && left == 1);
  CHECK(!xnWcClaim(&left, 2) && left == 1);
  CHECK(xnWcClaim(&left, 1) && left == 0);
  CHECK(!xnWcClaim(&left, 0) && !xnWcClaim(&left, 1) && !left);
  left = UINT32_MAX;
  CHECK(xnWcClaim(&left, UINT32_MAX) && left == UINT32_MAX - 1);
  XnWcBook b = {0};
  // Twelve shaders arrive in the same order every picture. The four
  // behind the limit must get the next turn, even with repeated jobs.
  for (unsigned pic = 0; pic < 24; pic++) {
    unsigned took = 0;
    for (unsigned i = 0; i < 12; i++) {
      XnWcRow *r = xnWcRow(&b, i);
      int take = xnWcChoose(&b, r, pic);
      if (!pic) CHECK(take == (i < 8));
      if (pic == 1) CHECK(take == (i >= 8));
      if (take) {
        xnWcPick(&b, r, 64);
        took++;
      }
      CHECK(!xnWcChoose(&b, r, pic));
    }
    CHECK(took <= 8 && b.used == took);
  }
  CHECK(b.selected == 144);
  for (XnWcRow *r = b.rows; r; r = r->next) CHECK(r->selected == 12);
  XnWcRow *old = xnWcRow(&b, 2), *fresh = xnWcRow(&b, UINT64_C(0x100000002));
  CHECK(old != fresh && xnWcChoose(&b, fresh, 24));
  xnWcPick(&b, fresh, 64);
  CHECK(!xnWcChoose(&b, old, 24));
  CHECK(!xnWcChoose(&b, old, 25));
  CHECK(xnWcChoose(&b, old, 26));
  xnWcFree(&b);
}

typedef struct {
  uint32_t bad;
  unsigned scatter, calls;
  int backing[2];
} Memory;

static XnWcSkip page(void *context, uint32_t n, void **buffer, uint64_t *offset) {
  Memory *m = context;
  m->calls++;
  if (n == m->bad) return WC_ALIAS;
  if (n == m->bad + 1u) return WC_UNMAPPED;
  *buffer = &m->backing[m->scatter ? n % 2 : 0];
  *offset = (m->scatter ? (n ^ 3u) : n) * MEM_PAGE;
  return WC_OK;
}
static void ranges(void) {
  XnBdAcc a = {0};
  XnWcPlan p;
  Memory m = {.bad = MEM_PHYS_PAGES + 1u};
  CHECK(xnWcPlan(NULL, 0, page, &m, &p) == WC_BLIND);
  CHECK(xnWcPlan(&a, 0, page, &m, &p) == WC_EMPTY);
  a.nbw = 1;
  a.bw[0] = (XnBdRange){12, 12 + WC_LIMIT};
  CHECK(xnWcPlan(&a, 1, page, &m, &p) == WC_TEXTURE);
#define BAD(field, reason) do { a.field = 1; CHECK(xnWcPlan(&a, 0, page, &m, &p) == reason); a.field = 0; } while (0)
  BAD(alias, WC_ALIAS);
  BAD(buf_w_all, WC_UNBOUNDED);
  a.merged = 1; CHECK(xnWcRanges(&a, 0, &(uint32_t){0}) == WC_OK); a.merged = 0;
  BAD(inexact, WC_INEXACT);
  BAD(tex_w_all, WC_TEXTURE);
  BAD(ntw, WC_TEXTURE);
#undef BAD
  CHECK(m.calls == 0);
  a.buf_r_all = 1;  // the read set can be wider than the write set
  CHECK(xnWcPlan(&a, 0, page, &m, &p) == WC_OK);
  CHECK(p.bytes == WC_LIMIT && p.count == 1 && p.pieces[0].offset == 12 && p.pieces[0].bytes == WC_LIMIT);
  m.scatter = 1;
  CHECK(xnWcPlan(&a, 0, page, &m, &p) == WC_OK && p.count == WC_LIMIT / MEM_PAGE + 1);
  CHECK(p.pieces[0].bytes == MEM_PAGE - 12 && p.pieces[WC_LIMIT / MEM_PAGE].bytes == 12);
  a.bw[0].hi += 4;
  CHECK(xnWcPlan(&a, 0, page, &m, &p) == WC_TOO_BIG);
  a.bw[0] = (XnBdRange){0, WC_LIMIT};
  a.nbw = 2;
  a.bw[1] = (XnBdRange){WC_LIMIT + 4, WC_LIMIT + 8};
  CHECK(xnWcPlan(&a, 0, page, &m, &p) == WC_TOO_BIG);
  a.bw[1].lo = WC_LIMIT - 4;
  CHECK(xnWcPlan(&a, 0, page, &m, &p) == WC_BAD_RANGE);
  a.nbw = 1;
  const XnBdRange bad[] = {{0,0}, {60,4}, {1,4}, {4,7}, {0,UINT64_MAX}, {MEM_PAGE * MEM_PHYS_PAGES, MEM_PAGE * MEM_PHYS_PAGES + 4}};
  for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) {
    a.bw[0] = bad[i];
    CHECK(xnWcPlan(&a, 0, page, &m, &p) == WC_BAD_RANGE);
  }
  a.bw[0] = (XnBdRange){MEM_PAGE * MEM_PHYS_PAGES - 4, MEM_PAGE * MEM_PHYS_PAGES};
  CHECK(xnWcPlan(&a, 0, page, &m, &p) == WC_OK && p.bytes == 4);
  a.nbw = XN_BD_NRANGE;
  for (unsigned i = 0; i < a.nbw; i++) {
    const uint64_t at = (i * 10 + 1) * MEM_PAGE;
    a.bw[i] = (XnBdRange){at - 4, at + 8};
  }
  m.bad = 20;
  CHECK(xnWcPlan(&a, 0, page, &m, &p) == WC_ALIAS);
  m.bad = 19;
  CHECK(xnWcPlan(&a, 0, page, &m, &p) == WC_OK && p.count == 63 && p.bytes == 380);   // page 20 has no memory and is left out
  const XnBdAcc all = a;
  a.nbw = 1; a.bw[0] = (XnBdRange){20 * MEM_PAGE, 20 * MEM_PAGE + 64};
  CHECK(xnWcPlan(&a, 0, page, &m, &p) == WC_UNMAPPED);
  a = all;
  m.bad = MEM_PHYS_PAGES;
  CHECK(xnWcPlan(&a, 0, page, &m, &p) == WC_OK && p.count == 64 && p.bytes == 384);
  for (unsigned i = 0; i < p.count; i++) {
    const XnWcPiece *piece = &p.pieces[i];
    const unsigned n = (i / 2) * 10 + (i % 2);
    CHECK(piece->buffer == &m.backing[n % 2]);
    CHECK(piece->offset == (n ^ 3u) * MEM_PAGE + (i % 2 ? 0 : MEM_PAGE - 4));
    CHECK(piece->packed == 12 * (i / 2) + (i % 2 ? 4 : 0));
    CHECK(piece->bytes == (i % 2 ? 8 : 4));
  }
}

enum { WORDS = 96 };
static XnWcResult compare(const unsigned *before, const unsigned *normal, const unsigned *actual) {
  XnWcResult r = {.words=WORDS, .first=UINT32_MAX, .done=1};
  for (unsigned i = 0; i < WORDS; i++) {
    r.changed += normal[i] != before[i];
    if (actual[i] != normal[i] && !r.different++) {
      r.first = i;
      r.normal = normal[i];
      r.actual = actual[i];
    }
  }
  return r;
}

static void expect(const XnWcBook *b, int pass, const char *fragment) {
  char *text = NULL;
  size_t len;
  FILE *out = open_memstream(&text, &len);
  CHECK(out != NULL);
  CHECK(xnWcReport(b, out) == pass);
  CHECK(fclose(out) == 0);
  const char *total = strstr(text, "[WIDE_CHECK] total ");
  CHECK(total && strstr(total, pass ? " PASS " : " FAIL "));
  CHECK(!strstr(total + 1, "[WIDE_CHECK] total "));
  CHECK(strstr(text, fragment) != NULL);
  free(text);
}
enum Fault { CLEAN, WRONG_WIDE, NO_RESTORE, MISSED_PLANT, BAD_REPEAT, EMPTY, LOST, PARTIAL, WRONG_LAST };
static void simulate(enum Fault fault) {
  XnWcBook b = {0};
  XnWcRow *r = xnWcRow(&b, 0x1234);
  unsigned state[WORDS] = {0}, before[WORDS], normal[WORDS];
  for (unsigned k = 1; k <= 72; k++) {
    CHECK(xnWcChoose(&b, r, k));
    XnWcRun runs[WC_MODES];
    unsigned count = xnWcRuns(xnWcPick(&b, r, 64), WORDS, runs);
    CHECK(count == 1u + !(k % 8) + !(k % 9));
    CHECK(runs[count-1].mode == WC_WIDE && runs[count-1].threads == WORDS);
    memcpy(before, state, sizeof before);
    for (unsigned i = 0; i < WORDS; i++) state[i] += fault != EMPTY;
    memcpy(normal, state, sizeof normal);
    for (unsigned j = 0; j < count; j++) {
      unsigned mode = runs[j].mode;
      if (fault != NO_RESTORE) memcpy(state, before, sizeof state);
      unsigned n = mode == WC_REPEAT ? WORDS : runs[j].threads;
      if (mode == WC_PLANT) {
        CHECK(!(k % 9) && n == WORDS - 32);
        if (fault == MISSED_PLANT) n = WORDS;
      }
      if (mode == WC_REPEAT) CHECK(!(k % 8));
      if (fault == WRONG_LAST && mode == WC_WIDE && k == 72) n -= 32;
      for (unsigned i = 0; i < n; i++) state[i] += fault != EMPTY;
      if ((fault == WRONG_WIDE && mode == WC_WIDE) || (fault == BAD_REPEAT && mode == WC_REPEAT)) state[17] ^= 1;
      XnWcResult result = compare(before, normal, state);
      if (mode == WC_PLANT && fault == CLEAN) CHECK(result.different == 32 && result.first == 64);
      if (fault == LOST && k == 5) result.done = 0;
      if (fault == PARTIAL && k == 5) result.words--;
      xnWcRecord(&r->completed, k, mode, WORDS, &result);
    }
    if (fault == CLEAN) CHECK(!memcmp(normal, state, sizeof normal));
    if (k == 8 && fault == CLEAN) expect(&b, 0, "planted 0/0");
  }
  const char *wanted[] = {"total checks 72 changed 6912 different 0 repeats 9/0 planted 8/8 errors 0 PASS",
    "first wide ticket 1 byte 68 N 00000001 got 00000000", "different 6912", "planted 8/0",
    "repeats 9/9", "changed 0", "errors 1", "errors 1", "different 32"};
  expect(&b, fault == CLEAN, wanted[fault]);
  if (fault == CLEAN) {
    XnWcRow *empty = xnWcRow(&b, 5);
    empty->selected = 1;
    b.selected++;
    expect(&b, 0, "selected 73");
    empty->completed.checks = 1;
    expect(&b, 0, "0000000000000005 checks 1 changed 0");
  }
  xnWcFree(&b);
}

int main(void) {
  choice();
  ranges();
  for (int i = CLEAN; i <= WRONG_LAST; i++) simulate((enum Fault)i);
  printf("PASS %u checks, shader choice, physical ranges, replay through check 72, verdicts and eight planted faults\n", cases);
}
