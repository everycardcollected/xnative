// constmem.h: the game's constant buffers are read from Metal's constant memory, in the text that metal-objdump prints of a converter library.
// Why: the converter hands every buffer over as device memory. From constant memory Apple's compiler may read a fixed place once for a whole dispatch and keep it out of the thread's registers: 5494e3e4 126 registers and
// 112 bytes in memory -> 103 and none, job .170 -> .146 ms; e9e132dd .102 -> .091 (gap-const-1). Larger shaders get slower with it, so only a row of xn_heavy.h asks for it.
// Exact: a pointer is changed only if it comes from a heap entry of a kind the caller names (constant buffers, our own user words: only scalar loads read them), if everything made of it is a read at a fixed place, and nothing
// writes through it. Scalar loads go through a cache of the console that doesn't see what the shader itself writes, so they need not see it here either; the caller asks for it only where nothing empties that cache.
// The text is that of helper light's constmem.py with "fixed", but without its renaming. Whatever is not understood stays device memory. Text in, text out: tests/unit/test_constmem.c.
#pragma once
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef struct { const char *p; uint32_t n; int32_t def, next, first; } CmName;   // def: the line that makes the value; first, next: into uses
typedef struct { uint32_t line; int32_t next; } CmUse;
typedef struct {
  const char **l; uint32_t *len, n;
  CmName *nm; uint32_t nnm, nmroom, *hash, hashn;
  CmUse *use; uint32_t nuse, useroom;
  int bad;
} Cm;
static int cmChar(char c) { return isalnum((unsigned char)c) || c == '_' || c == '.' || c == '$' || c == '-'; }
static uint32_t cmName(Cm *c, const char *p, uint32_t n) {   // number of a value's name (without %)
  uint64_t h = 1469598103934665603ull;
  for (uint32_t i = 0; i < n; i++) h = (h ^ (uint8_t)p[i]) * 1099511628211ull;
  uint32_t at = (uint32_t)(h ^ h >> 32) & (c->hashn - 1u);
  while (c->hash[at]) { const CmName *m = &c->nm[c->hash[at] - 1u]; if (m->n == n && !memcmp(m->p, p, n)) return c->hash[at] - 1u; at = (at + 1u) & (c->hashn - 1u); }
  if (c->nnm == c->nmroom) { c->bad = 1; return 0; }
  c->nm[c->nnm] = (CmName){p, n, -1, -1, -1};
  c->hash[at] = ++c->nnm;
  return c->nnm - 1u;
}
// The next value's name in line l from *at on (types such as %struct.x are none), or NULL.
static const char *cmNext(const char *l, uint32_t len, uint32_t *at, uint32_t *n) {
  for (uint32_t i = *at; i < len; i++) {
    if (l[i] != '%' || i + 1u >= len || !cmChar(l[i + 1u])) continue;
    uint32_t e = i + 1u;
    while (e < len && cmChar(l[e])) e++;
    *at = e; *n = e - i - 1u;
    if ((*n > 7u && !memcmp(l + i + 1u, "struct.", 7)) || (*n > 6u && (!memcmp(l + i + 1u, "class.", 6) || !memcmp(l + i + 1u, "union.", 6)))) { i = e - 1u; continue; }
    return l + i + 1u;
  }
  *at = len;
  return NULL;
}
static const char *cmFind(const char *l, uint32_t len, const char *t) {
  const uint32_t n = (uint32_t)strlen(t);
  for (uint32_t i = 0; i + n <= len; i++) if (l[i] == t[0] && !memcmp(l + i, t, n)) return l + i;
  return NULL;
}
static int cmStarts(const char *p, const char *end, const char *t) { const size_t n = strlen(t); return (size_t)(end - p) >= n && !memcmp(p, t, n); }
static const char *cmRight(const Cm *c, uint32_t i) { const char *e = cmFind(c->l[i], c->len[i], " = "); return e ? e + 3 : NULL; }   // what makes the value of line i
static const char *cmMade(const Cm *c, uint32_t v, const char **end) {   // what makes value v, or NULL
  if (c->nm[v].def < 0) return NULL;
  const uint32_t i = (uint32_t)c->nm[v].def;
  *end = c->l[i] + c->len[i];
  return cmRight(c, i);
}
static int cmValue(Cm *c, const char *p, const char *end, uint32_t *v, const char **after) {   // "%name" exactly here
  if (p >= end || *p != '%') return 0;
  uint32_t at = 0, n;
  const char *q = cmNext(p, (uint32_t)(end - p), &at, &n);
  if (q != p + 1) return 0;
  *v = cmName(c, q, n); *after = p + at;
  return 1;
}
static int cmNumber(const char *p, const char *end, uint64_t *x, const char **after) {
  uint64_t r = 0; const char *q = p;
  while (q < end && *q >= '0' && *q <= '9' && r < 1u << 30) r = r * 10u + (uint64_t)(*q++ - '0');
  *x = r; *after = q;
  return q != p && (q == end || *q < '0' || *q > '9');
}
// OP[ nsw][ nuw] i32 %v, NUMBER
static int cmStep(Cm *c, uint32_t of, const char *op, const char *op2, uint32_t *v, uint64_t *x) {
  const char *end, *p = cmMade(c, of, &end), *q;
  if (!p) return 0;
  if (cmStarts(p, end, op)) p += strlen(op); else if (op2 && cmStarts(p, end, op2)) p += strlen(op2); else return 0;
  for (;;) if (cmStarts(p, end, " nsw") || cmStarts(p, end, " nuw")) p += 4; else break;
  return cmStarts(p, end, " i32 ") && cmValue(c, p + 5, end, v, &q) && cmStarts(q, end, ", ") && cmNumber(q + 2, end, x, &q) && q == end;
}
// Heap entry a pointer comes from, or -1: its place in the table is 24 bytes an entry, from 0 or from the shader's own start (word 107 of our root table).
static int cmEntry(Cm *c, uint32_t v) {
  uint64_t off = 0, x;
  uint32_t dyn = UINT32_MAX;
  const char *end, *p, *q;
  for (int turn = 0; turn < 9 && c->nm[v].def >= 0; turn++) {
    if (!(p = cmMade(c, v, &end))) return -1;
    if (cmStarts(p, end, "bitcast ")) {
      const char *t = cmFind(p, (uint32_t)(end - p), " to ");
      if (!t) return -1;
      const char *b = t;
      while (b > p && *b != '%') b--;
      if (!cmValue(c, b, end, &v, &q) || q != t) return -1;
      continue;
    }
    if (cmStarts(p, end, "getelementptr inbounds ")) p += 23; else if (cmStarts(p, end, "getelementptr ")) p += 14; else return -1;
    if (!cmStarts(p, end, "i8, i8 addrspace(2)* ") || !cmValue(c, p + 21, end, &v, &q) || !cmStarts(q, end, ", i64 ")) return -1;
    q += 6;
    if (cmNumber(q, end, &x, &p) && p == end) off += x;
    else if (dyn == UINT32_MAX && cmValue(c, q, end, &dyn, &p) && p == end) continue;
    else return -1;
  }
  if (c->nm[v].def >= 0) return -1;
  if (dyn != UINT32_MAX) {
    uint32_t a, b;
    if (!(p = cmMade(c, dyn, &end)) || !cmStarts(p, end, "sext i32 ") || !cmValue(c, p + 9, end, &a, &q) || !cmStarts(q, end, " to i64")) return -1;
    if (cmStep(c, a, "add", "or", &b, &x)) { off += x; a = b; }
    if (!cmStep(c, a, "mul", NULL, &b, &x) || x != 24u) return -1;
    if (!(p = cmMade(c, b, &end)) || !cmStarts(p, end, "load i32, i32 addrspace(2)* ") || !cmValue(c, p + 28, end, &a, &q)) return -1;
    if (!(p = cmMade(c, a, &end)) || !cmStarts(p, end, "bitcast i8 addrspace(2)* ") || !cmValue(c, p + 25, end, &b, &q)) return -1;
    if (!(p = cmMade(c, b, &end)) || !cmStarts(p, end, "getelementptr i8, i8 addrspace(2)* ") || !cmValue(c, p + 35, end, &a, &q) || !cmStarts(q, end, ", i64 428") || q + 9 != end) return -1;
  }
  return off % 24u ? -1 : (int)(off / 24u);
}
// Everything made of pointer v is a read, at a fixed place? Marks the lines, counts the reads.
static int cmReads(Cm *c, uint32_t v, uint8_t *mark, uint32_t *list, uint32_t *n, uint32_t *reads, int depth) {
  if (depth > 12) return 0;
  for (int32_t u = c->nm[v].first; u >= 0; u = c->use[u].next) {
    const uint32_t i = c->use[u].line;
    const char *p = cmRight(c, i), *end = c->l[i] + c->len[i];
    if (!p || cmStarts(p, end, "load atomic") || cmStarts(p, end, "load volatile")) return 0;
    const int load = cmStarts(p, end, "load "), cast = cmStarts(p, end, "bitcast ") && end[-1] == '*', step = cmStarts(p, end, "getelementptr ");
    if (!load && !cast && !step) return 0;
    if (mark[i]) continue;
    mark[i] = 1u; list[(*n)++] = i;
    if (load) { ++*reads; continue; }
    if (step) {
      uint32_t at = 0, len, values = 0;
      const uint32_t left = (uint32_t)(end - p);
      while (cmNext(p, left, &at, &len)) values++;
      if (values != 1u) return 0;   // a place worked out at run time
    }
    uint32_t to; const char *q;
    if (!cmStarts(c->l[i], end, "  %") || !cmValue(c, c->l[i] + 2, end, &to, &q) || !cmReads(c, to, mark, list, n, reads, depth + 1)) return 0;
  }
  return 1;
}
static void cmAdd(char **o, const char *p, uint32_t n) { memcpy(*o, p, n); *o += n; }
// text: from source_filename on. kinds: may the heap entry be constant memory? Returns the new text, or NULL if nothing changes. *pointers, *reads: how much did.
static char *constText(const char *text, const uint8_t *kinds, uint32_t nkinds, size_t *size, uint32_t *pointers, uint32_t *reads) {
  Cm c = {0};
  char *out = NULL;
  *pointers = *reads = 0;
  const char *def = !strncmp(text, "define ", 7) ? text : strstr(text, "\ndefine "), *end = def ? strstr(def, "\n}") : NULL;
  if (!end || strstr(end + 2, "\ndefine ") || strstr(text, "%cm.")) return NULL;   // one function, as the converter leaves it, and none of our names in it
  def += *def == '\n';
  for (const char *p = def; p < end; p++) { c.n += *p == '\n'; c.nmroom += *p == '%'; }
  c.n++; c.nmroom += 16u; c.useroom = c.nmroom;
  for (c.hashn = 1024u; c.hashn < c.nmroom * 2u; c.hashn *= 2u) {}
  c.l = calloc(c.n, sizeof *c.l); c.len = calloc(c.n, sizeof *c.len); c.nm = calloc(c.nmroom, sizeof *c.nm); c.hash = calloc(c.hashn, sizeof *c.hash); c.use = calloc(c.useroom, sizeof *c.use);
  uint8_t *mark = calloc(c.n, 1u), *turn = calloc(c.n, 1u);   // turn: 1 the pointer itself, 2 a line made of it
  uint32_t *list = calloc(c.n, sizeof *list);
  if (!c.l || !c.len || !c.nm || !c.hash || !c.use || !mark || !turn || !list) goto done;
  uint32_t n = 0;
  for (const char *p = def; p <= end; n++) { const char *e = memchr(p, '\n', (size_t)(end - p)); if (!e) e = end; c.l[n] = p; c.len[n] = (uint32_t)(e - p); p = e + 1; }
  c.n = n;
  for (uint32_t i = 1; i < n && !c.bad; i++) {
    uint32_t at = 0, len;
    const char *left = NULL, *q;
    if (cmStarts(c.l[i], c.l[i] + c.len[i], "  %") && cmRight(&c, i)) {
      q = cmNext(c.l[i], c.len[i], &at, &len);
      if (q == c.l[i] + 3 && cmStarts(q + len, c.l[i] + c.len[i], " = ")) { left = q; c.nm[cmName(&c, q, len)].def = (int32_t)i; } else at = 0;
    }
    (void)left;
    while ((q = cmNext(c.l[i], c.len[i], &at, &len))) {
      const uint32_t v = cmName(&c, q, len);
      if (c.bad || c.nuse == c.useroom) { c.bad = 1; break; }
      c.use[c.nuse] = (CmUse){i, c.nm[v].first}; c.nm[v].first = (int32_t)c.nuse++;
    }
  }
  for (uint32_t i = 1; i < n && !c.bad; i++) {
    const char *e = c.l[i] + c.len[i], *p = cmRight(&c, i), *q;
    uint32_t to, from;
    if (!p || !cmStarts(p, e, "load ") || !cmStarts(c.l[i], e, "  %") || !cmValue(&c, c.l[i] + 2, e, &to, &q)) continue;
    // load T addrspace(1)*, T addrspace(1)* addrspace(2)* %from ...
    const char *t = p + 5, *s1 = cmFind(t, (uint32_t)(e - t), " addrspace(1)*, ");
    if (!s1) continue;
    const uint32_t tn = (uint32_t)(s1 - t);
    const char *t2 = s1 + 16;
    if ((uint32_t)(e - t2) < tn || memcmp(t2, t, tn) || !cmStarts(t2 + tn, e, " addrspace(1)* addrspace(2)* ") || cmFind(t, tn, "_t") || cmFind(t, tn, "struct")) continue;
    if (!cmValue(&c, t2 + tn + 29, e, &from, &q)) continue;
    const int k = cmEntry(&c, from);
    if (c.bad || k < 0 || (uint32_t)k >= nkinds || !kinds[k]) continue;
    uint32_t got = 0, r = 0;
    const int ok = cmReads(&c, to, mark, list, &got, &r, 0);
    for (uint32_t j = 0; j < got; j++) { mark[list[j]] = 0u; if (ok && r) turn[list[j]] = 2u; }
    if (!ok || !r) continue;
    turn[i] = 1u; ++*pointers; *reads += r;
  }
  if (c.bad || !*pointers) goto done;
  const size_t total = strlen(text);
  char *o = out = malloc(total + (size_t)*pointers * 1024u + 1u);
  if (!out) goto done;
  cmAdd(&o, text, (uint32_t)(def - text));
  uint32_t made = 0;
  for (uint32_t i = 0; i < n; i++) {
    const char *p = c.l[i], *e = p + c.len[i];
    if (turn[i] == 1u) {
      const char *r = cmRight(&c, i), *t = r + 5, *s1 = cmFind(t, (uint32_t)(e - t), " addrspace(1)*, ");
      const uint32_t tn = (uint32_t)(s1 - t);
      const char *v = s1 + 16 + tn + 29, *q; uint32_t from;
      if (tn > 60u || !cmValue(&c, v, e, &from, &q) || q - v > 60) { free(out); out = NULL; goto done; }
      o += snprintf(o, 512u, "  %%cm.%u = bitcast %.*s addrspace(1)* addrspace(2)* %.*s to %.*s addrspace(2)* addrspace(2)*\n", made, (int)tn, t, (int)(q - v), v, (int)tn, t);
      cmAdd(&o, p, (uint32_t)(r - p));
      o += snprintf(o, 512u, "load %.*s addrspace(2)*, %.*s addrspace(2)* addrspace(2)* %%cm.%u", (int)tn, t, (int)tn, t, made++);
      cmAdd(&o, q, (uint32_t)(e - q));
    } else if (turn[i] == 2u) {
      while (p < e) { const char *a = cmFind(p, (uint32_t)(e - p), "addrspace(1)*"); if (!a) break; cmAdd(&o, p, (uint32_t)(a - p)); cmAdd(&o, "addrspace(2)*", 13u); p = a + 13; }
      cmAdd(&o, p, (uint32_t)(e - p));
    } else cmAdd(&o, p, c.len[i]);
    if (i + 1u < n) *o++ = '\n';
  }
  const size_t rest = total - (size_t)(end - text);
  memcpy(o, end, rest); o += rest; *o = 0;
  *size = (size_t)(o - out);
done:
  free(c.l); free(c.len); free(c.nm); free(c.hash); free(c.use); free(mark); free(turn); free(list);
  return out;
}
