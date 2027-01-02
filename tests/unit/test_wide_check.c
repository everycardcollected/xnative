// Processor tests for set WIDE_CHECK. No Metal device or recording.
#define _DARWIN_C_SOURCE
#include "exec_wide_proof.h"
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

// Small guest memory with two descriptor tables, a record buffer and
// outputs. Page 8 can be remapped to the page holding the record keys.
typedef struct {
  uint32_t words[6*MEM_PAGE/4], root[768], heap[1025*6];
  uint64_t windows[1024];
  int alias, missing;
} Guest;
static int read_words(void *ctx, uint64_t va, uint32_t *out, unsigned n) {
  Guest *g = ctx;
  if (va < MEM_LO || va - MEM_LO + n*4 > sizeof g->words) return 0;
  memcpy(out, g->words + (va-MEM_LO)/4, n*4);
  return 1;
}
static uint32_t physical(void *ctx, uint64_t va) {
  Guest *g = ctx;
  unsigned p = (unsigned)((va-MEM_LO)/MEM_PAGE);
  if (p == 8 && g->alias) return 5;
  if (p == 9 && g->missing) return MEM_NONE;
  return p;
}
static XnWcSkip backing(void *ctx, uint32_t pg, void **buf, uint64_t *off) {
  *buf = ctx;
  *off = pg * MEM_PAGE;
  return WC_OK;
}
static void descriptor(uint32_t *w, uint32_t base, unsigned stride, unsigned n, unsigned mode) {
  w[0] = base; w[1] = 128 | (stride << 16); w[2] = n; w[3] = mode << 28;
}
static void handle(uint32_t *h, uint64_t va, uint32_t length) {
  h[0] = (uint32_t)va; h[1] = va >> 32; h[4] = length;
}
static void verify(Guest *m, XnWcGate *g) {
  g->passed = g->failed = 0;
  for (unsigned i = 0; i < g->n; i++) {
    const XnWcFact f = g->facts[i];
    uint32_t v = 0;
    if (f.kind == WC_MEMORY) CHECK(read_words(m, f.at, &v, 1));
    else if (f.kind == WC_ROOT) v = m->root[f.at/4];
    else if (f.kind == WC_STATIC) v = m->heap[6*m->root[107] + f.at/4];
    else if (f.kind == WC_HEAP) v = m->heap[f.at/4];
    else CHECK(0);
    if (v != f.value) { g->failed = i+1; return; }
  }
  memcpy(g->normal, g->grid, 12);
  memcpy(g->plant, g->grid, 12);
  g->plant[0] = g->grid[3];
  g->passed = g->n;
}
static void proofs(void) {
  static Guest m;
  static XnWcProof p;
  static XnWcPlan plan;
  uint32_t *u = m.root;
  u[4] = 65536; u[5] = 131072; u[6] = 2; u[7] = 2; u[10] = 196608;
  u[107] = 4; u[109] = 32; u[111] = 128;
  uint32_t *input = m.words + (u[4]+448)/4, *fixed = m.words + (u[5]+224)/4;
  uint32_t *key = m.words + (5*65536 + 2*128 + 60)/4;
  uint32_t *output = m.words + u[10]/4;
  key[0] = 0xff000001; key[32] = 3;
  descriptor(input, 5*65536, 128, 32, 0);
  descriptor(fixed, 6*65536, 12, 2048, 0);
  descriptor(output+8, 8*65536-4, 8, 1, 1);
  descriptor(output+24, 9*65536, 16, 100, 0);
  u[512] = 12*2048; u[513] = 128*32; u[130] = 128;
  uint32_t *slots = m.heap + u[107]*6;
  handle(slots, MEM_LO + 6*65536, u[512]);
  handle(slots+6, MEM_LO + 5*65536, u[513]);
  handle(m.heap + (2*u[109]+512)*6, MEM_LO, 0x40010000);
  XnWcMemory mem = {&m, u, MEM_LO, 0, u[109], m.windows, read_words, physical, backing};
  DxilAbi abi = {.flags=0x141, .n_res_heap=2,
    .res_heap={{.bp_slot=0xfffe,.user_word=5,.first_byte=224,.kind=DX_BIND_RAW_UAV},
               {.bp_slot=2,.kind=DX_BIND_RAW_SRV}}};
  ExecBindSlot bs[3] = {[2]={.user_word=4,.first_byte=448,.opcode_class=4}};
  XnWcBinding b[2];
  CHECK(xnWcFamily(0x8ae60179037f0ae6ull) == WC_SKIN && xnWcFamily(0x8ae60179037f0ae7ull) == WC_UNKNOWN);
  CHECK(xnWcBindings(WC_SKIN, &abi, bs, 3, b));
  abi.n_res_heap++;
  abi.res_heap[2].kind = DX_BIND_UAV;
  CHECK(!xnWcBindings(WC_SKIN, &abi, bs, 3, b));
  abi.n_res_heap--;
  CHECK(xnWcDescribe(&p, &mem, WC_SKIN, b) == WC_OK);
  CHECK(xnWcPages(&p, &mem, &plan) == WC_OK && plan.bytes == 4*MEM_PAGE);
  for (unsigned x = 2; x < 259; x++) {
    unsigned width = xnWcGrid(&p.gate, x, 3, 4, 256);
    CHECK(!xnWcVerified(&p.gate));
    verify(&m, &p.gate);
    CHECK(xnWcVerified(&p.gate) && p.gate.plant[0]*width == x*32-32);
    p.gate.plant[1]++;
    CHECK(!xnWcVerified(&p.gate));
    p.gate.passed = 0;
  }
  // Plant a stale value at every tested input, including the last key.
  for (unsigned i = 0; i < p.gate.n; i++) {
    xnWcGrid(&p.gate, 10, 1, 1, 256);
    p.gate.facts[i].value ^= 1;
    verify(&m, &p.gate);
    CHECK(!xnWcVerified(&p.gate) && !p.gate.normal[0] && !p.gate.plant[0] && p.gate.failed == i+1);
    p.gate.facts[i].value ^= 1;
  }
  m.alias = 1;
  CHECK(xnWcPages(&p, &mem, &plan) == WC_PROOF_ALIAS);
  m.alias = 0; m.missing = 1;
  CHECK(xnWcPages(&p, &mem, &plan) == WC_OK && plan.bytes == 3*MEM_PAGE);
  m.missing = 0;
  output[27] = 2u<<28;
  CHECK(xnWcDescribe(&p, &mem, WC_SKIN, b) == WC_PROOF_MODE);
  output[27] = 0;
  output[26] = WC_LIMIT/16+1;
  CHECK(xnWcDescribe(&p, &mem, WC_SKIN, b) == WC_TOO_BIG);
  u[7] = WC_RECORDS+1;
  CHECK(xnWcDescribe(&p, &mem, WC_SKIN, b) == WC_PROOF_RECORDS);
  u[7] = 1; u[10] = UINT32_MAX-31;
  CHECK(xnWcDescribe(&p, &mem, WC_SKIN, b) == WC_PROOF_INPUT);

  abi.flags = 0x341;
  for (unsigned i = 0; i < 2; i++) {
    abi.res_heap[i] = (DxilResEntry){.bp_slot=0xfffe,.user_word=4,.first_byte=768+32*i,.kind=DX_BIND_RAW_UAV};
    descriptor(m.words + (u[4]+768+32*i)/4, (8+i)*65536, 0, 65536, 3);
    handle(slots+6*i, MEM_LO+(8+i)*65536, 65536);
    u[512+i] = 65536;
  }
  CHECK(xnWcBindings(WC_PAIR, &abi, NULL, 0, b));
  CHECK(xnWcDescribe(&p, &mem, WC_PAIR, b) == WC_OK && p.nw == 1);
  CHECK(xnWcPages(&p, &mem, &plan) == WC_OK && plan.bytes == 2*MEM_PAGE);
  xnWcGrid(&p.gate, 11, 1, 1, 256);
  verify(&m, &p.gate);
  CHECK(xnWcVerified(&p.gate));
  u[513] = 0;
  memset(m.words + (u[4]+800)/4, 0, 16);
  CHECK(xnWcDescribe(&p, &mem, WC_PAIR, b) == WC_OK);
  CHECK(xnWcPages(&p, &mem, &plan) == WC_OK && plan.bytes == MEM_PAGE);
  descriptor(m.words + (u[4]+800)/4, 9*65536, 0, 65536, 3);
  u[513] = 65536;
  m.words[(u[4]+800)/4+3] = 1u<<28;
  CHECK(xnWcDescribe(&p, &mem, WC_PAIR, b) == WC_PROOF_MODE);
  p.nread = p.nw = 0;
  CHECK(xnWcOutput(&p, &mem, MEM_LO + 8*MEM_PAGE, WC_LIMIT) == WC_OK);
  CHECK(xnWcPages(&p, &mem, &plan) == WC_OK && plan.bytes == WC_LIMIT);
  CHECK(xnWcOutput(&p, &mem, MEM_LO + 8*MEM_PAGE + WC_LIMIT, 4) == WC_OK);
  CHECK(xnWcPages(&p, &mem, &plan) == WC_TOO_BIG);
  XnWcBook book = {0};
  XnWcRow *r = xnWcRow(&book, 1);
  r->needs_proof = 1;
  r->refused[WC_NO_PROOF] = 1;
  expect(&book, 0, "NOT CHECKED, largest 0 KiB | no write proof 1");
  r->refused[WC_NO_PROOF] = 0;
  r->selected = book.selected = r->completed.unproved = 1;
  expect(&book, 0, "NOT CHECKED, largest 0 KiB | live proof failed 1");
  xnWcFree(&book);
}

int main(void) {
  choice();
  ranges();
  proofs();
  for (int i = CLEAN; i <= WRONG_LAST; i++) simulate((enum Fault)i);
  printf("PASS %u checks, shader choice, physical ranges, write proofs, replay through check 72 and verdicts\n", cases);
}
