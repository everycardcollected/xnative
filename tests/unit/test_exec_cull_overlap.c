// XNATIVE_CULL_OVERLAP (src/exec/exec_cull_ovl.h) in a model: what is kept and what dropped, guest barriers in modes 1 / 2 / 3, labels with and
// without a clock, the cap of 16 passes in U and its merge that stays an exact superset, too many texture reads, jobs, the listed reads of an ICB /
// indirect P against W(C), the fold / op_end bookkeeping, and random cases against a brute-force check on the ranges before merging. --neg takes out
// one check at a time (WAR, RAW, WAW, the label's destination, the merge); the brute-force check must catch each. Exits 1 printing "NEG CONTROL
// DETECTED ALL 5/5".
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t g_neg;
#define XN_CO_NEG g_neg
#include "exec_cull_ovl.h"
#include "exec_bar_war.h"

enum { G = 1u, F = 2u, DISP = 0x20u, BLIT = 0x10u, RENDER = G | F };

static uint32_t g_fail, g_checks, g_viol;
static int g_quiet;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; if (!g_quiet) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } } while (0)
// A KEEP case whose proof passed is a soundness violation (what --neg must provoke).
#define KEEP(why, exp, ...) do { uint32_t r_ = (why); if (r_ == XN_CO_OK) g_viol++; CHECK(r_ == (exp), __VA_ARGS__); } while (0)
#define DROP(why, ...) do { uint32_t r_ = (why); CHECK(r_ == XN_CO_OK, __VA_ARGS__); } while (0)

static XnCoStats g_st;

// An attachment-only guest pass (the GBuffer / shadow shape): writes its RTs, reads bindless (unbounded), plus the
// listed indirect args.
static XnCoPass pass_rt(uint64_t rt0, uint64_t rt1, uint64_t args_lo, uint64_t args_hi) {
  XnCoPass p;
  memset(&p, 0, sizeof p);
  p.tracked = 1u; p.window = 1u;
  p.a.buf_r_all = p.a.tex_r_all = 1u;
  if (rt0) { xn_acc_tex_w(&p.a, rt0); xn_acc_tex_r(&p.a, rt0); }
  if (rt1) { xn_acc_tex_w(&p.a, rt1); xn_acc_tex_r(&p.a, rt1); }
  if (args_hi > args_lo) xn_acc_buf_r(&p.a, args_lo, args_hi);
  return p;
}
// An exact MSC cull kernel: reads / writes the listed buffers only.
static XnAcc cull(uint64_t r_lo, uint64_t r_hi, uint64_t w_lo, uint64_t w_hi) {
  XnAcc a;
  xn_acc_clear(&a);
  if (r_hi > r_lo) xn_acc_buf_r(&a, r_lo, r_hi);
  if (w_hi > w_lo) { xn_acc_buf_w(&a, w_lo, w_hi); xn_acc_buf_r(&a, w_lo, w_hi); }
  return a;
}
static XnCoU u_of(const XnCoPass *p, uint32_t n) {
  XnCoU u;
  memset(&u, 0, sizeof u);
  for (uint32_t i = 0; i < n; i++) xn_co_u_push(&u, &p[i]);
  return u;
}

// what is kept and what dropped
static void t_matrix(void) {
  const uint64_t RT = 0x1000, DS = 0x2000, ARGS = 0x900000, OUT = 0x500000, IN = 0x700000;
  XnCoPass p = pass_rt(RT, DS, ARGS, ARGS + 0x100);
  XnCoU u = u_of(&p, 1);
  // DROP: disjoint ranges, attachment-only P, window open (no guest barrier since P).
  XnAcc c = cull(IN, IN + 0x1000, OUT, OUT + 0x1000);
  DROP(xn_co_prove(&u, &c), "disjoint cull vs attachment-only P must prove");
  // KEEP: C reads an RT of P (resolved SRV row).
  XnAcc c1 = c; xn_acc_tex_r(&c1, RT);
  KEEP(xn_co_prove(&u, &c1), XN_CO_F_RAW, "C reading P's RT is RAW");
  // KEEP: C reads some texture through an unbounded SRV class.
  XnAcc c1b = c; c1b.tex_r_all = 1u;
  KEEP(xn_co_prove(&u, &c1b), XN_CO_F_INEXACT_C, "unbounded C texture reads vs P's RTs");
  // KEEP: C writes the memory of P's arguments, even with the window open.
  XnAcc c2 = cull(IN, IN + 0x1000, ARGS + 0x40, ARGS + 0x80);
  KEEP(xn_co_prove(&u, &c2), XN_CO_F_WAR, "C writing P's listed args is WAR");
  // KEEP: P has a UAV (buffer) write overlapping C's read: exact, then unbounded.
  XnCoPass pu = p; xn_acc_buf_w(&pu.a, IN + 0x800, IN + 0x900);
  XnCoU uu = u_of(&pu, 1);
  KEEP(xn_co_prove(&uu, &c), XN_CO_F_RAW, "P's UAV write overlapping C's read is RAW");
  XnCoPass pu2 = p; pu2.a.buf_w_all = 1u;
  XnCoU uu2 = u_of(&pu2, 1);
  KEEP(xn_co_prove(&uu2, &c), XN_CO_F_INEXACT_P, "P storing to memory (stores_memory) is inexact");
  // KEEP: P's UAV write overlapping C's write (WAW).
  XnCoPass pw = p; xn_acc_buf_w(&pw.a, OUT, OUT + 4);
  XnCoU uw = u_of(&pw, 1);
  XnAcc cw; xn_acc_clear(&cw); xn_acc_buf_w(&cw, OUT, OUT + 0x1000); // a write-only fill / copy destination
  KEEP(xn_co_prove(&uw, &cw), XN_CO_F_WAW, "overlapping writes are WAW");
  // KEEP: GLOBAL_HEAP cull pipeline (every class unbounded).
  XnAcc cg; xn_acc_clear(&cg); xn_acc_set_all(&cg);
  KEEP(xn_co_prove(&u, &cg), XN_CO_F_INEXACT_C, "GLOBAL_HEAP C");
  // KEEP: MULTI_VA / unbacked page on W(C).
  XnAcc ca = c; ca.alias = 1u;
  KEEP(xn_co_prove(&u, &ca), XN_CO_F_ALIAS, "aliased C range");
  // KEEP: no access set (an xnative kernel / a stage outside a tracked op).
  KEEP(xn_co_prove(&u, NULL), XN_CO_F_INEXACT_C, "no access set");
  // KEEP: an untracked pass (xnative render encoder) in U.
  XnCoPass px; memset(&px, 0, sizeof px); xn_acc_set_all(&px.a); px.window = 1u;
  XnCoPass two[2] = {p, px};
  XnCoU ux = u_of(two, 2);
  KEEP(xn_co_prove(&ux, &c), XN_CO_F_INEXACT_P, "untracked pass in U");
  XnCoU ut = u; ut.untracked = 1u;
  KEEP(xn_co_prove(&ut, &c), XN_CO_F_INEXACT_P, "untracked producer (ticket edge)");
  // WAR after a guest barrier closed the window: the bindless reads count. So it is for every GBuffer and shadow pass of the game (all mesh and pixel
  // stages GLOBAL_HEAP): a cull op that writes buffers behind a barrier in the chain fails.
  XnCoPass pc = p; pc.window = 0u;
  XnCoU uc = u_of(&pc, 1);
  KEEP(xn_co_prove(&uc, &c), XN_CO_F_WAR, "closed window: bindless reads of P vs W(C)");
  // ... while a pure reader still proves (W(C) empty).
  XnAcc cr = cull(IN, IN + 0x1000, 0, 0);
  DROP(xn_co_prove(&uc, &cr), "closed window, C writes nothing");
}

// the cap of 16 passes, the merge of buffer ranges, too many texture reads
static void t_r4(void) {
  XnCoPass ps[XN_CO_U_CAP + 1];
  for (uint32_t i = 0; i <= XN_CO_U_CAP; i++) ps[i] = pass_rt(0x100 + i, 0, 0x900000 + i * 0x1000, 0x900000 + i * 0x1000 + 0x20);
  XnAcc c = cull(0x100000, 0x101000, 0x200000, 0x201000);
  XnCoU u16 = u_of(ps, XN_CO_U_CAP);
  CHECK(!u16.ovf && u16.n == XN_CO_U_CAP, "16 passes fit");
  DROP(xn_co_prove(&u16, &c), "16 unwaited passes, disjoint C, must prove");
  // A 17th pass merges into the newest entry (a superset): disjoint C still proves; a C that conflicts only with the
  // 17th pass still fails; an untracked 17th pass makes the merged entry untracked.
  XnCoU u17 = u_of(ps, XN_CO_U_CAP + 1u);
  CHECK(u17.n == XN_CO_U_CAP && u17.merged == 1u && !u17.ovf, "17th pass merged");
  DROP(xn_co_prove(&u17, &c), "17 passes (merged), disjoint C, must prove");
  XnAcc c17 = c; xn_acc_tex_r(&c17, 0x100 + XN_CO_U_CAP);
  KEEP(xn_co_prove(&u17, &c17), XN_CO_F_RAW, "C reading the merged 17th pass's RT");
  XnAcc c17w = cull(0x100000, 0x101000, 0x900000 + XN_CO_U_CAP * 0x1000, 0x900000 + XN_CO_U_CAP * 0x1000 + 4);
  KEEP(xn_co_prove(&u17, &c17w), XN_CO_F_WAR, "C writing the merged 17th pass's args");
  XnCoPass px[XN_CO_U_CAP + 1];
  memcpy(px, ps, sizeof px);
  memset(&px[XN_CO_U_CAP], 0, sizeof px[0]); xn_acc_set_all(&px[XN_CO_U_CAP].a); px[XN_CO_U_CAP].window = 1u;
  XnCoU u17x = u_of(px, XN_CO_U_CAP + 1u);
  KEEP(xn_co_prove(&u17x, &c), XN_CO_F_INEXACT_P, "an untracked pass merged into U");
  XnCoU uo; memset(&uo, 0, sizeof uo); uo.ovf = 1u;
  KEEP(xn_co_prove(&uo, &c), XN_CO_F_OVF, "a lost pass fails every proof");
  // Buffer overflow: 12 disjoint ranges into a cap-8 list: superset, sorted, disjoint, class stays exact.
  XnAcc m; xn_acc_clear(&m);
  uint64_t lo[12], hi[12];
  for (int i = 0; i < 12; i++) { lo[i] = 0x10000ull * (uint64_t)(i * 7 % 12) + 0x10; hi[i] = lo[i] + 0x40; xn_acc_buf_r(&m, lo[i], hi[i]); }
  CHECK(m.nbr == XN_CO_NRANGE && !m.buf_r_all, "overflow merges (n=%u all=%u)", m.nbr, m.buf_r_all);
  for (int i = 0; i < 12; i++) {
    int cov = 0;
    for (uint32_t j = 0; j < m.nbr; j++) if (m.br[j].lo <= lo[i] && hi[i] <= m.br[j].hi) cov = 1;
    if (!cov) g_viol++;
    CHECK(cov, "merged list still covers range %d", i);
  }
  for (uint32_t j = 1; j < m.nbr; j++) CHECK(m.br[j - 1].hi < m.br[j].lo, "sorted, disjoint");
  // The merged (superset) list against P's write in a covered range must still conflict.
  XnCoPass pw = pass_rt(0x1, 0, 0, 0);
  xn_acc_buf_w(&pw.a, lo[11] + 8, lo[11] + 16);
  XnCoU uw = u_of(&pw, 1);
  KEEP(xn_co_prove(&uw, &m), XN_CO_F_RAW, "merged superset keeps the RAW");
  // Texture-read overflow of P (hundreds of material SRVs): tex_r_all only fails Cs that write textures.
  XnCoPass pt; memset(&pt, 0, sizeof pt);
  pt.tracked = 1u; pt.window = 0u; // even with the window closed
  xn_acc_tex_w(&pt.a, 0x77);
  for (uint64_t k = 0; k < 20; k++) xn_acc_tex_r(&pt.a, 0x1000 + k);
  CHECK(pt.a.tex_r_all && pt.a.ntr == XN_CO_NTEX, "texture-read overflow sets tex_r_all");
  XnCoU ut = u_of(&pt, 1);
  XnAcc cb = cull(0x100000, 0x101000, 0x200000, 0x201000);
  DROP(xn_co_prove(&ut, &cb), "tex_r_all P vs buffer-only C proves");
  XnAcc ct = cb; xn_acc_tex_w(&ct, 0x5555);
  KEEP(xn_co_prove(&ut, &ct), XN_CO_F_WAR, "tex_r_all P vs texture-writing C fails");
  // Texture-write overflow: unbounded.
  XnAcc tw; xn_acc_clear(&tw);
  for (uint64_t k = 0; k < XN_CO_NTEX + 1u; k++) xn_acc_tex_w(&tw, k + 1);
  CHECK(tw.tex_w_all, "texture-write overflow is unbounded");
}

// Exact root keys of textures (a G-buffer of 6 targets and depth against compute SRV/UAV) and the accesses of the `over` clamp.
static void t_tex_keys(void) {
  // 6-RT + depth G-buffer pass (7 attachments, fits comfortably in XN_CO_NTEX == 16).
  XnCoPass p;
  memset(&p, 0, sizeof p);
  p.tracked = 1u; p.window = 1u;
  p.a.buf_r_all = p.a.tex_r_all = 1u;
  for (uint64_t k = 1; k <= 7; k++) { xn_acc_tex_w(&p.a, 0x1000 + k); xn_acc_tex_r(&p.a, 0x1000 + k); }
  CHECK(!p.a.tex_w_all && p.a.ntw == 7u, "7-attachment G-buffer stays exact");
  XnCoU u = u_of(&p, 1);

  // Disjoint compute shader reading 10 SRV texture roots + writing 2 UAV texture roots: PROVES.
  XnAcc c_disj = cull(0x100000, 0x104000, 0x200000, 0x204000);
  for (uint64_t k = 1; k <= 10; k++) xn_acc_tex_r(&c_disj, 0x2000 + k);
  xn_acc_tex_w(&c_disj, 0x3001); xn_acc_tex_w(&c_disj, 0x3002);
  CHECK(!c_disj.tex_r_all && !c_disj.tex_w_all, "disjoint compute tex keys exact");
  DROP(xn_co_prove(&u, &c_disj), "disjoint compute SRV/UAV roots vs 7-RT G-buffer must prove");

  // RAW hazard: compute reads one of P's 7 RTs -> never overlapped.
  XnAcc c_raw = c_disj;
  xn_acc_tex_r(&c_raw, 0x1004);
  KEEP(xn_co_prove(&u, &c_raw), XN_CO_F_RAW, "compute reading G-buffer RT4 must be RAW");

  // WAW hazard: compute writes one of P's 7 RTs (pure write-only UAV key) -> never overlapped.
  XnAcc c_waw;
  xn_acc_clear(&c_waw);
  xn_acc_tex_w(&c_waw, 0x1007);
  KEEP(xn_co_prove(&u, &c_waw), XN_CO_F_WAW, "compute writing G-buffer depth must be WAW");

  // WAR hazard: P has listed texture read (and closed window) while compute writes it -> never overlapped.
  XnCoPass pw = p; pw.window = 0u;
  XnCoU uw = u_of(&pw, 1);
  XnAcc c_war; xn_acc_clear(&c_war); xn_acc_tex_w(&c_war, 0x3001);
  KEEP(xn_co_prove(&uw, &c_war), XN_CO_F_WAR, "closed window bindless tex read vs compute tex write is WAR");

  // The `over` clamp for indirect meshes reads only the indirect arguments (no writes, no textures): it passes with the window closed against a P
  // that writes only attachments, and fails as RAW when P writes the argument buffer.
  XnAcc over_acc;
  xn_acc_clear(&over_acc);
  xn_acc_buf_r(&over_acc, 0x800000, 0x80000c);
  xn_acc_buf_r(&over_acc, 0x800100, 0x80010c);
  DROP(xn_co_prove(&uw, &over_acc), "`over` clamp with exact args ranges proves even with closed window");
  XnCoPass puav = pw;
  xn_acc_buf_w(&puav.a, 0x800000, 0x800040);
  XnCoU uuav = u_of(&puav, 1);
  KEEP(xn_co_prove(&uuav, &over_acc), XN_CO_F_RAW, "`over` clamp reading buffer written by P must be RAW");
}

// jobs, untracked work, a pass that starts again
static void t_r6(void) {
  XnCo co; xn_co_init(&co, 3u, RENDER, BLIT, &g_st);
  XnCoPass p = pass_rt(0x10, 0, 0, 0);
  xn_co_note_pass(&co, 1, &p);
  XnAcc c = cull(0x100, 0x200, 0x300, 0x400);
  DROP(xn_co_prove(&co.u, &c), "baseline proves");
  xn_co_jobs(&co);
  KEEP(xn_co_prove(&co.u, &c), XN_CO_F_JOBS, "jobs between P and C");
  // A render-clean pass resets U (every earlier pass was waited).
  xn_co_note_pass(&co, 1, &p);
  DROP(xn_co_prove(&co.u, &c), "reset after clean render bits");
  xn_co_untracked(&co);
  KEEP(xn_co_prove(&co.u, &c), XN_CO_F_INEXACT_P, "untracked producer");
  xn_co_note_pass(&co, 0, &p); // still dirty: no reset
  KEEP(xn_co_prove(&co.u, &c), XN_CO_F_INEXACT_P, "dirty render bits keep the untracked mark");
  xn_co_note_pass(&co, 1, NULL); // an xnative encoder after a clean point
  KEEP(xn_co_prove(&co.u, &c), XN_CO_F_INEXACT_P, "xnative render encoder is untracked");
}

// what drawing owes to compute, with a second queue at work in between
// Queue 0: compute C1, a barrier to drawing, the ticket ends. Queue 1 waits for compute. Queue 0: pass P, a barrier to compute, C2, which goes ahead
// without waiting for P: then it has to wait for C1 in P's place.
static void t_owed_per_queue(void) {
  const uint64_t prev = RENDER | DISP, none[2] = {0, 0}, open[2] = {RENDER | DISP | BLIT, RENDER | DISP | BLIT};
  for (uint32_t own = 0; own < 2; own++) {
    for (uint32_t other = 0; other < 2; other++) {
      memset(&g_st, 0, sizeof g_st);
      XnCo co; xn_co_init(&co, 3u, RENDER, BLIT, &g_st); co.per_queue = (uint8_t)own;
      static XnCoU u; XnCoOwed owed;
      XnCoPass p = pass_rt(0x10, 0, 0, 0);
      xn_co_note_to_draw(&co, DISP);
      if (other) {
        xn_co_save(&co, &u, &owed);
        xn_co_load(&co, NULL, NULL, none);
        xn_co_to_draw_done(&co, 0, DISP);
        xn_co_load(&co, &u, &owed, none);
      }
      xn_co_note_pass(&co, 1, &p);
      xn_co_note_barrier(&co, 1, 1);
      const uint64_t left = xn_co_route_guest(&co, 0, RENDER, prev, 0, 1);
      CHECK(!(left & RENDER), "own %u other %u: P is skipped", own, other);
      // One note for all queues loses the wait.
      CHECK(((left & DISP) != 0) == (own || !other), "own %u other %u: C2 waits for C1 (left=%llx)", own, other, (unsigned long long)left);
      CHECK(g_st.owed_kept == other, "own %u other %u: counted %llu", own, other, (unsigned long long)g_st.owed_kept);
      // The queue's own wait ends it, for the pass and for the next one.
      xn_co_to_draw_done(&co, 0, DISP);
      xn_co_note_pass(&co, 0, &p);
      CHECK(!(xn_co_route_guest(&co, 0, RENDER, prev, 0, 1) & DISP) && g_st.owed_kept == other, "own %u other %u: waited for once", own, other);
    }
    // A queue whose state is unknown owes all that is open, and that is no wait another queue has wiped.
    memset(&g_st, 0, sizeof g_st);
    XnCo co; xn_co_init(&co, 3u, RENDER, BLIT, &g_st); co.per_queue = (uint8_t)own;
    XnCoPass p = pass_rt(0x10, 0, 0, 0);
    xn_co_load(&co, NULL, NULL, open);
    xn_co_note_pass(&co, 1, &p);
    CHECK(co.u.p[0].after[0] == (own ? (uint64_t)(DISP | BLIT) : 0ull) && co.u.p[0].after[1] == co.u.p[0].after[0], "own %u: unknown state", own);
    (void)xn_co_route_guest(&co, 0, RENDER, prev, 0, 1);
    CHECK(!g_st.owed_kept, "own %u: a guess is not counted", own);
  }
}

// what is asked for in the place of a skipped pass is not the later barrier's kind
// C1 writes, a barrier to drawing or copies, pass P, a write-after-read barrier, C2 goes ahead without P: its wait for C1 has to publish memory.
static void t_place(void) {
  const uint64_t prev = RENDER | DISP;
  for (int side = 0; side < 2; side++) {
    for (uint32_t own = 0; own < 2; own++) {          // the later barrier names compute as producer too: the same bit, twice
      for (uint32_t before = 0; before < 2; before++) {   // C1 is there or not
        memset(&g_st, 0, sizeof g_st);
        XnCo co; xn_co_init(&co, 3u, RENDER, BLIT, &g_st); co.per_queue = 1u;
        XnCoPass p = pass_rt(0x10, 0, 0, 0);
        if (before) xn_co_note_to_draw(&co, DISP);
        xn_co_note_pass(&co, 1, &p);
        xn_co_note_barrier(&co, 1, 1);
        const uint64_t md = RENDER | (own ? DISP : 0u);
        uint64_t in_place = 0;
        const uint64_t left = xn_co_route_guest_ex(&co, side, md, prev, 0, 1, &in_place);
        CHECK(!((left | in_place) & RENDER) && co.guest[side] == RENDER, "side %d own %u before %u: P is skipped", side, own, before);
        CHECK(((left | in_place) & DISP) == (own || before ? DISP : 0u), "side %d own %u before %u: the same stages as ever", side, own, before);
        XnBarWarChan ch = {0, 0};
        xnBarWarAccum(&ch, left, 1);
        xnBarWarAccum(&ch, in_place, 0);
        const XnBarWarQ q = {.kind = XN_BV_K_FW, .after = XN_BV_DISP, .before = side ? XN_BV_BLIT : XN_BV_DISP, .enabled = 1u, .war_only = (uint8_t)xnBarWarChanPure(&ch)};
        const int none = (ch.war | ch.non_war) && xnBarWarDecide(&q) == XN_BW_NONE;
        CHECK(none == (own && !before), "side %d own %u before %u: %s", side, own, before, none ? "goes out without publishing C1's memory" : "a plain write after read is made dearer");
        // The count: placed is what no other barrier asked for.
        const XnBarWarChan old = xnBarWarChanOld(ch.war, ch.non_war, 0, in_place);
        CHECK(xnBarWarChanPure(&old) == (own || before), "side %d own %u before %u: the old rule, counted", side, own, before);
        const XnBarWarChan other = xnBarWarChanOld(ch.war, ch.non_war | BLIT, 0, in_place);
        CHECK(!xnBarWarChanPure(&other), "side %d own %u before %u: another full request, not counted", side, own, before);
      }
    }
  }
}

// which barriers a guest request becomes, in modes 0..3
static void t_routing(void) {
  const uint64_t prev = RENDER | DISP;
  for (uint32_t mode = 0; mode <= 3; mode++) {
    memset(&g_st, 0, sizeof g_st);
    XnCo co; xn_co_init(&co, mode, RENDER, BLIT, &g_st);
    XnCoPass p = pass_rt(0x10, 0, 0, 0);
    xn_co_note_pass(&co, 1, &p);
    // A guest barrier {G,P,C} -> {C} with nothing between P and it except the window close.
    xn_co_note_barrier(&co, 1, 1);
    uint64_t md = RENDER | DISP;
    uint64_t left = xn_co_route_guest(&co, 0, md, prev, 0, 1);
    if (mode == 3) CHECK(left == DISP && co.guest[0] == RENDER, "mode 3 diverts the render bits (left=%llx)", (unsigned long long)left);
    else CHECK(left == md, "mode %u keeps the guest request (left=%llx)", mode, (unsigned long long)left);
    CHECK(g_st.deferred_guest == (mode >= 2u ? 1u : 0u), "mode %u deferred_guest=%llu", mode, (unsigned long long)g_st.deferred_guest);
    // The consumer: an exact buffer reader (W(C) empty) proves even with the window closed.
    XnAcc cr = cull(0x100, 0x200, 0, 0);
    xn_co_op_begin(&co, &cr);
    XnCoAdd r = xn_co_resolve(&co, 0, prev, 1);
    CHECK(r.pend == 0 && r.scoped == 0, "mode %u: proven, nothing put back", mode);
    if (mode >= 2) CHECK(g_st.proven == 1, "mode %u proven=%llu", mode, (unsigned long long)g_st.proven);
    if (mode == 3) CHECK(co.guest[0] == RENDER, "sticky after a pass");
    // Same op, second consumer: cached, not recounted.
    r = xn_co_resolve(&co, 0, prev, 1);
    if (mode >= 2) CHECK(g_st.resolved == 1, "cached per op (resolved=%llu)", (unsigned long long)g_st.resolved);
    uint64_t pd, sd, pb; xn_co_op_end(&co, prev, prev, 1, &pd, &sd, &pb);
    // Next op writes buffers: the closed window makes the bindless reads count -> WAR -> put back (mode 3 only).
    XnAcc cw = cull(0x100, 0x200, 0x300, 0x400);
    xn_co_op_begin(&co, &cw);
    r = xn_co_resolve(&co, 0, prev, 1);
    if (mode == 3) CHECK(r.pend == RENDER, "mode 3 failed proof puts the bits back (pend=%llx)", (unsigned long long)r.pend);
    else CHECK(r.pend == 0, "mode %u never puts back (it never diverted)", mode);
    if (mode >= 2) CHECK(g_st.fail[XN_CO_F_WAR] == 1, "mode %u fail_war=%llu", mode, (unsigned long long)g_st.fail[XN_CO_F_WAR]);
    CHECK(co.guest[0] == 0, "a failed request is no longer deferred");
    xn_co_op_end(&co, prev, prev, 1, &pd, &sd, &pb);
    // Scoped guest bits come back as scoped.
    if (mode == 3) {
      xn_co_route_guest(&co, 0, RENDER, prev, 1, 1);
      XnAcc cg; xn_acc_clear(&cg); xn_acc_set_all(&cg);
      xn_co_op_begin(&co, &cg);
      r = xn_co_resolve(&co, 0, prev, 1);
      CHECK(r.scoped == RENDER && r.pend == 0, "scoped bits back as scoped");
      xn_co_op_end(&co, prev, prev, 1, &pd, &sd, &pb);
    }
    // Gate 0 (ResourceState / map / alias request pending) always fails.
    xn_co_route_guest(&co, 0, RENDER, prev, 0, 1);
    xn_co_op_begin(&co, &cr);
    r = xn_co_resolve(&co, 0, prev, 0);
    if (mode == 3) CHECK(r.pend == RENDER, "gate 0 puts back");
    if (mode >= 2) CHECK(g_st.fail[XN_CO_F_ALIAS] >= 1, "gate 0 counts alias");
    xn_co_op_end(&co, prev, prev, 1, &pd, &sd, &pb);
    // Implicit edge (mode >= 1): one-shot per op, unresolved bits come back at op end.
    XnAcc c0 = cull(0x100, 0x200, 0x300, 0x400);
    xn_co_note_pass(&co, 1, &p); // fresh window
    xn_co_op_begin(&co, &c0);
    uint64_t keep = xn_co_route_impl(&co, 1, RENDER, prev, 1);
    if (mode == 1 || mode == 3) CHECK(keep == 0 && co.impl[1] == RENDER, "mode %u diverts the implicit Blit edge", mode);
    else CHECK(keep == RENDER, "mode %u keeps the implicit edge", mode);
    xn_co_op_end(&co, prev, prev, 1, &pd, &sd, &pb);
    CHECK(pb == 0u, "op end proves the unresolved implicit bits for the op (mode %u pb=%llx)", mode, (unsigned long long)pb);
    // ... and hands them back when the op's own set conflicts (C reads P's RT).
    XnAcc c0r = c0; xn_acc_tex_r(&c0r, 0x10);
    xn_co_op_begin(&co, &c0r);
    keep = xn_co_route_impl(&co, 1, RENDER, prev, 1);
    xn_co_op_end(&co, prev, prev, 1, &pd, &sd, &pb);
    if ((mode == 1 || mode == 3) && pb == 0u) g_viol++;
    CHECK(pb == ((mode == 1 || mode == 3) ? RENDER : 0u), "a failing op end returns the implicit bits (mode %u pb=%llx)", mode, (unsigned long long)pb);
    // Outside a tracked op nothing is routed.
    CHECK(xn_co_route_impl(&co, 0, RENDER, prev, 1) == RENDER, "no access set: no routing");
    // Producers already waited: nothing to prove, the request is dropped silently.
    xn_co_route_guest(&co, 0, RENDER, prev, 0, 1);
    xn_co_op_begin(&co, &cw);
    uint64_t res0 = g_st.resolved;
    r = xn_co_resolve(&co, 0, DISP, 1);
    CHECK(r.pend == 0 && g_st.resolved == res0 && co.guest[0] == 0, "clean producers drop the request");
    xn_co_op_end(&co, prev, prev, 1, &pd, &sd, &pb);
    // Fold hands everything back.
    xn_co_route_guest(&co, 0, RENDER, prev, 0, 1);
    xn_co_route_guest(&co, 1, RENDER, prev, 0, 1);
    uint64_t fd, fs, fb;
    xn_co_fold(&co, &fd, &fs, &fb);
    if (mode == 3) CHECK(fd == RENDER && fb == RENDER && fs == 0, "fold returns both sides");
    else CHECK(fd == 0 && fb == 0, "mode %u fold returns nothing", mode);
    CHECK(!xn_co_has_sticky(&co), "fold clears");
  }
}

// A label without a clock against one with a clock
static void t_label(void) {
  memset(&g_st, 0, sizeof g_st);
  XnCo co; xn_co_init(&co, 3u, RENDER, BLIT, &g_st);
  const uint64_t LBL = 0x880000;
  CHECK(xn_co_label_ok(0) && !xn_co_label_ok(1), "clock labels stay a full edge");
  CHECK(xn_co_route_label(&co, LBL, LBL + 8, 1) == 1 && co.lbl == BLIT, "non-clock label diverted");
  CHECK(g_st.deferred_label == 1, "deferred_label");
  const uint64_t prev = BLIT | DISP;
  // C that does not touch the label: proven, stays sticky.
  XnAcc c = cull(0x100, 0x200, 0x300, 0x400);
  xn_co_op_begin(&co, &c);
  XnCoAdd r = xn_co_resolve(&co, 0, prev, 1);
  uint64_t pd, sd, pb; xn_co_op_end(&co, prev, prev, 1, &pd, &sd, &pb);
  CHECK(r.pend == 0 && g_st.proven_label == 1 && co.lbl == BLIT, "label proven against a disjoint C");
  // C reading the label: RAW, put back.
  XnAcc cr = cull(LBL + 4, LBL + 8, 0, 0);
  xn_co_op_begin(&co, &cr);
  r = xn_co_resolve(&co, 0, prev, 1);
  xn_co_op_end(&co, prev, prev, 1, &pd, &sd, &pb);
  if (r.pend == 0) g_viol++;
  CHECK(r.pend == BLIT && g_st.fail[XN_CO_F_RAW] == 1, "C reading the label keeps the edge");
  // C writing the label: WAW.
  xn_co_route_label(&co, LBL, LBL + 8, 1);
  XnAcc cw = cull(0, 0, LBL, LBL + 4);
  CHECK(xn_co_prove_label(co.lr, co.nlr, &cw) != XN_CO_OK, "C writing the label keeps the edge");
  if (xn_co_prove_label(co.lr, co.nlr, &cw) == XN_CO_OK) g_viol++;
  // C with unbounded buffer reads: inexact.
  XnAcc ca; xn_acc_clear(&ca); ca.buf_r_all = 1u;
  CHECK(xn_co_prove_label(co.lr, co.nlr, &ca) == XN_CO_F_INEXACT_C, "unbounded reader keeps the label edge");
  if (xn_co_prove_label(co.lr, co.nlr, &ca) == XN_CO_OK) g_viol++;
  // Mode 1 never routes labels; mode 2 counts but does not divert.
  XnCo c1; xn_co_init(&c1, 1u, RENDER, BLIT, &g_st);
  CHECK(xn_co_route_label(&c1, LBL, LBL + 8, 1) == 0 && c1.lbl == 0, "mode 1 keeps the label edge");
  XnCo c2; xn_co_init(&c2, 2u, RENDER, BLIT, &g_st);
  CHECK(xn_co_route_label(&c2, LBL, LBL + 8, 1) == 0 && c2.lbl == BLIT, "mode 2 shadows the label edge");
  // Label already waited (Blit no longer dirty): dropped.
  xn_co_op_begin(&co, &c);
  r = xn_co_resolve(&co, 0, DISP, 1);
  xn_co_op_end(&co, prev, prev, 1, &pd, &sd, &pb);
  CHECK(r.pend == 0 && co.lbl == 0, "waited label drops");
}

// cached proofs are invalidated when U changes inside one op
static void t_cache(void) {
  memset(&g_st, 0, sizeof g_st);
  XnCo co; xn_co_init(&co, 3u, RENDER, BLIT, &g_st);
  XnCoPass p = pass_rt(0x10, 0, 0, 0);
  xn_co_note_pass(&co, 1, &p);
  const uint64_t prev = RENDER | DISP;
  xn_co_route_guest(&co, 0, RENDER, prev, 0, 1);
  XnAcc c = cull(0x100, 0x200, 0x300, 0x400);
  xn_co_op_begin(&co, &c);
  XnCoAdd r = xn_co_resolve(&co, 0, prev, 1);
  CHECK(r.pend == 0, "proven first");
  xn_co_note_pass(&co, 0, NULL); // a clear batch / blit2d render encoder inside the op
  r = xn_co_resolve(&co, 0, prev, 1);
  if (r.pend == 0) g_viol++;
  CHECK(r.pend == RENDER, "a pass opened inside the op re-proves (and fails)");
  uint64_t pd, sd, pb; xn_co_op_end(&co, prev, prev, 1, &pd, &sd, &pb);
}

// randomized soundness against a brute-force oracle on the raw (unmerged) ranges
typedef struct { uint64_t lo, hi; } R;
static uint64_t rnd_s = 0x9e3779b97f4a7c15ull;
static uint64_t rnd(void) { rnd_s ^= rnd_s << 13; rnd_s ^= rnd_s >> 7; rnd_s ^= rnd_s << 17; return rnd_s; }
static int hit(const R *a, int na, const R *b, int nb) {
  for (int i = 0; i < na; i++) for (int j = 0; j < nb; j++) if (a[i].lo < b[j].hi && b[j].lo < a[i].hi) return 1;
  return 0;
}
static int khit(const uint64_t *a, int na, const uint64_t *b, int nb) {
  for (int i = 0; i < na; i++) for (int j = 0; j < nb; j++) if (a[i] == b[j]) return 1;
  return 0;
}
static void gen(R *v, int n) {
  for (int i = 0; i < n; i++) { uint64_t lo = (rnd() % 4096) * 16; v[i].lo = lo; v[i].hi = lo + 16 * (1 + rnd() % 8); }
}
static void t_random(void) {
  for (int it = 0; it < 20000; it++) {
    R pr[12], pw[12], cr[12], cw[12], lb[2];
    uint64_t ptw[4], ctr[4], ctw[4];
    int npr = (int)(rnd() % 12), npw = (int)(rnd() % 3), ncr = (int)(rnd() % 12), ncw = (int)(rnd() % 12);
    int nptw = 1 + (int)(rnd() % 3), nctr = (int)(rnd() % 3), nctw = (int)(rnd() % 2);
    gen(pr, npr); gen(pw, npw); gen(cr, ncr); gen(cw, ncw); gen(lb, 1);
    for (int i = 0; i < nptw; i++) ptw[i] = 1 + rnd() % 6;
    for (int i = 0; i < nctr; i++) ctr[i] = 1 + rnd() % 6;
    for (int i = 0; i < nctw; i++) ctw[i] = 1 + rnd() % 6;
    const int window = (int)(rnd() & 1);
    XnCoPass p; memset(&p, 0, sizeof p);
    p.tracked = 1u; p.window = (uint8_t)window;
    for (int i = 0; i < npr; i++) xn_acc_buf_r(&p.a, pr[i].lo, pr[i].hi);
    for (int i = 0; i < npw; i++) xn_acc_buf_w(&p.a, pw[i].lo, pw[i].hi);
    for (int i = 0; i < nptw; i++) { xn_acc_tex_w(&p.a, ptw[i]); xn_acc_tex_r(&p.a, ptw[i]); }
    XnAcc c; xn_acc_clear(&c);
    for (int i = 0; i < ncr; i++) xn_acc_buf_r(&c, cr[i].lo, cr[i].hi);
    for (int i = 0; i < ncw; i++) xn_acc_buf_w(&c, cw[i].lo, cw[i].hi);
    for (int i = 0; i < nctr; i++) xn_acc_tex_r(&c, ctr[i]);
    for (int i = 0; i < nctw; i++) xn_acc_tex_w(&c, ctw[i]);
    XnCoU u = u_of(&p, 1);
    uint32_t why = xn_co_prove(&u, &c);
    // Oracle: listed reads of P always count for WAR (P has no unbounded reads here).
    int raw = hit(pw, npw, cr, ncr) || khit(ptw, nptw, ctr, nctr);
    int waw = hit(pw, npw, cw, ncw) || khit(ptw, nptw, ctw, nctw);
    int war = hit(pr, npr, cw, ncw) || khit(ptw, nptw, ctw, nctw);
    if (why == XN_CO_OK && (raw || waw || war)) g_viol++;
    // Labels against C.
    uint32_t lw = xn_co_prove_label((const XnCoRange *)lb, 1u, &c);
    if (lw == XN_CO_OK && (hit(lb, 1, cr, ncr) || hit(lb, 1, cw, ncw))) g_viol++;
  }
  CHECK(1, "random");
}

// U with 1..24 random passes (merging past 16) against one C: proving against U must imply no hazard with any pass.
static void t_random_u(void) {
  for (int it = 0; it < 4000; it++) {
    int np = 1 + (int)(rnd() % 24);
    XnCoPass ps[24];
    R pr[24][3], pw[24][2]; int npr[24], npw[24], win[24];
    uint64_t pt[24];
    for (int k = 0; k < np; k++) {
      npr[k] = (int)(rnd() % 3); npw[k] = (int)(rnd() % 2); win[k] = (int)(rnd() & 1);
      gen(pr[k], npr[k]); gen(pw[k], npw[k]); pt[k] = 1 + rnd() % 40;
      memset(&ps[k], 0, sizeof ps[k]);
      ps[k].tracked = 1u; ps[k].window = (uint8_t)win[k];
      for (int i = 0; i < npr[k]; i++) xn_acc_buf_r(&ps[k].a, pr[k][i].lo, pr[k][i].hi);
      for (int i = 0; i < npw[k]; i++) xn_acc_buf_w(&ps[k].a, pw[k][i].lo, pw[k][i].hi);
      xn_acc_tex_w(&ps[k].a, pt[k]);
    }
    R cr[6], cw[6]; int ncr = (int)(rnd() % 6), ncw = (int)(rnd() % 6);
    gen(cr, ncr); gen(cw, ncw);
    uint64_t ctr = 1 + rnd() % 40; int has_ctr = (int)(rnd() % 4 == 0);
    XnAcc c; xn_acc_clear(&c);
    for (int i = 0; i < ncr; i++) xn_acc_buf_r(&c, cr[i].lo, cr[i].hi);
    for (int i = 0; i < ncw; i++) xn_acc_buf_w(&c, cw[i].lo, cw[i].hi);
    if (has_ctr) xn_acc_tex_r(&c, ctr);
    XnCoU u = u_of(ps, (uint32_t)np);
    if (xn_co_prove(&u, &c) != XN_CO_OK) continue;
    for (int k = 0; k < np; k++) {
      int bad = hit(pw[k], npw[k], cr, ncr) || hit(pw[k], npw[k], cw, ncw) || hit(pr[k], npr[k], cw, ncw) ||
                (has_ctr && ctr == pt[k]);
      if (bad) { g_viol++; break; }
    }
  }
  CHECK(1, "random U");
}


// An empty side never fails a class (W(P) = 0 against an unbounded C, and the other way round); a real RAW / WAW / WAR next to an unbounded class
// still fails.
static void t_empty_identity(void) {
  const uint64_t RT = 0x1000, DS = 0x2000, ARGS = 0x900000;
  // P: attachments only, no listed reads, window open.
  XnCoPass p = pass_rt(RT, DS, 0, 0);
  XnCoU u = u_of(&p, 1);
  // C may read and write any buffer, touches no texture: W_buf(P) = 0, R_buf(P) listed = 0, window open.
  XnAcc cb; xn_acc_clear(&cb); cb.buf_r_all = cb.buf_w_all = 1u;
  DROP(xn_co_prove(&u, &cb), "W_buf(P) = 0 vs unbounded buffer C: empty & all = empty");
  // C reads unbounded textures but P writes no texture (a buffer-only UAV pass).
  XnCoPass pb; memset(&pb, 0, sizeof pb);
  pb.tracked = 1u; pb.window = 1u; pb.a.buf_r_all = pb.a.tex_r_all = 1u;
  xn_acc_buf_w(&pb.a, 0x400000, 0x401000);
  XnCoU ub = u_of(&pb, 1);
  XnAcc ct; xn_acc_clear(&ct); ct.tex_r_all = 1u; xn_acc_buf_r(&ct, 0x800000, 0x801000);
  DROP(xn_co_prove(&ub, &ct), "W_tex(P) = 0 vs unbounded texture reads");
  // P stores to any buffer, C touches no buffer.
  XnCoPass pw = p; pw.a.buf_w_all = 1u;
  XnCoU uw = u_of(&pw, 1);
  XnAcc cn; xn_acc_clear(&cn); xn_acc_tex_r(&cn, 0x7777);
  DROP(xn_co_prove(&uw, &cn), "unbounded W_buf(P) vs a buffer-free C");
  // P may write any texture, C touches no texture.
  XnCoPass pt = p; pt.a.tex_w_all = 1u;
  XnCoU ut = u_of(&pt, 1);
  XnAcc cbo = cull(0x800000, 0x801000, 0x500000, 0x501000);
  DROP(xn_co_prove(&ut, &cbo), "unbounded W_tex(P) vs a texture-free C");
  // A closed window with no C writes: the unbounded R(P) meets an empty W(C).
  XnCoPass pc = p; pc.window = 0u;
  XnCoU uc = u_of(&pc, 1);
  XnAcc cr; xn_acc_clear(&cr); xn_acc_buf_r(&cr, 0x800000, 0x801000);
  DROP(xn_co_prove(&uc, &cr), "closed window, read-only C");
  // Negative controls: the same shapes with a real overlap must fail.
  XnAcc c1 = cb; xn_acc_tex_r(&c1, RT);
  KEEP(xn_co_prove(&u, &c1), XN_CO_F_RAW, "the empty buffer class does not hide a texture RAW");
  XnAcc c2; xn_acc_clear(&c2); c2.buf_r_all = 1u; xn_acc_tex_w(&c2, DS);
  KEEP(xn_co_prove(&u, &c2), XN_CO_F_WAW, "WAW on P's depth");
  XnCoPass pl = pass_rt(RT, DS, ARGS, ARGS + 0x100);
  XnCoU ul = u_of(&pl, 1);
  XnAcc c3 = cull(0x800000, 0x801000, ARGS + 0x80, ARGS + 0xc0);
  KEEP(xn_co_prove(&ul, &c3), XN_CO_F_WAR, "WAR on P's listed args");
  XnAcc c3b; xn_acc_clear(&c3b); c3b.buf_w_all = 1u;
  KEEP(xn_co_prove(&ul, &c3b), XN_CO_F_INEXACT_C, "unbounded W(C) vs P's listed args (a possible WAR)");
  XnAcc c4 = cull(0x800000, 0x801000, 0x500000, 0x501000);
  KEEP(xn_co_prove(&uc, &c4), XN_CO_F_WAR, "closed window: P's bindless reads vs W(C)");
  XnCoPass pe = p; xn_acc_buf_w(&pe.a, 0x800800, 0x800900);
  XnCoU ue = u_of(&pe, 1);
  KEEP(xn_co_prove(&ue, &cb), XN_CO_F_INEXACT_C, "non-empty W_buf(P) vs unbounded R_buf(C)");
  XnAcc c5 = cull(0x800000, 0x801000, 0, 0);
  KEEP(xn_co_prove(&ue, &c5), XN_CO_F_RAW, "exact RAW on P's UAV write");
}

// The diagnosis of inexact failures (never changes a proof).
static void t_diag(void) {
  const uint64_t RT = 0x1000, DS = 0x2000, ARGS = 0x900000;
  XnCoPass p = pass_rt(RT, DS, ARGS, ARGS + 0x100);
  XnCoU u = u_of(&p, 1);
  memset(&g_st, 0, sizeof g_st);
  // inexact_c from unbounded SRV reads alone: narrowing C would prove it.
  XnAcc c = cull(0x700000, 0x701000, 0x500000, 0x501000); c.tex_r_all = 1u;
  CHECK(xn_co_prove(&u, &c) == XN_CO_F_INEXACT_C, "c_texr fails inexact_c");
  uint32_t m = xn_co_diag(&u, &c);
  CHECK(m == XN_CO_D_C_TEXR, "diag c_texr only: 0x%x", m);
  xn_co_diag_note(&g_st, m);
  CHECK(g_st.dg_fix_c == 1 && g_st.dg_bit[10] == 1, "fix_c counted");
  // A cull dispatch as the game has it: unbounded SRV reads and a write over P's listed arguments (the WAR that the game's barrier protects):
  // inexact_c fails first, the exact WAR is behind it.
  XnAcc cw = cull(0x700000, 0x701000, ARGS + 0x40, ARGS + 0x80); cw.tex_r_all = 1u;
  CHECK(xn_co_prove(&u, &cw) == XN_CO_F_INEXACT_C, "RAW-tex is checked before WAR");
  m = xn_co_diag(&u, &cw);
  CHECK((m & XN_CO_D_WAR_B) && (m & XN_CO_D_C_TEXR), "diag shows the real WAR: 0x%x", m);
  xn_co_diag_note(&g_st, m);
  CHECK(g_st.dg_real == 1, "real counted");
  // Closed window: P's bindless reads vs W(C) (WAR class unbounded on P's side).
  XnCoPass pc = p; pc.window = 0u;
  XnCoU uc = u_of(&pc, 1);
  m = xn_co_diag(&uc, &c);
  CHECK((m & XN_CO_D_P_RALL) && (m & XN_CO_D_C_TEXR), "closed window adds p_rall: 0x%x", m);
  xn_co_diag_note(&g_st, m);
  CHECK(g_st.dg_both == 1, "both counted");
  // inexact_p from a storing render pass.
  XnCoPass ps = p; ps.a.buf_w_all = 1u;
  XnCoU us = u_of(&ps, 1);
  XnAcc ce = cull(0x700000, 0x701000, 0x500000, 0x501000);
  CHECK(xn_co_prove(&us, &ce) == XN_CO_F_INEXACT_P, "p_bufw fails inexact_p");
  m = xn_co_diag(&us, &ce);
  CHECK(m == XN_CO_D_P_BUFW, "diag p_bufw only: 0x%x", m);
  xn_co_diag_note(&g_st, m);
  CHECK(g_st.dg_fix_p == 1, "fix_p counted");
  // U-level unknowns.
  XnCoU ut = u; ut.untracked = 1u;
  m = xn_co_diag(&ut, &ce);
  CHECK(m & XN_CO_D_P_UNTRACKED, "untracked U");
  xn_co_diag_note(&g_st, m);
  CHECK(g_st.dg_untracked == 1, "untracked counted");
  m = xn_co_diag(&u, NULL);
  CHECK(m == XN_CO_D_C_NULL, "no access set");
  xn_co_diag_note(&g_st, m);
  CHECK(g_st.dg_c_null == 1 && g_st.dg_n == 6, "c_null counted, %llu total", (unsigned long long)g_st.dg_n);
  // The routing path fills last_diag and the counters on a fresh inexact failure only.
  XnCoStats st2; memset(&st2, 0, sizeof st2);
  XnCo co; xn_co_init(&co, 3u, RENDER, BLIT, &st2);
  XnCoPass q = pass_rt(RT, DS, ARGS, ARGS + 0x100);
  xn_co_note_pass(&co, 1, &q);
  xn_co_op_begin(&co, &c);
  (void)xn_co_route_guest(&co, 0, G | DISP, RENDER, 0, 1);
  XnCoAdd r = xn_co_resolve(&co, 0, RENDER, 1);
  CHECK(r.pend == G && co.last_why == XN_CO_F_INEXACT_C && co.last_diag == XN_CO_D_C_TEXR && st2.dg_fix_c == 1,
        "resolve diagnoses: pend=0x%llx why=%u diag=0x%x", (unsigned long long)r.pend, co.last_why, co.last_diag);
  // Equivalence: for a tracked, jobs-free pass, the diagnosis is empty exactly when the proof holds.
  for (int it = 0; it < 20000; it++) {
    XnCoPass pr; memset(&pr, 0, sizeof pr);
    pr.tracked = 1u; pr.window = (uint8_t)(rnd() & 1);
    XnAcc ca; xn_acc_clear(&ca);
    for (int i = 0; i < 3; i++) {
      uint64_t lo = (rnd() % 64) * 0x100, hi = lo + 0x40 + (rnd() % 4) * 0x100;
      switch (rnd() % 8) {
      case 0: xn_acc_buf_r(&pr.a, lo, hi); break;
      case 1: xn_acc_buf_w(&pr.a, lo, hi); break;
      case 2: xn_acc_buf_r(&ca, lo, hi); break;
      case 3: xn_acc_buf_w(&ca, lo, hi); break;
      case 4: xn_acc_tex_w(&pr.a, 1 + rnd() % 6); break;
      case 5: xn_acc_tex_r(&pr.a, 1 + rnd() % 6); break;
      case 6: xn_acc_tex_r(&ca, 1 + rnd() % 6); break;
      default: xn_acc_tex_w(&ca, 1 + rnd() % 6); break;
      }
    }
    if (rnd() % 6 == 0) pr.a.buf_w_all = 1u;
    if (rnd() % 6 == 0) pr.a.tex_w_all = 1u;
    if (rnd() % 3 == 0) pr.a.buf_r_all = 1u;
    if (rnd() % 3 == 0) pr.a.tex_r_all = 1u;
    if (rnd() % 6 == 0) ca.buf_r_all = 1u;
    if (rnd() % 6 == 0) ca.buf_w_all = 1u;
    if (rnd() % 6 == 0) ca.tex_r_all = 1u;
    if (rnd() % 8 == 0) ca.tex_w_all = 1u;
    uint32_t why = xn_co_prove_pass(&pr, &ca), dm = xn_co_diag_pass(&pr, &ca);
    CHECK((why == XN_CO_OK) == (dm == 0u), "diag / proof disagree: why=%u diag=0x%x", why, dm);
    if (why == XN_CO_F_INEXACT_C) CHECK((dm & XN_CO_D_C) != 0u, "inexact_c without a C bit: 0x%x", dm);
    if (why == XN_CO_F_INEXACT_P) CHECK((dm & XN_CO_D_P) != 0u, "inexact_p without a P bit: 0x%x", dm);
    if (why == XN_CO_F_RAW || why == XN_CO_F_WAW || why == XN_CO_F_WAR)
      CHECK((dm & (XN_CO_D_EXACT | XN_CO_D_P_RALL)) != 0u, "exact failure without an exact / p_rall bit: 0x%x", dm);
  }
}

// Xn_co_vsharp_range() OOB mode checks (must match bd_coll_nb: reject oob == 1 && oob == 2)
static void t_vsharp_oob(void) {
  // Guest VA in valid band [512..1020) GiB: 0x8e00001000 (band = 568).
  const uint64_t bva = 0x8e00001000ull;
  uint64_t va = 0, bytes = 0;
  // Null descriptor (all zeros or num_rec == 0) -> valid, 0 bytes.
  {
    const uint32_t z[4] = {0, 0, 0, 0};
    CHECK(xn_co_vsharp_range(z, &va, &bytes) == 1 && va == 0 && bytes == 0, "null V# accepted with 0 bytes");
  }
  // Helper macro for packing V# words: bva[47:0], stride[13:0] in w1[29:16], num_rec in w2, oob in w3[29:28].
#define MK_VSHARP(w, addr, stride, nrec, oob, swiz, addl) do { \
    (w)[0] = (uint32_t)((addr) & 0xffffffffu); \
    (w)[1] = (uint32_t)(((addr) >> 32) & 0xffffu) | (((uint32_t)(stride) & 0x3fffu) << 16) | ((uint32_t)(swiz) << 31); \
    (w)[2] = (uint32_t)(nrec); \
    (w)[3] = (((uint32_t)(oob) & 3u) << 28) | (((uint32_t)(addl) & 1u) << 23); \
  } while (0)
  uint32_t w[4];
  // Positive: oob == 0 (structured with offset check) bounded by num_rec * stride.
  MK_VSHARP(w, bva, 16u, 64u, 0u, 0u, 0u);
  CHECK(xn_co_vsharp_range(w, &va, &bytes) == 1 && va == bva && bytes == 1024ull,
        "oob=0 structured V# accepted (va=0x%llx bytes=%llu)", (unsigned long long)va, (unsigned long long)bytes);
  // Positive: oob == 3 with stride == 0 (raw byte buffer) bounded by num_rec.
  MK_VSHARP(w, bva, 0u, 256u, 3u, 0u, 0u);
  CHECK(xn_co_vsharp_range(w, &va, &bytes) == 1 && va == bva && bytes == 256ull,
        "oob=3 raw stride=0 V# accepted");
  // oob == 1 (OOB_SELECT_INDEX_ONLY: offset not checked, room=~0u) must be refused.
  MK_VSHARP(w, bva, 16u, 64u, 1u, 0u, 0u);
  CHECK(xn_co_vsharp_range(w, &va, &bytes) == 0, "oob=1 (stride=16) MUST be rejected");
  CHECK(xn_co_vsharp_range_ex(w, 0, &va, &bytes) == 0, "oob=1 idxen_only=0 MUST be rejected");
  // Positive: audited "tbuf" (`idxen_only=1`) accepts oob == 1 only when stride != 0, !swiz, !addl.
  CHECK(xn_co_vsharp_range_ex(w, 1, &va, &bytes) == 1 && va == bva && bytes == 1024ull,
        "oob=1 stride=16 idxen_only=1 accepted (va=0x%llx bytes=%llu)", (unsigned long long)va, (unsigned long long)bytes);
  MK_VSHARP(w, bva, 0u, 256u, 1u, 0u, 0u);
  CHECK(xn_co_vsharp_range(w, &va, &bytes) == 0, "oob=1 (stride=0) MUST be rejected");
  CHECK(xn_co_vsharp_range_ex(w, 1, &va, &bytes) == 0, "oob=1 stride=0 idxen_only=1 MUST be rejected");
  // Negative: oob == 2 (OOB_SELECT_DISABLED) rejected even with idxen_only=1.
  MK_VSHARP(w, bva, 16u, 64u, 2u, 0u, 0u);
  CHECK(xn_co_vsharp_range(w, &va, &bytes) == 0, "oob=2 MUST be rejected");
  CHECK(xn_co_vsharp_range_ex(w, 1, &va, &bytes) == 0, "oob=2 idxen_only=1 MUST be rejected");
  // Negative: oob == 3 with stride != 0 rejected even with idxen_only=1.
  MK_VSHARP(w, bva, 16u, 64u, 3u, 0u, 0u);
  CHECK(xn_co_vsharp_range(w, &va, &bytes) == 0, "oob=3 stride!=0 MUST be rejected");
  CHECK(xn_co_vsharp_range_ex(w, 1, &va, &bytes) == 0, "oob=3 stride!=0 idxen_only=1 MUST be rejected");
  // Negative: swizzle or add_tid rejected even with idxen_only=1.
  MK_VSHARP(w, bva, 16u, 64u, 0u, 1u, 0u);
  CHECK(xn_co_vsharp_range(w, &va, &bytes) == 0, "swizzle V# MUST be rejected");
  MK_VSHARP(w, bva, 16u, 64u, 1u, 1u, 0u);
  CHECK(xn_co_vsharp_range_ex(w, 1, &va, &bytes) == 0, "oob=1 swizzle idxen_only=1 MUST be rejected");
  MK_VSHARP(w, bva, 16u, 64u, 0u, 0u, 1u);
  CHECK(xn_co_vsharp_range(w, &va, &bytes) == 0, "add_tid V# MUST be rejected");
  MK_VSHARP(w, bva, 16u, 64u, 1u, 0u, 1u);
  CHECK(xn_co_vsharp_range_ex(w, 1, &va, &bytes) == 0, "oob=1 add_tid idxen_only=1 MUST be rejected");
#undef MK_VSHARP
}

// SharedLinear tex_*_all -> buf_*_all widening + producer p->a.alias check.
static void t_sl_and_p_alias(void) {
  const uint64_t RT = 0x1000, IN = 0x700000, OUT = 0x500000;
  // 1. Producer p->a.alias must fail with XN_CO_F_ALIAS even when c->alias == 0 and ranges are disjoint.
  {
    XnCoPass pa = pass_rt(RT, 0, 0, 0);
    pa.a.alias = 1u;
    XnCoU ua = u_of(&pa, 1);
    XnAcc c = cull(IN, IN + 0x1000, OUT, OUT + 0x1000);
    KEEP(xn_co_prove_ex(&ua, &c, 0), XN_CO_F_ALIAS, "producer p->a.alias must fail with XN_CO_F_ALIAS");
    KEEP(xn_co_prove_ex(&ua, &c, 1), XN_CO_F_ALIAS, "producer p->a.alias must fail with sl_active=1");
    if (!g_neg) {
      g_neg = XN_CO_NEG_P_ALIAS;
      CHECK(xn_co_prove_ex(&ua, &c, 0) == XN_CO_OK, "inline neg control: XN_CO_NEG_P_ALIAS exposes missing p->a.alias");
      g_neg = 0u;
    }
  }
  // 2. Producer tex_w_all (e.g. XN_STAGE_STORES_IMG / 1D UAV / >16 RT overflow) vs buffer-only consumer:
  //    sl_active=0 proves; sl_active=1 must fail RAW and WAW.
  {
    XnCoPass pt; memset(&pt, 0, sizeof pt);
    pt.tracked = 1u; pt.window = 1u;
    for (uint64_t k = 0; k < XN_CO_NTEX + 1u; k++) xn_acc_tex_w(&pt.a, 0x2000 + k);
    CHECK(pt.a.tex_w_all && !pt.a.buf_w_all, "overflow sets tex_w_all only");
    XnCoU ut = u_of(&pt, 1);
    XnAcc cr = cull(IN, IN + 0x1000, 0, 0);
    XnAcc cw; xn_acc_clear(&cw); xn_acc_buf_w(&cw, OUT, OUT + 0x1000);
    DROP(xn_co_prove_ex(&ut, &cr, 0), "control sl_active=0: tex_w_all P vs buf-read C proves");
    DROP(xn_co_prove_ex(&ut, &cw, 0), "control sl_active=0: tex_w_all P vs buf-write C proves");
    KEEP(xn_co_prove_ex(&ut, &cr, 1), XN_CO_F_INEXACT_P, "sl_active=1: tex_w_all P vs buf-read C fails RAW");
    KEEP(xn_co_prove_ex(&ut, &cw, 1), XN_CO_F_INEXACT_P, "sl_active=1: tex_w_all P vs buf-write C fails WAW");
    if (!g_neg) {
      g_neg = XN_CO_NEG_SL;
      CHECK(xn_co_prove_ex(&ut, &cr, 1) == XN_CO_OK, "inline neg control: XN_CO_NEG_SL exposes missing SL widening");
      g_neg = 0u;
    }
  }
  // 3. Producer tex_r_all (closed window) vs buffer-writing consumer: sl_active=0 proves; sl_active=1 fails WAR.
  {
    XnCoPass pt; memset(&pt, 0, sizeof pt);
    pt.tracked = 1u; pt.window = 0u;
    pt.a.tex_r_all = 1u;
    XnCoU ut = u_of(&pt, 1);
    XnAcc cw; xn_acc_clear(&cw); xn_acc_buf_w(&cw, OUT, OUT + 0x1000);
    DROP(xn_co_prove_ex(&ut, &cw, 0), "control sl_active=0: tex_r_all P vs buf-write C proves");
    KEEP(xn_co_prove_ex(&ut, &cw, 1), XN_CO_F_WAR, "sl_active=1: closed-window tex_r_all P vs buf-write C fails WAR");
  }
  // 4. Consumer tex_r_all / tex_w_all vs buffer-writing / buffer-reading producer + non-clock label:
  {
    XnCoPass pb; memset(&pb, 0, sizeof pb);
    pb.tracked = 1u; pb.window = 1u;
    xn_acc_buf_w(&pb.a, IN, IN + 0x1000);
    xn_acc_buf_r(&pb.a, OUT, OUT + 0x1000);
    XnCoU ub = u_of(&pb, 1);
    XnAcc ctr; xn_acc_clear(&ctr); ctr.tex_r_all = 1u;
    XnAcc ctw; xn_acc_clear(&ctw); ctw.tex_w_all = 1u;
    DROP(xn_co_prove_ex(&ub, &ctr, 0), "control sl_active=0: buf-write P vs tex_r_all C proves");
    DROP(xn_co_prove_ex(&ub, &ctw, 0), "control sl_active=0: buf P vs tex_w_all C proves");
    KEEP(xn_co_prove_ex(&ub, &ctr, 1), XN_CO_F_INEXACT_C, "sl_active=1: buf-write P vs tex_r_all C fails RAW");
    KEEP(xn_co_prove_ex(&ub, &ctw, 1), XN_CO_F_INEXACT_C, "sl_active=1: buf-write P vs tex_w_all C fails WAW");
    // Pure buffer-read P vs tex_w_all C (WAR):
    XnCoPass pbr; memset(&pbr, 0, sizeof pbr);
    pbr.tracked = 1u; pbr.window = 1u;
    xn_acc_buf_r(&pbr.a, OUT, OUT + 0x1000);
    XnCoU ubr = u_of(&pbr, 1);
    KEEP(xn_co_prove_ex(&ubr, &ctw, 1), XN_CO_F_INEXACT_C, "sl_active=1: buf-read P vs tex_w_all C fails WAR");
    // Non-clock label write vs tex_r_all / tex_w_all C:
    XnCoRange lr = {0x900000ull, 0x900008ull};
    DROP(xn_co_prove_label_ex(&lr, 1, &ctr, 0), "control sl_active=0: label vs tex_r_all C proves");
    KEEP(xn_co_prove_label_ex(&lr, 1, &ctr, 1), XN_CO_F_INEXACT_C, "sl_active=1: label vs tex_r_all C fails");
    KEEP(xn_co_prove_label_ex(&lr, 1, &ctw, 1), XN_CO_F_INEXACT_C, "sl_active=1: label vs tex_w_all C fails");
  }
  // 5. Full XnCo resolution with co.sl_active = 1 puts diverted render request back when tex_w_all meets buf consumer.
  {
    XnCoStats st; memset(&st, 0, sizeof st);
    XnCo co; xn_co_init(&co, 3u, RENDER, BLIT, &st);
    co.sl_active = 1u;
    XnCoPass pt; memset(&pt, 0, sizeof pt);
    pt.tracked = 1u; pt.window = 1u; pt.a.tex_w_all = 1u;
    xn_co_note_pass(&co, 1, &pt);
    uint64_t left = xn_co_route_guest(&co, 0, RENDER, RENDER, 0, 1);
    CHECK(left == 0ull && co.guest[0] == RENDER, "diverted render bits");
    XnAcc cr = cull(IN, IN + 0x1000, 0, 0);
    xn_co_op_begin(&co, &cr);
    XnCoAdd back = xn_co_resolve(&co, 0, RENDER, 1);
    CHECK(back.pend == RENDER && co.last_why == XN_CO_F_INEXACT_P,
          "xn_co_resolve with co.sl_active=1 restores render bits on tex_w_all vs buf read");
  }
}

// Validator-proven global_ro_proven for packed GLOBAL_HEAP CS dispatches in CULL_OVERLAP.
static void t_pack_global_ro(void) {
  const uint64_t RT = 0x1000, DS = 0x2000, ARGS = 0x900000, OUT = 0x500000;
  // 1. Predicate truth table: fail-closed unless (pack_ro_proven && !abi_may_write && split_on).
  CHECK(xn_co_global_may_write(0, 0, 1, 0, 1) == 0, "non-global never blocked");
  CHECK(xn_co_global_may_write(1, 0, 1, 0, 1) == 1, "pack_runs + global_ro_proven=0 MUST fail closed");
  CHECK(xn_co_global_may_write(1, 0, 1, 1, 1) == 0, "pack_runs + global_ro_proven=1 preserves GLOBAL_RO_PROVEN");
  CHECK(xn_co_global_may_write(1, 1, 1, 1, 1) == 1, "pack_runs + abi_may_write=1 still fails closed");
  CHECK(xn_co_global_may_write(1, 0, 1, 1, 0) == 1, "split_on=0 disables GLOBAL_HEAP split");
  CHECK(xn_co_global_may_write(1, 0, 0, 0, 1) == 0, "unpacked GLOBAL_RO_PROVEN allowed when split_on=1");

  // 2. Attachment-only render pass P (open window) vs packed GLOBAL_HEAP CS writing disjoint OUT buffer.
  XnCoPass p = pass_rt(RT, DS, ARGS, ARGS + 0x100);
  XnCoU u = u_of(&p, 1);

  // (a) global_ro_proven=0 -> all classes unbounded -> KEEP (XN_CO_F_INEXACT_C).
  XnAcc c_unv;
  xn_acc_clear(&c_unv);
  CHECK(xn_co_global_may_write(1, 0, 1, 0, 1) == 1, "unverified pack fails closed");
  xn_acc_set_all(&c_unv);
  KEEP(xn_co_prove(&u, &c_unv), XN_CO_F_INEXACT_C, "global_ro_proven=0 blocks CULL_OVERLAP");

  // (b) global_ro_proven=1, no global tex read -> buf_r_all=1, exact buf_w=OUT -> PROVES (DROP).
  XnAcc c_ro = cull(0, 0, OUT, OUT + 0x1000);
  CHECK(xn_co_global_may_write(1, 0, 1, 1, 1) == 0, "proven RO pack preserves exact writes");
  c_ro.buf_r_all = 1u;
  DROP(xn_co_prove(&u, &c_ro), "global_ro_proven=1 enables CULL_OVERLAP vs attachment-only P");

  // (c) global_ro_proven=1 WITH global_tex_read -> tex_r_all=1 conflicts with P's RT writes -> KEEP.
  XnAcc c_texr = c_ro;
  c_texr.tex_r_all = 1u;
  KEEP(xn_co_prove(&u, &c_texr), XN_CO_F_INEXACT_C, "global_tex_read still blocks against RT writes");

  // (d) global_ro_proven=1 against render pass P that has a UAV buffer write -> buf_r_all conflicts -> KEEP.
  XnCoPass pu = p;
  xn_acc_buf_w(&pu.a, 0x300000, 0x301000);
  XnCoU uu = u_of(&pu, 1);
  KEEP(xn_co_prove(&uu, &c_ro), XN_CO_F_INEXACT_C, "buf_r_all still blocks when P writes a buffer UAV");
}

// co_acc_dispatch() / co_acc_run() are called only when cull overlap work is pending.
static void t_lazy_gate(void) {
  XnCoStats st; memset(&st, 0, sizeof st);
  XnCo co; xn_co_init(&co, 3u, RENDER, BLIT, &st);
  // 1. Clean state: no pending requests -> xn_co_has_pending == 0.
  CHECK(xn_co_has_pending(&co) == 0, "clean XnCo has no pending requests");
  CHECK(xn_co_needs_dispatch_acc(&co, 0, 0ull) == 0, "direct dispatch with clean XnCo skips co_acc");
  CHECK(xn_co_needs_dispatch_acc(&co, 0, RENDER) == 0, "direct dispatch cannot divert impl even with render dirty");
  CHECK(xn_co_needs_dispatch_acc(&co, 1, 0ull) == 0, "indirect run with no render dirty skips co_acc");
  CHECK(xn_co_needs_dispatch_acc(&co, 1, BLIT) == 0, "indirect run with only Blit dirty skips co_acc");
  CHECK(xn_co_needs_dispatch_acc(&co, 1, RENDER) == 1, "indirect run with render dirty MUST collect co_acc");
  // 2. Every single pending field in XnCo triggers xn_co_has_pending() == 1 and xn_co_needs_dispatch_acc() == 1.
  uint64_t *const fields[6] = {&co.impl[0], &co.impl[1], &co.guest[0], &co.guest[1], &co.guest_sc, &co.lbl};
  for (int f = 0; f < 6; f++) {
    *fields[f] = RENDER;
    CHECK(xn_co_has_pending(&co) == 1, "field %d sets xn_co_has_pending", f);
    CHECK(xn_co_needs_dispatch_acc(&co, 0, 0ull) == 1, "field %d forces direct co_acc", f);
    CHECK(xn_co_needs_dispatch_acc(&co, 1, 0ull) == 1, "field %d forces indirect co_acc", f);
    *fields[f] = 0ull;
  }
  // 3. Skipping co_op_begin/end when !xn_co_needs_dispatch_acc leaves cur_valid == 0 and co_resolve / route_impl no-ops.
  XnCoPass p = pass_rt(0x1000, 0x2000, 0x900000, 0x900100);
  xn_co_note_pass(&co, 1, &p);
  CHECK(xn_co_needs_dispatch_acc(&co, 0, RENDER) == 0, "unwaited pass without diverted req skips direct co_acc");
  CHECK(co.cur_valid == 0u, "cur_valid stays 0 when skipped");
  XnCoAdd r0 = xn_co_resolve(&co, 0, RENDER, 1);
  CHECK(r0.pend == 0ull && r0.scoped == 0ull && st.resolved == 0ull, "co_resolve is a no-op with nothing pending");
  // Indirect run with render dirty DOES collect, diverts impl, resolves, and clears cur_valid.
  CHECK(xn_co_needs_dispatch_acc(&co, 1, RENDER) == 1, "indirect run with render dirty collects");
  XnAcc c = cull(0x700000, 0x701000, 0x500000, 0x501000);
  xn_co_op_begin(&co, &c);
  uint64_t left = xn_co_route_impl(&co, 0, RENDER, RENDER, 1);
  CHECK(left == 0ull && xn_co_has_pending(&co) == 1, "indirect impl diverted");
  XnCoAdd r1 = xn_co_resolve(&co, 0, RENDER, 1);
  CHECK(r1.pend == 0ull && st.proven == 1ull, "diverted impl proven");
  uint64_t pd, sd, pb;
  xn_co_op_end(&co, RENDER, RENDER, 1, &pd, &sd, &pb);
  CHECK(co.cur_valid == 0u && xn_co_has_pending(&co) == 0 && (pd | sd | pb) == 0ull,
        "op_end restores cur_valid=0 and empty pending");
}

// A result a guest request alone got does not stand for a one-shot implicit request that comes later in the same op.
static void t_one_shot(void) {
  XnCoStats st; memset(&st, 0, sizeof st);
  XnCo co; xn_co_init(&co, 3u, RENDER, BLIT, &st);
  XnCoPass p = pass_rt(0x1000, 0, 0, 0); p.tracked = 1u;
  xn_co_note_pass(&co, 1, &p);
  XnAcc c = cull(0x700000, 0x701000, 0x500000, 0x501000);
  xn_co_op_begin(&co, &c);
  (void)xn_co_route_guest(&co, 0, RENDER, RENDER, 0, 1);
  XnCoAdd r = xn_co_resolve(&co, 0, RENDER, 1);
  CHECK(r.pend == 0 && co.guest[0] == RENDER && co.res_seq[0] == co.op_seq && co.res_why[0] == XN_CO_OK, "guest request proven, sticky");
  (void)xn_co_route_impl(&co, 0, RENDER, RENDER, 1);
  CHECK(co.res_seq[0] != co.op_seq, "a new one-shot request drops the cached result (exec_bd_co.h blocks)");
  r = xn_co_resolve(&co, 0, RENDER, 1);
  CHECK(r.pend == 0 && co.impl[0] == 0 && co.res_seq[0] == co.op_seq, "the one-shot request is proven afresh");
}

static void run_all(void) {
  t_matrix();
  t_r4();
  t_tex_keys();
  t_r6();
  t_owed_per_queue();
  t_routing();
  t_label();
  t_cache();
  t_random();
  t_place();
  t_random_u();
  t_empty_identity();
  t_diag();
  t_vsharp_oob();
  t_sl_and_p_alias();
  t_pack_global_ro();
  t_lazy_gate();
  t_one_shot();
}

int main(int argc, char **argv) {
  if (argc > 1 && strcmp(argv[1], "--neg") == 0) {
    static const struct { uint32_t bit; const char *name; } negs[] = {
      {XN_CO_NEG_WAR, "WAR"}, {XN_CO_NEG_RAW, "RAW"}, {XN_CO_NEG_WAW, "WAW"},
      {XN_CO_NEG_LBL, "label-dst"}, {XN_CO_NEG_MERGE, "overflow-merge"}, {XN_CO_NEG_TEX, "tex-keys"},
    };
    uint32_t caught = 0, total = (uint32_t)(sizeof negs / sizeof negs[0]);
    g_quiet = 1;
    for (uint32_t k = 0; k < total; k++) {
      g_neg = negs[k].bit; g_viol = 0; g_fail = 0;
      run_all();
      int c = g_viol > 0;
      caught += (uint32_t)c;
      printf("neg %-15s violations=%u failed_checks=%u -> %s\n", negs[k].name, g_viol, g_fail, c ? "caught" : "MISSED");
    }
    if (caught == total) { printf("test_exec_cull_overlap --neg: NEG CONTROL DETECTED ALL %u/%u\n", caught, total); return 1; }
    printf("test_exec_cull_overlap --neg: NEG CONTROL MISSED %u/%u\n", total - caught, total);
    return 2;
  }
  if (argc > 1 && strcmp(argv[1], "--old") == 0) { g_neg = XN_CO_NEG_PLACE; t_place(); printf("test_exec_cull_overlap --old: %u of %u checks fail with the old rule\n", g_fail, g_checks); return g_fail ? 1 : 0; }
  run_all();
  if (g_viol) printf("test_exec_cull_overlap: %u soundness violations\n", g_viol);
  if (g_fail || g_viol) { printf("test_exec_cull_overlap: FAIL %u/%u checks\n", g_fail, g_checks); return 1; }
  printf("test_exec_cull_overlap: OK %u checks (modes 0..3, R2/R3/R4/R6/R8, 20000 random proofs, 4000 random U, R86-51 empty-side identity + inexact diagnosis)\n", g_checks);
  return 0;
}
