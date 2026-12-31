// exec_form_facts.h: what a faster form of a compute shader takes for granted about the game's buffers, checked on the CPU before each dispatch (src/gfx/form_facts.tsv).
// One check for both kinds of shader: our own Metal text, which reads its buffer descriptions itself on the GPU, and the converter's programs, whose descriptions we read at the bind.
// A description is named by where the SHADER finds it: "u8" = user words 8 to 11, "t5+64" = 64 bytes into the table whose address stands in user word 5.
// All facts hold: the fast form may run. One does not, or a description cannot be read now (the GPU still has to write it): today's form runs. No Metal in here: tests/unit/test_form_facts.c.
//
// XNATIVE_FORM_FACTS / "set FORM_FACTS n": 0 off (the start value: nothing here runs), 1 check, 2 plant: every check fails, 3 check and count, but always run today's form.
// The fast form is either the second form of the shader's row in xn_heavy.h, made from the game's code (exec_form_facts.inc), or a copy from a folder (xn_shader_alt.inc). With 0 a second form never runs, and a copy
// runs unchecked. With XNATIVE_HEAVY=1 and a row that has a second form the start value is 1.
#ifndef EXEC_FORM_FACTS_H
#define EXEC_FORM_FACTS_H
#include "exec_native_bind.h"
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { XN_FORM_FACTS = 24, XN_FORM_ROWS = 64 };
enum {
  XN_FF_PLAIN = 1u,   // linear rows, no lane added to the index, the index compared with the number of rows (range rule 0 or 1), all of it inside one GiB of the game's memory
  XN_FF_READ = 2u,    // the fast form reads it as constant memory: no buffer this dispatch writes may overlap it
  XN_FF_WRITE = 4u,   // this shader writes it
  XN_FF_APART = 16u,  // shares no word of memory with any other fact of the line that says so too, if the shader writes one of the two: the fast form orders nothing between them
  XN_FF_TABLE = 8u,   // the table itself, `min` bytes of it, not a description in it
};
enum {   // why today's form runs
  XN_FF_OK = 0, XN_FF_UNREAD, XN_FF_FORMAT, XN_FF_CHANNEL, XN_FF_STRIDE, XN_FF_ROWS, XN_FF_SIZE, XN_FF_BAND, XN_FF_ALIGN, XN_FF_WRITTEN, XN_FF_SAME, XN_FF_KIND, XN_FF_OVERLAP, XN_FF_PLANT, XN_FF_WHYS
};
static const char *const kXnFormWhy[XN_FF_WHYS] = {"holds", "a description cannot be read yet", "another format", "other channels", "another stride", "rows not plain", "too short", "over the end of a GiB",
                                                   "address not aligned", "written by the same dispatch", "the same memory twice", "another kind of picture", "two buffers overlap", "planted"};
typedef struct {
  uint8_t in_table, word, flags, channels;   // channels: so many must come in their own order (x, xy, ..); 0: not asked
  uint32_t off, min;                         // byte offset in the table; least size in bytes
  uint16_t stride;                           // 0xffff: not asked
  uint8_t kind, not_as;                      // kind: 1 + the number kind of a picture (0 float, 1 uint, 2 sint), 0: not asked; not_as: 1 + the fact whose memory must be another
  uint64_t fmt[2];                           // which of the 128 formats will do; none set: not asked
} XnFormFact;
typedef struct {
  uint64_t guest;
  uint8_t n, consts, apart;   // apart: some facts say XN_FF_APART
  XnFormFact f[XN_FORM_FACTS];
  _Atomic uint64_t held, why[XN_FF_WHYS], ran, made, ready, second;   // checks that held; those that did not, by reason; dispatches a fast form really had; second forms: pipelines made, beside a general one, dispatches they had
  _Atomic uint32_t said;
} XnFormRow;

// "a403e76ec4754f54 t5+0:fmt=20|21|22,x,stride=4,plain t5:read=464 .." ; '#' starts a comment. A line that reads anything as constant memory must say "allwrites": it lists every buffer the shader writes.
// In a line with "read" or "apart" every written buffer must be plain: under range rules 2 and 3 a shader may write past the end the description names, and its size says nothing about where.
static inline int xnFormParse(const char *s, XnFormRow *r) {
  char *e = NULL;
  int all = 0;
  memset(r, 0, sizeof *r);
  r->guest = strtoull(s, &e, 16);
  if (e - s != 16 || (*e != ' ' && *e != '\t')) return 0;
  for (s = e;;) {
    while (*s == ' ' || *s == '\t') s++;
    if (!*s || *s == '\n' || *s == '#') break;
    if (!strncmp(s, "allwrites", 9)) { all = 1; s += 9; continue; }
    if (r->n >= XN_FORM_FACTS || (*s != 't' && *s != 'u')) return 0;
    XnFormFact *const f = &r->f[r->n];
    f->in_table = *s == 't'; f->stride = 0xffffu;
    unsigned long v = strtoul(s + 1, &e, 10);
    if (e == s + 1 || v > 255u) return 0;
    f->word = (uint8_t)v;
    int whole = f->in_table;   // "t5" without an offset: the table
    if (f->in_table && *e == '+') { s = e + 1; v = strtoul(s, &e, 10); if (e == s || v > 0xffffffu || (v & 3u)) return 0; f->off = (uint32_t)v; whole = 0; }
    if (*e != ':') return 0;
    if (whole) f->flags |= XN_FF_TABLE;
    do {
      s = e + 1;
      if (!strncmp(s, "fmt=", 4)) {
        e = (char *)s + 3;
        do { s = e + 1; v = strtoul(s, &e, 10); if (e == s || v > 127u) return 0; f->fmt[v >> 6] |= 1ull << (v & 63u); } while (*e == '|');
      } else if (!strncmp(s, "stride=", 7)) { v = strtoul(s + 7, &e, 10); if (e == s + 7 || v > 0x3fffu) return 0; f->stride = (uint16_t)v; }
      else if (!strncmp(s, "min=", 4)) { v = strtoul(s + 4, &e, 10); if (e == s + 4) return 0; f->min = (uint32_t)v; }
      else if (!strncmp(s, "read=", 5)) { if (!whole) return 0; v = strtoul(s + 5, &e, 10); if (e == s + 5 || !v) return 0; f->min = (uint32_t)v; f->flags |= XN_FF_READ; }
      else if (!strncmp(s, "read", 4)) { if (whole) return 0; f->flags |= XN_FF_READ; e = (char *)s + 4; }
      else if (!strncmp(s, "write", 5)) { if (whole) return 0; f->flags |= XN_FF_WRITE; e = (char *)s + 5; }
      else if (!strncmp(s, "apart", 5)) { if (whole) return 0; f->flags |= XN_FF_APART; e = (char *)s + 5; }
      else if (!strncmp(s, "plain", 5)) { f->flags |= XN_FF_PLAIN; e = (char *)s + 5; }
      else if (!strncmp(s, "kind=", 5)) { v = strtoul(s + 5, &e, 10); if (e == s + 5 || v > 2u) return 0; f->kind = (uint8_t)(v + 1u); }
      else if (!strncmp(s, "not=", 4)) { v = strtoul(s + 4, &e, 10); if (e == s + 4 || v >= r->n) return 0; f->not_as = (uint8_t)(v + 1u); }   // the number of an earlier fact in the line, from 0
      else if (*s == 'x') { f->channels = 1; e = (char *)s + 1; while (f->channels < 4u && *e == "xyzw"[f->channels]) { f->channels++; e++; } }
      else return 0;
    } while (*e == ',');
    if (*e && *e != ' ' && *e != '\t' && *e != '\n') return 0;
    if (whole && f->flags != (XN_FF_TABLE | XN_FF_READ)) return 0;   // of a table only "read=" can be asked
    if ((f->flags & XN_FF_APART) && !(f->flags & XN_FF_PLAIN)) return 0;
    r->consts |= (f->flags & XN_FF_READ) != 0u; r->apart |= (f->flags & XN_FF_APART) != 0u;
    r->n++; s = e;
  }
  if (r->consts || r->apart) for (uint32_t i = 0; i < r->n; i++) if ((r->f[i].flags & (XN_FF_WRITE | XN_FF_PLAIN)) == XN_FF_WRITE) return 0;
  return r->n && (all || !r->consts);
}

// The number kind of a picture's format, as g_vcls of our Metal text has it: 0 float, 1 uint, 2 sint.
static inline uint32_t xnFormKind(uint32_t word1) {
  const uint32_t f = word1 >> 20 & 0x1ffu;
  uint32_t b = 0u;
  if (f - 1u < 63u) b = (uint32_t)(0x5041010008140820ull >> (f - 1u)) & 3u;
  else if (f - 69u < 8u) b = 0x92u >> (f - 69u) & 3u;
  return b >> 1 | (b & 1u) << 1;
}
static inline uint64_t xnFormBytes(const uint32_t w[4]) { const uint32_t st = w[1] >> 16 & 0x3fffu; return st ? (uint64_t)st * w[2] : w[2]; }

// w[i]: the four words of description i (of a table fact: unused), tab[i]: the address of its table. *at: the fact that does not hold.
static inline uint32_t xnFormHolds(const XnFormRow *r, uint32_t (*w)[8], const uint64_t *tab, uint32_t *at) {
  uint64_t lo[XN_FORM_FACTS], hi[XN_FORM_FACTS];
  for (uint32_t i = 0; i < r->n; i++) {
    const XnFormFact *const f = &r->f[i];
    const uint32_t *const d = w[i];
    *at = i;
    if (f->flags & XN_FF_TABLE) { lo[i] = tab[i]; hi[i] = tab[i] + f->min; continue; }
    if (f->kind) { if (xnFormKind(d[1]) + 1u != f->kind || (!d[1] && d[0])) return XN_FF_KIND;   // no second word: the shader asks our own row of views, which we don't read here
      lo[i] = hi[i] = d[0] | (uint64_t)(d[1] & 0xffu) << 32; }
    else {
      lo[i] = d[0] | (uint64_t)(d[1] & 0xffffu) << 32; hi[i] = lo[i] + xnFormBytes(d);
      const uint32_t fm = d[3] >> 12 & 127u;
      if ((f->fmt[0] | f->fmt[1]) && !(f->fmt[fm >> 6] >> (fm & 63u) & 1u)) return XN_FF_FORMAT;
      if (f->channels && ((d[3] ^ 0xfacu) & ((1u << 3u * f->channels) - 1u))) return XN_FF_CHANNEL;
      if (f->stride != 0xffffu && (d[1] >> 16 & 0x3fffu) != f->stride) return XN_FF_STRIDE;
      if (hi[i] - lo[i] < f->min) return XN_FF_SIZE;
      if (f->flags & XN_FF_PLAIN) {
        const uint32_t st = d[1] >> 16 & 0x3fffu;
        if (d[1] >> 30 || (d[3] & 0x20800000u) || !st) return XN_FF_ROWS;   // rows mixed in memory, the lane added, or the range rules 2 and 3
        const uint32_t two = st & (0u - st);   // rows of 1, 2, 6 .. bytes hold bytes or halves, all others whole words
        if (lo[i] & ((two < 4u ? two : 4u) - 1u)) return XN_FF_ALIGN;
        if ((lo[i] >> 30) - 512u >= 508u || (hi[i] > lo[i] && lo[i] >> 30 != (hi[i] - 1u) >> 30)) return XN_FF_BAND;
      }
    }
    if (f->not_as && lo[i] == lo[f->not_as - 1u]) return XN_FF_SAME;
  }
  if (r->consts)
    for (uint32_t i = 0; i < r->n; i++) if (r->f[i].flags & XN_FF_READ)
      for (uint32_t k = 0; k < r->n; k++) if ((r->f[k].flags & XN_FF_WRITE) && lo[k] < ((hi[i] + 3u) & ~3ull) && (lo[i] & ~3ull) < hi[k]) { *at = i; return XN_FF_WRITTEN; }
  if (r->apart)
    for (uint32_t i = 1; i < r->n; i++) if (r->f[i].flags & XN_FF_APART)
      for (uint32_t k = 0; k < i; k++)
        if ((r->f[k].flags & XN_FF_APART) && ((r->f[i].flags | r->f[k].flags) & XN_FF_WRITE) && hi[i] > lo[i] && hi[k] > lo[k] &&
            (lo[k] & ~3ull) < hi[i] && (lo[i] & ~3ull) < hi[k]) { *at = i; return XN_FF_OVERLAP; }
  return XN_FF_OK;
}

// The check of one dispatch: reads the descriptions as the shader will, all with one look at each page.
static inline uint32_t xnFormCheck(const XnFormRow *r, Mem *mem, const ExecNbDirtyTracker *dt, uint64_t ended, const ExecBind *b, const ExecStageData *sd, const ExecStream *s, uint32_t (*w)[8], uint32_t *at) {
  uint64_t tab[XN_FORM_FACTS], va[XN_FORM_FACTS];
  uint32_t got[XN_FORM_FACTS][8];
  uint8_t nw[XN_FORM_FACTS], who[XN_FORM_FACTS];
  uint32_t n = 0;
  *at = 0;
  if (!s->upload || sd->user_at > s->upload_bytes) return XN_FF_UNREAD;
  const uint32_t *const user = (const uint32_t *)((const uint8_t *)s->upload + sd->user_at);
  const uint32_t room = (uint32_t)((s->upload_bytes - sd->user_at) / 4u), nuser = sd->user_words && sd->user_words < room ? sd->user_words : room;
  for (uint32_t i = 0; i < r->n; i++) {
    const XnFormFact *const f = &r->f[i];
    *at = i;
    if (f->word + (f->in_table ? 1u : 4u) > nuser) return XN_FF_UNREAD;
    tab[i] = 0;
    if (!f->in_table) { memcpy(w[i], user + f->word, 16); continue; }
    tab[i] = execNbDescVa(b->view_heap, b->sampler_heap, user[f->word], 0u);
    if (f->flags & XN_FF_TABLE) continue;
    va[n] = execNbDescVa(b->view_heap, b->sampler_heap, user[f->word], f->off); nw[n] = 4u; who[n++] = (uint8_t)i;
  }
  *at = 0;
  if (n && !execNbReadDescsChecked(mem, dt, ended, n, va, nw, got)) return XN_FF_UNREAD;
  for (uint32_t k = 0; k < n; k++) memcpy(w[who[k]], got[k], 16);
  return xnFormHolds(r, w, tab, at);
}
// Which pipeline a dispatch takes. usual: the general one; copy: what the folders of copies give for it (usual itself: nothing); second: the row's second form, NULL while it isn't ready;
// mode: FORM_FACTS, 0 for a shader without a line; may: the check said yes; pack: `usual` is a shader pack's. A copy goes before the second form: somebody laid it there to try it.
static inline void *xnFormPick(void *usual, void *copy, void *second, uint32_t mode, int may, int pack) {
  if (mode && !may) return usual;
  return copy != usual ? copy : mode && second && !pack ? second : usual;
}
static inline void xnFormName(const XnFormFact *f, char out[24]) {
  if (!f->in_table) snprintf(out, 24, "u%u", f->word); else if (f->flags & XN_FF_TABLE) snprintf(out, 24, "t%u", f->word); else snprintf(out, 24, "t%u+%u", f->word, f->off);
}
#endif
