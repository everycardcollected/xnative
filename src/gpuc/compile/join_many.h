// join_many.h: SHADER_OPT_JOIN_MANY (pixel programs). A console program that holds the same long stretch many times over, one copy for each way of getting there: the lamp grid's pixel shader has one stretch ten times,
// which makes 95 KB of code for a pass of 700 pixels.
//
// Here a lane that comes to a copy only notes that it was there, in two masks, and puts the few registers in which the copies differ under the names the kept copy knows. At the program's end the kept copy runs once, for all noted lanes
// together. All of it in the console's own code, before anything is translated.
//
// What a copy does must not hang on when it runs: its writes are atomic or, smallest, largest, and a constant into a picture, no lane comes to two copies, and nothing it leaves behind is read later. That is a proof for one program,
// made once (tests/unit/test_join_many.c holds the joined program against the program as it was). So a row counts only for exactly the program with this length and SHA-256, and any other program stays as it is. The row says where the
// copies lie and which registers differ, and holds none of the program's code.
#pragma once
#include <CommonCrypto/CommonDigest.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../decode.h"

enum { JM_COPIES = 10, JM_EXEC = 126, JM_SWAP = 1, JM_OFF = 2, JM_OWN = 4 };   // how a copy differs from the kept one: its two lanes' numbers the other way round, and it belongs to the second kind; no second list; its second list hangs on another register
typedef struct { uint32_t from, to, how, back; } JmCopy;   // words; back: 1 + the scalar pair in which the code behind the copy looks for the lanes that came to it, 0: it doesn't
typedef struct {
  uint64_t sha; uint32_t bytes, words;   // of the game's code: first 8 bytes of its SHA-256, its length; the words of the program in it
  JmCopy copy[JM_COPIES]; uint32_t keep, end;   // the copy that is kept; where the program's last steps begin
  uint8_t list, own;            // v: whether the second list is asked (0: no); the register that says so in a copy with JM_OWN
  uint8_t a, b, spare;          // v: the two numbers that JM_SWAP exchanges, and a register that is free there
  uint8_t first, second;        // s pairs: the lanes of the first and of the second kind; the kept copy reads the first
  uint8_t table, base, offset;  // s: four registers the kept copy finds loaded from here, and other copies have overwritten
  uint8_t masks;                // s: six registers the program doesn't use, an even number
} JmRow;
static const JmRow kJoinMany[] = {
  // c6e7c24c, the lamp grid 35 by 20
  {0x5c6210acd4224aa0ull, 16964, 11808,
   {{228, 1322, JM_OFF, 11}, {1419, 2512, JM_OFF, 0}, {2570, 3676, 0, 11}, {3773, 4878, 0, 0}, {4881, 5974, JM_OFF, 0},
    {6023, 7115, JM_SWAP | JM_OFF, 3}, {7212, 8305, JM_SWAP | JM_OFF, 0}, {8364, 9469, JM_SWAP | JM_OWN, 3}, {9566, 10671, JM_SWAP | JM_OWN, 0}, {10674, 11768, JM_SWAP | JM_OFF, 0}},
   2, 11768, 67, 63, 45, 46, 47, 2, 0, 36, 48, 0x20, 98},
};

static uint32_t jmS1(uint32_t op, uint32_t d, uint32_t a) { return 0xbe800000u | d << 16 | op << 8 | a; }
static uint32_t jmS2(uint32_t op, uint32_t d, uint32_t a, uint32_t b) { return 0x80000000u | op << 23 | d << 16 | b << 8 | a; }
static uint32_t jmV(uint32_t d, uint32_t s) { return 0x7e000000u | d << 17 | 1u << 9 | s; }   // v_mov_b32
enum { JM_MOV = 4, JM_AND = 15, JM_OR = 17, JM_EXECZ = 8, JM_ZERO = 128, JM_VGPR = 256, JM_PAD = 0xbf9f0000 };
static int jmJump(uint32_t w) { const uint32_t op = w >> 16 & 0x7fu; return (w & 0xff800000u) == 0xbf800000u && (op == 2u || (op >= 4u && op <= 9u)); }
static int jmNo(char why[160], const char *t, uint32_t at) { snprintf(why, 160, "%s, 0x%x", t, at * 4u); return 0; }

static const JmRow *joinManyRow(const void *guest, size_t bytes) {
  unsigned char d[CC_SHA256_DIGEST_LENGTH]; int have = 0; uint64_t s = 0;
  for (unsigned i = 0; guest && i < sizeof kJoinMany / sizeof *kJoinMany; i++) {
    if (kJoinMany[i].bytes != bytes) continue;
    if (!have) { CC_SHA256(guest, (CC_LONG)bytes, d); for (int k = 0; k < 8; k++) s = s << 8 | d[k]; have = 1; }
    if (s == kJoinMany[i].sha) return &kJoinMany[i];
  }
  return NULL;
}

typedef struct { uint32_t *out, n, cap; struct { uint32_t at, to; uint8_t space; } fix[1024]; uint32_t nfix; int full; } JmOut;
static void jmPut(JmOut *o, uint32_t w) { if (o->n < o->cap) o->out[o->n++] = w; else o->full = 1; }
static void jmGo(JmOut *o, uint32_t w, unsigned space, uint32_t to) {   // a jump; to: a word of the program as it was, looked up in that space
  if (o->nfix == 1024u) { o->full = 1; return; }
  o->fix[o->nfix].at = o->n; o->fix[o->nfix].to = to; o->fix[o->nfix++].space = (uint8_t)space; jmPut(o, w);
}
static void jmCode(JmOut *o, const uint32_t *c, const uint8_t *len, uint32_t from, uint32_t to, unsigned space, uint32_t *at) {   // the program's own words, with the places of their instructions
  for (uint32_t w = from; w < to; w += len[w]) {
    at[w] = o->n;
    if (jmJump(c[w])) jmGo(o, c[w], space, w + 1u + (uint32_t)(int32_t)(int16_t)(c[w] & 0xffffu));
    else for (uint32_t k = 0; k < len[w]; k++) jmPut(o, c[w + k]);
  }
}

// 1: the program is joined, in place, and *words is its new length. 0: it is as before, why says what was missing. The program needs masks + 6 scalar registers then.
static int joinMany(uint32_t *c, uint32_t *words, const JmRow *r, char why[160]) {
  const uint32_t n = *words; int ok = 0; why[0] = 0;
  if (!r || n != r->words) return jmNo(why, "no row for this program", 0);
  JmOut o = {.out = malloc((size_t)n * 4u), .cap = n};
  uint8_t *len = calloc(n + 1u, 1u); uint32_t *at = malloc(((size_t)n + 1u) * 12u), last = n;   // at: three spaces: the program, the kept copy, the end
  if (!o.out || !len || !at) { jmNo(why, "no memory", 0); goto out; }
  memset(at, 0xff, ((size_t)n + 1u) * 12u);
  for (uint32_t w = 0; w < n;) {
    Inst i; if (!instDecode(c + w, n - w, &i) || !i.words) { jmNo(why, "an instruction that is not known", w); goto out; }
    len[w] = (uint8_t)i.words; const int end = c[w] == 0xbf810000u; w += i.words; if (end) { last = w; break; }
  }
  uint32_t *const main_ = at, *const kept = at + n + 1u, *const tail = kept + n + 1u;
  const uint32_t ent = r->masks, set = ent + 2u, tmp = ent + 4u;
  uint32_t from = 0;
  jmPut(&o, jmS1(JM_MOV, ent, JM_ZERO)); jmPut(&o, jmS1(JM_MOV, set, JM_ZERO));
  for (unsigned k = 0; k < JM_COPIES; k++) {
    const JmCopy *q = &r->copy[k];
    if (q->from < from || q->to <= q->from || q->to > r->end || !len[q->from] || !len[q->to]) { jmNo(why, "a copy is not where the row says", q->from); goto out; }
    jmCode(&o, c, len, from, q->from, 0, main_); main_[q->from] = o.n;
    if (q->how & JM_OFF) jmPut(&o, jmV(r->list, JM_ZERO));
    if (q->how & JM_OWN) jmPut(&o, jmV(r->list, JM_VGPR + r->own));
    if (q->how & JM_SWAP) { jmPut(&o, jmV(r->spare, JM_VGPR + r->a)); jmPut(&o, jmV(r->a, JM_VGPR + r->b)); jmPut(&o, jmV(r->b, JM_VGPR + r->spare)); }
    jmPut(&o, jmS2(JM_AND, tmp, q->how & JM_SWAP ? r->second : r->first, JM_EXEC)); jmPut(&o, jmS2(JM_OR, set, set, tmp)); jmPut(&o, jmS2(JM_OR, ent, ent, JM_EXEC));
    if (q->back) jmPut(&o, jmS1(JM_MOV, q->back - 1u, JM_EXEC));
    from = q->to;
  }
  if (r->end >= last || !len[r->end]) { jmNo(why, "the end is not where the row says", r->end); goto out; }
  jmCode(&o, c, len, from, r->end, 0, main_); main_[r->end] = o.n;
  jmPut(&o, jmS1(JM_MOV, JM_EXEC, ent)); jmPut(&o, jmS1(JM_MOV, r->first, set)); jmGo(&o, 0xbf800000u | (uint32_t)JM_EXECZ << 16, 2, r->end);
  jmPut(&o, 0xf4000000u | 2u << 18 | (uint32_t)r->table << 6 | r->base >> 1); jmPut(&o, 0xfa000000u | r->offset);   // s_load_dwordx4
  jmCode(&o, c, len, r->copy[r->keep].from, r->copy[r->keep].to, 1, kept); kept[r->copy[r->keep].to] = o.n;
  jmCode(&o, c, len, r->end, last, 2, tail);
  for (uint32_t k = 0; k < o.nfix; k++) {   // a way into the middle of a copy from outside, or out of the kept one past its end, has no place here
    const uint32_t t = o.fix[k].to, p = t <= n ? at[o.fix[k].space * (size_t)(n + 1u) + t] : UINT32_MAX;
    const int64_t d = (int64_t)p - o.fix[k].at - 1;
    if (p == UINT32_MAX || d < -32768 || d > 32767) { jmNo(why, "a jump that has no place in the joined program", t); goto out; }
    o.out[o.fix[k].at] = (o.out[o.fix[k].at] & 0xffff0000u) | ((uint32_t)d & 0xffffu);
  }
  while (o.n % 64u && !o.full) jmPut(&o, JM_PAD);
  for (int k = 0; k < 16; k++) jmPut(&o, JM_PAD);
  if (o.full) { jmNo(why, "no room", 0); goto out; }
  memcpy(c, o.out, (size_t)o.n * 4u); for (uint32_t k = o.n; k < n; k++) c[k] = JM_PAD;
  *words = o.n; ok = 1;
out:
  free(o.out); free(len); free(at);
  return ok;
}
