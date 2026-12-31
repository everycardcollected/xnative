// test_dxil_alone.c: a compute program that dxil_alone.h calls the same for a lane that runs alone is the same. Every program is run by lane_sim.h with made-up inputs, all lanes together and each
// alone; a program with the proof may never differ, and no whole number may leave the range dxil_range.h gives it. CPU only; Apple's converter is not called.
// Also: with dxOwnAsks the 64 lanes stay together, but some questions are the lane's own. There a lane walks by its own answers, and must still come to everything else that concerns other lanes in the same order,
// bringing the same, as in the whole wave. DXIL_ALONE_EACH=1: also each question that is NOT the lane's own, made so by itself, to see how much the check notices.
//   test_dxil_alone [--blobs FILE]   small programs, each with the answer the proof must give; with a file of paths (one <hash>.c.bin a line) those programs of the game too
//   test_dxil_alone --neg [...]      for a build against a header with a planted fault (Makefile): must find something wrong (exit 0 when it does)
#include "compile/gpuc.h"
#include "lane_sim.h"
#include "backend/dxil_emit.h"
#include "backend/dxil_alone.h"
#include "shader.h"

static struct { int seen, proven, bad; char why[96]; SimTally t; unsigned asks, own; int ownbad; uint64_t code; SimTally o; } g;
static unsigned g_runs = 64;
static void onProgram(const V2Func *fn) {
  if (g.seen++) return;
  uint8_t *keep = dxOneLane(fn, 1);
  g.proven = keep && (dxAlone(fn, keep, 0, g.why) || dxAlone(fn, keep, 1, g.why));
  if (!keep) snprintf(g.why, sizeof g.why, "no such form");
  g.t = simCheck(fn, keep, g_runs, 20261229u);
  // Lanes that take a branch differently (odd) are something lane_sim.h can't follow. That says nothing about a program without a proof: it keeps the usual form. With a proof it is an error, and so is a proof no run could check.
  g.bad = g.t.range || (g.proven && (g.t.odd || g.t.met || g.t.differ || !g.t.same));
  free(keep);
  g.code = dxCodeHash(fn->c->p);
  // The other form (dxOwnAsks): the 64 threads stay together, and only questions nobody can tell are the lane's own.
  const gpuProgram *p = fn->c->p;
  if (!fn->wave64 || p->group[0] * p->group[1] * p->group[2] != 64u) return;
  uint8_t *own = calloc(fn->ninst + 1u, 1u);
  for (uint32_t i = 0; i < fn->ninst; i++) g.asks += !(fn->insts[i].flags & V2_F_DEAD) && fn->insts[i].kind == V2_OP_ANY;
  g.own = dxOwnAsks(fn, own);
  if (g.own) { g.o = simCheckBoth(fn, NULL, own, g_runs, 20261230u); g.ownbad = g.o.differ != 0u || !g.o.same; }
  if (g.own && getenv("DXIL_ALONE_EACH")) {   // the other way round: each question that stays with the group, made the lane's own by itself. The check should notice where it matters
    unsigned kept = 0, noticed = 0, parted = 0, quiet = 0, cover = 0;
    for (uint32_t i = 0; i < fn->ninst; i++) {
      if ((fn->insts[i].flags & V2_F_DEAD) || fn->insts[i].kind != V2_OP_ANY) continue;
      uint8_t *one = calloc(fn->ninst + 1u, 1u); one[i] = 1u;
      const SimTally t = simCheckBoth(fn, NULL, one, 64u, 7u + i);
      free(one);
      if (own[i]) { cover += t.parted != 0u; if (t.differ) printf("    question %u: alone it differs\n", i); }
      else { kept++; noticed += t.differ != 0u; parted += t.parted != 0u; quiet += t.parted && !t.differ; }
    }
    printf("    of the %u own ones the lane's answer was not the group's in %u; of %u kept ones it was not in %u, the check noticed %u, and saw no harm in %u\n", g.own, cover, kept, parted, noticed, quiet);
  }
  free(own);
}
static int noConverter(const uint8_t *d, size_t n) { (void)d; (void)n; return 1; }
int lanePairsNoText(const char *t, size_t n, const XnShaderFingerprint *fp, int inv, uint8_t **lib, size_t *bytes, char why[160]);
int lanePairsNoText(const char *t, size_t n, const XnShaderFingerprint *fp, int inv, uint8_t **lib, size_t *bytes, char why[160]) {
  (void)t; (void)n; (void)fp; (void)inv; *lib = NULL; *bytes = 0; snprintf(why, 160, "not compiled in this test"); return 0;
}

enum { VCC = 106, M0 = 124, EXEC = 126, V = 256 };
static uint32_t c[256], n;
static void w(uint32_t x) { c[n++] = x; }
static void vop1(unsigned op, unsigned vd, unsigned s) { w(0x7e000000u | vd << 17 | op << 9 | s); }
static void vop2(unsigned op, unsigned vd, unsigned s, unsigned v1) { w(op << 25 | vd << 17 | v1 << 9 | s); }
static void vopc(unsigned op, unsigned s, unsigned v1) { w(0x3eu << 25 | op << 17 | v1 << 9 | s); }          // -> vcc
static void sop1(unsigned op, unsigned sd, unsigned s) { w(0xbe800000u | sd << 16 | op << 8 | s); }
static void sop2(unsigned op, unsigned sd, unsigned a, unsigned b) { w(0x80000000u | op << 23 | sd << 16 | b << 8 | a); }
static void sopp(unsigned op, unsigned imm) { w(0xbf800000u | op << 16 | (imm & 0xffffu)); }
static void buf(int store, unsigned data) { w(0xe0000000u | (store ? 28u : 12u) << 18 | 1u << 13); w(0u | data << 8 | 5u << 16 | 128u << 24); }   // the buffer s[20:23], element v0
static void ds(unsigned op, unsigned addr, unsigned data, unsigned vd, unsigned off) { w(0xd8000000u | op << 18 | off); w(addr | data << 8 | vd << 24); }
enum { SAVE = 0x24, MOV64 = 0x04, MOV32 = 0x03, EXECZ = 8, EXECNZ = 9, BARRIER = 10, ADD = 0x25, AND = 0x1b, SHL = 0x1a, EQ = 0xc2, LT = 0xc1, GT = 0xc4 };

static void begin(void) {
  n = 0;
  w(0xf4000000u | 2u << 18 | 20u << 6 | 4u); w(0x7du << 25); sopp(12, 0xc07f);   // s[20:23] from s[8:9]
  buf(0, 8); sopp(12, 0); vop2(AND, 8, 128 + 7, 8);                              // v8 = element & 7
  vop2(ADD, 9, V + 8, 0);                                                        // v9 = v8 + lane
}
static void body(int k) {
  begin();
  if (k <= 2) {                    // if (v8 > 3) { v9 += 5; write }   1: a write for everybody inside; 2: a value for everybody inside
    vopc(LT, 128 + 3, 8); sop1(SAVE, 0, VCC); const uint32_t at = n; sopp(EXECZ, 0);
    if (k == 2) { sop1(MOV64, 2, EXEC); sop1(MOV64, EXEC, 0); }
    if (k == 1) { sop1(MOV64, 2, EXEC); sop1(MOV64, EXEC, 0); buf(1, 8); sop1(MOV64, EXEC, 2); }
    vop2(ADD, 9, 128 + 5, 9);
    c[at] |= n - at - 1u; sop1(MOV64, EXEC, 0); buf(1, 9);
  } else if (k <= 4) {             // the value v8 of the first lane, 3: one after the other; 4: once
    sop1(MOV64, 0, EXEC); const uint32_t top = n; vop1(2, 2, V + 8);
    if (k == 3) { vopc(EQ, 2, 8); sop1(SAVE, VCC, VCC); }
    vop2(ADD, 9, 2, 9); buf(1, 9);
    if (k == 3) { sop2(0x13, EXEC, EXEC, VCC); sopp(EXECNZ, top - n - 1u); sop1(MOV64, EXEC, 0); }
  } else if (k <= 6) {             // while (v8--) v9 += v8   6: and a count of the turns that goes on for everybody
    sop1(MOV64, 0, EXEC); sop1(MOV32, 4, 128); const uint32_t top = n;
    vopc(LT, 128, 8); sop1(SAVE, 2, VCC); const uint32_t at = n; sopp(EXECZ, 0);
    vop2(ADD, 9, V + 8, 9); vop2(ADD, 8, 193, 8); sop2(0, 4, 4, 129); sopp(2, top - n - 1u);
    c[at] |= n - at - 1u; sop1(MOV64, EXEC, 0); if (k == 6) vop2(ADD, 9, 4, 9); buf(1, 9);
  } else if (k == 7) {             // is any lane above 3? as a number
    vopc(LT, 128 + 3, 8); sop2(0x0f, 2, VCC, EXEC); sop2(0x0a, 4, 129, 128); vop2(ADD, 9, 4, 9); buf(1, 9);
  } else if (k <= 9) {             // group memory: written at the lane's own place, read at its neighbour's; 9: without a barrier (the translator puts one there itself)
    vop2(SHL, 10, 128 + 2, 0); sop1(MOV32, M0, 193); ds(13, 10, 9, 0, 0); if (k == 8) sopp(BARRIER, 0);
    vop2(0x1d, 11, 128 + 4, 10); ds(54, 11, 0, 9, 0); sopp(12, 0); vopc(LT, 128 + 3, 8); sop1(SAVE, 0, VCC); const uint32_t at = n; sopp(EXECZ, 0); vop2(ADD, 9, 129, 9); c[at] |= n - at - 1u; sop1(MOV64, EXEC, 0); buf(1, 9);
  } else if (k == 14 || k == 15) { // a number that is the same for all lanes picks one of two ifs; both go through one tail, which writes; 15: the first one switches every lane on before it goes there
    sop2(0x0e, 4, 10, 129); w(0xbf000000u | 6u << 16 | 128u << 8 | 4u); const uint32_t other = n; sopp(4, 0);
    vopc(LT, 128 + 3, 8); sop1(SAVE, 0, VCC); const uint32_t a1 = n; sopp(EXECZ, 0);
    if (k == 15) sop1(MOV64, EXEC, 0);
    vop1(1, 10, 128 + 5); const uint32_t j = n; sopp(2, 0);
    c[other] |= n - other - 1u; vopc(GT, 128 + 2, 8); sop1(SAVE, 0, VCC); const uint32_t a2 = n; sopp(EXECZ, 0);
    vop1(1, 10, 128 + 9);
    c[j] |= n - j - 1u; vop2(ADD, 9, V + 10, 9); buf(1, 9);
    c[a1] |= n - a1 - 1u; c[a2] |= n - a2 - 1u; sop1(MOV64, EXEC, 0); buf(1, 8);
  } else if (k == 16) {            // an if makes a value for everybody, and just the lanes that were not in it use it
    vop1(1, 10, 128); vopc(LT, 128 + 3, 8); sop1(SAVE, 0, VCC); sop1(MOV64, 2, EXEC); const uint32_t at = n; sopp(EXECZ, 0);
    sop1(MOV64, EXEC, 0); vop1(1, 10, 128 + 5); c[at] |= n - at - 1u;
    sop2(0x15, EXEC, 0, 2); vop2(ADD, 9, V + 10, 9); sop1(MOV64, EXEC, 0); buf(1, 9);
  } else if (k == 17) {            // two sides, and not the same answer in every lane: one side when any lane wants it, else the other
    vopc(LT, 128 + 3, 8); sop1(SAVE, 0, VCC); sop1(MOV64, EXEC, 0); sop2(0x0f, 2, VCC, 0); const uint32_t at = n; sopp(4, 0);
    vop2(ADD, 9, 128 + 5, 9); const uint32_t j = n; sopp(2, 0); c[at] |= n - at - 1u; vop2(ADD, 9, 128 + 7, 9); c[j] |= n - j - 1u; buf(1, 9);
  } else if (k == 18) {            // an if with a barrier in it still asks the whole group: lanes that are not in it come along, and a second question in there is not settled for them
    vopc(EQ, 128 + 1, 8); sop1(MOV64, 6, VCC); vopc(LT, 128 + 3, 8); sop2(0x11, 6, 6, VCC); sop1(SAVE, 0, VCC); const uint32_t at = n; sopp(EXECZ, 0); sopp(BARRIER, 0); sop1(MOV64, EXEC, 0);
    sop2(0x0f, 2, 6, 0); const uint32_t other = n; sopp(4, 0); vop2(ADD, 9, 128 + 5, 9); const uint32_t j = n; sopp(2, 0); c[other] |= n - other - 1u; vop2(ADD, 9, 128 + 7, 9); c[j] |= n - j - 1u;
    c[at] |= n - at - 1u; buf(1, 9);
  } else if (k == 19 || k == 20) { // a loop with a mask at its head and a question with two sides about it. 19: only lanes in the mask come round; 20: all lanes go round, in the mask or not
    vopc(LT, 128 + 3, 8); sop1(MOV64, 0, EXEC); sop2(0x0f, 6, VCC, 0); sop1(MOV32, 4, 128); uint32_t at = n;
    if (k == 19) { sop1(MOV64, EXEC, 6); at = n; sopp(EXECZ, 0); }
    const uint32_t top = n; sop2(0x0f, 2, 6, 0); const uint32_t other = n; sopp(4, 0); sop1(MOV32, 5, 128 + 5); const uint32_t j = n; sopp(2, 0); c[other] |= n - other - 1u; sop1(MOV32, 5, 128 + 7); c[j] |= n - j - 1u;
    vop2(ADD, 9, 5, 9); vop2(ADD, 8, 193, 8); vopc(LT, 128 + 3, 8); sop2(0x0f, 6, 6, VCC);
    if (k == 19) { sop1(MOV64, EXEC, 6); sopp(EXECNZ, top - n - 1u); c[at] |= n - at - 1u; }
    else { sop2(0, 4, 4, 129); w(0xbf000000u | 6u << 16 | (128u + 4u) << 8 | 4u); sopp(4, top - n - 1u); }
    sop1(MOV64, EXEC, 0); buf(1, 9);
  } else if (k == 21 || k == 22) { // inside a loop: "any lane on that is not in M?", M the lanes on before the loop, or none, by a number that is the same for all. 21: lanes only leave the loop.
    // 22: after a turn every lane is on; what the others do there nobody reads, but they answer the question
    vopc(LT, 128 + 3, 8); sop1(SAVE, 0, VCC); sop1(MOV64, 8, EXEC); const uint32_t at = n; sopp(EXECZ, 0); sopp(0, 0);
    sop2(0x0e, 4, 10, 129); w(0xd4000000u | 0xc1u << 16 | 2u); w(128u | 4u << 9); sop1(MOV32, 7, 128);
    const uint32_t top = n; sop2(0x15, VCC, EXEC, 2); const uint32_t skip = n; sopp(7, 0); vop2(ADD, 9, 128 + 5, 9); c[skip] |= n - skip - 1u;
    vop2(ADD, 8, 193, 8);
    if (k == 21) { vopc(LT, 128 + 3, 8); sop2(0x0f, EXEC, EXEC, VCC); sopp(EXECNZ, top - n - 1u); }
    else { sop1(MOV64, EXEC, 0); sop2(0, 7, 7, 129); w(0xbf000000u | 6u << 16 | (128u + 4u) << 8 | 7u); sopp(4, top - n - 1u); }
    sop1(MOV64, EXEC, 8); buf(1, 9); c[at] |= n - at - 1u;
  } else if (k == 23) {            // two turns, the same for all lanes, of an exchange through group memory: a barrier in a loop
    vop2(SHL, 10, 128 + 2, 0); vop2(0x1d, 11, 128 + 4, 10); sop1(MOV32, M0, 193); sop1(MOV32, 4, 128); const uint32_t top = n;
    ds(13, 10, 9, 0, 0); sopp(BARRIER, 0); ds(54, 11, 0, 12, 0); sopp(12, 0); vop2(ADD, 9, V + 12, 9); sopp(BARRIER, 0);
    sop2(0, 4, 4, 129); w(0xbf000000u | 6u << 16 | (128u + 2u) << 8 | 4u); sopp(4, top - n - 1u); buf(1, 9);
  } else if (k == 24 || k == 25) { // the first lane's v10, a number that goes through a loop. 24: with the same steps in every lane; 25: with one step only for some lanes, by a mask
    vop1(1, 10, 128 + 1); sop1(MOV32, 4, 128); vopc(LT, 128 + 3, 8); sop1(MOV64, 0, VCC); const uint32_t top = n;
    if (k == 25) { sop1(MOV64, 2, EXEC); sop1(MOV64, EXEC, 0); }
    vop2(ADD, 10, V + 10, 10); if (k == 25) sop1(MOV64, EXEC, 2);
    sop2(0, 4, 4, 129); w(0xbf000000u | 6u << 16 | (128u + 3u) << 8 | 4u); sopp(4, top - n - 1u);
    vop1(2, 5, V + 10); vop2(ADD, 9, 5, 9); buf(1, 9);
  } else if (k == 26) {            // the first lane's v10, 1 or, when any lane wants it, 5 for everybody: alike in all lanes, but only while the lanes take the same way
    vop1(1, 10, 128 + 1); vopc(LT, 128 + 3, 8); sop1(SAVE, 0, VCC); sop1(MOV64, EXEC, 0); sop2(0x0f, 2, VCC, 0); const uint32_t at = n; sopp(4, 0); vop1(1, 10, 128 + 5); c[at] |= n - at - 1u;
    vop1(2, 5, V + 10); vop2(ADD, 9, 5, 9); buf(1, 9);
  } else if (k == 27) {            // while any lane wants another turn, each with a barrier: a lane that is done still comes along
    vop2(ADD, 8, 129, 8); sop1(MOV64, 0, EXEC); const uint32_t top = n; sopp(BARRIER, 0); vop2(ADD, 9, V + 8, 9); vop2(ADD, 8, 193, 8); vopc(LT, 128, 8); sop1(SAVE, 2, VCC); sopp(EXECNZ, top - n - 1u); sop1(MOV64, EXEC, 0); buf(1, 9);
  } else if (k == 28) {            // if (any lane) { its own lanes: v9 += 5 }, and the same answer once more as a number for everybody
    vopc(LT, 128 + 3, 8); sop1(SAVE, 0, VCC); sop2(0x0a, 5, 128 + 5, 128 + 7); const uint32_t at = n; sopp(4, 0); vop2(ADD, 9, 128 + 5, 9); c[at] |= n - at - 1u; sop1(MOV64, EXEC, 0); vop2(ADD, 9, 5, 9); buf(1, 9);
  } else if (k == 29) {            // if (v8 > 3) { if (v8 > 5) v9 += 5; v9 += the first of these lanes' v8 }: the look at another lane is in the last block of the skipped part
    vopc(LT, 128 + 3, 8); sop1(SAVE, 0, VCC); const uint32_t at = n; sopp(EXECZ, 0); vopc(LT, 128 + 5, 8); sop1(SAVE, 2, VCC); const uint32_t in = n; sopp(EXECZ, 0); vop2(ADD, 9, 128 + 5, 9); c[in] |= n - in - 1u;
    sop1(MOV64, EXEC, 2); vop1(2, 5, V + 8); vop2(ADD, 9, 5, 9); c[at] |= n - at - 1u; sop1(MOV64, EXEC, 0); buf(1, 9);
  } else if (k == 30) {            // group memory written at the lane's own place, then at its neighbour's, no barrier: the second write stands everywhere
    vop2(SHL, 10, 128 + 2, 0); vop2(0x1d, 11, 128 + 4, 10); sop1(MOV32, M0, 193); ds(13, 10, 9, 0, 0); ds(13, 11, 8, 0, 0); sopp(BARRIER, 0); ds(54, 10, 0, 9, 0); sopp(12, 0); buf(1, 9);
  } else if (k >= 35 && k <= 37) { // two writes without a barrier that never meet. 35: every lane its own eight bytes, first the one half, then the other; 36: the second write behind the places of all lanes; 37: at the next lane's place
    vop2(SHL, 10, 128 + (k == 35 ? 3 : 2), 0); sop1(MOV32, M0, 193); ds(13, 10, 9, 0, 0); ds(13, 10, 8, 0, k == 36 ? 256 : 4); sopp(BARRIER, 0); ds(54, 10, 0, 9, 0); sopp(12, 0); buf(1, 9);
  } else if (k == 38 || k == 39) { // a loop in which each lane writes places 64 further on while they lie below 128, the lanes' own by turns; 39: 32 further on, where another lane has written
    vop1(1, 10, V + 0); sop1(MOV32, M0, 193); sop1(MOV64, 0, EXEC); vopc(GT, 255, 10); w(128); sop1(SAVE, 2, VCC); const uint32_t top = n;
    vop2(SHL, 11, 128 + 2, 10); ds(13, 11, 9, 0, 0); vop2(ADD, 10, k == 38 ? 192 : 160, 10); vopc(GT, 255, 10); w(128); sop2(0x0f, EXEC, EXEC, VCC); sopp(EXECNZ, top - n - 1u);
    sop1(MOV64, EXEC, 0); sopp(BARRIER, 0); vop2(SHL, 11, 128 + 2, 0); ds(54, 11, 0, 9, 0); sopp(12, 0); buf(1, 9);
  } else if (k == 40) {            // the same, but lanes that are done keep writing where they stopped, and that is where all wrote before the loop
    vop1(1, 12, 255); w(532); sop1(MOV32, M0, 193); ds(13, 12, 8, 0, 0);
    vop1(1, 10, V + 0); sop1(MOV64, 0, EXEC); vopc(GT, 255, 10); w(130); sop1(MOV64, 6, VCC); sop1(MOV32, 4, 128); const uint32_t top = n;
    vop2(SHL, 11, 128 + 2, 10); ds(13, 11, 9, 0, 0); sop1(MOV64, EXEC, 6); vop2(ADD, 10, 192, 10); vopc(GT, 255, 10); w(130); sop2(0x0f, 6, 6, VCC); sop1(MOV64, EXEC, 0);
    sop2(0, 4, 4, 129); w(0xbf000000u | 6u << 16 | (128u + 4u) << 8 | 4u); sopp(4, top - n - 1u); sopp(BARRIER, 0); vop2(SHL, 11, 128 + 2, 0); ds(54, 11, 0, 9, 0); sopp(12, 0); buf(1, 9);
  } else if (k == 41 || k == 42) { // places with gaps: eight lanes in a row, then a gap of eight places. 41: the second write goes into the gap; 42: four places on, where another lane of the row has written
    vop2(0x1b, 10, 128 + 7, 0); vop2(0x1b, 11, 128 + 56, 0); vop2(SHL, 11, 128 + 1, 11); vop2(0x1c, 10, V + 11, 10); vop2(SHL, 10, 128 + 2, 10); vop2(0x1c, 11, 128 + (k == 41 ? 32 : 16), 10);
    sop1(MOV32, M0, 193); ds(13, 10, 9, 0, 0); ds(13, 11, 8, 0, 0); sopp(BARRIER, 0); ds(54, 10, 0, 9, 0); sopp(12, 0); buf(1, 9);
  } else if (k == 31 || k == 32) { // the first lane's v10, which each turn of a loop makes one more for the lanes of a mask, read by the lanes of that mask. 31: the mask is from before the loop; 32: each turn has its own, and lanes come in later
    vop1(1, 10, 128 + 1); sop1(MOV32, 4, 128); sop1(MOV64, 0, EXEC); if (k == 31) vopc(LT, 128 + 3, 8);
    sop1(MOV64, 2, VCC); const uint32_t top = n; if (k == 32) { vopc(GT, 4, 8); sop1(MOV64, 2, VCC); }
    sop1(SAVE, 6, 2); vop2(ADD, 10, 129, 10); const uint32_t at = n; sopp(EXECZ, 0); if (k == 32) { vop1(2, 5, V + 10); vop2(ADD, 9, 5, 9); } c[at] |= n - at - 1u; sop1(MOV64, EXEC, 0);
    sop2(0, 4, 4, 129); w(0xbf000000u | 6u << 16 | (128u + 5u) << 8 | 4u); sopp(4, top - n - 1u);
    if (k == 31) { sop1(SAVE, 6, 2); const uint32_t in = n; sopp(EXECZ, 0); vop1(2, 5, V + 10); vop2(ADD, 9, 5, 9); c[in] |= n - in - 1u; sop1(MOV64, EXEC, 0); }
    buf(1, 9);
  } else if (k == 33 || k == 34) { // the first lane's v10, 5 for the lanes of A and 1 for the others, read by the lanes of a mask a number picks. 33: A or no lane; 34: A or every lane
    vopc(LT, 128 + 3, 8); vop1(1, 10, 128 + 1); sop1(SAVE, 0, VCC); vop1(1, 10, 128 + 5); sop1(MOV64, EXEC, 0);
    sop2(0x0e, 4, 10, 129); w(0xbf000000u | 6u << 16 | 128u << 8 | 4u); sop2(0x0b, 2, VCC, k == 33 ? 128 : EXEC);
    sop1(SAVE, 6, 2); const uint32_t at = n; sopp(EXECZ, 0); vop1(2, 5, V + 10); vop2(ADD, 9, 5, 9); c[at] |= n - at - 1u; sop1(MOV64, EXEC, 0); buf(1, 9);
  } else if (k >= 43 && k <= 46) { // lanes above 3 are on, the others come along. A mask that holds these lanes or none, by a number alike for all, picks one of two sides.
    // 44: one side adds for everybody; 45: the first one writes for everybody; 46: the mask is not alike: it holds the lanes above 5
    vopc(LT, 128 + 3, 8); sop1(SAVE, 0, VCC);
    if (k == 46) { vopc(LT, 128 + 5, 8); sop1(MOV64, 2, VCC); } else { sop2(0x0e, 4, 10, 129); w(0xbf000000u | 6u << 16 | 128u << 8 | 4u); sop2(0x0b, 2, EXEC, 128); }
    sop2(0x15, VCC, EXEC, 2); const uint32_t at = n; sopp(6, 0);
    vop2(ADD, 9, 128 + 5, 9); if (k == 45) { sop1(MOV64, 6, EXEC); sop1(MOV64, EXEC, 0); buf(1, 8); sop1(MOV64, EXEC, 6); }
    const uint32_t j = n; sopp(2, 0); c[at] |= n - at - 1u;
    if (k == 44) { sop1(MOV64, 6, EXEC); sop1(MOV64, EXEC, 0); } vop2(ADD, 9, 128 + 7, 9); if (k == 44) sop1(MOV64, EXEC, 6);
    c[j] |= n - j - 1u; sop1(MOV64, EXEC, 0); buf(1, 9);
  } else if (k == 47 || k == 48) { // one question before two ifs. 48: the second one adds for everybody
    vopc(LT, 128 + 3, 8); sop1(SAVE, 0, VCC); const uint32_t a1 = n; sopp(6, 0); vop2(ADD, 9, 128 + 5, 9); c[a1] |= n - a1 - 1u;
    const uint32_t a2 = n; sopp(6, 0); if (k == 48) sop1(MOV64, EXEC, 0); vop2(ADD, 9, 128 + 3, 9); c[a2] |= n - a2 - 1u; sop1(MOV64, EXEC, 0); buf(1, 9);
  } else if (k >= 11) {            // v9 += v8 of the lane beside it in its group of four; 12: inside an if; 13: of a number an if made for everybody
    if (k == 11) sop1(0x0a, EXEC, EXEC);
    vop1(1, 10, V + 8); vopc(LT, 128 + 3, 8); sop1(SAVE, 0, VCC); const uint32_t at = n; sopp(EXECZ, 0);
    if (k == 13) { sop1(MOV64, EXEC, 0); vop2(ADD, 10, 128 + 5, 10); }
    if (k != 12) { c[at] |= n - at - 1u; sop1(MOV64, EXEC, 0); }
    vop1(1, 11, 250); w(10u | 0xb1u << 8 | 1u << 19 | 0xffu << 24); vop2(ADD, 9, V + 11, 9);
    if (k == 12) c[at] |= n - at - 1u;
    sop1(MOV64, EXEC, 0); buf(1, 9);
  } else {                         // the first lane's s4, a number that is the same in every lane only if a join is looked at from every side
    sop1(MOV32, 5, 193); vop1(1, 10, 193); vopc(LT, 128 + 3, 8); sop1(SAVE, 0, VCC); const uint32_t at = n; sopp(EXECZ, 0); vop1(1, 10, V + 9); c[at] |= n - at - 1u; sop1(MOV64, EXEC, 0);
    vop1(2, 4, V + 10); vop2(ADD, 9, 4, 9); buf(1, 9);
  }
  sopp(1, 0);
}
// proven: 2 whatever dxAlone says, see kOwn; 1 yes, 0 no, and alone it must come out different; -1 no: two lanes come to one place in group memory without a barrier. lane_sim.h counts that, but nothing comes out different: to it group memory is one unknown a step.
static const struct { const char *what; int proven; } kSmall[] = {
  {"if with a write and a value of its own lanes", 1}, {"if with a write for everybody", 0}, {"if with a value for everybody", 0}, {"the lanes' values one after the other", 1}, {"the first lane's value", 0},
  {"loop while any lane wants to", 1}, {"loop that counts for everybody", 0}, {"any lane, as a number", 0}, {"group memory with a barrier", 1}, {"group memory without one", 1}, {"the first lane's value from a join", 0},
  {"the lane beside it", 1}, {"the lane beside it, inside an if", 1}, {"the lane beside it, a number made for everybody", 0},
  {"two ifs with one tail", 1}, {"two ifs with one tail, every lane on in it", 0}, {"a value for everybody, read by the others", 0}, {"two sides, any lane decides", 0},
  {"a barrier in an if, and a question in there", 0}, {"a mask at the head of a loop", 1}, {"a mask at the head of a loop for everybody", 0},
  {"a loop of lanes that were on before it", 1}, {"a loop that switches every lane on", 0},
  {"a barrier in a loop, as many turns for all", 1}, {"the first lane's value, the same steps in all", 1}, {"the first lane's value, a step for some", 0}, {"the first lane's value, a way for some", 0},
  {"a barrier in a loop while any lane wants to", 1}, {"any lane decides, and as a number", 0}, {"the first lane deep inside an if", 0},
  {"group memory written twice without a barrier", -1}, {"the first lane's value, a step for the lanes that read it", 1}, {"the first lane's value, lanes come in later", 0},
  {"the first lane's value, a number picks A or none", 1}, {"the first lane's value, a number picks A or all", 0},
  {"group memory written twice, two halves", 1}, {"group memory written twice, two parts", 1}, {"group memory written twice, the next lane's place", -1},
  {"group memory in a loop, the lane's own places", 1}, {"group memory in a loop, another lane's place", -1}, {"group memory in a loop, lanes that are done", -1},
  {"group memory written twice, into gaps between the lanes", 1}, {"group memory written twice, past the gap", -1},
  {"two sides, a common condition decides", 2}, {"two sides, the other one for everybody", 2}, {"two sides, this one writes for everybody", 2}, {"two sides, the lanes themselves decide", 2},
  {"one question before two ifs", 2}, {"one question before two ifs, one for everybody", 2}};
static const unsigned kOwn[] = {1, 0, 0, 0, 1, 0};   // from case 43 on: how many questions dxOwnAsks must find
static int small(int neg) {
  int wrong = 0;
  for (unsigned k = 0; k < sizeof kSmall / sizeof kSmall[0]; k++) {
    body((int)k);
    gpuInit init[] = {{GPU_IN_USER, 0, 8, 8, 0}, {GPU_IN_LOCAL_ID, 1, 0, 1, 0}}; gpuProgram p; memset(&p, 0, sizeof p);
    p.stage = GPU_COMPUTE; p.code = c; p.words = n; p.flags = GPU_F_DX10_CLAMP; p.float_mode = 0xc0; p.sgprs = 64; p.vgprs = 16; p.lds_bytes = 512; p.group[0] = 64; p.group[1] = p.group[2] = 1; p.init = init; p.ninit = 2; p.user_words = 8;
    gpuOptions o = {.fast_math = 1, .native_bind = 1, .disable_hw_rt = 1, .tg64_mode = 2}; gpuResult r = {0};
    memset(&g, 0, sizeof g); (void)gpuCompile(&p, &o, &r);
    // Without a proof the program must really come out different alone: otherwise it says nothing about the proof.
    const int want = kSmall[k].proven;
    const int miss = !g.seen || g.bad || g.ownbad || (want != 2 && (g.proven != (want > 0) || (!want && !g.t.differ) || (want < 0 && !g.t.met))) || (k >= 43u && (g.own != kOwn[k - 43u] || (g.own && !g.o.parted)));
    if (miss || !neg) printf("  %-46s %s%s%s, alone different in %u of %u runs%s\n", kSmall[k].what, g.proven ? "proven" : "refused", g.proven ? "" : ": ", g.proven ? "" : g.why, g.t.differ, g.t.runs, miss ? "   WRONG" : "");
    if ((miss || !neg) && g.asks) printf("      %u of %u questions the lane's own: %u of %u runs differ, own answer not the group's %llu times%s\n", g.own, g.asks, g.o.differ, g.o.runs, (unsigned long long)g.o.parted, g.ownbad ? "   WRONG" : "");
    if (!g.seen) printf("    %s\n", r.why);
    gpuFree(&r); wrong += miss;
  }
  return wrong;
}
// Counted loops (dxRangeCounted): every kind of compare, on either side, on the counter before or after its step, at the end of the loop or at its head, with starts, steps and ends of all sorts, also ones
// that never meet. lane_sim.h watches that no number leaves its range; here also that the range is the smallest one where start and end are fixed.
static struct { int seen; uint32_t lo, hi; unsigned heads; int ends; } h;
static uint32_t rnd(uint32_t *x) { *x ^= *x << 13; *x ^= *x >> 17; *x ^= *x << 5; return *x; }
static void onLoop(const V2Func *fn) {
  if (h.seen++) return;
  if (h.ends) g.t = simCheckBoth(fn, NULL, NULL, 2u, 5u);   // a loop without an end is not run
  for (uint32_t i = 0; i < fn->ninst; i++) {
    const V2Inst *in = &fn->insts[i];
    if (in->kind != V2_OP_PHI || (in->flags & V2_F_DEAD) || !fn->blocks[in->block].header || in->nargs != 2u || in->type == V2_T_BOOL || in->reg != 4u) continue;   // the counter is in s4
    const DxRange r = dxRange(fn, in->dst); h.heads++; h.lo = r.lo; h.hi = r.hi;
  }
}
static unsigned small7(int x) { return x < 0 ? 192u + (unsigned)-x : 128u + (unsigned)x; }   // a whole number from -16 to 64 in the instruction itself
static int loops(int neg) {
  uint32_t x = 0x1229u; unsigned found = 0, tight = 0, outside = 0, loose = 0, ends = 0, missed = 0; gpuc2DxilFuncTap = onLoop;
  for (unsigned t = 0; t < 6000u; t++) {
    const int start = (int)(rnd(&x) % 5u ? rnd(&x) % 20u : 0u) - (rnd(&x) % 8u ? 0 : 9), step = 1 + (int)(rnd(&x) % 7u), end = (int)(rnd(&x) % 41u) - (rnd(&x) % 8u ? 0 : 9);
    const unsigned op = rnd(&x) % 12u, shape = rnd(&x) % 4u, turned = rnd(&x) & 1u, go = rnd(&x) & 1u, open = rnd(&x) % 6u;   // open 0: the end is a number from memory, 0 to 15; 1: the start, 0 to 3
    begin(); vop2(SHL, 10, 128 + 2, 0); sop1(MOV32, 7, 128); sop2(0x0e, 11, 10, 128 + 15); sop2(0x0e, 6, 10, 128 + 3);
    sop1(MOV32, 4, open == 1u ? 6u : small7(start)); const unsigned stop = open ? small7(end) : 11u;
    const uint32_t top = n; uint32_t out = 0;
#define COMPARE(r) w(0xbf000000u | op << 16 | (turned ? (r) : stop) << 8 | (turned ? stop : (r)))
    if (shape == 2u) { COMPARE(4u); out = n; sopp(4u + go, 0); }                                   // the head asks, and leaves
    vop2(ADD, 9, 4, 9); buf(1, 9);
    if (shape == 3u) { COMPARE(4u); const uint32_t j = n; sopp(4u + go, 0); vop2(ADD, 9, 129, 9); c[j] |= n - j - 1u; }   // the compare decides only about a part of the turn: it says nothing about the counter
    if (shape == 1u) sop1(MOV32, 5, 4);
    sop2(0, 4, 4, small7(step));
    if (shape <= 1u) { COMPARE(shape ? 5u : 4u); sopp(4u + go, top - n - 1u); }
    if (shape == 2u) { sopp(2, top - n - 1u); c[out] |= n - out - 1u; }
    if (shape == 3u) { sop2(0, 7, 7, 129); w(0xbf000000u | 6u << 16 | (128u + 40u) << 8 | 7u); sopp(4, top - n - 1u); }
#undef COMPARE
    buf(1, 9); sopp(1, 0);
    // What the counter really does, for each start and end it can have.
    uint32_t lo = UINT32_MAX, hi = 0; int ended = 1;
    for (int q = 0; shape != 3u && q < (open == 0u ? 16 : open == 1u ? 4 : 1); q++) {
      uint32_t s4 = open == 1u ? (uint32_t)q : (uint32_t)start; const uint32_t e = open == 0u ? (uint32_t)q : (uint32_t)end; unsigned turns = 0;
      for (;; turns++) {
        if (s4 < lo) lo = s4;
        if (s4 > hi) hi = s4;
        const uint32_t v = shape == 0u ? s4 + (uint32_t)step : s4, a = turned ? e : v, b = turned ? v : e;
        const int32_t sa = (int32_t)a, sb = (int32_t)b;
        const int is = op == 0u || op == 6u ? a == b : op == 1u || op == 7u ? a != b : op == 2u ? sa > sb : op == 3u ? sa >= sb : op == 4u ? sa < sb : op == 5u ? sa <= sb : op == 8u ? a > b : op == 9u ? a >= b : op == 10u ? a < b : a <= b;
        if (shape == 2u ? (unsigned)is == go : (unsigned)is != go) break;
        if (turns > 300u) { ended = 0; break; }
        s4 += (uint32_t)step;
      }
    }
    gpuInit init[] = {{GPU_IN_USER, 0, 8, 8, 0}, {GPU_IN_LOCAL_ID, 1, 0, 1, 0}}; gpuProgram p; memset(&p, 0, sizeof p);
    p.stage = GPU_COMPUTE; p.code = c; p.words = n; p.flags = GPU_F_DX10_CLAMP; p.float_mode = 0xc0; p.sgprs = 64; p.vgprs = 16; p.lds_bytes = 512; p.group[0] = 64; p.group[1] = p.group[2] = 1; p.init = init; p.ninit = 2; p.user_words = 8;
    gpuOptions o = {.fast_math = 1, .native_bind = 1, .disable_hw_rt = 1, .tg64_mode = 2}; gpuResult r = {0};
    memset(&h, 0, sizeof h); h.ends = ended; memset(&g, 0, sizeof g); (void)gpuCompile(&p, &o, &r); gpuFree(&r);
    if (!h.seen || (shape != 3u && h.heads != 1u)) { missed++; continue; }
    outside += g.t.range;
    if (shape == 3u) continue;
    const int known = h.hi != UINT32_MAX, same = (op % 6u == 0u) == ((shape == 2u) != (go != 0u)) && op % 6u <= 1u;   // same: another turn only while the counter IS the end; one turn more at most, the rule does not look closer
    ends += ended; found += known;
    if (known && ((!ended && h.hi < 0x10000u) || lo < h.lo || hi > h.hi)) { if (!outside++ && !neg) printf("    counter from %d by %d, compare %u with %d, shape %u: really %x..%x, said %x..%x\n", start, step, op, end, shape, lo, hi, h.lo, h.hi); }
    else if (known) { tight += lo == h.lo && hi == h.hi; loose += open >= 2u && ended && !same && (lo != h.lo || hi != h.hi); }
  }
  gpuc2DxilFuncTap = onProgram;
  const int wrong = outside != 0u || missed != 0u || loose != 0u || found < 1500u;
  if (!neg || wrong) printf("  counted loops: %u end, of %u the range is known, of %u exactly; %u not exact though start and end are fixed; %u outside, %u not looked at%s\n", ends, found, tight, loose, outside, missed, wrong ? "   WRONG" : "");
  return wrong;
}
static int blobs(const char *list) {
  FILE *l = fopen(list, "r"); if (!l) { printf("cannot read %s\n", list); return 1; }
  char p[1200]; unsigned files = 0, notrun = 0, ownp = 0, ownq = 0, ownall = 0, ownrun = 0; uint64_t parted = 0; unsigned proven[2] = {0, 0}, differ = 0, wrong = 0;
  while (fgets(p, sizeof p, l)) {
    p[strcspn(p, "\n")] = 0; FILE *h = fopen(p, "rb"); if (!h) { printf("  cannot read %s\n", p); wrong++; continue; }
    fseek(h, 0, SEEK_END); const size_t size = (size_t)ftell(h); rewind(h); uint8_t *b = malloc(size); const size_t got = fread(b, 1, size, h); fclose(h);
    for (int form = 0; got == size && form < 2; form++) {   // as usual, and as with XNATIVE_PROVEN=1: there a mask made into two numbers and back is one mask, and more can be proven
      ShaderCompileOpts o = {.flags = SHADER_OPT_ENGINE_ABI | shaderEnvFlags() | SHADER_OPT_NATIVE_BIND | SHADER_OPT_FAST_MATH | SHADER_OPT_COMPACT_ATTRS | (form ? SHADER_OPT_PROVEN : 0u)}; ShaderOutput q; memset(&q, 0, sizeof q); memset(&g, 0, sizeof g);
      (void)shaderCompile(b, size, &o, &q);
      if (!g.seen) continue;
      files += !form; notrun += !g.proven && g.t.odd; proven[form] += g.proven != 0; differ += !g.proven && g.t.differ;
      if (getenv("DXIL_ALONE_SAY")) printf("  %s form %d: %s, %u of %u runs differ, program 0x%016llx, %u times at another lane's place\n", p, form, g.proven ? "proven" : g.why, g.t.differ, g.t.runs, (unsigned long long)g.code, g.t.met);
      if (g.own) { ownp++; ownq += g.own; ownall += g.asks; ownrun += g.o.same; parted += g.o.parted; }
      if (g.own && (g.ownbad || getenv("DXIL_ALONE_SAY"))) printf("  %s form %d: code 0x%016llx, %u of %u questions the lane's own, %u of %u runs differ, %u the same, %u with lanes apart at a branch, %u too long, own answer not the group's %llu times\n", p, form, (unsigned long long)g.code, g.own, g.asks, g.o.differ, g.o.runs, g.o.same, g.o.odd, g.o.over, (unsigned long long)g.o.parted);
      wrong += g.own && g.ownbad;
      if (g.bad) { wrong++; printf("  %s form %d: %s, %u of %u runs differ, %u with lanes apart at a branch, %u the same, %u numbers outside their range, %u times at another lane's place\n", p, form, g.proven ? "proven" : g.why, g.t.differ, g.t.runs, g.t.odd, g.t.same, g.t.range, g.t.met); }
    }
    free(b);
  }
  fclose(l); printf("questions of the lane's own: %u programs (both forms counted), %u of %u questions, %u runs the same, own answer not the group's %llu times\n", ownp, ownq, ownall, ownrun, (unsigned long long)parted); printf("test_dxil_alone: %u programs, %u proven, %u with the option, %u without a proof really differ, %u without a proof take a branch the check cannot follow, %u WRONG\n", files, proven[0], proven[1], differ, notrun, wrong); return (int)wrong + !files;
}
int main(int argc, char **argv) {
  setenv("XNATIVE_GPUC2", "1", 1); setenv("XNATIVE_MSC_CS", "1", 1);
  const int neg = argc > 1 && !strcmp(argv[1], "--neg"); gpuc2DxilFuncTap = onProgram; gpuc2DxilBlobTap = noConverter;
  int wrong = small(neg);
  wrong += loops(neg);
  if (argc > 2 + neg && !strcmp(argv[1 + neg], "--blobs")) { g_runs = 24; wrong += blobs(argv[2 + neg]); }
  if (neg) printf(wrong ? "the planted fault was noticed (%d)\n" : "the planted fault was NOT noticed (%d)\n", wrong); else printf("test_dxil_alone: %d wrong\n", wrong);
  return neg ? !wrong : wrong != 0;
}
