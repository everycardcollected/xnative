// Turns written out: a loop that goes round a number of times known from the program alone, and that names its vector registers by the turn (v_movrel*), becomes that many copies in a row. Each copy then
// has its register numbers fixed, where one loop needs a choice among all registers of the program at every such move (6e352814, a blur of 13 reads: 214 selects, 59 values carried round).
// Exact without a proof about values: the same instructions run in the same order. The number of turns comes from whole-number scalar instructions with known inputs; a wave has one scalar register file, so
// all lanes go round together. Only edges change: the way back leads to the next copy, and a branch whose answer is known in its turn becomes a jump.
#include "gpuc.h"

enum { UR_TURNS = 64, UR_OPS = 4000, UR_BLOCKS = 256 };   // at most: turns, instructions in all copies together, blocks of the loop
int unrollPlant;   // only for the unit test: 1 a turn too few, 2 an instruction that writes a register is not noticed
typedef struct { uint8_t here, ok[R_COUNT]; uint32_t v[R_COUNT]; } Known;   // here: the turn comes by; which scalar registers are known

static int known(const Known *k, const Inst *i, unsigned s, uint32_t *v) {
  if (s < R_VCC || s == R_M0) { *v = k->v[s]; return k->ok[s]; }
  if (s >= 128u && s <= 192u) { *v = s - 128u; return 1; }
  if (s >= 193u && s <= 208u) { *v = 0u - (s - 192u); return 1; }
  if (s == 255u) { *v = i->literal; return 1; }
  return 0;
}
static int compare(const char *how, uint32_t a, uint32_t b, uint32_t *r) {   // "eq_u32"
  if (strlen(how) != 6u || (strcmp(how + 2, "_u32") && strcmp(how + 2, "_i32"))) return 0;
  const int64_t x = how[3] == 'u' ? (int64_t)a : (int64_t)(int32_t)a, y = how[3] == 'u' ? (int64_t)b : (int64_t)(int32_t)b;
  if (!strncmp(how, "eq", 2)) *r = x == y;
  else if (!strncmp(how, "lg", 2)) *r = x != y;
  else if (!strncmp(how, "gt", 2)) *r = x > y;
  else if (!strncmp(how, "ge", 2)) *r = x >= y;
  else if (!strncmp(how, "lt", 2)) *r = x < y;
  else if (!strncmp(how, "le", 2)) *r = x <= y;
  else return 0;
  return 1;
}
static void step(Known *k, const Op *o) {
  const Inst *i = &o->i;
  const char *n = i->row->name;
  const int e = i->row->enc;
  uint32_t a = 0, b = 0, r = 0, scc = 0;
  int knows = 0, knowsScc = 0;
  unsigned d = instField(i, 16, 7);
  if (e == E_SOP1 && !strcmp(n, "s_mov_b32")) knows = known(k, i, instField(i, 0, 8), &r);
  else if (e == E_SOPK) {
    const uint32_t imm = (uint32_t)(int32_t)(int16_t)instField(i, 0, 16);
    if (!strcmp(n, "s_movk_i32")) knows = 1, r = imm;
    else if (!strcmp(n, "s_addk_i32") && known(k, i, d, &a)) { r = a + imm; scc = (~(a ^ imm) & (a ^ r)) >> 31; knows = knowsScc = 1; }
    else if (!strncmp(n, "s_cmpk_", 7) && known(k, i, d, &a)) knowsScc = compare(n + 7, a, strstr(n, "_u32") ? imm & 0xffffu : imm, &scc);
  } else if (e == E_SOPC && !strncmp(n, "s_cmp_", 6)) knowsScc = known(k, i, instField(i, 0, 8), &a) && known(k, i, instField(i, 8, 8), &b) && compare(n + 6, a, b, &scc);
  else if (e == E_SOP2 && known(k, i, instField(i, 0, 8), &a) && known(k, i, instField(i, 8, 8), &b)) {
    knows = knowsScc = 1;
    if (!strcmp(n, "s_add_u32")) r = a + b, scc = r < a;
    else if (!strcmp(n, "s_add_i32")) r = a + b, scc = (~(a ^ b) & (a ^ r)) >> 31;
    else if (!strcmp(n, "s_sub_u32")) r = a - b, scc = b > a;
    else if (!strcmp(n, "s_sub_i32")) r = a - b, scc = ((a ^ b) & (a ^ r)) >> 31;
    else if (!strcmp(n, "s_lshl_b32")) r = a << (b & 31u), scc = r != 0u;
    else if (!strcmp(n, "s_lshr_b32")) r = a >> (b & 31u), scc = r != 0u;
    else knows = knowsScc = 0;
  }
  if (unrollPlant != 2 || knows || knowsScc) for (unsigned x = 0; x < R_COUNT; x++) if (regHas(&o->def, x)) k->ok[x] = 0;
  if (knows && (d < R_VCC || d == R_M0)) k->ok[d] = 1, k->v[d] = r;
  if (knowsScc) k->ok[R_SCC] = 1, k->v[R_SCC] = scc;
}
static void meet(Known *to, const Known *k) {
  if (!to->here) { *to = *k; to->here = 1; return; }
  for (unsigned x = 0; x < R_COUNT; x++) to->ok[x] &= k->ok[x] && to->v[x] == k->v[x];
}
// Which way the branch at the end of a block goes: 0 or 1 (next[0], next[1]), -1 not known.
static int goes(const Known *k, const Op *last, const Block *b) {
  if (b->nnext != 2) return 0;
  const char *n = last->i.row->name;
  if ((strcmp(n, "s_cbranch_scc0") && strcmp(n, "s_cbranch_scc1")) || !k->ok[R_SCC]) return -1;
  return (k->v[R_SCC] != 0u) == (n[13] == '1') ? 0 : 1;
}

// Blocks no way leads to any more go, as a program that was read has none; then who comes before whom.
static void tidy(C *c) {
  int *at = malloc((size_t)c->nblock * sizeof *at), *todo = malloc((size_t)c->nblock * sizeof *todo), top = 0, n = 0;
  if (!at || !todo) { free(at); free(todo); refuse(c, "out of memory"); }
  for (int b = 0; b < c->nblock; b++) at[b] = -1;
  todo[top++] = 0; at[0] = 0;
  while (top) { const Block *b = &c->block[todo[--top]]; for (int j = 0; j < b->nnext; j++) if (at[b->next[j]] < 0) at[b->next[j]] = 0, todo[top++] = b->next[j]; }
  for (int b = 0; b < c->nblock; b++) if (at[b] >= 0) at[b] = n++;
  for (int b = 0; b < c->nblock; b++) {
    if (at[b] < 0) { free(c->block[b].prev); continue; }
    Block x = c->block[b];
    x.nprev = 0;
    for (int j = 0; j < x.nnext; j++) x.next[j] = at[x.next[j]];
    c->block[at[b]] = x;
  }
  c->nblock = n;
  free(at); free(todo);
  for (int b = 0; b < n; b++) for (int j = 0; j < c->block[b].nnext; j++) {
    Block *t = &c->block[c->block[b].next[j]];
    int *p = realloc(t->prev, (size_t)(t->nprev + 1) * sizeof *p);
    if (!p) refuse(c, "out of memory");
    t->prev = p; t->prev[t->nprev++] = b;
  }
}

// The loop with the way back from block `last` to `head`: 1 when it was written out.
static int unrollOne(C *c, int head, int last) {
  int *body = malloc((size_t)c->nblock * sizeof *body), nb = 0, ok = 0, turns = 0, *pos = malloc((size_t)c->nblock * sizeof *pos), *seq = malloc((size_t)c->nblock * sizeof *seq), nseq = 0, way[256], nway = 0;
  int8_t *dir = NULL; Known *in = NULL; uint32_t ops = 0; int moves = 0;
  if (!body || !pos || !seq) goto done;
  for (int b = 0; b < c->nblock; b++) pos[b] = -1;
  body[nb++] = head; pos[head] = 0;
  if (last != head) body[nb] = last, pos[last] = nb++;
  for (int k = 1; k < nb; k++) for (int j = 0; j < c->block[body[k]].nprev; j++) {
    const int p = c->block[body[k]].prev[j];
    if (c->block[p].rpo < 0 || pos[p] >= 0) continue;
    if (p == 0 || nb >= UR_BLOCKS) goto done;   // a second way in
    body[nb] = p; pos[p] = nb++;
  }
  // the blocks of a turn in an order in which each comes after all before it; none means a loop within
  for (int more = 1; more;) {
    more = 0;
    for (int k = 0; k < nb; k++) {
      int ready = body[k] >= 0;
      if (ready && body[k] != head) for (int j = 0; j < c->block[body[k]].nprev && ready; j++) {
        const int p = c->block[body[k]].prev[j];
        if (c->block[p].rpo < 0) continue;
        if (pos[p] < 0) goto done;
        ready = body[pos[p]] < 0;
      }
      if (ready) seq[nseq++] = body[k], body[k] = -1, more = 1;
    }
  }
  if (nseq != nb) goto done;
  for (int s = 0; s < nb; s++) pos[seq[s]] = s;
  for (int s = 0; s < nb; s++) {
    const Block *b = &c->block[seq[s]];
    for (uint32_t k = 0; k < b->count; k++) {
      const char *n = c->op[b->first + k].i.row->name;
      moves |= !strncmp(n, "v_movrel", 8);
      if (!strncmp(n, "s_getpc", 7) || !strncmp(n, "s_setpc", 7) || !strncmp(n, "s_swappc", 8) || !strncmp(n, "s_call", 6) || strstr(n, "subvector")) goto done;
    }
    ops += b->count;
    for (int j = 0; j < b->nnext; j++) if (b->next[j] == head && seq[s] != last) goto done;   // one way back
  }
  if (!moves) goto done;
  // what is known before the loop: along the one way that leads to it
  if (!(in = calloc((size_t)nb + 1u, sizeof *in)) || !(dir = malloc((size_t)nb * UR_TURNS))) goto done;
  memset(dir, -2, (size_t)nb * UR_TURNS);
  for (int b = head, from = -1; nway < 256; b = from) {
    from = -1;
    for (int j = 0; j < c->block[b].nprev; j++) { const int p = c->block[b].prev[j]; if (c->block[p].rpo < 0 || (b == head && p == last)) continue; if (from >= 0 && from != p) { from = -2; break; } from = p; }
    if (b == head && from < 0) goto done;   // two ways in, or none
    if (from < 0) break;
    for (int j = 0; j < nway; j++) if (way[j] == from) goto done;
    way[nway++] = from;
  }
  Known *next = &in[nb];   // what the next turn begins with
  next->here = 1;
  for (int j = nway - 1; j >= 0; j--) for (uint32_t k = 0; k < c->block[way[j]].count; k++) step(next, &c->op[c->block[way[j]].first + k]);
  for (; next->here && turns < UR_TURNS && (uint32_t)(turns + 1) * ops <= UR_OPS; turns++) {
    for (int s = 1; s < nb; s++) in[s].here = 0;
    in[0] = *next; next->here = 0;
    for (int s = 0; s < nb; s++) {
      if (!in[s].here) continue;
      const Block *b = &c->block[seq[s]];
      for (uint32_t k = 0; k < b->count; k++) step(&in[s], &c->op[b->first + k]);
      const int g = goes(&in[s], &c->op[b->first + b->count - 1u], b);
      dir[(size_t)turns * (size_t)nb + (size_t)s] = (int8_t)g;
      for (int j = 0; j < b->nnext; j++) {
        if (g >= 0 && j != g) continue;
        const int to = b->next[j];
        if (to == head) meet(next, &in[s]);
        else if (pos[to] >= 0) meet(&in[pos[to]], &in[s]);
      }
    }
  }
  if (next->here || turns < 2) goto done;
  if (unrollPlant == 1) turns--;
  // the copies: turn 0 stays where it is
  const uint32_t code = 0xbf820000u; Inst jump;
  Op *op = realloc(c->op, (c->nop + (size_t)(turns - 1) * ops) * sizeof *op);
  if (op) c->op = op;
  Block *bl = realloc(c->block, ((size_t)c->nblock + (size_t)(turns - 1) * (size_t)nb) * sizeof *bl);
  if (bl) c->block = bl;
  if (!op || !bl || !instDecode(&code, 1u, &jump)) goto done;
  const int base = c->nblock;
  if (!c->ownOps) c->ownOps = c->nop;
  for (int t = 1; t < turns; t++) for (int s = 0; s < nb; s++) {
    Block *b = &c->block[c->nblock];
    *b = c->block[seq[s]]; b->prev = NULL; b->nprev = 0; b->first = c->nop;
    memcpy(&c->op[c->nop], &c->op[c->block[seq[s]].first], b->count * sizeof *c->op);
    c->nop += b->count; c->nblock++;
  }
  for (int t = turns - 1; t >= 0; t--) for (int s = 0; s < nb; s++) {
    Block *b = &c->block[t ? base + (t - 1) * nb + s : seq[s]];
    const int g = dir[(size_t)t * (size_t)nb + (size_t)s];
    if (g == -2) { b->nnext = 0; continue; }   // not reached in this turn
    if (b->nnext == 2 && g >= 0) { b->next[0] = b->next[g]; b->nnext = 1; Op *o = &c->op[b->first + b->count - 1u]; o->i = jump; memset(&o->use, 0, sizeof o->use); memset(&o->def, 0, sizeof o->def); }
    for (int j = 0; j < b->nnext; j++) {
      const int to = b->next[j];
      if (to == head) b->next[j] = t + 1 < turns ? base + t * nb : head;
      else if (pos[to] >= 0 && t) b->next[j] = base + (t - 1) * nb + pos[to];
    }
  }
  tidy(c);
  ok = 1;
done:
  free(body); free(pos); free(seq); free(dir); free(in);
  return ok;
}

// Called when the registers each instruction uses are known and nothing else is. rpo holds the order of a walk through the program; returns 1 when the blocks changed and the walk has to be done again.
int programUnroll(C *c) {
  if (!(c->p->flags & GPU_F_PROVEN) || (c->p->stage != GPU_PIXEL && c->p->stage != GPU_COMPUTE) || c->rtNative || c->rawpages || c->readthrough || c->tg64 || c->dual) return 0;
  int any = 0;
  for (uint32_t k = 0; k < c->nop && !any; k++) any = !strncmp(c->op[k].i.row->name, "v_movrel", 8);
  if (!any) return 0;
  for (int b = 0; b < c->nblock; b++) for (int j = 0; j < c->block[b].nnext; j++) {
    const int h = c->block[b].next[j];
    if (c->block[b].rpo >= 0 && c->block[h].rpo <= c->block[b].rpo && unrollOne(c, h, b)) return 1;
  }
  return 0;
}
