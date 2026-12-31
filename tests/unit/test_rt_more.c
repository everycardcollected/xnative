// test_rt_more.c: the turns of a ray walk one after the other (rt_more.c rtMoreAll) do what the loop did. CPU only.
// Random walks in the words of our Metal text, with the marks structure.c writes, are run by a small interpreter before and after rtMoreAll, on made-up triangles. What is read behind the walk and in
// the next round of a loop around it must come out the same. In the function a name that was not handed in is an error, as it would be for the compiler. Planted faults, each must be noticed often:
// a value the function changed is not taken back; a register that is still read is called dead; the first turn's hit is taken but the search goes on.
#include "compile/gpuc.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static uint64_t seed = 1;
static uint32_t rnd(void) { seed = seed * 6364136223846793005ull + 1442695040888963407ull; return (uint32_t)(seed >> 33); }

// --- the interpreter: whole numbers only; a hit is a number too
typedef struct { char name[40]; uint32_t v; } Var;
typedef struct { Var of[160]; int n; } Vars;
enum { NEXT, BREAK, AGAIN, BACK };
static const char *at, *funcs, *bad;
static Vars *now;
static uint32_t tri[8], steps;
static int tris;
static uint32_t *var(Vars *w, const char *n, int add) {
  for (int k = 0; k < w->n; k++) if (!strcmp(w->of[k].name, n)) return &w->of[k].v;
  if (!add) { if (!bad) { static char m[80]; snprintf(m, sizeof m, "unknown name %s", n); bad = m; } static uint32_t none; none = 0; return &none; }
  if (w->n == 160) { bad = "too many names"; return &w->of[0].v; }
  snprintf(w->of[w->n].name, sizeof w->of[0].name, "%s", n); w->of[w->n].v = 0;
  return &w->of[w->n++].v;
}
static void blank(void) { for (;;) { while (isspace((unsigned char)*at)) at++; if (at[0] == '/' && at[1] == '/') { while (*at && *at != '\n') at++; } else return; } }
static int eat(const char *s) { blank(); const size_t n = strlen(s); if (strncmp(at, s, n) || (isalnum((unsigned char)s[n - 1]) && (isalnum((unsigned char)at[n]) || at[n] == '_'))) return 0; at += n; return 1; }
static void must(const char *s) { if (!eat(s) && !bad) { static char m[80]; snprintf(m, sizeof m, "%s expected at %.30s", s, at); bad = m; } }
static void word(char *o, int dots) { blank(); int n = 0; while ((isalnum((unsigned char)*at) || *at == '_' || (dots && *at == '.')) && n < 39) o[n++] = *at++; o[n] = 0; if (!n && !bad) { static char m[60]; snprintf(m, sizeof m, "a name expected at %.30s", at); bad = m; } }
static void skipTo(char c) { int d = 0; for (; *at; at++) { if (!d && *at == c) return; if (strchr("({[", *at)) d++; else if (strchr(")}]", *at)) d--; } }
// the ray unit: the nearest one, then from there on each triangle nearer than what was taken, in the tape's order
static int nearest(void) {
  int b = -1;
  for (int k = 0; k < tris; k++) if (b < 0 || tri[k] < tri[b]) b = k;
  *var(now, "rt_w_.st", 0) = b < 0 ? 3u : 1u;
  if (b < 0) return 0;
  *var(now, "rt_c_.t", 0) = tri[b]; *var(now, "rt_w_.no", 0) = (uint32_t)b;
  return 1;
}
static int further(void) {
  uint32_t *st = var(now, "rt_w_.st", 0), *k = var(now, "rt_w_.at", 0);
  if (*st <= 1u) *st = 2u, *k = 0;
  if (*st != 2u) return 0;
  for (; *k < (uint32_t)tris; (*k)++) if (*k != *var(now, "rt_w_.no", 0) && tri[*k] < *var(now, "rt_w_.hi", 0)) { *var(now, "rt_c_.t", 0) = tri[(*k)++]; return 1; }
  *st = 3u; return 0;
}
static uint32_t expr(void);
static uint32_t leaf(void) {
  blank();
  if (eat("(")) { const uint32_t v = expr(); must(")"); return v; }
  if (eat("!")) return !leaf();
  if (isdigit((unsigned char)*at)) { char *e; const uint32_t v = (uint32_t)strtoul(at, &e, 0); at = e; while (*at == 'u' || *at == 'l') at++; return v; }
  if (eat("false")) return 0;
  if (eat("true")) return 1;
  char n[40]; word(n, 1);
  if (*at != '(') return *var(now, n, 0);
  at++;
  if (!strcmp(n, "g_rt_pack")) { const uint32_t v = expr(); must(")"); return v; }
  skipTo(')'); at++;
  if (!strcmp(n, "g_rt_next")) return (uint32_t)(*var(now, "rt_w_.st", 0) ? further() : nearest());
  if (!strcmp(n, "g_rt_first")) return (uint32_t)nearest();
  if (!strcmp(n, "g_rt_again")) return (uint32_t)further();
  if (!bad) bad = "unknown function";
  return 0;
}
static uint32_t expr(void) {
  uint32_t a = leaf();
  for (;;) {
    if (eat("&&")) { const uint32_t b = leaf(); a = a && b; } else if (eat("||")) { const uint32_t b = leaf(); a = a || b; }
    else if (eat("==")) a = a == leaf(); else if (eat("<")) a = a < leaf(); else if (eat("+")) a += leaf(); else if (eat("*")) a *= leaf(); else if (eat("^")) a ^= leaf(); else return a;
  }
}
static int run(int on);
static int block(int on) { must("{"); int r = NEXT; while (!bad && !eat("}")) { const int k = run(on && r == NEXT); if (r == NEXT) r = k; if (!*at) bad = "text ends"; } return r; }
static void call(const char *fn) {   // const RtMoreN o_ = g_rt_more_N(..): what goes in is copied, what comes back stands as o_.name
  char head[80]; snprintf(head, sizeof head, "%s(constant gpuEnv &env, uint lane", fn);
  const char *f = strstr(funcs, head);
  Vars *in = calloc(1, sizeof *in), *out = now;
  if (!f) { bad = "no such function"; free(in); return; }
  f += strlen(head);
  must("("); must("env"); must(","); must("lane");
  while (eat(",")) {
    char n[40], p[40]; word(n, 0);
    while (*f == ',' || *f == ' ') f++;
    while (*f && *f != ' ') f++;   // its type
    const char *e = ++f; while (*e && *e != ',' && *e != ')') e++;
    snprintf(p, sizeof p, "%.*s", (int)(e - f), f); f = e;
    const size_t l = strlen(n); int some = 0;
    for (int k = 0; k < out->n; k++) if (!strncmp(out->of[k].name, n, l) && (!out->of[k].name[l] || out->of[k].name[l] == '.')) { char q[80]; snprintf(q, sizeof q, "%s%s", p, out->of[k].name + l); *var(in, q, 1) = out->of[k].v; some = 1; }
    if (!some) bad = "handed in, but unknown";
  }
  must(")"); must(";");
  if (*f != ')') { bad = "another number of arguments"; free(in); return; }
  const char *keep = at; at = f + 1; now = in;
  block(1);
  now = out; at = keep;
  for (int k = 0; k < in->n; k++) if (!strncmp(in->of[k].name, "o_.", 3)) *var(out, in->of[k].name, 1) = in->of[k].v;
  free(in);
}
static int run(int on) {   // one statement; on: it runs, else it is only read over
  if (++steps > 200000u) { bad = "no end"; return BACK; }
  blank();
  if (*at == '{') return block(on);
  if (eat("if")) {
    must("("); uint32_t c = 0; if (on) c = expr(); else skipTo(')'); must(")");
    int r = run(on && c);
    if (eat("else")) { const int k = run(on && !c); if (!c) r = k; }
    return on ? r : NEXT;
  }
  if (eat("for")) {
    must("("); must(";"); must(";"); must(")");
    const char *top = at;
    for (;;) { at = top; const int r = block(on); if (!on || bad || r == BREAK) return NEXT; if (r == BACK) return r; }
  }
  if (eat("break")) { must(";"); return on ? BREAK : NEXT; }
  if (eat("continue")) { must(";"); return on ? AGAIN : NEXT; }
  if (eat("return")) { skipTo(';'); at++; return on ? BACK : NEXT; }
  if (!on || !strncmp(at, "metal::", 7) || !strncmp(at, "RtMore", 6)) { skipTo(';'); at++; return NEXT; }
  char n[40]; word(n, 1);
  if (!strcmp(n, "const")) { word(n, 0); word(n, 0); must("="); word(n, 0); call(n); return NEXT; }
  if (!strcmp(n, "uint") || !strcmp(n, "bool") || !strcmp(n, "ulong") || !strcmp(n, "int")) { do { word(n, 0); must("="); const uint32_t v = expr(); *var(now, n, 1) = v; } while (eat(",")); must(";"); return NEXT; }
  if (*at == '(') {
    at++; char a[40]; word(a, 0);
    if (!strcmp(n, "g_rt_commit")) { uint32_t *st = var(now, "rt_w_.st", 0); if (*st == 1u) *st = 3u; else if (*st == 2u) *var(now, "rt_w_.hi", 0) = *var(now, "rt_c_.t", 0); }
    else if (!strcmp(n, "g_rt_unpack")) { must(","); *var(now, a, 0) = expr(); }
    else if (!strcmp(n, "g_step")) *var(now, a, 0) = *var(now, a, 0) * 5u + 3u;   // changes what it is given
    else if (!strcmp(n, "g_rt_start")) { *var(now, "rt_w_.st", 0) = 0; *var(now, "rt_w_.hi", 0) = 1000; }
    else bad = "unknown call";
    skipTo(')'); at++; must(";"); return NEXT;
  }
  const char op = (blank(), *at); if (op != '=') at++;
  must("=");
  const uint32_t v = expr(); uint32_t *d = var(now, n, !strncmp(n, "o_.", 3));
  *d = op == '+' ? *d + v : op == '^' ? *d ^ v : v;
  must(";");
  return NEXT;
}
static uint32_t play(const char *body, const char *more, uint64_t s) {
  const uint64_t keep = seed; seed = s;
  Vars *w = calloc(1, sizeof *w);
  tris = (int)(rnd() % 7u); for (int k = 0; k < tris; k++) tri[k] = rnd() % 12u;
  static const char *const have[] = {"rt_w_.st", "rt_w_.hi", "rt_w_.at", "rt_w_.no", "rt_c_.t", "rt_hc_", "rt_hk_0_", "scc", "s90", "v90", "v91", NULL};
  for (int k = 0; have[k]; k++) *var(w, have[k], 1) = 0;
  for (int k = 0; k < 14; k++) { char n[8]; snprintf(n, sizeof n, "v%d", k); *var(w, n, 1) = rnd() % 9u; }
  for (int k = 0; k < 4; k++) { char n[8]; snprintf(n, sizeof n, "m%d", k); *var(w, n, 1) = rnd() % 2u; }
  seed = keep; now = w; at = body; funcs = more ? more : ""; steps = 0; bad = NULL;
  for (;;) { blank(); if (!*at || bad) break; (void)run(1); }
  const uint32_t r = *var(w, "v91", 0);
  free(w);
  return r;
}

// --- the walks: v0..v13, m0..m3, the hit shown (rt_hc_) and the one kept (rt_hk_0_)
enum { ALL = 20 };
static const char *reg(int k) { static char n[8][12]; static int t; char *o = n[t++ & 7]; if (k < 14) snprintf(o, 12, "v%d", k); else if (k < 18) snprintf(o, 12, "m%d", k - 14); else snprintf(o, 12, k == 18 ? "rt_hc_" : "rt_hk_0_"); return o; }
static const char *v(void) { return reg((int)(rnd() % 14u)); }
static const char *m(void) { return reg(14 + (int)(rnd() % 4u)); }
static void lines(Text *t, int n) {
  while (n--) switch (rnd() % 9u) {
  case 0: case 1: case 2: textAdd(t, "%s = %s + %s * 3u;\n", v(), v(), v()); break;
  case 3: textAdd(t, "%s += %s;\n", v(), v()); break;
  case 4: textAdd(t, "%s ^= 5u;\n", v()); break;
  case 5: textAdd(t, "%s = (%s ^ %s) < 9u;\n", m(), v(), v()); break;
  case 6: textAdd(t, "if (%s) {\n%s = %s;\n} else {\n%s = %s + 1u;\n}\n", m(), v(), v(), v(), v()); break;
  case 7: textAdd(t, "%s = %s + 1u;\n", v(), rnd() % 2u ? "rt_hc_" : "rt_hk_0_"); break;
  case 8: textAdd(t, "g_step(%s);\n", v()); break;
  }
}
static void reads(Text *t, uint32_t *some) { for (int k = 0; k < ALL; k++) if (rnd() % 4u == 0) { *some |= 1u << k; textAdd(t, "v91 = v91 * 31u + %s;\n", reg(k)); } }
// The text of one walk. lie: a register that is read behind it is called dead all the same; 0: none to lie about.
static int walk(Text *t, int lie) {
  const int round = rnd() % 2u;
  uint32_t rest = 0;
  Text back = {0};
  reads(&back, &rest);
  if (round) { textAdd(t, "for (;;) {\n"); reads(t, &rest); rest = (1u << ALL) - 1u; }   // the next round reads all of them: the walk itself does
  textAdd(t, "g_rt_start(rt_w_);\nv90 = 0u;\nfor (;;) {\n//@turn 7 0\nbool rt_hit_7_ = g_rt_next(rt_w_, rt_iq_, rt_c_, false, false);\nif (rt_hit_7_) {\n%s = rt_c_.t;\nrt_hc_ = rt_c_.t * 8u + 1u;\n", v());
  lines(t, (int)(rnd() % 4u));
  textAdd(t, "} else {\n%s = 7u;\n}\n", v());
  lines(t, (int)(rnd() % 5u));
  textAdd(t, "if (rt_hit_7_ && (%s < %s)) {\ng_rt_commit(rt_w_, rt_iq_);\nrt_hk_0_ = rt_hc_;\n}\n", v(), v());
  lines(t, (int)(rnd() % 3u));
  textAdd(t, "v90 += 1u;\nscc = %s(v90 < %uu);\n", rnd() % 2u ? "rt_hit_7_ && " : "", 2u + rnd() % 9u);
  int lied = 0;
  textAdd(t, "//@dead 7 \n");
  for (int k = 0; k < 18; k++) {
    const int is = !(rest >> k & 1u);
    if (is ? rnd() % 2u : lie && !lied && rnd() % 3u == 0) { textAdd(t, "//@dead 7 %s \n", reg(k)); lied |= !is; }
  }
  textAdd(t, "//@end 7\nif (scc) {\n"); lines(t, (int)(rnd() % 3u)); textAdd(t, "continue;\n//@out 7\n} else {\nbreak;\n//@done 7\n}\n}\n");
  textAdd(t, "%s", back.p ? back.p : "");
  if (round) textAdd(t, "s90 += 1u;\nif (s90 < 3u) {\ncontinue;\n}\nbreak;\n}\n");
  free(back.p);
  return lied;
}
static int differs(const char *was, const C *c, int *broken) {   // over 24 runs
  for (uint64_t s = 1; s <= 24; s++) {
    const uint32_t a = play(was, NULL, s * 7919u);
    if (bad) { printf("the loop itself: %s\n", bad); *broken = 1; return 0; }
    const uint32_t b = play(c->body.p, c->more.p, s * 7919u);
    if (bad) { *broken = 1; return 1; }
    if (a != b) return 1;
  }
  return 0;
}
static char *without(const char *s, const char *from, const char *to) { const char *x = strstr(s, from); if (!x) return NULL; Text t = {0}; textAdd(&t, "%.*s%s%s", (int)(x - s), s, to, x + strlen(from)); return t.p; }
int main(int argc, char **argv) {
  const int n = argc > 1 ? atoi(argv[1]) : 3000;
  int fail = 0, straight = 0, stayed = 0, lies = 0, lieSeen = 0, drops = 0, dropSeen = 0, on = 0, onSeen = 0;
  for (int p = 0; p < 2 * n; p++) {
    seed = 99u + (uint64_t)p * 1000003u;
    const int lie = p >= n;
    C *c = calloc(1, sizeof *c); c->rtBranch = 1; c->rtWords = 1;
    const int lied = walk(&c->body, lie);
    char *was = strdup(c->body.p);
    rtMoreAll(c);
    int broken = 0;
    if (!c->more.n) { stayed++; if (differs(was, c, &broken)) fail++; }
    else if (lie) { if (lied) { lies++; lieSeen += differs(was, c, &broken); } }
    else {
      straight++;
      if (strstr(c->body.p, "//@turn") || strstr(c->body.p, "g_rt_next(") || !strstr(c->body.p, "g_rt_first(")) { fail++; printf("walk %d: not taken apart\n", p); }
      if (differs(was, c, &broken)) { if (fail++ < 5) printf("FAIL walk %d: %s\n", p, broken ? bad : "another result"); if (argc > 2 && fail == 1) printf("%s\n=====\n%s\n=====\n%s\n", was, c->more.p, c->body.p); }
      char *body = c->body.p, *b;
      for (const char *x = body; (x = strstr(x, " = o_.")); x++) {   // each value taken back, left out once
        const char *l = x; while (l[-1] != '\n') l--;
        char one[80]; snprintf(one, sizeof one, "%.*s", (int)(strchr(l, '\n') + 1 - l), l);
        if (!(b = without(body, one, ""))) continue;
        c->body.p = b; drops++; dropSeen += differs(was, c, &broken); free(b);
      }
      if ((b = without(body, "rt_w_.st = 3u;", ""))) { c->body.p = b; on++; onSeen += differs(was, c, &broken); free(b); }
      c->body.p = body;
    }
    free(was); free(c->body.p); free(c->more.p); free(c);
  }
  // an unknown name: the loop stays, and only the mark is gone
  C *c = calloc(1, sizeof *c); c->rtBranch = 1; c->rtWords = 1; seed = 5; walk(&c->body, 0);
  char *odd = without(c->body.p, "bool rt_hit_7_", "v1 = stranger;\nbool rt_hit_7_"); free(c->body.p); c->body.p = odd; c->body.n = strlen(odd);
  rtMoreAll(c);
  const int refused = !c->more.n && strstr(c->body.p, "g_rt_next(") && !strstr(c->body.p, "//@turn");
  fail += !refused || straight < n * 9 / 10 || lieSeen * 10 < lies || dropSeen * 10 < drops || onSeen * 10 < on || !lies || !drops || !on;
  printf("%s test_rt_more: %d walks taken apart, %d stayed a loop; noticed: %d of %d values not taken back, %d of %d called dead but read, %d of %d with the search going on; unknown name %s\n",
         fail ? "FAIL" : "PASS", straight, stayed, dropSeen, drops, lieSeen, lies, onSeen, on, refused ? "refused" : "TAKEN");
  return fail != 0;
}
