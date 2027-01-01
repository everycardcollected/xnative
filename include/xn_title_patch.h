// Small edits to the title's own code, made once after loading and before any of it is translated or run.
//
// The usual hook (cpu_aot_add_thunk2) replaces a call to a function. These places are in the middle of one, or are hot
// enough that a host call per pass would cost more than the fix. The bytes come from tools/title/patches.s.
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct { uint32_t rva; uint16_t n; const char *was, *now; } XnTpEdit;
typedef struct { const char *name, *what; const XnTpEdit *edits; uint32_t nedits; } XnTitlePatch;

// The title's memory by RVA. write must reach code pages. Both return false on failure.
typedef struct {
  void *ctx;
  bool (*read)(void *ctx, uint32_t rva, void *dst, uint32_t n);
  bool (*write)(void *ctx, uint32_t rva, const void *src, uint32_t n);
  void (*log)(void *ctx, const char *line);
} XnTpIo;

// What the patched code counts, in zero bytes behind the title's .data.
enum { XN_TP_STAT_RVA = 0xabce400 };
typedef struct {
  uint32_t search_ended;   // end-search: searches for an object that was not there. The title's own search goes on until another thread puts it in, or for ever
} XnTpStat;

extern const XnTitlePatch xn_title_patches[];
extern const uint32_t xn_title_patch_count;

// Applies every named patch, each whole or not at all: all bytes a patch touches are compared first, and a write that
// fails is rolled back. Returns the number applied, or -1 when a name is unknown, a byte differs or a write failed: the
// title's code is whole then, without that patch. XN_TP_BROKEN: a write failed and so did putting the old bytes back. The
// title's code is half written and must not be started.
enum { XN_TP_BROKEN = -2 };
int xnTitlePatchApply(const XnTpIo *io, const char *list);

// The game's timers: {ms now, , ms before, step in s, ...}.
enum { XN_TP_CLOCK_WORLD = 0xabbef40, XN_TP_CLOCK_CAMERA = 0xa958358, XN_TP_CLOCK_ALWAYS = 0xab5d010 };
