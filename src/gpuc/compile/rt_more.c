// The turns of a ray walk one after the other instead of one loop (native ray text, SHADER_OPT_RT_BRANCH).
//
// A walk's loop asks Metal for the nearest triangle first (g_rt_next, w.st 0) and only where the program refuses that one does it need an intersection_query. As one loop every wave carries both.
// So the text of one turn, which is known when the loop's end has been written, is used up to three times:
//   { the first turn, with the nearest triangle }  if (another turn) { what the program does before it
//     if (the search is over) { a turn without a triangle; if (another turn) { what the program does before it } }
//     if (another turn) { the loop as it was: all it reads goes in by value, all it may have changed and somebody still reads comes back by value } }
// The last one is written as a function, for its own names, and marked always_inline: as a real call it took 0.005 to 0.03 ms longer in a403e76e, 9b3b4265 and 4e0ef3bd (teach-rays-4).
// Every form is the same text, so nothing about the program has to be understood. What must hold: lanes leave the loop one by one (Block.laneLoopAt), as only those that go on are in the last form, and
// the loop has this one end. The names a turn uses are sorted by what they are; with a name that is not known the loop stays as it is.
#include "gpuc.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { char *name; int n, declared, back; } Name;
typedef struct { Name *of; int n, room; } Names;
static Name *nameOf(Names *w, const char *p, int n, int add) {
  for (int k = 0; k < w->n; k++) if (w->of[k].n == n && !memcmp(w->of[k].name, p, (size_t)n)) return &w->of[k];
  if (!add) return NULL;
  if (w->n == w->room) { const int room = w->room ? w->room * 2 : 256; Name *t = realloc(w->of, (size_t)room * sizeof *t); if (!t) return NULL; w->of = t; w->room = room; }
  char *s = strndup(p, (size_t)n);
  if (!s) return NULL;
  w->of[w->n] = (Name){s, n, 0, 0};
  return &w->of[w->n++];
}
static void namesFree(Names *w) { for (int k = 0; k < w->n; k++) free(w->of[k].name); free(w->of); *w = (Names){0}; }
static int isWord(const char *p, int n, const char *const *list) { for (; *list; list++) if ((int)strlen(*list) == n && !memcmp(*list, p, (size_t)n)) return 1; return 0; }
// Names in the text of a kernel's body. A name counts as declared by the text when a type stands before it: two words in a row, or word word * name; after a comma of such a line too.
// Names behind . and -> and :: and names that are called are left out.
static int namesIn(const char *s, size_t len, Names *out) {
  static const char *const no[] = {"return", "else", "case", "goto", NULL};
  const char *end = s + len;
  int words = 0, star = 0, decl = 0, depth = 0, declDepth = 0, member = 0;   // words: how many stood in a row before here
  for (const char *p = s; p < end;) {
    if (isspace((unsigned char)*p)) { p++; continue; }
    if (*p == '/' && p + 1 < end && p[1] == '/') { while (p < end && *p != '\n') p++; continue; }
    if (*p == '"') return 0;
    if (isdigit((unsigned char)*p)) { while (p < end && (isalnum((unsigned char)*p) || *p == '_' || *p == '.')) p++; words = star = member = 0; continue; }
    if (isalpha((unsigned char)*p) || *p == '_') {
      const char *q = p;
      while (q < end && (isalnum((unsigned char)*q) || *q == '_')) q++;
      const int n = (int)(q - p);
      const char *f = q; while (f < end && isspace((unsigned char)*f)) f++;
      if (!member && isWord(p, n, no)) { words = star = 0; p = q; continue; }
      if (member) { member = 0; words = 1; star = 0; p = q; continue; }
      const int here = (words >= 1 && !star) || (star && words >= 2) || (decl == 2 && depth == declDepth);
      if (here) { decl = 1; declDepth = depth; }
      if (f >= end || (*f != '(' || here) ) {
        if (!(f + 1 < end && f[0] == ':' && f[1] == ':')) { Name *w = nameOf(out, p, n, 1); if (!w) return 0; if (here) w->declared = 1; }
      }
      words = star ? 1 : words + 1; star = 0; p = q; continue;
    }
    if (*p == ':' && p + 1 < end && p[1] == ':') { member = 1; words = words > 1 ? words - 1 : 0; p += 2; continue; }
    if (*p == '-' && p + 1 < end && p[1] == '>') { member = 1; words = star = 0; p += 2; continue; }
    if (*p == '.') { member = 1; words = star = 0; p++; continue; }
    if ((*p == '*' || *p == '&') && words >= 2 && !star) { star = 1; p++; continue; }
    if (*p == '(' || *p == '[' || *p == '{') depth++;
    if (*p == ')' || *p == ']' || *p == '}') depth--;
    if (*p == ';' || (*p == '{' && !decl)) decl = 0;
    if (*p == ',' && decl && depth == declDepth) decl = 2; else if (decl == 2) decl = 1;
    words = star = 0; p++;
  }
  return 1;
}
static int number(const char *p, int n) { if (n < 1 || n > 3) return 0; for (int k = 0; k < n; k++) if (!isdigit((unsigned char)p[k])) return 0; return 1; }
// A register, or something kept beside one: its type, else NULL.
static const char *keptType(const char *p, int n) {
  if ((*p == 'v' || *p == 's') && number(p + 1, n - 1)) return "uint";
  if (*p == 'm' && number(p + 1, n - 1)) return "bool";
  if (n >= 6 && (!memcmp(p, "rt_hc_", 6) || !memcmp(p, "rt_hk_", 6))) return "RtHit";
  if (n > 4 && p[n - 1] == '_' && !memcmp(p, "dbd", 3) && number(p + 3, n - 4)) return "BufDesc";
  if (n > 4 && p[n - 1] == '_' && !memcmp(p, "dwb", 3) && number(p + 3, n - 4)) return "WinBase";
  return NULL;
}
// What a function gives back goes through memory when it is large, and the GPU compiler refuses whole numbers of 64 bits there: hits and descriptors go as words of 32.
static const char kBackHit[] =
    "struct RtHitBack { uint4 triw, nodes, at; uint2 rows; };\n"
    "inline RtHitBack g_rt_pack(thread const RtHit &h) { return {h.triw, uint4(as_type<uint2>(h.inst), as_type<uint2>(h.tri)), uint4(as_type<uint2>(ulong(h.im)), h.iid, h.at), as_type<uint2>(h.rows)}; }\n"
    "inline void g_rt_unpack(thread RtHit &h, thread const RtHitBack &b) {\n"
    "  h.inst = as_type<ulong>(b.nodes.xy); h.tri = as_type<ulong>(b.nodes.zw); h.triw = b.triw; h.iid = b.at.z; h.im = (const device GpuRtInstMeta *)as_type<ulong>(b.at.xy); h.rows = as_type<ulong>(b.rows); h.at = b.at.w;\n"
    "}\n";
static const char kBackFew[] =
    "struct RtHitBack { uint2 te; uint iid, gid, pid; };\n"
    "inline RtHitBack g_rt_pack(thread const RtHit &h) { return {as_type<uint2>(ulong(h.te)), h.iid, h.gid, h.pid}; }\n"
    "inline void g_rt_unpack(thread RtHit &h, thread const RtHitBack &b) { h.te = (const device GpuRtTlasEntry *)as_type<ulong>(b.te); h.iid = b.iid; h.gid = b.gid; h.pid = b.pid; }\n";
static const char kBack[] =
    "struct BufDescBack { uint4 d, at; uint2 size; uint4 a; uint2 b; };\n"
    "inline BufDescBack g_rt_pack(thread const BufDesc &x) { return {x.d, uint4(as_type<uint2>(x.base), as_type<uint2>(x.host)), as_type<uint2>(x.size), uint4(x.limit, x.fast_lim, x.stride, x.flags), uint2(x.fast_cnt, x.fast_olim)}; }\n"
    "inline void g_rt_unpack(thread BufDesc &x, thread const BufDescBack &b) {\n"
    "  x.d = b.d; x.base = as_type<ulong>(b.at.xy); x.host = as_type<ulong>(b.at.zw); x.size = as_type<ulong>(b.size); x.limit = b.a.x; x.fast_lim = b.a.y; x.stride = b.a.z; x.flags = b.a.w; x.fast_cnt = b.b.x; x.fast_olim = b.b.y;\n"
    "}\n"
    "struct WinBaseBack { uint4 at; uint2 lim; };\n"
    "inline WinBaseBack g_rt_pack(thread const WinBase &x) { return {uint4(as_type<uint2>(x.base), as_type<uint2>(x.host)), uint2(x.limit, x.wlimit)}; }\n"
    "inline void g_rt_unpack(thread WinBase &x, thread const WinBaseBack &b) { x.base = as_type<ulong>(b.at.xy); x.host = as_type<ulong>(b.at.zw); x.limit = b.lim.x; x.wlimit = b.lim.y; }\n";
static int plain(const char *type) { return !strcmp(type, "uint") || !strcmp(type, "bool"); }
static int whole(const char *s, size_t n) { int d = 0; for (size_t k = 0; k < n; k++) { if (s[k] == '{') d++; else if (s[k] == '}' && --d < 0) return 0; } return d == 0; }
static int replaceAll(Text *t, const char *s, size_t n, const char *from, const char *to) {   // how often
  const size_t f = strlen(from); int k = 0;
  const char *end = s + n;
  for (;;) {
    const char *x = memmem(s, (size_t)(end - s), from, f);
    if (!x) { textAdd(t, "%.*s", (int)(end - s), s); return k; }
    textAdd(t, "%.*s%s", (int)(x - s), s, to); s = x + f; k++;
  }
}
// Whether a text names the word w at all, and whether it may give it a new value: an assignment, a step, a part of it assigned, or handed to a call as it stands (that may be by reference).
static int named(const char *s, size_t n, const Name *w, int changed) {
  const char *end = s + n;
  for (const char *x = s; (x = memmem(x, (size_t)(end - x), w->name, (size_t)w->n)); x += w->n) {
    const char *f = x + w->n;
    if ((x > s && (isalnum((unsigned char)x[-1]) || x[-1] == '_' || x[-1] == '.')) || (f < end && (isalnum((unsigned char)*f) || *f == '_'))) continue;
    if (!changed) return 1;
    while (f < end && (*f == ' ' || *f == '.' || *f == '[' || *f == ']' || isalnum((unsigned char)*f) || *f == '_')) { if (*f == ' ' && f + 1 < end && isalpha((unsigned char)f[1])) break; f++; }
    if (f + 1 < end && *f == '=' && f[1] != '=') return 1;
    if (f + 1 < end && strchr("+-*/%&|^", *f) && (f[1] == '=' || f[1] == *f)) return 1;
    if (f + 2 < end && (*f == '<' || *f == '>') && f[1] == *f && f[2] == '=') return 1;
    const char *b = x; while (b > s && b[-1] == ' ') b--;
    if (b > s && strchr("(,&+-", b[-1]) && f < end && (*f == ',' || *f == ')')) return 1;
  }
  return 0;
}
// Where the outermost loop around the end of this text begins, else its end: what stands from there on runs again.
static size_t roundFrom(const char *s, size_t n) {
  size_t open[512]; int d = 0;
  for (size_t k = 0; k < n; k++) {
    if (s[k] == '{') { if (d == 512) return 0; open[d++] = k; } else if (s[k] == '}' && d) d--;
  }
  for (int k = 0; k + 1 < d; k++) {   // the last one open is the walk's own
    size_t a = open[k]; while (a && s[a - 1] != '\n') a--;
    if (memmem(s + a, open[k] - a, "for (", 5) || memmem(s + a, open[k] - a, "while (", 7) || memmem(s + a, open[k] - a, "do ", 3)) return a;
  }
  return n;
}
// structure.c names the registers nobody reads again behind the walk's exit: //@dead ID, then each with a space on both sides.
static int dead(const char *turn, size_t nturn, int id, const Name *w) {
  char at[40]; const int n = snprintf(at, sizeof at, "//@dead %d ", id);
  const char *stop = turn + nturn;
  for (const char *x = turn; (x = memmem(x, (size_t)(stop - x), at, (size_t)n));) {
    const char *end = memchr(x, '\n', (size_t)(stop - x));
    if (!end) return 0;
    for (const char *p = x + n - 1; p + w->n + 1 < end; p++) if (*p == ' ' && !memcmp(p + 1, w->name, (size_t)w->n) && p[1 + w->n] == ' ') return 1;
    x = end;
  }
  return 0;
}
static int gives(const Name *w, const char *turn, size_t nturn, const char *again, size_t nagain, size_t nround, const char *after, size_t nafter) {
  return (named(turn, nturn, w, 1) || named(again, nagain, w, 1)) && (nround || named(after, nafter, w, 0));   // in a round of an outer loop the walk itself may read it again
}
// turn: the text of a turn up to the question cond ("another turn?"); again: what is done before the next one. Writes the new text and, in c->more, the function; 0: nothing written.
static int moreTurns(C *c, int id, int any, const char *before, size_t nbefore, const char *turn, size_t nturn, const char *cond, const char *again, size_t nagain, const char *after, size_t nafter, Text *out) {
  static const char *const types[] = {"uint", "uint2", "uint3", "uint4", "int", "int2", "int3", "int4", "float", "float2", "float3", "float4", "bool", "ulong", "long", "ushort", "short", "half", "uchar", "char",
    "auto", "const", "constexpr", "thread", "device", "constant", "metal", "true", "false", "nullptr", "if", "do", "while", "for", "break", "continue", "simd_shuffle", "as_type",
    "BufDesc", "WinBase", "RtHit", "GpuRtInstMeta", "GpuRtTlasEntry", "WINDOW", "LANE", "FENCE", "FENCE_DEV", "FENCE_TEX", "FENCE_TEX_TG", NULL};
  static const char *const own[] = {"env", "lane", "scc", "scc_", "_tb", "_tu", "_tm", "_tU", "go", "rt_iq_", NULL};   // a turn makes them before it reads them
  static const char *const args[] = {"simd_", "index_", "sg_", "group_", "bvh_win_", "rt_c_", "rt_w_", NULL};
  if (!whole(turn, nturn) || !whole(again, nagain) || memmem(again, nagain, "break", 5) || memmem(turn, nturn, "simdgroup", 9)) return 0;
  char step[64], commit[] = "g_rt_commit(rt_w_, rt_iq_)";
  snprintf(step, sizeof step, "g_rt_next(rt_w_, rt_iq_, rt_c_, %s, false)", any ? "true" : "false");
  Names in = {0}, outer = {0};
  Text pass = {0}, args_ = {0}, back = {0}, form = {0}, types_ = {0};
  int ok = namesIn(turn, nturn, &in) && namesIn(again, nagain, &in) && namesIn(before, nbefore, &outer) && (!c->decl.p || namesIn(c->decl.p, c->decl.n, &outer)), nt = 0;
  Text one = {0}, none = {0};
  const size_t round = roundFrom(before, nbefore);
  ok = ok && replaceAll(&form, turn, nturn, step, "g_rt_first(rt_w_, rt_c_, ") == 1;
  free(form.p); form = (Text){0};
  for (int k = 0; ok && k < in.n; k++) {
    const Name *w = &in.of[k];
    const char *kept = keptType(w->name, w->n);
    if (isWord(w->name, w->n, types) || isWord(w->name, w->n, own)) continue;
    if (w->declared && !kept) continue;
    const Name *o = nameOf(&outer, w->name, w->n, 0);
    if (!kept && !isWord(w->name, w->n, args) && !(o && o->declared)) { ok = 0; break; }
    if (kept) { textAdd(&args_, ", %s %s", kept, w->name); if (!dead(turn, nturn, id, w) && gives(w, turn, nturn, again, nagain, nbefore - round, after, nafter)) { in.of[k].back = 1; textAdd(&back, "  %s%s %s;\n", kept, plain(kept) ? "" : "Back", w->name); } }
    else { textAdd(&args_, ", T%d %s", nt, w->name); textAdd(&types_, "%stypename T%d", nt ? ", " : "", nt); nt++; }
    textAdd(&pass, ", %s", w->name);
  }
  Text loop = {0};
  ok = ok && nt && back.p;
  if (ok) {
    replaceAll(&loop, turn, nturn, "g_rt_next(", "g_rt_again(");
    if (!c->more.n) textAdd(&c->more, "%s%s", c->rtFew ? kBackFew : kBackHit, kBack);
    textAdd(&c->more, "struct RtMore%d {\n%s};\ntemplate <%s> __attribute__((always_inline)) static RtMore%d g_rt_more_%d(constant gpuEnv &env, uint lane%s) {\n"
            "metal::raytracing::intersection_query<metal::raytracing::triangle_data, metal::raytracing::instancing> rt_iq_;\n"
            "uint _tu = 0u, _tm = 0u; ulong _tU = 0ul; bool _tb = false, scc = false, scc_ = false; int go = 0;\nfor (;;) {\n%sif (%s) {\n%.*scontinue;\n}\nbreak;\n}\nRtMore%d o_;\n",
            id, back.p, types_.p ? types_.p : "", id, id, args_.p, loop.p, cond, (int)nagain, again, id);
    for (int k = 0; k < in.n; k++) if (in.of[k].back) textAdd(&c->more, plain(keptType(in.of[k].name, in.of[k].n)) ? "o_.%s = %s;\n" : "o_.%s = g_rt_pack(%s);\n", in.of[k].name, in.of[k].name);
    textAdd(&c->more, "return o_;\n}\n");
    char first[64]; snprintf(first, sizeof first, "g_rt_first(rt_w_, rt_c_, %s)", any ? "true" : "false");
    replaceAll(&form, turn, nturn, step, first); replaceAll(&one, form.p, form.n, commit, "rt_w_.st = 3u");
    free(form.p); form = (Text){0};
    replaceAll(&form, turn, nturn, step, "false"); replaceAll(&none, form.p, form.n, commit, "rt_w_.st = 3u");
    textAdd(out, "{\n%s}\nif (%s) {\n%.*sif (rt_w_.st == 3u) {\n{\n%s}\nif (%s) {\n%.*s}\n}\nif (%s) {\nconst RtMore%d o_ = g_rt_more_%d(env, lane%s);\n",
            one.p, cond, (int)nagain, again, none.p, cond, (int)nagain, again, cond, id, id, pass.p);
    for (int k = 0; k < in.n; k++) if (in.of[k].back) textAdd(out, plain(keptType(in.of[k].name, in.of[k].n)) ? "%s = o_.%s;\n" : "g_rt_unpack(%s, o_.%s);\n", in.of[k].name, in.of[k].name);
    textAdd(out, "}\n}\n");
  }
  free(loop.p); free(pass.p); free(args_.p); free(back.p); free(form.p); free(types_.p); free(one.p); free(none.p);
  namesFree(&in); namesFree(&outer);
  return ok;
}

// structure.c marks where a turn begins (//@turn), where its question stands (//@end), what is done before the next one, up to //@out, and what follows the loop, up to //@done.
static char *mark(char *from, const char *what, int id, char **behind) {
  char w[40]; const int n = snprintf(w, sizeof w, "//@%s %d\n", what, id);
  char *x = strstr(from, w);
  if (x) *behind = x + n;
  return x;
}
void rtMoreAll(C *c) {
  if (!c->rtBranch || !c->rtWords || !c->body.p) return;
  for (;;) {   // from the last to the first: a walk inside another one's test is ready before the outer one is taken
    char *at = NULL;
    for (char *x = c->body.p; (x = strstr(x, "//@turn ")); x++) at = x;
    if (!at) return;
    int id = 0, any = 0;
    char *turn = strchr(at, '\n') + 1, *q = NULL, *stay = NULL, *o = NULL, *out = NULL, *d = NULL, *rest = NULL;
    Text now = {0};
    if (sscanf(at, "//@turn %d %d", &id, &any) == 2 && (q = mark(turn, "end", id, &stay)) && (o = mark(stay, "out", id, &out)) && (d = mark(out, "done", id, &rest))) {
      static const char go[] = "continue;\n", other[] = "} else {\n", close[] = "}\n";
      char cond[16] = "";
      char *again = strchr(stay, '\n') + 1;
      if (sscanf(stay, "if (%15[^)]", cond) == 1 && !strcmp(cond, "scc") && o - again >= (long)sizeof go - 1 && !strncmp(o - (sizeof go - 1), go, sizeof go - 1) && !strncmp(out, other, sizeof other - 1) && !strncmp(rest, close, sizeof close - 1)
          && !memmem(again, (size_t)(o - again) - (sizeof go - 1), "continue", 8)
          && moreTurns(c, id, any, c->body.p, (size_t)(at - c->body.p), turn, (size_t)(q - turn), cond, again, (size_t)(o - again) - (sizeof go - 1), out, strlen(out), &now)) {
        out += sizeof other - 1; rest += sizeof close - 1;
        Text all = {0};
        textAdd(&all, "%.*s%s%.*s%s", (int)(at - c->body.p), c->body.p, now.p, (int)(d - out), out, rest);
        free(c->body.p); c->body = all; free(now.p);
        continue;
      }
    }
    free(now.p);
    at[2] = ' ';   // this one stays a loop
  }
}
