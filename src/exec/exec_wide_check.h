// Shared by the encoder and the processor tests. The barrier collector
// supplies byte ranges in physical page order, including the first byte
// and excluding the end.
#ifndef EXEC_WIDE_CHECK_H
#define EXEC_WIDE_CHECK_H
#include "exec_bar_defer.h"
#include "mem.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

enum {
  WC_LIMIT = 256u << 20,   // people are written into large shared buffers: wide87-check found every one over 16 MiB
  WC_PER_PICTURE = 8,
  // Each range can have two partial pages in addition to its full pages.
  WC_PIECES = WC_LIMIT / MEM_PAGE + 2 * XN_BD_NRANGE
};
typedef enum {
  WC_OK, WC_BLIND, WC_UNBOUNDED, WC_ALIAS, WC_INEXACT, WC_TEXTURE, WC_EMPTY,
  WC_BAD_RANGE, WC_TOO_BIG, WC_UNMAPPED, WC_BUILDING, WC_UNAVAILABLE,
  WC_NO_PROOF, WC_PROOF_INPUT, WC_PROOF_ALIAS, WC_PROOF_BIND, WC_PROOF_RECORDS, WC_PROOF_MODE, WC_SKIP_COUNT
} XnWcSkip;

typedef struct {
  void *buffer;
  uint64_t offset;
  uint32_t packed, bytes;
} XnWcPiece;
typedef struct {
  uint32_t bytes, count;
  XnWcPiece pieces[WC_PIECES];
} XnWcPlan;
typedef XnWcSkip (*XnWcPage)(void *ctx, uint32_t page, void **buffer, uint64_t *offset);

static inline XnWcSkip xnWcRanges(const XnBdAcc *a, int image, uint32_t *bytes) {
  *bytes = 0;
  if (!a) return WC_BLIND;
  if (a->alias) return WC_ALIAS;
  if (a->inexact) return WC_INEXACT;   // merged ranges hold more than is written: saved, put back and compared all the same
  if (image || a->tex_w_all || a->ntw) return WC_TEXTURE;
  if (a->buf_w_all) return WC_UNBOUNDED;
  if (!a->nbw) return WC_EMPTY;
  if (a->nbw > XN_BD_NRANGE) return WC_BAD_RANGE;
  uint32_t n = 0;
  for (unsigned i = 0; i < a->nbw; i++) {
    const XnBdRange r = a->bw[i];
    if (r.lo >= r.hi || r.hi > MEM_PHYS_PAGES * MEM_PAGE || ((r.lo | r.hi) & 3) ||
        (i && a->bw[i-1].hi > r.lo)) return WC_BAD_RANGE;
    const uint64_t more = r.hi - r.lo;
    n = more > UINT32_MAX - n ? UINT32_MAX : n + (uint32_t)more;
  }
  if (n > WC_LIMIT) { *bytes = n; return WC_TOO_BIG; }
  *bytes = n;
  return WC_OK;
}

// A physical run can cross heaps. Consecutive pages can also be in
// different slots of a slab. Join only consecutive bytes of one buffer.
static inline XnWcSkip xnWcPlan(const XnBdAcc *a, int image, XnWcPage page, void *ctx, XnWcPlan *p) {
  p->count = 0;
  XnWcSkip why = xnWcRanges(a, image, &p->bytes);
  if (why) return why;
  uint32_t packed = 0;
  for (unsigned i = 0; i < a->nbw; i++) {
    for (uint64_t at = a->bw[i].lo; at < a->bw[i].hi;) {
      uint64_t base = 0;
      void *buffer = NULL;
      why = page(ctx, (uint32_t)(at / MEM_PAGE), &buffer, &base);
      if (why == WC_UNMAPPED) {   // no memory behind this page: what a job writes there is lost in both forms
        at = (at / MEM_PAGE + 1) * MEM_PAGE;
        continue;
      }
      if (why) return why;
      if (!buffer || base % MEM_PAGE || base > UINT64_MAX - MEM_PAGE) return WC_UNMAPPED;
      const uint64_t off = at % MEM_PAGE, left = a->bw[i].hi - at;
      const uint32_t n = (uint32_t)(left < MEM_PAGE - off ? left : MEM_PAGE - off);
      XnWcPiece *prev = p->count ? &p->pieces[p->count-1] : NULL;
      if (prev && prev->buffer == buffer && prev->offset + prev->bytes == base + off) {
        prev->bytes += n;
      } else {
        if (p->count >= WC_PIECES) return WC_BAD_RANGE;
        p->pieces[p->count++] = (XnWcPiece){buffer, base + off, packed, n};
      }
      at += n;
      packed += n;
    }
  }
  if (!packed) return WC_UNMAPPED;
  p->bytes = packed;
  return WC_OK;
}

enum { WC_WIDE, WC_REPEAT, WC_PLANT, WC_MODES };
typedef struct {
  uint32_t words, changed, different, first, normal, actual, done;
} XnWcResult;
typedef struct {
  uint64_t checks, changed, different, repeats, repeat_diff, planted, seen, errors;
  uint64_t unproved, first_ticket;
  uint32_t first_byte, normal, actual, mode;
} XnWcTotals;

typedef struct XnWcRow {
  uint64_t shader, selected, last_seen, last_pick, refused[WC_SKIP_COUNT];
  uint32_t largest;   // bytes of the largest range set seen, also when it was refused
  uint32_t needs_proof;
  XnWcTotals completed;
  struct XnWcRow *next;
} XnWcRow;
typedef struct {
  XnWcRow *rows;
  uint64_t selected, picture, skipped[WC_SKIP_COUNT];
  unsigned used;
} XnWcBook;

static inline XnWcRow *xnWcRow(XnWcBook *b, uint64_t shader) {
  for (XnWcRow *r = b->rows; r; r = r->next) if (r->shader == shader) return r;
  XnWcRow *r = calloc(1, sizeof *r);
  if (r) {
    r->shader = shader;
    r->next = b->rows;
    b->rows = r;
  }
  return r;
}
static inline void xnWcFree(XnWcBook *b) {
  while (b->rows) {
    XnWcRow *r = b->rows;
    b->rows = r->next;
    free(r);
  }
}

// The next job cannot be inspected before it has bound its resources.
// Remember eligible shaders from this picture and the previous one,
// including those that arrived after the eighth check. A shader that
// leaves the scene stops holding up the others after one picture.
static inline int xnWcChoose(XnWcBook *b, XnWcRow *r, uint64_t picture) {
  if (picture != b->picture) {
    b->picture = picture;
    b->used = 0;
  }
  r->last_seen = picture;
  if (b->used >= WC_PER_PICTURE || (r->selected && r->last_pick == picture)) return 0;
  for (XnWcRow *s = b->rows; s; s = s->next)
    if (picture - s->last_seen <= 1 && s->selected < r->selected) return 0;
  return 1;
}
static inline uint64_t xnWcPick(XnWcBook *b, XnWcRow *r, uint32_t bytes) {
  r->last_pick = b->picture;
  r->selected++;
  b->used += 1u + bytes / (32u << 20);   // large copies count for more: about 256 MiB a picture
  return ++b->selected;
}

// Use the same atomic access as the control thread. Do not subtract
// from a replacement count if a new command arrived during selection.
static inline int xnWcClaim(uint32_t *remaining, uint32_t expected) {
  return expected && __atomic_compare_exchange_n(remaining, &expected, expected - 1, 0,
                                                  __ATOMIC_RELAXED, __ATOMIC_RELAXED);
}

// Each extra run and the final full run start with the same saved bytes.
// At multiples of 72 both controls are due.
typedef struct { uint32_t mode, threads; } XnWcRun;
static inline unsigned xnWcRuns(uint64_t index, uint32_t threads, XnWcRun runs[WC_MODES]) {
  unsigned n = 0;
  if (!(index % 8)) runs[n++] = (XnWcRun){WC_REPEAT, 0};
  if (!(index % 9)) runs[n++] = (XnWcRun){WC_PLANT, threads - 32};
  runs[n++] = (XnWcRun){WC_WIDE, threads};
  return n;
}

static inline void xnWcRecord(XnWcTotals *t, uint64_t ticket, unsigned mode, uint32_t words, const XnWcResult *r) {
  if (r->done != 1 || r->words != words || !words || r->changed > words || r->different > words ||
      (r->different ? (r->first >= words || r->normal == r->actual) : r->first != UINT32_MAX)) {
    t->errors++;
    return;
  }
  if (mode == WC_REPEAT) {
    t->repeats++;
    t->repeat_diff += r->different;
  } else if (mode == WC_PLANT) {
    t->planted++;
    t->seen += r->different != 0;
  } else {
    t->checks++;
    t->changed += r->changed;
    t->different += r->different;
  }
  // Leave room for the first real mismatch even if a control ran first.
  if (r->different && (!t->first_ticket || mode < t->mode)) {
    t->first_ticket = ticket;
    t->first_byte = r->first * 4;
    t->normal = r->normal;
    t->actual = r->actual;
    t->mode = mode;
  }
}

static inline int xnWcPassed(const XnWcTotals *t, uint64_t selected) {
  return t->checks && t->checks == selected && t->changed && !t->errors && !t->unproved && !t->different &&
         !t->repeat_diff && t->seen == t->planted;
}
static inline void xnWcAdd(XnWcTotals *a, const XnWcTotals *b) {
  a->checks += b->checks;
  a->changed += b->changed;
  a->different += b->different;
  a->repeats += b->repeats;
  a->repeat_diff += b->repeat_diff;
  a->planted += b->planted;
  a->seen += b->seen;
  a->errors += b->errors;
  a->unproved += b->unproved;
}

static inline void xnWcLine(char *line, size_t cap, const char *label, const XnWcTotals *t, const char *verdict) {
  snprintf(line, cap, "[WIDE_CHECK] %s checks %" PRIu64 " changed %" PRIu64 " different %" PRIu64
           " repeats %" PRIu64 "/%" PRIu64 " planted %" PRIu64 "/%" PRIu64 " errors %" PRIu64 " %s",
           label, t->checks, t->changed, t->different, t->repeats, t->repeat_diff,
           t->planted, t->seen, t->errors, verdict);
}
static inline int xnWcReport(const XnWcBook *b, FILE *out) {
  static const char *const skips[] = {"ok", "blind", "unbounded", "alias", "inexact", "texture",
    "no writes", "bad range", "over 256 MiB", "unmapped", "building", "unavailable",
    "no write proof", "proof input unavailable", "output overlaps proof input",
    "unexpected binding", "record bounds", "unsupported descriptor mode"};
  _Static_assert(sizeof skips / sizeof *skips == WC_SKIP_COUNT, "one label for each reason");
  XnWcTotals total = {0};
  int pass = 1;
  char line[1024];
  for (const XnWcRow *r = b->rows; r; r = r->next) {
    if (!r->selected || r->completed.unproved == r->selected) {
      if (r->needs_proof) pass = 0;
      if (r->selected) { pass = 0; xnWcAdd(&total, &r->completed); }
      fprintf(out, "[WIDE_CHECK] %016" PRIx64 " NOT CHECKED, largest %u KiB |", r->shader, r->largest >> 10);
      for (unsigned i = 1; i < WC_SKIP_COUNT; i++) if (r->refused[i]) fprintf(out, " %s %" PRIu64, skips[i], r->refused[i]);
      if (r->completed.unproved) fprintf(out, " live proof failed %" PRIu64, r->completed.unproved);
      fputc('\n', out);
      continue;
    }
    const XnWcTotals *t = &r->completed;
    const int ok = xnWcPassed(t, r->selected);
    pass &= ok;
    xnWcAdd(&total, t);
    char label[32];
    snprintf(label, sizeof label, "%016" PRIx64, r->shader);
    xnWcLine(line, sizeof line, label, t, ok ? "PASS" : "FAIL");
    if (t->first_ticket) {
      const size_t used = strlen(line);
      snprintf(line + used, sizeof line - used, " first %s ticket %" PRIu64 " byte %u N %08x got %08x",
               t->mode == WC_PLANT ? "planted" : t->mode == WC_REPEAT ? "repeat" : "wide",
               t->first_ticket, t->first_byte, t->normal, t->actual);
    }
    fprintf(out, "%s", line);
    if (r->needs_proof) for (unsigned i = 1; i < WC_SKIP_COUNT; i++)
      if (r->refused[i]) fprintf(out, " | %s %" PRIu64, skips[i], r->refused[i]);
    if (t->unproved) fprintf(out, " live proof failed %" PRIu64, t->unproved);
    fputc('\n', out);
  }
  pass &= xnWcPassed(&total, b->selected) && total.repeats && total.planted &&
          total.repeats == b->selected / 8 && total.planted == b->selected / 9;
  xnWcLine(line, sizeof line, "total", &total, pass ? "PASS" : "FAIL");
  size_t used = strlen(line);
  used += snprintf(line + used, sizeof line - used, " selected %" PRIu64 " live proof failed %" PRIu64 " | skipped", b->selected, total.unproved);
  for (unsigned i = 1; i < WC_SKIP_COUNT && used < sizeof line; i++)
    used += snprintf(line + used, sizeof line - used, " %s %" PRIu64, skips[i], b->skipped[i]);
  fprintf(out, "%s\n", line);
  return pass;
}
#endif
