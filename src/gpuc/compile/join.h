// join.h: SHADER_FORM_JOIN. A console program that holds the same long stretch twice, once for each of two sets of lanes:
//
//     M = exec; [exec: the first set]  S = exec; [some of them]  jump to E if there are none (the gate);  X
//  E: exec = S; exec = M and not exec; jump to END if there are none;  X again, with registers of its own inside
//  END:
//
// The console runs one copy after the other. For 64 lanes of ours that is the whole price twice. Here the lanes of both sets go through the second copy together, in the console's own code, before anything is translated.
// What a lane works out for itself is the same then. What it hears from others isn't, so a question "is any lane of this mask there?" with a body behind it is asked for each set by itself, and only the lanes of a set that got a yes go on.
//
// This file only finds the shape and writes the few instructions. That both copies do the same, that nothing else in them hears from other lanes in a way that tells, that a lane which stays behind at a question
// misses nothing, and that no scalar register written in the copies is read behind them, is a proof for one program: it is made once, and the program's row in xn_heavy.h, which holds the hash of its code, asks for this form. Anything that isn't exactly this shape stays as it is.
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../gpu.h"
#include "../decode.h"

enum { JOIN_EXEC = 126, JOIN_MAX_ASKS = 8, JOIN_ROOM = 4 + 10 * JOIN_MAX_ASKS };
typedef struct { uint32_t gate, first, els, second, end, asks, ask[JOIN_MAX_ASKS], added, regs; } JoinPlan;   // in words: the gate, the first copy, the else, the second copy, behind it; the questions; what was written

static uint32_t joinS1(uint32_t op, uint32_t d, uint32_t a) { return 0xbe800000u | d << 16 | op << 8 | a; }
static uint32_t joinS2(uint32_t op, uint32_t d, uint32_t a, uint32_t b) { return 0x80000000u | op << 23 | d << 16 | b << 8 | a; }
static uint32_t joinTo(uint32_t op, uint32_t from, uint32_t to) { return 0xbf800000u | op << 16 | ((to - from - 1u) & 0xffffu); }
enum { JOIN_MOV = 4, JOIN_BCNT = 16, JOIN_CSEL = 11, JOIN_AND = 15, JOIN_OR = 17, JOIN_ANDN2 = 21, JOIN_BRANCH = 2, JOIN_SCC0 = 4, JOIN_EXECZ = 8 };
static int joinIsS1(uint32_t w, uint32_t op, uint32_t *d, uint32_t *a) { if ((w & 0xff80ff00u) != (0xbe800000u | op << 8)) return 0; *d = w >> 16 & 0x7fu; *a = w & 0xffu; return 1; }
static int joinIsS2(uint32_t w, uint32_t op, uint32_t *d, uint32_t *a, uint32_t *b) { if ((w & 0xff800000u) != (0x80000000u | op << 23)) return 0; *d = w >> 16 & 0x7fu; *a = w & 0xffu; *b = w >> 8 & 0xffu; return 1; }
static int joinJump(uint32_t w, uint32_t at, uint32_t *op, uint32_t *to) {   // s_branch and the six s_cbranch
  if ((w & 0xff800000u) != 0xbf800000u) return 0;
  *op = w >> 16 & 0x7fu; *to = at + 1u + (uint32_t)(int32_t)(int16_t)(w & 0xffffu);
  return *op == JOIN_BRANCH || (*op >= JOIN_SCC0 && *op <= 9u);
}
static int joinNo(char why[160], const char *t, uint32_t at) { snprintf(why, 160, "%s, 0x%x", t, at * 4u); return 0; }

// Does the instruction write scalar register r or r + 1 as a pair? Only as far as it is asked here: SOP1, SOP2, SOPK and scalar loads; a compare that names a pair writes it too.
static int joinWrites(const Inst *i, uint32_t w0, uint32_t r) {
  uint32_t d = 0, n = 0;
  if ((w0 & 0xff800000u) == 0xbe800000u) { d = w0 >> 16 & 0x7fu; n = 2; }
  else if ((w0 & 0xff800000u) == 0xbf800000u || (w0 & 0xff800000u) == 0xbf000000u) return 0;   // SOPP, SOPC
  else if ((w0 & 0xc0000000u) == 0x80000000u) { d = w0 >> 16 & 0x7fu; n = 2; }
  else if ((w0 >> 26) == 0x3du) { d = w0 >> 6 & 0x7fu; n = 16; }   // SMEM
  else if ((w0 >> 26) == 0x35u) { d = w0 & 0xffu; const uint32_t carry = w0 >> 8 & 0x7fu; if (carry + 1u >= r && carry <= r + 1u) return 1; n = d < 106u && !strncmp(i->row->name, "v_cmp", 5) ? 2u : 0u; }   // VOP3: a compare's mask, a carry
  else if (!strncmp(i->row->name, "v_readfirstlane", 15) || !strncmp(i->row->name, "v_readlane", 10)) { d = w0 >> 17 & 0xffu; n = 1; }
  return n && d <= r + 1u && d + n > r;
}

// 1: the plan stands and the code is changed (in place; the new instructions go where the padding behind the end was). 0: the code is as before, why says what was missing.
static int joinCopies(uint32_t *c, uint32_t words, uint32_t sgprs, JoinPlan *plan, char why[160]) {
  JoinPlan p = {0}; int ok = 0; why[0] = 0;
  uint32_t *at = malloc((size_t)(words + 1u) * sizeof *at); uint8_t *is = calloc(words + 1u, 1u);   // where instructions begin
  uint32_t n = 0, last = 0;
  if (!at || !is) { joinNo(why, "no memory", 0); goto out; }
  for (uint32_t w = 0; w < words;) {
    if (c[w] == 0xbf9f0000u) break;   // s_code_end
    Inst i; if (!instDecode(c + w, words - w, &i)) { joinNo(why, "an instruction that is not known", w); goto out; }
    at[n++] = w; is[w] = 1; if (c[w] == 0xbf810000u) last = w;
    w += i.words;
  }
  if (!n || at[n - 1u] != last) { joinNo(why, "no end", last); goto out; }
  // the else, one only, and the gate that leads to it, one only
  uint32_t sS = 0, sM = 0;
  for (uint32_t k = 0; k + 2u < n; k++) {
    uint32_t d, a, b, d2, op, to, gate = 0, gates = 0;
    if (!joinIsS1(c[at[k]], JOIN_MOV, &d, &a) || d != JOIN_EXEC || a >= 104u || !joinIsS2(c[at[k + 1u]], JOIN_ANDN2, &d2, &b, &op) || d2 != JOIN_EXEC || op != JOIN_EXEC || b >= 104u) continue;
    if (!joinJump(c[at[k + 2u]], at[k + 2u], &op, &to) || op != JOIN_EXECZ || to <= at[k + 2u] || to >= words || !is[to]) continue;
    for (uint32_t g = 0; g < k; g++) { uint32_t o, t; if (joinJump(c[at[g]], at[g], &o, &t) && t == at[k]) { gates += o == JOIN_EXECZ ? 1u : 2u; gate = at[g]; } }
    const uint32_t one = at[k] - gate, two = to - at[k + 2u];
    if (gates != 1u || one < 512u || one > two + two / 4u || two > one + one / 4u) continue;   // short ones are not worth it, and copies are about as long as each other
    if (p.gate) { joinNo(why, "more than one pair of copies", gate); goto out; }
    p.gate = gate; p.first = gate + 1u; p.els = at[k]; p.second = at[k + 2u] + 1u; p.end = to; sS = a; sM = b;
  }
  if (!p.gate) { joinNo(why, "no two copies", 0); goto out; }
  {
    // S and M are exec, kept, and nothing writes them between there and the gate
    uint32_t gotS = 0, gotM = 0, d, a;
    for (uint32_t k = 0; k < n && at[k] < p.gate; k++) {
      Inst i; (void)instDecode(c + at[k], words - at[k], &i);
      const int save = joinIsS1(c[at[k]], JOIN_MOV, &d, &a) && a == JOIN_EXEC;
      if (joinWrites(&i, c[at[k]], sS)) gotS = save && d == sS ? at[k] : 0u;
      if (joinWrites(&i, c[at[k]], sM)) gotM = save && d == sM ? at[k] : 0u;
    }
    if (!gotS || !gotM || gotM >= gotS || sS == sM) { joinNo(why, "the masks are not kept as expected", p.gate); goto out; }
    // nobody jumps into either copy from outside, past the place where the second one begins, or into the way from the masks to the gate; what leaves the second copy goes to its end
    for (uint32_t k = 0; k < n; k++) {
      uint32_t op, to; if (!joinJump(c[at[k]], at[k], &op, &to)) continue;
      const int in1 = at[k] >= p.first && at[k] < p.els, in2 = at[k] >= p.second && at[k] < p.end;
      if ((to >= p.second && to < p.end && !in2) || (to >= p.first && to < p.els && !in1)) { joinNo(why, "a way into a copy from outside", at[k]); goto out; }
      if (in2 && (to < p.second || to > p.end)) { joinNo(why, "a way out of the second copy", at[k]); goto out; }
      if (to > gotM && to <= p.gate && !(at[k] > gotM && at[k] < p.gate)) { joinNo(why, "a way to the gate past the masks", at[k]); goto out; }
    }
  }
  // the questions: count the lanes of a mask, and if there are none jump to a place that switches lanes on again
  for (uint32_t k = 0; k + 1u < n; k++) {
    uint32_t d, a, d2, a2, op, to;
    if (at[k] < p.second || at[k] >= p.end || !joinIsS1(c[at[k]], JOIN_BCNT, &d, &a) || at[k + 1u] != at[k] + 1u || !joinJump(c[at[k + 1u]], at[k + 1u], &op, &to) || op != JOIN_SCC0) continue;
    if (to <= at[k + 1u] || to >= p.end || !is[to] || !joinIsS1(c[to], JOIN_MOV, &d2, &a2) || d2 != JOIN_EXEC || a2 >= 104u) { joinNo(why, "a question whose body does not end as expected", at[k]); goto out; }
    for (uint32_t q = 0; q < n; q++) { uint32_t o, t; if (joinJump(c[at[q]], at[q], &o, &t) && (t == at[k + 1u] || (t > at[k + 1u] && t < to && (at[q] <= at[k + 1u] || at[q] >= to)))) { joinNo(why, "a way into a question's body", at[q]); goto out; } }
    if (p.asks == JOIN_MAX_ASKS) { joinNo(why, "too many questions", at[k]); goto out; }
    p.ask[p.asks++] = at[k];
  }
  // three pairs of scalar registers behind the ones the program has, and room behind its end
  p.regs = (sgprs + 1u) & ~1u; p.added = 4u + 10u * p.asks;
  if (p.regs + 6u > 104u) { joinNo(why, "no scalar registers left", p.regs); goto out; }
  for (uint32_t k = 0; k < p.added; k++) if (last + 1u + k >= words || c[last + 1u + k] != 0xbf9f0000u) { joinNo(why, "no room behind the end", last); goto out; }
  {
    const uint32_t A = p.regs, Y = A + 2u, N = A + 4u; uint32_t e = last + 1u;
    // the gate: remember the first set, switch the others on again, and go to the second copy's own question whether anybody is on, where the way without a first set comes in too: one question, asked once.
    c[p.gate] = joinTo(JOIN_BRANCH, p.gate, e);
    c[e++] = joinS1(JOIN_MOV, A, JOIN_EXEC); c[e++] = joinS2(JOIN_ANDN2, Y, sM, sS); c[e++] = joinS2(JOIN_OR, JOIN_EXEC, JOIN_EXEC, Y);
    c[e] = joinTo(JOIN_BRANCH, e, p.second - 1u); e++;
    for (uint32_t k = 0; k < p.asks; k++) {
      const uint32_t q = p.ask[k], m = c[q] & 0xffu; uint32_t op, to; (void)joinJump(c[q + 1u], q + 1u, &op, &to);
      const uint32_t count = c[q]; c[q] = joinTo(JOIN_BRANCH, q, e);
      c[e++] = joinS2(JOIN_AND, Y, m, A); c[e++] = joinS2(JOIN_CSEL, Y, A, 128u);                                             // a yes in the first set: the first set
      c[e++] = joinS2(JOIN_ANDN2, N, m, A); c[e++] = joinS2(JOIN_CSEL, N, 193u, 128u); c[e++] = joinS2(JOIN_ANDN2, N, N, A);   // a yes in the others: the others
      c[e++] = joinS2(JOIN_OR, Y, Y, N); c[e++] = count; c[e++] = joinS2(JOIN_AND, JOIN_EXEC, JOIN_EXEC, Y);
      c[e] = joinTo(JOIN_EXECZ, e, to); e++; c[e] = joinTo(JOIN_BRANCH, e, q + 2u); e++;
    }
  }
  ok = 1;
out:
  free(at); free(is); if (plan) *plan = p;
  return ok;
}
