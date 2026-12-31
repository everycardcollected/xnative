// rt_words.c: a hit's own words without a table (native ray text, SHADER_OPT_RT_BRANCH).
// A ray shader reads what it knows of a hit out of the two nodes the hit lies in, by address. Those nodes don't exist here (rt.c g_rt_fill_cand makes the numbers up), so each read has to find out which
// hit it means. The table rt_seen_ does that by looking through all hits a read can meet. Here each hit is a value with a name: rt_hc_, the one a walk shows now, and rt_hk_L_, the one walk L kept. A read
// asks only the hits its address can come from, compares the address with their nodes and takes the word; any other address is the guest's memory.
// Which hits those are is found here, before the text is written: forward over the blocks, from the registers a lowered loop writes. Whether the address is one of the hit's words is decided when the
// shader runs, so a hit too many costs time, never a wrong word. One too few would be a fault: so a value that several ways can bring keeps every way's hits, a register keeps its hits for the lanes that
// took no part in a later write (`all`, `old`), and a shader where a node goes through another lane keeps the table.
#include "gpuc.h"
enum { K_INST = 1, K_TRI = 2, K_BASE = 4, K_OPEN = 8, K_ANY = 7, WEAK = 4 };   // may hold: an instance's node, a triangle's node, the structure's base out of an instance's node. OPEN: made of two registers that may each hold a node. The first three
                                                              // again shifted by WEAK: only for lanes that took no part in the last write (they mostly hold what nobody uses)
enum { REGS = 512 };                          // scalars 0.., vectors 256..
typedef struct { uint8_t cur[REGS], all[REGS]; uint64_t src[REGS], old[REGS]; } Marks;   // cur: what the lanes at work may hold, all: what any lane may; src and old: which hits that can be, likewise

static int starts(const char *n, const char *w) { return !strncmp(n, w, strlen(w)); }
static int narrows(const Inst *i) {   // EXEC afterwards is part of what it was
  const char *n = i->row->name;
  if (starts(n, "v_cmpx_") || starts(n, "s_and_saveexec_")) return 1;
  if (i->row->enc != E_SOP2) return 0;
  const unsigned a = instField(i, 0, 8), b = instField(i, 8, 8);
  return (starts(n, "s_and_b") && (a == R_EXEC || b == R_EXEC)) || (starts(n, "s_andn2_b") && a == R_EXEC);
}
// EXEC grew: lanes that took no part in the last writes read the registers again.
static void widen(Marks *m) { for (unsigned r = 0; r < REGS; r++) { m->cur[r] |= (uint8_t)((m->all[r] & ~m->cur[r] & K_ANY) << WEAK); m->src[r] |= m->old[r]; } }
static int joinMarks(Marks *to, const Marks *from) {
  int chg = 0;
  for (unsigned r = 0; r < REGS; r++) {
    if (from->cur[r] & ~to->cur[r]) { to->cur[r] |= from->cur[r]; chg = 1; }
    if (from->all[r] & ~to->all[r]) { to->all[r] |= from->all[r]; chg = 1; }
    if (from->src[r] & ~to->src[r]) { to->src[r] |= from->src[r]; chg = 1; }
    if (from->old[r] & ~to->old[r]) { to->old[r] |= from->old[r]; chg = 1; }
  }
  return chg;
}
static void source(Marks *m, unsigned r, unsigned kind, uint64_t src) { m->src[r] |= src; m->old[r] |= src; m->cur[r] |= (uint8_t)kind; m->all[r] |= (uint8_t)((kind | kind >> WEAK) & K_ANY); }
// The registers rtEmitLoopTop and rtEmitInnerTop write a hit's nodes to.
static void loopMarks(const RtLoop *l, Marks *m) {
  if (l->onlyHit) return;
  source(m, 256u + l->curNodeV, K_TRI, 1ull << l->seq);
  if (l->hasTriNode) source(m, 256u + l->triNodeV, K_TRI, 1ull << l->seq);
  if (!l->is32) { if (l->hasInstNode) source(m, 256u + l->instNodeV, K_INST, 1ull << l->seq); return; }
  if (l->needInstNodeS) source(m, l->instNodeS, K_INST, 1ull << l->seq);
  if (l->needInstOffS) source(m, l->instOffLoS, K_INST, 1ull << l->seq);
}
static int isLoad(const Inst *i) { return i->row->enc == E_FLAT_GLBL && starts(i->row->name, "global_load_dword"); }
static unsigned loadWords(const Inst *i) { const char *n = i->row->name + 17; return *n == 'x' ? (unsigned)(n[1] - '0') : 1u; }
// Whether a result can still be a node or an address made of one: moves, whole-number sums, shifts and bit joins. Flags and numbers cut out of a node are none.
static int addressOp(const Inst *i) {
  static const char *const kOps[] = {"v_mov_b32", "v_cndmask_b32", "v_and_b32", "v_or_b32", "v_xor_b32", "v_lshlrev_b32", "v_lshrrev_b32", "v_lshlrev_b64", "v_lshrrev_b64", "v_add_nc_u32", "v_add_co_u32",
    "v_add_co_ci_u32", "v_sub_nc_u32", "v_sub_co_u32", "v_subrev_nc_u32", "v_alignbit_b32", "v_alignbyte_b32", "v_bfi_b32", "v_and_or_b32", "v_or3_b32", "v_add3_u32", "v_lshl_or_b32", "v_lshl_add_u32", "v_add_lshl_u32",
    "v_xor3_b32", "v_xad_u32", "v_mad_u64_u32", "v_mad_u32_u24", "v_mad_i64_i32", "v_mad_i32_i24", "v_mul_u32_u24", "v_mul_lo_u32", "v_min_u32", "v_max_u32", "v_swap_b32", "v_readfirstlane_b32", "v_readlane_b32", "v_writelane_b32",
    "s_mov_b32", "s_mov_b64", "s_cmov_b32", "s_cselect_b32", "s_cselect_b64", "s_and_b32", "s_and_b64", "s_or_b32", "s_or_b64", "s_lshl_b32", "s_lshl_b64", "s_lshr_b32", "s_lshr_b64", "s_add_u32", "s_addc_u32", "s_add_i32",
    "s_sub_u32", "s_mul_i32", "s_lshl1_add_u32", "s_lshl2_add_u32", "s_lshl3_add_u32", "s_lshl4_add_u32", "s_andn2_b32", "s_bfm_b32", "s_movk_i32", "s_addk_i32"};
  const char *n = i->row->name;
  int known = strstr(n, "permlane") || strstr(n, "movrel") || strstr(n, "bfe_u32") || strstr(n, "bfe_u64");
  for (size_t k = 0; !known && k < sizeof kOps / sizeof *kOps; k++) known = !strcmp(n, kOps[k]);
  if (!known) return 0;
  if (!strcmp(n, "v_and_b32") || !strcmp(n, "s_and_b32")) {   // the low bits alone: which kind of node, which corner
    const unsigned v3 = i->row->enc == E_VOP3, x = instField(i, v3 ? 32 : 0, i->row->enc == E_SOP2 ? 8 : 9), y = i->row->enc == E_SOP2 ? instField(i, 8, 8) : v3 ? instField(i, 41, 9) : 256u;
    if ((x >= 129u && x <= 191u) || (y >= 129u && y <= 191u)) return 0;   // the constants 1 to 63
  }
  return 1;
}
static int vHas(const uint64_t m[4], unsigned v) { return (int)(m[v >> 6] >> (v & 63u) & 1u); }
// One instruction: which companion its result takes over (*f), and the marks behind it.
static void step(C *c, uint32_t at, Marks *m, RtFollow *f) {
  Op *op = &c->op[at];
  const Inst *i = &op->i;
  const int e = i->row->enc;
  const char *n = i->row->name;
  *f = (RtFollow){RT_NO_REG, RT_NO_REG, RT_NO_REG, 0, 0, 0, 0, 0};
  uint64_t use[4] = {0}, def[4] = {0};
  if (!rtVgprs(i, use, def)) refuse(c, "rt-native: registers of %s unknown", n);
  unsigned kind = 0;
  if (isLoad(i)) {
    const unsigned lo = instField(i, 32, 8), sa = instField(i, 48, 7), vd = instField(i, 56, 8), r = m->cur[256u + lo] ? 256u + lo : sa < R_VCC && m->cur[sa] ? sa : RT_NO_REG;
    if (r != RT_NO_REG) {
      int tri = 0, why = 0;
      f->a = (uint16_t)r; f->kind = (uint8_t)((m->cur[r] | m->cur[r] >> WEAK) & (K_ANY | K_OPEN)); f->src = m->src[r];
      c->now = op;
      const unsigned words = loadWords(i);
      const int k = words <= 4u ? rtHitGuess(c, lo, sa, (int)(instField(i, 0, 12) << 20) >> 20, words, &tri, &why) : 0;
      if (!(f->kind & K_TRI) && k >= 12 && k <= 15 && (unsigned)(15 - k) < words) { f->dst = (uint16_t)(256u + vd + 15u - (unsigned)k); kind = K_BASE; }
    }
  } else if ((e == E_VOP1 || e == E_VOP2 || e == E_VOP3 || e == E_SOP1 || e == E_SOP2 || e == E_SOPK) && addressOp(i)) {
    const int v3 = e == E_VOP3;
    if (!strcmp(n, "v_cndmask_b32") && i->form == FORM_PLAIN) {   // operand 1 where the mask is set (a), else operand 0 (b)
      const unsigned x = instField(i, v3 ? 32 : 0, 9), y = v3 ? instField(i, 41, 9) : 256u + instField(i, 9, 8);
      if ((y >= 256u || y < R_VCC) && m->cur[y]) { f->a = (uint16_t)y; kind |= m->cur[y]; f->src |= m->src[y]; }
      if ((x >= 256u || x < R_VCC) && m->cur[x]) { f->b = (uint16_t)x; kind |= m->cur[x]; f->src |= m->src[x]; }
    } else {
      unsigned r[8], nr = 0;
      const int shift = (!strncmp(n, "v_lshlrev_b", 11) || !strncmp(n, "v_lshrrev_b", 11)) && i->form == FORM_PLAIN;
      if (shift) {   // what is shifted, and of 64 bits the low half
        const unsigned x = v3 ? instField(i, 41, 9) : 256u + instField(i, 9, 8);
        if ((x >= 256u || x < R_VCC) && m->cur[x]) r[nr++] = x;
      }
      for (unsigned s = 0; !shift && s < R_VCC && nr < 8; s++) if (regHas(&op->use, s) && m->cur[s]) r[nr++] = s;
      for (unsigned v = 0; !shift && v < 256u && nr < 8; v++) if (vHas(use, v) && m->cur[256u + v]) r[nr++] = 256u + v;
      static const uint8_t order[] = {K_TRI, K_INST, K_TRI << WEAK, K_INST << WEAK, K_BASE, K_BASE << WEAK};   // an address is made of the triangle's node and its structure's base: the node says which hit
      unsigned top = 0;
      for (unsigned k = 0; k < nr; k++) kind |= m->cur[r[k]], f->src |= m->src[r[k]];
      for (unsigned o = 0; o < sizeof order && !top; o++) top = kind & order[o];
      for (unsigned k = 0; k < nr; k++) if (m->cur[r[k]] & top) { f->a = (uint16_t)r[k]; break; }
      for (unsigned k = 0; k < nr; k++) if (r[k] != f->a) {
        const unsigned x = m->cur[r[k]];
        if (top & (K_BASE | K_BASE << WEAK) || x & (K_TRI | K_INST)) f->two = 1;
        else if (x & (K_TRI | K_INST) << WEAK && !f->two) f->two = top & K_ANY ? 2 : 1;
      }
    }
    if (kind) {
      const int toScalar = e == E_SOP1 || e == E_SOP2 || e == E_SOPK || !strcmp(n, "v_readfirstlane_b32") || !strcmp(n, "v_readlane_b32");
      if (toScalar) { for (unsigned s = R_VCC; s-- > 0;) if (regHas(&op->def, s)) f->dst = (uint16_t)s; if (e == E_VOP1 || v3) f->lane = 1; }
      else for (unsigned v = 256u; v-- > 0;) if (vHas(def, v)) f->dst = (uint16_t)(256u + v);
      if (i->form == FORM_DPP8 || i->form == FORM_DPP16 || strstr(n, "permlane") || strstr(n, "writelane") || strstr(n, "movrel") || strstr(n, "v_swap")) f->lane = 1;
      if (f->dst == RT_NO_REG) { f->a = f->b = RT_NO_REG; kind = 0; }   // a comparison
    }
  }
  for (unsigned v = 0; v < 256u; v++) if (vHas(def, v)) { m->cur[256u + v] = 0; m->src[256u + v] = 0; if (c->opKillsV[at]) m->all[256u + v] = 0, m->old[256u + v] = 0; }
  for (unsigned s = 0; s < R_VCC; s++) if (regHas(&op->def, s)) m->cur[s] = m->all[s] = 0, m->src[s] = m->old[s] = 0;   // a scalar is written for every lane
  if (f->two == 1) kind |= K_OPEN;
  if (kind) source(m, f->dst, kind, f->src);
  if ((regHas(&op->def, R_EXEC) || (c->wave64 && regHas(&op->def, R_EXEC + 1))) && !narrows(i)) widen(m);
  for (unsigned v = 0; v < 256u; v++) if (!vHas(c->opLiveV[at], v)) m->cur[256u + v] = m->all[256u + v] = 0, m->src[256u + v] = m->old[256u + v] = 0;   // nobody reads it again
  for (unsigned s = 0; s < R_VCC; s++) if (!regHas(&op->after, s)) m->cur[s] = m->all[s] = 0, m->src[s] = m->old[s] = 0;
}

// Whether block u is a walk's test and its first instruction leaves only the lanes at work that were just shown a hit: in them the registers the walk writes hold that hit's nodes and no older one's.
int rtOnlyHits(const C *c, const RtLoop *l, const Block *u) {
  if (l->onlyHit || l->is32 || u != &c->block[l->triCheckBlock] || !u->count) return 0;
  const Inst *i = &c->op[u->first].i;
  return i->row->enc == E_SOP1 && !strcmp(i->row->name, c->wave64 ? "s_mov_b64" : "s_mov_b32") && instField(i, 16, 7) == R_EXEC && instField(i, 0, 8) == l->triEntryM;
}
// The registers a walk writes in the lanes it shows a hit (rtEmitLoopTop).
void rtShown(const RtLoop *l, uint64_t set[4]) {
  #define PUT(v) do { const unsigned v_ = (v); if (v_ < 256u) set[v_ >> 6] |= 1ull << (v_ & 63u); } while (0)
  for (unsigned k = 0; k < 4u; k++) PUT(l->resV + k);
  for (int k = 0; k < l->metaWords; k++) PUT(l->metaW0V + (unsigned)k);
  PUT(l->ntypeV); PUT(l->curNodeV);
  if (l->hasInstNode) PUT(l->instNodeV);
  if (l->hasTriNode) PUT(l->triNodeV);
  if (l->hasFlags && !l->flagsIsSgpr) PUT(l->flagsV);
}
// The registers a walk reads once, where it starts (rtEmitPreLoop).
void rtAsked(const RtLoop *l, uint64_t set[4]) {
  for (int k = 0; k < 3; k++) { if (!l->origIsSgpr[k]) PUT(l->origV[k]); if (!l->dirIsSgpr[k]) PUT(l->dirV[k]); }
  PUT(l->tmaxV);
  if (l->hasTminV) PUT(l->tminV);
  if (l->hasFlags && !l->flagsIsSgpr) PUT(l->flagsV);
  if (l->onlyHit) PUT(l->hitV);
  #undef PUT
}
static void shownNow(const RtLoop *l, Marks *m) {
  const unsigned reg[3] = {256u + l->curNodeV, l->hasTriNode ? 256u + l->triNodeV : 256u + l->curNodeV, l->hasInstNode ? 256u + l->instNodeV : 256u + l->curNodeV};
  for (int k = 0; k < 3; k++) {
    if (!m->cur[reg[k]]) source(m, reg[k], k == 2 && l->hasInstNode ? K_INST : K_TRI, 1ull << l->seq);   // taken for dead up to here, as only these lanes read it (rtWalkLive)
    m->src[reg[k]] = 1ull << l->seq;
  }
}
int rtBlockGone(const RtLoop *loop, int nl, int b) { for (int l = 0; l < nl; l++) if (loop[l].phase12Blocks && loop[l].phase12Blocks[b]) return l + 1; return 0; }
// Whether the text goes from block u to block b: in a lowered loop the walk's blocks are passed through, and some branches take one side (structure.c within).
int rtTextGoes(const C *c, const RtLoop *loop, int nl, int u, int b) {
  for (int l = 0; l < nl; l++) {
    const Block *x = &c->block[u];
    if (x->nnext != 2) continue;
    if (loop[l].steer && loop[l].steer[u]) { if (x->next[loop[l].steer[u] - 1] != b) return 0; }
    else if (loop[l].phase12Blocks && loop[l].phase12Blocks[u] && u != loop[l].phase2Block) {
      int leaves[2];
      for (int k = 0; k < 2; k++) { const Block *t = &c->block[x->next[k]]; leaves[k] = t->rpo <= x->rpo || t->merge; }
      const int first = !leaves[0] && leaves[1];
      if (leaves[first] && x->next[first] != b) return 0;
    }
  }
  return 1;
}
// The ways rt.c and structure.c add to a loop of the 32-bit kind, four for each loop. -1: none.
static int added(const RtLoop *loop, int w, int *to) {
  const RtLoop *q = &loop[w / 4];
  const int from[4] = {q->header, q->triMergeBlock, q->innerHeader, q->header}, t[4] = {q->innerHeader, q->innerHeader, q->header, q->postMerge};
  *to = t[w % 4];
  return q->is32 ? from[w % 4] : -1;
}
// The number a loop's kept hit has in the plan, -1 when no read asks for it. The plan and structure() come to the loops in different orders, so RtLoop.seq isn't the same loop in both: the header is.
int rtKeptNo(const C *c, int header) {
  for (int l = 0; l < RT_LOOPS; l++) if (c->rtKept >> l & 1u && c->rtPlanOf[l] == header) return l;
  return -1;
}
// The plan for the loops given (rtPlanWords, and tests/unit/test_rt_words.c with loops of its own).
// The number of reads whose address may be made of either of two hits' nodes: with any the table is needed.
int rtPlanFlow(C *c, const RtLoop *loop, int nl) {
  const int nb = c->nblock;
  Marks *in = calloc((size_t)nb, sizeof *in), *out = calloc((size_t)nb, sizeof *out);
  uint8_t *seen = calloc((size_t)nb, 1);
  c->rtFollow = calloc((size_t)c->nop + 1, sizeof *c->rtFollow);
  if (!in || !out || !seen || !c->rtFollow) refuse(c, "oom in rtPlanFlow");
  Op *now = c->now;
  for (uint32_t k = 0; k < c->nop; k++) c->rtFollow[k] = (RtFollow){RT_NO_REG, RT_NO_REG, RT_NO_REG, 0, 0, 0, 0, 0};
  for (int l = 0; l < nl; l++) { loopMarks(&loop[l], &in[loop[l].is32 ? loop[l].innerHeader : loop[l].header]); c->rtPlanned[loop[l].header >> 6 & 63] |= 1ull << (loop[l].header & 63); c->rtPlanOf[loop[l].seq] = loop[l].header; }
  for (int chg = 1; chg;) {
    chg = 0;
    for (int k = 0; k < c->norder; k++) {
      const int b = c->order[k];
      const Block *u = &c->block[b];
      int reached = b == 0 || seen[b];
      for (int p = 0; p < u->nprev; p++) if (seen[u->prev[p]] && rtTextGoes(c, loop, nl, u->prev[p], b)) { joinMarks(&in[b], &out[u->prev[p]]); reached = 1; }
      for (int w = 0; w < 4 * nl; w++) {
        int to;
        const int from = added(loop, w, &to);
        if (from >= 0 && to == b && seen[from]) { joinMarks(&in[b], &out[from]); reached = 1; }
      }
      for (int l = 0; l < nl; l++) if (loop[l].header == b) for (unsigned r = 0; r < REGS; r++) in[b].src[r] |= in[b].src[r] << 32, in[b].old[r] |= in[b].old[r] << 32;   // another turn shows another hit: what was shown is the one kept, or nobody's
      if (!reached) continue;   // the program's own walk, which the ray unit does
      Marks m = in[b];
      if (rtBlockGone(loop, nl, b) || u->header) widen(&m);   // the blocks a walk stands for give the lanes back (EXEC = savedM), and so does a loop's top
      if (!rtBlockGone(loop, nl, b)) for (uint32_t o = 0; o < u->count; o++) {
        step(c, u->first + o, &m, &c->rtFollow[u->first + o]);
        for (int l = 0; !o && l < nl; l++) if (rtOnlyHits(c, &loop[l], u)) shownNow(&loop[l], &m);
      }
      if (joinMarks(&out[b], &m) || !seen[b]) chg = 1;
      seen[b] = 1;
    }
  }
  c->now = now;
  int lost = 0;   // a hit test the marks never came to: a loop of another shape than is told here
  for (int l = 0; l < nl; l++) lost += !loop[l].onlyHit && !(seen[loop[l].triCheckBlock] && seen[loop[l].triMergeBlock]);
  // Only companions some read asks for: backwards from the reads. A result nobody asks for takes none over.
  memset(c->rtHas, 0, sizeof c->rtHas); c->rtKept = 0;
  uint32_t reads = 0, two = 0, lanes = 0, n = 0, open = 0, weak = 0;
  uint8_t (*ask)[REGS] = calloc((size_t)nb, sizeof *ask);
  if (!ask) refuse(c, "oom in rtPlanWords");
  for (int chg = 1; chg;) {
    chg = 0;
    for (int k = c->norder - 1; k >= 0; k--) {
      const int b = c->order[k];
      const Block *u = &c->block[b];
      uint8_t d[REGS] = {0};
      for (int s = 0; s < u->nnext; s++) if (rtTextGoes(c, loop, nl, b, u->next[s])) for (unsigned r = 0; r < REGS; r++) d[r] |= ask[u->next[s]][r];
      for (int w = 0; w < 4 * nl; w++) { int to; if (added(loop, w, &to) == b && to >= 0) for (unsigned r = 0; r < REGS; r++) d[r] |= ask[to][r]; }
      if (!rtBlockGone(loop, nl, b)) for (uint32_t o = u->count; o-- > 0;) {
        const uint32_t at = u->first + o;
        RtFollow *f = &c->rtFollow[at];
        const Op *op = &c->op[at];
        f->want = f->dst != RT_NO_REG && d[f->dst];
        uint64_t use[4] = {0}, def[4] = {0};
        rtVgprs(&op->i, use, def);
        if (c->opKillsV[at]) for (unsigned v = 0; v < 256u; v++) if (vHas(def, v)) d[256u + v] = 0;
        for (unsigned r = 0; r < R_VCC; r++) if (regHas(&op->def, r)) d[r] = 0;
        if (f->want || (isLoad(&op->i) && f->a != RT_NO_REG)) { if (f->a != RT_NO_REG) d[f->a] = 1; if (f->b != RT_NO_REG) d[f->b] = 1; }
      }
      if (memcmp(d, ask[b], sizeof d)) { chg = 1; memcpy(ask[b], d, sizeof d); }
    }
  }
  for (int l = 0; l < nl; l++) for (unsigned r = 0; r < REGS; r++) c->rtHas[r] |= ask[loop[l].is32 ? loop[l].innerHeader : loop[l].header][r];
  for (uint32_t k = 0; k < c->nop; k++) {
    const RtFollow *f = &c->rtFollow[k];
    const int read = isLoad(&c->op[k].i) && f->a != RT_NO_REG;
    reads += (uint32_t)read; open += read && f->kind & K_OPEN;
    if (read) c->rtKept |= (uint32_t)(f->src >> 32);
    if (f->want) c->rtHas[f->dst] = 1;
    if (read || f->want) { if (f->a != RT_NO_REG) c->rtHas[f->a] = 1; if (f->b != RT_NO_REG) c->rtHas[f->b] = 1; }
  }
  free(ask);
  for (int b = 0; b < nb; b++) for (uint32_t o = 0; o < c->block[b].count; o++) {
    const RtFollow *f = &c->rtFollow[c->block[b].first + o];
    if (!f->want) continue;
    two += f->two == 1; weak += f->two == 2;
    int own = 0;   // where each lane tests its own hit, "the first lane's" is written as its own
    for (int l = 0; l < nl; l++) own |= loop[l].laneWise && rtDoms(c, loop[l].triCheckBlock, b) && !rtDoms(c, loop[l].triMergeBlock, b);
    if (f->lane && !own) { lanes++; textAdd(&c->decl, "// rt rule: %s in block %d takes a hit's node (%u) through another lane\n", c->op[c->block[b].first + o].i.row->name, b, f->kind); }
  }
  for (unsigned r = 0; r < REGS; r++) n += c->rtHas[r];
  c->rtWords = nl && !lanes && !lost;
  textAdd(&c->decl, "// rt rule: a hit's words go with %u registers, %u reads ask them; two nodes in one value %u, in the address of %u reads, one of them old %u; through another lane %u, loops not followed %d%s\n", n, reads, two, open, weak, lanes, lost, c->rtWords ? "" : ": the table stays");
  free(in); free(out); free(seen);
  return (int)open;
}

// The shaders whose kept hits are five numbers (gpucRtHitFew), by their code (as kStated, stated.h): in here only when it was faster and every recorded step came out the same byte for byte. It isn't
// a rule for all: a893c749 lost .003 to .005 ms by it, bbcbacae .007, and 9b3b4265 gained nothing, as every question looks the hit's nodes up again.
enum { RT_FEW = 1u, RT_OWN = 2u };   // choices for one shader: the hit as five numbers; flow.c's wider rule for a lane's own way (rtOwn)
static const struct { uint64_t hash; uint32_t words, what; } kRtChoice[] = {
  {0xead38add9ea85e08ull, 5216u, RT_FEW | RT_OWN},   // a403e76ec4754f54: .316 / .291 / .260 ms with neither / the first / both, on another step .355 / .329 / .289 (teach-rays-18)
  {0xdae50fc2de7a7f82ull, 9888u, RT_FEW | RT_OWN},   // a0ca56593b37d593: .269 / .252 / .233
};
void rtChoose(C *c) {
  c->rtFew = c->rtOwn = 0;
  if (!c->rtBranch) return;
  const gpuProgram *p = c->p;
  for (size_t k = 0; p->code && k < sizeof kRtChoice / sizeof *kRtChoice; k++) {
    if (p->words != kRtChoice[k].words) continue;
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < (size_t)p->words * 4u; i++) h = (h ^ ((const uint8_t *)p->code)[i]) * 0x100000001b3ull;
    if (h == kRtChoice[k].hash) c->rtFew = (kRtChoice[k].what & RT_FEW) != 0u, c->rtOwn = (kRtChoice[k].what & RT_OWN) != 0u;
  }
}
void rtPlanWords(C *c) {
  c->rtWords = 0;
  memset(c->rtPlanned, 0, sizeof c->rtPlanned);
  if (!c->rtNative || c->whole || c->nblock > 4096 || !c->opLiveV || !c->reducible || c->dual || c->readthrough || c->rawpages) return;
  RtLoop *loop = calloc(RT_LOOPS, sizeof *loop);
  uint8_t **body = calloc(RT_LOOPS, sizeof *body);
  if (!loop || !body) refuse(c, "oom in rtPlanWords");
  int nl = 0;
  // the loops as structure() will find them; what finding them changes is put back
  const uint32_t hw = c->usesHwRt, only = c->onlyHits;
  int head[RT_LOOPS];
  memcpy(head, c->rtHead, sizeof head);
  for (int k = 0; k < c->norder; k++) {
    const int b = c->order[k];
    int inside = 0;
    for (int l = 0; l < nl; l++) inside |= body[l][b];
    if (!c->block[b].header || inside) continue;
    uint8_t *in1 = rtLoopBody(c, b);
    if (nl < RT_LOOPS && in1 && rtAnalyzeLoop(c, b, in1, &loop[nl])) { body[nl++] = in1; continue; }
    free(in1);
  }
  c->usesHwRt = hw; c->onlyHits = only;
  memcpy(c->rtHead, head, sizeof head);
  if (c->rtBranch) rtWalkLive(c, loop, nl);
  if (rtPlanFlow(c, loop, nl)) c->rtWords = 0;
  if (!c->rtWords) memset(c->rtHas, 0, sizeof c->rtHas);
  for (int l = 0; l < nl; l++) { rtFreeLoop(&loop[l]); free(body[l]); }
  free(loop); free(body);
}

static const char *askHit(C *c, const char *h, unsigned kind, int k, int tri, unsigned words, const char *gva) {
  if (kind & K_TRI && !(kind & K_INST)) {
    if (k >= 12 && k <= 15) return tmp(c, "g_rt_tri(%s, %s, %du, %uu, n_)", h, gva, k, words);
    if (words == 1u) return tmp(c, "g_rt_tri1(%s, %s, n_)", h, gva);
  }
  if (((kind & K_ANY) == K_INST && k >= 12 && k != 16) || k == 28) return tmp(c, "g_rt_inst(%s, %s, %du, %uu, n_)", h, gva, k, words);
  if (k >= 12 && k <= 15 && kind & K_TRI)   // one of the two, the same word of either
    return tmp(c, "g_rt_%s(%s, %s, %du, %uu, n_) || g_rt_%s(%s, %s, %du, %uu, n_)", tri ? "tri" : "inst", h, gva, k, words, tri ? "inst" : "tri", h, gva, k, words);
  return tmp(c, "g_rt_field(%s, %s, %uu, %s, n_)", h, gva, words, kind & K_TRI ? "true" : "false");
}
// The question to the hits for the read being written: true when one has put the words into n_. NULL: no hit's node is in the address.
const char *rtHitWords(C *c, unsigned lo, unsigned sa, int off, unsigned words, const char *gva) {
  const RtFollow *f = &c->rtFollow[c->now - c->op];
  if (f->a == RT_NO_REG) return NULL;
  int tri = 0, why = 0;
  const int k = rtHitGuess(c, lo, sa, off, words, &tri, &why), shown = (uint32_t)f->src != 0;
  // Made-up triangle nodes of two meshes can lie at one address. Then the first one asked answers, so the order is the table's (rt.c g_rt_word): the one shown last, then the kept ones.
  const char *all = shown ? askHit(c, "rt_hc_", f->kind, k, tri, words, gva) : NULL;
  for (int l = 0; l < 32; l++) if (f->src >> (32 + l) & 1u) {
    const char *one = askHit(c, tmp(c, "rt_hk_%d_", l), f->kind, k, tri, words, gva);
    all = all ? tmp(c, "%s || %s", all, one) : one;
  }
  if (!all) refuse(c, "rt-native: a hit's node from no walk");
  return tmp(c, "(%s)", all);
}
void rtHitDeclare(const C *c, Text *t) {
  textAdd(t, "RtHit rt_hc_ = {};\n");
  for (int l = 0; l < 32; l++) if (c->rtKept >> l & 1u) textAdd(t, "RtHit rt_hk_%d_ = {};\n", l);
}
// Nodes and words as in rt.c g_rt_word. An empty companion has only zeros: it answers the first bytes of memory, where nothing is, with the 0 the guest reads there.
const char gpucRtHit[] =
    "struct RtHit { ulong inst, tri; uint4 triw; uint iid; const device GpuRtInstMeta *im; ulong rows; uint at; };\n"
    "XN_AI inline RtHit g_rt_hitof(const device GpuRtTlasEntry *te, const device GpuRtInstMeta *ma, uint n, uint iid, uint inst, uint tri, uint4 mw) {\n"
    "  RtHit s = {};\n"
    "  if (te == nullptr || ma == nullptr || iid >= n) return s;\n"
    "  const device GpuRtInstMeta &im = ma[iid];\n"
    "  s.iid = iid; s.im = &im; s.rows = te->pad; s.triw = mw; s.at = (tri >> 3) - 1u;\n"
    "  s.inst = (te->guest_va + (ulong(inst >> 3) << 6)) & 0xfffffffffful;\n"
    "  s.tri = ((ulong(im.blas_base_shr8) << 8) + (ulong(tri >> 3) << 6)) & 0xfffffffffful;\n"
    "  return s;\n"
    "}\n"
    "XN_AI inline uint g_rt_iw(thread const RtHit &h, uint k) { return k == 12u ? h.im->word0 : k == 13u ? h.im->word1 : k == 14u ? 0u : h.im->blas_base_shr8; }\n"
    "XN_AI inline bool g_rt_inst(thread const RtHit &h, ulong va, uint k, uint words, thread uint4 &v) {\n"
    "  if (h.inst == 0ul || (va & 0xfffffffffcul) != h.inst + 4ul * k) return false;\n"
    "  if (k == 28u) v.x = h.iid; else for (uint w = 0u; w < words; w++) { uint q = k + w; v[w] = q == 12u ? h.im->word0 : q == 13u ? h.im->word1 : q == 14u ? 0u : h.im->blas_base_shr8; }\n"
    "  return true;\n"
    "}\n"
    "XN_AI inline bool g_rt_tri(thread const RtHit &h, ulong va, uint k, uint words, thread uint4 &v) {\n"
    "  if (h.inst == 0ul || (va & 0xfffffffffcul) != h.tri + 4ul * k) return false;\n"
    "  for (uint w = 0u; w < words; w++) v[w] = h.triw[(k + w) & 3u];\n"
    "  return true;\n"
    "}\n"
    "inline bool g_rt_ftri(thread const RtHit &h, ulong va, thread uint &v) {\n"
    "  ulong d = va - h.tri; uint k = uint(d) >> 2;\n"
    "  if (d >= 0x40ul) return false;\n"
    "  if (k >= 12u) { v = k < 14u ? (k == 12u ? h.triw.x : h.triw.y) : k == 14u ? h.triw.z : h.triw.w; return true; }\n"
    "  if (h.im->blas_geom_bases == 0ul || !g_rt_made(*h.im, h.at)) return false;\n"
    "  v = k < 9u ? ((const device uint *)h.im->blas_geom_bases)[9u * h.at + k] : 0u; return true;\n"   // no fourth vertex
    "}\n"
    "inline bool g_rt_finst(thread const RtHit &h, ulong va, thread uint &v) {\n"
    "  ulong d = va - h.inst; uint k = uint(d) >> 2;\n"
    "  if (d >= 0x80ul) return false;\n"
    "  if (k >= 12u && k < 16u) { v = k == 12u ? h.im->word0 : k == 13u ? h.im->word1 : k == 14u ? 0u : h.im->blas_base_shr8; return true; }\n"
    "  if (k == 28u) { v = h.iid; return true; }\n"
    "  if (k < 12u && h.rows != 0ul) { v = ((const device uint *)h.rows)[12u * h.iid + k]; return true; }\n"
    "  return false;\n"
    "}\n"
    // Made-up triangle nodes aren't at places of their own: a large mesh's reach into the next one's. So the kind of node the address is made of is asked first.
    "inline bool g_rt_field1(RtHit h, ulong va, bool tri, thread uint &v) {\n"
    "  va &= 0xfffffffffcul;\n"
    "  if (h.im == nullptr) return false;\n"
    "  if (tri ? g_rt_ftri(h, va, v) || g_rt_finst(h, va, v) : g_rt_finst(h, va, v) || g_rt_ftri(h, va, v)) return true;\n"
    "  if (va == (ulong(h.im->blas_base_shr8) << 8) + 0x3cul && va - h.inst >= 0x80ul && g_rt_made(*h.im, h.at)) { v = 0x007f7f7fu; return true; }\n"   // as g_rt_word: an address in the instance's node is the node's
    "  return false;\n"
    "}\n"
    "XN_AI inline bool g_rt_tri1(thread const RtHit &h, ulong va, thread uint4 &v) {\n"
    "  ulong d = (va & 0xfffffffffcul) - h.tri - 0x30ul; uint k = uint(d) >> 2;\n"
    "  if (h.inst != 0ul && d < 16ul) { v.x = k < 2u ? (k == 0u ? h.triw.x : h.triw.y) : k == 2u ? h.triw.z : h.triw.w; return true; }\n"
    "  uint w = 0u; if (!g_rt_field1(h, va, true, w)) return false;\n"
    "  v.x = w; return true;\n"
    "}\n"
    "inline bool g_rt_field(RtHit h, ulong va, uint words, bool tri, thread uint4 &v) {\n"   // all of them or none
    "  v = uint4(0u);\n"
    "  for (uint k = 0u; k < words; k++) { uint w = 0u; if (!g_rt_field1(h, va + 4ul * k, tri, w)) return false; v[k] = w; }\n"
    "  return true;\n"
    "}\n"
    "inline uint g_rt_mem(ulong t, constant gpuEnv &env) { return *(device const uint *)g_host(t & ~3ul, WINDOW); }\n";
// A hit is kept as the numbers it is known by (which structure, instance, mesh, triangle): five words, as a shader carries its hits across the next ray searches. Where its nodes lie and what is in them is
// looked up when a read asks, as rt.c g_rt_fill_cand and g_rt_word have it. A triangle node that isn't made up is in the guest's memory: g_rt_tw then answers no and the read goes there by itself.
const char gpucRtHitFew[] =
    "struct RtHit { const device GpuRtTlasEntry *te; uint iid, gid, pid; };\n"
    "XN_AI inline RtHit g_rt_hitof(const device GpuRtTlasEntry *te, const device GpuRtInstMeta *ma, uint n, uint iid, uint gid, uint pid) {\n"
    "  RtHit h = {};\n"
    "  if (te != nullptr && ma != nullptr && iid < n) { h.te = te; h.iid = iid; h.gid = gid; h.pid = pid; }\n"
    "  return h;\n"
    "}\n"
    "XN_AI inline const device GpuRtInstMeta &g_rt_im(thread const RtHit &h) { return ((const device GpuRtInstMeta *)h.te->inst_meta_gpu)[h.iid]; }\n"
    "XN_AI inline uint g_rt_at(thread const RtHit &h) { return (h.gid != 0u ? g_rt_im(h).blas_geom_count : 0u) + h.pid; }\n"
    "XN_AI inline uint g_rt_entry(thread const RtHit &h) { const device GpuRtInstMeta &im = g_rt_im(h); uint at = g_rt_at(h); return im.blas_prim_ptrs != 0ul && at < im.blas_total_tris ? ((const device uint *)im.blas_prim_ptrs)[at] : 0u; }\n"
    "XN_AI inline ulong g_rt_iat(thread const RtHit &h) { uint n = g_rt_im(h).inst_node_ptr; return (h.te->guest_va + (ulong((n == 0xffffffffu ? ((2u * h.iid + 2u) << 3) | 6u : n) >> 3) << 6)) & 0xfffffffffful; }\n"
    "XN_AI inline ulong g_rt_tat(thread const RtHit &h) { uint p = g_rt_entry(h); return ((ulong(g_rt_im(h).blas_base_shr8) << 8) + (ulong((p & 0x80000000u) != 0u ? g_rt_at(h) + 1u : p >= 8u ? p >> 3 : 1u) << 6)) & 0xfffffffffful; }\n"
    "XN_AI inline bool g_rt_tw(thread const RtHit &h, thread uint4 &w) {\n"
    "  uint p = g_rt_entry(h);\n"
    "  if (p >= 8u && (p & 0x80000000u) == 0u) return false;\n"
    "  w = (p & 0x80000000u) != 0u ? uint4((((p >> 17) & 0x3fffu) << 8) | (h.gid == 0u && (g_rt_im(h).pad & 2ul) != 0ul ? 1u : 0u), p & 0x1ffffu, p & 0x1ffffu, 0x09090909u) : uint4((h.gid << 8) | 1u, h.pid, h.pid, 0x09090909u);\n"
    "  return true;\n"
    "}\n"
    "XN_AI inline uint g_rt_iw(thread const RtHit &h, uint k) { const device GpuRtInstMeta &im = g_rt_im(h); return k == 12u ? im.word0 : k == 13u ? im.word1 : k == 14u ? 0u : im.blas_base_shr8; }\n"
    "XN_AI inline bool g_rt_inst(thread const RtHit &h, ulong va, uint k, uint words, thread uint4 &v) {\n"
    "  if (h.te == nullptr || (va & 0xfffffffffcul) != g_rt_iat(h) + 4ul * k) return false;\n"
    "  if (k == 28u) v.x = h.iid; else for (uint w = 0u; w < words; w++) v[w] = g_rt_iw(h, k + w);\n"
    "  return true;\n"
    "}\n"
    "XN_AI inline bool g_rt_tri(thread const RtHit &h, ulong va, uint k, uint words, thread uint4 &v) {\n"
    "  uint4 t = 0u;\n"
    "  if (h.te == nullptr || (va & 0xfffffffffcul) != g_rt_tat(h) + 4ul * k || !g_rt_tw(h, t)) return false;\n"
    "  for (uint w = 0u; w < words; w++) v[w] = t[(k + w) & 3u];\n"
    "  return true;\n"
    "}\n"
    "inline bool g_rt_ftri(thread const RtHit &h, ulong va, thread uint &v) {\n"
    "  ulong d = va - g_rt_tat(h); uint k = uint(d) >> 2; uint4 t = 0u;\n"
    "  if (d >= 0x40ul) return false;\n"
    "  if (k >= 12u) { if (!g_rt_tw(h, t)) return false; v = t[k & 3u]; return true; }\n"
    "  if (g_rt_im(h).blas_geom_bases == 0ul || !g_rt_made(g_rt_im(h), g_rt_at(h))) return false;\n"
    "  v = k < 9u ? ((const device uint *)g_rt_im(h).blas_geom_bases)[9u * g_rt_at(h) + k] : 0u; return true;\n"
    "}\n"
    "inline bool g_rt_finst(thread const RtHit &h, ulong va, thread uint &v) {\n"
    "  ulong d = va - g_rt_iat(h); uint k = uint(d) >> 2;\n"
    "  if (d >= 0x80ul) return false;\n"
    "  if (k >= 12u && k < 16u) { v = g_rt_iw(h, k); return true; }\n"
    "  if (k == 28u) { v = h.iid; return true; }\n"
    "  if (k < 12u && h.te->pad != 0ul) { v = ((const device uint *)h.te->pad)[12u * h.iid + k]; return true; }\n"
    "  return false;\n"
    "}\n"
    // Made-up triangle nodes aren't at places of their own: a large mesh's reach into the next one's. So the kind of node the address is made of is asked first.
    "inline bool g_rt_field1(RtHit h, ulong va, bool tri, thread uint &v) {\n"
    "  va &= 0xfffffffffcul;\n"
    "  if (h.te == nullptr) return false;\n"
    "  if (tri ? g_rt_ftri(h, va, v) || g_rt_finst(h, va, v) : g_rt_finst(h, va, v) || g_rt_ftri(h, va, v)) return true;\n"
    "  if (va == (ulong(g_rt_im(h).blas_base_shr8) << 8) + 0x3cul && va - g_rt_iat(h) >= 0x80ul && g_rt_made(g_rt_im(h), g_rt_at(h))) { v = 0x007f7f7fu; return true; }\n"
    "  return false;\n"
    "}\n"
    "XN_AI inline bool g_rt_tri1(thread const RtHit &h, ulong va, thread uint4 &v) {\n"
    "  if (h.te == nullptr) return false;\n"
    "  ulong d = (va & 0xfffffffffcul) - g_rt_tat(h) - 0x30ul; uint4 t = 0u;\n"
    "  if (d < 16ul) { if (!g_rt_tw(h, t)) return false; v.x = t[(uint(d) >> 2) & 3u]; return true; }\n"
    "  uint w = 0u; if (!g_rt_field1(h, va, true, w)) return false;\n"
    "  v.x = w; return true;\n"
    "}\n"
    "inline bool g_rt_field(RtHit h, ulong va, uint words, bool tri, thread uint4 &v) {\n"
    "  v = uint4(0u);\n"
    "  for (uint k = 0u; k < words; k++) { uint w = 0u; if (!g_rt_field1(h, va + 4ul * k, tri, w)) return false; v[k] = w; }\n"
    "  return true;\n"
    "}\n"
    "inline uint g_rt_mem(ulong t, constant gpuEnv &env) { return *(device const uint *)g_host(t & ~3ul, WINDOW); }\n";
