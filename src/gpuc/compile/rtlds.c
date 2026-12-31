// rtlds.c: group memory nobody reads (native ray text only).
// A guest ray program keeps its walk's stack in group memory. In the native text the walk is the ray unit's: the parts that read the stack stand in `if (!rt_hw_N_) {` with rt_hw_N_ a constant true, but
// the program's stores and their simdgroup barriers around the walk are still done for every ray. When no read, exchange or other use is left outside those dead parts, nothing can see what is stored:
// group memory ends with the group. Then the dead parts, the stores and the barriers for them go, and with them the memory.
#include "gpuc.h"

// The line at `s` (without blanks in front) and its length without the line end.
static const char *lineOf(const char *s, size_t *n) {
  const char *e = strchr(s, '\n');
  if (!e) e = s + strlen(s);
  while (s < e && *s == ' ') s++;
  *n = (size_t)(e - s);
  return s;
}
static int starts(const char *s, size_t n, const char *w) { const size_t k = strlen(w); return n >= k && !memcmp(s, w, k); }
static int holds(const char *s, size_t n, const char *w) {
  const size_t k = strlen(w);
  for (size_t i = 0; i + k <= n; i++) if (!memcmp(s + i, w, k)) return 1;
  return 0;
}
// Is it `if (!rt_hw_N_) {` and nothing more?
static int deadHead(const char *s, size_t n) {
  if (!starts(s, n, "if (!rt_hw_")) return 0;
  size_t i = 11;
  while (i < n && s[i] >= '0' && s[i] <= '9') i++;
  return i > 11 && n - i == 4 && !memcmp(s + i, "_) {", 4);
}

// 1: the group memory is gone from c->body and c->usesLds is 0. 0: nothing is changed.
static int dropLds(C *c) {
  if (!c->rtNative || !c->usesLds || c->tg64 || c->dual || !c->body.p || (c->decl.p && (strstr(c->decl.p, "lds_") || strstr(c->decl.p, "LDS_")))) return 0;
  char *to = malloc(c->body.n + 1);
  if (!to) return 0;
  size_t n = 0, len;
  int depth = 0, stores = 0;   // depth: open braces of the dead part we are in
  for (const char *at = c->body.p, *end = c->body.p + c->body.n; at < end;) {
    const char *s = lineOf(at, &len), *next = s + len + (s + len < end);
    if (!depth && deadHead(s, len)) depth = 1;
    else if (depth) {
      for (size_t i = 0; i < len; i++) {
        depth += s[i] == '{' ? 1 : s[i] == '}' ? -1 : 0;
        if (!depth && len != 1) { free(to); return 0; }   // its last brace is not alone on the line (an else, say): not the shape we know
      }
    } else if ((starts(s, len, "LDS_W(") || starts(s, len, "LDS_W2(")) && len > 2 && !memcmp(s + len - 2, ");", 2) && !memchr(s, ';', len - 1) && !holds(s, len, "LDS_R") && !holds(s, len, "lds_")) stores++;
    else if (len == strlen("simdgroup_barrier(mem_flags::mem_threadgroup);") && starts(s, len, "simdgroup_barrier(mem_flags::mem_threadgroup);")) ;
    else if (holds(s, len, "LDS_") || holds(s, len, "lds_")) { free(to); return 0; }   // someone looks
    else { memcpy(to + n, at, (size_t)(next - at)); n += (size_t)(next - at); }
    at = next;
  }
  if (depth || !stores) { free(to); return 0; }
  to[n] = 0;
  memcpy(c->body.p, to, n + 1);
  c->body.n = n;
  c->usesLds = 0;
  free(to);
  return 1;
}
int rtDropLds(C *c) {
  const int gone = dropLds(c);
  if (c->ldsMustGo && c->usesLds) refuse(c, "rt-native: group memory in a part that lanes leave one by one");
  return gone;
}
