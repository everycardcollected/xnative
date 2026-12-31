// A place of the game answers "Series S" in Series X mode. NOT the exact Series X picture. A start switch, off by default and not under
// XNATIVE_FASTER_LOOKS:
// XNATIVE_LOOK_S_GRAPHICS=1   the game's own Series S graphics preset; render size, memory, pools, display, upscaler, frame clock and the console's
// name stay Series X. ONE place carries it (xn_look_s_graphics.inc): the call of the platform number at +0x5b56bcc, after which the game writes its
// preset mark, 0xdeadbeef for Series S.
// The game asks "is this a Series S" in ONE function, +0x75140 (98 bytes; a byte made from the registry's ConsoleMode on the first call), from 70
// places; 20 more ask the platform number +0x501ad20 (1 = S, 2 = X), which asks +0x75140 for them. The table of xn_look_xbs_sites.inc has every one
// of them.
// How a place is made to answer Series S: its call (5 bytes, e8 and a distance) is rewritten to "mov eax, 1" (5 bytes, b8 01 00 00 00) before any of
// the game's code is translated. That is the answer of the question for a Series S, and of the platform number too (1). Every other place keeps
// calling the game's own function.
// Before anything is rewritten the 98 bytes of +0x75140, the 30 of +0x501ad20, the 35 of +0x501acf0, the two ending strings and the call or jump at
// every place of the table are compared with the bytes expected here; if one differs nothing is armed and the log says which. A value that cannot be
// understood ends the start.
#ifndef XN_LOOK_XBS_H
#define XN_LOOK_XBS_H
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
  XN_XBS_ASK = 0x75140, XN_XBS_ASK_BYTES = 98,        // "is this a Series S"
  XN_XBS_PLAT = 0x501ad20, XN_XBS_PLAT_BYTES = 30,    // the platform number
  XN_XBS_PLAT_SITE = 0x501ad24                        // its own call of the question
};
// sub rsp, 0x28; the guard of a value made once; mov al, [+0x71b63b0]; ret; first call: +0x55deb88 reads ConsoleMode, sete [+0x71b63b0] for 6 (Series S)
#define XN_XBS_ASK_CODE \
  "\x48\x83\xec\x28\x8b\x0d\xe2\x39\xd9\x06\x65\x48\x8b\x14\x25\x58\x00\x00\x00\x8b\x05\x5b\x12\x14\x07\x48\x8b\x0c\xca\x3b\x81\x04\x00\x00\x00\x7f\x0b" \
  "\x8a\x05\x45\x12\x14\x07\x48\x83\xc4\x28\xc3\x48\x8d\x0d\x3d\x12\x14\x07\xe8\x50\x67\x56\x05\x83\x3d\x31\x12\x14\x07\xff\x75\xe0\xe8\xfe\x99\x56\x05" \
  "\x83\xf8\x06\x48\x8d\x0d\x20\x12\x14\x07\x0f\x94\x05\x15\x12\x14\x07\xe8\x94\x67\x56\x05\xeb\xc3"
// sub rsp, 0x28; call +0x75140; test al, al; jne; mov eax, 2; add rsp, 0x28; ret; mov eax, 1; jmp
#define XN_XBS_PLAT_CODE "\x48\x83\xec\x28\xe8\x17\xa4\x05\xfb\x84\xc0\x75\x0a\xb8\x02\x00\x00\x00\x48\x83\xc4\x28\xc3\xb8\x01\x00\x00\x00\xeb\xf4"
// What a place's call becomes: mov eax, 1. As long as the call, so nothing after it moves. "Series S" for the question, and 1 = Series S for the platform number.
#define XN_XBS_SAYS_S "\xb8\x01\x00\x00\x00"

// The groups of the table's places. The graphics preset is XNATIVE_LOOK_S_GRAPHICS; the others stay Series X.
enum {
  XN_XBS_ENDING, XN_XBS_TUNABLES, XN_XBS_PLATFORM, XN_XBS_COUNTS,
  XN_XBS_PRESET,                                                    // the place of the built-in list
  XN_XBS_LIMITS, XN_XBS_UNKNOWN,
  XN_XBS_MEMORY, XN_XBS_DISPLAY, XN_XBS_NAMES,
  XN_XBS_GROUPS
};
__attribute__((unused)) static const char *xnXbsGroupName(uint32_t g) {
  static const char *const n[XN_XBS_GROUPS] = {"settings' ending", "tunables", "platform number", "counts and sizes", "graphics preset", "limits other code may rely on",
                                               "unknown", "memory and pools", "display and upscaler", "console's name"};
  return g < XN_XBS_GROUPS ? n[g] : "?";
}

// A place that asks. CALL: a call at `site` to `target` (the question, a jump to it, or the platform number). JUMP: a jump at `site` to `target`, an alias of
// the question; whoever calls it has a row of its own. INNER: the platform number's own call of the question, answered through that function's callers.
enum { XN_XBS_CALL, XN_XBS_JUMP, XN_XBS_INNER };
typedef struct { uint32_t site; uint8_t group, how; uint32_t target; const char *what; } XnXbsSite;
#include "xn_look_xbs_sites.inc"   // kXnXbsSites[], sorted by site

#include "xn_look_s_graphics.inc"   // kXnXbsGraphics[]: the places of XNATIVE_LOOK_S_GRAPHICS=1
enum { XN_XBS_SITES = sizeof kXnXbsSites / sizeof *kXnXbsSites, XN_XBS_GRAPHICS = sizeof kXnXbsGraphics / sizeof *kXnXbsGraphics };
enum { XN_XBS_G_MOST = 1 };   // XNATIVE_LOOK_S_GRAPHICS is 0 or 1: the list is one place and cannot be split
// What XNATIVE_LOOK_S_GRAPHICS=1 is, in plain words, for the start and exit lines.
#define XN_XBS_G_WORDS \
  "the game's own Series S graphics preset inside Series X mode; render size, memory, pools, display and upscaler stay Series X; NOT the exact Series X picture"

typedef struct {
  uint32_t graphics;                               // XNATIVE_LOOK_S_GRAPHICS
  uint8_t answer[XN_XBS_SITES];                    // 1: this place is told "Series S"
  uint8_t graphic[XN_XBS_SITES];                   // 1: the place answers because the built-in list has it
  uint32_t nanswer;
} XnXbs;

static inline int xnXbsRow(uint32_t site) {   // by the place's own address, or -1
  int lo = 0, hi = (int)XN_XBS_SITES - 1;
  while (lo <= hi) {
    const int mid = (lo + hi) / 2;
    if (kXnXbsSites[mid].site == site) return mid;
    if (kXnXbsSites[mid].site < site) lo = mid + 1; else hi = mid - 1;
  }
  return -1;
}
// The five bytes that stand at a place in the game file: a call or a jump to its target.
static inline void xnXbsSiteCode(const XnXbsSite *s, uint8_t out[5]) {
  const uint32_t rel = s->target - (s->site + 5u);
  out[0] = s->how == XN_XBS_JUMP ? 0xe9u : 0xe8u;
  memcpy(out + 1, &rel, 4);
}
// A whole number from 0 to most out of a variable's text. 0, or -1: not a number, below 0 or above most. NULL or empty is 0.
static inline int xnXbsNumber(const char *text, uint32_t most, uint32_t *out) {
  *out = 0;
  if (!text || !*text) return 0;
  if (*text < '0' || *text > '9') return -1;
  char *end;
  const unsigned long v = strtoul(text, &end, 10);
  if (*end || v > most) return -1;
  *out = (uint32_t)v;
  return 0;
}

// May a place answer Series S at all: NULL, or why not (the caller puts the address in front).
__attribute__((unused)) static const char *xnXbsRefused(const XnXbsSite *s) {
  if (s->how == XN_XBS_JUMP) return "is a jump to the question; name the place that calls it";
  if (s->how == XN_XBS_INNER) return "is the platform number's own call; name the places that call the platform number";
  if (s->group == XN_XBS_MEMORY) return "belongs to memory and pools, which stay Series X";
  if (s->group == XN_XBS_DISPLAY) return "belongs to display and upscaler, which stay Series X";
  if (s->group == XN_XBS_NAMES) return "belongs to the console's name, which stays Series X";
  return NULL;
}
// Which places answer Series S: the built-in list for `graphics` (XNATIVE_LOOK_S_GRAPHICS: 0 or 1). 0, or -1 and why not.
__attribute__((unused)) static int xnXbsPlan(XnXbs *x, uint32_t graphics, char *why, size_t cap) {
  memset(x, 0, sizeof *x);
  if (why && cap) why[0] = 0;
  if (graphics > XN_XBS_G_MOST) { if (why) snprintf(why, cap, "XNATIVE_LOOK_S_GRAPHICS=%u is above %d", graphics, XN_XBS_G_MOST); return -1; }
  x->graphics = graphics;
  for (uint32_t k = 0; k < XN_XBS_GRAPHICS && graphics; k++) {
    const int i = xnXbsRow(kXnXbsGraphics[k]);
    const char *no = i < 0 ? "is not a place of the table" : xnXbsRefused(&kXnXbsSites[i]);
    if (no) { if (why) snprintf(why, cap, "+0x%x of the built-in list %s", kXnXbsGraphics[k], no); return -1; }
    x->answer[i] = 1;
    x->graphic[i] = 1;
  }
  for (uint32_t i = 0; i < XN_XBS_SITES; i++) x->nanswer += x->answer[i];
  return 0;
}

// The title's memory by RVA, as xn_title_patch.h has it: write must reach code pages. Both return false on failure.
typedef struct {
  void *ctx;
  bool (*read)(void *ctx, uint32_t rva, void *dst, uint32_t n);
  bool (*write)(void *ctx, uint32_t rva, const void *src, uint32_t n);
} XnXbsIo;
// The two functions and the call or jump at every row of the table. 0: all as expected; else the address of the first that differs.
__attribute__((unused)) static uint32_t xnXbsCheck(const XnXbsIo *io) {
  static const char ask[] = XN_XBS_ASK_CODE, plat[] = XN_XBS_PLAT_CODE;
  uint8_t have[XN_XBS_ASK_BYTES], want[5];
  _Static_assert(sizeof ask - 1 == XN_XBS_ASK_BYTES && sizeof plat - 1 == XN_XBS_PLAT_BYTES, "the whole functions");
  if (!io->read(io->ctx, XN_XBS_ASK, have, XN_XBS_ASK_BYTES) || memcmp(have, ask, XN_XBS_ASK_BYTES)) return XN_XBS_ASK;
  if (!io->read(io->ctx, XN_XBS_PLAT, have, XN_XBS_PLAT_BYTES) || memcmp(have, plat, XN_XBS_PLAT_BYTES)) return XN_XBS_PLAT;
  for (uint32_t i = 0; i < XN_XBS_SITES; i++) {
    xnXbsSiteCode(&kXnXbsSites[i], want);
    if (!io->read(io->ctx, kXnXbsSites[i].site, have, 5) || memcmp(have, want, 5)) return kXnXbsSites[i].site;
  }
  return 0;
}
// The call at every armed place becomes "mov eax, 1". Returns how many were rewritten. -1: the place *bad could not be written or did not read back; every
// place written before it has its call again, so the game's code is whole, and the caller must not start the game: the run would not be what was asked for.
__attribute__((unused)) static int xnXbsRewrite(const XnXbs *x, const XnXbsIo *io, uint32_t *bad) {
  static const char says[] = XN_XBS_SAYS_S;
  uint8_t have[5];
  uint32_t i;
  int done = 0;
  _Static_assert(sizeof says - 1 == 5, "as long as the call");
  for (i = 0; i < XN_XBS_SITES; i++) {
    if (!x->answer[i]) continue;
    if (!io->write(io->ctx, kXnXbsSites[i].site, says, 5) || !io->read(io->ctx, kXnXbsSites[i].site, have, 5) || memcmp(have, says, 5)) break;
    done++;
  }
  if (i == XN_XBS_SITES) return done;
  *bad = kXnXbsSites[i].site;
  for (uint32_t k = 0; k <= i; k++) {
    if (!x->answer[k]) continue;
    xnXbsSiteCode(&kXnXbsSites[k], have);
    (void)io->write(io->ctx, kXnXbsSites[k].site, have, 5);
  }
  return -1;
}

// Lines for the log. Each returns the length written (the line without its end).
#define XN_XBS_PUT(...) do { const int n_ = snprintf(out + at, cap - at, __VA_ARGS__); if (n_ > 0) at = at + (size_t)n_ < cap ? at + (size_t)n_ : cap - 1; } while (0)
// What is armed: every place that answers Series S, by group, and how many of each group stay Series X.
__attribute__((unused)) static size_t xnXbsStartLine(const XnXbs *x, char *out, size_t cap) {
  size_t at = 0;
  uint32_t stay[XN_XBS_GROUPS] = {0};
  if (!cap) return 0;
  out[0] = 0;
  XN_XBS_PUT("XNATIVE_LOOK_S_GRAPHICS %u, %u places answer Series S", x->graphics, x->nanswer);
  for (uint32_t g = 0; g < XN_XBS_GROUPS; g++) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < XN_XBS_SITES; i++) {
      if (kXnXbsSites[i].group != g || kXnXbsSites[i].how != XN_XBS_CALL) continue;
      if (!x->answer[i]) { stay[g]++; continue; }
      if (!n++) XN_XBS_PUT(" | %s:", xnXbsGroupName(g));
      XN_XBS_PUT(" +0x%x", kXnXbsSites[i].site);
    }
  }
  XN_XBS_PUT(" | stay Series X:");
  for (uint32_t g = 0; g < XN_XBS_GROUPS; g++)
    if (stay[g]) XN_XBS_PUT(" %u of %s,", stay[g], xnXbsGroupName(g));
  if (at && out[at - 1] == ',') out[--at] = 0;
  return at;
}
// XNATIVE_LOOK_S_GRAPHICS as it is armed: what it is in plain words, then every place that answers because of the built-in list, with what the table says of it.
__attribute__((unused)) static size_t xnXbsGraphicsLine(const XnXbs *x, char *out, size_t cap) {
  size_t at = 0;
  uint32_t all = 0;
  if (!cap) return 0;
  out[0] = 0;
  for (uint32_t i = 0; i < XN_XBS_SITES; i++) all += x->graphic[i] != 0;
  XN_XBS_PUT("%s | %u place%s of the game answer%s Series S for it:", XN_XBS_G_WORDS, all, all == 1 ? "" : "s", all == 1 ? "s" : "");
  for (uint32_t i = 0, n = 0; i < XN_XBS_SITES; i++)
    if (x->graphic[i]) XN_XBS_PUT("%s +0x%x (%s)", n++ ? "," : "", kXnXbsSites[i].site, kXnXbsSites[i].what);
  return at;
}
#undef XN_XBS_PUT
#endif
