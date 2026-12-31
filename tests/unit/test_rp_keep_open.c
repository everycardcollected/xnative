// The rules for keeping a render pass open between command lists (XNATIVE_RP_KEEP_OPEN, src/exec/exec_rp_keep.h). K1: which pass can be kept (store
// actions, mode flags). K2: whether the next one has the same attachments (handles, level / slice / read-only, size, layers, Clear / DontCare loads,
// a discarded open attachment, passes without attachments). K3: which requests allow it (none, a producer other than rendering, ResourceState,
// render-only ones with and without stores, barriers on buffers against textures, aliased or unknown ranges, the rs_unk count across opens, clean
// waits and unknown producers). K4: the reasons for closing and their counters. Also the shapes of the game's G-buffer chain, and random sequences of
// events against a model that decides everything anew from the whole history. --neg: each run switches one check off (join, non-render producers,
// stores, texture barriers, K1 stores), and the model must catch it. Exits 1 printing "NEG CONTROL DETECTED ALL 5/5".
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t g_neg;
#define XN_RK_NEG g_neg
#include "exec_rp_keep.h"

// Metal-like stage bits (only "render vs not" matters to the model).
enum { VTX = 1u, FRAG = 2u, OBJ = 8u, MESH = 16u, RS = 1u << 26, DISP = 1u << 27, BLIT = 1u << 28 };
static const uint64_t RENDER = VTX | FRAG | OBJ | MESH;

static uint32_t g_fail, g_checks, g_viol;
static int g_quiet;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; if (!g_quiet) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } } while (0)

static XnRkStats g_st;

// The 6-RT + D32S8 G-buffer (1120x624), and a 2048x8192 D16 shadow atlas.
static XnRkPass gbuf(void) {
  XnRkPass p;
  memset(&p, 0, sizeof p);
  p.width = 1120; p.height = 624; p.layers = 1;
  for (uint32_t k = 0; k < 6; k++) p.tex[k] = 100 + k;
  p.tex[8] = 200; p.tex[9] = 200; // depth + stencil of one D32S8
  return p;
}
static XnRkPass shadow(void) {
  XnRkPass p;
  memset(&p, 0, sizeof p);
  p.width = 2048; p.height = 8192; p.layers = 1;
  p.tex[8] = 300;
  return p;
}
static XnRk opened(const XnRkPass *sig, int render_clean, int stores) {
  XnRk k;
  xn_rk_init(&k, &g_st);
  xn_rk_render_open(&k, render_clean);
  xn_rk_render_stores(&k, stores);
  CHECK(xn_rk_keepable(1, 1, XN_RK_OK) == XN_RK_OK, "a storing encoder is keepable");
  xn_rk_keep(&k, sig);
  return k;
}

// K2
static void t_join(void) {
  XnRkPass a = gbuf(), b = gbuf();
  CHECK(xn_rk_join(&a, &b) == XN_RK_OK, "same G-buffer joins");
  b = gbuf(); b.tex[3] = 999;
  CHECK(xn_rk_join(&a, &b) == XN_RK_W_INCOMPAT, "a different RT3 is incompatible");
  b = gbuf(); b.tex[5] = 0;
  CHECK(xn_rk_join(&a, &b) == XN_RK_W_INCOMPAT, "the 3-RT subset is a different attachment set");
  b = gbuf(); b.tex[6] = 106;
  CHECK(xn_rk_join(&a, &b) == XN_RK_W_INCOMPAT, "an extra RT is incompatible");
  b = gbuf(); b.level[2] = 1;
  CHECK(xn_rk_join(&a, &b) == XN_RK_W_INCOMPAT, "another level");
  b = gbuf(); b.slice[8] = 1;
  CHECK(xn_rk_join(&a, &b) == XN_RK_W_INCOMPAT, "another depth slice");
  b = gbuf(); b.ro[8] = 1;
  CHECK(xn_rk_join(&a, &b) == XN_RK_W_INCOMPAT, "read-only depth differs");
  b = gbuf(); b.width = 1121;
  CHECK(xn_rk_join(&a, &b) == XN_RK_W_INCOMPAT, "another width");
  b = gbuf(); b.layers = 2;
  CHECK(xn_rk_join(&a, &b) == XN_RK_W_INCOMPAT, "another layer count");
  b = gbuf(); b.load[0] = XN_RK_CLEAR;
  CHECK(xn_rk_join(&a, &b) == XN_RK_W_CLEAR, "a Clear load needs a new encoder");
  b = gbuf(); b.load[9] = XN_RK_DONTCARE;
  CHECK(xn_rk_join(&a, &b) == XN_RK_W_INCOMPAT, "a DontCare (discard) load is not a merge");
  XnRkPass ad = gbuf(); ad.discard[1] = 1;
  b = gbuf();
  CHECK(xn_rk_join(&ad, &b) == XN_RK_W_INCOMPAT, "a discarded open attachment cannot be continued");
  XnRkPass e0, e1;
  memset(&e0, 0, sizeof e0); memset(&e1, 0, sizeof e1);
  CHECK(xn_rk_join(&e0, &e1) == XN_RK_W_INCOMPAT, "attachment-less passes never join");
  XnRkPass s0 = shadow(), s1 = shadow();
  CHECK(xn_rk_join(&s0, &s1) == XN_RK_OK, "the shadow atlas joins");
  CHECK(xn_rk_join(&s0, &a) == XN_RK_W_INCOMPAT, "shadow vs G-buffer");
}

// K1
static void t_keepable(void) {
  CHECK(xn_rk_keepable(0, 1, XN_RK_OK) == XN_RK_W_OTHER, "off");
  CHECK(xn_rk_keepable(1, 1, XN_RK_W_QUERY) == XN_RK_W_QUERY, "a queried encoder");
  CHECK(xn_rk_keepable(1, 1, XN_RK_W_OTHER) == XN_RK_W_OTHER, "timed / profiled / 1D sync");
  CHECK(xn_rk_keepable(1, 0, XN_RK_OK) == XN_RK_W_INCOMPAT, "a DontCare store (no-write / dead-ahead / discard) is never kept");
  CHECK(xn_rk_keepable(1, 1, XN_RK_OK) == XN_RK_OK, "all stores");

  // XNATIVE_RP_KEEP_RO_DS: a depth-stencil that is read-only or not written.
  {
    uint16_t sdc = 0u, ldc = 0u;
    // (a) RO depth (k=8, store=DontCare, load=Load, no_write=1): allowed with ro_relax=1, refused with ro_relax=0.
    CHECK(xn_rk_att_store_ok(0, 0, 0, 1, 0, 0, 0, 8u, &sdc, &ldc) == 0 && sdc == 0u && ldc == 0u,
          "ro_relax=0 refuses DontCare depth");
    CHECK(xn_rk_att_store_ok(1, 0, 0, 1, 0, 0, 0, 8u, &sdc, &ldc) == 1 && sdc == (1u << 8) && ldc == 0u,
          "ro_relax=1 accepts RO Load+DontCare depth");
    // (b) Untested + unwritten stencil (k=9, store=DontCare, load=DontCare, no_write=1): sets both store_dc and load_dc.
    CHECK(xn_rk_att_store_ok(1, 0, 1, 1, 0, 0, 0, 9u, &sdc, &ldc) == 1 &&
          sdc == ((1u << 8) | (1u << 9)) && ldc == (1u << 9),
          "ro_relax=1 tracks load_dc_mask on DontCare+DontCare stencil");
    // (c) Must still refuse: writable depth that was written (!no_write), clear, discard, memoryless, or color (k<8).
    uint16_t tmp_s = 0u, tmp_l = 0u;
    CHECK(xn_rk_att_store_ok(1, 0, 0, 0, 0, 0, 0, 8u, &tmp_s, &tmp_l) == 0, "written DontCare depth refused");
    CHECK(xn_rk_att_store_ok(1, 0, 0, 1, 1, 0, 0, 8u, &tmp_s, &tmp_l) == 0, "cleared DontCare depth refused");
    CHECK(xn_rk_att_store_ok(1, 0, 0, 1, 0, 1, 0, 8u, &tmp_s, &tmp_l) == 0, "discarded DontCare depth refused");
    CHECK(xn_rk_att_store_ok(1, 0, 0, 1, 0, 0, 1, 8u, &tmp_s, &tmp_l) == 0, "memoryless DontCare depth refused");
    CHECK(xn_rk_att_store_ok(1, 0, 0, 1, 0, 0, 0, 0u, &tmp_s, &tmp_l) == 0, "DontCare color attachment refused");

    // (d) Joining compatible passes on kept RO-depth + untested-stencil encoder, and refusing write/test/clear conflicts.
    XnRkPass p1 = gbuf();
    p1.ro[8] = 1u;
    p1.store_dc_mask = sdc; // bits 8 and 9
    p1.load_dc_mask = ldc;  // bit 9
    XnRk k = opened(&p1, 1, 0);

    XnRkPass p2 = gbuf();
    p2.ro[8] = 1u;
    p2.write_mask = 0x3fu;       // writes color 0..5 only, not depth(8) or stencil(9)
    p2.read_mask = 0x3fu | (1u << 8); // tests depth(8), does not test stencil(9)
    CHECK(xn_rk_continue(&k, &p2, 0, 0, RENDER, 0, 0) == XN_RK_OK,
          "pass 2 reading RO depth without touching stencil joins");
    CHECK(k.sig.store_dc_mask == sdc && k.sig.load_dc_mask == ldc,
          "multi-pass join preserves open encoder store_dc_mask and load_dc_mask");

    // Pass 3 trying to write depth(8) or test stencil(9) or clear depth(8) must be refused.
    XnRkPass p3_wd = p2; p3_wd.write_mask |= (1u << 8);
    CHECK(xn_rk_join(&k.sig, &p3_wd) == XN_RK_W_INCOMPAT,
          "pass writing DontCare-store depth is refused");
    XnRkPass p3_rs = p2; p3_rs.read_mask |= (1u << 9);
    CHECK(xn_rk_join(&k.sig, &p3_rs) == XN_RK_W_INCOMPAT,
          "pass testing DontCare-load stencil is refused");
    XnRkPass p3_ws = p2; p3_ws.write_mask |= (1u << 9);
    CHECK(xn_rk_join(&k.sig, &p3_ws) == XN_RK_W_INCOMPAT,
          "pass writing DontCare-store stencil is refused");
    XnRkPass p3_cl = p2; p3_cl.load[8] = XN_RK_CLEAR;
    CHECK(xn_rk_join(&k.sig, &p3_cl) == XN_RK_W_CLEAR,
          "pass clearing RO depth is refused with W_CLEAR");
  }
}

// K3
static void t_requests(void) {
  XnRkPass g = gbuf();
  XnRk k = opened(&g, 1, 0);
  CHECK(k.rs_unk == 0u, "a clean open of a store-free pass");
  CHECK(xn_rk_requests(&k, 0, 0, RENDER, 0, 0) == XN_RK_OK, "no requests");
  CHECK(xn_rk_requests(&k, 0, 0, RENDER, 0, 1) == XN_RK_OK, "no requests, storing next part (no barrier asked)");
  CHECK(xn_rk_requests(&k, DISP, 0, RENDER, 0, 0) == XN_RK_W_BAR, "a compute producer for geometry");
  CHECK(xn_rk_requests(&k, 0, BLIT, RENDER, 0, 0) == XN_RK_W_BAR, "a blit producer for fragment");
  CHECK(xn_rk_requests(&k, RS, 0, RENDER, 0, 0) == XN_RK_W_BAR, "a ResourceState edge");
  CHECK(xn_rk_requests(&k, VTX | FRAG, DISP, RENDER, 0, 0) == XN_RK_W_BAR, "render + compute");
  CHECK(xn_rk_requests(&k, 0, 0, RENDER, 1, 0) == XN_RK_W_BAR, "need_rs");
  CHECK(xn_rk_requests(&k, VTX | FRAG | OBJ | MESH, FRAG, RENDER, 0, 0) == XN_RK_OK, "render-only, store-free: vacuous");
  CHECK(xn_rk_requests(&k, VTX, 0, RENDER, 0, 1) == XN_RK_W_BAR, "WAR: the next part stores");
  XnRk ks = opened(&g, 1, 1);
  CHECK(xn_rk_requests(&ks, VTX, 0, RENDER, 0, 0) == XN_RK_W_BAR, "RAW / WAW: the kept part stores");
  XnRk ku = opened(&g, 0, 0);
  CHECK(ku.rs_unk == 1u, "not clean: earlier render work is unknown");
  CHECK(xn_rk_requests(&ku, FRAG, 0, RENDER, 0, 0) == XN_RK_W_BAR, "unknown earlier render producers");
  CHECK(xn_rk_requests(&ku, 0, 0, RENDER, 0, 0) == XN_RK_OK, "... but nothing asked");
  // K3(c)
  XnRk kb = opened(&g, 1, 0);
  xn_rk_note_barrier_ex(&kb, 1, 1, 1, 0, 0ull, 0ull);
  CHECK(!kb.bar_nonbuf && xn_rk_requests(&kb, VTX | FRAG, 0, RENDER, 0, 0) == XN_RK_OK, "a buffer-only barrier (B7>7b)");
  xn_rk_note_barrier_ex(&kb, 0, 0, 0, 0, 0ull, 0ull);
  CHECK(!kb.bar_nonbuf, "a barrier into compute / copy only does not count");
  xn_rk_note_barrier_ex(&kb, 1, 1, 0, 0, 0ull, 0ull);
  CHECK(kb.bar_nonbuf && xn_rk_requests(&kb, VTX, 0, RENDER, 0, 0) == XN_RK_W_BAR, "an aliased / unknown range");
  CHECK(xn_rk_requests(&kb, 0, 0, RENDER, 0, 0) == XN_RK_W_BAR, "a texture-scope barrier fails even with nothing dirty");
  XnRk kt = opened(&g, 1, 0);
  xn_rk_note_barrier_ex(&kt, 1, 0, 1, 0, 0ull, 0ull);
  CHECK(kt.bar_nonbuf && xn_rk_requests(&kt, FRAG, 0, RENDER, 0, 0) == XN_RK_W_BAR, "a texture barrier (RT -> SRV)");
  XnRkPass n = gbuf();
  CHECK(xn_rk_continue(&kt, &n, 0, 0, RENDER, 0, 0) == XN_RK_W_BAR, "continue refuses it");
  xn_rk_closed(&kt, XN_RK_W_BAR);
  xn_rk_keep(&kt, &g);
  CHECK(!kt.bar_nonbuf, "a new kept encoder starts without barriers");
  XnRk kc;
  xn_rk_init(&kc, &g_st);
  xn_rk_note_barrier_ex(&kc, 1, 0, 0, 0, 0ull, 0ull);
  CHECK(!kc.bar_nonbuf, "no encoder kept: barriers are a fresh encoder's business");
  // rs_unk bookkeeping
  XnRk kr;
  xn_rk_init(&kr, &g_st);
  CHECK(kr.rs_unk == 1u, "init: unknown");
  xn_rk_render_open(&kr, 1); xn_rk_render_stores(&kr, 0);
  CHECK(kr.rs_unk == 0u, "clean + store-free");
  xn_rk_render_open(&kr, 0); xn_rk_render_stores(&kr, 0);
  CHECK(kr.rs_unk == 0u, "not clean, but every render producer since the clean wait is store-free");
  xn_rk_render_open(&kr, 0); xn_rk_render_stores(&kr, 1);
  CHECK(kr.rs_unk == 1u, "a storing pass");
  xn_rk_render_open(&kr, 0); xn_rk_render_stores(&kr, 0);
  CHECK(kr.rs_unk == 1u, "a storing pass stays dirty until a clean wait");
  xn_rk_render_open(&kr, 1); xn_rk_render_stores(&kr, 0);
  CHECK(kr.rs_unk == 0u, "the clean wait forgets it");
  xn_rk_render_unknown(&kr);
  CHECK(kr.rs_unk == 1u, "a ticket start / cross-queue edge / deferred clear / xnative encoder");
}

static void t_chains(void) {
  memset(&g_st, 0, sizeof g_st);
  XnRkPass g = gbuf();
  // 591 draws, clean after the render wait of the one before, are kept open; then 66 draws without indirect arguments: the requests are render-only
  // (the barrier's {G,P,C} after-stages hit the kept pass).
  XnRk k = opened(&g, 1, 0);
  xn_rk_note_barrier_ex(&k, 1, 1, 1, 0, 0ull, 0ull);
  XnRkPass n = gbuf(); n.load[5] = XN_RK_LOAD;
  CHECK(xn_rk_continue(&k, &n, VTX | FRAG | OBJ | MESH, FRAG, RENDER, 0, 0) == XN_RK_OK, "t31849 66-draw chunk continues");
  xn_rk_render_stores(&k, 0);
  CHECK(g_st.kept == 1 && g_st.vacuous == 1, "kept + vacuous counted");
  // The next stream opens with a chain of culling dispatches: the work closes the pass.
  xn_rk_closed(&k, XN_RK_W_WORK);
  CHECK(!k.open && g_st.closed[XN_RK_W_WORK] == 1, "work closes");
  // 8 draws, then a label: a label is work and closes before the pass.
  k = opened(&g, 1, 0);
  xn_rk_note_barrier_ex(&k, 1, 1, 1, 0, 0ull, 0ull);
  xn_rk_closed(&k, XN_RK_W_LABEL);
  CHECK(xn_rk_continue(&k, &n, 0, 0, RENDER, 0, 0) == XN_RK_W_OTHER, "nothing kept after the label");
  CHECK(g_st.closed[XN_RK_W_LABEL] == 1, "label reason");
  // A G-buffer chunk whose draws store UAVs (stores_memory) cannot absorb a render-render request.
  k = opened(&g, 1, 0);
  xn_rk_note_barrier_ex(&k, 1, 1, 1, 0, 0ull, 0ull);
  CHECK(xn_rk_continue(&k, &n, VTX, 0, RENDER, 0, 1) == XN_RK_W_BAR, "storing next part");
  // The 6-RT -> 3-RT switch (t31849 op=15) is an attachment change.
  XnRkPass three = gbuf(); three.tex[3] = three.tex[4] = three.tex[5] = 0;
  CHECK(xn_rk_continue(&k, &three, 0, 0, RENDER, 0, 0) == XN_RK_W_INCOMPAT, "6-RT -> 3-RT");
  // The shadow atlas chain (t31858): the same model on a depth-only pass.
  XnRkPass s = shadow();
  XnRk ks = opened(&s, 1, 0);
  xn_rk_note_barrier_ex(&ks, 1, 1, 1, 0, 0ull, 0ull);
  CHECK(xn_rk_continue(&ks, &s, VTX | MESH, 0, RENDER, 0, 0) == XN_RK_OK, "shadow atlas continues (if no clamp / cull between)");
  // An indirect next part reads args a compute pass wrote before the kept encoder (Dispatch still dirty): close.
  CHECK(xn_rk_continue(&ks, &s, DISP | VTX, 0, RENDER, 0, 0) == XN_RK_W_BAR, "args from an unwaited dispatch");
}

// randomized event sequences against a history oracle
static uint64_t g_rng = 0x9e3779b97f4a7c15ull;
static uint64_t rnd(void) { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17; return g_rng; }

typedef struct {
  // history since the last clean wait: did any render producer store outside its attachments / was any unknown
  int hist_store, hist_unknown;
  // barriers into {G, P} since the kept encoder opened
  int bars_bad;
  int open, store_ok;
  XnRkPass sig;
} Oracle;

static void t_random(void) {
  for (int seq = 0; seq < 3000; seq++) {
    XnRk k;
    xn_rk_init(&k, &g_st);
    Oracle o;
    memset(&o, 0, sizeof o);
    o.hist_unknown = 1;
    XnRkPass base = (rnd() & 1) ? gbuf() : shadow();
    for (int step = 0; step < 40; step++) {
      uint32_t ev = (uint32_t)(rnd() % 6);
      if (ev == 0 && !k.open) {             // render() opens an encoder (and may keep it)
        int clean = (int)(rnd() % 3 == 0), stores = (int)(rnd() % 4 == 0), store_ok = (int)(rnd() % 5 != 0);
        xn_rk_render_open(&k, clean);
        xn_rk_render_stores(&k, stores);
        if (clean) { o.hist_store = 0; o.hist_unknown = 0; }
        o.hist_store |= stores;
        if (xn_rk_keepable(1, store_ok, XN_RK_OK) == XN_RK_OK) {
          if (!store_ok) g_viol++;          // K1: a DontCare store kept
          xn_rk_keep(&k, &base);
          o.open = 1; o.bars_bad = 0; o.sig = base;
        }
      } else if (ev == 1) {                 // a guest barrier
        int into = (int)(rnd() & 1), buf = (int)(rnd() % 4 != 0), rok = (int)(rnd() % 5 != 0);
        xn_rk_note_barrier_ex(&k, into, buf, rok, 0, 0ull, 0ull);
        if (o.open && into && (!buf || !rok)) o.bars_bad = 1;
      } else if (ev == 2) {                 // an unknown render producer
        xn_rk_render_unknown(&k);
        o.hist_unknown = 1;
      } else if (ev == 3 && k.open) {       // a close
        uint32_t why = 1u + (uint32_t)(rnd() % (XN_RK_W_N - 1u));
        xn_rk_closed(&k, why);
        o.open = 0;
      } else {                              // the next pass tries to continue
        XnRkPass n = o.open ? o.sig : base;
        uint32_t mut = (uint32_t)(rnd() % 8);
        if (mut == 0) n.tex[rnd() % 10] ^= 1u;
        else if (mut == 1) n.level[8] = 1;
        else if (mut == 2) n.load[rnd() % 10] = (uint8_t)(1 + rnd() % 2);
        uint64_t ga = 0, fa = 0;
        uint32_t rq = (uint32_t)(rnd() % 6);
        if (rq == 1) ga = VTX | FRAG;
        else if (rq == 2) fa = FRAG;
        else if (rq == 3) ga = DISP;
        else if (rq == 4) { ga = VTX; fa = BLIT; }
        else if (rq == 5) ga = RS;
        int need_rs = (int)(rnd() % 10 == 0), ns = (int)(rnd() % 4 == 0);
        uint32_t r = xn_rk_continue(&k, &n, ga, fa, RENDER, need_rs, ns);
        if (r == XN_RK_OK) {
          // The oracle, from the history: same attachments, Load everywhere, and the requests order nothing.
          int same = 1, any = 0;
          for (int i = 0; i < 10; i++) {
            if (n.tex[i] != o.sig.tex[i]) same = 0;
            if (!o.sig.tex[i]) continue;
            any = 1;
            if (n.level[i] != o.sig.level[i] || n.slice[i] != o.sig.slice[i] || n.ro[i] != o.sig.ro[i] ||
                n.load[i] != XN_RK_LOAD || o.sig.discard[i]) same = 0;
          }
          int safe = o.open && same && any && !need_rs && !o.bars_bad;
          uint64_t req = ga | fa;
          if (req & ~RENDER) safe = 0;
          if (req && (o.hist_store || o.hist_unknown || ns)) safe = 0;
          if (!safe) g_viol++;
          xn_rk_render_stores(&k, ns);
          o.hist_store |= ns;
          o.sig = n;
        }
      }
    }
  }
  CHECK(g_st.kept > 0, "the random sequences continue sometimes (kept=%llu)", (unsigned long long)g_st.kept);
}

static void t_env_default(void) {
  // XNATIVE_RP_KEEP_OPEN is 0 (off) by default; "1" turns it on.
  CHECK(xn_rk_env_enabled(NULL) == 0, "unset XNATIVE_RP_KEEP_OPEN defaults to 0");
  CHECK(xn_rk_env_enabled("") == 0, "empty XNATIVE_RP_KEEP_OPEN defaults to 0");
  CHECK(xn_rk_env_enabled("0") == 0, "explicit 0 stays 0");
  CHECK(xn_rk_env_enabled("1") == 1, "explicit 1 opts in");
}

static void t_defer_labels(void) {
  // A label (EXEC_OP_LABEL, no clock) can be put off across a render encoder that is kept open.
  memset(&g_st, 0, sizeof g_st);
  XnRkPass g = gbuf();
  XnRkPass n = gbuf();

  // 1. A WriteValueX of its own on the queue (queue_only=1) between pieces of the G-buffer: put off; the next pass, without stores and with indirect
  // arguments elsewhere, joins without closing.
  XnRk k = opened(&g, 1, 0);
  CHECK(xn_rk_defer_label(&k, 0x800010000ull, 0x800010008ull, /*queue_only=*/1) == 1, "queue label deferred");
  CHECK(k.n_defer_labels == 1u && g_st.deferred_labels == 1u, "deferred label counted");
  const uint64_t disj_br[1][2] = {{0x800020000ull, 0x800020014ull}};
  CHECK(xn_rk_label_conflict(&k, /*next_stores=*/0, /*next_buf_r_all=*/1, disj_br, 1u) == 0,
        "standalone queue label does not conflict with disjoint store-free pass");
  // Disjoint non-copy BUFFER_ONLY barrier into render preserves deferred label.
  xn_rk_note_barrier_ex(&k, 1, 1, 1, /*after_copy=*/0, 0x800030000ull, 0x800040000ull);
  CHECK(k.label_bar == 0u && xn_rk_continue(&k, &n, VTX | FRAG, 0, RENDER, 0, 0) == XN_RK_OK,
        "G-buffer continues across standalone queue label + disjoint buffer barrier");
  // Closing flushes deferred labels cleanly and resets state.
  xn_rk_closed(&k, XN_RK_W_WORK);
  CHECK(k.n_defer_labels == 0u && k.label_bar == 0u && g_st.deferred_label_flushes == 1u,
        "close resets deferred labels and counts flush");

  // 2. Fault A: the next pass writes guest buffers (next_stores=1, write after write) -> must conflict.
  k = opened(&g, 1, 0);
  CHECK(xn_rk_defer_label(&k, 0x800010000ull, 0x800010008ull, 1) == 1, "defer label A");
  CHECK(xn_rk_label_conflict(&k, /*next_stores=*/1, 0, NULL, 0u) == 1, "WAW: storing next pass must flush label");

  // 3. Fault B: the next pass's indirect arguments or index buffer lie over the label's address (read after write) -> must conflict.
  const uint64_t hit_br[1][2] = {{0x800010004ull, 0x800010018ull}};
  CHECK(xn_rk_label_conflict(&k, 0, 0, hit_br, 1u) == 1, "RAW: overlapping indirect args must flush label");

  // 4. Fault C: a WriteBufferImmediate in the stream (queue_only=0) before a bindless pass (buf_r_all=1) -> must conflict.
  k = opened(&g, 1, 0);
  CHECK(xn_rk_defer_label(&k, 0x800010000ull, 0x800010008ull, /*queue_only=*/0) == 1, "defer in-stream label");
  CHECK(xn_rk_label_conflict(&k, 0, /*next_buf_r_all=*/1, disj_br, 1u) == 1,
        "in-stream label conflicts with bindless buf_r_all=1 pass");
  CHECK(xn_rk_label_conflict(&k, 0, /*next_buf_r_all=*/0, disj_br, 1u) == 0,
        "in-stream label is safe against exact disjoint pass");

  // 5. Fault D: a COPY -> {G, P} barrier, or one on an overlapping buffer, sets label_bar -> must flush.
  k = opened(&g, 1, 0);
  CHECK(xn_rk_defer_label(&k, 0x800010000ull, 0x800010008ull, 1) == 1, "defer label D1");
  xn_rk_note_barrier_ex(&k, 1, 1, 1, /*after_copy=*/1, 0x800030000ull, 0x800040000ull);
  CHECK(k.label_bar == 1u && xn_rk_label_conflict(&k, 0, 0, NULL, 0u) == 1 &&
        xn_rk_requests(&k, 0, 0, RENDER, 0, 0) == XN_RK_W_LABEL,
        "COPY -> render barrier forces deferred label flush");

  k = opened(&g, 1, 0);
  CHECK(xn_rk_defer_label(&k, 0x800010000ull, 0x800010008ull, 1) == 1, "defer label D2");
  xn_rk_note_barrier_ex(&k, 1, 1, 1, /*after_copy=*/0, 0x800010000ull, 0x800020000ull);
  CHECK(k.label_bar == 1u && xn_rk_requests(&k, 0, 0, RENDER, 0, 0) == XN_RK_W_LABEL,
        "overlapping buffer barrier forces deferred label flush");

  // 6. Fault E: more labels than XN_RK_MAX_DEFER_LABELS -> refused.
  k = opened(&g, 1, 0);
  for (uint32_t i = 0u; i < XN_RK_MAX_DEFER_LABELS; i++) {
    CHECK(xn_rk_defer_label(&k, 0x800010000ull + i * 8ull, 0x800010008ull + i * 8ull, 1) == 1, "fill label slot");
  }
  CHECK(xn_rk_defer_label(&k, 0x800020000ull, 0x800020008ull, 1) == 0, "overflow label refused");
}

static void run_all(void) {
  t_env_default();
  t_join();
  t_keepable();
  t_requests();
  t_chains();
  t_defer_labels();
  t_random();
}

int main(int argc, char **argv) {
  if (argc > 1 && strcmp(argv[1], "--neg") == 0) {
    static const struct { uint32_t bit; const char *name; } negs[] = {
      {XN_RK_NEG_JOIN, "join"}, {XN_RK_NEG_NONRENDER, "non-render"}, {XN_RK_NEG_STORES, "stores"},
      {XN_RK_NEG_BAR, "texture-barrier"}, {XN_RK_NEG_STORE_OK, "K1-store"}, {XN_RK_NEG_RO_WRITE, "K1-ro-write"},
    };
    uint32_t caught = 0, total = (uint32_t)(sizeof negs / sizeof negs[0]);
    g_quiet = 1;
    for (uint32_t k = 0; k < total; k++) {
      g_neg = negs[k].bit; g_viol = 0; g_fail = 0;
      run_all();
      int c = g_viol > 0 || g_fail > 0;
      caught += (uint32_t)c;
      printf("neg %-16s violations=%u failed_checks=%u -> %s\n", negs[k].name, g_viol, g_fail, c ? "caught" : "MISSED");
    }
    if (caught == total) { printf("test_rp_keep_open --neg: NEG CONTROL DETECTED ALL %u/%u\n", caught, total); return 1; }
    printf("test_rp_keep_open --neg: NEG CONTROL MISSED %u/%u\n", total - caught, total);
    return 2;
  }
  run_all();
  if (g_viol) printf("test_rp_keep_open: %u soundness violations\n", g_viol);
  if (g_fail || g_viol) { printf("test_rp_keep_open: FAIL %u/%u checks\n", g_fail, g_checks); return 1; }
  printf("test_rp_keep_open: OK %u checks (K1-K4, G-buffer / shadow chains, 3000 random sequences, kept=%llu)\n", g_checks,
         (unsigned long long)g_st.kept);
  return 0;
}
