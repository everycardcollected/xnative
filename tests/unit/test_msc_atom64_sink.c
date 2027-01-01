// Check when a 64-bit atomic can be skipped for a static texture slot.
#include "exec_msc_typeview.h"

#include <stdio.h>
#include <string.h>

static int g_fail, g_checks;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

// That guard, written out from emit2.c (static slot form).
static int legacy_guard(unsigned long long write_id, unsigned flags) {
  return write_id != 0ul && ((flags >> 12) & 3u) == 1u;
}
static int oracle(int sink_on, unsigned atom, int stat, unsigned long long wid, unsigned flags, unsigned ty) {
  if (!sink_on) return XN_A64_KEEP;
  if (atom != 2u) return XN_A64_KEEP;        // only DX_ATOM_U64 entries (void, bounds-guarded, exclusive use)
  if (!stat) return XN_A64_KEEP;             // gpuc never emits a dynamic atom64 view; fail closed anyway
  if (ty != 2u) return XN_A64_KEEP;          // MTLTextureType2D only (gpuc: dim == 2D)
  return legacy_guard(wid, flags) ? XN_A64_KEEP : XN_A64_SINK;
}

static unsigned sweep(void) {
  static const unsigned long long wids[] = {0ull, 1ull, 0x8000000000000000ull, 0x00000000deadbeefull};
  static const unsigned extra[] = {0u, 0x1u, 0x22du, 0x100u, 0xffff0fffu};   // other flag bits (incl. NULL-ish bits)
  unsigned bad = 0;
  for (int on = 0; on < 2; on++)
    for (unsigned atom = 0; atom < 4u; atom++)
      for (int stat = 0; stat < 2; stat++)
        for (unsigned w = 0; w < sizeof wids / sizeof wids[0]; w++)
          for (unsigned cls = 0; cls < 16u; cls++)
            for (unsigned e = 0; e < sizeof extra / sizeof extra[0]; e++)
              for (unsigned ty = 0; ty < 10u; ty++) {
                const unsigned flags = (extra[e] & ~(0xfu << 12)) | (cls << 12);
                const int want = oracle(on, atom, stat, wids[w], flags, ty);
                const int got = xnMscAtom64Route(on, atom, stat, wids[w], flags, ty);
                if (got != want) {
                  bad++;
                  CHECK(0, "on=%d atom=%u static=%d wid=%llx flags=0x%x ty=%u: got %d want %d", on, atom, stat,
                          wids[w], flags, ty, got, want);
                }
              }
  return bad;
}

static void test_named_cases(void) {
  // A row as the game has it: flags 0x22d (class bits 12..15 = 0: float), w1 0xc4000000, write id not zero.
  CHECK(xnMscAtom64Route(1, XN_ATOM_U64, 1, 0x1234ull, 0x22du, XN_TT_2D) == XN_A64_SINK, "row 4437 (float class) sinks");
  CHECK(xnMscAtom64Route(0, XN_ATOM_U64, 1, 0x1234ull, 0x22du, XN_TT_2D) == XN_A64_KEEP, "switch off keeps reason 8");
  CHECK(xnMscAtom64Route(1, XN_ATOM_U64, 1, 0ull, 0x0u, XN_TT_2D) == XN_A64_SINK, "null slot sinks (legacy skips)");
  CHECK(xnMscAtom64Route(1, XN_ATOM_U64, 1, 0x1234ull, 0x1000u, XN_TT_2D) == XN_A64_KEEP, "uint row: native path");
  CHECK(xnMscAtom64Route(1, XN_ATOM_U64, 1, 0x1234ull, 0x2000u, XN_TT_2D) == XN_A64_SINK, "sint row: legacy skips");
  CHECK(xnMscAtom64Route(1, 1u, 1, 0x1234ull, 0x22du, XN_TT_2D) == XN_A64_KEEP, "32-bit atomics never sink");
  CHECK(xnMscAtom64Route(1, 0u, 1, 0x1234ull, 0x22du, XN_TT_2D) == XN_A64_KEEP, "plain UAVs never sink");
  CHECK(xnMscAtom64Route(1, XN_ATOM_U64, 0, 0x1234ull, 0x22du, XN_TT_2D) == XN_A64_KEEP, "dynamic slots never sink");
  CHECK(xnMscAtom64Route(1, XN_ATOM_U64, 1, 0x1234ull, 0x22du, XN_TT_2D_ARRAY) == XN_A64_KEEP, "2DArray never sinks");
  CHECK(xnLegacyAtom64Runs(1ull, 0x1000u) && !xnLegacyAtom64Runs(0ull, 0x1000u) && !xnLegacyAtom64Runs(1ull, 0x3000u),
        "legacy guard: non-null and class exactly 1");
  CHECK(XN_SLOT_VCLS_SHIFT == 12u, "class shift mirrors NATIVE_SLOT_VCLS_SHIFT");
  // reason-7 site names: distinct, non-empty, bounded.
  for (uint32_t a = 0; a < XN_R7_N; a++) {
    CHECK(xnR7Name(a)[0] && strcmp(xnR7Name(a), "?"), "r7 name %u", a);
    for (uint32_t b = a + 1u; b < XN_R7_N; b++) CHECK(strcmp(xnR7Name(a), xnR7Name(b)), "r7 names %u/%u distinct", a, b);
  }
  CHECK(!strcmp(xnR7Name(XN_R7_N), "?"), "r7 name out of range");
}

int main(void) {
  CHECK(sweep() == 0u, "exhaustive sweep matches the legacy-guard oracle");
  test_named_cases();
  if (g_fail) { fprintf(stderr, "test_msc_atom64_sink: %d of %d checks FAILED\n", g_fail, g_checks); return 1; }
  printf("test_msc_atom64_sink: all %d checks passed\n", g_checks);
  return 0;
}
