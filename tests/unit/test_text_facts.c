// Drop each required binding in turn and check that exec_native_bind.c rejects the shader variant.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "exec_native_bind.h"
#include "mem.h"
enum { PAGES = 2 };
struct Mem { _Alignas(16) uint8_t page[PAGES][MEM_PAGE]; uint64_t win[1024]; } mem;
static uint32_t failures;
#define CHECK(c) do { if (!(c)) { failures++; fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); } } while (0)
uint32_t memGpuPageAt(Mem *m, uint64_t va) { (void)m; return va >= MEM_LO && va < MEM_LO + PAGES * (uint64_t)MEM_PAGE ? (uint32_t)((va - MEM_LO) / MEM_PAGE) : MEM_NONE; }
const void *memPagePinRead(Mem *m, uint32_t p, uint32_t off, uint32_t bytes) { (void)off; (void)bytes; return m->page[p]; }
void memPageUnpin(Mem *m, uint32_t p) { (void)m; (void)p; }
const uint64_t *memGpuWindowTableHost(Mem *m) { return m->win; }

#define BUF (MEM_LO + 8192)          // slot 0: a buffer
#define FETCH (MEM_LO + 8256 + 608) // the descriptor the shader loads itself: user word 1, byte 608
static uint32_t root[2];
static ExecStream s = {.upload = (const uint8_t *)root, .upload_bytes = sizeof root};
static NativeSlot slots[1];
static VariantProof seen;
static int holds(const VariantProof *req) {
  const ExecBind b = {.view_heap = MEM_LO & ~0xffffffffull};
  const ExecStageData sd = {.user_words = 2};
  const ExecBindSlot sl[1] = {{.user_word = 0, .space = BIND_SPACE_RESOURCE, .opcode_class = BIND_OP_BUFFER}};
  ExecNbCtx c = {.mem = &mem, .slots_buf = slots, .slots_buf_cap = 1, .plan_hash = 0x1234};
  uint64_t at = 0;
  root[0] = (uint32_t)BUF; root[1] = (uint32_t)(FETCH - 608);
  memset(&seen, 0, sizeof seen);
  if (execNbResolve(&c, &b, &sd, &s, sl, 1, &at, &seen) != EXEC_BIND_OK) return -1;
  const int ok = execNbTextHolds(&c, &b, &sd, &s, req, &seen);
  if (!ok && getenv("WHY")) execNbTextWhy(&c, &b, &sd, &s, req, &seen);
  return ok;
}
static void put(uint64_t va, uint32_t a, uint32_t b, uint32_t c, uint32_t d) { const uint32_t w[4] = {a, b, c, d}; memcpy(mem.page[0] + (va - MEM_LO), w, 16); }
int main(void) {
  setenv("XNATIVE_HEAVY", "1", 1);   // the whole list
  // a buffer in window 600 of 1 GB: rows of 48 bytes, 100 rows, bounds mode 0. The typed one: rows of 12 bytes, format 74 (three floats), channels in order.
  const uint64_t base = 600ull << 30;
  const uint32_t lo = (uint32_t)base + 256u, hi = (uint32_t)(base >> 32);
  const uint32_t XYZ1 = 4u | 5u << 3 | 6u << 6 | 1u << 9, XYZW = 0xfacu;
#define T(H, N, F) put(FETCH, lo, (H), (N), (F))
  uint64_t plan; uint32_t n; VariantProof req;
  const char *line = "00000000000012ab\t1\t0\t0\t0\t0\t1\t0\t0\t0\t0\t0\t0\t0\t0\t0\t0\t0\t0\t0\t0\t0\t1\t0\t0\t0\t4000:65535:0=48,fffe:1:608=3\n";
  CHECK(execNbTextParse(line, &plan, &n, &req) && plan == 0x12abu && n == 1u && req.nonnull_mask[0] == 1u && req.linear_buf_mask[0] == 1u && req.n_min_bufs == 2u && req.specialize == 1u);
  put(BUF, lo, hi | 48u << 16, 100, 0);
  T(hi | 12u << 16, 1000, 74u << 12 | XYZ1);
  CHECK(holds(&req) == 1);
  T(hi | 16u << 16, 1000, 77u << 12 | XYZW); CHECK(holds(&req) == 1);   // four of them are as good
  put(FETCH, 0, 0, 0, 0); CHECK(holds(&req) == 1);                       // no buffer: nothing is in range
  // the typed one
  T(hi | 12u << 16, 1000, 71u << 12 | XYZ1); CHECK(!holds(&req));       // another format
  T(hi | 12u << 16, 1000, 64u << 12 | XYZ1); CHECK(!holds(&req));       // two channels
  T(hi | 12u << 16, 1000, 74u << 12 | (5u | 4u << 3 | 6u << 6)); CHECK(!holds(&req));   // channels swapped
  T(hi | 12u << 16, 1000, 74u << 12 | (4u | 5u << 3 | 0u << 6)); CHECK(!holds(&req));   // a constant in the third
  T(hi | 12u << 16, 1000, 74u << 12 | XYZ1 | 1u << 28); CHECK(holds(&req) == 1);   // only the index is compared: the same for whole elements
  T(hi | 12u << 16, 1000, 74u << 12 | XYZ1 | 2u << 28); CHECK(!holds(&req));   // no bounds
  T(hi | 12u << 16, 1000, 74u << 12 | XYZ1 | 1u << 23); CHECK(!holds(&req));   // the lane is added to the index
  T(hi | 12u << 16 | 1u << 31, 1000, 74u << 12 | XYZ1); CHECK(!holds(&req));   // swizzled
  T(hi | 8u << 16, 1000, 74u << 12 | XYZ1); CHECK(!holds(&req));        // elements overlap: the last would read outside its row
  T(hi, 1000, 74u << 12 | XYZ1); CHECK(!holds(&req));                   // no rows
  T(hi | 12u << 16, 100u << 20, 74u << 12 | XYZ1); CHECK(!holds(&req)); // over the end of the window
  put(FETCH, lo + 2, hi | 12u << 16, 1000, 74u << 12 | XYZ1); CHECK(!holds(&req));   // not on a dword
  put(FETCH, lo, (hi & 0xffffff00u) | 0xc5u << 8 | 12u << 16, 1000, 74u << 12 | XYZ1); CHECK(!holds(&req));   // not an address of ours
  T(hi | 12u << 16, 1000, 74u << 12 | XYZ1); CHECK(holds(&req) == 1);
  // the slot
  put(BUF, lo, hi | 44u << 16, 100, 0); CHECK(!holds(&req));            // shorter rows
  put(BUF, lo, hi | 64u << 16, 100, 0); CHECK(holds(&req) == 1);
  put(BUF, lo, hi | 48u << 16, 100, 1u << 28); CHECK(holds(&req) == 1);
  put(BUF, lo, hi | 48u << 16, 100, 2u << 28); CHECK(!holds(&req));
  put(BUF, lo, hi | 48u << 16, 100, 3u << 28); CHECK(!holds(&req));
  put(BUF, lo, hi | 48u << 16 | 1u << 31, 100, 0); CHECK(!holds(&req));
  put(BUF, lo, hi | 48u << 16, 30u << 20, 0); CHECK(!holds(&req));      // over the end of the window
  put(BUF, lo + 1, hi | 48u << 16, 100, 0); CHECK(!holds(&req));
  put(BUF, 0, 0, 0, 0); CHECK(!holds(&req));
  put(BUF, lo, hi | 48u << 16, 100, 0); CHECK(holds(&req) == 1);
  // a descriptor on a page without memory reads as zeros, here as in the shader: no buffer
  { VariantProof far = req; far.min_bufs[1].first_byte = 0x7fff0000u; CHECK(holds(&far) == 1); }
  // four 16 bit floats: what the light beams have
  { VariantProof h = req; h.min_bufs[1].first_byte = 609; h.min_bufs[1].min_bytes = 4; h.min_bufs[1].user_word = 1;
    T(hi | 8u << 16, 320, 0x11047facu); CHECK(holds(&h) == 1); CHECK(!holds(&req));
    T(hi | 8u << 16, 320, 77u << 12 | XYZW); CHECK(!holds(&h));
    T(hi | 4u << 16, 320, 0x11047facu); CHECK(!holds(&h));
    T(hi | 8u << 16, 320, 71u << 12 | XYZ1); CHECK(!holds(&h));
    put(FETCH, 0, 0, 0, 0); CHECK(holds(&h) == 1); }
  // a compute shader's constant buffer and picture (tools/shaders/learn_text_facts.py states both)
  { const ExecBind b = {.view_heap = MEM_LO & ~0xffffffffull};
    const ExecStageData sd = {.user_words = 2};
    const ExecBindSlot two[2] = {{.user_word = 0, .space = BIND_SPACE_RESOURCE, .opcode_class = BIND_OP_CB}, {.user_word = 1, .space = BIND_SPACE_RESOURCE, .opcode_class = BIND_OP_VIEW}};
    static NativeSlot out[2]; static GpuViewRow rows[4]; VariantProof r2, got;
    const char *l2 = "00000000000012ab\t2\t0\t0\t0\t0\t2\t0\t0\t0\t2\t0\t0\t0\t0\t0\t0\t0\t0\t0\t0\t0\t0\t0\t0\t0\t0:65535:0=588\n";
    CHECK(execNbTextParse(l2, &plan, &n, &r2) && n == 2u && r2.float_view_mask[0] == 2u);
    root[0] = (uint32_t)BUF; root[1] = (uint32_t)(BUF + 64);
#define TWO(BYTES, FMT, READ, WRITE, GEN) ({ uint64_t at = 0; ExecNbCtx c = {.mem = &mem, .slots_buf = out, .slots_buf_cap = 2, .plan_hash = 0x1234, .view_shadow = rows, .views_live = rows, .view_rows = 4}; \
      put(BUF, lo, hi | 16u << 16, (BYTES) / 16u, 0); const uint32_t v[8] = {0x54230001u, 0, 0, 0, 2u, 7u, ~2u, 0}; memcpy(mem.page[0] + (BUF + 64 - MEM_LO), v, 32); \
      rows[2] = (GpuViewRow){.read = (READ), .write = (WRITE), .word1 = (uint32_t)(FMT) << 20, .generation = (GEN)}; memset(&got, 0, sizeof got); \
      execNbResolve(&c, &b, &sd, &s, two, 2, &at, &got) == EXEC_BIND_OK ? execNbTextHolds(&c, &b, &sd, &s, &r2, &got) : -1; })
    CHECK(TWO(592u, 77u, 5u, 0u, 7u) == 1);
    CHECK(TWO(576u, 77u, 5u, 0u, 7u) == 0);   // the constant buffer is a row too short
    CHECK(TWO(0u, 77u, 5u, 0u, 7u) == 0);     // and empty
    CHECK(TWO(592u, 75u, 5u, 0u, 7u) == 0);   // whole numbers
    CHECK(TWO(592u, 76u, 5u, 0u, 7u) == 0);
    CHECK(TWO(592u, 77u, 0u, 0u, 7u) == 0);   // no picture
    CHECK(TWO(592u, 77u, 0u, 5u, 7u) == 0);   // one that can only be written
    CHECK(TWO(592u, 77u, 5u, 0u, 8u) == 0);   // the row belongs to another picture by now
    CHECK(TWO(4096u, 77u, 5u, 0u, 7u) == 1); }
  CHECK(!execNbTextParse("12ab\t1\t0\n", &plan, &n, &req));
  CHECK(!execNbTextFacts(1u, 1u));
  printf("test_text_facts: %s\n", failures ? "FAIL" : "PASS");
  return failures != 0;
}
