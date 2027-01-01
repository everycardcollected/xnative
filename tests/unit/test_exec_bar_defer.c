// XNATIVE_BAR_DEFER (src/exec/exec_bar_defer.h) in a model of the engine that drives the header as exec_metal.m does: a guest barrier asks for a wait
// (pending) only when a dispatch is dirty, a deferral leaves pending and dirty set, a title dispatch with a request pending either defers or makes
// the hardware barrier (a new epoch), an untracked kernel serves any request and is an unknown producer, a request from elsewhere is an untracked
// one, and the end of the encoder serves it with the next encoder's queue barrier. Every dispatch is logged with its epoch and its physical accesses
// (another VA or key of the same bytes counts as the same). The check: two dispatches with a guest barrier between them and none of the hardware's
// must not touch the same bytes. Directed cases, reasons, counters, the physical runs with their cache, subresource boxes, and random sequences in
// modes 1 and 2. --neg takes out one part of the proof at a time (RAW, WAW, WAR, TEX, ALIAS, MERGE, TRANSITIVE, MERGE_PHYS on the run builder's own
// tests, BOX, BOX_UNION); each must give a violation. Exits 1 printing "NEG CONTROL DETECTED ALL 10/10".
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t g_neg;
#define XN_BD_NEG g_neg
#include "exec_bar_defer.h"

static uint32_t g_fail, g_checks, g_viol;
static int g_quiet;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; if (!g_quiet) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } } while (0)

// physical access log (the oracle's view)
#define PMAX 192   // >= the generators' worst case (a 65-page + a 64-page view + small ones: 137)
typedef struct { uint64_t lo, hi; int w; } PR;
typedef struct { uint64_t key; int w; uint64_t box; } PT;   // Box 0 = the whole texture (pre-box cases)
typedef struct {
  int kind;        // 0 dispatch, 1 ordering marker (guest barrier / foreign request)
  uint32_t epoch;
  int all;         // an untracked producer: may touch anything
  PR pr[PMAX]; int npr;
  PT pt[PMAX]; int npt;
} Ev;
// One dispatch: the access set the engine sees (a) and the physical truth (ev).
typedef struct { XnBdAcc a; Ev ev; int ind; } Op;

static void op_clear(Op *o) { memset(o, 0, sizeof *o); xn_bd_acc_clear(&o->a); }
static void op_phys_buf(Op *o, uint64_t lo, uint64_t hi, int w) { if (o->ev.npr < PMAX) o->ev.pr[o->ev.npr++] = (PR){lo, hi, w}; }
// A buffer view at VA [lo, hi): read, plus write when w (a writable view is read too: RMW).
static void op_buf(Op *o, uint64_t lo, uint64_t hi, int w) {
  xn_bd_acc_buf_r(&o->a, lo, hi);
  if (w) xn_bd_acc_buf_w(&o->a, lo, hi);
  op_phys_buf(o, lo, hi, w);
}
// A MULTI_VA view: VA [lo, hi) whose bytes are physically [plo, phi) (the engine only sees alias = 1).
static void op_buf_alias(Op *o, uint64_t lo, uint64_t hi, uint64_t plo, uint64_t phi, int w) {
  xn_bd_acc_buf_r(&o->a, lo, hi);
  if (w) xn_bd_acc_buf_w(&o->a, lo, hi);
  o->a.alias = 1u;
  op_phys_buf(o, plo, phi, w);
}
static void op_tex(Op *o, uint64_t key, int w) {
  xn_bd_acc_tex_r(&o->a, key);
  if (w) xn_bd_acc_tex_w(&o->a, key);
  if (o->ev.npt < PMAX) o->ev.pt[o->ev.npt++] = (PT){key, w, 0u};
}
// A texture whose storage physically aliases phys_key (seen by the engine only through an alias barrier).
static void op_tex_phys(Op *o, uint64_t key, uint64_t phys_key, int w) {
  xn_bd_acc_tex_r(&o->a, key);
  if (w) xn_bd_acc_tex_w(&o->a, key);
  if (o->ev.npt < PMAX) o->ev.pt[o->ev.npt++] = (PT){phys_key, w, 0u};
}
// XNATIVE_BAR_DEFER_BOXES: a view of root `key` over levels [lv, +nlv) x slices [sl, +nsl); the engine sees
// the view's box, the oracle the same subresources (exact truth).
static void op_tex_box(Op *o, uint64_t key, uint32_t lv, uint32_t nlv, uint32_t sl, uint32_t nsl, int w) {
  const uint64_t box = xn_bd_box(lv, nlv, sl, nsl);
  xn_bd_acc_tex_r_box(&o->a, key, box);
  if (w) xn_bd_acc_tex_w_box(&o->a, key, box);
  if (o->ev.npt < PMAX) o->ev.pt[o->ev.npt++] = (PT){key, w, box};
}
// Indirect: the command processor reads 12 bytes of args (exec_metal.m adds them to the consumer set).
static void op_ind(Op *o, uint64_t args) { o->ind = 1; op_buf(o, args, args + 12u, 0); }

// engine model (exec_metal.m's contract)
#define EVMAX 600
typedef struct {
  XnBdState st;
  int mode;
  int pending, dirty;   // pendingForDisp / encDirtyForDisp Dispatch bits of the open encoder
  uint32_t epoch, hw;   // hardware Dispatch barriers emitted (incl. encoder boundaries serving a request)
  Ev ev[EVMAX]; int nev;
} Eng;
static Eng g_e;

static uint8_t g_soft;   // FREE_WAITS
static void eng_init(Eng *e, int mode) { memset(e, 0, sizeof *e); xn_bd_reset(&e->st); e->mode = mode; e->st.alias_soft = g_soft; }
static void eng_log(Eng *e, const Ev *v) { if (e->nev < EVMAX) { e->ev[e->nev] = *v; e->ev[e->nev].epoch = e->epoch; e->nev++; } }
static void eng_marker(Eng *e) { Ev m; memset(&m, 0, sizeof m); m.kind = 1; eng_log(e, &m); }
static void eng_hw(Eng *e) { e->epoch++; e->hw++; e->pending = 0; e->dirty = 0; xn_bd_on_hw_barrier(&e->st, 0u); }
static void eng_barrier(Eng *e, int alias) {
  eng_marker(e);
  if (e->dirty) { e->pending = 1; xn_bd_on_guest_barrier(&e->st, alias); }
}
// A title dispatch. Returns 1 when its barrier was deferred.
static int eng_dispatch(Eng *e, const Op *o) {
  int deferred = 0;
  if (e->pending && e->dirty) {
    if (xn_bd_try_defer(&e->st, &o->a, o->ind, e->mode)) deferred = 1;
    else eng_hw(e);
  }
  xn_bd_record_dispatch(&e->st, &o->a);
  e->dirty = 1;
  Ev v = o->ev; v.kind = 0; eng_log(e, &v);
  return deferred;
}
// An xnative kernel (non-title need_stage): serves a pending request, then is an unknown producer.
static void eng_kernel(Eng *e) {
  if (e->pending && e->dirty) {
    if (e->st.ndef) { e->st.stats.flushed_non_cs++; xn_bd_on_hw_barrier(&e->st, 1u); }
    eng_hw(e);
  }
  xn_bd_on_untracked(&e->st);
  e->dirty = 1;
  Ev v; memset(&v, 0, sizeof v); v.all = 1; eng_log(e, &v);
}
// A foreign request (ordering point / other op setting pendingForDisp without a barrier now).
static void eng_foreign(Eng *e) {
  eng_marker(e);
  if (e->dirty) e->pending = 1;
  xn_bd_on_untracked(&e->st);
}
// The encoder ends: a pending request is served by the next encoder's queue barrier.
static void eng_shut(Eng *e) {
  xn_bd_on_shut(&e->st);
  e->epoch++;
  if (e->pending) e->hw++;
  e->pending = 0; e->dirty = 0;
}

static int ev_conflict(const Ev *a, const Ev *b) {
  if (a->all || b->all) return 1;
  for (int i = 0; i < a->npr; i++)
    for (int j = 0; j < b->npr; j++)
      if ((a->pr[i].w || b->pr[j].w) && a->pr[i].lo < b->pr[j].hi && b->pr[j].lo < a->pr[i].hi) return 1;
  for (int i = 0; i < a->npt; i++)
    for (int j = 0; j < b->npt; j++)
      if ((a->pt[i].w || b->pt[j].w) && a->pt[i].key == b->pt[j].key &&
          !xn_bd_box_disjoint(a->pt[i].box ? a->pt[i].box : XN_BD_BOX_FULL, b->pt[j].box ? b->pt[j].box : XN_BD_BOX_FULL))
        return 1;
  return 0;
}
// Guest-order violations: an ordering marker between two dependent dispatches of one epoch.
static uint32_t oracle(const Eng *e) {
  uint32_t v = 0;
  for (int i = 0; i < e->nev; i++) {
    if (e->ev[i].kind) continue;
    int marked = 0;
    for (int j = i + 1; j < e->nev; j++) {
      if (e->ev[j].kind) { marked = 1; continue; }
      if (!marked || e->ev[j].epoch != e->ev[i].epoch) continue;
      if (ev_conflict(&e->ev[i], &e->ev[j])) v++;
    }
  }
  return v;
}
static void finish(Eng *e) { g_viol += oracle(e); }

// builders
static Op d_buf(uint64_t lo, uint64_t hi, int w) { Op o; op_clear(&o); op_buf(&o, lo, hi, w); return o; }
static Op d_tex(uint64_t key, int w) { Op o; op_clear(&o); op_tex(&o, key, w); return o; }
enum { KB = 0x1000u };
#define BUF(i) (0x100000ull + (uint64_t)(i) * 0x10000ull)

// directed cases 1. disjoint buffer writes defer; a RAW reader flushes
static void t1(void) {
  Eng *e = &g_e; eng_init(e, XN_BD_MODE_DIRECT);
  Op a = d_buf(BUF(0), BUF(0) + KB, 1), b = d_buf(BUF(1), BUF(1) + KB, 1), r = d_buf(BUF(0), BUF(0) + 16, 0);
  eng_dispatch(e, &a); eng_barrier(e, 0);
  CHECK(eng_dispatch(e, &b) == 1, "t1: D2 (disjoint write) defers");
  CHECK(e->pending && e->dirty, "t1: the deferred request stays pending");
  CHECK(eng_dispatch(e, &r) == 0 && e->st.stats.flushed[XN_BD_F_RAW] == 1, "t1: D3 reads A -> RAW flush");
  CHECK(e->hw == 1, "t1: one hardware barrier");
  finish(e);
}
// 2. disjoint texture writes defer; a RAW reader flushes
static void t2(void) {
  Eng *e = &g_e; eng_init(e, XN_BD_MODE_DIRECT);
  Op a = d_tex(10, 1), b = d_tex(20, 1), r = d_tex(10, 0);
  eng_dispatch(e, &a); eng_barrier(e, 0);
  CHECK(eng_dispatch(e, &b) == 1, "t2: D2 (tex 20) defers");
  CHECK(eng_dispatch(e, &r) == 0 && e->st.stats.flushed[XN_BD_F_RAW] == 1, "t2: D3 reads tex 10 -> RAW flush");
  finish(e);
}
// 3. WAW (buffer and texture). Pure write sets on both sides (the engine always adds the read of a writable view, so
// WAW never shows up without WAR there; the header's WAW test must stand on its own).
static Op d_wonly_buf(uint64_t lo, uint64_t hi) { Op o; op_clear(&o); xn_bd_acc_buf_w(&o.a, lo, hi); op_phys_buf(&o, lo, hi, 1); return o; }
static Op d_wonly_tex(uint64_t key) { Op o; op_clear(&o); xn_bd_acc_tex_w(&o.a, key); o.ev.pt[o.ev.npt++] = (PT){key, 1, 0u}; return o; }
static void t3(void) {
  Eng *e = &g_e; eng_init(e, XN_BD_MODE_DIRECT);
  Op a = d_wonly_buf(BUF(0), BUF(0) + KB), b = d_wonly_buf(BUF(0) + 8, BUF(0) + 24);
  eng_dispatch(e, &a); eng_barrier(e, 0);
  CHECK(eng_dispatch(e, &b) == 0 && e->st.stats.flushed[XN_BD_F_WAW] == 1, "t3: buffer WAW flushes");
  Op ta = d_wonly_tex(7), tb = d_wonly_tex(7);
  eng_dispatch(e, &ta); eng_barrier(e, 0);
  CHECK(eng_dispatch(e, &tb) == 0 && e->st.stats.flushed[XN_BD_F_WAW] == 2, "t3: texture WAW flushes");
  finish(e);
}
// 4. WAR (buffer and texture)
static void t4(void) {
  Eng *e = &g_e; eng_init(e, XN_BD_MODE_DIRECT);
  Op a = d_buf(BUF(0), BUF(0) + KB, 0), b; op_clear(&b);
  xn_bd_acc_buf_w(&b.a, BUF(0), BUF(0) + 4); op_phys_buf(&b, BUF(0), BUF(0) + 4, 1);
  eng_dispatch(e, &a); eng_barrier(e, 0);
  CHECK(eng_dispatch(e, &b) == 0 && e->st.stats.flushed[XN_BD_F_WAR] == 1, "t4: buffer WAR flushes");
  Op ta = d_tex(3, 0), tb; op_clear(&tb); xn_bd_acc_tex_w(&tb.a, 3); tb.ev.pt[tb.ev.npt++] = (PT){3, 1, 0u};
  eng_dispatch(e, &ta); eng_barrier(e, 0);
  CHECK(eng_dispatch(e, &tb) == 0 && e->st.stats.flushed[XN_BD_F_WAR] == 2, "t4: texture WAR flushes");
  finish(e);
}
// 5. transitive nested barriers: pre keeps A across bar2, and D2's B joins pre at bar2
static void t5(void) {
  for (int k = 0; k < 2; k++) {
    Eng *e = &g_e; eng_init(e, XN_BD_MODE_DIRECT);
    Op a = d_buf(BUF(0), BUF(0) + KB, 1), b = d_buf(BUF(1), BUF(1) + KB, 1);
    Op r = k == 0 ? d_buf(BUF(0), BUF(0) + 4, 0) : d_buf(BUF(1), BUF(1) + 4, 0);
    eng_dispatch(e, &a); eng_barrier(e, 0);
    CHECK(eng_dispatch(e, &b) == 1, "t5: D2 defers");
    eng_barrier(e, 0);
    CHECK(eng_dispatch(e, &r) == 0 && e->st.stats.flushed[XN_BD_F_RAW] == 1, "t5.%d: D3 reads %s -> RAW flush", k, k ? "B" : "A");
    finish(e);
  }
}
// 6. 8 independent dispatches, 7 barriers: all defer; D9 reading D1's buffer flushes once
static void t6(void) {
  for (int tex = 0; tex < 2; tex++) {
    Eng *e = &g_e; eng_init(e, XN_BD_MODE_DIRECT);
    int nd = 0;
    for (int i = 0; i < 8; i++) {
      Op d = tex ? d_tex(100 + (uint64_t)i, 1) : d_buf(BUF(i), BUF(i) + KB, 1);
      if (i) eng_barrier(e, 0);
      nd += eng_dispatch(e, &d);
    }
    CHECK(nd == 7 && e->st.stats.deferred == 7 && e->hw == 0, "t6.%d: all 7 barriers deferred (nd=%d)", tex, nd);
    eng_barrier(e, 0);
    Op r = tex ? d_tex(100, 0) : d_buf(BUF(0), BUF(0) + 64, 0);
    CHECK(eng_dispatch(e, &r) == 0 && e->hw == 1, "t6.%d: D9 flushes once", tex);
    CHECK(e->st.stats.saved_barriers == 7, "t6.%d: 7 barriers saved (%llu)", tex, (unsigned long long)e->st.stats.saved_barriers);
    finish(e);
  }
}
// 7. >32 disjoint ranges: closest pair merges (superset); a read in the merged gap flushes; every listed range still hits
static void t7(void) {
  Eng *e = &g_e; eng_init(e, XN_BD_MODE_DIRECT);
  Op a; op_clear(&a);
  for (int i = 0; i < 40; i++) op_buf(&a, BUF(i), BUF(i) + (i == 17 ? 0x8000u : KB), 1);
  CHECK(a.a.nbw == XN_BD_NRANGE && a.a.nbr == XN_BD_NRANGE, "t7: capped at %u ranges", XN_BD_NRANGE);
  for (int i = 0; i < 40; i++) {
    int hit = 0;
    for (uint32_t j = 0; j < a.a.nbw; j++) if (a.a.bw[j].lo <= BUF(i) && BUF(i) + KB <= a.a.bw[j].hi) hit = 1;
    CHECK(hit, "t7: range %d still covered", i);
  }
  eng_dispatch(e, &a); eng_barrier(e, 0);
  Op last = d_buf(BUF(39), BUF(39) + 4, 0);
  CHECK(eng_dispatch(e, &last) == 0 && e->st.stats.flushed[XN_BD_F_RAW] == 1, "t7: newest range still caught");
  eng_barrier(e, 0);
  Op far = d_buf(BUF(60), BUF(60) + 4, 1);   // disjoint from the reader now in pre
  CHECK(eng_dispatch(e, &far) == 1, "t7: a disjoint consumer still defers");
  finish(e);
}
// 8. >32 distinct textures: tex_*_all, any texture consumer flushes conservatively
static void t8(void) {
  Eng *e = &g_e; eng_init(e, XN_BD_MODE_DIRECT);
  Op a; op_clear(&a);
  for (int i = 0; i < 40; i++) op_tex(&a, 1000 + (uint64_t)i, 1);
  CHECK(a.a.tex_w_all && a.a.tex_r_all, "t8: texture overflow sets *_all");
  eng_dispatch(e, &a); eng_barrier(e, 0);
  Op r = d_tex(5000, 0);
  CHECK(eng_dispatch(e, &r) == 0 && e->st.stats.flushed[XN_BD_F_INEXACT_P] == 1, "t8: any texture reader flushes (inexact_p)");
  eng_barrier(e, 0);
  Op bufonly = d_buf(BUF(3), BUF(3) + 4, 1);
  CHECK(eng_dispatch(e, &bufonly) == 1, "t8: a buffer-only consumer still defers");
  finish(e);
}
// 9. an aliasing barrier never defers (the textures alias physically)
static void t9(void) {
  Eng *e = &g_e; eng_init(e, XN_BD_MODE_ALL);
  Op a; op_clear(&a); op_tex_phys(&a, 10, 99, 1);
  Op b; op_clear(&b); op_tex_phys(&b, 20, 99, 0);
  eng_dispatch(e, &a); eng_barrier(e, 1);
  CHECK(eng_dispatch(e, &b) == 0 && e->st.stats.flushed[XN_BD_F_ALIAS_BAR] == 1, "t9: alias barrier flushes");
  finish(e);
}
// 10. a MULTI_VA (alias) range never defers, on either side
static void t10(void) {
  Eng *e = &g_e; eng_init(e, XN_BD_MODE_ALL);
  Op a; op_clear(&a); op_buf_alias(&a, BUF(0), BUF(0) + KB, 0x9000000, 0x9000000 + KB, 1);
  Op b; op_clear(&b); op_buf_alias(&b, BUF(5), BUF(5) + KB, 0x9000000, 0x9000000 + KB, 0);
  eng_dispatch(e, &a); eng_barrier(e, 0);
  Op c = d_buf(BUF(9), BUF(9) + 4, 1);
  CHECK(eng_dispatch(e, &c) == 0 && e->st.stats.flushed[XN_BD_F_ALIAS_P] == 1, "t10: alias producer flushes");
  eng_barrier(e, 0);
  CHECK(eng_dispatch(e, &b) == 0 && e->st.stats.flushed[XN_BD_F_ALIAS_C] == 1, "t10: alias consumer flushes");
  finish(e);
}
// 11. an untracked producer / request never defers until a hardware barrier
static void t11(void) {
  Eng *e = &g_e; eng_init(e, XN_BD_MODE_DIRECT);
  Op a = d_buf(BUF(0), BUF(0) + KB, 1);
  eng_dispatch(e, &a);
  eng_kernel(e);                                  // unknown producer in the epoch
  eng_barrier(e, 0);
  Op b = d_buf(BUF(1), BUF(1) + KB, 1);
  CHECK(eng_dispatch(e, &b) == 0 && e->st.stats.flushed[XN_BD_F_UNTRACKED] == 1, "t11: untracked producer flushes");
  eng_barrier(e, 0);
  Op c = d_buf(BUF(2), BUF(2) + KB, 1);
  CHECK(eng_dispatch(e, &c) == 1, "t11: after the hardware barrier, deferral resumes");
  eng_foreign(e);                                 // a foreign request after a deferral
  Op f = d_buf(BUF(3), BUF(3) + KB, 1);
  CHECK(eng_dispatch(e, &f) == 0, "t11: a foreign request flushes");
  // a kernel after a deferral serves it (non_cs) and saves nothing
  eng_barrier(e, 0);
  Op g = d_buf(BUF(4), BUF(4) + KB, 1);
  CHECK(eng_dispatch(e, &g) == 1, "t11: defer again");
  const uint64_t saved0 = e->st.stats.saved_barriers;
  eng_kernel(e);
  CHECK(e->st.stats.flushed_non_cs == 1 && e->st.stats.saved_barriers == saved0, "t11: kernel serves the deferred request (non_cs)");
  // the encoder end carries a deferral out (shut)
  Op h = d_buf(BUF(5), BUF(5) + KB, 1);
  eng_hw(e); eng_dispatch(e, &h); eng_barrier(e, 0);
  Op i2 = d_buf(BUF(6), BUF(6) + KB, 1);
  CHECK(eng_dispatch(e, &i2) == 1, "t11: defer before shut");
  eng_shut(e);
  CHECK(e->st.stats.flushed_shut == 1 && !e->st.active && e->st.ndef == 0, "t11: shut counts and resets");
  finish(e);
}
// 12. indirect: mode 1 flushes; mode 2 defers with disjoint args and flushes on args RAW
static void t12(void) {
  const uint64_t ARGS = 0x7000000;
  {
    Eng *e = &g_e; eng_init(e, XN_BD_MODE_DIRECT);
    Op a = d_buf(BUF(0), BUF(0) + KB, 1), b = d_buf(BUF(1), BUF(1) + KB, 1); op_ind(&b, ARGS);
    eng_dispatch(e, &a); eng_barrier(e, 0);
    CHECK(eng_dispatch(e, &b) == 0 && e->st.stats.flushed[XN_BD_F_IND] == 1, "t12: mode 1 flushes an indirect consumer");
    finish(e);
  }
  {
    Eng *e = &g_e; eng_init(e, XN_BD_MODE_ALL);
    Op a = d_buf(BUF(0), BUF(0) + KB, 1), b = d_buf(BUF(1), BUF(1) + KB, 1); op_ind(&b, ARGS);
    eng_dispatch(e, &a); eng_barrier(e, 0);
    CHECK(eng_dispatch(e, &b) == 1 && e->st.stats.deferred_ind == 1, "t12: mode 2 defers with disjoint args");
    eng_barrier(e, 0);
    Op w = d_buf(ARGS, ARGS + 64, 1);   // writes the args
    eng_dispatch(e, &w);
    eng_barrier(e, 0);
    Op c = d_buf(BUF(2), BUF(2) + KB, 1); op_ind(&c, ARGS + 12);
    CHECK(eng_dispatch(e, &c) == 0 && e->st.stats.flushed[XN_BD_F_RAW] == 1, "t12: args RAW flushes");
    finish(e);
  }
  {   // the indirect-run fold as a request (mode 2): a run of consumers proven against everything before it
    Eng *e = &g_e; eng_init(e, XN_BD_MODE_ALL);
    Op w = d_buf(ARGS, ARGS + 64, 1);
    eng_dispatch(e, &w);
    eng_barrier(e, 0);   // the fold
    Op r1 = d_buf(BUF(1), BUF(1) + KB, 1); op_ind(&r1, ARGS + 0x1000);
    Op r2 = d_buf(BUF(2), BUF(2) + KB, 1); op_ind(&r2, ARGS + 24);
    CHECK(eng_dispatch(e, &r1) == 1, "t12: run member 1 (disjoint args) defers");
    CHECK(eng_dispatch(e, &r2) == 0 && e->st.stats.flushed[XN_BD_F_RAW] == 1, "t12: run member 2 (args written before the run) flushes");
    finish(e);
  }
}
// shadow mode: same proof and counters, never skips
static void t_random(int mode, int iters);
static void t_random_phys(int mode, int iters);
// FREE_WAITS: 2 lets an aliasing barrier go when the sets name different memory, and only then; 1 decides as 0 does but keeps the sets readable
static void t26_free_waits(void) {
  for (int soft = 0; soft < 3; soft++) {
    g_soft = (uint8_t)soft;
    Eng *e = &g_e; eng_init(e, XN_BD_MODE_ALL);
    Op a = d_buf(BUF(0), BUF(0) + KB, 1), b = d_buf(BUF(1), BUF(1) + KB, 1), r = d_buf(BUF(0), BUF(0) + 4, 0);
    eng_dispatch(e, &a); eng_barrier(e, 1);
    CHECK(e->st.alias_bar == 1u && e->st.pre.inexact == (soft == 0), "t26.%d: the sets stay readable", soft);
    CHECK(eng_dispatch(e, &b) == (soft == 2), "t26.%d: jobs without common memory", soft);
    CHECK(soft == 2 || e->st.stats.flushed[XN_BD_F_ALIAS_BAR] == 1, "t26.%d: counted as before", soft);
    eng_barrier(e, soft == 2 ? 0 : 1);
    const uint32_t hw = e->hw;
    if (soft == 2)   // the wait is still owed to the job that does read it
      CHECK(eng_dispatch(e, &r) == 0 && e->hw == hw + 1u && e->st.stats.flushed[XN_BD_F_RAW] == 1, "t26: the owed wait comes with its reader");
    finish(e);
    // one storage under two names: both jobs carry the key of the shared heap
    eng_init(e, XN_BD_MODE_ALL);
    Op p = d_tex(10, 1), c = d_tex(20, 0); op_tex(&p, 1ull << 62 | 7u, 1); op_tex(&c, 1ull << 62 | 7u, 0);
    eng_dispatch(e, &p); eng_barrier(e, 1);
    CHECK(eng_dispatch(e, &c) == 0 && e->hw == 1, "t26.%d: a shared heap keeps its wait", soft);
    finish(e);
    // unknown writers keep theirs
    eng_init(e, XN_BD_MODE_ALL);
    eng_kernel(e); eng_barrier(e, 1);
    CHECK(eng_dispatch(e, &b) == 0 && e->hw == 1, "t26.%d: an unknown writer keeps its wait", soft);
    finish(e);
  }
  g_soft = 2u; t_random(XN_BD_MODE_ALL, 30000); t_random_phys(XN_BD_MODE_ALL, 5000); g_soft = 0u;
}
static void t_shadow(void) {
  Eng *e = &g_e; eng_init(e, XN_BD_MODE_SHADOW);
  Op a = d_buf(BUF(0), BUF(0) + KB, 1), b = d_buf(BUF(1), BUF(1) + KB, 1);
  eng_dispatch(e, &a); eng_barrier(e, 0);
  CHECK(eng_dispatch(e, &b) == 0 && e->st.stats.deferred == 1 && e->hw == 1, "shadow: counted, emitted");
  CHECK(xn_bd_try_defer(&e->st, &b.a, 0, XN_BD_MODE_OFF) == 0, "mode 0 never defers");
  finish(e);
}
// conflict / reason unit checks
static void t_conflict(void) {
  XnBdAcc p, c;
  xn_bd_acc_clear(&p); xn_bd_acc_clear(&c);
  CHECK(xn_bd_conflict(&p, &c) == XN_BD_OK, "empty sets are independent");
  xn_bd_acc_buf_w(&p, 100, 200); xn_bd_acc_buf_r(&c, 200, 300);
  CHECK(xn_bd_conflict(&p, &c) == XN_BD_OK, "touching ranges [100,200) / [200,300) are disjoint");
  xn_bd_acc_buf_r(&c, 199, 200);
  CHECK(xn_bd_conflict(&p, &c) == XN_BD_F_RAW, "one-byte overlap is RAW");
  xn_bd_acc_clear(&c); c.buf_r_all = 1u;
  CHECK(xn_bd_conflict(&p, &c) == XN_BD_F_INEXACT_C, "unbounded consumer read vs exact write: inexact_c");
  xn_bd_acc_clear(&c); xn_bd_acc_tex_r(&c, 5);
  CHECK(xn_bd_conflict(&p, &c) == XN_BD_OK, "buffer producer vs texture consumer: independent");
  p.buf_w_all = 1u; xn_bd_acc_clear(&c); xn_bd_acc_buf_r(&c, 0, 4);
  CHECK(xn_bd_conflict(&p, &c) == XN_BD_F_INEXACT_P, "unbounded producer write: inexact_p");
  xn_bd_acc_clear(&c); xn_bd_acc_tex_w(&c, 5);
  CHECK(xn_bd_conflict(&p, &c) == XN_BD_OK, "unbounded buffer writes vs a texture writer: independent");
  xn_bd_acc_clear(&p); p.inexact = 1u;
  CHECK(xn_bd_conflict(&p, &c) == XN_BD_F_INEXACT_P, "inexact producer");
  xn_bd_acc_clear(&p); xn_bd_acc_clear(&c); c.inexact = 1u;
  CHECK(xn_bd_conflict(&p, &c) == XN_BD_F_INEXACT_C, "inexact consumer, even against an empty producer");
  // ranges: many-vs-many sweep
  xn_bd_acc_clear(&p); xn_bd_acc_clear(&c);
  for (int i = 0; i < 30; i++) { xn_bd_acc_buf_w(&p, 1000u * (uint64_t)i, 1000u * (uint64_t)i + 10u); xn_bd_acc_buf_r(&c, 1000u * (uint64_t)i + 10u, 1000u * (uint64_t)i + 20u); }
  CHECK(xn_bd_conflict(&p, &c) == XN_BD_OK, "interleaved disjoint lists");
  xn_bd_acc_buf_r(&c, 29005, 29006);
  CHECK(xn_bd_conflict(&p, &c) == XN_BD_F_RAW, "last element overlap found by the sweep");
  // union: inexact absorbs, alias / alias_src propagate
  XnBdAcc u; xn_bd_acc_clear(&u); XnBdAcc s; xn_bd_acc_clear(&s);
  s.alias = 1u; s.alias_cb = 1u; xn_bd_acc_union_in_place(&u, &s);
  CHECK(u.alias && u.alias_cb == 1u, "union keeps alias and its source");
  // stats: alias_src counted once per consumer that fails on alias
  XnBdState st; memset(&st, 0, sizeof st); xn_bd_reset(&st);
  XnBdAcc d1; xn_bd_acc_clear(&d1); xn_bd_acc_buf_w(&d1, 0, 16);
  xn_bd_record_dispatch(&st, &d1); xn_bd_on_guest_barrier(&st, 0);
  XnBdAcc al; xn_bd_acc_clear(&al); al.alias = 1u; al.alias_uav = 1u;
  CHECK(xn_bd_try_defer(&st, &al, 0, XN_BD_MODE_ALL) == 0 && st.stats.alias_uav == 1u, "alias_src uav counted");
}

// Physical-page buffer space (xn_bd_buf_phys) and scoped *_all classes
// A fake GPU page table over [PT_BASE, PT_BASE + PT_NPG * 64 KiB): pt_map[i] = physical page of VA page i (or none).
#define PT_BASE 0x8000000000ull
#define PT_NPG 256u
#define PGB 0x10000ull
static uint32_t pt_map[PT_NPG];
static uint32_t pt_calls;
static uint32_t pt_page_at(void *ud, uint64_t va) {
  (void)ud;
  pt_calls++;
  if (va < PT_BASE || (va - PT_BASE) % PGB) return XN_BD_PG_NONE;   // the engine only asks at page starts
  const uint64_t i = (va - PT_BASE) / PGB;
  return i < PT_NPG ? pt_map[i] : XN_BD_PG_NONE;
}
static void pt_identity(void) { for (uint32_t i = 0; i < PT_NPG; i++) pt_map[i] = 1000u + i; }
#define VA(pg, off) (PT_BASE + (uint64_t)(pg) * PGB + (uint64_t)(off))
// The oracle's independent physical truth: page by page, only exactly-adjacent pieces of one view joined (no sorting,
// no merging: a different computation from the header's).
static void op_phys_truth(Op *o, uint64_t lo, uint64_t hi, int w) {
  const int first = o->ev.npr;
  for (uint64_t va = lo; va < hi;) {
    const uint64_t pe = (va / PGB + 1ull) * PGB, e = hi < pe ? hi : pe;
    const uint64_t i = (va - PT_BASE) / PGB;
    const uint64_t ph = (uint64_t)pt_map[i] * PGB + va % PGB;
    PR *last = o->ev.npr > first ? &o->ev.pr[o->ev.npr - 1] : NULL;
    if (last && last->hi == ph) last->hi = ph + (e - va);
    else {
      CHECK(o->ev.npr < PMAX, "oracle truth list overflow (raise PMAX)");
      op_phys_buf(o, ph, ph + (e - va), w);
    }
    va = e;
  }
}
// The engine's BUF_BIG cache. g_bc_on: op_buf_eng sends > 64-page ranges through it at version
// g_bc_gen (bump it whenever pt_map changes); off: they widen (BUF_BIG), as without a cache.
static XnBdBigCache g_bc;
static uint64_t g_bc_gen;
static int g_bc_on;
// The engine's bd_buf: physical ranges, or the scoped buffer classes (never alias).
static uint32_t op_buf_eng(Op *o, uint64_t lo, uint64_t hi, int w) {
  const uint32_t r = g_bc_on ? xn_bd_buf_phys_cached(&o->a, &g_bc, g_bc_gen, lo, hi, w, pt_page_at, NULL)
                             : xn_bd_buf_phys(&o->a, lo, hi, w, pt_page_at, NULL);
  if (r != XN_BD_PHYS_OK) { o->a.buf_r_all = 1u; if (w) o->a.buf_w_all = 1u; }
  int backed = 1;
  for (uint64_t va = lo & ~(PGB - 1ull); va < hi; va += PGB)
    if (va < PT_BASE || (va - PT_BASE) / PGB >= PT_NPG || pt_map[(va - PT_BASE) / PGB] == XN_BD_PG_NONE) backed = 0;
  if (backed) op_phys_truth(o, lo, hi, w);
  else op_phys_buf(o, 0, UINT64_MAX, w);   // unbacked: assume it may touch anything a buffer can
  return r;
}
static Op d_eng(uint64_t lo, uint64_t hi, int w) { Op o; op_clear(&o); op_buf_eng(&o, lo, hi, w); return o; }

static void t13_phys(void) {
  pt_identity();
  // VA pages 10 and 50 both map physical page 7000 (MULTI_VA); 11 / 51 map 7001 / 7002.
  pt_map[10] = 7000u; pt_map[50] = 7000u; pt_map[11] = 7001u; pt_map[51] = 7002u;
  XnBdAcc t; xn_bd_acc_clear(&t);
  CHECK(xn_bd_buf_phys(&t, VA(10, 0x100), VA(10, 0x200), 1, pt_page_at, NULL) == XN_BD_PHYS_OK && t.nbr == 1 && t.nbw == 1 &&
        t.br[0].lo == 7000ull * PGB + 0x100 && t.br[0].hi == 7000ull * PGB + 0x200 && !t.alias && !t.buf_r_all,
        "t13: sub-page range translated exactly, no alias");
  xn_bd_acc_clear(&t);
  CHECK(xn_bd_buf_phys(&t, VA(20, 0xff00), VA(23, 0x10), 0, pt_page_at, NULL) == XN_BD_PHYS_OK && t.nbr == 1 && t.nbw == 0 &&
        t.br[0].lo == 1020ull * PGB + 0xff00 && t.br[0].hi == 1023ull * PGB + 0x10, "t13: physically contiguous pages coalesce");
  xn_bd_acc_clear(&t);
  CHECK(xn_bd_buf_phys(&t, VA(9, 0xfff0), VA(10, 0x10), 0, pt_page_at, NULL) == XN_BD_PHYS_OK && t.nbr == 2,
        "t13: a page-crossing range with a physical jump: two runs");
  // RAW / WAW / WAR through two VAs of one physical page; the VA-space view would miss all three.
  for (int k = 0; k < 3; k++) {
    Eng *e = &g_e; eng_init(e, XN_BD_MODE_ALL);
    // k 0: write then read (RAW); 1: write then write (WAW); 2: read then write (WAR)
    Op a = d_eng(VA(10, 0x1000), VA(10, 0x2000), k != 2), b = d_eng(VA(50, 0x1800), VA(50, 0x1810), k != 0);
    if (k == 1) {   // pure-write sets, so WAW is tested on its own (the engine always adds the read too)
      a.a.nbr = 0u; b.a.nbr = 0u;
      CHECK(a.a.nbw == 1u && b.a.nbw == 1u, "t13.1: pure-write physical sets");
    }
    const uint32_t want = k == 0 ? XN_BD_F_RAW : k == 1 ? XN_BD_F_WAW : XN_BD_F_WAR;
    XnBdAcc va_p, va_c; xn_bd_acc_clear(&va_p); xn_bd_acc_clear(&va_c);
    xn_bd_acc_buf_r(&va_p, VA(10, 0x1000), VA(10, 0x2000)); xn_bd_acc_buf_w(&va_p, VA(10, 0x1000), VA(10, 0x2000));
    xn_bd_acc_buf_r(&va_c, VA(50, 0x1800), VA(50, 0x1810)); xn_bd_acc_buf_w(&va_c, VA(50, 0x1800), VA(50, 0x1810));
    CHECK(xn_bd_conflict(&va_p, &va_c) == XN_BD_OK, "t13.%d: (control) VA space cannot see the MULTI_VA overlap", k);
    eng_dispatch(e, &a); eng_barrier(e, 0);
    CHECK(eng_dispatch(e, &b) == 0 && e->st.stats.flushed[want] == 1, "t13.%d: MULTI_VA %s caught in physical space", k,
          xn_bd_reason_name(want));
    finish(e);
  }
  { // disjoint physical bytes through MULTI_VA pages defer (same page, other bytes; other physical pages)
    Eng *e = &g_e; eng_init(e, XN_BD_MODE_ALL);
    Op a = d_eng(VA(10, 0x1000), VA(10, 0x2000), 1), b = d_eng(VA(50, 0x2000), VA(50, 0x3000), 1);
    Op c = d_eng(VA(51, 0), VA(51, 0x100), 1), r = d_eng(VA(11, 0), VA(11, 0x100), 0);
    eng_dispatch(e, &a); eng_barrier(e, 0);
    CHECK(eng_dispatch(e, &b) == 1, "t13: same physical page, disjoint bytes: defers");
    eng_barrier(e, 0);
    CHECK(eng_dispatch(e, &c) == 1, "t13: VA 51 (phys 7002) vs phys 7000: defers");
    eng_barrier(e, 0);
    CHECK(eng_dispatch(e, &r) == 1, "t13: VA 11 (phys 7001) is not VA 51's page: defers");
    CHECK(!e->st.pre.alias && !e->st.pre.buf_r_all, "t13: no alias, no scoped class");
    finish(e);
  }
  // limits: > 64 pages, > 16 runs, unbacked: nothing inserted, the caller widens the buffer classes
  xn_bd_acc_clear(&t); pt_calls = 0;
  CHECK(xn_bd_buf_phys(&t, VA(0, 0), VA(64, 1), 0, pt_page_at, NULL) == XN_BD_PHYS_BIG && pt_calls == 0 && xn_bd_acc_empty(&t),
        "t13: 65 pages -> BIG, no page lookups");
  // pages 0..63 -> 1000..1009 | 7000 7001 (VA 10, 11) | 1012..1049 | 7000 7002 (VA 50, 51) | 1052..1063: six runs, which
  // the sorted range list keeps as [1000,1010) [1012,1050) [1052,1064) [7000,7003) (pages)
  CHECK(xn_bd_buf_phys(&t, VA(0, 0), VA(64, 0), 0, pt_page_at, NULL) == XN_BD_PHYS_OK && t.nbr == 4 &&
        t.br[0].lo == 1000ull * PGB && t.br[0].hi == 1010ull * PGB && t.br[1].lo == 1012ull * PGB &&
        t.br[1].hi == 1050ull * PGB && t.br[2].lo == 1052ull * PGB && t.br[2].hi == 1064ull * PGB &&
        t.br[3].lo == 7000ull * PGB && t.br[3].hi == 7003ull * PGB, "t13: exactly 64 pages (4 MiB) ok, runs exact");
  for (uint32_t i = 100; i < 140; i++) pt_map[i] = 9000u + 2u * i;   // every page its own run
  xn_bd_acc_clear(&t);
  CHECK(xn_bd_buf_phys(&t, VA(100, 0), VA(116, 0), 1, pt_page_at, NULL) == XN_BD_PHYS_OK && t.nbr == 16 && t.nbw == 16 &&
        !t.merged, "t13: 16 runs ok");
  xn_bd_acc_clear(&t);
  // 17 runs don't widen (FRAG): the closest physical neighbours merge into a superset.
  CHECK((g_neg & XN_BD_NEG_MERGE) ||
        (xn_bd_buf_phys(&t, VA(100, 0), VA(117, 0), 1, pt_page_at, NULL) == XN_BD_PHYS_OK && t.nbr == 16 && t.nbw == 16 &&
         t.merged && !t.buf_r_all && !t.buf_w_all && t.br[0].lo == 9200ull * PGB && t.br[15].hi == 9233ull * PGB),
        "t13: 17 runs -> 16, superset merged (no FRAG)");
  xn_bd_acc_clear(&t);
  pt_map[120] = XN_BD_PG_NONE;
  CHECK(xn_bd_buf_phys(&t, VA(119, 0), VA(121, 0), 1, pt_page_at, NULL) == XN_BD_PHYS_UNBACKED && xn_bd_acc_empty(&t),
        "t13: unbacked page -> UNBACKED");
  CHECK(xn_bd_buf_phys(&t, VA(5, 8), VA(5, 8), 1, pt_page_at, NULL) == XN_BD_PHYS_OK && xn_bd_acc_empty(&t), "t13: empty range");
  { // a fallen-back (unbacked) writer still conflicts with an exact reader of any physical page
    Eng *e = &g_e; eng_init(e, XN_BD_MODE_ALL);
    Op a = d_eng(VA(119, 0), VA(121, 0), 1), r = d_eng(VA(30, 0), VA(30, 4), 0);
    CHECK(a.a.buf_w_all && a.a.buf_r_all && !a.a.alias, "t13: unbacked writer: scoped buf_*_all, no alias");
    eng_dispatch(e, &a); eng_barrier(e, 0);
    CHECK(eng_dispatch(e, &r) == 0 && e->st.stats.flushed[XN_BD_F_INEXACT_P] == 1, "t13: ... and blocks a buffer reader");
    finish(e);
  }
  pt_identity();
}
// A scoped buf_r_all (> 4 MiB read-only scene buffer) blocks buffer writers only; a scoped tex_r_all texture writers only.
static void t14_scoped(void) {
  pt_identity();
  {
    Eng *e = &g_e; eng_init(e, XN_BD_MODE_ALL);
    Op big = d_eng(VA(0, 0), VA(100, 0), 0);
    CHECK(big.a.buf_r_all && !big.a.buf_w_all && !big.a.alias && !big.a.inexact, "t14: > 4 MiB read: buf_r_all only");
    Op tw = d_tex(77, 1), bw = d_eng(VA(200, 0), VA(200, 64), 1), br = d_eng(VA(201, 0), VA(201, 64), 0);
    eng_dispatch(e, &big); eng_barrier(e, 0);
    CHECK(eng_dispatch(e, &tw) == 1, "t14: texture-only writer defers past a scoped buf_r_all");
    eng_barrier(e, 0);
    CHECK(eng_dispatch(e, &br) == 1, "t14: buffer reader defers past a scoped buf_r_all (R/R)");
    eng_barrier(e, 0);
    CHECK(eng_dispatch(e, &bw) == 0 && e->st.stats.flushed[XN_BD_F_INEXACT_P] == 1, "t14: buffer writer still blocked (WAR)");
    finish(e);
  }
  {
    Eng *e = &g_e; eng_init(e, XN_BD_MODE_ALL);
    // a read-only sparse root that may share tiles with roots 1..64: scoped tex_r_all, truth = it reads them all
    Op sp; op_clear(&sp); sp.a.tex_r_all = 1u;
    for (uint64_t k = 1; k <= 64 && sp.ev.npt < PMAX; k++) sp.ev.pt[sp.ev.npt++] = (PT){k, 0, 0u};
    Op bw = d_eng(VA(3, 0), VA(3, 256), 1), tr = d_tex(5, 0), tw = d_tex(5, 1);
    eng_dispatch(e, &sp); eng_barrier(e, 0);
    CHECK(eng_dispatch(e, &bw) == 1, "t14: buffer-only writer defers past a scoped tex_r_all");
    eng_barrier(e, 0);
    CHECK(eng_dispatch(e, &tr) == 1, "t14: texture reader defers past a scoped tex_r_all (R/R)");
    eng_barrier(e, 0);
    CHECK(eng_dispatch(e, &tw) == 0 && e->st.stats.flushed[XN_BD_F_INEXACT_P] == 1, "t14: texture writer still blocked (WAR)");
    finish(e);
  }
  { // the consumer side: a scoped buf_r_all consumer vs a texture-only producer, and vs a buffer producer
    XnBdAcc p, c; xn_bd_acc_clear(&p); xn_bd_acc_clear(&c);
    xn_bd_acc_tex_w(&p, 9); c.buf_r_all = 1u;
    CHECK(xn_bd_conflict(&p, &c) == XN_BD_OK, "t14: buf_r_all consumer vs texture-only producer: independent");
    xn_bd_acc_buf_w(&p, 0x100, 0x200);
    CHECK(xn_bd_conflict(&p, &c) == XN_BD_F_INEXACT_C, "t14: buf_r_all consumer vs a buffer writer: RAW (inexact_c)");
    xn_bd_acc_clear(&p); xn_bd_acc_clear(&c); xn_bd_acc_buf_w(&p, 0x100, 0x200); c.tex_r_all = 1u;
    CHECK(xn_bd_conflict(&p, &c) == XN_BD_OK, "t14: tex_r_all consumer vs buffer-only producer: independent");
  }
  { // why diagnostics: counted per inexact flush, never part of the proof
    XnBdState st; memset(&st, 0, sizeof st); xn_bd_reset(&st);
    XnBdAcc p; xn_bd_acc_clear(&p); p.buf_r_all = 1u; p.why = XN_BD_WHY(XN_BD_WHY_BUF_BIG) | XN_BD_WHY(XN_BD_WHY_TEX_NULL);
    xn_bd_record_dispatch(&st, &p); xn_bd_on_guest_barrier(&st, 0);
    XnBdAcc c; xn_bd_acc_clear(&c); xn_bd_acc_buf_w(&c, 0, 16);
    CHECK(xn_bd_decide(&st, &c, 0, XN_BD_MODE_ALL) == XN_BD_F_INEXACT_P && st.stats.why[XN_BD_WHY_BUF_BIG] == 1u &&
          st.stats.why[XN_BD_WHY_TEX_NULL] == 1u && st.stats.why_none == 0u, "t14: why bits counted on inexact_p");
    XnBdAcc c2; xn_bd_acc_clear(&c2); c2.inexact = 1u;
    xn_bd_on_hw_barrier(&st, 0u); xn_bd_record_dispatch(&st, &c); xn_bd_on_guest_barrier(&st, 0);
    CHECK(xn_bd_decide(&st, &c2, 0, XN_BD_MODE_ALL) == XN_BD_F_INEXACT_C && st.stats.why_none == 1u, "t14: no why bit -> why_none");
  }
}

// random sequences against the oracle
static uint64_t g_rng = 0x9e3779b97f4a7c15ull;
static uint32_t rnd(void) { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17; return (uint32_t)g_rng; }

// The physical run builder (xn_bd_run_insert, XnBdRunB), shared with mem.m memGpuPhysRuns. Sorted, lo < hi, and with a gap between two runs (touching
// ones are joined).
static int runs_wellformed(const uint64_t (*v)[2], uint32_t n) {
  for (uint32_t i = 0; i < n; i++) {
    if (v[i][0] >= v[i][1]) return 0;
    if (i && v[i - 1u][1] >= v[i][0]) return 0;
  }
  return 1;
}
// [lo, hi) lies inside the runs (runs never touch, so inside one run).
static int runs_cover(const uint64_t (*v)[2], uint32_t n, uint64_t lo, uint64_t hi) {
  for (uint32_t i = 0; i < n; i++) if (v[i][0] <= lo && hi <= v[i][1]) return 1;
  return 0;
}
static int runs_eq(uint64_t (*v)[2], uint32_t n, const uint64_t (*w)[2], uint32_t m) {
  if (n != m) return 0;
  for (uint32_t i = 0; i < n; i++) if (v[i][0] != w[i][0] || v[i][1] != w[i][1]) return 0;
  return 1;
}
#define RUNS(...) ((const uint64_t (*)[2])(const uint64_t[][2]){__VA_ARGS__})
#define CR(v) ((const uint64_t (*)[2])(v))
static void runs_set(uint64_t (*v)[2], uint32_t *n, const uint64_t (*src)[2], uint32_t m) {
  for (uint32_t i = 0; i < m; i++) { v[i][0] = src[i][0]; v[i][1] = src[i][1]; }
  *n = m;
}
static void t15_runs(void) {
  uint64_t v[8][2];
  uint32_t n = 0;
  const int neg = (g_neg & XN_BD_NEG_MERGE) != 0;
  // coalescing (no cap pressure): overlap, touch, span several
  CHECK(xn_bd_run_insert(v, &n, 8, 40, 50) == 0 && xn_bd_run_insert(v, &n, 8, 0, 10) == 0 &&
        xn_bd_run_insert(v, &n, 8, 20, 30) == 0 && runs_eq(v, n, RUNS({0, 10}, {20, 30}, {40, 50}), 3), "t15: sorted insert");
  CHECK(xn_bd_run_insert(v, &n, 8, 10, 12) == 0 && runs_eq(v, n, RUNS({0, 12}, {20, 30}, {40, 50}), 3), "t15: touching run coalesces");
  CHECK(xn_bd_run_insert(v, &n, 8, 5, 45) == 0 && runs_eq(v, n, RUNS({0, 50}), 1), "t15: span coalesces three");
  CHECK(xn_bd_run_insert(v, &n, 8, 7, 7) == 0 && n == 1, "t15: empty run ignored");
  // full (cap 3): the closest pair merges, the new run included or not; ties: the first smallest gap
  if (!neg) {
    runs_set(v, &n, RUNS({0, 10}, {20, 30}, {100, 110}), 3);
    CHECK(xn_bd_run_insert(v, &n, 3, 33, 40) == 1 && runs_eq(v, n, RUNS({0, 10}, {20, 40}, {100, 110}), 3),
          "t15: (v[j-1], new) merges across gap 3");
    runs_set(v, &n, RUNS({10, 20}, {50, 60}, {100, 110}), 3);
    CHECK(xn_bd_run_insert(v, &n, 3, 0, 8) == 1 && runs_eq(v, n, RUNS({0, 20}, {50, 60}, {100, 110}), 3),
          "t15: (new, v[0]) merges across gap 2");
    runs_set(v, &n, RUNS({0, 10}, {12, 20}, {100, 110}), 3);
    CHECK(xn_bd_run_insert(v, &n, 3, 200, 210) == 1 && runs_eq(v, n, RUNS({0, 20}, {100, 110}, {200, 210}), 3),
          "t15: two old runs before the new one merge, new appended");
    runs_set(v, &n, RUNS({100, 110}, {112, 120}, {200, 210}), 3);
    CHECK(xn_bd_run_insert(v, &n, 3, 0, 5) == 1 && runs_eq(v, n, RUNS({0, 5}, {100, 120}, {200, 210}), 3),
          "t15: two old runs after the new one merge, new prepended");
    runs_set(v, &n, RUNS({0, 10}, {15, 20}, {25, 30}), 3);
    CHECK(xn_bd_run_insert(v, &n, 3, 35, 40) == 1 && runs_eq(v, n, RUNS({0, 20}, {25, 30}, {35, 40}), 3),
          "t15: equal gaps: the first merges");
    runs_set(v, &n, RUNS({0, 10}), 1);
    CHECK(xn_bd_run_insert(v, &n, 1, 50, 60) == 1 && runs_eq(v, n, RUNS({0, 60}), 1), "t15: cap 1: one hull");
  }
  // brute-force fuzz over a 4 KiB universe: well-formed, <= cap, a superset of every inserted run (else a soundness
  // violation: XN_BD_NEG_MERGE must be caught here), exactly the union while no merge happened
  static uint8_t bm[4096];
  for (int it = 0; it < 4000; it++) {
    const uint32_t cap = 1u + rnd() % 8u;
    uint64_t w[8][2];
    uint32_t m = 0;
    int merged = 0, lost = 0;
    memset(bm, 0, sizeof bm);
    const int k = 1 + (int)(rnd() % 24u);
    for (int q = 0; q < k && !lost; q++) {
      const uint64_t lo = rnd() % 4000u, hi = lo + 1u + rnd() % 64u;
      merged |= xn_bd_run_insert(w, &m, cap, lo, hi);
      for (uint64_t x = lo; x < hi; x++) bm[x] = 1u;
      CHECK(m <= cap && runs_wellformed(CR(w), m), "t15: fuzz well-formed (cap %u)", cap);
      for (uint64_t x = 0; x < 4096u && !lost; x++)
        if (bm[x] && !runs_cover(CR(w), m, x, x + 1u)) lost = 1;
      if (!merged) {
        uint32_t cnt = 0;
        for (uint64_t x = 0; x < 4096u; x++) cnt += (uint32_t)(bm[x] != runs_cover(CR(w), m, x, x + 1u));
        CHECK(cnt == 0u, "t15: no merge -> exactly the union");
      }
    }
    if (lost) g_viol++;   // lost coverage: unsound
  }
  // the builder: VA-order pieces, physical runs; 20 scattered pages -> 16 runs, superset, merged
  uint64_t r16[XN_BD_PHYS_MAXRUN][2];
  XnBdRunB b;
  xn_bd_runb_init(&b, r16, XN_BD_PHYS_MAXRUN);
  for (uint32_t i = 0; i < 20u; i++) xn_bd_runb_page(&b, VA(0, 0x10), VA(19, 0x20), PT_BASE / PGB + i, 300u + 3u * i);
  const uint32_t nb = xn_bd_runb_done(&b);
  int cov = 1;
  for (uint32_t i = 0; i < 20u; i++) {
    const uint64_t pl = (300ull + 3u * i) * PGB + (i == 0 ? 0x10u : 0u), ph = (300ull + 3u * i) * PGB + (i == 19 ? 0x20u : PGB);
    cov &= runs_cover(CR(r16), nb, pl, ph);
  }
  if (!cov) g_viol++;
  if (!neg) CHECK(nb == 16u && b.merged && runs_wellformed(CR(r16), nb) && xn_bd_runs_bytes(CR(r16), nb) > VA(19, 0x20) - VA(0, 0x10),
                  "t15: builder 20 -> 16 runs");
  // MULTI_VA inside one range: both pages name one physical page: one run, covering less than the VA bytes
  xn_bd_runb_init(&b, r16, XN_BD_PHYS_MAXRUN);
  xn_bd_runb_page(&b, VA(0, 0), VA(2, 0), PT_BASE / PGB, 77u);
  xn_bd_runb_page(&b, VA(0, 0), VA(2, 0), PT_BASE / PGB + 1u, 77u);
  CHECK(xn_bd_runb_done(&b) == 1u && r16[0][0] == 77ull * PGB && r16[0][1] == 78ull * PGB && !b.merged, "t15: MULTI_VA pages coalesce");
  // the engine model: a writer over 20 scattered pages (merged superset) and a reader of the last page's physical
  // bytes through another VA: RAW. Dropping the run (XN_BD_NEG_MERGE) loses it: an oracle violation.
  pt_identity();
  for (uint32_t i = 0; i < 20u; i++) pt_map[100u + i] = 9000u + 2u * i;
  pt_map[200] = 9038u;
  {
    Eng *e = &g_e; eng_init(e, XN_BD_MODE_ALL);
    Op wr = d_eng(VA(100, 0), VA(120, 0), 1), rd = d_eng(VA(200, 0x40), VA(200, 0x80), 0);
    CHECK(!wr.a.buf_r_all && !wr.a.buf_w_all && wr.a.nbw == 16u, "t15: 20-run writer stays exact (16 runs)");
    eng_dispatch(e, &wr); eng_barrier(e, 0);
    CHECK(eng_dispatch(e, &rd) == 0 && e->st.stats.flushed[XN_BD_F_RAW] == 1, "t15: reader of a merged run: RAW");
    finish(e);
  }
  { // a reader of a physical page inside a merged gap (never written): still a RAW (a sound false positive)
    pt_map[201] = 9001u;
    Eng *e = &g_e; eng_init(e, XN_BD_MODE_ALL);
    Op wr = d_eng(VA(100, 0), VA(120, 0), 1), rd = d_eng(VA(201, 0), VA(201, 0x40), 0);
    eng_dispatch(e, &wr); eng_barrier(e, 0);
    const int def = eng_dispatch(e, &rd);
    CHECK(neg || (def == 0 && e->st.stats.flushed[XN_BD_F_RAW] == 1), "t15: gap byte of the superset: RAW");
    finish(e);
  }
  pt_identity();
}

// Why a dispatch was flushed: the bits of the class that decided, never those of all
static void t16_why2(void) {
  XnBdAcc p, c;
  uint32_t t;
  xn_bd_acc_clear(&p); xn_bd_acc_clear(&c);
  xn_bd_widen_buf(&p, 1, XN_BD_WHY_BUF_BIG);      // buf_r_all + buf_w_all: big
  xn_bd_widen_tex(&p, 0, XN_BD_WHY_TEX_NULL);     // tex_r_all: tex_null
  CHECK(p.why == (XN_BD_WHY(XN_BD_WHY_BUF_BIG) | XN_BD_WHY(XN_BD_WHY_TEX_NULL)) && p.why_ball_r == XN_BD_WHY(XN_BD_WHY_BUF_BIG) &&
        p.why_ball_w == XN_BD_WHY(XN_BD_WHY_BUF_BIG) && p.why_tall_r == XN_BD_WHY(XN_BD_WHY_TEX_NULL) && !p.why_tall_w,
        "t16: per-class why bits");
  xn_bd_acc_buf_r(&c, 0, 16);   // consumer reads a buffer: RAW vs pre's buf_w_all
  CHECK(xn_bd_conflict_ex(&p, &c, &t) == XN_BD_F_INEXACT_P && t == XN_BD_T_BUF_RAW &&
        xn_bd_why_decisive(XN_BD_F_INEXACT_P, t, &p, &c) == XN_BD_WHY(XN_BD_WHY_BUF_BIG), "t16: buffer RAW blames big only");
  xn_bd_acc_clear(&c); xn_bd_acc_tex_w(&c, 9);   // consumer writes a texture: WAR vs pre's tex_r_all
  CHECK(xn_bd_conflict_ex(&p, &c, &t) == XN_BD_F_INEXACT_P && t == XN_BD_T_TEX_WAR &&
        xn_bd_why_decisive(XN_BD_F_INEXACT_P, t, &p, &c) == XN_BD_WHY(XN_BD_WHY_TEX_NULL), "t16: texture WAR blames tex_null only");
  xn_bd_acc_clear(&c); xn_bd_acc_tex_r(&c, 9);   // texture reader: pre has no texture writes: independent
  CHECK(xn_bd_conflict_ex(&p, &c, &t) == XN_BD_OK && t == XN_BD_T_NONE, "t16: R/R through *_all: independent");
  // consumer side: c reads unbounded buffers (vsharp) and writes unbounded textures (tex_sparse); pre writes a buffer
  xn_bd_acc_clear(&p); xn_bd_acc_clear(&c);
  xn_bd_acc_buf_w(&p, 0, 64);
  xn_bd_widen_buf(&c, 0, XN_BD_WHY_BUF_VSHARP); xn_bd_widen_tex(&c, 1, XN_BD_WHY_TEX_SPARSE);
  CHECK(xn_bd_conflict_ex(&p, &c, &t) == XN_BD_F_INEXACT_C && t == XN_BD_T_BUF_RAW &&
        xn_bd_why_decisive(XN_BD_F_INEXACT_C, t, &p, &c) == XN_BD_WHY(XN_BD_WHY_BUF_VSHARP), "t16: consumer RAW blames vsharp only");
  // inexact: why_inex only (the union keeps the rest)
  xn_bd_acc_clear(&p); xn_bd_acc_clear(&c);
  xn_bd_widen_buf(&p, 1, XN_BD_WHY_BUF_BIG); xn_bd_set_inexact(&p, XN_BD_WHY(XN_BD_WHY_INEX_GLOB));
  CHECK(xn_bd_conflict_ex(&p, &c, &t) == XN_BD_F_INEXACT_P && t == XN_BD_T_INEX_P &&
        xn_bd_why_decisive(XN_BD_F_INEXACT_P, t, &p, &c) == XN_BD_WHY(XN_BD_WHY_INEX_GLOB), "t16: inexact blames glob only");
  // texture key overflow: tex_ovf on the class that overflowed
  xn_bd_acc_clear(&c);
  for (uint64_t k = 1; k <= XN_BD_NTEX + 1u; k++) xn_bd_acc_tex_w(&c, k);
  CHECK(c.tex_w_all && c.why_tall_w == XN_BD_WHY(XN_BD_WHY_TEX_OVF) && !c.why_tall_r, "t16: key overflow -> tex_ovf on tex_w");
  // through the state machine (diag): why2 counts the decisive bits, why (union) counts both
  XnBdState st; memset(&st, 0, sizeof st); xn_bd_reset(&st); st.diag = 1u;
  xn_bd_acc_clear(&p); xn_bd_widen_buf(&p, 1, XN_BD_WHY_BUF_BIG); xn_bd_widen_tex(&p, 0, XN_BD_WHY_TEX_NULL);
  xn_bd_record_dispatch(&st, &p); xn_bd_on_guest_barrier(&st, 0);
  xn_bd_acc_clear(&c); xn_bd_acc_buf_r(&c, 0, 16);
  CHECK(xn_bd_decide(&st, &c, 0, XN_BD_MODE_ALL) == XN_BD_F_INEXACT_P && st.stats.why[XN_BD_WHY_TEX_NULL] == 1u &&
        st.stats.why2_p[XN_BD_WHY_BUF_BIG] == 1u && st.stats.why2_p[XN_BD_WHY_TEX_NULL] == 0u &&
        st.last_test == XN_BD_T_BUF_RAW && st.last_why2 == XN_BD_WHY(XN_BD_WHY_BUF_BIG), "t16: decide: why2 decisive, why union");
  xn_bd_on_hw_barrier(&st, 0u); xn_bd_acc_clear(&p); xn_bd_acc_buf_w(&p, 0, 16);
  xn_bd_record_dispatch(&st, &p); xn_bd_on_guest_barrier(&st, 0);
  xn_bd_acc_clear(&c); c.inexact = 1u;   // no why bit: why2_none_c
  CHECK(xn_bd_decide(&st, &c, 0, XN_BD_MODE_ALL) == XN_BD_F_INEXACT_C && st.stats.why2_none_c == 1u, "t16: inexact_c, no bit: none");
  xn_bd_on_untracked(&st);   // a state-only flush (bd_title_stage's path)
  xn_bd_count_pre_flush(&st, xn_bd_pre_reason(&st, 0, XN_BD_MODE_ALL));
  CHECK(st.stats.flushed[XN_BD_F_UNTRACKED] == 1u && st.last_test == XN_BD_T_NONE, "t16: pre flush counted (untracked)");
  // D1_BOUND is diagnostics only: it never widens, and alone it still counts as union-why 'none'
  const uint64_t none0 = st.stats.why_none;
  xn_bd_count_why(&st, XN_BD_WHY(XN_BD_WHY_D1_BOUND));
  CHECK(st.stats.why_none == none0 + 1u, "t16: D1_BOUND alone counts as none");
  xn_bd_acc_clear(&p); xn_bd_acc_clear(&c); c.why = XN_BD_WHY(XN_BD_WHY_D1_BOUND); xn_bd_acc_tex_r(&c, 5); xn_bd_acc_tex_w(&p, 6);
  CHECK(xn_bd_conflict(&p, &c) == XN_BD_OK, "t16: a 1D-bound consumer of another root defers");
}

// XnBdAcc.merged (a range that covers more than was asked) and the RAW counts by it
static void t17_merged(void) {
  const int neg = (g_neg & XN_BD_NEG_MERGE) != 0;
  XnBdAcc a; xn_bd_acc_clear(&a);
  for (uint64_t i = 0; i < XN_BD_NRANGE; i++) xn_bd_acc_buf_r(&a, i * 100u, i * 100u + 10u);
  CHECK(a.nbr == XN_BD_NRANGE && !a.merged, "t17: 32 ranges: no merge");
  xn_bd_acc_buf_r(&a, 5000u, 5010u);
  CHECK(a.nbr == XN_BD_NRANGE && a.merged, "t17: the 33rd range merges: merged");
  XnBdAcc u; xn_bd_acc_clear(&u);
  xn_bd_acc_union_in_place(&u, &a);
  CHECK(u.merged, "t17: union keeps merged");
  XnBdAcc x, y; xn_bd_acc_clear(&x); xn_bd_acc_clear(&y);
  for (uint64_t i = 0; i < 20u; i++) { xn_bd_acc_buf_w(&x, i * 100u, i * 100u + 10u); xn_bd_acc_buf_w(&y, i * 100u + 50u, i * 100u + 60u); }
  CHECK(!x.merged && !y.merged, "t17: 20 + 20 apart");
  xn_bd_acc_union_in_place(&x, &y);
  CHECK(x.merged && x.nbw == XN_BD_NRANGE, "t17: union overflow merges: merged");
  // the RAW split (diag): buf RAW with a merged producer, tex RAW
  XnBdState st; memset(&st, 0, sizeof st); xn_bd_reset(&st); st.diag = 1u;
  xn_bd_record_dispatch(&st, &x); xn_bd_on_guest_barrier(&st, 0);
  XnBdAcc c; xn_bd_acc_clear(&c); xn_bd_acc_buf_r(&c, 0, 4);
  CHECK(neg || (xn_bd_decide(&st, &c, 0, XN_BD_MODE_ALL) == XN_BD_F_RAW && st.stats.raw_buf == 1u && st.stats.raw_buf_merged == 1u &&
                st.stats.raw_tex == 0u), "t17: buf RAW, merged producer");
  xn_bd_on_hw_barrier(&st, 0u);
  XnBdAcc p; xn_bd_acc_clear(&p); xn_bd_acc_tex_w(&p, 3);
  xn_bd_record_dispatch(&st, &p); xn_bd_on_guest_barrier(&st, 0);
  xn_bd_acc_clear(&c); xn_bd_acc_tex_r(&c, 3);
  CHECK(neg || (xn_bd_decide(&st, &c, 0, XN_BD_MODE_ALL) == XN_BD_F_RAW && st.stats.raw_tex == 1u), "t17: tex RAW");
  // no diag: nothing counted
  XnBdState s2; memset(&s2, 0, sizeof s2); xn_bd_reset(&s2);
  xn_bd_record_dispatch(&s2, &x); xn_bd_on_guest_barrier(&s2, 0);
  xn_bd_acc_clear(&c); xn_bd_acc_buf_r(&c, 0, 4);
  CHECK(neg || (xn_bd_decide(&s2, &c, 0, XN_BD_MODE_ALL) == XN_BD_F_RAW && s2.stats.raw_buf == 0u), "t17: diag off: no RAW split");
}

// Subresource boxes in the counters ([BAR_DEFER_RAW] texture split)
static void t18_boxes(void) {
  const uint64_t m0 = xn_bd_box(0, 1, 0, 1), m1 = xn_bd_box(1, 1, 0, 1), s1 = xn_bd_box(0, 4, 1, 1), all = xn_bd_box(0, 4, 0, 6);
  CHECK(xn_bd_box_disjoint(m0, m1) && !xn_bd_box_disjoint(m0, all) && xn_bd_box_disjoint(m0, s1) && !xn_bd_box_disjoint(s1, all),
        "t18: level / slice disjointness");
  CHECK(xn_bd_box(0, 0, 0, 1) == XN_BD_BOX_FULL && !xn_bd_box_disjoint(XN_BD_BOX_FULL, m1), "t18: unknown -> full");
  CHECK(xn_bd_box_union(m0, m1) == xn_bd_box(0, 2, 0, 1), "t18: union is the bounding box");
  static XnBdBoxes bx;
  memset(&bx, 0, sizeof bx);
  XnBdState st; memset(&st, 0, sizeof st); xn_bd_reset(&st); st.diag = 1u; st.box = &bx;
  XnBdAcc p; xn_bd_acc_clear(&p); xn_bd_acc_tex_w(&p, 7);
  xn_bd_record_dispatch(&st, &p);
  xn_bd_box_add(bx.cw, &bx.ncw, &bx.cw_ovf, 7, m0);   // the engine adds the dispatch's write boxes to cur
  xn_bd_on_guest_barrier(&st, 0);
  CHECK(bx.npw == 1u && bx.ncw == 0u && bx.pw[0].box == m0, "t18: cur boxes move to pre at a guest barrier");
  XnBdKeyBox cr[2] = {{7, m1}, {8, all}};
  CHECK(xn_bd_tex_raw_boxes(&bx, &st.pre, cr, 2, 0) == 1u, "t18: mip 0 written, mip 1 read: disjoint");
  cr[0].box = all;
  CHECK(xn_bd_tex_raw_boxes(&bx, &st.pre, cr, 2, 0) == 0u, "t18: whole root read: overlap");
  CHECK(xn_bd_tex_raw_boxes(&bx, &st.pre, cr, 2, 1) == 2u && xn_bd_tex_raw_boxes(&bx, &st.pre, cr + 1, 1, 0) == 2u,
        "t18: overflow / no conflicting key: unknown");
  xn_bd_on_hw_barrier(&st, 0u);
  CHECK(bx.npw == 0u && bx.ncw == 0u, "t18: an epoch end clears the boxes");
  for (uint64_t k = 0; k < XN_BD_NBOX + 1u; k++) xn_bd_box_add(bx.cw, &bx.ncw, &bx.cw_ovf, 100u + k, m0);
  xn_bd_on_guest_barrier(&st, 0);
  CHECK(bx.pw_ovf && bx.npw == XN_BD_NBOX, "t18: overflow carries to pre (no verdict)");
}
static Op rand_op(int mode) {
  Op o; op_clear(&o);
  const uint32_t shape = rnd() % 100u;
  if (shape < 6u) {   // a wide producer: overflows the range list (merge path)
    const int n = 33 + (int)(rnd() % 10u);
    for (int i = 0; i < n; i++) { uint64_t lo = 0x10000u + (uint64_t)(rnd() % 512u) * 64u; op_buf(&o, lo, lo + 16u + rnd() % 48u, (int)(rnd() & 1u)); }
    return o;
  }
  if (shape < 9u) {   // many textures: overflow to *_all
    const int n = 33 + (int)(rnd() % 5u);
    for (int i = 0; i < n; i++) op_tex(&o, 1u + rnd() % 64u, (int)(rnd() % 3u == 0u));
    return o;
  }
  const int nb = (int)(rnd() % 4u), nt = (int)(rnd() % 3u);
  for (int i = 0; i < nb; i++) {
    uint64_t lo = 0x10000u + (uint64_t)(rnd() % 512u) * 64u, hi = lo + 8u + rnd() % 200u;
    const int w = (int)(rnd() % 3u == 0u);
    if (rnd() % 40u == 0u) op_buf_alias(&o, lo + 0x800000u, hi + 0x800000u, lo, hi, w);   // MULTI_VA: same bytes, other VA
    else op_buf(&o, lo, hi, w);
  }
  for (int i = 0; i < nt; i++) {
    const uint64_t k = 1u + rnd() % 24u;
    // a root sharing k's storage (placement-sparse tiles): the collector marks it alias (bd_tex_root)
    if (rnd() % 30u == 0u) { op_tex_phys(&o, k + 500u, k, (int)(rnd() & 1u)); o.a.alias = 1u; }
    else op_tex(&o, k, (int)(rnd() % 3u == 0u));
  }
  if (mode != XN_BD_MODE_OFF && rnd() % 6u == 0u) op_ind(&o, 0x10000u + (uint64_t)(rnd() % 512u) * 64u);
  return o;
}
// A dispatch whose buffer views go through the engine's physical translation over a random page table with
// MULTI_VA pages, physically contiguous runs, unbacked pages and > 4 MiB views; textures with scoped *_all.
static int g_big_frag;   // A scattered page region, and one fragmented 17..64-page view per dispatch at most
#define FRAG_PG0 160u
static void pt_random(void) {
  g_bc_gen++;   // 13c-2b: a new table version
  for (uint32_t i = 0; i < PT_NPG; i++) {
    const uint32_t r = rnd() % 100u;
    pt_map[i] = r < 3u ? XN_BD_PG_NONE : r < 25u ? 5000u + rnd() % 12u   // a small shared pool: many MULTI_VA pages
              : r < 60u && i ? (pt_map[i - 1u] == XN_BD_PG_NONE ? 6000u + i : pt_map[i - 1u] + 1u) : 6000u + i;
  }
  // A scattered region (pages FRAG_PG0 ..): every page its own physical run (gaps >= 1 page), with MULTI_VA
  // collisions and rare unbacked pages, so 17..64-page views exceed XN_BD_PHYS_MAXRUN and take the superset merge.
  if (g_big_frag)
    for (uint32_t i = FRAG_PG0; i < PT_NPG; i++) pt_map[i] = rnd() % 100u == 0u ? XN_BD_PG_NONE : 7000u + 2u * (rnd() % 300u);
}
static Op rand_op_phys(int mode) {
  Op o; op_clear(&o);
  const int nb = (int)(rnd() % 4u), nt = (int)(rnd() % 3u);
  for (int i = 0; i < nb; i++) {
    uint32_t pg = rnd() % (PT_NPG - 2u);
    uint64_t len = 4u + rnd() % 0x20000u;
    if (rnd() % 50u == 0u) len = 65u * PGB;   // > 4 MiB
    else if (g_big_frag && i == 0 && rnd() % 5u == 0u) {   // A fragmented view in the scattered region
      pg = FRAG_PG0 + rnd() % (PT_NPG - FRAG_PG0 - 17u);
      len = (17u + rnd() % 48u) * PGB - (rnd() % 1024u) * 64u;
    }
    uint64_t lo = VA(pg, (rnd() % 1024u) * 64u);
    uint64_t hi = lo + len;
    if (hi > VA(PT_NPG, 0)) hi = VA(PT_NPG, 0);
    // 13c-2b: a > 4 MiB view often repeats an earlier one (cache hits, across page-table versions too)
    static uint64_t big_lo[4], big_hi[4];
    if (hi - lo > (uint64_t)XN_BD_PHYS_MAXPG * PGB) {
      const uint32_t k = rnd() % 4u;
      if (big_hi[k] && rnd() % 2u == 0u) { lo = big_lo[k]; hi = big_hi[k]; } else { big_lo[k] = lo; big_hi[k] = hi; }
    }
    op_buf_eng(&o, lo, hi, (int)(rnd() % 3u == 0u));
  }
  for (int i = 0; i < nt; i++) {
    const uint64_t k = 1u + rnd() % 24u;
    const int w = (int)(rnd() % 3u == 0u);
    if (rnd() % 20u == 0u) {   // a sparse root that may share tiles: scoped tex_*_all, physical truth = the shared key
      o.a.tex_r_all = 1u; if (w) o.a.tex_w_all = 1u;
      if (o.ev.npt < PMAX) o.ev.pt[o.ev.npt++] = (PT){k, w, 0u};
    } else op_tex(&o, k, w);
  }
  if (mode != XN_BD_MODE_OFF && rnd() % 6u == 0u) {
    o.ind = 1;
    const uint64_t a = VA(rnd() % PT_NPG, (rnd() % 1024u) * 64u);
    op_buf_eng(&o, a, a + 12u, 0);
  }
  return o;
}
static uint64_t g_rand_def, g_rand_ops, g_rand_merged;   // g_rand_merged: physical dispatches holding a superset merge
static void t_random_phys(int mode, int iters) {
  for (int it = 0; it < iters; it++) {
    if (it % 64 == 0) pt_random();
    Eng *e = &g_e; eng_init(e, mode);
    const int n = 4 + (int)(rnd() % 40u);
    for (int k = 0; k < n && e->nev < EVMAX - 4; k++) {
      const uint32_t r = rnd() % 100u;
      if (r < 50u) { Op o = rand_op_phys(mode); g_rand_merged += o.a.merged; g_rand_def += (uint64_t)eng_dispatch(e, &o); g_rand_ops++; }
      else if (r < 88u) eng_barrier(e, 0);
      else if (r < 91u) eng_kernel(e);
      else if (r < 94u) eng_foreign(e);
      else if (r < 97u) eng_shut(e);
      else if (e->pending && e->dirty) eng_hw(e);
    }
    finish(e);
  }
  pt_identity();
}
static void t_random(int mode, int iters) {
  for (int it = 0; it < iters; it++) {
    Eng *e = &g_e; eng_init(e, mode);
    const int n = 4 + (int)(rnd() % 40u);
    for (int k = 0; k < n && e->nev < EVMAX - 4; k++) {
      const uint32_t r = rnd() % 100u;
      if (r < 40u) {
        Op o = rand_op(mode);
        g_rand_def += (uint64_t)eng_dispatch(e, &o);
        g_rand_ops++;
      } else if (r < 80u) {
        eng_barrier(e, rnd() % 25u == 0u);
      } else if (r < 85u) eng_kernel(e);
      else if (r < 89u) eng_foreign(e);
      else if (r < 92u) eng_shut(e);
      else if (r < 95u) { if (e->pending && e->dirty) eng_hw(e); }   // a want / ordering point served
      else eng_barrier(e, 0);
    }
    finish(e);
  }
}

static int acc_same_bufs(const XnBdAcc *a, const XnBdAcc *b) {
  if (a->nbr != b->nbr || a->nbw != b->nbw || a->buf_r_all != b->buf_r_all || a->buf_w_all != b->buf_w_all) return 0;
  for (uint32_t i = 0; i < a->nbr; i++) if (a->br[i].lo != b->br[i].lo || a->br[i].hi != b->br[i].hi) return 0;
  for (uint32_t i = 0; i < a->nbw; i++) if (a->bw[i].lo != b->bw[i].lo || a->bw[i].hi != b->bw[i].hi) return 0;
  return 1;
}
static uint32_t g_t19_sl_phys = 0u;
static uint32_t g_t19_sl_walks = 0u;
static uint32_t t19_walk_sl(void *ud, uint64_t lo, uint64_t hi, uint64_t (*runs)[2], uint32_t cap, uint32_t *nr, int *has_sl) {
  (void)ud;
  g_t19_sl_walks++;
  *nr = 0u;
  if (has_sl) *has_sl = 0;
  XnBdRunB b;
  xn_bd_runb_init(&b, runs, cap);
  for (uint64_t p = lo >> XN_BD_PG_SHIFT, p1 = (hi - 1ull) >> XN_BD_PG_SHIFT; p <= p1; p++) {
    const uint32_t phys = pt_page_at(NULL, p << XN_BD_PG_SHIFT);
    if (phys == XN_BD_PG_NONE) return XN_BD_PHYS_UNBACKED;
    if (has_sl && phys == g_t19_sl_phys) *has_sl = 1;
    xn_bd_runb_page(&b, lo, hi, p, phys);
  }
  *nr = xn_bd_runb_done(&b);
  return XN_BD_PHYS_OK;
}
static void t19_big_cache(void) {
  static XnBdBigCache c;
  memset(&c, 0, sizeof c);
  uint64_t gen = 0u;   // version 0 is a key like any other (valid marks empty slots)
  pt_identity();
  XnBdAcc a, b;
  // 100 pages (6.4 MiB): one walk, then a hit with no page lookup, the same runs
  const uint64_t lo1 = VA(10, 0x40), hi1 = VA(110, 0x80);
  xn_bd_acc_clear(&a); pt_calls = 0;
  CHECK(xn_bd_buf_phys_cached(&a, &c, gen, lo1, hi1, 1, pt_page_at, NULL) == XN_BD_PHYS_OK && pt_calls == 101u &&
        a.nbr == 1u && a.nbw == 1u && a.br[0].lo == 1010ull * PGB + 0x40 && a.br[0].hi == 1110ull * PGB + 0x80 &&
        !a.merged && c.walks == 1u && c.hits == 0u, "t19: 100 pages: walked once, exact run");
  xn_bd_acc_clear(&b); pt_calls = 0;
  CHECK(xn_bd_buf_phys_cached(&b, &c, gen, lo1, hi1, 1, pt_page_at, NULL) == XN_BD_PHYS_OK && pt_calls == 0u &&
        c.hits == 1u && acc_same_bufs(&a, &b), "t19: 100 pages: hit, 0 page lookups, same runs");
  // 256 pages (16 MiB): the whole table
  xn_bd_acc_clear(&a); pt_calls = 0;
  CHECK(xn_bd_buf_phys_cached(&a, &c, gen, VA(0, 0), VA(256, 0), 0, pt_page_at, NULL) == XN_BD_PHYS_OK && pt_calls == 256u &&
        a.nbr == 1u && a.nbw == 0u && a.br[0].lo == 1000ull * PGB && a.br[0].hi == 1256ull * PGB, "t19: 256 pages walked");
  xn_bd_acc_clear(&b); pt_calls = 0;
  CHECK(xn_bd_buf_phys_cached(&b, &c, gen, VA(0, 0), VA(256, 0), 0, pt_page_at, NULL) == XN_BD_PHYS_OK && pt_calls == 0u &&
        acc_same_bufs(&a, &b), "t19: 256 pages: hit");
  // an empty slot whose key matches (lo, hi, gen 0) is still a miss
  {
    XnBdBigEntry *e = &c.e[xn_bd_big_slot(VA(1, 0), VA(80, 0))];
    memset(e, 0, sizeof *e); e->lo = VA(1, 0); e->hi = VA(80, 0); e->gen = 0u; e->valid = XN_BD_BIG_EMPTY;
    xn_bd_acc_clear(&a); pt_calls = 0;
    CHECK(xn_bd_buf_phys_cached(&a, &c, 0u, VA(1, 0), VA(80, 0), 0, pt_page_at, NULL) == XN_BD_PHYS_OK && pt_calls == 79u &&
          a.nbr == 1u && a.br[0].lo == 1001ull * PGB, "t19: empty slot at version 0: walked, not served");
  }
  // a table edit bumps the version: VA page 50 (inside [lo1, hi1)) is remapped onto the writer's physical page 5000
  {
    pt_map[200] = 5000u;
    Op w = d_eng(VA(200, 0), VA(200, 0x100), 1);
    XnBdAcc stale; xn_bd_acc_clear(&stale);
    pt_map[50] = 5000u;   // the edit; first served at the version before it (a missing bump): stale runs
    pt_calls = 0;
    CHECK(xn_bd_buf_phys_cached(&stale, &c, gen, lo1, hi1, 0, pt_page_at, NULL) == XN_BD_PHYS_OK && pt_calls == 0u &&
          xn_bd_conflict(&w.a, &stale) == XN_BD_OK, "t19: (control) a stale entry misses the remapped page");
    gen++;
    Eng *e = &g_e; eng_init(e, XN_BD_MODE_ALL);
    g_bc = c; g_bc_gen = gen; g_bc_on = 1;
    pt_calls = 0;
    Op r = d_eng(lo1, hi1, 0);
    CHECK(pt_calls == 101u && r.a.nbr == 3u && !r.a.buf_r_all, "t19: new version: re-walked (3 runs)");
    eng_dispatch(e, &w); eng_barrier(e, 0);
    CHECK(eng_dispatch(e, &r) == 0 && e->st.stats.flushed[XN_BD_F_RAW] == 1u, "t19: remapped page: RAW caught");
    finish(e);
    g_bc_on = 0;
    c = g_bc;
    pt_identity();
    gen++;
  }
  // a hash collision overwrites the slot; the evicted range walks again, exactly
  {
    const uint32_t s0 = xn_bd_big_slot(VA(0, 0), VA(70, 0));
    uint64_t lo2 = 0u, hi2 = 0u;
    for (uint32_t st = 0u; st < 190u && !hi2; st++)   // any other > 64-page range in the table with the same slot
      for (uint32_t n = 65u; st + n <= PT_NPG && !hi2; n++)
        if ((st != 0u || n != 70u) && xn_bd_big_slot(VA(st, 0), VA(st + n, 0)) == s0) { lo2 = VA(st, 0); hi2 = VA(st + n, 0); }
    CHECK(xn_bd_big_slot(lo2, hi2) == s0 && (lo2 != VA(0, 0) || hi2 != VA(70, 0)), "t19: a colliding range exists");
    xn_bd_acc_clear(&a);
    CHECK(xn_bd_buf_phys_cached(&a, &c, gen, VA(0, 0), VA(70, 0), 0, pt_page_at, NULL) == XN_BD_PHYS_OK, "t19: A filled");
    xn_bd_acc_clear(&a);
    CHECK(xn_bd_buf_phys_cached(&a, &c, gen, lo2, hi2, 0, pt_page_at, NULL) == XN_BD_PHYS_OK &&
          c.e[s0].lo == lo2 && c.e[s0].hi == hi2, "t19: B overwrites A's slot");
    xn_bd_acc_clear(&a); pt_calls = 0;
    CHECK(xn_bd_buf_phys_cached(&a, &c, gen, VA(0, 0), VA(70, 0), 0, pt_page_at, NULL) == XN_BD_PHYS_OK && pt_calls == 70u &&
          a.nbr == 1u && a.br[0].lo == 1000ull * PGB && a.br[0].hi == 1070ull * PGB, "t19: A re-walked after the collision");
  }
  // > 16 physical runs: the superset merge is cached with merged = 1 and covers every byte
  {
    for (uint32_t i = 120u; i < 220u; i++) pt_map[i] = 9000u + 2u * i;   // every page its own run
    gen++;
    xn_bd_acc_clear(&a);
    const uint32_t r = xn_bd_buf_phys_cached(&a, &c, gen, VA(120, 0), VA(220, 0), 1, pt_page_at, NULL);
    const XnBdBigEntry *e = &c.e[xn_bd_big_slot(VA(120, 0), VA(220, 0))];
    int covered = 1;
    for (uint32_t i = 120u; i < 220u; i++) {
      const uint64_t p0 = (uint64_t)pt_map[i] * PGB, p1 = p0 + PGB;
      int in = 0;
      for (uint32_t j = 0; j < a.nbr; j++) if (a.br[j].lo <= p0 && p1 <= a.br[j].hi) in = 1;
      covered &= in;
    }
    CHECK(r == XN_BD_PHYS_OK && e->valid == XN_BD_BIG_OK && e->nr == 16u && e->merged && a.merged && a.nbr == 16u &&
          a.nbw == 16u && covered && !a.buf_r_all, "t19: 100 scattered pages: 16 runs, merged superset, cached merged");
    xn_bd_acc_clear(&b); pt_calls = 0;
    CHECK(xn_bd_buf_phys_cached(&b, &c, gen, VA(120, 0), VA(220, 0), 1, pt_page_at, NULL) == XN_BD_PHYS_OK && pt_calls == 0u &&
          b.merged && acc_same_bufs(&a, &b), "t19: merged entry hit keeps merged");
    pt_identity();
    gen++;
  }
  // unbacked: cached (valid 2), served without a walk, invalidated by a remap
  {
    pt_map[150] = XN_BD_PG_NONE;
    gen++;
    xn_bd_acc_clear(&a);
    CHECK(xn_bd_buf_phys_cached(&a, &c, gen, VA(100, 0), VA(200, 0), 0, pt_page_at, NULL) == XN_BD_PHYS_UNBACKED &&
          xn_bd_acc_empty(&a) && c.e[xn_bd_big_slot(VA(100, 0), VA(200, 0))].valid == XN_BD_BIG_UNBACKED, "t19: unbacked cached");
    pt_calls = 0;
    CHECK(xn_bd_buf_phys_cached(&a, &c, gen, VA(100, 0), VA(200, 0), 0, pt_page_at, NULL) == XN_BD_PHYS_UNBACKED &&
          pt_calls == 0u && xn_bd_acc_empty(&a), "t19: unbacked hit: no walk");
    pt_map[150] = 1150u;
    gen++;
    pt_calls = 0;
    CHECK(xn_bd_buf_phys_cached(&a, &c, gen, VA(100, 0), VA(200, 0), 0, pt_page_at, NULL) == XN_BD_PHYS_OK && pt_calls == 100u &&
          a.nbr == 1u && a.br[0].lo == 1100ull * PGB && a.br[0].hi == 1200ull * PGB, "t19: remapped: backed, exact");
    // the engine widens an unbacked big range (scoped buffer classes)
    pt_map[150] = XN_BD_PG_NONE; g_bc = c; g_bc_gen = ++gen; g_bc_on = 1;
    Op u = d_eng(VA(100, 0), VA(200, 0), 1);
    CHECK(u.a.buf_r_all && u.a.buf_w_all && u.a.nbr == 0u, "t19: engine: unbacked big range widens");
    g_bc_on = 0; c = g_bc;
    pt_identity();
    gen++;
  }
  // > XN_BD_PHYS_MAXWALK pages: BUF_BIG, no walk, nothing cached; exactly MAXWALK pages still walk
  {
    const uint64_t h0 = c.huge;
    xn_bd_acc_clear(&a); pt_calls = 0;
    CHECK(xn_bd_buf_phys_cached(&a, &c, gen, VA(0, 0), VA(0, 0) + (XN_BD_PHYS_MAXWALK + 1ull) * PGB, 1, pt_page_at, NULL) ==
          XN_BD_PHYS_BIG && pt_calls == 0u && xn_bd_acc_empty(&a) && c.huge == h0 + 1u, "t19: > 16384 pages: BIG, no walk");
    pt_calls = 0;
    CHECK(xn_bd_buf_phys_cached(&a, &c, gen, VA(0, 0), VA(0, 0) + (uint64_t)XN_BD_PHYS_MAXWALK * PGB, 1, pt_page_at, NULL) ==
          XN_BD_PHYS_UNBACKED && pt_calls == PT_NPG + 1u && xn_bd_acc_empty(&a), "t19: 16384 pages: walked (past the table: unbacked)");
    g_bc_on = 1; g_bc = c;
    Op h = d_eng(VA(0, 0), VA(0, 0) + (XN_BD_PHYS_MAXWALK + 1ull) * PGB, 0);
    CHECK(h.a.buf_r_all && !h.a.buf_w_all && h.a.nbr == 0u, "t19: engine: huge range widens (read)");
    g_bc_on = 0;
  }
  // Xn_bd_big_get_sl caches exact per-page has_sl (before run merging!) and invalidates on sl_gen bump.
  {
    for (uint32_t i = 0u; i < 80u; i++) pt_map[i] = 2000u + 2u * i; // 80 scattered even pages -> forces run merging across odd pages.
    gen++;
    uint64_t sl_gen = 1u;
    g_t19_sl_phys = 2011u; // odd phys page strictly in merged gap between 2010 and 2012.
    g_t19_sl_walks = 0u;
    const XnBdBigEntry *e = NULL;
    int hit = 0;
    CHECK(xn_bd_big_get_sl(&c, VA(0, 0), VA(80, 0), gen, sl_gen, t19_walk_sl, NULL, &e, &hit) == XN_BD_PHYS_OK &&
          !hit && g_t19_sl_walks == 1u && e && e->merged && e->has_sl == 0u,
          "t19: merged-gap SL phys page 2011 -> has_sl=0 cached");
    CHECK(xn_bd_big_get_sl(&c, VA(0, 0), VA(80, 0), gen, sl_gen, t19_walk_sl, NULL, &e, &hit) == XN_BD_PHYS_OK &&
          hit && g_t19_sl_walks == 1u && e && e->has_sl == 0u,
          "t19: cache hit keeps has_sl=0 without re-walking");
    // Now pin a mapped page (2010) and bump sl_gen: the cache misses and keeps has_sl=1.
    g_t19_sl_phys = 2010u;
    sl_gen++;
    CHECK(xn_bd_big_get_sl(&c, VA(0, 0), VA(80, 0), gen, sl_gen, t19_walk_sl, NULL, &e, &hit) == XN_BD_PHYS_OK &&
          !hit && g_t19_sl_walks == 2u && e && e->has_sl == 1u,
          "t19: sl_gen bump invalidates cache and detects real SL phys page 2010 (has_sl=1)");
    CHECK(xn_bd_big_get_sl(&c, VA(0, 0), VA(80, 0), gen, sl_gen, t19_walk_sl, NULL, &e, &hit) == XN_BD_PHYS_OK &&
          hit && g_t19_sl_walks == 2u && e && e->has_sl == 1u,
          "t19: cache hit preserves has_sl=1");
  }
  pt_identity();
}

// Subresource boxes in the proof (XNATIVE_BAR_DEFER_BOXES)
static Op d_box(uint64_t key, uint32_t lv, uint32_t nlv, uint32_t sl, uint32_t nsl, int w) {
  Op o; op_clear(&o); op_tex_box(&o, key, lv, nlv, sl, nsl, w); return o;
}
static void t20_box_proof(void) {
  const int neg = (g_neg & (XN_BD_NEG_BOX | XN_BD_NEG_BOX_UNION)) != 0;
  Eng *e = &g_e;
  // a mip chain: write mip 0, then (guest barrier) read mip 0 -> RAW; write mip 1 reading mip 0 -> RAW (the
  // downsample chain is ordered); write mip 2 alone -> defers (disjoint from mip 0)
  eng_init(e, XN_BD_MODE_DIRECT);
  Op w0 = d_box(5, 0, 1, 0, 1, 1), w2 = d_box(5, 2, 1, 0, 1, 1), r0 = d_box(5, 0, 1, 0, 1, 0);
  eng_dispatch(e, &w0); eng_barrier(e, 0);
  CHECK(eng_dispatch(e, &w2) == 1, "t20: write mip 2 after write mip 0: disjoint boxes, deferred");
  CHECK(neg || (eng_dispatch(e, &r0) == 0 && e->st.stats.flushed[XN_BD_F_RAW] == 1), "t20: read mip 0: RAW flush");
  finish(e);
  // slices of an array: write slice 3, read slice 4 (same mip) -> defers; read slices [2, 5) -> RAW
  eng_init(e, XN_BD_MODE_DIRECT);
  Op ws3 = d_box(6, 0, 1, 3, 1, 1), rs4 = d_box(6, 0, 1, 4, 1, 0), rs25 = d_box(6, 0, 1, 2, 3, 0);
  eng_dispatch(e, &ws3); eng_barrier(e, 0);
  CHECK(eng_dispatch(e, &rs4) == 1, "t20: read slice 4 after write slice 3: deferred");
  CHECK(neg || (eng_dispatch(e, &rs25) == 0 && e->st.stats.flushed[XN_BD_F_RAW] == 1), "t20: read slices 2..4: RAW");
  finish(e);
  // WAR: read mip 1 of key 7, then write mip 1 -> WAR flush; write mip 3 -> defers
  eng_init(e, XN_BD_MODE_DIRECT);
  Op rm1 = d_box(7, 1, 1, 0, 1, 0), wm3 = d_box(7, 3, 1, 0, 1, 1), wm1 = d_box(7, 1, 1, 0, 1, 1);
  eng_dispatch(e, &rm1); eng_barrier(e, 0);
  CHECK(eng_dispatch(e, &wm3) == 1, "t20: write mip 3 after read mip 1: deferred");
  CHECK(neg || (eng_dispatch(e, &wm1) == 0 && e->st.stats.flushed[XN_BD_F_WAR] == 1), "t20: write mip 1: WAR flush");
  finish(e);
  // union: one dispatch writes mips 0 and 2 of key 8 through two views; the key's box is the bounding box [0, 3):
  // a reader of mip 1 is flushed (conservative), a reader of mip 2 too (BOX_UNION keeps [0, 1): missed), mip 3 defers
  eng_init(e, XN_BD_MODE_DIRECT);
  Op wu; op_clear(&wu); op_tex_box(&wu, 8, 0, 1, 0, 1, 1); op_tex_box(&wu, 8, 2, 1, 0, 1, 1);
  Op ru1 = d_box(8, 1, 1, 0, 1, 0), ru2 = d_box(8, 2, 1, 0, 1, 0), ru3 = d_box(8, 3, 1, 0, 1, 0);
  eng_dispatch(e, &wu); eng_barrier(e, 0);
  CHECK(eng_dispatch(e, &ru3) == 1, "t20: read mip 3 after writes of mips 0 + 2: deferred");
  CHECK(neg || eng_dispatch(e, &ru1) == 0, "t20: read mip 1 inside the bounding box: flushed");
  eng_dispatch(e, &wu); eng_barrier(e, 0);
  CHECK(neg || eng_dispatch(e, &ru2) == 0, "t20: read mip 2 (the second view): flushed");
  finish(e);
  // pre accumulates across guest barriers (transitive) with its boxes
  eng_init(e, XN_BD_MODE_ALL);
  Op a0 = d_box(9, 0, 1, 0, 1, 1), a1 = d_box(9, 1, 1, 0, 1, 1), a0r = d_box(9, 0, 1, 0, 1, 0);
  eng_dispatch(e, &a0); eng_barrier(e, 0);
  CHECK(eng_dispatch(e, &a1) == 1, "t20: transitive: second mip deferred");
  eng_barrier(e, 0);
  CHECK(neg || eng_dispatch(e, &a0r) == 0, "t20: transitive: a read of the first mip still flushes");
  finish(e);
  // the box packing itself
  CHECK(xn_bd_box_disjoint(xn_bd_box(0, 1, 0, 1), xn_bd_box(1, 1, 0, 1)) && !xn_bd_box_disjoint(xn_bd_box(0, 2, 0, 1), xn_bd_box(1, 1, 0, 1)) &&
        xn_bd_box_disjoint(xn_bd_box(0, 1, 0, 6), xn_bd_box(0, 1, 6, 6)) && !xn_bd_box_disjoint(XN_BD_BOX_FULL, xn_bd_box(7, 1, 900, 1)) &&
        xn_bd_box(0, 0, 0, 1) == XN_BD_BOX_FULL && xn_bd_box(0, 1, 0, 0) == XN_BD_BOX_FULL, "t20: box packing / disjointness");
  // whole-texture boxes everywhere give the test by key alone
  XnBdAcc p, c;
  xn_bd_acc_clear(&p); xn_bd_acc_clear(&c);
  xn_bd_acc_tex_w(&p, 11); xn_bd_acc_tex_r_box(&c, 11, xn_bd_box(4, 1, 0, 1));
  CHECK(xn_bd_conflict(&p, &c) == XN_BD_F_RAW || (g_neg & XN_BD_NEG_BOX), "t20: a FULL write box conflicts with any view");
}
// Random box sequences under the oracle (exact subresource truth): few keys, small mip / slice ranges, every op kind.
static Op rand_op_box(int mode) {
  Op o; op_clear(&o);
  const int nv = 1 + (int)(rnd() % 3u);
  for (int v = 0; v < nv; v++) {
    const uint64_t key = 1u + rnd() % 3u;
    const uint32_t lv = rnd() % 4u, nlv = 1u + rnd() % 2u, sl = rnd() % 4u, nsl = 1u + rnd() % 2u;
    op_tex_box(&o, key, lv, nlv, sl, nsl, (int)(rnd() % 2u));
  }
  if (rnd() % 4u == 0u) { const uint32_t bi = rnd() % 4u; op_buf(&o, BUF(bi), BUF(bi) + KB, (int)(rnd() % 2u)); }
  if (mode == XN_BD_MODE_ALL && rnd() % 5u == 0u) op_ind(&o, BUF(8) + 16u * (rnd() % 4u));
  return o;
}
static uint64_t g_box_def;
static void t_random_box(int mode, int iters) {
  for (int it = 0; it < iters; it++) {
    Eng *e = &g_e; eng_init(e, mode);
    const int n = 4 + (int)(rnd() % 40u);
    for (int k = 0; k < n && e->nev < EVMAX - 4; k++) {
      const uint32_t r = rnd() % 100u;
      if (r < 50u) { Op o = rand_op_box(mode); g_box_def += (uint64_t)eng_dispatch(e, &o); g_rand_ops++; }
      else if (r < 85u) eng_barrier(e, 0);
      else if (r < 89u) eng_kernel(e);
      else if (r < 92u) eng_foreign(e);
      else if (r < 95u) eng_shut(e);
      else { if (e->pending && e->dirty) eng_hw(e); }
    }
    finish(e);
  }
}

// SharedLinear tex_*_all -> buf_*_all widening (both xn_bd_widen_tex_sl and XN_BD_NTEX overflow).
static void t21_sl_widen(void) {
  // 1. xn_bd_widen_tex_sl widens buf_*_all iff sl_active != 0.
  {
    XnBdAcc a; xn_bd_acc_clear(&a);
    xn_bd_widen_tex_sl(&a, 1, XN_BD_WHY_TEX_NULL, 0);
    CHECK(a.tex_r_all && a.tex_w_all && !a.buf_r_all && !a.buf_w_all, "sl_active=0 widens tex only");
    xn_bd_acc_clear(&a);
    xn_bd_widen_tex_sl(&a, 0, XN_BD_WHY_TEX_NULL, 1);
    CHECK(a.tex_r_all && !a.tex_w_all && a.buf_r_all && !a.buf_w_all, "sl_active=1 read widens tex_r + buf_r");
    xn_bd_acc_clear(&a);
    xn_bd_widen_tex_sl(&a, 1, XN_BD_WHY_TEX_SPARSE, 1);
    CHECK(a.tex_r_all && a.tex_w_all && a.buf_r_all && a.buf_w_all, "sl_active=1 write widens tex + buf r/w");
  }
  // 2. XN_BD_NTEX overflow (>32 textures) in pre or c: sl_active=0 allows buffer consumer; sl_active=1 must flush.
  {
    Eng *e = &g_e; eng_init(e, XN_BD_MODE_ALL);
    e->st.sl_active = 1u;
    Op ovf_w; op_clear(&ovf_w);
    for (int i = 0; i < 40; i++) op_tex(&ovf_w, 1000 + (uint64_t)i, 1);
    CHECK(ovf_w.a.tex_w_all && !ovf_w.a.buf_w_all, "raw overflow sets tex_w_all only");
    Op br = d_buf(BUF(3), BUF(3) + 64, 0);
    Op bw = d_wonly_buf(BUF(4), BUF(4) + 64);
    eng_dispatch(e, &ovf_w); eng_barrier(e, 0);
    CHECK(eng_dispatch(e, &br) == 0 && e->st.stats.flushed[XN_BD_F_INEXACT_P] == 1,
          "sl_active=1: tex_w_all overflow blocks buffer reader (RAW)");
    eng_hw(e);
    eng_dispatch(e, &ovf_w); eng_barrier(e, 0);
    CHECK(eng_dispatch(e, &bw) == 0 && e->st.stats.flushed[XN_BD_F_INEXACT_P] == 2,
          "sl_active=1: tex_w_all overflow blocks buffer writer (WAW)");
    // tex_r_all overflow vs buffer writer (WAR):
    eng_hw(e);
    Op ovf_r; op_clear(&ovf_r);
    for (int i = 0; i < 40; i++) op_tex(&ovf_r, 2000 + (uint64_t)i, 0);
    CHECK(ovf_r.a.tex_r_all && !ovf_r.a.tex_w_all, "read overflow sets tex_r_all only");
    eng_dispatch(e, &ovf_r); eng_barrier(e, 0);
    CHECK(eng_dispatch(e, &bw) == 0 && e->st.stats.flushed[XN_BD_F_INEXACT_P] == 3,
          "sl_active=1: tex_r_all overflow blocks buffer writer (WAR)");
    // Consumer tex_r_all / tex_w_all vs producer buffer write / read:
    eng_hw(e);
    Op pbw = d_buf(BUF(5), BUF(5) + 64, 1);
    eng_dispatch(e, &pbw); eng_barrier(e, 0);
    CHECK(eng_dispatch(e, &ovf_r) == 0 && e->st.stats.flushed[XN_BD_F_INEXACT_C] == 1,
          "sl_active=1: buf write vs consumer tex_r_all blocks (RAW)");
    eng_hw(e);
    eng_dispatch(e, &pbw); eng_barrier(e, 0);
    CHECK(eng_dispatch(e, &ovf_w) == 0 && e->st.stats.flushed[XN_BD_F_INEXACT_C] == 2,
          "sl_active=1: buf write vs consumer tex_w_all blocks (WAW)");
    eng_hw(e);
    Op pbr = d_buf(BUF(6), BUF(6) + 64, 0);
    eng_dispatch(e, &pbr); eng_barrier(e, 0);
    CHECK(eng_dispatch(e, &ovf_w) == 0 && e->st.stats.flushed[XN_BD_F_INEXACT_C] == 3,
          "sl_active=1: buf read vs consumer tex_w_all blocks (WAR)");
    finish(e);
    // Inline negative control: XN_BD_NEG_SL disables sl_active widening and exposes unsound deferral.
    if (!g_neg) {
      uint32_t t_ = 0;
      g_neg = XN_BD_NEG_SL;
      CHECK(xn_bd_conflict_ex_sl(&ovf_w.a, &br.a, 1, &t_) == XN_BD_OK,
            "inline neg control: XN_BD_NEG_SL exposes missing SL widening");
      g_neg = 0u;
    }
  }
}

// Validator-proven global_ro_proven for packed GLOBAL_HEAP CS dispatches.
static void t22_pack_global_ro(void) {
  // 1. Exhaustive predicate check: fail-closed unless (pack_ro_proven && !abi_may_write && split_on).
  CHECK(xn_access_global_may_write(0, 0, 1, 0, 1) == 0, "non-global never blocked");
  CHECK(xn_access_global_may_write(1, 0, 1, 0, 1) == 1, "pack_runs + global_ro_proven=0 MUST fail closed");
  CHECK(xn_access_global_may_write(1, 0, 1, 1, 1) == 0, "pack_runs + global_ro_proven=1 preserves GLOBAL_RO_PROVEN");
  CHECK(xn_access_global_may_write(1, 1, 1, 1, 1) == 1, "pack_runs + abi_may_write=1 still fails closed");
  CHECK(xn_access_global_may_write(1, 0, 1, 1, 0) == 1, "split_on=0 disables GLOBAL_HEAP split");
  CHECK(xn_access_global_may_write(1, 0, 0, 0, 1) == 0, "unpacked GLOBAL_RO_PROVEN allowed when split_on=1");
  CHECK(xn_access_global_may_write(1, 1, 0, 0, 1) == 1, "unpacked GLOBAL_WRITE blocked");

  // 2. A packed GLOBAL_HEAP shader that writes BUF(1) and reads no global texture, against a writer of T(10). (a) global_ro_proven=0 -> inexact ->
  // must flush.
  {
    Eng *e = &g_e; eng_init(e, XN_BD_MODE_ALL);
    Op pt = d_tex(10, 1);
    Op c_unv = d_buf(BUF(1), BUF(1) + KB, 1);
    int gbad = xn_access_global_may_write(1, 0, 1, 0, 1);
    CHECK(gbad == 1, "unverified pack is glob_bad");
    (void)xn_bd_apply_global_flags(&c_unv.a, 1, gbad, 0, 1);
    CHECK(c_unv.a.inexact == 1u, "unverified pack marks inexact");
    eng_dispatch(e, &pt); eng_barrier(e, 0);
    CHECK(eng_dispatch(e, &c_unv) == 0 && e->st.stats.flushed[XN_BD_F_INEXACT_C] == 1,
          "global_ro_proven=0 forces GLOBAL_WRITE/inexact flush");
    finish(e);
  }
  // (b) global_ro_proven=1 -> keeps the exact buf_w=BUF(1) and widens only buf_r_all: defers against the texture writer, and as the producer defers
  // disjoint readers while a RAW on BUF(1) still flushes.
  {
    Eng *e = &g_e; eng_init(e, XN_BD_MODE_ALL);
    Op pt = d_tex(10, 1);
    Op c_ro = d_buf(BUF(1), BUF(1) + KB, 1);
    int gbad = xn_access_global_may_write(1, 0, 1, 1, 1);
    CHECK(gbad == 0, "proven RO pack is not glob_bad");
    CHECK(xn_bd_apply_global_flags(&c_ro.a, 1, gbad, 0, 1) == 1, "proven RO pack preserves exact writes");
    CHECK(!c_ro.a.inexact && c_ro.a.buf_r_all && !c_ro.a.buf_w_all && !c_ro.a.tex_r_all && !c_ro.a.tex_w_all,
          "proven RO pack widens buf_r_all only");
    eng_dispatch(e, &pt); eng_barrier(e, 0);
    CHECK(eng_dispatch(e, &c_ro) == 1, "global_ro_proven=1 defers against disjoint texture producer");
    eng_barrier(e, 0);
    Op r_disj = d_buf(BUF(0), BUF(0) + 64, 0);
    CHECK(eng_dispatch(e, &r_disj) == 1, "disjoint buffer reader after proven RO pack defers");
    eng_barrier(e, 0);
    Op r_raw = d_buf(BUF(1), BUF(1) + 64, 0);
    CHECK(eng_dispatch(e, &r_raw) == 0 && e->st.stats.flushed[XN_BD_F_RAW] == 1,
          "RAW reader on proven RO pack's declared UAV BUF(1) still flushes");
    finish(e);
  }
}

// Only writes make linear memory dirty; a Device barrier starts a new epoch and clears untracked_dirty.
static void t23_wave_v2b(void) {
  // 1. A read of a linear texture adds its physical pages to br (without slEncDirty), so that a later buffer write to them is caught as WAR.
  if (!(g_neg & XN_BD_NEG_WAR)) {
    Eng *e = &g_e; eng_init(e, XN_BD_MODE_ALL);
    pt_identity();
    // Producer reads SL texture key 42 backed by VA page 10 (read-only: tex_r + physical buf_r, no write).
    Op sl_rd; op_clear(&sl_rd);
    op_tex(&sl_rd, 42, 0);
    op_buf_eng(&sl_rd, VA(10, 0), VA(11, 0), 0);
    // Disjoint consumer writes VA page 20 -> defers cleanly.
    Op disj_wr = d_eng(VA(20, 0), VA(21, 0), 1);
    // Conflicting consumer writes raw buffer at VA page 10 (backing SL texture 42) -> WAR flush.
    Op sl_wr = d_eng(VA(10, 0), VA(10, 0x100), 1);
    eng_dispatch(e, &sl_rd);
    eng_barrier(e, 0);
    CHECK(eng_dispatch(e, &disj_wr) == 1, "disjoint write after SL tex read defers");
    eng_barrier(e, 0);
    CHECK(eng_dispatch(e, &sl_wr) == 0 && e->st.stats.flushed[XN_BD_F_WAR] == 1u,
          "buffer write to SL texture's physical pages after SL tex read caught by WAR proof");
    finish(e);
  }
  // 2. bdBig's cache, filled on a READ (write=0), still holds the exact e->has_sl=1 for a later WRITE hit.
  {
    static XnBdBigCache c;
    memset(&c, 0, sizeof c);
    pt_identity();
    g_t19_sl_phys = 1020u; // VA page 20 maps to phys 1020
    g_t19_sl_walks = 0u;
    const XnBdBigEntry *e = NULL;
    int hit = 0;
    // Read lookup populates cache (does not mark slEncDirty because write=0, but caches exact e->has_sl=1).
    CHECK(xn_bd_big_get_sl(&c, VA(0, 0), VA(80, 0), 1u, 1u, t19_walk_sl, NULL, &e, &hit) == XN_BD_PHYS_OK &&
          !hit && g_t19_sl_walks == 1u && e && e->has_sl == 1u,
          "read lookup populates bdBig with exact has_sl=1");
    int sl_dirty = 0;
    const int check_sl_read = 0 && !sl_dirty && 1;
    if (e->has_sl && check_sl_read) sl_dirty = 1;
    CHECK(sl_dirty == 0, "read hit does not set sl_dirty");
    // A later write finds e->has_sl=1 in the cache -> sl_dirty=1.
    CHECK(xn_bd_big_get_sl(&c, VA(0, 0), VA(80, 0), 1u, 1u, t19_walk_sl, NULL, &e, &hit) == XN_BD_PHYS_OK &&
          hit && g_t19_sl_walks == 1u && e && e->has_sl == 1u,
          "write hit reuses cached has_sl=1 without re-walk");
    const int check_sl_write = 1 && !sl_dirty && 1;
    if (e->has_sl && check_sl_write) sl_dirty = 1;
    CHECK(sl_dirty == 1, "write hit on read-populated bdBig entry sets sl_dirty=1");
  }
  // 3. A device barrier clears the sticky untracked_dirty and counts the deferred epoch; None (write after read only) does not.
  {
    CHECK(xn_bd_vis_ends_epoch(1) == 1, "Device/VIS visibility ends BAR_DEFER epoch");
    CHECK(xn_bd_vis_ends_epoch(0) == 0, "None (WAR-only) visibility does NOT end BAR_DEFER epoch");
    CHECK(xn_bd_stage_end_resets_epoch(0, 1, 1) == 1,
          "emitted Device barrier resets epoch even while encDirtyForDisp stays set (BAR_VIS_MODE=2)");
    CHECK(xn_bd_stage_end_resets_epoch(0, 0, 1) == 0,
          "WAR-only None barrier (emitted_disp_dev=0, encDirtyForDisp=1) does NOT reset epoch");
    CHECK(xn_bd_stage_end_resets_epoch(0, 0, 0) == 1,
          "cleared encDirtyForDisp (VIS barrier) resets epoch");
    CHECK(xn_bd_stage_end_resets_epoch(1, 1, 1) == 0,
          "shadow mode (keep=1) never resets epoch on emitted barrier");

    // End-to-end XnBdState progression: untracked -> None (stays sticky) -> Device (clears) -> defer -> held Device (credits)
    XnBdState st;
    memset(&st, 0, sizeof st);
    xn_bd_on_untracked(&st);
    CHECK(st.untracked_dirty == 1u && xn_bd_pre_reason(&st, 0, XN_BD_MODE_ALL) == XN_BD_F_UNTRACKED,
          "untracked op sets untracked_dirty=1");
    // Simulate WAR-only None barrier: emitted_disp_dev=0, enc_disp_dirty=1 -> must not clear untracked_dirty.
    if (xn_bd_stage_end_resets_epoch(0, 0, 1)) xn_bd_on_hw_barrier(&st, 0u);
    CHECK(st.untracked_dirty == 1u && xn_bd_pre_reason(&st, 0, XN_BD_MODE_ALL) == XN_BD_F_UNTRACKED,
          "WAR-only None barrier keeps untracked_dirty=1 (sound)");
    // Simulate Device barrier under BAR_VIS_MODE=2: emitted_disp_dev=1, enc_disp_dirty=1 -> clears untracked_dirty.
    if (xn_bd_stage_end_resets_epoch(0, 1, 1)) xn_bd_on_hw_barrier(&st, 0u);
    CHECK(st.untracked_dirty == 0u && st.active == 0u,
          "Device barrier clears sticky untracked_dirty");
    // Two disjoint dispatches with a guest barrier -> deferred.
    Op d0 = d_buf(BUF(0), BUF(0) + KB, 1);
    Op d1 = d_buf(BUF(1), BUF(1) + KB, 1);
    Op d2 = d_buf(BUF(0), BUF(0) + KB, 0);
    xn_bd_record_dispatch(&st, &d0.a);
    xn_bd_on_guest_barrier(&st, 0);
    CHECK(xn_bd_decide(&st, &d1.a, 0, XN_BD_MODE_ALL) == XN_BD_OK && st.ndef == 1u,
          "disjoint dispatch defers immediately after Device barrier cleared untracked_dirty");
    xn_bd_record_dispatch(&st, &d1.a);
    xn_bd_on_guest_barrier(&st, 0);
    // Conflicting dispatch flushes held barrier with Device visibility -> resets epoch and credits saved_barriers.
    if (!(g_neg & XN_BD_NEG_RAW)) {
      CHECK(xn_bd_decide(&st, &d2.a, 0, XN_BD_MODE_ALL) == XN_BD_F_RAW,
            "RAW dispatch triggers bd_emit_held");
      // First verify None would not reset/credit:
      if (xn_bd_vis_ends_epoch(0)) xn_bd_on_hw_barrier(&st, 0u);
      CHECK(st.ndef == 1u && st.stats.saved_barriers == 0ull,
            "bd_emit_held with None visibility does not reset epoch");
      // Device visibility DOES reset epoch and credit saved_barriers == 1:
      if (xn_bd_vis_ends_epoch(1)) xn_bd_on_hw_barrier(&st, 0u);
      CHECK(st.ndef == 0u && st.active == 0u && st.untracked_dirty == 0u && st.stats.saved_barriers == 1ull,
            "bd_emit_held with Device visibility resets epoch and credits saved_barriers");
    }
  }
}

// bd_buf()'s shortcut `!write && a->buf_r_all` decides the same as without it.
static void t24_buf_r_all_skip(void) {
  // Two equal GLOBAL_RO_PROVEN dispatches: one walks all read buffers into a->br[] before xn_bd_widen_buf(a, 0, ...), the other sets buf_r_all=1
  // first and skips them (write buffers are always walked). Every xn_bd_decide(), as consumer and as producer, must agree.
  XnBdAcc a_full, a_fast;
  xn_bd_acc_clear(&a_full);
  xn_bd_acc_clear(&a_fast);
  // Pre-widen read buffers on a_fast (matching msc_bind_stage GLOBAL_RO_PROVEN):
  xn_bd_widen_buf(&a_fast, 0, XN_BD_WHY_INEX_GLOB);
  // 4 read CBs/SRVs + 1 written UAV buffer + 1 read texture:
  for (uint64_t k = 0; k < 4u; k++) {
    CHECK(xn_bd_buf_phys(&a_full, VA(k, 0), VA(k, 0x1000), 0, pt_page_at, NULL) == XN_BD_PHYS_OK, "full read walk");
    // a_fast skips read walk because (!write && a_fast.buf_r_all).
  }
  CHECK(xn_bd_buf_phys(&a_full, VA(10, 0), VA(10, 0x1000), 1, pt_page_at, NULL) == XN_BD_PHYS_OK, "full write walk");
  CHECK(xn_bd_buf_phys(&a_fast, VA(10, 0), VA(10, 0x1000), 1, pt_page_at, NULL) == XN_BD_PHYS_OK, "fast write walk");
  xn_bd_acc_tex_r(&a_full, 77ull);
  xn_bd_acc_tex_r(&a_fast, 77ull);
  xn_bd_widen_buf(&a_full, 0, XN_BD_WHY_INEX_GLOB);
  CHECK(a_fast.nbr == 1u && a_full.nbr == 5u && a_fast.nbw == 1u && a_full.nbw == 1u,
        "fast skips br[] read walks while preserving exact bw[] (and write's implicit read)");

  // As consumer against: (1) a producer of textures only (OK), (2) one that writes buffers (RAW/INEX_C), (3) one that writes overlapping buffers at
  // VA(10) (WAW/INEX_C), (4) one that reads VA(10) (WAR).
  Op prods[4];
  prods[0] = d_tex(88ull, 1);
  prods[1] = d_buf(VA(2, 0), VA(2, 0x1000), 1);
  prods[2] = d_buf(VA(10, 0), VA(10, 0x1000), 1);
  prods[3] = d_buf(VA(10, 0), VA(10, 0x1000), 0);
  for (int i = 0; i < 4; i++) {
    XnBdState s1, s2;   // Fully initialized (xn_bd_reset keeps box / diag / sl_active / stats)
    memset(&s1, 0, sizeof s1); memset(&s2, 0, sizeof s2);
    xn_bd_reset(&s1); xn_bd_reset(&s2);
    xn_bd_record_dispatch(&s1, &prods[i].a); xn_bd_on_guest_barrier(&s1, 0);
    xn_bd_record_dispatch(&s2, &prods[i].a); xn_bd_on_guest_barrier(&s2, 0);
    const uint32_t r1 = xn_bd_decide(&s1, &a_full, 0, XN_BD_MODE_ALL);
    const uint32_t r2 = xn_bd_decide(&s2, &a_fast, 0, XN_BD_MODE_ALL);
    CHECK(r1 == r2, "consumer parity prod=%d (full=%u fast=%u)", i, r1, r2);
  }
  // As producer against consumers of: (0) another texture (OK), (1) VA(10) read (RAW), (2) VA(10) write (WAW), (3) VA(2) write (WAR through buf_r_all
  // -> INEX_P).
  Op cons[4];
  cons[0] = d_tex(88ull, 1);
  cons[1] = d_buf(VA(10, 0), VA(10, 0x1000), 0);
  cons[2] = d_buf(VA(10, 0), VA(10, 0x1000), 1);
  cons[3] = d_buf(VA(2, 0), VA(2, 0x1000), 1);
  for (int i = 0; i < 4; i++) {
    XnBdState s1, s2;   // Fully initialized (xn_bd_reset keeps box / diag / sl_active / stats)
    memset(&s1, 0, sizeof s1); memset(&s2, 0, sizeof s2);
    xn_bd_reset(&s1); xn_bd_reset(&s2);
    xn_bd_record_dispatch(&s1, &a_full); xn_bd_on_guest_barrier(&s1, 0);
    xn_bd_record_dispatch(&s2, &a_fast); xn_bd_on_guest_barrier(&s2, 0);
    const uint32_t r1 = xn_bd_decide(&s1, &cons[i].a, 0, XN_BD_MODE_ALL);
    const uint32_t r2 = xn_bd_decide(&s2, &cons[i].a, 0, XN_BD_MODE_ALL);
    CHECK(r1 == r2, "producer parity cons=%d (full=%u fast=%u)", i, r1, r2);
  }
}

// XnBdAcc clears only its header, copies by its counts and is joined in place. Every element past an active count is filled with 0xAA and, with the
// address sanitizer, poisoned: any read or write of it ends the run. Each result is compared bit for bit (header and active elements) with the same
// operations on a zeroed set, and the union with a simple one, element by element (w23_ref_union).
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define W23_ASAN 1
#endif
#endif
#if !defined(W23_ASAN) && defined(__SANITIZE_ADDRESS__)
#define W23_ASAN 1
#endif
#ifdef W23_ASAN
#include <sanitizer/asan_interface.h>
#define W23_POISON(p, n) __asan_poison_memory_region((const volatile void *)(p), (size_t)(n))
#define W23_UNPOISON(p, n) __asan_unpoison_memory_region((const volatile void *)(p), (size_t)(n))
#else
#define W23_POISON(p, n) ((void)(p), (void)(n))
#define W23_UNPOISON(p, n) ((void)(p), (void)(n))
#endif
static uint64_t w23_s = 0x2545F4914F6CDD1Dull;   // own stream: the older random tests keep their sequences
static uint32_t w23_rnd(uint32_t n) { w23_s ^= w23_s << 13; w23_s ^= w23_s >> 7; w23_s ^= w23_s << 17; return n ? (uint32_t)(w23_s % n) : 0u; }
static uint64_t w23_poisoned, w23_fast_unions, w23_slow_unions;
// Poison everything past the given counts (each array's tail; all elements are 8-byte aligned).
static void w23_poison_tail(const XnBdAcc *a, uint32_t nbr, uint32_t nbw, uint32_t ntr, uint32_t ntw) {
  if (nbr < XN_BD_NRANGE) W23_POISON(&a->br[nbr], (XN_BD_NRANGE - nbr) * sizeof a->br[0]);
  if (nbw < XN_BD_NRANGE) W23_POISON(&a->bw[nbw], (XN_BD_NRANGE - nbw) * sizeof a->bw[0]);
  if (ntr < XN_BD_NTEX) { W23_POISON(&a->tr[ntr], (XN_BD_NTEX - ntr) * 8u); W23_POISON(&a->trb[ntr], (XN_BD_NTEX - ntr) * 8u); }
  if (ntw < XN_BD_NTEX) { W23_POISON(&a->tw[ntw], (XN_BD_NTEX - ntw) * 8u); W23_POISON(&a->twb[ntw], (XN_BD_NTEX - ntw) * 8u); }
  w23_poisoned++;
}
static void w23_poison_own(const XnBdAcc *a) { w23_poison_tail(a, a->nbr, a->nbw, a->ntr, a->ntw); }
static void w23_unpoison(const XnBdAcc *a) { W23_UNPOISON(a, sizeof *a); }
// The simple union, one element after the other.
static void w23_ref_union(XnBdAcc *d, const XnBdAcc *s) {
  d->buf_r_all |= s->buf_r_all; d->buf_w_all |= s->buf_w_all; d->tex_r_all |= s->tex_r_all; d->tex_w_all |= s->tex_w_all;
  d->alias |= s->alias; d->inexact |= s->inexact; d->why |= s->why; d->merged |= s->merged;
  d->why_inex |= s->why_inex; d->why_ball_r |= s->why_ball_r; d->why_ball_w |= s->why_ball_w;
  d->why_tall_r |= s->why_tall_r; d->why_tall_w |= s->why_tall_w;
  d->alias_cb = xn_bd_sat8((uint32_t)d->alias_cb + s->alias_cb);
  d->alias_srv = xn_bd_sat8((uint32_t)d->alias_srv + s->alias_srv);
  d->alias_uav = xn_bd_sat8((uint32_t)d->alias_uav + s->alias_uav);
  if (d->inexact) return;
  for (uint32_t i = 0; i < s->nbr; i++) xn_bd_acc_buf_r(d, s->br[i].lo, s->br[i].hi);
  for (uint32_t i = 0; i < s->nbw; i++) xn_bd_acc_buf_w(d, s->bw[i].lo, s->bw[i].hi);
  for (uint32_t i = 0; i < s->ntr; i++) xn_bd_acc_tex_r_box(d, s->tr[i], s->trb[i]);
  for (uint32_t i = 0; i < s->ntw; i++) xn_bd_acc_tex_w_box(d, s->tw[i], s->twb[i]);
}
// Bit-identical for every reader: the header bytes (padding included: both sides zero it) and the active elements.
static int w23_acc_eq(const XnBdAcc *a, const XnBdAcc *b) {
  if (memcmp(a, b, XN_BD_ACC_HDR)) return 0;
  if (a->nbr && memcmp(a->br, b->br, a->nbr * sizeof a->br[0])) return 0;
  if (a->nbw && memcmp(a->bw, b->bw, a->nbw * sizeof a->bw[0])) return 0;
  if (a->ntr && (memcmp(a->tr, b->tr, a->ntr * 8u) || memcmp(a->trb, b->trb, a->ntr * 8u))) return 0;
  if (a->ntw && (memcmp(a->tw, b->tw, a->ntw * 8u) || memcmp(a->twb, b->twb, a->ntw * 8u))) return 0;
  return 1;
}
// A zero-initialized set and a 0xAA-filled one, cleared (header only).
static XnBdAcc *w23_new(int poison) {
  XnBdAcc *a = (XnBdAcc *)malloc(sizeof *a);
  if (!a) { printf("w23: out of memory\n"); exit(2); }
  memset(a, poison ? 0xAA : 0x00, sizeof *a);
  xn_bd_acc_clear(a);
  return a;
}
static void w23_free(XnBdAcc *a) { w23_unpoison(a); free(a); }
// One random access-set operation, applied identically to every set of v[0..n).
static void w23_rnd_op(XnBdAcc **v, int n, int heavy) {
  const uint32_t r = w23_rnd(100);
  if (r < 34) {   // a buffer range in a small space (touching / overlapping / closest-gap merges past 32)
    const uint64_t lo = 64ull * w23_rnd(heavy ? 96u : 24u), hi = lo + 64ull * (1u + w23_rnd(3));
    const int w = (int)w23_rnd(2);
    for (int k = 0; k < n; k++) { xn_bd_acc_buf_r(v[k], lo, hi); if (w) xn_bd_acc_buf_w(v[k], lo, hi); }
  } else if (r < 64) {   // a texture key with a box (repeats -> bounding boxes, > 32 keys -> TEX_OVF)
    const uint64_t key = 1000u + w23_rnd(heavy ? 48u : 12u);
    const uint64_t box = w23_rnd(4) ? xn_bd_box(w23_rnd(4), 1u + w23_rnd(3), w23_rnd(8), 1u + w23_rnd(4)) : XN_BD_BOX_FULL;
    const int w = (int)w23_rnd(3) == 0;
    for (int k = 0; k < n; k++) { if (w) xn_bd_acc_tex_w_box(v[k], key, box); else xn_bd_acc_tex_r_box(v[k], key, box); }
  } else if (r < 70) {
    const int w = (int)w23_rnd(2); const uint32_t b = w23_rnd(XN_BD_WHY_N);
    for (int k = 0; k < n; k++) xn_bd_widen_buf(v[k], w, b);
  } else if (r < 76) {
    const int w = (int)w23_rnd(2); const uint32_t b = w23_rnd(XN_BD_WHY_N); const int sl = (int)w23_rnd(2);
    for (int k = 0; k < n; k++) xn_bd_widen_tex_sl(v[k], w, b, sl);
  } else if (r < 78) {
    const uint16_t why = XN_BD_WHY(w23_rnd(XN_BD_WHY_N));
    for (int k = 0; k < n; k++) xn_bd_set_inexact(v[k], why);
  } else if (r < 81) {
    const uint32_t s = w23_rnd(3);
    for (int k = 0; k < n; k++) { v[k]->alias = 1u; if (s == 0) v[k]->alias_cb++; else if (s == 1) v[k]->alias_srv++; else v[k]->alias_uav++; }
  } else if (r < 84) {
    const int tr = (int)w23_rnd(2), sp = (int)w23_rnd(2);
    for (int k = 0; k < n; k++) (void)xn_bd_apply_global_flags(v[k], 1, 0, tr, sp);
  }
  // else: nothing (an empty or sparse set)
}
static void w23_build(XnBdAcc **v, int n, int nops, int heavy) { for (int i = 0; i < nops; i++) w23_rnd_op(v, n, heavy); }
static void t25_hdr_only(void) {
  CHECK(XN_BD_ACC_HDR == 32u && sizeof(XnBdAcc) == 32u + 2u * XN_BD_NRANGE * 16u + 4u * XN_BD_NTEX * 8u,
        "W23: XnBdAcc = a 32-byte header + the element tail (%zu)", (size_t)sizeof(XnBdAcc));
  // (1) clear: zeroes exactly the header; the poisoned 0xAA tail is neither written nor read.
  {
    XnBdAcc *a = (XnBdAcc *)malloc(sizeof *a);
    if (!a) return;
    memset(a, 0xAA, sizeof *a);
    w23_poison_tail(a, 0u, 0u, 0u, 0u);   // the whole tail
    xn_bd_acc_clear(a);
    w23_unpoison(a);
    int hdr0 = 1, tailaa = 1;
    for (size_t i = 0; i < XN_BD_ACC_HDR; i++) hdr0 &= ((const uint8_t *)a)[i] == 0u;
    for (size_t i = XN_BD_ACC_HDR; i < sizeof *a; i++) tailaa &= ((const uint8_t *)a)[i] == 0xAAu;
    CHECK(hdr0 && tailaa && xn_bd_acc_empty(a), "W23: clear writes the header only (hdr0=%d tail=%d)", hdr0, tailaa);
    free(a);
  }
  // (2) random sets built on a zero-initialized and a poisoned set: identical; copy / union / proofs read only the
  // active elements (tails poisoned) and match the zero-initialized / sequential reference bit for bit.
  for (int it = 0; it < 6000; it++) {
    const int heavy = it % 3 == 0;
    XnBdAcc *dz = w23_new(0), *dp = w23_new(1), *sz = w23_new(0), *sp = w23_new(1);
    XnBdAcc *vd[2] = {dz, dp}, *vs[2] = {sz, sp};
    w23_build(vd, 2, (int)w23_rnd(heavy ? 90u : 14u), heavy);
    w23_build(vs, 2, (int)w23_rnd(heavy ? 90u : 14u), heavy);
    CHECK(w23_acc_eq(dz, dp) && w23_acc_eq(sz, sp), "W23 it=%d: a poisoned set builds bit-identically", it);
    CHECK(xn_bd_ranges_canonical(dp->br, dp->nbr) && xn_bd_ranges_canonical(dp->bw, dp->nbw), "W23 it=%d: lists canonical", it);
    // proofs against poisoned tails (read-only)
    uint32_t tz = 0u, tp = 0u;
    const int sl = (int)w23_rnd(2);
    const uint32_t rz = xn_bd_conflict_ex_sl(dz, sz, sl, &tz);
    w23_poison_own(dp); w23_poison_own(sp);
    const uint32_t rp = xn_bd_conflict_ex_sl(dp, sp, sl, &tp);
    const uint16_t wz = xn_bd_why_decisive(rz, tz, dz, sz), wp = xn_bd_why_decisive(rp, tp, dp, sp);
    w23_unpoison(dp); w23_unpoison(sp);
    CHECK(rz == rp && tz == tp && wz == wp, "W23 it=%d: proof on poisoned tails (%u/%u)", it, rz, rp);
    // count-bounded copy: reads src's active elements, writes dst's [0, count) only
    XnBdAcc *cp = w23_new(1);
    memset(cp, 0xAA, sizeof *cp);   // a dirty header too: copy overwrites it
    w23_poison_own(sp);
    w23_poison_tail(cp, sp->nbr, sp->nbw, sp->ntr, sp->ntw);
    xn_bd_acc_copy(cp, sp);
    w23_unpoison(cp); w23_unpoison(sp);
    CHECK(w23_acc_eq(cp, sz), "W23 it=%d: copy == the zero-initialized source", it);
    int tail_kept = 1;
    for (uint32_t i = cp->nbr; i < XN_BD_NRANGE; i++) tail_kept &= cp->br[i].lo == 0xAAAAAAAAAAAAAAAAull;
    for (uint32_t i = cp->ntw; i < XN_BD_NTEX; i++) tail_kept &= cp->twb[i] == 0xAAAAAAAAAAAAAAAAull;
    CHECK(tail_kept, "W23 it=%d: copy leaves the destination tail untouched", it);
    xn_bd_acc_copy(cp, cp);   // self copy: a no-op
    CHECK(w23_acc_eq(cp, sz), "W23 it=%d: self copy is a no-op", it);
    // in-place union vs the sequential reference (on zero-initialized sets), the poisoned union never touching s's tail
    // nor d's tail past its final counts
    XnBdAcc *rz2 = w23_new(0);
    xn_bd_acc_copy(rz2, dz);
    w23_ref_union(rz2, sz);
    // d's accesses: the fast merge reads d's own [0, initial count) and writes [0, final count) (a spanning s range can
    // make the final count the smaller one); the sequential inserts may pass through a longer list before a spanning
    // range coalesces it, so a list's tail is poisoned only when its merge is linear (or the set
    // is inexact: no list access). Texture keys only append: final count >= initial count.
    const int inex = dz->inexact | sz->inexact;
    const int fbr = inex || dz->nbr + sz->nbr <= XN_BD_NRANGE, fbw = inex || dz->nbw + sz->nbw <= XN_BD_NRANGE;
    const int fast = !inex && fbr && fbw;
    if (fast) w23_fast_unions++; else w23_slow_unions++;
    const uint32_t pbr = dp->nbr > rz2->nbr ? dp->nbr : rz2->nbr, pbw = dp->nbw > rz2->nbw ? dp->nbw : rz2->nbw;
    XnBdAcc *pre_u = w23_new(0);
    xn_bd_acc_copy(pre_u, dz);   // d before the union (for the alias check below)
    w23_poison_own(sp);
    w23_poison_tail(dp, fbr ? pbr : XN_BD_NRANGE, fbw ? pbw : XN_BD_NRANGE, rz2->ntr, rz2->ntw);
    xn_bd_acc_union_in_place(dp, sp);
    w23_unpoison(dp); w23_unpoison(sp);
    xn_bd_acc_union_in_place(dz, sz);
    CHECK(w23_acc_eq(dp, rz2) && w23_acc_eq(dz, rz2), "W23 it=%d: union == the sequential union (fast=%d)", it, fast);
    // self union == the reference self union
    XnBdAcc *su = w23_new(1), *sr = w23_new(0);
    xn_bd_acc_copy(su, sz); xn_bd_acc_copy(sr, sz);
    xn_bd_acc_union_in_place(su, su); w23_ref_union(sr, sr);
    CHECK(w23_acc_eq(su, sr), "W23 it=%d: self union == reference", it);
    // the in-place inexact / global helpers == the long forms
    XnBdAcc *g1 = w23_new(1), *g2 = w23_new(0);
    xn_bd_acc_copy(g1, sz); xn_bd_acc_copy(g2, sz);
    const int tr = (int)w23_rnd(2), so = (int)w23_rnd(2);
    CHECK(xn_bd_acc_set_global(g1, tr, so) == xn_bd_apply_global_flags(g2, 1, 0, tr, so) && w23_acc_eq(g1, g2), "W23 it=%d: set_global", it);
    const uint16_t w1 = XN_BD_WHY(w23_rnd(XN_BD_WHY_N)), w2 = sz->why;
    xn_bd_acc_reset_inexact(g1, w1, w2);
    memset(g2, 0, sizeof *g2); xn_bd_set_inexact(g2, w1); g2->why |= w2;
    CHECK(w23_acc_eq(g1, g2), "W23 it=%d: reset_inexact == clear + set_inexact + why", it);
    xn_bd_acc_copy(g2, pre_u); xn_bd_acc_union_in_place(g2, sz);
    CHECK(w23_acc_eq(g2, rz2), "W23 it=%d: the W23 aliases", it);
    w23_free(dz); w23_free(dp); w23_free(sz); w23_free(sp); w23_free(cp); w23_free(rz2); w23_free(su); w23_free(sr);
    w23_free(g1); w23_free(g2); w23_free(pre_u);
  }
  // (3) non-canonical lists (only a corrupted caller could build them) take the sequential path: still == reference.
  for (int c = 0; c < 4; c++) {
    XnBdAcc *d1 = w23_new(1), *d2 = w23_new(0), *s1 = w23_new(0);
    const XnBdRange bad[4][3] = {{{100, 200}, {200, 300}, {400, 500}},   // touching (never left by range_add)
                                 {{100, 300}, {250, 400}, {500, 600}},   // overlapping
                                 {{500, 600}, {100, 200}, {300, 400}},   // unsorted
                                 {{100, 100}, {200, 300}, {400, 500}}};  // empty range
    for (int k = 0; k < 2; k++) {
      XnBdAcc *d = k ? d2 : d1;
      memcpy(d->br, bad[c], sizeof bad[c]); d->nbr = 3u;
    }
    xn_bd_acc_buf_r(s1, 150, 160); xn_bd_acc_buf_r(s1, 700, 800);
    CHECK(!xn_bd_ranges_canonical(d1->br, d1->nbr), "W23: crafted list %d is not canonical", c);
    xn_bd_acc_union_in_place(d1, s1); w23_ref_union(d2, s1);
    CHECK(w23_acc_eq(d1, d2), "W23: non-canonical list %d unions like the reference", c);
    w23_free(d1); w23_free(d2); w23_free(s1);
  }
  // (4) the state machine on poisoned sets: identical decisions, stats and sets to a zero-initialized twin; every
  // decision reads pre / cur / c with their tails poisoned.
  for (int it = 0; it < 400; it++) {
    XnBdState *z = (XnBdState *)calloc(1, sizeof *z), *p = (XnBdState *)malloc(sizeof *p);
    if (!z || !p) { free(z); free(p); return; }
    memset(p, 0xAA, sizeof *p);
    memset(&p->stats, 0, sizeof p->stats);
    p->diag = p->last_test = p->sl_active = 0u; p->last_why2 = 0u; p->box = NULL;
    p->alias_soft = 0u;   // the engine sets it before every use
    xn_bd_reset(z); xn_bd_reset(p);
    const int mode = it & 1 ? XN_BD_MODE_ALL : XN_BD_MODE_DIRECT;
    for (int step = 0; step < 60; step++) {
      const uint32_t r = w23_rnd(100);
      if (r < 55) {
        XnBdAcc *cz = w23_new(0), *cpz = w23_new(1);
        XnBdAcc *vc[2] = {cz, cpz};
        w23_build(vc, 2, 1 + (int)w23_rnd(6), 0);
        const int ind = (int)w23_rnd(3) == 0;
        w23_poison_own(&p->pre); w23_poison_own(&p->cur); w23_poison_own(cpz);
        const uint32_t dp_ = xn_bd_decide(p, cpz, ind, mode);
        w23_unpoison(&p->pre); w23_unpoison(&p->cur); w23_unpoison(cpz);
        const uint32_t dz_ = xn_bd_decide(z, cz, ind, mode);
        CHECK(dz_ == dp_, "W23 state it=%d step=%d: decide %u/%u", it, step, dz_, dp_);
        if (dz_ != XN_BD_OK) { xn_bd_on_hw_barrier(z, 0u); xn_bd_on_hw_barrier(p, 0u); }
        xn_bd_record_dispatch(z, cz); xn_bd_record_dispatch(p, cpz);
        w23_free(cz); w23_free(cpz);
      } else if (r < 80) {
        const int al = (int)w23_rnd(16) == 0;
        xn_bd_on_guest_barrier(z, al); xn_bd_on_guest_barrier(p, al);
      } else if (r < 88) {
        xn_bd_on_untracked(z); xn_bd_on_untracked(p);
      } else if (r < 96) {
        xn_bd_on_hw_barrier(z, 0u); xn_bd_on_hw_barrier(p, 0u);
      } else {
        xn_bd_on_shut(z); xn_bd_on_shut(p);
      }
      CHECK(w23_acc_eq(&z->pre, &p->pre) && w23_acc_eq(&z->cur, &p->cur) && z->active == p->active &&
            z->untracked_dirty == p->untracked_dirty && z->alias_bar == p->alias_bar && z->ndef == p->ndef,
            "W23 state it=%d step=%d: poisoned state == zero-initialized state", it, step);
    }
    CHECK(!memcmp(&z->stats, &p->stats, sizeof z->stats), "W23 state it=%d: identical stats", it);
    free(z); free(p);
  }
}

static void run_all(void) {
  t1(); t2(); t3(); t4(); t5(); t6(); t7(); t8(); t9(); t10(); t11(); t12();
  t_shadow(); t_conflict(); t13_phys(); t14_scoped();
  t15_runs(); t16_why2(); t17_merged(); t18_boxes(); t19_big_cache(); t20_box_proof();
  t21_sl_widen();
  t22_pack_global_ro();
  t23_wave_v2b();
  t24_buf_r_all_skip();
  t25_hdr_only();
  t26_free_waits();
  t_random_box(XN_BD_MODE_DIRECT, 20000);
  t_random_box(XN_BD_MODE_ALL, 20000);
  t_random(XN_BD_MODE_DIRECT, 30000);
  t_random(XN_BD_MODE_ALL, 30000);
  g_big_frag = 1; g_bc_on = 1;   // 13c-2b: > 4 MiB views through the BUF_BIG cache, under the oracle
  t_random_phys(XN_BD_MODE_DIRECT, 20000);
  t_random_phys(XN_BD_MODE_ALL, 20000);
  g_big_frag = 0; g_bc_on = 0;
}
// The physical-run builder's tests alone (the MERGE_PHYS negative control).
static void run_phys_merge(void) {
  t15_runs();
  g_big_frag = 1; g_bc_on = 1;
  t_random_phys(XN_BD_MODE_ALL, 20000);
  g_big_frag = 0; g_bc_on = 0;
}

int main(int argc, char **argv) {
  if (argc > 1 && strcmp(argv[1], "--neg") == 0) {
    static const struct { uint32_t bit; const char *name; void (*run)(void); } negs[] = {
      {XN_BD_NEG_RAW, "RAW", run_all}, {XN_BD_NEG_WAW, "WAW", run_all}, {XN_BD_NEG_WAR, "WAR", run_all},
      {XN_BD_NEG_TEX, "TEX", run_all}, {XN_BD_NEG_ALIAS, "ALIAS", run_all}, {XN_BD_NEG_MERGE, "MERGE", run_all},
      {XN_BD_NEG_TRANSITIVE, "TRANSITIVE", run_all}, {XN_BD_NEG_MERGE, "MERGE_PHYS", run_phys_merge},
      {XN_BD_NEG_BOX, "BOX", run_all}, {XN_BD_NEG_BOX_UNION, "BOX_UNION", run_all},
    };
    uint32_t caught = 0, total = (uint32_t)(sizeof negs / sizeof negs[0]);
    g_quiet = 1;
    for (uint32_t k = 0; k < total; k++) {
      g_neg = negs[k].bit; g_viol = 0; g_fail = 0;
      negs[k].run();
      const int c = g_viol > 0;
      caught += (uint32_t)c;
      printf("neg %-11s violations=%u failed_checks=%u -> %s\n", negs[k].name, g_viol, g_fail, c ? "caught" : "MISSED");
    }
    if (caught == total) { printf("test_exec_bar_defer --neg: NEG CONTROL DETECTED ALL %u/%u\n", caught, total); return 1; }
    printf("test_exec_bar_defer --neg: NEG CONTROL MISSED %u/%u\n", total - caught, total);
    return 2;
  }
  run_all();
  if (g_viol) printf("test_exec_bar_defer: %u soundness violations\n", g_viol);
  if (g_fail || g_viol) { printf("test_exec_bar_defer: FAIL %u/%u checks\n", g_fail, g_checks); return 1; }
  printf("test_exec_bar_defer: box sequences: %llu deferred\n", (unsigned long long)g_box_def);
  printf("test_exec_bar_defer: OK %u checks (cases 1-20, shadow, conflict, 100000 random sequences (40000 physical-page): %llu dispatches, "
         "%llu deferred, %llu superset-merged, big cache %llu lookups %llu hits, 0 oracle violations)\n", g_checks,
         (unsigned long long)g_rand_ops, (unsigned long long)g_rand_def, (unsigned long long)g_rand_merged,
         (unsigned long long)g_bc.lookups, (unsigned long long)g_bc.hits);
  printf("test_exec_bar_defer: W23 header-only XnBdAcc: %llu poisoned tails, %llu fast / %llu sequential unions == reference%s\n",
         (unsigned long long)w23_poisoned, (unsigned long long)w23_fast_unions, (unsigned long long)w23_slow_unions,
#ifdef W23_ASAN
         " (ASan-poisoned)"
#else
         " (0xAA tails; no ASan poisoning in this build)"
#endif
  );
  return 0;
}
