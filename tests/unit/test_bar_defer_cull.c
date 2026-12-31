// XNATIVE_BAR_DEFER (exec_bar_defer.h) and XNATIVE_CULL_OVERLAP (exec_cull_ovl.h) together, through exec_bd_co.h. A model of the engine drives both
// headers as exec_metal.m does: barriers, dispatches, labels (diverted in modes 1 and 3), render passes, jobs, kernels, cross-queue syncs and
// indirect runs. Every op is logged with its stage, encoder and physical accesses, and so is every edge the game asks for and every barrier the
// engine makes. The check: the closure of the game's edges against the closure of the hardware barriers. A barrier at position p in encoder E puts
// the earlier ops of its after-stages (an encoder barrier: E's own; a queue barrier: those of every earlier encoder) before all later ops of its
// before-stages, which is exec_metal.m's model of dirty bits. A violation is a pair of ops that touch the same memory, ordered by the game and not by
// the hardware. Directed cases, every blocker of the gate, all cull modes, and random sequences over every (co, bd) mode. --neg takes out
// one duty at a time (a RAW, WAW or WAR test, putting back a failed render or label proof, encDirtyForDisp in the label proof, the waits a skipped
// consumer hands on); each must give a violation. Exits 1 printing "NEG CONTROL DETECTED ALL 7/7".
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t g_bd_neg;
#define XN_BD_NEG g_bd_neg
#include "exec_bd_co.h"

static uint32_t g_fail, g_checks, g_viol;
static int g_quiet;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; if (!g_quiet) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } } while (0)

// Model-level negative controls (engine bugs the oracle must catch).
enum { NEG_RENDER_DROP = 1u, NEG_LABEL_DROP = 2u, NEG_LBL_PREV = 4u, NEG_CHAIN = 8u };
static uint32_t g_model_neg;

// stages (Dispatch-side model of exec_metal.m's MTLStages)
enum { S_GEOM = 1u, S_FRAG = 2u, S_R = 3u, S_D = 4u, S_B = 8u, S_ALL = 15u };

// physical access log
#define PMAX 24
typedef struct { uint64_t lo, hi; int w; } PR;
typedef struct { uint64_t key; int w; } PT;
typedef struct {
  uint32_t stage, enc;
  int all;   // unknown accesses (jobs / xnative kernel): conflicts with anything
  PR pr[PMAX]; int npr;
  PT pt[PMAX]; int npt;
} Ev;
// One op's accesses: what cull overlap sees (co), what compute deferral sees (bd), the physical truth (ev).
typedef struct { XnAcc co; XnBdAcc bd; Ev ev; } Acc;
static void acc_clear(Acc *a) { memset(a, 0, sizeof *a); xn_acc_clear(&a->co); xn_bd_acc_clear(&a->bd); }
static void acc_buf(Acc *a, uint64_t lo, uint64_t hi, int w) {
  xn_acc_buf_r(&a->co, lo, hi); xn_bd_acc_buf_r(&a->bd, lo, hi);
  if (w) { xn_acc_buf_w(&a->co, lo, hi); xn_bd_acc_buf_w(&a->bd, lo, hi); }
  if (a->ev.npr < PMAX) a->ev.pr[a->ev.npr++] = (PR){lo, hi, w};
}
// A texture key whose storage is physically phys (an aliasing texture: only an alias barrier tells the engine).
static void acc_tex_phys(Acc *a, uint64_t key, uint64_t phys, int w) {
  xn_acc_tex_r(&a->co, key); xn_bd_acc_tex_r(&a->bd, key);
  if (w) { xn_acc_tex_w(&a->co, key); xn_bd_acc_tex_w(&a->bd, key); }
  if (a->ev.npt < PMAX) a->ev.pt[a->ev.npt++] = (PT){phys, w};
}
static void acc_tex(Acc *a, uint64_t key, int w) { acc_tex_phys(a, key, key, w); }
// Pure writes (no read of the same bytes): WAW must stand on its own (a writable view is otherwise RMW: WAR fires first).
static void acc_buf_wonly(Acc *a, uint64_t lo, uint64_t hi) {
  xn_acc_buf_w(&a->co, lo, hi); xn_bd_acc_buf_w(&a->bd, lo, hi);
  if (a->ev.npr < PMAX) a->ev.pr[a->ev.npr++] = (PR){lo, hi, 1};
}

// the combined engine
#define EVMAX 256
#define HBMAX 1024
#define GBMAX 1024
enum { HB_ENC = 0, HB_QUEUE = 1 };
typedef struct { uint32_t pos, enc, scope, s, t; } HwB;   // before op pos, in encoder enc
// A guest edge before op pos: stages a -> stages b. only: op pos alone is ordered; direct: not transitive (see oracle).
typedef struct { uint32_t pos, a, b, only, direct; } GB;
typedef struct {
  int bd_mode;
  uint32_t co_mode;
  XnCo co; XnCoStats cost; XnBdState bd;
  uint64_t pend, prev, enc;   // pendingForDisp / prevDirtyForDisp / encDirtyForDisp
  uint64_t pendR;             // pendingForGeom | pendingForFrag (render consumers' requests)
  int w, want, xa_disp, in_works, prev_other;
  uint32_t enc_id;
  int bdOn, bdReq, bdHeld;
  Ev ev[EVMAX]; int nev;
  HwB hb[HBMAX]; int nhb;
  GB gb[GBMAX]; int ngb;
  int overflow;
} CE;
static CE g_e, g_e2;

static void ce_init(CE *e, uint32_t co_mode, int bd_mode) {
  memset(e, 0, sizeof *e);
  e->co_mode = co_mode; e->bd_mode = bd_mode;
  xn_co_init(&e->co, co_mode, S_R, S_B, &e->cost);
  xn_bd_reset(&e->bd);
}
static void hw(CE *e, uint32_t scope, uint64_t s, uint64_t t) {
  if (!s) return;
  if (e->nhb < HBMAX) e->hb[e->nhb++] = (HwB){(uint32_t)e->nev, e->enc_id, scope, (uint32_t)s, (uint32_t)t};
  else e->overflow = 1;
}
static void guest_ex(CE *e, uint32_t a, uint32_t b, uint32_t only, uint32_t direct) {
  if (e->ngb < GBMAX) e->gb[e->ngb++] = (GB){(uint32_t)e->nev, a, b, only, direct};
  else e->overflow = 1;
}
static void guest(CE *e, uint32_t a, uint32_t b) { guest_ex(e, a, b, 0u, 0u); }
static void logev(CE *e, uint32_t stage, const Ev *v, int all) {
  if (e->nev >= EVMAX) { e->overflow = 1; return; }
  Ev *x = &e->ev[e->nev++];
  if (v) *x = *v; else memset(x, 0, sizeof *x);
  x->stage = stage; x->enc = e->enc_id; x->all = all;
}
static int bd_eff(const CE *e) { return e->bd_mode == XN_BD_MODE_SHADOW ? XN_BD_MODE_ALL : e->bd_mode; }

// co_resolve (Dispatch side): put back what fails (model controls drop parts of it).
static void co_resolve_d(CE *e) {
  XnCo *co = &e->co;
  if (!e->co_mode || !(co->impl[0] | co->guest[0] | co->guest_sc | co->lbl)) return;
  const uint64_t dirty = (g_model_neg & NEG_LBL_PREV) ? e->prev : (e->prev | e->enc);
  XnCoAdd r = xn_co_resolve(co, 0, dirty, 1);
  uint64_t back = r.pend | r.scoped;
  if (g_model_neg & NEG_RENDER_DROP) back &= ~(uint64_t)S_R;
  if (g_model_neg & NEG_LABEL_DROP) back &= ~(uint64_t)S_B;
  e->pend |= back;
}
static void co_fold_m(CE *e) {
  if (!e->co_mode) return;
  uint64_t pd, sd, pb;
  xn_co_fold(&e->co, &pd, &sd, &pb);
  e->pend |= pd | sd;
  if ((pd | sd | pb) && e->bd_mode) xn_bd_on_untracked(&e->bd);
}
// works(): a run of stream ops (render passes end it).
static void works_begin(CE *e) {
  if (e->in_works) return;
  e->in_works = 1; e->prev_other = 0;
  if (e->bd_mode) {
    e->bdOn = 1;
    xn_bd_on_untracked(&e->bd);
  }
}
static void works_end(CE *e) {
  if (!e->in_works) return;
  if (e->bd_mode && e->prev_other) xn_bd_on_untracked(&e->bd);
  e->bdOn = 0; e->in_works = 0;
}
// works()' per-op prologue: a non-dispatch op's work and requests are untracked from the next op on.
static void op_prologue(CE *e, int is_dispatch) {
  works_begin(e);
  if (e->bd_mode) {
    if (e->prev_other) xn_bd_on_untracked(&e->bd);
    e->prev_other = !is_dispatch;
  }
}
// The encoder end (shut).
static void shut(CE *e) {
  if (!e->w) return;
  if (e->bd_mode) xn_bd_on_shut(&e->bd);
  e->prev |= e->enc; e->enc = 0; e->w = 0; e->want = 0;
}
// work(): open the compute encoder (first_work serves the earlier encoders' requests).
static void work_open(CE *e) {
  if (e->w) return;
  e->enc_id++; e->w = 1;
  co_resolve_d(e);
  const uint64_t q = e->pend & e->prev;
  if (q) {
    hw(e, HB_QUEUE, q, S_D | S_B);
    e->prev &= ~q;
    e->pend &= ~q;
    xn_co_to_draw_done(&e->co, 0, q); xn_co_to_draw_done(&e->co, 1, q);
  }
  e->enc = 0; e->want = 0;
  if (e->bd_mode) xn_bd_reset(&e->bd);
}
// bd_title_stage (exec_metal.m) with the gate of exec_bd_co.h.
static uint64_t title_stage(CE *e, uint64_t enc_d, int emitted_w, int ind, int *keep) {
  XnBdState *st = &e->bd;
  const int shadow = e->bd_mode == XN_BD_MODE_SHADOW;
  const int shape = enc_d == S_D && !emitted_w;
  const int vpend = shadow && st->ndef && !enc_d && !emitted_w;
  e->bdReq = 0;
  if (!shape && !vpend) {
    if (st->active && (enc_d & S_D)) xn_bd_count_flush(st, XN_BD_F_SHAPE);
    return enc_d;
  }
  uint32_t r = XN_BD_OK;
  if (e->co_mode) {
    const uint64_t dd = e->prev | e->enc;
    const uint32_t cb = xn_bdco_block(&e->co, e->pend & dd, S_D, dd, e->xa_disp);
    if (cb) { r = XN_BD_F_CULL; st->stats.cull_blk[cb]++; }
  }
  if (r == XN_BD_OK) r = xn_bd_pre_reason(st, ind, bd_eff(e));
  if (r != XN_BD_OK) {
    xn_bd_count_pre_flush(st, r);
    if (vpend) xn_bd_on_hw_barrier(st, 0u);
    return enc_d;
  }
  e->bdReq = 1;
  if (shadow) { if (shape) *keep = 1; return enc_d; }
  e->bdHeld = 1;
  return 0;
}
// need_stage. title: a title dispatch (1 direct, 2 indirect), 0 another caller.
static void need_stage(CE *e, uint32_t stage, int title) {
  const int want_disp = (stage & S_D) != 0;
  if (e->co_mode && e->w && want_disp) co_resolve_d(e);
  const int was_open = e->w;
  work_open(e);
  int emitted_w = 0;
  if (was_open && want_disp) {
    const uint64_t prev_d = e->pend & e->prev;
    if (prev_d) {
      hw(e, HB_QUEUE, prev_d, S_D);
      e->prev &= ~prev_d;
      e->pend &= ~(prev_d & ~e->enc);
      xn_co_to_draw_done(&e->co, 0, prev_d);
    }
  }
  if (e->want) {
    if (e->enc) {
      hw(e, HB_ENC, e->enc, S_D | S_B);
      e->pend &= ~(e->enc & ~e->prev);
      e->enc = 0; emitted_w = 1;
    }
    e->want = 0;
  }
  uint64_t enc_d = want_disp ? (e->pend & e->enc) : 0;
  int keep = 0;
  if (title && e->bdOn) enc_d = title_stage(e, enc_d, emitted_w, title == 2, &keep);
  if (enc_d) { hw(e, HB_ENC, enc_d, S_D); e->enc &= ~enc_d; e->pend &= ~enc_d; }
  if (want_disp) e->pend &= (e->prev | e->enc);
  if (!e->pend) e->xa_disp = 0;   // bar_vis_settle
  if (e->bd_mode) {
    XnBdState *st = &e->bd;
    if (!(title && e->bdOn) && want_disp && st->ndef) { st->stats.flushed_non_cs++; xn_bd_on_hw_barrier(st, 1u); }
    if (!keep && !(e->enc & S_D)) xn_bd_on_hw_barrier(st, 0u);
    if (!(title && e->bdOn)) xn_bd_on_untracked(st);
  }
  e->enc |= stage;
}

// guest ops
// note_barrier: a guest barrier after stages a, before stages b (alias: an aliasing / explicit alias barrier).
static void op_barrier(CE *e, uint32_t a, uint32_t b, int alias) {
  works_begin(e);
  guest(e, a, b);
  if (e->co_mode) {
    if (alias) co_fold_m(e);
    xn_co_note_barrier(&e->co, (a & S_R) != 0, (b & S_D) != 0);
  }
  const uint64_t chain = e->co_mode && !(g_model_neg & NEG_CHAIN) ? xn_co_chain(&e->co, (a & S_D) != 0, (a & S_B) != 0) : 0ull;
  if ((b & S_R) && e->co_mode && !(g_model_neg & NEG_CHAIN)) xn_co_note_to_draw(&e->co, a);
  if (b & S_R) { e->pendR |= a | chain; if (chain) xn_co_note_chain(&e->co, 2u); }
  if (b & S_D) {
    if (alias) e->xa_disp = 1;
    uint64_t md = (a | chain) & (e->prev | e->enc);
    if (chain & e->prev) xn_co_note_chain(&e->co, 0u);
    if (md && e->co_mode && !alias) md = xn_co_route_guest(&e->co, 0, md, e->prev, 0, 1);
    if (md) {
      e->pend |= md;
      if ((md & S_D) && e->bd_mode) xn_bd_on_guest_barrier(&e->bd, alias);
    }
  }
}
// A direct title dispatch. Returns 1 when its encoder barrier was deferred.
static int op_dispatch(CE *e, const Acc *a) {
  op_prologue(e, 1);
  // As works() in exec_metal.m: xn_co_needs_dispatch_acc decides whether the accesses are needed.
  const int co_on = e->co_mode && xn_co_needs_dispatch_acc(&e->co, 0, e->prev);
  if (co_on) xn_co_op_begin(&e->co, &a->co);
  e->bdHeld = e->bdReq = 0;
  need_stage(e, S_D, 1);
  int deferred = 0;
  if (e->bdOn && e->bd_mode) {
    if (e->bdReq) {
      const uint32_t r = xn_bd_decide(&e->bd, &a->bd, 0, bd_eff(e));
      if (r != XN_BD_OK) {
        if (e->bdHeld) {
          if ((e->pend & S_D) && (e->enc & S_D)) { hw(e, HB_ENC, S_D, S_D); e->pend &= ~(uint64_t)S_D; }
          xn_bd_on_hw_barrier(&e->bd, 0u);
        } else xn_bd_on_hw_barrier(&e->bd, 0u);
      } else if (e->bdHeld) deferred = 1;
    }
    xn_bd_record_dispatch(&e->bd, &a->bd);
  }
  e->bdHeld = e->bdReq = 0;
  logev(e, S_D, &a->ev, 0);
  if (co_on) {
    uint64_t pd, sd, pb;
    xn_co_op_end(&e->co, e->prev, e->prev, 1, &pd, &sd, &pb);
    e->pend |= pd | sd;
  }
  return deferred;
}
// The indirect-run fold, ahead of an indirect consumer: every earlier producer before the run (args included).
// The consumer's co op begins first (exec_metal.m: co_op_begin(run), then the fold).
static int op_ind_dispatch(CE *e, const Acc *a) {
  op_prologue(e, 1);
  guest_ex(e, S_ALL, S_D, 1u, 0u);   // the run's own dispatches only (their args are read by the command processor)
  const int co_on = e->co_mode && xn_co_needs_dispatch_acc(&e->co, 1, e->prev);
  if (co_on) xn_co_op_begin(&e->co, &a->co);
  uint64_t bits = e->prev | e->enc;
  if (e->co_mode) bits = xn_co_route_impl(&e->co, 0, bits, e->prev, 1);
  e->pend |= bits;
  if (e->bd_mode) {
    if (e->bdOn && bd_eff(e) == XN_BD_MODE_ALL) xn_bd_on_guest_barrier(&e->bd, 0);
    else xn_bd_on_untracked(&e->bd);
  }
  // op_dispatch's own prologue / op_begin would repeat: inline the rest.
  e->bdHeld = e->bdReq = 0;
  need_stage(e, S_D, e->bdOn ? 2 : 1);
  int deferred = 0;
  if (e->bdOn && e->bd_mode) {
    if (e->bdReq) {
      const uint32_t r = xn_bd_decide(&e->bd, &a->bd, 1, bd_eff(e));
      if (r != XN_BD_OK) {
        if (e->bdHeld && (e->pend & S_D) && (e->enc & S_D)) { hw(e, HB_ENC, S_D, S_D); e->pend &= ~(uint64_t)S_D; }
        xn_bd_on_hw_barrier(&e->bd, 0u);
      } else if (e->bdHeld) deferred = 1;
    }
    xn_bd_record_dispatch(&e->bd, &a->bd);
  }
  e->bdHeld = e->bdReq = 0;
  logev(e, S_D, &a->ev, 0);
  if (co_on) {
    uint64_t pd, sd, pb;
    xn_co_op_end(&e->co, e->prev, e->prev, 1, &pd, &sd, &pb);
    e->pend |= pd | sd;
  }
  return deferred;
}
// A non-clock label at va (8 bytes) in the open compute encoder: waits for every earlier stage, then orders every
// later compute op (pendingForDisp |= Blit), diverted in modes 1 / 3 (exec_metal.m works()).
static void op_label(CE *e, uint64_t va) {
  op_prologue(e, 0);
  guest_ex(e, S_ALL, S_B, 1u, 1u);   // earlier work -> the label's own write (direct)
  Acc la; acc_clear(&la); acc_buf(&la, va, va + 8, 1);
  if (e->co_mode) xn_co_op_begin(&e->co, &la.co);
  // label(): need_stage(Blit) with pendingForBlit |= everything dirty (prevDirtyForBlit: first_work serves it when the
  // label opens the encoder; the Blit side keeps its own dirty bits, so Dispatch-side waits do not clear them).
  const uint64_t pb = e->prev;
  work_open(e);
  if (pb) hw(e, HB_QUEUE, pb, S_B);   // Blit consumers only
  if (e->enc) hw(e, HB_ENC, e->enc, S_B);
  if (e->bd_mode) {
    if (!(e->enc & S_D)) xn_bd_on_hw_barrier(&e->bd, 0u);
    xn_bd_on_untracked(&e->bd);
  }
  e->enc |= S_B;
  logev(e, S_B, &la.ev, 0);
  if (e->co_mode) {
    uint64_t pd, sd, pb;
    xn_co_op_end(&e->co, e->prev, e->prev, 1, &pd, &sd, &pb);
    e->pend |= pd | sd;
  }
  const int div = e->co_mode ? xn_co_route_label(&e->co, va, va + 8, 1) : 0;
  if (!div) e->pend |= S_B;
  e->pendR |= S_B;   // pendingForGeom / Frag |= Blit
  guest_ex(e, S_B, S_D, 0u, 1u);   // the label's write -> every later compute op (direct)
}
// A jobs batch (cross = 0), an xnative kernel op (2), or a cross-queue sync point (1): unknown work that waits for
// everything and that every later op waits for.
static void op_untracked(CE *e, int kind) {
  if (kind == 2) op_prologue(e, 0);
  else works_end(e);
  guest(e, S_ALL, S_ALL);
  e->pendR |= S_ALL;   // render consumers wait for everything too
  if (e->co_mode) {
    co_fold_m(e);
    if (kind == 0) xn_co_jobs(&e->co);
    if (kind == 1) xn_co_untracked(&e->co);
    if (kind != 2 && e->bd_mode) xn_bd_on_untracked(&e->bd);   // hooks of t_jobs and t_queue_barrier
  }
  if (kind == 1) {   // t_queue_barrier: an ordering point, every dirty stage pending
    if (e->w) e->want = 1;
    e->pend |= e->prev | e->enc;
    guest(e, S_ALL, S_ALL);
    return;
  }
  // point() + the kernel's own need_stage (non-title) waiting for everything
  if (e->bd_mode) xn_bd_on_untracked(&e->bd);
  if (e->w) e->want = 1;
  e->pend |= e->prev | e->enc;
  need_stage(e, S_D, 0);
  logev(e, S_D, NULL, 1);
  e->want = 1;   // the next op waits for it (ordering point)
  e->pend |= S_D;
  guest(e, S_ALL, S_ALL);
}
// A render pass P (its own encoder): waits for the render consumers' requests, joins U.
static void op_render(CE *e, const Acc *a) {
  works_end(e);
  shut(e);
  if (e->co_mode) co_fold_m(e);   // exec_metal.m t_ops' exit folds the stream's diverted requests
  e->enc_id++;
  if (e->pendR) hw(e, HB_QUEUE, e->pendR, S_R);
  e->pendR = 0;
  if (e->co_mode) {
    XnCoPass p; memset(&p, 0, sizeof p);
    p.a = a->co; p.tracked = 1;
    xn_co_note_pass(&e->co, !(e->prev & S_R), &p);
  }
  e->prev |= S_R;
  logev(e, S_R, &a->ev, 0);
}

// oracle
typedef struct { uint64_t b[EVMAX / 64]; } Row;
static Row g_G[EVMAX], g_H[EVMAX], g_V[EVMAX], g_V0[EVMAX];   // guest / hardware closures, violations, baseline
static int ev_conflict(const Ev *a, const Ev *b) {
  if (a->all || b->all) return 1;
  for (int i = 0; i < a->npr; i++)
    for (int j = 0; j < b->npr; j++)
      if ((a->pr[i].w || b->pr[j].w) && a->pr[i].lo < b->pr[j].hi && b->pr[j].lo < a->pr[i].hi) return 1;
  for (int i = 0; i < a->npt; i++)
    for (int j = 0; j < b->npt; j++)
      if ((a->pt[i].w || b->pt[j].w) && a->pt[i].key == b->pt[j].key) return 1;
  return 0;
}
static inline void rset(Row *r, int j) { r->b[j >> 6] |= 1ull << (j & 63); }
static inline int rget(const Row *r, int j) { return (int)((r->b[j >> 6] >> (j & 63)) & 1ull); }
// m[i] = the ops ordered after i; closure: everything after an op after i is after i.
static void closure(Row *m, int n) {
  for (int i = n - 1; i >= 0; i--)
    for (int j = i + 1; j < n; j++)
      if (rget(&m[i], j)) for (int w = 0; w < EVMAX / 64; w++) m[i].b[w] |= m[j].b[w];
}
static uint32_t oracle(const CE *e) {
  const int n = e->nev;
  memset(g_G, 0, sizeof g_G); memset(g_H, 0, sizeof g_H);
  // Pass 0: transitive guest edges (barriers, folds, jobs / queue syncs), closed below. Pass 1 (after the closure):
  // a non-clock label's direct pairs. Only the label's own write is ordered before later compute (a consumer that
  // does not touch it is proven); the label is not a transitive ordering point between the work around it.
  for (int pass = 0; pass < 2; pass++) {
    if (pass == 1) closure(g_G, n);
    for (int k = 0; k < e->ngb; k++) {
      const GB *g = &e->gb[k];
      if ((int)g->direct != pass) continue;
      for (int i = 0; i < (int)g->pos && i < n; i++) {
        if (!(e->ev[i].stage & g->a)) continue;
        for (int j = (int)g->pos; j < (g->only ? (int)g->pos + 1 : n) && j < n; j++) if (e->ev[j].stage & g->b) rset(&g_G[i], j);
      }
    }
  }
  for (int k = 0; k < e->nhb; k++) {
    const HwB *h = &e->hb[k];
    for (int i = 0; i < (int)h->pos && i < n; i++) {
      const Ev *p = &e->ev[i];
      if (!(p->stage & h->s)) continue;
      if (h->scope == HB_ENC ? p->enc != h->enc : p->enc >= h->enc) continue;
      for (int j = (int)h->pos; j < n; j++) if (e->ev[j].stage & h->t) rset(&g_H[i], j);
    }
  }
  closure(g_H, n);
  memset(g_V, 0, sizeof g_V);
  uint32_t v = 0;
  for (int i = 0; i < n; i++)
    for (int j = i + 1; j < n; j++)
      if (rget(&g_G[i], j) && !rget(&g_H[i], j) && ev_conflict(&e->ev[i], &e->ev[j])) {
        v++; rset(&g_V[i], j);
        if (getenv("BDC_VERBOSE"))
          printf("  violation: op %d (stage %u enc %u) -> op %d (stage %u enc %u)\n", i, e->ev[i].stage, e->ev[i].enc, j,
                 e->ev[j].stage, e->ev[j].enc);
      }
  return v;
}
static uint32_t finish(CE *e) { const uint32_t v = oracle(e); g_viol += v; return v; }

// builders
#define BUF(i) (0x100000ull + (uint64_t)(i) * 0x10000ull)
enum { KB = 0x1000u };
static Acc A_buf(int i, int w) { Acc a; acc_clear(&a); acc_buf(&a, BUF(i), BUF(i) + KB, w); return a; }
static Acc A_buf2(int r, int wi) { Acc a; acc_clear(&a); acc_buf(&a, BUF(r), BUF(r) + KB, 0); acc_buf(&a, BUF(wi), BUF(wi) + KB, 1); return a; }
static Acc A_tex(uint64_t k, int w) { Acc a; acc_clear(&a); acc_tex(&a, k, w); return a; }

// directed
// render -> compute -> compute: disjoint (the D -> D barrier defers alongside the diverted render request) and
// hazardous (the consumer reads P's target: render put-back, queue barrier; the compute proof still runs; C2 reads /
// overwrites C1's output).
static void t_render_compute_compute(void) {
  for (int haz = 0; haz < 4; haz++) {
    CE *e = &g_e; ce_init(e, 3u, XN_BD_MODE_ALL);
    Acc p = A_tex(50, 1);                      // P writes tex 50
    op_render(e, &p);
    op_barrier(e, S_R | S_D, S_D, 0);          // {G,P} -> {C}: render bits diverted
    Acc c1 = A_buf2(0, 1);                     // reads 0, writes 1
    if (haz == 3) { acc_clear(&c1); acc_buf_wonly(&c1, BUF(1), BUF(1) + KB); }
    op_dispatch(e, &c1);
    CHECK(e->co.guest[0] == S_R, "rcc.%d: the render request is sticky after a disjoint C1", haz);
    op_barrier(e, S_D, S_D, 0);
    Acc c2 = haz == 0 ? A_buf2(2, 3) : haz == 1 ? A_tex(50, 0) : A_buf(1, 0);   // disjoint / reads P / reads C1
    if (haz == 3) { acc_clear(&c2); acc_buf_wonly(&c2, BUF(1) + 16, BUF(1) + 32); }   // overwrites C1's bytes
    const int d = op_dispatch(e, &c2);
    if (haz == 0) {
      CHECK(d == 1 && e->bd.stats.deferred == 1, "rcc.0: disjoint C2 defers alongside cull overlap");
      CHECK(e->bd.stats.flushed[XN_BD_F_CULL] == 0, "rcc.0: no cull blocker (render proven for this op)");
    } else if (haz == 1) {
      CHECK(e->cost.fail[XN_CO_F_RAW] >= 1, "rcc.1: C2 reading P fails the render proof");
      CHECK(d == 1, "rcc.1: the render edge materialized as a queue barrier; C2 vs C1 still defers");
      int q = 0;
      for (int k = 0; k < e->nhb; k++) if (e->hb[k].scope == HB_QUEUE && (e->hb[k].s & S_R) && e->hb[k].pos == (uint32_t)e->nev - 1u) q = 1;
      CHECK(q, "rcc.1: render -> dispatch queue barrier before C2");
    } else if (haz == 2) {
      CHECK(d == 0 && e->bd.stats.flushed[XN_BD_F_RAW] == 1, "rcc.2: C2 reading C1's write flushes (RAW)");
    } else {
      CHECK(d == 0 && e->bd.stats.flushed[XN_BD_F_WAW] == 1, "rcc.3: C2 overwriting C1's write flushes (WAW)");
    }
    CHECK(finish(e) == 0, "rcc.%d: oracle clean", haz);
  }
}
// render -> label -> compute -> compute: a sticky label blocks; a consumer of the label's VA puts the Blit edge back.
static void t_render_label_compute(void) {
  for (int rd = 0; rd < 2; rd++) {
    CE *e = &g_e; ce_init(e, 3u, XN_BD_MODE_ALL);
    Acc p = A_tex(60, 1);
    op_render(e, &p);
    op_barrier(e, S_R | S_D, S_D, 0);
    Acc c0 = A_buf(0, 1);
    op_dispatch(e, &c0);
    op_label(e, BUF(7));
    CHECK(e->co.lbl == S_B, "rlc.%d: the label is diverted", rd);
    op_barrier(e, S_D, S_D, 0);
    Acc c1 = A_buf(1, 1);                      // disjoint from the label
    CHECK(op_dispatch(e, &c1) == 0, "rlc.%d: no deferral right after a label", rd);
    CHECK(e->co.lbl == S_B, "rlc.%d: the label stays sticky (proven for C1: Blit dirty in the open encoder)", rd);
    op_barrier(e, S_D, S_D, 0);
    Acc c2 = rd ? A_buf(7, 0) : A_buf(2, 1);   // reads the label / disjoint
    const int d = op_dispatch(e, &c2);
    CHECK(d == 0, "rlc.%d: no deferral while a label is sticky or put back", rd);
    if (!rd) CHECK(e->bd.stats.cull_blk[XN_BDCO_B_LABEL] >= 1, "rlc.0: the sticky label blocks (cull label)");
    else CHECK(e->co.lbl == 0 && e->cost.fail[XN_CO_F_RAW] >= 1, "rlc.1: the label's reader fails the label proof");
    CHECK(finish(e) == 0, "rlc.%d: oracle clean", rd);
  }
}
// compute -> jobs -> compute (and an xnative kernel, and a cross-queue sync): never deferred across, oracle clean.
static void t_untracked_between(void) {
  static const char *const nm[3] = {"jobs", "queue", "kernel"};
  for (uint32_t co = 0; co <= 3u; co++)
    for (int k = 0; k < 3; k++) {
      CE *e = &g_e; ce_init(e, co, XN_BD_MODE_ALL);
      Acc c0 = A_buf(0, 1), c1 = A_buf(1, 1), c2 = A_buf(2, 1);
      op_dispatch(e, &c0);
      op_barrier(e, S_D, S_D, 0);
      op_dispatch(e, &c1);                    // may defer (fresh epoch)
      op_untracked(e, k == 0 ? 0 : k == 1 ? 1 : 2);
      op_barrier(e, S_D, S_D, 0);
      const uint64_t def0 = e->bd.stats.deferred;
      CHECK(op_dispatch(e, &c2) == 0 && e->bd.stats.deferred == def0, "untr.co%u.%s: no deferral across", co, nm[k]);
      CHECK(finish(e) == 0, "untr.co%u.%s: oracle clean", co, nm[k]);
    }
}
// compute -> alias barrier -> compute: the textures alias physically; never deferred, oracle clean.
static void t_alias(void) {
  for (uint32_t co = 0; co <= 3u; co++) {
    CE *e = &g_e; ce_init(e, co, XN_BD_MODE_ALL);
    Acc w0 = A_buf(0, 1); op_dispatch(e, &w0);
    op_barrier(e, S_D, S_D, 0);
    Acc a; acc_clear(&a); acc_tex_phys(&a, 10, 99, 1);
    op_dispatch(e, &a);
    op_barrier(e, S_D, S_D, 1);
    Acc b; acc_clear(&b); acc_tex_phys(&b, 20, 99, 0);
    CHECK(op_dispatch(e, &b) == 0, "alias.co%u: an alias barrier never defers", co);
    CHECK(e->bd.stats.flushed[XN_BD_F_ALIAS_BAR] + e->bd.stats.flushed[XN_BD_F_CULL] >= 1, "alias.co%u: flushed as alias", co);
    CHECK(finish(e) == 0, "alias.co%u: oracle clean", co);
  }
}
// compute -> indirect argument producer -> indirect consumer
static void t_indirect(void) {
  for (uint32_t co = 0; co <= 3u; co += 3u)
    for (int haz = 0; haz < 2; haz++) {
      CE *e = &g_e; ce_init(e, co, XN_BD_MODE_ALL);
      Acc c0 = A_buf(5, 1); op_dispatch(e, &c0);
      op_barrier(e, S_D, S_D, 0);
      Acc prod = A_buf(haz ? 3 : 4, 1);      // writes the args buffer (haz) / something else
      op_dispatch(e, &prod);
      Acc ind; acc_clear(&ind); acc_buf(&ind, BUF(3), BUF(3) + 12, 0); acc_buf(&ind, BUF(6), BUF(6) + KB, 1);
      const int d = op_ind_dispatch(e, &ind);
      if (haz) CHECK(d == 0 && e->bd.stats.flushed[XN_BD_F_RAW] >= 1, "ind.co%u: args RAW flushes", co);
      else CHECK(d == 1, "ind.co%u: disjoint args defer (mode 2)", co);
      CHECK(finish(e) == 0, "ind.co%u.%d: oracle clean", co, haz);
    }
}
// compute -> render -> compute: the D request crosses the encoder end as a queue barrier.
static void t_compute_render_compute(void) {
  for (uint32_t co = 0; co <= 3u; co++)
    for (int haz = 0; haz < 2; haz++) {
      CE *e = &g_e; ce_init(e, co, XN_BD_MODE_ALL);
      Acc c1 = A_buf(0, 1); op_dispatch(e, &c1);
      op_barrier(e, S_D, S_R, 0);
      Acc p = A_tex(70, 1); op_render(e, &p);
      op_barrier(e, S_R | S_D, S_D, 0);
      Acc c2 = haz ? A_buf(0, 0) : A_buf(1, 1);
      op_dispatch(e, &c2);
      op_barrier(e, S_D, S_D, 0);
      Acc c3 = A_buf(2, 1);
      op_dispatch(e, &c3);
      CHECK(finish(e) == 0, "crc.co%u.%d: oracle clean", co, haz);
    }
}
// The gate itself (unit): every blocker, and the modes it ignores.
static void t_gate(void) {
  XnCoStats st; memset(&st, 0, sizeof st);
  XnCo co; xn_co_init(&co, 3u, S_R, S_B, &st);
  CHECK(xn_bdco_block(&co, S_D, S_D, S_D, 0) == XN_BDCO_OK, "gate: a clean Dispatch request passes");
  CHECK(xn_bdco_block(&co, S_D | S_R, S_D, S_D | S_R, 0) == XN_BDCO_B_PENDING_Q, "gate: a pending render bit blocks");
  CHECK(xn_bdco_block(&co, S_D | S_B, S_D, S_D | S_B, 0) == XN_BDCO_B_PENDING_Q, "gate: a pending Blit bit blocks");
  CHECK(xn_bdco_block(&co, S_D, S_D, S_D, 1) == XN_BDCO_B_ALIAS, "gate: an explicit alias request blocks");
  // Storage writes of the open encoder that are tracked exactly (`sl_enc_disp=1, sl_untracked=0`) do not block xn_bdco_block: xn_bd_decide proves on
  // pages and texture keys that they are disjoint, and dispatch_body keeps slEncDirty for the later VIS flush. Untracked ones (`sl_untracked=1`) and
  // an explicit D3D12 aliasing barrier (`xa_disp_req=1`) must block with XN_BDCO_B_ALIAS.
  {
    const uint64_t sl_prev_disp = S_D | S_R;
    uint64_t sl_enc_dirty = 0ull;
    const int xa_disp_prev_only = xn_bdco_xa_disp(0, (sl_enc_dirty & S_D) != 0ull, 0);
    CHECK(sl_prev_disp != 0ull && xa_disp_prev_only == 0 &&
          xn_bdco_block(&co, S_D, S_D, S_D, xa_disp_prev_only) == XN_BDCO_OK,
          "gate: slPrevDirtyForDisp with slEncDirty==0 does NOT block intra-encoder BAR_DEFER");
    sl_enc_dirty = S_D;
    const int xa_disp_exact_sl = xn_bdco_xa_disp(0, (sl_enc_dirty & S_D) != 0ull, 0);
    CHECK(xa_disp_exact_sl == 0 && xn_bdco_block(&co, S_D, S_D, S_D, xa_disp_exact_sl) == XN_BDCO_OK,
          "gate: exact tracked SL Dispatch write (sl_untracked=0) allows BAR_DEFER proof");
    const int xa_disp_untracked_sl = xn_bdco_xa_disp(0, (sl_enc_dirty & S_D) != 0ull, 1);
    CHECK(xa_disp_untracked_sl == 1 && xn_bdco_block(&co, S_D, S_D, S_D, xa_disp_untracked_sl) == XN_BDCO_B_ALIAS,
          "gate: untracked SL Dispatch write (sl_untracked=1) DOES block via XN_BDCO_B_ALIAS");
    const int xa_disp_explicit = xn_bdco_xa_disp(1, 0, 0);
    CHECK(xa_disp_explicit == 1 && xn_bdco_block(&co, S_D, S_D, S_D, xa_disp_explicit) == XN_BDCO_B_ALIAS,
          "gate: explicit xa_disp_req ALWAYS blocks via XN_BDCO_B_ALIAS");
    // From end to end: an exact storage write, then a disjoint consumer, which defers and keeps slEncDirty; then a conflicting one, which flushes
    // with VIS and clears it; an epoch reset without VIS sets sl_untracked=1.
    XnBdState bd;
    memset(&bd, 0, sizeof bd);
    bd.sl_active = 1u;
    Acc p_sl = A_buf(0, 1);      // exact SL buffer write at BUF(0)
    Acc c_disj = A_buf(2, 1);    // disjoint exact write at BUF(2)
    Acc c_conf = A_buf(0, 0);    // conflicting exact read at BUF(0)
    int sl_untr = 0;
    sl_enc_dirty = S_D;          // exact SL write recorded into bd.cur
    xn_bd_record_dispatch(&bd, &p_sl.bd);
    xn_bd_on_guest_barrier(&bd, 0);
    // Disjoint consumer C: gate passes (sl_untr == 0), proof defers, sl_enc_dirty stays armed for later VIS.
    CHECK(xn_bdco_block(&co, S_D, S_D, S_D, xn_bdco_xa_disp(0, (sl_enc_dirty & S_D) != 0ull, sl_untr)) == XN_BDCO_OK,
          "gate: exact SL producer passes gate for disjoint consumer");
    uint64_t sl_enc_pre = sl_enc_dirty & S_D;
    sl_enc_dirty &= ~S_D;
    uint64_t sl_cur_disp = sl_enc_dirty & S_D;
    sl_enc_dirty = (sl_enc_dirty & ~S_D) | sl_enc_pre;
    CHECK(xn_bd_decide(&bd, &c_disj.bd, 0, XN_BD_MODE_ALL) == XN_BD_OK && bd.ndef == 1u,
          "gate: disjoint consumer defers after exact SL producer");
    if (sl_cur_disp) sl_enc_dirty |= sl_cur_disp;
    CHECK((sl_enc_dirty & S_D) == S_D && sl_untr == 0,
          "gate: slEncDirty stays armed across deferral so later flush uses VIS");
    xn_bd_record_dispatch(&bd, &c_disj.bd);
    // Conflicting consumer C2: fails xn_bd_decide (RAW) -> bd_emit_held sees slEncDirty & S_D != 0 -> emits VIS.
    sl_enc_pre = sl_enc_dirty & S_D;
    sl_enc_dirty &= ~S_D;
    sl_cur_disp = sl_enc_dirty & S_D;
    sl_enc_dirty = (sl_enc_dirty & ~S_D) | sl_enc_pre;
    CHECK(xn_bd_decide(&bd, &c_conf.bd, 0, XN_BD_MODE_ALL) == XN_BD_F_RAW,
          "gate: conflicting consumer triggers RAW flush");
    CHECK((sl_enc_dirty & S_D) == S_D,
          "gate: bd_emit_held sees slEncDirty & DISP == DISP -> emits VIS (ResourceAlias)");
    sl_enc_dirty &= ~S_D; // VIS flush clears slEncDirty & resets sl_untr
    sl_untr = 0;
    xn_bd_on_hw_barrier(&bd, 0u);
    CHECK(sl_enc_dirty == 0ull && bd.stats.saved_barriers == 1u,
          "gate: VIS flush clears slEncDirty and credits 1 saved barrier");
    // Negative check: if an epoch resets (by a scoped Device barrier) while slEncDirty & S_D is still set,
    // sl_untr must become 1 so the next barrier cannot defer past the forgotten SL producer.
    sl_enc_dirty = S_D;
    xn_bd_on_hw_barrier(&bd, 0u);
    if (sl_enc_dirty & S_D) sl_untr = 1;
    CHECK(xn_bdco_block(&co, S_D, S_D, S_D, xn_bdco_xa_disp(0, (sl_enc_dirty & S_D) != 0ull, sl_untr)) == XN_BDCO_B_ALIAS,
          "gate: non-VIS epoch reset with slEncDirty!=0 marks sl_untr=1 and blocks deferral fail-closed");
  }
  co.lbl = S_B;
  CHECK(xn_bdco_block(&co, S_D, S_D, S_D | S_B, 0) == XN_BDCO_B_LABEL, "gate: a sticky label blocks");
  co.lbl = 0;
  // An unresolved diverted render request (no co_resolve for this op) blocks; once proven for this op it passes.
  co.guest[0] = S_R;
  Acc c = A_buf(0, 1);
  xn_co_op_begin(&co, &c.co);
  CHECK(xn_bdco_block(&co, S_D, S_D, S_D | S_R, 0) == XN_BDCO_B_RENDER, "gate: an unresolved render request blocks");
  XnCoPass p; memset(&p, 0, sizeof p); p.tracked = 1; xn_acc_tex_w(&p.a, 9);
  xn_co_u_push(&co.u, &p);
  XnCoAdd r = xn_co_resolve(&co, 0, S_D | S_R, 1);
  CHECK(r.pend == 0 && co.guest[0] == S_R, "gate: proven, sticky");
  CHECK(xn_bdco_block(&co, S_D, S_D, S_D | S_R, 0) == XN_BDCO_OK, "gate: proven for this op passes");
  xn_co_op_begin(&co, &c.co);   // the next op: not yet resolved
  CHECK(xn_bdco_block(&co, S_D, S_D, S_D | S_R, 0) == XN_BDCO_B_RENDER, "gate: a stale proof (next op) blocks");
  CHECK(xn_bdco_block(&co, S_D, S_D, S_D, 0) == XN_BDCO_OK, "gate: a waited render request is moot");
  // Mode 2 (dry run): co state never blocks (all requests stay pending); mode 1 diverts: it does.
  XnCo c2; xn_co_init(&c2, 2u, S_R, S_B, &st); c2.lbl = S_B; c2.guest[0] = S_R;
  CHECK(xn_bdco_block(&c2, S_D, S_D, S_D | S_R | S_B, 0) == XN_BDCO_OK, "gate: mode 2 counters never block");
  XnCo c1; xn_co_init(&c1, 1u, S_R, S_B, &st); c1.impl[0] = S_R;
  CHECK(xn_bdco_block(&c1, S_D, S_D, S_D | S_R, 0) == XN_BDCO_B_RENDER, "gate: mode 1 implicit edge blocks");
}

// random sequences
static uint64_t g_rng = 0x9E3779B97F4A7C15ull;
static uint32_t rnd(uint32_t n) { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17; return (uint32_t)(g_rng % n); }
static Acc rnd_acc(void) {
  Acc a; acc_clear(&a);
  const uint32_t nb = rnd(3), nt = rnd(2);
  for (uint32_t i = 0; i < nb; i++) { const uint32_t s = rnd(8); acc_buf(&a, BUF(s) + 8u * rnd(4), BUF(s) + 8u * rnd(4) + 64u, rnd(2)); }
  for (uint32_t i = 0; i < nt; i++) acc_tex(&a, 40 + rnd(5), rnd(2));
  if (!rnd(4)) { const uint32_t s = rnd(8); acc_buf_wonly(&a, BUF(s) + 8u * rnd(4), BUF(s) + 8u * rnd(4) + 64u); }
  return a;
}
typedef struct { uint8_t kind; uint8_t a, b, alias; Acc acc; uint64_t va; } ROp;
#define NOPS 120
static ROp g_seq[NOPS];
static void rnd_seq(void) {
  for (int i = 0; i < NOPS; i++) {
    ROp *o = &g_seq[i]; memset(o, 0, sizeof *o);
    const uint32_t r = rnd(100);
    if (r < 40) { o->kind = 0; o->acc = rnd_acc(); }
    else if (r < 58) { o->kind = 1; o->a = S_D; o->b = S_D; }
    else if (r < 64) { o->kind = 1; o->a = S_R | S_D; o->b = S_D; }
    else if (r < 65) { o->kind = 1; o->a = S_ALL; o->b = S_D; }
    else if (r < 66) { o->kind = 1; o->a = S_R; o->b = S_D; }                   // PS -> CS only
    else if (r < 68) { o->kind = 1; o->a = S_D; o->b = S_R; }
    else if (r < 70) { o->kind = 1; o->a = S_D; o->b = S_D; o->alias = 1; }
    else if (r < 77) { o->kind = 2; o->acc = rnd_acc(); }                       // render
    else if (r < 83) { o->kind = 3; o->va = BUF(rnd(8)) + 8u * rnd(4); }        // label
    else if (r < 85) { o->kind = 4; o->a = (uint8_t)rnd(3); }                    // jobs / queue / kernel
    else { o->kind = 5; o->acc = rnd_acc(); acc_buf(&o->acc, BUF(rnd(8)), BUF(rnd(8)) + 12, 0); }   // indirect
  }
}
static void run_seq(CE *e) {
  for (int i = 0; i < NOPS; i++) {
    const ROp *o = &g_seq[i];
    switch (o->kind) {
      case 0: op_dispatch(e, &o->acc); break;
      case 1: op_barrier(e, o->a, o->b, o->alias); break;
      case 2: op_render(e, &o->acc); break;
      case 3: op_label(e, o->va); break;
      case 4: op_untracked(e, o->a); break;
      default: op_ind_dispatch(e, &o->acc); break;
    }
  }
}
static void dump(const CE *e) {
  static const char *const kn[6] = {"disp", "bar", "render", "label", "untr", "ind"};
  for (int i = 0; i < NOPS; i++) {
    const ROp *o = &g_seq[i];
    printf("  seq %3d %-6s a=%x b=%x alias=%u", i, kn[o->kind], o->a, o->b, o->alias);
    for (int k = 0; k < o->acc.ev.npr; k++) printf(" b[%llx,%llx)%s", (unsigned long long)o->acc.ev.pr[k].lo,
                                                   (unsigned long long)o->acc.ev.pr[k].hi, o->acc.ev.pr[k].w ? "w" : "r");
    for (int k = 0; k < o->acc.ev.npt; k++) printf(" t%llu%s", (unsigned long long)o->acc.ev.pt[k].key, o->acc.ev.pt[k].w ? "w" : "r");
    if (o->kind == 3) printf(" va=%llx", (unsigned long long)o->va);
    printf("\n");
  }
  for (int i = 0; i < e->nev; i++) printf("  ev %3d stage=%u enc=%u all=%d\n", i, e->ev[i].stage, e->ev[i].enc, e->ev[i].all);
  for (int k = 0; k < e->nhb; k++) printf("  hb pos=%u enc=%u %s s=%x t=%x\n", e->hb[k].pos, e->hb[k].enc, e->hb[k].scope ? "Q" : "E", e->hb[k].s, e->hb[k].t);
  for (int k = 0; k < e->ngb; k++) printf("  gb pos=%u a=%x b=%x\n", e->gb[k].pos, e->gb[k].a, e->gb[k].b);
}
static int same_hw(const CE *a, const CE *b) {
  if (a->nhb != b->nhb || a->nev != b->nev) return 0;
  for (int k = 0; k < a->nhb; k++)
    if (a->hb[k].pos != b->hb[k].pos || a->hb[k].enc != b->hb[k].enc || a->hb[k].scope != b->hb[k].scope ||
        a->hb[k].s != b->hb[k].s || a->hb[k].t != b->hb[k].t) return 0;
  return 1;
}
static uint64_t g_def_by_mode[4][4];
static uint32_t g_base_viol, g_extra_viol, g_base_by_co[4];   // pairs of cull overlap by itself / added by compute deferral
// A skipped consumer must pass its waits on to later consumers even when compute deferral is off.
static void t_random(int iters) {
  for (int it = 0; it < iters; it++) {
    rnd_seq();
    for (uint32_t co = 0; co <= 3u; co++) {
      CE *b = &g_e2; ce_init(b, co, 0);   // the baseline: no compute deferral
      run_seq(b);
      CHECK(!b->overflow, "random: log overflow");
      const uint32_t v0 = oracle(b);
      memcpy(g_V0, g_V, sizeof g_V);
      if (co == 0u) { g_viol += v0; CHECK(v0 == 0, "random it=%d: the baseline without cull overlap is clean (%u)", it, v0); }
      else { g_base_viol += v0; g_base_by_co[co] += v0; }
      for (int bdm = 1; bdm <= 3; bdm++) {
        CE *e = &g_e; ce_init(e, co, bdm);
        run_seq(e);
        CHECK(!e->overflow, "random: log overflow");
        oracle(e);
        uint32_t extra = 0;
        for (int i = 0; i < e->nev; i++)
          for (int w = 0; w < EVMAX / 64; w++) extra += (uint32_t)__builtin_popcountll(g_V[i].b[w] & ~g_V0[i].b[w]);
        g_extra_viol += extra; g_viol += extra;
        if (extra && !g_quiet) {
          printf("random it=%d co=%u bd=%d: %u violations beyond the baseline\n", it, co, bdm, extra);
          if (getenv("BDC_DUMP")) dump(e);
          g_quiet = 1;
        }
        g_def_by_mode[co][bdm] += e->bd.stats.deferred;
        if (bdm == XN_BD_MODE_SHADOW) {
          // Shadow emits every barrier: identical to the engine without compute deferral.
          CHECK(same_hw(e, b), "random it=%d co=%u bd=%d: shadow emits every barrier", it, co, bdm);
        }
        if (co == 2u) {
          // The dry run never diverts: identical barriers and decisions to the engine without cull overlap.
          CE *f = &g_e2; ce_init(f, 0u, bdm); run_seq(f);
          CHECK(same_hw(e, f) && e->bd.stats.deferred == f->bd.stats.deferred && e->bd.stats.opps == f->bd.stats.opps,
                "random it=%d bd=%d: cull dry run == no cull overlap", it, bdm);
          ce_init(b, co, 0); run_seq(b);   // restore the baseline log for the next mode
        }
      }
    }
  }
}

static int run_all(int iters) {
  g_fail = g_checks = g_viol = 0;
  t_gate();
  t_render_compute_compute();
  t_render_label_compute();
  t_untracked_between();
  t_alias();
  t_indirect();
  t_compute_render_compute();
  memset(g_def_by_mode, 0, sizeof g_def_by_mode);
  g_base_viol = g_extra_viol = 0; memset(g_base_by_co, 0, sizeof g_base_by_co);
  t_random(iters);
  return 0;
}

int main(int argc, char **argv) {
  const int neg = argc > 1 && !strcmp(argv[1], "--neg");
  if (!neg) {
    run_all(400);
    CHECK(g_viol == 0, "oracle violations: %u", g_viol);
    CHECK(g_def_by_mode[3][2] > 0, "co3 + bd2 defers in random sequences (%llu)",
          (unsigned long long)g_def_by_mode[3][2]);
    CHECK(g_base_viol == 0, "cull overlap leaves %u conflicting pairs without an order the game asked for", g_base_viol);
    printf("test_bar_defer_cull: %u checks, %u failed, violations=%u (beyond baseline %u), deferred(co0=%llu co3=%llu "
           "co1=%llu co2=%llu); conflicting pairs without an order, no compute deferral: %u (co1=%u co2=%u co3=%u)\n",
           g_checks, g_fail, g_viol, g_extra_viol, (unsigned long long)g_def_by_mode[0][2],
           (unsigned long long)g_def_by_mode[3][2],
           (unsigned long long)g_def_by_mode[1][2], (unsigned long long)g_def_by_mode[2][2], g_base_viol,
           g_base_by_co[1], g_base_by_co[2], g_base_by_co[3]);
    return g_fail ? 1 : 0;
  }
  static const struct { uint32_t bd, model; const char *name; } ctl[] = {
    {XN_BD_NEG_RAW, 0u, "compute RAW"}, {XN_BD_NEG_WAW, 0u, "compute WAW"}, {XN_BD_NEG_WAR, 0u, "compute WAR"},
    {0u, NEG_RENDER_DROP, "render put-back dropped"}, {0u, NEG_LABEL_DROP, "label put-back dropped"},
    {0u, NEG_LBL_PREV, "label proof without encDirtyForDisp"},
    {0u, NEG_CHAIN, "a skipped wait is not handed on (xn_co_chain)"},
  };
  const uint32_t n = (uint32_t)(sizeof ctl / sizeof ctl[0]);
  uint32_t caught = 0;
  for (uint32_t k = 0; k < n; k++) {
    g_bd_neg = ctl[k].bd; g_model_neg = ctl[k].model; g_quiet = 1;
    run_all(150);
    g_viol += g_base_viol;   // pairs that cull overlap alone leaves without an order
    printf("neg %-50s violations=%u %s\n", ctl[k].name, g_viol, g_viol ? "caught" : "MISSED");
    if (g_viol) caught++;
  }
  g_bd_neg = 0u; g_model_neg = 0u;
  if (caught == n) { printf("NEG CONTROL DETECTED ALL %u/%u\n", caught, n); return 1; }
  printf("NEG CONTROL MISSED %u/%u\n", n - caught, n);
  return 0;
}
