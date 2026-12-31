// exec_bar_chain.h against a model that keeps every single wait.
// Random work, barrier calls and waits on four classes and a few resources. The model knows for every write which later work the game
// ordered behind it; the helper must hand on every wait that is missing, and none for work that nobody put into a barrier. --neg: plants faults, exit 1 with "NEG CONTROL DETECTED ALL 11/11".
#include <stdint.h>
#include <stdio.h>
#include <string.h>
static uint32_t g_neg, g_fail, g_checks;
#define XN_CHN_NEG(x) (g_neg == (x))
#include "exec_bar_chain.h"
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; if (!g_neg && g_fail < 20) { printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } } while (0)
enum { G = XN_CHN_GEOM, P = XN_CHN_FRAG, C = XN_CHN_DISP, B = XN_CHN_BLIT };
#define BIT(k) (1u << (k))
#define ST(k) (1ull << (4 * (k)))   // the stage work of class k runs in
static const XnChainDirty prev_c = {.prev = {ST(C), ST(C), ST(C), ST(C)}}, open_c = {.enc = {0, 0, ST(C), ST(C)}, .prev = {ST(C), ST(C), 0, 0}};

static void fixed(void) {
  XnChain c = {0};
  xn_chn_call(&c, 0); xn_chn_note(&c, P, ST(C), NULL, 10, 20, &open_c, 0);              // compute -> pixel
  xn_chn_call(&c, 0);
  CHECK(xn_chn_owed(&c, BIT(P), C, 10, 20, 0, NULL) == ST(C), "pixel -> compute hands the wait on");
  CHECK(xn_chn_owed(&c, BIT(P), C, 0, 0, 0, NULL) == ST(C), "a barrier for everything too");
  CHECK(!xn_chn_owed(&c, BIT(P), C, 20, 30, 0, NULL), "not for other pages");
  CHECK(!xn_chn_owed(&c, BIT(G), C, 10, 20, 0, NULL), "not behind other work");
  xn_chn_shut(&c);
  CHECK(xn_chn_owed(&c, BIT(P), C, 10, 20, 0, NULL) == ST(C), "still when the encoder has ended");
  xn_chn_waited(&c, C, ST(C), 0);
  CHECK(xn_chn_owed(&c, BIT(P), C, 10, 20, 0, NULL) == ST(C), "a wait inside the new encoder does not reach the old one");
  xn_chn_waited(&c, P, ST(C), 1);                                              // a pass opened and waited
  CHECK(!xn_chn_owed(&c, BIT(P), C, 10, 20, 0, NULL), "the pass carries it");
  CHECK(xn_chn_owed(&c, BIT(P), C, 10, 20, 1, NULL) == ST(C), "not for a new reader, who does not wait for the pass");
  xn_chn_waited(&c, C, ST(C), 1);
  CHECK(!xn_chn_owed(&c, BIT(P), C, 10, 20, 1, NULL), "compute has waited");
  // One call of the game: side by side.
  memset(&c, 0, sizeof c);
  xn_chn_call(&c, 0); xn_chn_note(&c, P, ST(C), NULL, 0, 0, &prev_c, 0); xn_chn_call(&c, 1);
  CHECK(!xn_chn_owed(&c, BIT(P), C, 0, 0, 0, NULL), "barriers of one call do not follow each other");
  xn_chn_call(&c, 0);
  CHECK(xn_chn_owed(&c, BIT(P), C, 0, 0, 0, NULL) == ST(C), "the next call follows both");
  // A wait in the open encoder must not count for work before it, and the other way round.
  memset(&c, 0, sizeof c);
  xn_chn_call(&c, 0); xn_chn_note(&c, P, ST(C), NULL, 0, 0, &open_c, 0); xn_chn_waited(&c, C, ST(C), 1); xn_chn_call(&c, 0);
  CHECK(xn_chn_owed(&c, BIT(P), C, 0, 0, 0, NULL) == ST(C), "a wait for earlier encoders leaves this one's work");
  // A copy, a barrier for everybody, a job that waits; then another copy and a barrier between two jobs: the second copy is not meant.
  memset(&c, 0, sizeof c);
  XnChainDirty d = {.enc = {0, 0, ST(B), ST(B)}, .prev = {ST(B), ST(B), 0, 0}};
  xn_chn_call(&c, 0);
  for (uint32_t k = 0; k < 3; k++) xn_chn_note(&c, k, ST(B), NULL, 0, 0, &d, 0);
  xn_chn_waited(&c, C, ST(B), 0); d.enc[C] = 0; xn_chn_before_work(&c, &d); d.enc[C] = ST(C); d.enc[B] |= ST(C); d.prev[G] |= ST(C); d.prev[P] |= ST(C);
  xn_chn_before_work(&c, &d); d.enc[C] |= ST(B);
  for (uint32_t i = 0; i < 3; i++) {
    XnChainHand h = {0};
    xn_chn_call(&c, 0);
    CHECK(!xn_chn_owed(&c, BIT(G) | BIT(P) | BIT(C), C, 0, 0, 0, &h), "round %u: the later copy is not handed on", i);
    xn_chn_note(&c, C, ST(G) | ST(P) | ST(C), &h, 0, 0, &d, 0);
  }
  // Full.
  memset(&c, 0, sizeof c);
  for (uint32_t i = 0; i < 3 * XN_CHN_RECS; i++) { xn_chn_call(&c, 0); xn_chn_note(&c, P, ST(C), NULL, 10 * i + 1, 10 * i + 2, &prev_c, 0); }
  xn_chn_call(&c, 0);
  for (uint32_t i = 0; i < 3 * XN_CHN_RECS; i++) CHECK(xn_chn_owed(&c, BIT(P), C, 10 * i + 1, 10 * i + 2, 0, NULL) == ST(C), "record %u of many", i);
}

// WAIT_CHAIN and WAIT_READS: which read -> read barriers are recorded, and which of them make somebody wait.
static void switches(void) {
  enum { GEO = 1, PIX = 2, COM = 4, COP = 8, WORK = COM | COP };   // as EXEC_STAGE_*
  CHECK(xn_chn_new_readers(2, PIX, GEO | COM, WORK) == COM, "at 2 the new reader in compute is recorded, the one in vertex work not");
  CHECK(xn_chn_new_readers(2, PIX, COP | COM, WORK) == (COP | COM), "copies too");
  CHECK(!xn_chn_new_readers(2, PIX, GEO, WORK) && !xn_chn_new_readers(2, PIX | COM, COM, WORK) && !xn_chn_new_readers(2, 0, COM, WORK), "nothing without a new reader there, or without an old one");
  CHECK(xn_chn_new_readers(1, PIX, GEO | COM, WORK) == (GEO | COM) && xn_chn_new_readers(3, PIX, GEO | COM, WORK) == (GEO | COM) && !xn_chn_new_readers(0, PIX, COM, WORK), "1 and 3 record all, 0 none");
  CHECK(!xn_chn_acts(2, 0, 1) && xn_chn_look_only(2, 0), "the old rule: at 2 the wait of the new reader is lost, and that is looked at");
  CHECK(xn_chn_acts(2, 1, 1) && !xn_chn_look_only(2, 1), "with WAIT_READS it is asked for");
  for (uint32_t r = 0; r < 2; r++)
    CHECK(xn_chn_acts(3, r, 1) && !xn_chn_acts(1, r, 1) && !xn_chn_acts(0, r, 1) && !xn_chn_look_only(1, r) && !xn_chn_look_only(3, r) &&
          xn_chn_acts(2, r, 0) && xn_chn_acts(3, r, 0) && !xn_chn_acts(1, r, 0) && !xn_chn_acts(0, r, 0), "everything else as before (WAIT_READS %u)", r);
  // Behind 5 dispatches and 2 copies: in front of dispatch 5 and copy 2, whichever comes.
  CHECK(xn_chn_look_at(5, 2, 0, 4) == 1 && xn_chn_look_at(5, 2, 0, 5) == 0 && xn_chn_look_at(5, 2, 0, 6) == -1, "seen from dispatches");
  CHECK(xn_chn_look_at(5, 2, 1, 1) == 1 && xn_chn_look_at(5, 2, 1, 2) == 0 && xn_chn_look_at(5, 2, 1, 3) == -1, "seen from copies");
}

// The model. A producer has written resource r; seen[k]: the game has ordered work of class k behind it; waited[k]: the executor put a wait.
// told: some barrier behind it names its stage as producer.
typedef struct { uint32_t res, stage; int in_enc, told; uint8_t seen[4], waited[4]; } Write;
static uint64_t rs = 88172645463325252ull;
static uint32_t rnd(uint32_t n) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return (uint32_t)(rs >> 20) % n; }
static void random_run(void) {
  enum { MAXW = 24 };
  XnChain c = {0};
  Write w[MAXW]; uint32_t n = 0;
  XnChainDirty d = {{0}, {0}};
  uint64_t pend[4] = {0};
  for (uint32_t step = 0; step < 60; step++) {
    const uint32_t what = rnd(10);
    if (what < 4 && n < MAXW) {                             // work of class k: first the waits asked for, then it writes
      const uint32_t k = rnd(2) ? C : B;
      const uint64_t q = pend[k] & d.prev[k], e = pend[k] & d.enc[k];
      const int tell = rnd(4) != 0;                         // the executor has waits it does not report
      if (q) { if (tell) xn_chn_waited(&c, k, q, 1); d.prev[k] &= ~q; }
      if (e) { if (tell) xn_chn_waited(&c, k, e, 0); d.enc[k] &= ~e; }
      pend[k] = 0;
      for (uint32_t i = 0; i < n; i++) if ((w[i].in_enc ? e : q) & ST(w[i].stage)) w[i].waited[k] = 1;
      xn_chn_before_work(&c, &d);
      w[n++] = (Write){.res = rnd(3), .stage = k, .in_enc = 1};
      d.enc[C] |= ST(k); d.enc[B] |= ST(k); d.prev[G] |= ST(k); d.prev[P] |= ST(k);
    } else if (what < 5) {                                  // the encoder ends
      xn_chn_shut(&c);
      d.prev[C] |= d.enc[C]; d.prev[B] |= d.enc[B]; d.enc[C] = d.enc[B] = 0;
      for (uint32_t i = 0; i < n; i++) w[i].in_enc = 0;
    } else if (what < 6) {                                  // pixel work that writes nothing
      xn_chn_shut(&c);
      d.prev[C] |= d.enc[C]; d.prev[B] |= d.enc[B]; d.enc[C] = d.enc[B] = 0;
      const uint64_t q = pend[P] & d.prev[P];
      if (q) { xn_chn_waited(&c, P, q, 1); d.prev[P] &= ~q; }
      pend[P] = 0;
      for (uint32_t i = 0; i < n; i++) { w[i].in_enc = 0; if (q & ST(w[i].stage)) w[i].waited[P] = 1; }
    } else {                                                // a barrier: resource r from class a to class b, or from reader to reader
      const uint32_t r = rnd(4), a = rnd(4), b = (a + 1 + rnd(3)) % 4;   // r 3: all of them
      const int read = !rnd(4), any = r == 3;
      const uint32_t first = any ? 0 : 1 + r, end = any ? 0 : 2 + r;
      xn_chn_call(&c, 0);
      const uint64_t open = d.enc[b] | d.prev[b], own = read ? 0 : ST(a);
      XnChainHand hand = {0};
      const uint64_t o = open & xn_chn_owed(&c, BIT(a), b, first, end, read, &hand);
      for (uint32_t s = 0; s < 4; s++) {
        int real = !(o & ST(s));
        for (uint32_t i = 0; i < n && !real; i++) real = w[i].stage == s && w[i].told && !w[i].waited[b];
        CHECK(real, "step %u: %u -> %u%s: hands on a wait for %u that nobody owes", step, a, b, read ? " (read)" : "", s);
      }
      if (!read) for (uint32_t i = 0; i < n; i++) if (w[i].stage == a) w[i].told = 1;
      for (uint32_t i = 0; i < n; i++) {
        if ((!any && w[i].res != r) || w[i].stage == b) continue;
        if (!read && w[i].stage == a) { w[i].seen[b] = 1; continue; }
        if (!w[i].seen[a] || w[i].waited[b]) continue;
        if (!read && w[i].waited[a]) continue;              // a's own work carried it, and b waits for that
        CHECK((o | pend[b]) & ST(w[i].stage), "step %u: write of %u, %u -> %u%s: not handed on", step, w[i].stage, a, b, read ? " (read)" : "");
        w[i].seen[b] = 1;
      }
      xn_chn_note(&c, b, own, &hand, first, end, &d, 0);
      pend[b] |= (own | o) & open;
    }
  }
}
static uint32_t run(uint32_t neg) {
  g_neg = neg; g_fail = 0; rs = 88172645463325252ull;
  fixed();
  if (!neg) switches();
  for (uint32_t i = 0; i < (neg ? 2000u : 200000u); i++) random_run();
  return g_fail;
}
int main(int argc, char **argv) {
  if (argc > 1 && !strcmp(argv[1], "--neg")) {
    uint32_t found = 0;
    for (uint32_t i = 1; i <= 11; i++) { const uint32_t f = run(i); printf("%s fault %u (%u)\n", f ? "found " : "MISSED", i, f); found += f != 0; }
    if (found == 11) printf("NEG CONTROL DETECTED ALL 11/11\n");
    return found == 11 ? 1 : 3;
  }
  const uint32_t f = run(0);
  printf("exec_bar_chain: %u checks, %u failed\n", g_checks, f);
  return f != 0;
}
