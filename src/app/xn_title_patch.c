#include "xn_title_patch.h"

#include <stdio.h>
#include <string.h>

#include "xn_title_patch_code.inc"

#define P(id, name, what) {name, what, kEdit_##id, (uint32_t)(sizeof kEdit_##id / sizeof *kEdit_##id)}
const XnTitlePatch xn_title_patches[] = {
    P(real_step, "real-step", "the game's clock follows frames shorter than 1/30 s"),
    P(end_search, "end-search", "the search for a drawn object ends when the object is not there"),
};
#undef P
const uint32_t xn_title_patch_count = sizeof xn_title_patches / sizeof *xn_title_patches;

enum { EDIT_MAX = 128 };

static bool edit_matches(const XnTpIo *io, const XnTitlePatch *p, const XnTpEdit *e) {
  uint8_t have[EDIT_MAX];
  char line[160];
  if (e->n > EDIT_MAX || !io->read(io->ctx, e->rva, have, e->n)) {
    snprintf(line, sizeof line, "%s: cannot read %u bytes at +0x%x", p->name, e->n, e->rva);
  } else if (memcmp(have, e->was, e->n)) {
    uint32_t i = 0;
    while (have[i] == (uint8_t)e->was[i]) i++;
    snprintf(line, sizeof line, "%s: +0x%x holds %02x, not %02x: another build of the game, or patched already", p->name,
             e->rva + i, have[i], (uint8_t)e->was[i]);
  } else {
    return true;
  }
  io->log(io->ctx, line);
  return false;
}

static int apply_one(const XnTpIo *io, const XnTitlePatch *p) {
  for (uint32_t i = 0; i < p->nedits; i++)
    if (!edit_matches(io, p, &p->edits[i])) return -1;
  // Last edit first: new code is in place before the jump to it, which only matters if someone adds a late apply.
  for (uint32_t i = p->nedits; i--;) {
    const XnTpEdit *e = &p->edits[i];
    if (io->write(io->ctx, e->rva, e->now, e->n)) continue;
    char line[160];
    bool undone = true;
    for (uint32_t k = i; k < p->nedits; k++) undone &= io->write(io->ctx, p->edits[k].rva, p->edits[k].was, p->edits[k].n);
    snprintf(line, sizeof line, "%s: write failed at +0x%x, %s", p->name, e->rva, undone ? "undone" : "NOT undone");
    io->log(io->ctx, line);
    return undone ? -1 : XN_TP_BROKEN;
  }
  char line[160];
  snprintf(line, sizeof line, "%s: on (%s)", p->name, p->what);
  io->log(io->ctx, line);
  return 1;
}

int xnTitlePatchApply(const XnTpIo *io, const char *list) {
  if (!list || !*list) return 0;
  uint32_t want = 0;
  for (const char *s = list; *s;) {
    const size_t n = strcspn(s, ",");
    uint32_t hit = 0;
    for (uint32_t i = 0; i < xn_title_patch_count; i++)
      if (strlen(xn_title_patches[i].name) == n && !memcmp(s, xn_title_patches[i].name, n)) hit = 1u << i;
    if (!hit) {
      char line[160];
      snprintf(line, sizeof line, "no patch is called \"%.*s\"", (int)(n > 60 ? 60 : n), s);
      io->log(io->ctx, line);
      return -1;
    }
    want |= hit;
    s += n;
    if (*s) s++;
  }
  int done = 0;
  for (uint32_t i = 0; i < xn_title_patch_count; i++) {
    if (!(want >> i & 1)) continue;
    const int r = apply_one(io, &xn_title_patches[i]);
    if (r < 0) return r;
    done++;
  }
  return done;
}
