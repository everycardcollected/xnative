// Kid Mode: word lists, UTF-8 text sanitiser, A1 table loader, A2 subtitle events, audio envelope (mute / bleep) and the opt-in capture writer. See
// include/kid_mode.h.
#if !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include "kid_mode.h"

#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define KID_WMAX 48                 // words longer than this many source bytes are never masked
#define KID_LINE_MAX 512            // user word file line limit
#define KID_BAD_LOG_MAX 10          // bad user-file lines logged at most
#define KID_BIN_MAX (64u << 20)     // audio_bleeps.bin size limit
#define KID_CAP_SLOTS 32
#define KID_CAP_SECONDS 120
#define KID_PI 3.14159265358979323846f
#define KID_FLAG_AMBIG 1u
#define KID_MS 1000000ull

// An A2 candidate voice must be active around the event and speech-like.
#define KID_A2_ACTIVE_NS (150ull * KID_MS)  // polled within this of the event (or opened / polling this close to it)
#define KID_A2_SPEECH 0.45f                 // speech_rms / rms (300-3400 Hz share of the voice's energy)
// Mono needs KID_A2_SPEECH as well: with 0.25, broadband sound effects claimed events at 0.26-0.37 (32 kHz mono engines / impacts; the band-pass
// passes ~0.23 of white and ~0.29 of pink noise). Dialogue clips have 0.45-0.97.
#define KID_A2_SPEECH_MONO_OLD 0.25f        // --neg OLD_SPEECH only
#define KID_A2_SILENT 1e-7f                 // mean square below this: undecided, poll again on the next call
// Which voices may claim an event. First come, first served among ~550 candidate voices lets the dialogue voice rarely win. A voice opened at most
// FRESH before the event (the line's own clip) claims first; a stale voice (opened earlier: multi-part line, or one of the hundreds of long-running
// ambience / music / loop voices) stays undecided for GRACE after the event and can then take at most a2_max_voices - 1 claims, so one is always left
// for a fresh one.
#define KID_A2_FRESH_NS (1000ull * KID_MS)
#define KID_A2_GRACE_NS (200ull * KID_MS)
#define KID_A2_CLAIM_LOG_MAX 256u           // "[KID-A2] claim" lines per run (always on)

// Subtitle line duration estimate (A2 per-voice and final-mix window length). Spoken dialogue is ~14 chars/s = 70 ms/char before pauses; a faster
// estimate closes the window before the end of the line, and a swear near the end is heard.
#define KID_LINE_BASE_MS 500u
#define KID_LINE_MS_PER_BYTE 85u
#define KID_LINE_MIN_MS 2000u
#define KID_LINE_MAX_MS 12000u

// Localized windows (kid_word_window_ns), so that one word does not duck its whole line. A word's window follows its position in the line with
// rate-uncertainty slack. Earliest onset: s0 units at FAST_MS each, minus PRE_MS (speech can lead the subtitle). Latest end: s1 units at LATE_PCT of
// the line estimate's per-unit time (kid_line_dur_ns(spoken) / spoken, >= 85 ms), plus POST_MS. A word spoken at 55..100 ms per character (18..10
// chars/s) and up to 450 ms ahead of the subtitle is inside its window (the unit test checks the whole grid).
#define KID_LOC_FAST_MS 55u
#define KID_LOC_PRE_MS 450u
#define KID_LOC_LATE_PCT 115u
#define KID_LOC_POST_MS 750u
#define KID_EV_WIN KID_VOICE_WIN // windows per subtitle event (closest merged first)

// Bleep tone: full level for the first TONE_HOLD of a continuous duck, then a raised-cosine ease over TONE_EASE down to TONE_FLOOR of it, so a long
// (merged) window does not drone at -30 dBFS for seconds.
#define KID_MIX_TONE_HOLD_MS 1200u
#define KID_MIX_TONE_EASE_MS 400u
#define KID_MIX_TONE_FLOOR 0.35f

// Final-mix filter.
#define KID_MIX_EV 32       // subtitle events queued for the mix
#define KID_MIX_WIN 16      // live mix windows (merged when full)
#define KID_MIX_CH 8
#define KID_MIX_SECT 3      // 6th-order Butterworth low-pass + high-pass: 3 biquads each
// The duck keeps < LO (engine, bass) and > HI (air); speech is in between. A narrower band (250 Hz / 3.8 kHz) leaves voice harmonics (200-250 Hz) and
// every fricative / plosive burst (f, sh, s, k, t: 4-8 kHz), and a swear stays recognisable under the bleep. 150 Hz / 8 kHz: 200 Hz -15 dB, 5 kHz -24
// dB, 6 kHz -15 dB; 80 Hz and 12 kHz kept.
#define KID_MIX_LO_HZ 150.0
#define KID_MIX_HI_HZ 8000.0
#define KID_MIX_MUTE_G 0.001f  // mute mode: -60 dB

// Negative controls for tests/unit/test_kid_mode.c --neg (it includes this file with KID_TEST_NEG bound to a global).
// Production: constant 0, every branch below folds away.
#ifndef KID_TEST_NEG
#define KID_TEST_NEG 0u
#endif
enum {
  KID_NEG_NO_PRE = 1u,     // final-mix windows start at the event (no retroactive part)
  KID_NEG_NO_BAND = 2u,    // final-mix bleep mode leaves the audio alone (no speech-band duck, no tone)
  KID_NEG_NO_RAMP = 4u,    // final-mix windows switch hard (1-frame ramp)
  KID_NEG_NO_CAP = 8u,     // no per-event voice cap
  KID_NEG_NO_SPEECH = 16u, // every active voice counts as speech-like
  KID_NEG_NO_ACTIVE = 32u, // idle voices count as active
  KID_NEG_NO_FRESH = 64u,  // no fresh-voice priority (first come, first served claims)
  KID_NEG_OLD_BAND = 128u, // a 250 Hz / 3.8 kHz duck band
  KID_NEG_OLD_LINE = 256u, // a line estimate of 60 ms/byte, 1.5 s .. 8 s
  KID_NEG_NO_LOCAL = 512u, // whole-line windows even with word positions
  KID_NEG_OLD_SPEECH = 1024u, // a mono speech bar of 0.25
  KID_NEG_MILD_AUDIO = 2048u, // mild-tier-only lines raise audio events
  KID_NEG_TONE_FLAT = 4096u,  // the bleep tone stays at full level for the whole window
};
#define KID_NEG(bit) ((KID_TEST_NEG) & (bit))

// Types

typedef struct { char w[KID_WMAX]; } KidWord;  // NUL-terminated, normalised, at most KID_WMAX-1 bytes
typedef struct { KidWord *v; uint32_t n, cap; } KidList;

struct KidWin { uint32_t start_ms, end_ms; };
typedef struct { uint64_t key; uint32_t first; uint16_t n, flags; } KidEntry;
typedef struct { double b0, b1, b2, a1, a2; } KidBq;  // a0-normalised biquad, transposed direct form II
typedef struct {  // a subtitle event: windows [t + lo_ms, t + hi_ms), sorted, disjoint
  uint64_t t;
  uint32_t nwin;
  int32_t lo_ms[KID_EV_WIN], hi_ms[KID_EV_WIN];
} KidMixEv;
typedef struct { int64_t s0, s1; } KidMixWin;  // [s0, s1) in mix input frames, ramps outside both edges

enum { CAP_FREE = 0, CAP_FILLING, CAP_READY, CAP_WRITING };
typedef struct {
  _Atomic int state;
  _Atomic uint64_t key;
  const KidVoice *owner;  // codec-thread bookkeeping while FILLING
  float *buf;
  uint64_t cap_frames, frames, seq;
  uint32_t rate, ch;
  int64_t first_seen;
  uint8_t codec;
} KidCapSlot;

struct KidMode {
  _Atomic int audio;  // kid_mode_set_audio
  int mask_style, audio_diag;
  uint32_t a2_pre_ms, a2_post_ms, a2_max_voices, pad_ms, ramp_ms;
  void (*log)(void *, const char *);
  void *log_ctx;
  uint64_t (*now_fn)(void *);
  void *now_ctx;

  KidList allow, exact, prefix, infix;  // sorted, deduplicated, immutable after create
  KidList mild;                         // the strict tier unless "@strict": masks text, no audio event
  uint64_t id;                          // process-unique, keys the thread-local mask record

  KidEntry *ents;
  struct KidWin *wins;
  uint32_t n_ents, n_wins;

  pthread_mutex_t a2_mu;  // serialises the (rare) seqlock writers and the mix event queue
  _Atomic uint64_t a2_seq, a2_t, a2_dur;  // a2_dur: end of the last window after t
  _Atomic uint64_t a2_win[KID_EV_WIN];    // (uint32 hi_ms << 32) | (uint32)(int32) lo_ms
  _Atomic uint32_t a2_nwin;
  _Atomic uint64_t a2_claim;  // (a2_seq << 16) | (stale voices claimed << 8) | voices claimed, for that event

  // Final-mix filter. Config is immutable; mix_ev is written under a2_mu; the rest is the mix caller's only.
  uint32_t mix_delay_ms, mix_pre_ms, mix_ramp_ms;
  float mix_tone;
  KidMixEv mix_ev[KID_MIX_EV];
  _Atomic uint64_t mix_ev_w;  // events ever queued (release after the slot is written)
  _Atomic int mix_live;       // the final mix runs through kid_mode_mix_process: per-voice A2 mutes, never bleeps
  uint64_t mix_ev_r;
  float *mix_buf;             // mix_dn frames x mix_ch
  uint32_t mix_ch, mix_rate, mix_dn, mix_pos, mix_nwin;
  int64_t mix_n;              // input frames since the (re)start
  KidMixWin mix_win[KID_MIX_WIN];
  KidBq mix_lp[KID_MIX_SECT], mix_hp[KID_MIX_SECT];
  double mix_z[KID_MIX_CH][2 * KID_MIX_SECT][2];
  float mix_phase;
  uint32_t mix_tone_age;      // frames since the current continuous duck began

  _Atomic uint32_t st_keys, st_a1, st_a2, st_cap, st_drops, st_a2_ev, st_a2_skip, st_mix_win;
  _Atomic uint32_t st_a2_fresh, st_a2_none, claim_log;  // fresh claims, events that claimed no voice
  _Atomic uint32_t st_a2_mild, st_a2_local;            // mild-only lines, localized events
  _Atomic uint64_t st_mix_frames, st_mix_ducked_us;
  _Atomic uint64_t st_lines, st_mlines, st_mwords;
  _Atomic uint32_t diag_total, diag_ev;  // XNATIVE_KID_AUDIO_DIAG log caps (whole run / current event)

  int cap_enabled, writer_started;
  char cap_dir[1024];
  KidCapSlot slots[KID_CAP_SLOTS];
  pthread_t writer;
  pthread_mutex_t cap_mu;
  pthread_cond_t cap_cv;
  _Atomic int cap_stop, cap_stopped;
  _Atomic uint64_t cap_seq;
  uint64_t cap_max_bytes, cap_written;  // writer thread only
};

// Logging, hashing, defaults

static void klog(const KidMode *k, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void klog(const KidMode *k, const char *fmt, ...) {
  if (!k || !k->log) return;
  char line[640];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  k->log(k->log_ctx, line);
}

uint64_t kid_fnv1a64(uint64_t h, const void *p, size_t n) {
  const uint8_t *b = p;
  for (size_t i = 0; i < n; i++) {
    h ^= b[i];
    h *= 0x100000001b3ull;
  }
  return h;
}

uint64_t kid_clip_key(uint8_t codec, uint32_t ch, uint32_t rate, const void *first_pkt, size_t n) {
  uint8_t hdr[6] = {codec, (uint8_t)ch, (uint8_t)rate, (uint8_t)(rate >> 8), (uint8_t)(rate >> 16),
                    (uint8_t)(rate >> 24)};
  uint64_t h = kid_fnv1a64(KID_FNV_SEED, hdr, sizeof hdr);
  return first_pkt ? kid_fnv1a64(h, first_pkt, n) : h;
}

void kid_config_init(KidConfig *cfg) {
  if (!cfg) return;
  memset(cfg, 0, sizeof *cfg);
  cfg->audio = KID_AUDIO_BLEEP;
  cfg->a2_pre_ms = 10000;
  cfg->a2_post_ms = 600;
  cfg->a2_max_voices = 2;
  cfg->pad_ms = 100;
  cfg->ramp_ms = 5;
  cfg->mix_delay_ms = 400;
  cfg->mix_pre_ms = 350;
  cfg->mix_ramp_ms = 8;
  cfg->mix_tone = 0.03f;
}

static uint64_t kid_clock(const KidMode *k) {
  if (k->now_fn) return k->now_fn(k->now_ctx);
#ifdef __APPLE__
  return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);  // the clock the codecs and the subtitle hook use
#else
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}

// UTF-8 letters and normalisation (mirrored byte-for-byte by tools/kidmode_index.py)

// Code points that end a word even though they are multibyte: Latin-1 punctuation and symbols, ×, ÷, general
// punctuation through misc symbols/arrows/dingbats, CJK punctuation, variation selectors and emoji.
static int kid_cp_is_punct(uint32_t cp) {
  return cp < 0xC0 || cp == 0xD7 || cp == 0xF7 || (cp >= 0x2000 && cp <= 0x2BFF) || (cp >= 0x3000 && cp <= 0x303F) ||
         (cp >= 0xFE00 && cp <= 0xFE0F) || (cp >= 0x1F000 && cp <= 0x1FAFF);
}

// Length of the letter starting at s[i] (i < n), 0 if s[i] does not start a letter. ASCII letters are 1 byte; a
// complete UTF-8 sequence that is not punctuation is its full length; an invalid or truncated byte >= 0x80 counts as a
// 1-byte letter (so it gets masked with its word and never splits a sequence).
static size_t kid_letter_len(const uint8_t *s, size_t i, size_t n) {
  uint8_t c = s[i];
  if (c < 0x80) return ((c | 0x20) >= 'a' && (c | 0x20) <= 'z') ? 1 : 0;
  size_t L;
  uint32_t cp;
  if (c >= 0xC2 && c <= 0xDF) {
    L = 2;
    cp = c & 0x1F;
  } else if (c >= 0xE0 && c <= 0xEF) {
    L = 3;
    cp = c & 0x0F;
  } else if (c >= 0xF0 && c <= 0xF4) {
    L = 4;
    cp = c & 0x07;
  } else {
    return 1;
  }
  if (L > n - i) return 1;
  for (size_t k = 1; k < L; k++) {
    if ((s[i + k] & 0xC0) != 0x80) return 1;
    cp = (cp << 6) | (s[i + k] & 0x3Fu);
  }
  return kid_cp_is_punct(cp) ? 0 : L;
}

// Length of the byte sequence at s[i] (i < n): a complete UTF-8 sequence, else 1. Used to step over non-letters so
// their continuation bytes never start a word.
static size_t kid_seq_len(const uint8_t *s, size_t i, size_t n) {
  uint8_t c = s[i];
  size_t L = (c >= 0xC2 && c <= 0xDF) ? 2 : (c >= 0xE0 && c <= 0xEF) ? 3 : (c >= 0xF0 && c <= 0xF4) ? 4 : 1;
  if (L > n - i) return 1;
  for (size_t k = 1; k < L; k++)
    if ((s[i + k] & 0xC0) != 0x80) return 1;
  return L;
}

// Latin-1 letters U+00C0..U+00FF (C3 80..C3 BF) folded to an ASCII base letter; '.' = keep the raw bytes.
static const char kid_latin1_fold[65] = "aaaaaa.ceeeeiiii.nooooo.ouuuuy..aaaaaa.ceeeeiiii.nooooo.ouuuuy.y";

// Normalises s[0..n) (n <= KID_WMAX) into out (KID_WMAX+1 bytes): ASCII lowercase, drop '\'', fold C3 xx accents,
// copy other bytes raw. Returns the normalised length.
static size_t kid_norm(const uint8_t *s, size_t n, char *out) {
  size_t m = 0;
  for (size_t i = 0; i < n; i++) {
    uint8_t c = s[i];
    if (c == '\'') continue;
    if (c < 0x80) {
      out[m++] = (char)((c >= 'A' && c <= 'Z') ? c + 32 : c);
    } else if (c == 0xC3 && i + 1 < n && s[i + 1] >= 0x80 && s[i + 1] <= 0xBF &&
               kid_latin1_fold[s[i + 1] - 0x80] != '.') {
      out[m++] = kid_latin1_fold[s[i + 1] - 0x80];
      i++;
    } else {
      out[m++] = (char)c;
    }
  }
  out[m] = 0;
  return m;
}

// Word lists

static int kl_push(KidList *l, const char *w) {
  if (l->n == l->cap) {
    uint32_t nc = l->cap ? l->cap * 2 : 64;
    KidWord *nv = realloc(l->v, (size_t)nc * sizeof *nv);
    if (!nv) return 0;
    l->v = nv;
    l->cap = nc;
  }
  size_t len = strlen(w);
  if (len >= KID_WMAX) return 1;  // callers validate; never truncate silently into a different word
  memcpy(l->v[l->n].w, w, len + 1);
  l->n++;
  return 1;
}

static int kid_word_cmp(const void *a, const void *b) {
  return strcmp(((const KidWord *)a)->w, ((const KidWord *)b)->w);
}
static int kid_key_cmp(const void *key, const void *elem) { return strcmp(key, ((const KidWord *)elem)->w); }

static void kl_finish(KidList *l) {
  if (!l->n) return;
  qsort(l->v, l->n, sizeof *l->v, kid_word_cmp);
  uint32_t o = 1;
  for (uint32_t i = 1; i < l->n; i++)
    if (strcmp(l->v[i].w, l->v[o - 1].w)) l->v[o++] = l->v[i];
  l->n = o;
}

static int kl_has(const KidList *l, const char *w) {
  return l->n && bsearch(w, l->v, l->n, sizeof *l->v, kid_key_cmp) != NULL;
}

enum { KW_EXACT, KW_PREFIX, KW_INFIX, KW_ALLOW, KW_STRICT };
#define KID_EXACT(w) {w, KW_EXACT},
#define KID_PREFIX(w) {w, KW_PREFIX},
#define KID_INFIX(w) {w, KW_INFIX},
#define KID_ALLOW(w) {w, KW_ALLOW},
#define KID_STRICT(w) {w, KW_STRICT},
static const struct {
  const char *w;
  int kind;
} kid_builtin[] = {
#include "kid_mode_words.inc"
};
#undef KID_EXACT
#undef KID_PREFIX
#undef KID_INFIX
#undef KID_ALLOW
#undef KID_STRICT

// Validates and normalises a user-file entry body: only letters and apostrophes, 1..KID_WMAX-1 normalised bytes.
static int kid_entry_norm(const char *src, size_t n, char *out) {
  const uint8_t *s = (const uint8_t *)src;
  if (n == 0 || n > KID_WMAX) return 0;
  for (size_t i = 0; i < n;) {
    size_t L = kid_letter_len(s, i, n);
    if (L) i += L;
    else if (s[i] == '\'') i++;
    else return 0;
  }
  size_t m = kid_norm(s, n, out);
  return m > 0 && m < KID_WMAX;
}

// Returns 0 on OOM only.
static int kid_build_words(KidMode *k, const char *words_path) {
  KidList ue = {0}, up = {0}, ua = {0};
  int strict = 0, relaxed = 0, nodef = 0, ok = 1;
  const char *path = words_path;
  if (path && *path) {
    FILE *f = fopen(path, "r");
    if (!f) {
      klog(k, "[KID] words: %s not readable (%s), using built-ins", path, strerror(errno));
    } else {
      char line[KID_LINE_MAX];
      unsigned lineno = 0, bad = 0;
      int toolong = 0;
      while (ok && fgets(line, sizeof line, f)) {
        size_t len = strlen(line);
        int complete = len && line[len - 1] == '\n';
        if (toolong) {  // remainder of an over-long line
          if (complete) toolong = 0;
          continue;
        }
        lineno++;
        if (!complete && !feof(f)) {
          toolong = 1;
          if (bad++ < KID_BAD_LOG_MAX) klog(k, "[KID] words: %s:%u: bad line (too long), skipped", path, lineno);
          continue;
        }
        while (len && (line[len - 1] == '\n' || line[len - 1] == '\r' || line[len - 1] == ' ' ||
                       line[len - 1] == '\t'))
          line[--len] = 0;
        char *p = line;
        while (*p == ' ' || *p == '\t') p++, len--;
        if (!*p || *p == '#') continue;
        char norm[KID_WMAX + 1];
        const char *why = NULL;
        if (*p == '@') {
          if (!strcmp(p, "@strict")) strict = 1;
          else if (!strcmp(p, "@relaxed")) relaxed = 1;
          else if (!strcmp(p, "@no-defaults")) nodef = 1;
          else why = "unknown directive";
        } else if (*p == '!') {
          if (kid_entry_norm(p + 1, len - 1, norm)) ok = kl_push(&ua, norm);
          else why = "bad allow entry";
        } else if (len > 1 && p[len - 1] == '*') {
          if (kid_entry_norm(p, len - 1, norm)) ok = kl_push(&up, norm);
          else why = "bad prefix entry";
        } else {
          if (kid_entry_norm(p, len, norm)) ok = kl_push(&ue, norm);
          else why = "bad entry";
        }
        if (why && bad++ < KID_BAD_LOG_MAX) klog(k, "[KID] words: %s:%u: bad line (%s), skipped", path, lineno, why);
      }
      fclose(f);
      if (ok)
        klog(k, "[KID] words: %s: %u exact, %u prefix, %u allow%s%s%s, %u skipped", path, ue.n, up.n, ua.n,
             strict ? ", strict" : "", relaxed ? ", relaxed" : "", nodef ? ", no-defaults" : "", bad);
    }
  }
  // The strict tier is part of the defaults: "@relaxed" (or "@no-defaults") drops it, "@strict" always keeps it. By default it is the mild tier (text
  // masked, no audio event: kid_mode_subtitle_event_info); "@strict" makes it a full tier. Text masking is the same either way
  // (tools/kidmode_index.py mirrors only the text side).
  const int strict_on = strict || (!nodef && !relaxed);
  for (size_t i = 0; ok && i < sizeof kid_builtin / sizeof kid_builtin[0]; i++) {
    int kind = kid_builtin[i].kind;
    if (kind == KW_STRICT) {
      if (strict_on) ok = kl_push(strict ? &k->exact : &k->mild, kid_builtin[i].w);
    } else if (!nodef) {
      KidList *l = kind == KW_EXACT ? &k->exact : kind == KW_PREFIX ? &k->prefix : kind == KW_INFIX ? &k->infix : &k->allow;
      ok = kl_push(l, kid_builtin[i].w);
    }
  }
  for (uint32_t i = 0; ok && i < ue.n; i++) ok = kl_push(&k->exact, ue.v[i].w);
  for (uint32_t i = 0; ok && i < up.n; i++) ok = kl_push(&k->prefix, up.v[i].w);
  for (uint32_t i = 0; ok && i < ua.n; i++) ok = kl_push(&k->allow, ua.v[i].w);
  free(ue.v);
  free(up.v);
  free(ua.v);
  if (!ok) return 0;
  kl_finish(&k->exact);
  kl_finish(&k->prefix);
  kl_finish(&k->infix);
  kl_finish(&k->allow);
  kl_finish(&k->mild);
  return 1;
}

// Text sanitiser

static const char *const kid_suffixes[] = {"heads", "iest", "head", "face", "ers", "ing", "ier",
                                           "es",    "ed",   "er",   "in",   "s",   "d",   "y"};

// w is exact in l, or a suffix-stripped base of it (or its undoubled form) is.
static int kid_in_list(const KidList *l, const char *w, size_t len) {
  if (!l->n) return 0;
  if (kl_has(l, w)) return 1;
  char base[KID_WMAX + 1];
  for (size_t i = 0; i < sizeof kid_suffixes / sizeof kid_suffixes[0]; i++) {
    size_t sl = strlen(kid_suffixes[i]);
    if (len < sl + 2 || memcmp(w + len - sl, kid_suffixes[i], sl)) continue;
    size_t bl = len - sl;
    memcpy(base, w, bl);
    base[bl] = 0;
    if (kl_has(l, base)) return 1;
    if (bl >= 3 && base[bl - 1] == base[bl - 2]) {
      base[bl - 1] = 0;
      if (kl_has(l, base)) return 1;
    }
  }
  return 0;
}

// First match wins: allow -> leave; exact -> mask; suffix-stripped base (or its undoubled form) exact -> mask; prefix -> mask; infix (anywhere in the
// word) -> mask. Returns 0 (clean), 1 (mask) or 2 (mask, mild tier only).
static int kid_classify(const KidMode *k, const char *w, size_t len) {
  if (kl_has(&k->allow, w)) return 0;
  if (kid_in_list(&k->exact, w, len)) return 1;
  for (uint32_t i = 0; i < k->prefix.n; i++) {
    size_t pl = strlen(k->prefix.v[i].w);
    if (len >= pl && !memcmp(w, k->prefix.v[i].w, pl)) return 1;
  }
  for (uint32_t i = 0; i < k->infix.n; i++)
    if (strstr(w, k->infix.v[i].w)) return 1;
  return kid_in_list(&k->mild, w, len) ? 2 : 0;
}

static int kid_is_alnum(uint8_t c) {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

// Leet spellings (sh1t, $hit, a$$, @ss, b1tch): a whole token of ASCII letters and 0 1 3 4 5 $ @, with at least one of
// each, between bytes that cannot be part of a word, read as 0->o 1->i 3->e 4->a 5->s $->s @->a. Returns the token
// end when that reading is profane, else 0 (the token is then scanned as usual: digits split words, $font is skipped).
static int kid_leet_char(uint8_t c) {
  return c == '0' || c == '1' || c == '3' || c == '4' || c == '5' || c == '$' || c == '@';
}
static int kid_word_byte(uint8_t c) { return kid_is_alnum(c) || c == '$' || c == '@' || c >= 0x80; }
static size_t kid_leet_end(const KidMode *k, const uint8_t *s, size_t i, size_t n, int *cls) {
  if (i && kid_word_byte(s[i - 1])) return 0;
  static const char from[] = "01345$@", to[] = "oieassa";
  char norm[KID_WMAX + 1];
  size_t j = i;
  int letters = 0, leet = 0;
  for (; j < n && j - i < KID_WMAX; j++) {
    uint8_t c = s[j];
    if ((c | 0x20) >= 'a' && (c | 0x20) <= 'z') {
      letters = 1;
      norm[j - i] = (char)(c | 0x20);
    } else if (kid_leet_char(c)) {
      leet = 1;
      norm[j - i] = to[strchr(from, c) - from];
    } else {
      break;
    }
  }
  if (!letters || !leet || (j < n && kid_word_byte(s[j]))) return 0;
  norm[j - i] = 0;
  *cls = kid_classify(k, norm, j - i);
  return *cls ? j : 0;
}

// Spoken units in s[a..b): UTF-8 sequence starts (continuation bytes 10xxxxxx are not counted).
static uint32_t kid_units(const uint8_t *s, size_t a, size_t b) {
  uint32_t u = 0;
  for (size_t i = a; i < b; i++) u += (s[i] & 0xC0) != 0x80;
  return u;
}

static void kid_info_add(KidMaskInfo *info, uint32_t s0, uint32_t s1, int cls) {
  if (!info) return;
  const uint32_t mild = cls == 2;
  if (!mild) info->severe++;
  if (info->n < KID_SPAN_MAX) {
    info->span[info->n].s0 = s0;
    info->span[info->n].s1 = s1;
    info->span[info->n].mild = mild;
    info->n++;
  } else {  // out of spans: the last one grows (coverage only grows)
    info->span[KID_SPAN_MAX - 1].s1 = s1;
    info->span[KID_SPAN_MAX - 1].mild &= mild;
  }
}

size_t kid_mode_mask_utf8_info(const KidMode *k, char *str, size_t n, KidMaskInfo *info) {
  if (info) memset(info, 0, sizeof *info);
  if (!k || !str) return 0;
  uint8_t *s = (uint8_t *)str;
  size_t masked = 0, i = 0;
  uint32_t sp = 0;  // spoken units before s[i] (markup is not spoken)
  while (i < n) {
    uint8_t c = s[i];
    if (c == '~') {  // ~...~ within 64 B, no space inside
      size_t lim = n - 1 < i + 64 ? n - 1 : i + 64, j = i + 1;
      while (j <= lim && s[j] != '~' && s[j] != ' ') j++;
      if (j <= lim && s[j] == '~' && j > i + 1) {
        i = j + 1;
        continue;
      }
      i++, sp++;
      continue;
    }
    if (c == '<') {  // <...> within 256 B
      size_t lim = n - 1 < i + 256 ? n - 1 : i + 256, j = i + 1;
      while (j <= lim && s[j] != '>') j++;
      if (j <= lim) i = j + 1;
      else i++, sp++;
      continue;
    }
    if (c == '&') {  // &[#A-Za-z0-9]{1,10}; (an entity is one spoken unit)
      size_t j = i + 1;
      while (j < n && j - (i + 1) <= 10 && (s[j] == '#' || kid_is_alnum(s[j]))) j++;
      size_t cnt = j - (i + 1);
      i = (cnt >= 1 && cnt <= 10 && j < n && s[j] == ';') ? j + 1 : i + 1;
      sp++;
      continue;
    }
    if (kid_leet_char(c) || ((c | 0x20) >= 'a' && (c | 0x20) <= 'z')) {
      int cls = 0;
      size_t e = kid_leet_end(k, s, i, n, &cls);
      if (e) {
        const uint32_t u = kid_units(s, i, e);
        kid_info_add(info, sp, sp + u, cls);
        sp += u;
        for (size_t q = i + (k->mask_style == 0 ? 1 : 0); q < e; q++) s[q] = '*';
        masked++;
        i = e;
        continue;
      }
    }
    if (c == '$') {  // $font variables
      size_t j = i + 1;
      while (j < n && (kid_is_alnum(s[j]) || s[j] == '_')) j++;
      if (j > i + 1) i = j;
      else i++, sp++;
      continue;
    }
    size_t L0 = kid_letter_len(s, i, n);
    if (!L0) {
      i += kid_seq_len(s, i, n);
      sp++;
      continue;
    }
    size_t start = i, j = i;
    for (;;) {
      if (j >= n) break;
      size_t L = kid_letter_len(s, j, n);
      if (L) {
        j += L;
        continue;
      }
      if (s[j] == '\'' && j + 1 < n && kid_letter_len(s, j + 1, n)) {
        j++;
        continue;
      }
      break;
    }
    i = j;
    const uint32_t u = kid_units(s, start, j);
    if (j - start > KID_WMAX) {
      sp += u;
      continue;
    }
    char norm[KID_WMAX + 1];
    size_t nl = kid_norm(s + start, j - start, norm);
    const int cls = kid_classify(k, norm, nl);
    if (cls) {
      for (size_t q = start + (k->mask_style == 0 ? L0 : 0); q < j; q++)
        if (s[q] != '\'') s[q] = '*';
      kid_info_add(info, sp, sp + u, cls);
      masked++;
    }
    sp += u;
  }
  if (info) info->spoken = sp;
  return masked;
}

// The last mask call on this thread, for kid_mode_subtitle_event (same KidMode id and length, used once).
static _Thread_local struct {
  uint64_t id;
  size_t n;
  int valid;
  KidMaskInfo info;
} kid_tls;

size_t kid_mode_mask_utf8_inplace(const KidMode *k, char *str, size_t n) {
  const size_t m = kid_mode_mask_utf8_info(k, str, n, &kid_tls.info);
  kid_tls.id = k ? k->id : 0;
  kid_tls.n = n;
  kid_tls.valid = m > 0;
  return m;
}

// A1 table: audio_bleeps.bin

static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint64_t rd64(const uint8_t *p) { return rd32(p) | (uint64_t)rd32(p + 4) << 32; }

// NULL on success, else the reason. On success k->ents / k->wins own the parsed table.
static const char *kid_parse_bleeps(KidMode *k, const uint8_t *b, size_t n) {
  if (n < 24) return "truncated header";
  if (memcmp(b, "XNKB", 4)) return "bad magic";
  if (rd32(b + 4) != 1) return "unsupported version";
  uint32_t ne = rd32(b + 8), nw = rd32(b + 12);
  uint64_t need = 24 + 16ull * ne + 8ull * nw;
  if (need != n) return "size does not match the header counts";
  KidEntry *ents = malloc((size_t)(ne ? ne : 1) * sizeof *ents);
  struct KidWin *wins = malloc((size_t)(nw ? nw : 1) * sizeof *wins);
  if (!ents || !wins) {
    free(ents);
    free(wins);
    return "out of memory";
  }
  const uint8_t *pw = b + 24 + 16ull * ne;
  for (uint32_t w = 0; w < nw; w++) {
    wins[w].start_ms = rd32(pw + 8ull * w);
    wins[w].end_ms = rd32(pw + 8ull * w + 4);
  }
  const char *why = NULL;
  for (uint32_t e = 0; e < ne && !why; e++) {
    const uint8_t *pe = b + 24 + 16ull * e;
    ents[e].key = rd64(pe);
    ents[e].first = rd32(pe + 8);
    ents[e].n = rd16(pe + 12);
    ents[e].flags = rd16(pe + 14);
    if (e && ents[e].key <= ents[e - 1].key) why = "keys not strictly increasing";
    else if ((uint64_t)ents[e].first + ents[e].n > nw) why = "window range out of bounds";
    for (uint32_t w = 0; w < ents[e].n && !why; w++) {
      const struct KidWin *cw = &wins[ents[e].first + w];
      if (cw->start_ms >= cw->end_ms) why = "window start >= end";
      else if (w && cw->start_ms < cw[-1].end_ms) why = "windows unsorted or overlapping";
    }
  }
  if (why) {
    free(ents);
    free(wins);
    return why;
  }
  k->ents = ents;
  k->wins = wins;
  k->n_ents = ne;
  k->n_wins = nw;
  return NULL;
}

static void kid_load_bleeps(KidMode *k, const char *path) {
  FILE *f = fopen(path, "rb");
  if (!f) {
    if (errno == ENOENT)  // say how to get one (A1 is the only cover for unsubtitled speech)
      klog(k, "[KID] A1 table %s: not built yet, A1 disabled (play with XNATIVE_KID_CAPTURE=<dir>, then "
              "tools/kidmode_index.py --capture <dir> --whisper <whisper-cli> --model <ggml model> writes it here)",
           path);
    else
      klog(k, "[KID] A1 table %s: cannot open (%s), A1 disabled", path, strerror(errno));
    return;
  }
  const char *why = NULL;
  uint8_t *buf = NULL;
  long sz = -1;
  if (fseek(f, 0, SEEK_END) == 0) sz = ftell(f);
  if (sz < 0 || fseek(f, 0, SEEK_SET) != 0) why = "cannot size";
  else if ((unsigned long)sz > KID_BIN_MAX) why = "larger than 64 MB";
  else if (!(buf = malloc(sz ? (size_t)sz : 1))) why = "out of memory";
  else if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) why = "short read";
  else why = kid_parse_bleeps(k, buf, (size_t)sz);
  fclose(f);
  free(buf);
  if (why) klog(k, "[KID] A1 table %s: %s, A1 disabled", path, why);
  else klog(k, "[KID] A1 table %s: %u clips, %u windows", path, k->n_ents, k->n_wins);
}

static const KidEntry *kid_find_entry(const KidMode *k, uint64_t key) {
  uint32_t lo = 0, hi = k->n_ents;
  while (lo < hi) {
    uint32_t mid = lo + (hi - lo) / 2;
    if (k->ents[mid].key < key) lo = mid + 1;
    else hi = mid;
  }
  return lo < k->n_ents && k->ents[lo].key == key ? &k->ents[lo] : NULL;
}

// A2 subtitle events (seqlock; writers serialised by a2_mu)

uint64_t kid_line_dur_ns(size_t text_len) {
  if (KID_NEG(KID_NEG_OLD_LINE)) {
    uint64_t d = text_len > 1000 ? 8000000000ull : (uint64_t)text_len * 60000000ull;
    return d < 1500000000ull ? 1500000000ull : d > 8000000000ull ? 8000000000ull : d;
  }
  const uint64_t cap = (KID_LINE_MAX_MS - KID_LINE_BASE_MS) / KID_LINE_MS_PER_BYTE + 1;
  uint64_t ms = KID_LINE_BASE_MS + (text_len > cap ? cap : (uint64_t)text_len) * KID_LINE_MS_PER_BYTE;
  ms = ms < KID_LINE_MIN_MS ? KID_LINE_MIN_MS : ms > KID_LINE_MAX_MS ? KID_LINE_MAX_MS : ms;
  return ms * KID_MS;
}

void kid_word_window_ns(size_t text_len, uint32_t spoken, uint32_t s0, uint32_t s1, uint32_t pre_ms, int64_t *lo,
                        int64_t *hi) {
  const int64_t full = (int64_t)kid_line_dur_ns(text_len), pre = -(int64_t)pre_ms * (int64_t)KID_MS;
  int64_t a = pre, b = full;
  if (spoken && s0 < s1 && s1 <= spoken) {
    double e = (double)kid_line_dur_ns(spoken) / (double)spoken;  // ns per spoken unit, base included
    if (e < KID_LINE_MS_PER_BYTE * 1e6) e = KID_LINE_MS_PER_BYTE * 1e6;  // lines past the 12 s cap
    a = (int64_t)s0 * (int64_t)KID_LOC_FAST_MS * (int64_t)KID_MS - (int64_t)KID_LOC_PRE_MS * (int64_t)KID_MS;
    b = (int64_t)(e * s1 * (KID_LOC_LATE_PCT / 100.0)) + (int64_t)KID_LOC_POST_MS * (int64_t)KID_MS;
    if (a < pre) a = pre;
    if (b > full) b = full;
    if (b <= a) a = pre, b = full;  // spoken > text_len (bad explicit info): whole line
  }
  *lo = a;
  *hi = b;
}

// Adds [a, b) to the sorted disjoint list lo/hi (*n <= cap <= 8), merging overlaps; when over cap, the two closest
// neighbours merge (the gap between them is covered too: coverage only grows).
static void kid_win_add(int64_t *lo, int64_t *hi, uint32_t *n, uint32_t cap, int64_t a, int64_t b) {
  int64_t L[9], H[9];
  uint32_t m = 0, i = 0;
  for (; i < *n && lo[i] < a; i++) L[m] = lo[i], H[m++] = hi[i];
  L[m] = a, H[m++] = b;
  for (; i < *n; i++) L[m] = lo[i], H[m++] = hi[i];
  uint32_t o = 0;
  for (uint32_t j = 1; j < m; j++) {
    if (L[j] <= H[o]) {
      if (H[j] > H[o]) H[o] = H[j];
    } else {
      ++o, L[o] = L[j], H[o] = H[j];
    }
  }
  m = o + 1;
  while (m > cap) {
    uint32_t q = 0;
    for (uint32_t j = 1; j + 1 < m; j++)
      if (L[j + 1] - H[j] < L[q + 1] - H[q]) q = j;
    if (H[q + 1] > H[q]) H[q] = H[q + 1];
    for (uint32_t j = q + 1; j + 1 < m; j++) L[j] = L[j + 1], H[j] = H[j + 1];
    m--;
  }
  for (uint32_t j = 0; j < m; j++) lo[j] = L[j], hi[j] = H[j];
  *n = m;
}

void kid_mode_subtitle_event(KidMode *k, uint64_t now_ns, size_t text_len) {
  KidMaskInfo info;
  const int have = k && kid_tls.valid && kid_tls.id == k->id && kid_tls.n == text_len;
  if (have) info = kid_tls.info;
  kid_tls.valid = 0;
  kid_mode_subtitle_event_info(k, now_ns, text_len, have ? &info : NULL);
}

void kid_mode_subtitle_event_info(KidMode *k, uint64_t now_ns, size_t text_len, const KidMaskInfo *info) {
  if (!k) return;
  atomic_fetch_add_explicit(&k->st_a2_ev, 1, memory_order_relaxed);
  const int mild_audio = KID_NEG(KID_NEG_MILD_AUDIO) != 0;
  if (info && info->n && !info->severe && !mild_audio) {  // damn / hell / crap ...: text only
    atomic_fetch_add_explicit(&k->st_a2_mild, 1, memory_order_relaxed);
    return;
  }
  // One window per masked (non-mild) word at its position in the line, else the whole line.
  int64_t lo[KID_EV_WIN], hi[KID_EV_WIN];
  uint32_t nw = 0;
  if (info && info->n && info->spoken && !KID_NEG(KID_NEG_NO_LOCAL)) {
    atomic_fetch_add_explicit(&k->st_a2_local, 1, memory_order_relaxed);
    const uint32_t ns = info->n < KID_SPAN_MAX ? info->n : KID_SPAN_MAX;
    for (uint32_t i = 0; i < ns; i++) {
      if (info->span[i].mild && !mild_audio) continue;
      int64_t a, b;
      kid_word_window_ns(text_len, info->spoken, info->span[i].s0, info->span[i].s1, k->mix_pre_ms, &a, &b);
      kid_win_add(lo, hi, &nw, KID_EV_WIN, a, b);
    }
  }
  if (!nw) kid_word_window_ns(text_len, 0, 0, 0, k->mix_pre_ms, &lo[0], &hi[0]), nw = 1;
  const uint64_t dur = (uint64_t)hi[nw - 1];
  KidMixEv me = {.t = now_ns, .nwin = nw};
  for (uint32_t i = 0; i < nw; i++) {
    me.lo_ms[i] = (int32_t)(lo[i] / (int64_t)KID_MS);
    me.hi_ms[i] = (int32_t)((hi[i] + (int64_t)KID_MS - 1) / (int64_t)KID_MS);
  }
  atomic_store_explicit(&k->diag_ev, 0, memory_order_relaxed);
  pthread_mutex_lock(&k->a2_mu);
  uint64_t s = atomic_load_explicit(&k->a2_seq, memory_order_relaxed);
  if (s) {  // the previous event claimed no voice at all (only the final mix covered it)
    uint64_t c = atomic_load_explicit(&k->a2_claim, memory_order_relaxed);
    if ((c >> 16) != s || !(c & 0xffu)) atomic_fetch_add_explicit(&k->st_a2_none, 1, memory_order_relaxed);
  }
  atomic_store_explicit(&k->a2_seq, s + 1, memory_order_relaxed);
  atomic_thread_fence(memory_order_release);
  atomic_store_explicit(&k->a2_t, now_ns, memory_order_relaxed);
  atomic_store_explicit(&k->a2_dur, dur, memory_order_relaxed);
  atomic_store_explicit(&k->a2_nwin, nw, memory_order_relaxed);
  for (uint32_t i = 0; i < nw; i++)
    atomic_store_explicit(&k->a2_win[i], (uint64_t)(uint32_t)me.hi_ms[i] << 32 | (uint32_t)me.lo_ms[i],
                          memory_order_relaxed);
  atomic_store_explicit(&k->a2_seq, s + 2, memory_order_release);
  uint64_t w = atomic_load_explicit(&k->mix_ev_w, memory_order_relaxed);
  k->mix_ev[w % KID_MIX_EV] = me;
  atomic_store_explicit(&k->mix_ev_w, w + 1, memory_order_release);
  pthread_mutex_unlock(&k->a2_mu);
}

void kid_mode_text_line(KidMode *k, size_t words) {
  if (!k) return;
  atomic_fetch_add_explicit(&k->st_lines, 1, memory_order_relaxed);
  if (!words) return;
  atomic_fetch_add_explicit(&k->st_mlines, 1, memory_order_relaxed);
  atomic_fetch_add_explicit(&k->st_mwords, (uint64_t)words, memory_order_relaxed);
}

static uint64_t kid_samp_to_ns(uint64_t s, uint32_t rate) {
  return s / rate * 1000000000ull + s % rate * 1000000000ull / rate;
}

static inline float kid_bp_step(KidVoice *v, float x) {  // b1 = 0, b2 = -b0
  float y = v->bp_b0 * x + v->bp_z1;
  v->bp_z1 = -v->bp_a1 * y + v->bp_z2;
  v->bp_z2 = -v->bp_b0 * x - v->bp_a2 * y;
  return y;
}

// The voice's speech share (band-passed downmix energy / downmix energy, so uncorrelated stereo is not halved) and
// per-channel mean square, from the EMAs once warm, else from this call's PCM through a copy of the band-pass state.
static float kid_speech_ratio(const KidVoice *v, const float *pf, const int16_t *pi, uint32_t frames, float *ms) {
  if (v->warm * 1000 >= (uint64_t)v->rate * 5) {  // >= 5 ms: both EMAs start at 0 with the same alpha
    *ms = v->rms;
    return v->dmx_rms > 1e-12f ? v->speech_rms / v->dmx_rms : 0.0f;
  }
  KidVoice t = *v;
  double e = 0.0, d = 0.0, b = 0.0;
  const uint32_t n = frames < 4800 ? frames : 4800;
  for (uint32_t i = 0; i < n; i++) {
    float sum = 0.0f, sq = 0.0f;
    for (uint32_t c = 0; c < v->ch; c++) {
      float x = pf ? pf[(size_t)i * v->ch + c] : (float)pi[(size_t)i * v->ch + c] * (1.0f / 32768.0f);
      sum += x;
      sq += x * x;
    }
    const float mean = sum / (float)v->ch, y = kid_bp_step(&t, mean);
    e += sq / (double)v->ch;
    d += (double)mean * mean;
    b += (double)y * y;
  }
  *ms = n ? (float)(e / n) : 0.0f;
  return d > 1e-12 ? (float)(b / d) : 0.0f;
}

// One voice claim for event `seq` (at most a2_max_voices per event; a stale voice at most a2_max_voices - 1 of them
// when that is >= 1, so a fresh voice opening later in the post window still finds one).
static int kid_a2_claim(KidMode *k, uint64_t seq, int stale) {
  if (KID_NEG(KID_NEG_NO_CAP)) return 1;
  const uint64_t stale_max = KID_NEG(KID_NEG_NO_FRESH) || k->a2_max_voices < 2 ? k->a2_max_voices : k->a2_max_voices - 1;
  uint64_t c = atomic_load_explicit(&k->a2_claim, memory_order_relaxed);
  for (;;) {
    uint64_t n = (c >> 16) == seq ? c : seq << 16;
    if ((n & 0xffu) + 1 > k->a2_max_voices || (stale && ((n >> 8) & 0xffu) + 1 > stale_max)) return 0;
    n += 1u + (stale ? 0x100u : 0u);
    if (atomic_compare_exchange_weak_explicit(&k->a2_claim, &c, n, memory_order_relaxed, memory_order_relaxed)) return 1;
  }
}

// The first decode call after a subtitle event decides whether this voice speaks the line. It must have opened within [t - a2_pre_ms, t +
// a2_post_ms], be active around t (opened, polled before, or polling within 150 ms of t), be speech-like (300-3400 Hz share), and win one of the
// event's a2_max_voices claims. Silent voices stay undecided. A stale voice (opened more than KID_A2_FRESH_NS before t) also stays undecided until t
// + KID_A2_GRACE_NS, so the voices opened with the line claim first.
static void kid_a2_poll(KidMode *k, KidVoice *v, const float *pf, const int16_t *pi, uint32_t frames, uint64_t now_rt) {
  const uint64_t prev_poll = v->last_poll_ns;
  v->last_poll_ns = now_rt;
  uint64_t seq = atomic_load_explicit(&k->a2_seq, memory_order_acquire);
  if (seq == v->a2_seen || (seq & 1)) return;
  uint64_t t = atomic_load_explicit(&k->a2_t, memory_order_relaxed);
  uint64_t dur = atomic_load_explicit(&k->a2_dur, memory_order_relaxed);
  uint32_t nwin = atomic_load_explicit(&k->a2_nwin, memory_order_relaxed);
  uint64_t win[KID_EV_WIN];
  nwin = nwin > KID_EV_WIN ? KID_EV_WIN : nwin;
  for (uint32_t i = 0; i < nwin; i++) win[i] = atomic_load_explicit(&k->a2_win[i], memory_order_relaxed);
  atomic_thread_fence(memory_order_acquire);
  if (atomic_load_explicit(&k->a2_seq, memory_order_relaxed) != seq) return;  // torn; retry on the next call
  uint64_t pre = (uint64_t)k->a2_pre_ms * KID_MS, post = (uint64_t)k->a2_post_ms * KID_MS;
  const int in_win = !(v->open_ns + pre < t || v->open_ns > t + post);
  uint64_t now = v->open_ns + kid_samp_to_ns(v->nsamp, v->rate), end = t + dur;
  const int stale = v->open_ns + KID_A2_FRESH_NS < t && !KID_NEG(KID_NEG_NO_FRESH);
  const char *what;
  int extend = 0, take = 0;
  float ms = 0.0f, ratio = 0.0f;
  if (v->w) what = "a1";  // A1 entry wins
  else if (!in_win) what = "out";
  else if (end <= now) what = "done";
  else if (v->a2_until_samp > v->nsamp) what = "match", extend = 1;  // already masking: extend, no new claim
  else {
    const int active = v->open_ns + KID_A2_ACTIVE_NS >= t || (prev_poll && prev_poll + KID_A2_ACTIVE_NS >= t) ||
                       now_rt <= t + KID_A2_ACTIVE_NS || KID_NEG(KID_NEG_NO_ACTIVE);
    ratio = kid_speech_ratio(v, pf, pi, frames, &ms);
    const int speech = ratio >= KID_A2_SPEECH || KID_NEG(KID_NEG_NO_SPEECH) ||
                       (KID_NEG(KID_NEG_OLD_SPEECH) && v->ch == 1 && ratio >= KID_A2_SPEECH_MONO_OLD);
    if (!active) what = "idle";
    else if (ms < KID_A2_SILENT) return;  // undecided: a2_seen stays, the next call looks again
    else if (!speech) what = "sfx";
    else if (stale && now_rt < t + KID_A2_GRACE_NS) return;  // undecided until the fresh voices had their turn
    else if (!kid_a2_claim(k, seq, stale)) what = "cap";
    else what = "match", take = 1;
  }
  v->a2_seen = seq;
  if (k->audio_diag) {  // candidates within 1 s of the window: tune the A2 rule from these
    int64_t d_ms = ((int64_t)v->open_ns - (int64_t)t) / 1000000;
    if (d_ms >= -(int64_t)k->a2_pre_ms - 1000 && d_ms <= (int64_t)k->a2_post_ms + 1000 &&
        atomic_fetch_add_explicit(&k->diag_ev, 1, memory_order_relaxed) < 32 &&
        atomic_fetch_add_explicit(&k->diag_total, 1, memory_order_relaxed) < 20000)
      klog(k, "[KID-A2] ev=%llu codec=%c ch=%u rate=%u delta_ms=%lld played_ms=%llu speech=%.2f %s",
           (unsigned long long)(seq / 2), v->codec ? v->codec : '?', v->ch, v->rate, (long long)d_ms,
           (unsigned long long)(kid_samp_to_ns(v->nsamp, v->rate) / 1000000ull), (double)ratio, what);
  }
  if (!extend && !take) {
    if (what[0] == 'i' || what[0] == 's' || what[0] == 'c') atomic_fetch_add_explicit(&k->st_a2_skip, 1, memory_order_relaxed);
    return;
  }
  if (take) {
    if (!stale) atomic_fetch_add_explicit(&k->st_a2_fresh, 1, memory_order_relaxed);
    if (!k->audio_diag && atomic_fetch_add_explicit(&k->claim_log, 1, memory_order_relaxed) < KID_A2_CLAIM_LOG_MAX)
      klog(k, "[KID-A2] ev=%llu claim codec=%c ch=%u rate=%u delta_ms=%lld played_ms=%llu speech=%.2f %s",
           (unsigned long long)(seq / 2), v->codec ? v->codec : '?', v->ch, v->rate,
           (long long)(((int64_t)v->open_ns - (int64_t)t) / 1000000),
           (unsigned long long)(kid_samp_to_ns(v->nsamp, v->rate) / 1000000ull), (double)ratio, stale ? "stale" : "fresh");
  }
  // The event's windows in this voice's samples (from the claim on: never retroactive). A new claim starts a fresh list; an extension drops expired
  // windows and merges the new ones in.
  int64_t ws[KID_VOICE_WIN], we[KID_VOICE_WIN];
  uint32_t n = 0;
  if (extend)
    for (uint32_t i = 0; i < v->a2_nwin && i < KID_VOICE_WIN; i++)
      if (v->a2_we[i] > v->nsamp) ws[n] = (int64_t)v->a2_ws[i], we[n++] = (int64_t)v->a2_we[i];
  for (uint32_t i = 0; i < nwin; i++) {
    const int64_t lo_ns = (int64_t)(int32_t)(uint32_t)win[i] * (int64_t)KID_MS;
    const uint64_t a = lo_ns < 0 ? t - (uint64_t)-lo_ns : t + (uint64_t)lo_ns, b = t + (win[i] >> 32) * KID_MS;
    if (b <= now) continue;
    const uint64_t s0 = a <= now ? v->nsamp : v->nsamp + (a - now) * v->rate / 1000000000ull;
    const uint64_t s1 = v->nsamp + ((b - now) * v->rate + 999999999ull) / 1000000000ull;
    if (s1 > s0) kid_win_add(ws, we, &n, KID_VOICE_WIN, (int64_t)s0, (int64_t)s1);
  }
  v->a2_nwin = n;
  for (uint32_t i = 0; i < n; i++) v->a2_ws[i] = (uint64_t)ws[i], v->a2_we[i] = (uint64_t)we[i];
  v->a2_from_samp = n ? v->a2_ws[0] : v->nsamp;
  v->a2_until_samp = n ? v->a2_we[n - 1] : v->nsamp;
  atomic_fetch_add_explicit(&k->st_a2, 1, memory_order_relaxed);
}

// Capture (codec side never blocks: atomic slot states, writer signalled without the lock + timed waits)

static void kid_cap_free_slot(KidCapSlot *s) {
  free(s->buf);
  s->buf = NULL;
  s->owner = NULL;
  s->frames = 0;
  atomic_store_explicit(&s->state, CAP_FREE, memory_order_release);
}

static void kid_cap_submit(KidMode *k, KidVoice *v) {
  if (!v->cap_on) return;
  v->cap_on = 0;
  if (v->cap_slot >= KID_CAP_SLOTS) return;
  KidCapSlot *s = &k->slots[v->cap_slot];
  if (atomic_load_explicit(&s->state, memory_order_acquire) != CAP_FILLING || s->owner != v) return;
  s->owner = NULL;
  if (!s->frames) {
    kid_cap_free_slot(s);
    return;
  }
  s->seq = atomic_fetch_add_explicit(&k->cap_seq, 1, memory_order_relaxed);
  atomic_store_explicit(&s->state, CAP_READY, memory_order_release);
  pthread_cond_signal(&k->cap_cv);
}

static void kid_cap_begin(KidMode *k, KidVoice *v, uint8_t codec) {
  if (!k->cap_enabled || atomic_load_explicit(&k->cap_stopped, memory_order_relaxed) || !v->rate || !v->ch) return;
  for (int i = 0; i < KID_CAP_SLOTS; i++)
    if (atomic_load_explicit(&k->slots[i].state, memory_order_acquire) != CAP_FREE &&
        atomic_load_explicit(&k->slots[i].key, memory_order_relaxed) == v->key)
      return;  // already queued or being captured
  char path[1100];
  snprintf(path, sizeof path, "%s/%016llx.wav", k->cap_dir, (unsigned long long)v->key);
  if (access(path, F_OK) == 0) return;
  KidCapSlot *s = NULL;
  int idx = 0;
  for (; idx < KID_CAP_SLOTS; idx++) {
    int exp = CAP_FREE;
    if (atomic_compare_exchange_strong_explicit(&k->slots[idx].state, &exp, CAP_FILLING, memory_order_acq_rel,
                                                memory_order_relaxed)) {
      s = &k->slots[idx];
      break;
    }
  }
  if (!s) {
    atomic_fetch_add_explicit(&k->st_drops, 1, memory_order_relaxed);
    return;
  }
  s->cap_frames = (uint64_t)KID_CAP_SECONDS * v->rate;
  s->buf = calloc((size_t)(s->cap_frames * v->ch), sizeof(float));
  if (!s->buf) {
    kid_cap_free_slot(s);
    atomic_fetch_add_explicit(&k->st_drops, 1, memory_order_relaxed);
    return;
  }
  atomic_store_explicit(&s->key, v->key, memory_order_relaxed);
  s->frames = 0;
  s->rate = v->rate;
  s->ch = v->ch;
  s->codec = codec;
  s->first_seen = (int64_t)time(NULL);
  s->owner = v;
  v->cap_on = 1;
  v->cap_slot = (uint32_t)idx;
}

static void kid_cap_append(KidMode *k, KidVoice *v, const float *pf, const int16_t *pi, uint32_t frames) {
  KidCapSlot *s = &k->slots[v->cap_slot];
  if (s->frames + frames > s->cap_frames) {  // longer than 120 s (typically music): drop
    kid_cap_free_slot(s);
    v->cap_on = 0;
    atomic_fetch_add_explicit(&k->st_drops, 1, memory_order_relaxed);
    return;
  }
  float *dst = s->buf + s->frames * s->ch;
  size_t ns = (size_t)frames * v->ch;
  if (pf) memcpy(dst, pf, ns * sizeof(float));
  else
    for (size_t i = 0; i < ns; i++) dst[i] = (float)pi[i] * (1.0f / 32768.0f);
  s->frames += frames;
}

static void wr16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8); }
static void wr32(uint8_t *p, uint32_t v) { wr16(p, v), wr16(p + 2, v >> 16); }

static int kid_cap_write_wav(const char *path, const KidCapSlot *s) {
  FILE *f = fopen(path, "wb");
  if (!f) return 0;
  uint64_t data = s->frames * s->ch * 2;
  uint8_t h[44];
  memcpy(h, "RIFF", 4);
  wr32(h + 4, (uint32_t)(36 + data));
  memcpy(h + 8, "WAVEfmt ", 8);
  wr32(h + 16, 16);
  wr16(h + 20, 1);
  wr16(h + 22, s->ch);
  wr32(h + 24, s->rate);
  wr32(h + 28, s->rate * s->ch * 2);
  wr16(h + 32, s->ch * 2);
  wr16(h + 34, 16);
  memcpy(h + 36, "data", 4);
  wr32(h + 40, (uint32_t)data);
  int ok = fwrite(h, 1, 44, f) == 44;
  uint8_t out[8192];
  uint64_t total = s->frames * s->ch;
  for (uint64_t i = 0; ok && i < total;) {
    size_t m = 0;
    for (; m < sizeof out / 2 && i < total; m++, i++) {
      float x = s->buf[i] * 32768.0f;
      long q = lrintf(x > 32767.0f ? 32767.0f : x < -32768.0f ? -32768.0f : x);
      wr16(out + 2 * m, (uint32_t)(uint16_t)(int16_t)q);
    }
    ok = fwrite(out, 2, m, f) == m;
  }
  if (fclose(f) != 0) ok = 0;
  return ok;
}

static void kid_cap_write(KidMode *k, KidCapSlot *s) {
  if (atomic_load_explicit(&k->cap_stopped, memory_order_relaxed)) {
    atomic_fetch_add_explicit(&k->st_drops, 1, memory_order_relaxed);
    return;
  }
  uint64_t bytes = 44 + s->frames * s->ch * 2;
  if (k->cap_written + bytes > k->cap_max_bytes) {
    atomic_store_explicit(&k->cap_stopped, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&k->st_drops, 1, memory_order_relaxed);
    klog(k, "[KID] capture: %.1f GB cap reached, capture stopped", (double)k->cap_max_bytes / 1073741824.0);
    return;
  }
  unsigned long long key = (unsigned long long)atomic_load_explicit(&s->key, memory_order_relaxed);
  char path[1100], tmp[1120], idx[1100];
  snprintf(path, sizeof path, "%s/%016llx.wav", k->cap_dir, key);
  snprintf(tmp, sizeof tmp, "%s/.%016llx.wav.tmp", k->cap_dir, key);
  snprintf(idx, sizeof idx, "%s/index.tsv", k->cap_dir);
  if (access(path, F_OK) == 0) return;
  if (!kid_cap_write_wav(tmp, s) || rename(tmp, path) != 0) {
    unlink(tmp);
    atomic_fetch_add_explicit(&k->st_drops, 1, memory_order_relaxed);
    klog(k, "[KID] capture: writing %s failed (%s)", path, strerror(errno));
    return;
  }
  FILE *ix = fopen(idx, "a");
  if (ix) {
    char codec = (s->codec >= 0x21 && s->codec < 0x7f) ? (char)s->codec : '?';
    fprintf(ix, "%016llx\t%c\t%u\t%u\t%llu\t%lld\n", key, codec, s->rate, s->ch, (unsigned long long)s->frames,
            (long long)s->first_seen);
    if (fclose(ix) != 0) klog(k, "[KID] capture: appending %s failed", idx);
  } else {
    klog(k, "[KID] capture: cannot open %s (%s)", idx, strerror(errno));
  }
  k->cap_written += bytes;
  atomic_fetch_add_explicit(&k->st_cap, 1, memory_order_relaxed);
}

static void *kid_cap_writer(void *arg) {
  KidMode *k = arg;
  for (;;) {
    int stop = atomic_load_explicit(&k->cap_stop, memory_order_acquire);
    KidCapSlot *best = NULL;
    for (int i = 0; i < KID_CAP_SLOTS; i++) {
      KidCapSlot *s = &k->slots[i];
      if (atomic_load_explicit(&s->state, memory_order_acquire) == CAP_READY && (!best || s->seq < best->seq))
        best = s;
    }
    if (!best) {
      if (stop) break;
      struct timespec ts;
      clock_gettime(CLOCK_REALTIME, &ts);
      ts.tv_nsec += 50000000;
      if (ts.tv_nsec >= 1000000000) ts.tv_sec++, ts.tv_nsec -= 1000000000;
      pthread_mutex_lock(&k->cap_mu);
      if (!atomic_load_explicit(&k->cap_stop, memory_order_acquire)) pthread_cond_timedwait(&k->cap_cv, &k->cap_mu, &ts);
      pthread_mutex_unlock(&k->cap_mu);
      continue;
    }
    atomic_store_explicit(&best->state, CAP_WRITING, memory_order_relaxed);
    kid_cap_write(k, best);
    kid_cap_free_slot(best);
  }
  return NULL;
}

static void kid_cap_init(KidMode *k, const char *dir, double max_gb) {
  size_t dl = strlen(dir);
  if (dl >= sizeof k->cap_dir - 32) {
    klog(k, "[KID] capture: directory path too long, capture off");
    return;
  }
  memcpy(k->cap_dir, dir, dl + 1);
  while (dl > 1 && k->cap_dir[dl - 1] == '/') k->cap_dir[--dl] = 0;
  struct stat st;
  if (mkdir(k->cap_dir, 0755) != 0 && errno != EEXIST) {
    klog(k, "[KID] capture: cannot create %s (%s), capture off", k->cap_dir, strerror(errno));
    return;
  }
  if (stat(k->cap_dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
    klog(k, "[KID] capture: %s is not a directory, capture off", k->cap_dir);
    return;
  }
  double gb = 20.0;
  if (max_gb != 0.0) {
    if (!(max_gb > 0) || max_gb > 1e6) klog(k, "[KID] capture cap %g GB invalid, using 20", max_gb);
    else gb = max_gb;
  }
  k->cap_max_bytes = (uint64_t)(gb * 1073741824.0);
  if (pthread_mutex_init(&k->cap_mu, NULL) != 0) return;
  if (pthread_cond_init(&k->cap_cv, NULL) != 0) {
    pthread_mutex_destroy(&k->cap_mu);
    return;
  }
  if (pthread_create(&k->writer, NULL, kid_cap_writer, k) != 0) {
    klog(k, "[KID] capture: cannot start the writer thread, capture off");
    pthread_cond_destroy(&k->cap_cv);
    pthread_mutex_destroy(&k->cap_mu);
    return;
  }
  k->writer_started = 1;
  k->cap_enabled = 1;
  klog(k, "[KID] capture: %s (cap %.1f GB)", k->cap_dir, gb);
}

// Voices and the audio envelope

void kid_voice_open(KidMode *k, KidVoice *v, uint32_t rate, uint32_t ch, uint64_t now_ns) {
  if (!v) return;
  if (k && v->cap_on) kid_cap_submit(k, v);
  memset(v, 0, sizeof *v);
  v->rate = rate;
  v->ch = ch;
  v->open_ns = now_ns;
  if (rate) {  // RBJ band-pass (0 dB peak) at sqrt(300 * 3400) Hz, Q = f0 / 3100 Hz
    const double f0 = 1009.95, q = f0 / 3100.0, w0 = 2.0 * 3.14159265358979323846 * f0 / (double)rate;
    const double al = sin(w0) / (2.0 * q), a0 = 1.0 + al;
    v->bp_b0 = (float)(al / a0);
    v->bp_a1 = (float)(-2.0 * cos(w0) / a0);
    v->bp_a2 = (float)((1.0 - al) / a0);
  }
}

void kid_voice_key(KidMode *k, KidVoice *v, uint8_t codec, const void *first_pkt, size_t n) {
  if (!v) return;
  if (k && v->cap_on) kid_cap_submit(k, v);
  v->key = kid_clip_key(codec, v->ch, v->rate, first_pkt, n);
  v->keyed = 1;
  v->codec = codec;
  v->w = NULL;
  v->nw = v->wi = 0;
  if (!k) return;
  atomic_fetch_add_explicit(&k->st_keys, 1, memory_order_relaxed);
  const KidEntry *e = kid_find_entry(k, v->key);
  if (e) {
    atomic_fetch_add_explicit(&k->st_a1, 1, memory_order_relaxed);
    if (!(e->flags & KID_FLAG_AMBIG) || k->audio == KID_AUDIO_MUTE) {
      v->w = k->wins + e->first;
      v->nw = e->n;
    }
  }
  kid_cap_begin(k, v, codec);
}

static inline uint64_t kid_win_s(const KidMode *k, const KidVoice *v, uint32_t j) {
  uint32_t ms = v->w[j].start_ms;
  ms = ms > k->pad_ms ? ms - k->pad_ms : 0;
  return (uint64_t)ms * v->rate / 1000;
}
static inline uint64_t kid_win_e(const KidMode *k, const KidVoice *v, uint32_t j) {
  return ((uint64_t)v->w[j].end_ms + k->pad_ms) * v->rate / 1000;
}
static inline float kid_rc(float x) { return 0.5f - 0.5f * cosf(KID_PI * x); }
// Mask amount for p in [s, e): 1 inside, raised-cosine ramps of `ramp` samples at both edges (inside), 0 outside.
static float kid_env(uint64_t p, uint64_t s, uint64_t e, uint64_t ramp) {
  if (p < s || p >= e) return 0.0f;
  float m = 1.0f;
  uint64_t d1 = p - s, d2 = e - p;
  if (d1 < ramp) m = kid_rc((float)d1 / (float)ramp);
  if (d2 < ramp) {
    float m2 = kid_rc((float)d2 / (float)ramp);
    if (m2 < m) m = m2;
  }
  return m;
}

static inline float kid_get(const float *pf, const int16_t *pi, size_t i) {
  return pf ? pf[i] : (float)pi[i] * (1.0f / 32768.0f);
}
static inline void kid_put(float *pf, int16_t *pi, size_t i, float y) {
  if (pf) {
    pf[i] = y;
  } else {
    float q = y * 32768.0f;
    q = q > 32767.0f ? 32767.0f : q < -32768.0f ? -32768.0f : q;
    pi[i] = (int16_t)lrintf(q);
  }
}

static void kid_process(KidMode *k, KidVoice *v, float *pf, int16_t *pi, uint32_t frames) {
  if (!k || !v || !frames || !v->rate || !v->ch) return;
  const uint32_t ch = v->ch;
  if (v->cap_on) kid_cap_append(k, v, pf, pi, frames);
  if (k->audio == KID_AUDIO_OFF) {
    v->nsamp += frames;
    return;
  }
  kid_a2_poll(k, v, pf, pi, frames, kid_clock(k));
  const uint64_t p0 = v->nsamp, p1 = p0 + frames;
  while (v->wi < v->nw && kid_win_e(k, v, v->wi) <= p0) v->wi++;
  const int a1 = v->wi < v->nw && kid_win_s(k, v, v->wi) < p1;
  const int a2 = v->a2_until_samp > p0;
  const float alpha = 1.0f - expf(-1.0f / (0.05f * (float)v->rate)), inv = 1.0f / (float)ch;
  if (!a1 && !a2) {  // fast path: nothing to mask in this call
    for (uint32_t i = 0; i < frames; i++) {
      float e = 0.0f, sum = 0.0f;
      for (uint32_t c = 0; c < ch; c++) {
        float x = kid_get(pf, pi, (size_t)i * ch + c);
        e += x * x;
        sum += x;
      }
      v->rms += alpha * (e * inv - v->rms);
      const float mean = sum * inv, y = kid_bp_step(v, mean);
      v->dmx_rms += alpha * (mean * mean - v->dmx_rms);
      v->speech_rms += alpha * (y * y - v->speech_rms);
    }
    v->warm += frames;
    v->nsamp = p1;
    return;
  }
  // With the final-mix filter live, per-voice A2 only mutes (the mix adds the one bleep tone, never stacked).
  const int a2_tone = !atomic_load_explicit(&k->mix_live, memory_order_relaxed);
  const uint64_t ramp = (uint64_t)k->ramp_ms * v->rate / 1000;
  const float dph = 2.0f * KID_PI * 1000.0f / (float)v->rate;
  for (uint32_t i = 0; i < frames; i++) {
    const uint64_t p = p0 + i;
    const size_t base = (size_t)i * ch;
    while (v->wi < v->nw && kid_win_e(k, v, v->wi) <= p) v->wi++;
    float m1 = 0.0f;
    for (uint32_t j = v->wi; j < v->nw; j++) {
      uint64_t s = kid_win_s(k, v, j);
      if (s > p) break;
      float m = kid_env(p, s, kid_win_e(k, v, j), ramp);
      if (m > m1) m1 = m;
    }
    float m2 = 0.0f;  // max over the A2 windows (the gaps between words stay untouched)
    if (v->a2_until_samp > p)
      for (uint32_t j = 0; j < v->a2_nwin; j++) {
        const float m = kid_env(p, v->a2_ws[j], v->a2_we[j], ramp);
        if (m > m2) m2 = m;
      }
    if (m1 == 0.0f && m2 == 0.0f) {
      float e = 0.0f, sum = 0.0f;
      for (uint32_t c = 0; c < ch; c++) {
        float x = kid_get(pf, pi, base + c);
        e += x * x;
        sum += x;
      }
      v->rms += alpha * (e * inv - v->rms);
      const float mean = sum * inv, y = kid_bp_step(v, mean);
      v->dmx_rms += alpha * (mean * mean - v->dmx_rms);
      v->speech_rms += alpha * (y * y - v->speech_rms);
      v->warm++;
      continue;
    }
    const float m = m1 > m2 ? m1 : m2;  // A1 and A2 share the envelope and follow the audio mode
    if (k->audio == KID_AUDIO_MUTE) {
      float g = 1.0f - m;
      for (uint32_t c = 0; c < ch; c++) kid_put(pf, pi, base + c, kid_get(pf, pi, base + c) * g);
    } else {
      float a = 0.7f * sqrtf(v->rms > 0.0f ? v->rms : 0.0f);  // rms is frozen while masked
      a = a < 0.02f ? 0.02f : a > 0.25f ? 0.25f : a;
      float b = (a2_tone ? m : m1) * a * sinf(v->phase), g = 1.0f - m;
      for (uint32_t c = 0; c < ch; c++) kid_put(pf, pi, base + c, kid_get(pf, pi, base + c) * g + b);
      v->phase += dph;
      if (v->phase >= 2.0f * KID_PI) v->phase -= 2.0f * KID_PI;
    }
  }
  v->nsamp = p1;
}

void kid_mode_audio_process_i16(KidMode *k, KidVoice *v, int16_t *pcm, uint32_t frames) {
  if (pcm) kid_process(k, v, NULL, pcm, frames);
}
void kid_mode_audio_process_f32(KidMode *k, KidVoice *v, float *pcm, uint32_t frames) {
  if (pcm) kid_process(k, v, pcm, NULL, frames);
}

// Final-mix filter: delay line + retroactive speech-band duck (mix caller's thread; events via a2_mu)

static KidBq kid_bq_butter(int hp, double fc, double q, double rate) {  // RBJ low-/high-pass
  const double w0 = 2.0 * 3.14159265358979323846 * fc / rate, cw = cos(w0), al = sin(w0) / (2.0 * q), a0 = 1.0 + al;
  KidBq b;
  b.b0 = (hp ? (1.0 + cw) : (1.0 - cw)) / 2.0 / a0;
  b.b1 = (hp ? -(1.0 + cw) : (1.0 - cw)) / a0;
  b.b2 = b.b0;
  b.a1 = -2.0 * cw / a0;
  b.a2 = (1.0 - al) / a0;
  return b;
}

static inline double kid_bq_run(const KidBq *b, double *z, double x) {
  double y = b->b0 * x + z[0];
  z[0] = b->b1 * x - b->a1 * y + z[1];
  z[1] = b->b2 * x - b->a2 * y;
  return y;
}

// (Re)starts the line for ch x rate: silence in the delay, no windows, cold filters. Pending events are dropped.
static void kid_mix_start(KidMode *k, uint32_t ch, uint32_t rate) {
  free(k->mix_buf);
  k->mix_buf = NULL;
  k->mix_ch = ch;
  k->mix_rate = rate;
  k->mix_dn = (uint32_t)((uint64_t)k->mix_delay_ms * rate / 1000u);
  if (k->mix_dn && !(k->mix_buf = calloc((size_t)k->mix_dn * ch, sizeof(float)))) {
    klog(k, "[KID] mix: delay line allocation failed, ducking live audio only");
    k->mix_dn = 0;
  }
  k->mix_pos = 0;
  k->mix_n = 0;
  k->mix_nwin = 0;
  k->mix_phase = 0.0f;
  k->mix_tone_age = 0;
  k->mix_ev_r = atomic_load_explicit(&k->mix_ev_w, memory_order_acquire);
  memset(k->mix_z, 0, sizeof k->mix_z);
  static const double qs[KID_MIX_SECT] = {0.51763809020504, 0.70710678118655, 1.93185165257814};  // Butterworth n=6
  const double lo = KID_NEG(KID_NEG_OLD_BAND) ? 250.0 : KID_MIX_LO_HZ, hi_hz = KID_NEG(KID_NEG_OLD_BAND) ? 3800.0 : KID_MIX_HI_HZ;
  double hi = hi_hz < 0.45 * rate ? hi_hz : 0.45 * rate;
  for (int i = 0; i < KID_MIX_SECT; i++) {
    k->mix_lp[i] = kid_bq_butter(0, lo, qs[i], (double)rate);
    k->mix_hp[i] = kid_bq_butter(1, hi, qs[i], (double)rate);
  }
}

// Adds [s0, s1) to the sorted window list, merging overlaps. When full, the two closest neighbours merge first
// (the gap between them is ducked too: coverage only ever grows).
static void kid_mix_add_win(KidMode *k, int64_t s0, int64_t s1, int64_t ramp) {
  KidMixWin *w = k->mix_win;
  uint32_t n = k->mix_nwin, i = 0;
  if (n == KID_MIX_WIN) {
    uint32_t j = 0;
    for (uint32_t q = 1; q + 1 < n; q++)
      if (w[q + 1].s0 - w[q].s1 < w[j + 1].s0 - w[j].s1) j = q;
    if (w[j + 1].s1 > w[j].s1) w[j].s1 = w[j + 1].s1;
    memmove(w + j + 1, w + j + 2, (n - j - 2) * sizeof *w);
    n--;
  }
  while (i < n && w[i].s0 < s0) i++;
  memmove(w + i + 1, w + i, (n - i) * sizeof *w);
  w[i] = (KidMixWin){s0, s1};
  n++;
  uint32_t o = 0;  // merge windows whose ramps would touch
  for (uint32_t j = 1; j < n; j++) {
    if (w[j].s0 <= w[o].s1 + 2 * ramp) {
      if (w[j].s1 > w[o].s1) w[o].s1 = w[j].s1;
    } else {
      w[++o] = w[j];
    }
  }
  k->mix_nwin = o + 1;
}

// Turns queued subtitle events into windows. Frame n0 (the first of this call) is at now_ns; output frames before
// n0 - dn are gone, so a window starts no earlier than that plus one ramp.
static void kid_mix_take_events(KidMode *k, int64_t n0, uint64_t now_ns, int64_t ramp) {
  uint64_t w = atomic_load_explicit(&k->mix_ev_w, memory_order_acquire);
  if (w == k->mix_ev_r) return;
  KidMixEv ev[KID_MIX_EV];
  uint32_t n = 0;
  pthread_mutex_lock(&k->a2_mu);
  w = atomic_load_explicit(&k->mix_ev_w, memory_order_relaxed);
  if (w - k->mix_ev_r > KID_MIX_EV) k->mix_ev_r = w - KID_MIX_EV;
  for (; k->mix_ev_r < w; k->mix_ev_r++) ev[n++] = k->mix_ev[k->mix_ev_r % KID_MIX_EV];
  pthread_mutex_unlock(&k->a2_mu);
  const int64_t rate = k->mix_rate, first_out = n0 - (int64_t)k->mix_dn + ramp;
  for (uint32_t i = 0; i < n; i++) {
    int added = 0;
    for (uint32_t j = 0; j < ev[i].nwin && j < KID_EV_WIN; j++) {  // one window per masked word
      int64_t lo = (int64_t)ev[i].lo_ms[j] * (int64_t)KID_MS, hi = (int64_t)ev[i].hi_ms[j] * (int64_t)KID_MS;
      if (KID_NEG(KID_NEG_NO_PRE) && lo < 0) lo = 0;
      int64_t a = (int64_t)(ev[i].t - now_ns) + lo, b = (int64_t)(ev[i].t - now_ns) + hi;
      int64_t s0 = n0 + (a >= 0 ? a * rate / 1000000000 : -((-a * rate + 999999999) / 1000000000));
      int64_t s1 = n0 + (b >= 0 ? (b * rate + 999999999) / 1000000000 : -(-b * rate / 1000000000));
      if (s0 < first_out) s0 = first_out;
      if (s1 <= s0) continue;
      kid_mix_add_win(k, s0, s1, ramp);
      added = 1;
    }
    if (added) atomic_fetch_add_explicit(&k->st_mix_win, 1, memory_order_relaxed);
  }
}

// Duck amount at output frame o: 1 inside a window, raised-cosine ramps of `ramp` frames outside both edges.
static float kid_mix_amount(const KidMode *k, int64_t o, int64_t ramp) {
  float m = 0.0f;
  for (uint32_t j = 0; j < k->mix_nwin; j++) {
    const KidMixWin *w = &k->mix_win[j];
    if (o < w->s0 - ramp) break;
    if (o >= w->s1 + ramp) continue;
    float x = o < w->s0 ? kid_rc((float)(o - (w->s0 - ramp)) / (float)ramp)
              : o >= w->s1 ? kid_rc((float)(w->s1 + ramp - o) / (float)ramp) : 1.0f;
    if (x > m) m = x;
  }
  return m;
}

void kid_mode_mix_reset(KidMode *k) {
  if (!k || !k->mix_rate) return;
  kid_mix_start(k, k->mix_ch, k->mix_rate);
}

void kid_mode_mix_process(KidMode *k, float *pcm, uint32_t frames, uint32_t ch, uint32_t rate, uint64_t now_ns) {
  if (!k || !pcm || !frames) return;
  if (k->audio == KID_AUDIO_OFF) { k->mix_ch = 0; return; }  // what lies in the delay line is old when it is turned on again
  if (!ch || ch > KID_MIX_CH || !rate) return;
  if (ch != k->mix_ch || rate != k->mix_rate) kid_mix_start(k, ch, rate);
  if (!atomic_load_explicit(&k->mix_live, memory_order_relaxed)) atomic_store_explicit(&k->mix_live, 1, memory_order_relaxed);
  const int64_t ramp = KID_NEG(KID_NEG_NO_RAMP) ? 1 : (int64_t)((uint64_t)k->mix_ramp_ms * rate / 1000u) + 1;
  const int64_t n0 = k->mix_n, dn = k->mix_dn;
  kid_mix_take_events(k, n0, now_ns, ramp);
  const int64_t o0 = n0 - dn;
  while (k->mix_nwin && k->mix_win[0].s1 + ramp <= o0) {  // windows fully emitted
    memmove(k->mix_win, k->mix_win + 1, (k->mix_nwin - 1) * sizeof *k->mix_win);
    k->mix_nwin--;
  }
  const int bleep = k->audio == KID_AUDIO_BLEEP, band = !KID_NEG(KID_NEG_NO_BAND);
  const float dph = 2.0f * KID_PI * 1000.0f / (float)rate;
  const uint32_t hold = (uint32_t)((uint64_t)KID_MIX_TONE_HOLD_MS * rate / 1000u);
  const float ease = (float)((uint64_t)KID_MIX_TONE_EASE_MS * rate / 1000u);
  uint64_t ducked = 0;
  for (uint32_t i = 0; i < frames; i++) {
    float *f = pcm + (size_t)i * ch;
    if (dn) {  // swap the frame with the one dn frames older
      float *d = k->mix_buf + (size_t)k->mix_pos * ch;
      for (uint32_t c = 0; c < ch; c++) {
        float t = d[c];
        d[c] = f[c];
        f[c] = t;
      }
      if (++k->mix_pos == (uint32_t)dn) k->mix_pos = 0;
    }
    const int64_t o = o0 + (int64_t)i;
    const float m = (o >= 0 && k->mix_nwin) ? kid_mix_amount(k, o, ramp) : 0.0f;
    if (m > 0.0f) ducked++;
    if (bleep && band) {
      // The tone eases from full level to KID_MIX_TONE_FLOOR after hold frames of one continuous duck.
      float tg = 1.0f;
      if (m > 0.0f) {
        if (k->mix_tone_age < UINT32_MAX) k->mix_tone_age++;
        if (k->mix_tone_age > hold && !KID_NEG(KID_NEG_TONE_FLAT)) {
          const float x = (float)(k->mix_tone_age - hold) / ease;
          tg = x >= 1.0f ? KID_MIX_TONE_FLOOR : 1.0f - (1.0f - KID_MIX_TONE_FLOOR) * kid_rc(x);
        }
      } else {
        k->mix_tone_age = 0;
      }
      const float tone = m > 0.0f && k->mix_tone > 0.0f ? m * tg * k->mix_tone * sinf(k->mix_phase) : 0.0f;
      for (uint32_t c = 0; c < ch; c++) {  // the filters run always so they are settled when a window opens
        double x = isfinite(f[c]) ? (double)f[c] : 0.0, lo = x, hi = x;
        double(*z)[2] = k->mix_z[c];
        for (int s = 0; s < KID_MIX_SECT; s++) lo = kid_bq_run(&k->mix_lp[s], z[s], lo);
        for (int s = 0; s < KID_MIX_SECT; s++) hi = kid_bq_run(&k->mix_hp[s], z[KID_MIX_SECT + s], hi);
        if (m > 0.0f) {
          float y = (float)(x + (double)m * (lo + hi - x)) + tone;
          f[c] = y > 1.0f ? 1.0f : y < -1.0f ? -1.0f : y;
        }
      }
      if (m > 0.0f) {
        k->mix_phase += dph;
        if (k->mix_phase >= 2.0f * KID_PI) k->mix_phase -= 2.0f * KID_PI;
      }
    } else if (!bleep && m > 0.0f) {
      const float g = 1.0f - m * (1.0f - KID_MIX_MUTE_G);
      for (uint32_t c = 0; c < ch; c++) f[c] = isfinite(f[c]) ? f[c] * g : 0.0f;
    }
  }
  k->mix_n = n0 + frames;
  atomic_fetch_add_explicit(&k->st_mix_frames, frames, memory_order_relaxed);
  if (ducked) atomic_fetch_add_explicit(&k->st_mix_ducked_us, ducked * 1000000u / rate, memory_order_relaxed);
}

// Lifetime and stats

KidMode *kid_mode_create(const KidConfig *cfg_in) {
  KidConfig def;
  if (!cfg_in) {
    kid_config_init(&def);
    cfg_in = &def;
  }
  KidMode *k = calloc(1, sizeof *k);
  if (!k) return NULL;
  static _Atomic uint64_t next_id;
  k->id = atomic_fetch_add_explicit(&next_id, 1, memory_order_relaxed) + 1;
  k->log = cfg_in->log;
  k->log_ctx = cfg_in->log_ctx;
  k->audio = cfg_in->audio;
  if (k->audio < KID_AUDIO_OFF || k->audio > KID_AUDIO_MUTE) {
    klog(k, "[KID] audio mode %d invalid, using bleep", k->audio);
    k->audio = KID_AUDIO_BLEEP;
  }
  k->mask_style = cfg_in->mask_style ? 1 : 0;
  k->audio_diag = cfg_in->audio_diag ? 1 : 0;
  k->a2_pre_ms = cfg_in->a2_pre_ms;
  k->a2_post_ms = cfg_in->a2_post_ms;
  k->a2_max_voices = cfg_in->a2_max_voices ? cfg_in->a2_max_voices : 2;
  if (k->a2_max_voices > 255) k->a2_max_voices = 255;
  k->now_fn = cfg_in->now_ns;
  k->now_ctx = cfg_in->now_ctx;
  k->mix_delay_ms = cfg_in->mix_delay_ms > 1500 ? 1500 : cfg_in->mix_delay_ms;
  k->mix_pre_ms = cfg_in->mix_pre_ms > k->mix_delay_ms ? k->mix_delay_ms : cfg_in->mix_pre_ms;
  k->mix_ramp_ms = cfg_in->mix_ramp_ms ? cfg_in->mix_ramp_ms : 8;
  k->mix_tone = !(cfg_in->mix_tone > 0.0f) ? 0.0f : cfg_in->mix_tone < 0.015f ? 0.015f : cfg_in->mix_tone > 0.08f ? 0.08f : cfg_in->mix_tone;
  k->pad_ms = cfg_in->pad_ms;
  k->ramp_ms = cfg_in->ramp_ms;
  if (pthread_mutex_init(&k->a2_mu, NULL) != 0) {
    free(k);
    return NULL;
  }
  if (!kid_build_words(k, cfg_in->words_path)) {
    kid_mode_destroy(k);
    return NULL;
  }
  if (cfg_in->bleeps_path && *cfg_in->bleeps_path) kid_load_bleeps(k, cfg_in->bleeps_path);
  if (cfg_in->capture_dir && *cfg_in->capture_dir) kid_cap_init(k, cfg_in->capture_dir, cfg_in->capture_max_gb);
  return k;
}

void kid_mode_set_audio(KidMode *k, int audio) {
  if (k && audio >= KID_AUDIO_OFF && audio <= KID_AUDIO_MUTE) k->audio = audio;
}

void kid_mode_destroy(KidMode *k) {
  if (!k) return;
  if (k->writer_started) {
    for (int i = 0; i < KID_CAP_SLOTS; i++) {  // codec threads are gone: hand every filling clip to the writer
      KidCapSlot *s = &k->slots[i];
      if (atomic_load_explicit(&s->state, memory_order_acquire) != CAP_FILLING) continue;
      if (!s->frames) {
        kid_cap_free_slot(s);
        continue;
      }
      s->owner = NULL;
      s->seq = atomic_fetch_add_explicit(&k->cap_seq, 1, memory_order_relaxed);
      atomic_store_explicit(&s->state, CAP_READY, memory_order_release);
    }
    pthread_mutex_lock(&k->cap_mu);
    atomic_store_explicit(&k->cap_stop, 1, memory_order_release);
    pthread_cond_broadcast(&k->cap_cv);
    pthread_mutex_unlock(&k->cap_mu);
    pthread_join(k->writer, NULL);
    pthread_cond_destroy(&k->cap_cv);
    pthread_mutex_destroy(&k->cap_mu);
  }
  for (int i = 0; i < KID_CAP_SLOTS; i++) free(k->slots[i].buf);
  free(k->mix_buf);
  free(k->allow.v);
  free(k->exact.v);
  free(k->prefix.v);
  free(k->infix.v);
  free(k->mild.v);
  free(k->ents);
  free(k->wins);
  pthread_mutex_destroy(&k->a2_mu);
  free(k);
}

void kid_mode_stats(const KidMode *k, KidStats *out) {
  if (!out) return;
  memset(out, 0, sizeof *out);
  if (!k) return;
  KidMode *m = (KidMode *)(uintptr_t)k;  // atomics are read-only here
  out->keys = atomic_load_explicit(&m->st_keys, memory_order_relaxed);
  out->a1_hits = atomic_load_explicit(&m->st_a1, memory_order_relaxed);
  out->a2 = atomic_load_explicit(&m->st_a2, memory_order_relaxed);
  out->cap = atomic_load_explicit(&m->st_cap, memory_order_relaxed);
  out->drops = atomic_load_explicit(&m->st_drops, memory_order_relaxed);
  out->a1_entries = k->n_ents;
  out->a2_events = atomic_load_explicit(&m->st_a2_ev, memory_order_relaxed);
  out->lines = atomic_load_explicit(&m->st_lines, memory_order_relaxed);
  out->masked_lines = atomic_load_explicit(&m->st_mlines, memory_order_relaxed);
  out->masked_words = atomic_load_explicit(&m->st_mwords, memory_order_relaxed);
  out->mix_delay_ms = k->mix_delay_ms;
  out->mix_windows = atomic_load_explicit(&m->st_mix_win, memory_order_relaxed);
  out->mix_frames = atomic_load_explicit(&m->st_mix_frames, memory_order_relaxed);
  out->mix_ducked_ms = atomic_load_explicit(&m->st_mix_ducked_us, memory_order_relaxed) / 1000u;
  out->a2_skipped = atomic_load_explicit(&m->st_a2_skip, memory_order_relaxed);
  out->a2_fresh = atomic_load_explicit(&m->st_a2_fresh, memory_order_relaxed);
  out->a2_unclaimed = atomic_load_explicit(&m->st_a2_none, memory_order_relaxed);
  out->a2_mild = atomic_load_explicit(&m->st_a2_mild, memory_order_relaxed);
  out->a2_local = atomic_load_explicit(&m->st_a2_local, memory_order_relaxed);
}

void kid_mode_log_stats(const KidMode *k) {
  KidStats s;
  kid_mode_stats(k, &s);
  klog(k,
       "[KID] keys=%u a1_hits=%u a2=%u cap=%u drops=%u lines=%llu masked=%llu words=%llu a2_ev=%u a2_skip=%u "
       "mix_delay_ms=%u mix_windows=%u mix_ducked_ms=%llu a2_fresh=%u a2_unclaimed=%u a2_mild=%u a2_local=%u",
       s.keys, s.a1_hits, s.a2, s.cap, s.drops, (unsigned long long)s.lines, (unsigned long long)s.masked_lines,
       (unsigned long long)s.masked_words, s.a2_events, s.a2_skipped, s.mix_delay_ms, s.mix_windows,
       (unsigned long long)s.mix_ducked_ms, s.a2_fresh, s.a2_unclaimed, s.a2_mild, s.a2_local);
}
