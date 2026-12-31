// Environment configuration in one struct. xn_config.c is the only file allowed to call getenv for it.
#ifndef XN_CONFIG_H
#define XN_CONFIG_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "xn_texmem_parts.h"

typedef struct XnConfig {
  uint32_t console_mode;     // 0x60 = Lockhart / Series S (default), 0x64 = Anaconda / Series X
  int console_mode_explicit; // 1 when XNATIVE_CONSOLE_MODE was set to a non-empty value
  int hud_mode;              // --hud defaults to compact.
  int debug_title;           // --debug-title adds frame statistics to the title.
  // Kid Mode (include/kid_mode.h). Off by default: no KidMode, no text thunk, the codecs' kid pointer stays NULL.
  int kid_mode;              // XNATIVE_KID_MODE = 0|1; unset or empty: 0
  int kid_audio;             // XNATIVE_KID_AUDIO = off|bleep|mute (0|1|2 = KID_AUDIO_*); unset or empty: bleep with
                             // kid_mode, else off (xn_config_kid_finish re-applies this after the CLI flags)
  int kid_audio_explicit;    // 1 when XNATIVE_KID_AUDIO (or --kid-audio) named a mode
  char kid_capture[1024];    // XNATIVE_KID_CAPTURE = <dir>: capture keyed dialogue clips (needs kid_mode); empty = off
  int kid_find_text;         // XNATIVE_KID_FIND_TEXT = 0|1: log-only text hook diagnostic ([KID-FIND]); unset or empty: 0
  double kid_capture_max_gb; // XNATIVE_KID_CAPTURE_MAX_GB = GiB of capture output (0 < v <= 1e6); unset or empty: 0 (= 20)
  int kid_audio_diag;        // XNATIVE_KID_AUDIO_DIAG = 0|1: log the voices opened near each masked subtitle ([KID-A2],
                             // codec/ch/rate/delta_ms) to tune the A2 window; unset or empty: 0
  uint32_t kid_audio_delay_ms; // XNATIVE_KID_AUDIO_DELAY_MS = <ms>: Kid Mode final-mix delay line, clamped to
                               // [0, 1500]; 0: no delay (live ducking only); unset or empty: 400
  uint32_t kid_audio_pre_ms;   // XNATIVE_KID_AUDIO_PRE_MS = <ms>: retroactive part of a mix window, clamped to
                               // [0, delay]; unset or empty: 350
  int texmem;                // XNATIVE_TEXMEM = shared-all (default): 3, the read-only textures lie in shared heaps (include/xn_tm.h);
                             // the large ones have only the levels from the first needed one on;
                             // more words switch single parts on or off (include/xn_texmem_parts.h)
  int tm_direct;             // XNATIVE_TM_DIRECT = 0|1 (default 1): conversions are written straight into the shared heaps
                             // (xn_tm_direct.h). Does nothing without shared heaps.
  int pool_on_demand;        // 1 on Series X, 0 on Series S: the unused part of the game's streaming pool
                             // takes no memory (xnative_pool.inc).
  int stay_put;              // 1 on Series X, 0 on Series S: pages of that pool keep their address when the game unmaps them (xnative_stay.inc)
  uint32_t texmem_parts;     // XN_TEXMEM_*
} XnConfig;

// Does a [MEM_BREAKDOWN <reason>] take the full texture X-ray? texMemStats -> xn_coh_mem_stats holds ra.coh across every live storage (15-23 ms at
// ~30k textures), and texSync / tex_conv waits on that mutex. So the periodic heartbeat ("hb", or NULL, which logs as "hb") never takes it; every
// other reason (the exits: stop, stop-frame, signal, window-exit, exit) always does. The crash path never calls the breakdown (its drain is bounded;
// ra.coh may be held by the crashed thread).
static inline int xn_mem_xray_full(const char *reason) {
  return reason && reason[0] && strcmp(reason, "hb") != 0;
}

// Reads the configuration. Returns 0 on success, -1 on an invalid value (err filled, up to cap bytes). Any value not listed is an error.
// XNATIVE_CONSOLE_MODE = lockhart|seriess|anaconda|seriesx|0x60|0x64 (case-insensitive). Unset or empty: console_mode 0x60, explicit 0. On an invalid
// value *out is still set to the default.
// XNATIVE_RAWPAGES = 1: build the shader variant that marks raw page uses (its own cache keys) and drain per-ticket raw page sets (RAWPAGES records
// when the recorder is on); w: the same with raw WRITES only marked (R sets unknown, R = ALL); 0, unset or empty: off.
// XNATIVE_KID_MODE = 0|1, XNATIVE_KID_AUDIO = off|bleep|mute, XNATIVE_KID_CAPTURE = <dir> (under 1024 bytes), XNATIVE_KID_FIND_TEXT = 0|1,
// XNATIVE_KID_CAPTURE_MAX_GB = <GiB>, XNATIVE_KID_AUDIO_DIAG = 0|1: Kid Mode. The --kid-mode / --kid-audio / --kid-capture / --kid-find-text flags of
// xnative_run override them.
// XNATIVE_KID_AUDIO_DELAY_MS / XNATIVE_KID_AUDIO_PRE_MS = <ms>: Kid Mode final-mix delay / retroactive window (default 400 / 350); clamped to [0,
// 1500], pre also to the delay; not an integer: an error.
int xn_config_load(XnConfig *out, char *err, size_t cap);
// After the CLI flags: the kid_audio default (bleep with kid_mode, else off) and the cross-checks (a capture directory
// needs kid_mode). Returns 0, or -1 with err filled.
int xn_config_kid_finish(XnConfig *c, char *err, size_t cap);
// The loaded XNATIVE_RAWPAGES: 0 off, 1 R+W, 2 W only (0 before xn_config_load).
int xnRawpagesFlag(void);

#endif
