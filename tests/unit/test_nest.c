// test_nest.c: a loop-free piece of the control flow as nested ifs (src/gpuc/v2/nest.h) against the control flow itself. CPU only.
// Random pieces of 2 to 24 blocks: every block jumps, branches or ends; an edge may also leave to the end of the piece, to the head of the loop around it or out of that loop. The text is read back
// line by line and run; it must pass the same blocks and the same edges in the same order as a walk through the graph, and leave by the same way. With --neg the build holds a planted fault: it must be found.
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../src/gpuc/v2/v2.h"
typedef struct { char *p; size_t n, room; } TText;
typedef struct { TText *out; const V2Func *fn; int temp_id, err; } TEmit;
static void tAdd(TText *t, const char *f, ...) {
  va_list a; va_start(a, f); char b[512]; int n = vsnprintf(b, sizeof b, f, a); va_end(a);
  if (t->n + (size_t)n + 1 > t->room) { t->room = (t->n + (size_t)n + 1) * 2; t->p = realloc(t->p, t->room); if (!t->p) abort(); }
  memcpy(t->p + t->n, b, (size_t)n + 1); t->n += (size_t)n;
}
static void tFail(TEmit *e, const char *f, ...) { (void)f; e->err = 1; }
static void tPhi(TEmit *e, uint32_t a, uint32_t b) { tAdd(e->out, "EDGE %u %u\n", a, b); }
static void tVal(TEmit *e, V2Val v, char *o) { (void)e; snprintf(o, 64, "%u", (unsigned)v); }
static void tInsts(TEmit *e, const V2Block *b) { tAdd(e->out, "BLOCK %u\n", b->id); }
#define Emit2 TEmit
#define textAdd tAdd
#define e2Fail tFail
#define e2EmitPhiCopies tPhi
#define e2FmtVal tVal
#define e2FmtCond(e, blk, t, cb) tVal(e, (e)->fn->args[(t)->arg_off], cb)
#define e2EmitBlockInsts tInsts
#include NEST_H

enum { MAXB = 24, LHDR = 40, LEXIT = 41, END_ = 42 };
static uint32_t rs = 1;
static uint32_t rnd(uint32_t n) { rs ^= rs << 13; rs ^= rs >> 17; rs ^= rs << 5; return rs % n; }

typedef struct { int t[400], n, way; } Trace;   // way: 0 fell out at the end, 1 continue, 2 break, 3 END
static void put(Trace *t, int v) { if (t->n < 400) t->t[t->n++] = v; }

// The reader: lines[i] on; returns the line behind the block. run: whether these lines take effect.
static char *ln[4000]; static int nln; static uint32_t dg[64], conds;
static int isTrue(const char *s) {
  char q[256]; snprintf(q, sizeof q, "%s", s); char *c = q; int neg = 0;
  if (*c == '!') neg = 1, c++;
  if (*c != '_') return (int)(conds >> atoi(c) & 1u) ^ neg;
  int any = 0;   // "_dgN == A" or "_dgN == A || _dgN == B"
  for (char *p = c; p; p = strstr(p + 1, "_dg")) any |= dg[atoi(p + 3)] == (uint32_t)strtoul(strstr(p, "== ") + 3, NULL, 0);
  return any;
}
static int exec(int i, int run, Trace *t) {
  while (i < nln) {
    char *s = ln[i]; int a, b;
    const int on = run && !t->way;
    if (s[0] == '}') return i;
    if (!strcmp(s, "{")) { i = exec(i + 1, run, t) + 1; continue; }
    if (!strncmp(s, "if (", 4)) {
      const int c = on ? isTrue(s + 4) : 0;
      i = exec(i + 1, on && c, t);
      if (!strcmp(ln[i], "} else {")) i = exec(i + 1, on && !c, t);
      i++; continue;
    }
    if (on) {
      if (sscanf(s, "BLOCK %d", &a) == 1) put(t, a);
      else if (sscanf(s, "EDGE %d %d", &a, &b) == 2) put(t, 1000 + a * 50 + b);
      else if (!strcmp(s, "continue;")) t->way = 1;
      else if (!strcmp(s, "break;")) t->way = 2;
      else if (!strcmp(s, "END")) t->way = 3;
      else { char *p = strstr(s, "_dg"); if (!p) { printf("line not understood: %s\n", s); exit(2); } dg[atoi(p + 3)] = (uint32_t)strtoul(strstr(p, "= ") + 2, NULL, 0); }
    }
    i++;
  }
  return i;
}

int main(int argc, char **argv) {
  const int neg = argc > 1 && !strcmp(argv[1], "--neg");
  long wrong = 0, runs = 0, pieces = 0, refused = 0, skips = 0;
  for (uint32_t it = 1; it <= 60000 && !(neg && wrong); it++) {
    rs = it * 2654435761u | 1u;
    const int n = 2 + (int)rnd(MAXB - 1), loop = (int)rnd(2);
    static V2Block bl[64]; static V2Inst in[64]; static uint32_t ids[64]; static V2Val args[64]; static V2Func fn;
    memset(bl, 0, sizeof bl); memset(in, 0, sizeof in); memset(&fn, 0, sizeof fn);
    for (int i = 0; i < 64; i++) { bl[i].id = (uint32_t)i; bl[i].idom = -1; bl[i].succ[0] = bl[i].succ[1] = -1; bl[i].rpo = i; ids[i] = (uint32_t)i; args[i] = (V2Val)i; }
    for (int i = 0; i < n; i++) {
      const int kind = i == 0 ? 2 : rnd(12) == 0 ? 0 : rnd(3) ? 2 : 1;
      in[i].kind = kind == 0 ? V2_OP_END : kind == 1 ? V2_OP_JUMP : V2_OP_BRANCH; in[i].aux0 = rnd(2); in[i].arg_off = (uint32_t)i; in[i].nargs = 1;
      bl[i].insts = &ids[i]; bl[i].ninst = 1; bl[i].nsucc = (uint8_t)kind;
      for (int k = 0; k < kind; k++) {
        const uint32_t r = rnd(16);
        const int ahead = i + 1 + (int)rnd(r < 11 ? 3 : (uint32_t)n);
        const int to = r == 0 && loop ? LHDR : r == 1 && loop ? LEXIT : r == 2 || ahead >= n ? END_ : ahead;
        bl[i].succ[k] = to;
      }
    }
    // reachable blocks, and the nearest dominator of each by sets
    uint32_t dom[MAXB + 1] = {0}; uint8_t rea[MAXB + 1] = {0}; dom[0] = 1u; rea[0] = 1;
    for (int b = 1; b < n; b++) {
      uint32_t d = ~0u; int any = 0;
      for (int p = 0; p < b; p++) if (rea[p]) for (int k = 0; k < bl[p].nsucc; k++) if (bl[p].succ[k] == b) d &= dom[p], any = 1;
      if (!any) continue;
      rea[b] = 1; dom[b] = d | 1u << b; bl[b].idom = 31 - __builtin_clz(d);
    }
    uint32_t dag[MAXB]; int nd = 0;
    for (int b = 1; b < n; b++) if (rea[b]) dag[nd++] = (uint32_t)b;
    if (!nd) continue;
    fn.blocks = bl; fn.nblock = 64; fn.insts = in; fn.args = args;
    TText out = {0}; TEmit e = { &out, &fn, 0, 0 };
    if (!e2EmitNested(&e, 0, dag, nd, END_, loop ? LHDR : -1, loop ? LEXIT : -1) || e.err) { refused++; free(out.p); continue; }
    pieces++; nln = 0;
    for (char *s = strtok(out.p, "\n"); s && nln < 4000; s = strtok(NULL, "\n")) { ln[nln++] = s; skips += !strncmp(s, "_dg", 3); }
    // every block stands in the text once: nothing is written twice
    int seen[64] = {0}; for (int i = 0, b; i < nln; i++) if (sscanf(ln[i], "BLOCK %d", &b) == 1) seen[b]++;
    for (int i = 0; i < nd; i++) if (seen[dag[i]] != 1) wrong++;
    for (int r = 0; r < 40; r++) {
      conds = rnd(0xffffffffu); runs++;
      Trace a = {0}, b = {0};
      for (int c = 0;;) {
        if (c) put(&a, c);
        if (!bl[c].nsucc) { a.way = 3; break; }
        const int k = bl[c].nsucc == 1 ? 0 : (int)((conds >> c & 1u) ^ in[c].aux0) ? 0 : 1, to = bl[c].succ[k];
        put(&a, 1000 + c * 50 + to);
        if (to == LHDR) { a.way = 1; break; }
        if (to == LEXIT) { a.way = 2; break; }
        if (to == END_) break;
        c = to;
      }
      memset(dg, 0xff, sizeof dg); exec(0, 1, &b);
      if (a.n != b.n || a.way != b.way || memcmp(a.t, b.t, sizeof(int) * (size_t)a.n)) { if (!wrong++ && !neg) printf("piece %u, conditions %08x: other blocks\n", it, conds); }
    }
    free(out.p);
  }
  if (neg) { printf(wrong ? "planted fault found\n" : "PLANTED FAULT NOT FOUND\n"); return !wrong; }
  printf("%s: %ld pieces, %ld walks, %ld passed-over jumps, %ld refused, %ld wrong\n", wrong || pieces < 50000 || !skips ? "FAIL" : "PASS", pieces, runs, skips, refused, wrong);
  return wrong || pieces < 50000 || !skips;
}
