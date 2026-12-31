// Kid Mode: masks profanity in subtitle text and dialogue audio.
// Pure C11 API with no runtime types. Text is masked in place (same byte length, valid UTF-8 stays valid, markup is never touched). Audio is masked
// per decoder voice with a sample-accurate raised-cosine envelope, from an offline table (A1, audio_bleeps.bin) or from a subtitle event (A2):
// KID_AUDIO_BLEEP puts an RMS-matched 1 kHz tone there, KID_AUDIO_MUTE silence. A capture writer records keyed clips as 16-bit WAV plus index.tsv for
// building the A1 table (tools/kidmode_index.py).
// The final output mix passes through a delay line (kid_mode_mix_process), so a subtitle event can also duck the speech band of audio produced up to
// pre_ms BEFORE it. No KidMode = no mix state.
// A2 and final-mix windows cover the estimated position of each masked word in the spoken line. Lines whose masked words are all mild (KID_STRICT:
// damn, hell, crap, ...) mask the text but raise no audio event. An A2 voice must have a 300-3400 Hz share >= 0.45.
#ifndef KID_MODE_H
#define KID_MODE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct KidMode KidMode;
struct KidWin;

// Where the masked words of a line sit, in spoken units (UTF-8 characters outside markup ~...~ <...> &...; $font), as recorded by
// kid_mode_mask_utf8_info. At most KID_SPAN_MAX spans; extra words widen the last span.
#define KID_SPAN_MAX 8
typedef struct {
  uint32_t spoken;  // spoken units in the whole line
  uint32_t n;       // spans recorded
  uint32_t severe;  // masked words outside the mild tier (0: only mild words: no audio event)
  struct {
    uint32_t s0, s1;  // [s0, s1) in spoken units
    uint32_t mild;    // 1: every word in the span is mild-tier only
  } span[KID_SPAN_MAX];
} KidMaskInfo;

enum { KID_AUDIO_OFF = 0, KID_AUDIO_BLEEP = 1, KID_AUDIO_MUTE = 2 };

typedef struct {
  int audio;                 // KID_AUDIO_OFF / KID_AUDIO_BLEEP / KID_AUDIO_MUTE
  const char *words_path;    // user word file (the runtime passes <repo>/data/config/kidmode/words.txt); NULL or "":
                             // built-ins only, no file
  const char *bleeps_path;   // audio_bleeps.bin; NULL or "": no A1 table
  const char *capture_dir;   // NULL or "": capture off
  double capture_max_gb;     // capture output cap in GiB (XNATIVE_KID_CAPTURE_MAX_GB, read by xn_config.c); 0: 20
  uint32_t a2_pre_ms;        // 10000: a voice opened up to this long before a subtitle event can be masked by A2
                             // (long or multi-part lines); it must also be active and speech-like
  uint32_t a2_post_ms;       // 600: ... or up to this long after it
  uint32_t a2_max_voices;    // 2: at most this many voices claimed per subtitle event (0: 2). Voices
                             // opened up to 1 s before the event claim first; older ("stale") voices wait 200 ms
                             // and take at most a2_max_voices - 1 claims
  uint32_t pad_ms;           // 100: A1 windows are widened by this much on both sides (the table's word
                             // times come from speech recognition and are coarse)
  uint32_t ramp_ms;          // 5: raised-cosine ramp length at both window edges (inside the window)
  int mask_style;            // 0: f*** (keep first letter), 1: ****
                             // Word file directives: "@relaxed" drops the mild tier (KID_STRICT: damn, hell, crap, bloody, piss, bugger, slag,
                             // boobs), which by default masks text only; "@strict" makes it a full tier (text and audio)
  int audio_diag;            // XNATIVE_KID_AUDIO_DIAG=1: log the voices opened near each subtitle event ([KID-A2])
  // Final-mix filter (kid_mode_mix_process).
  uint32_t mix_delay_ms;     // 400 (XNATIVE_KID_AUDIO_DELAY_MS, clamped to [0, 1500]): output delay line length; 0: no
                             // buffering, events then duck live audio only
  uint32_t mix_pre_ms;       // 350 (XNATIVE_KID_AUDIO_PRE_MS): retroactive part of a window, clamped to mix_delay_ms
  uint32_t mix_ramp_ms;      // 8: raised-cosine ramp outside both window edges
  float mix_tone;            // 0.03: bleep-mode 1 kHz tone amplitude inside windows, clamped to [0.015, 0.08]; 0: none
  uint64_t (*now_ns)(void *now_ctx);  // monotonic clock for A2 activity (NULL: CLOCK_UPTIME_RAW, the codecs' clock)
  void *now_ctx;
  void (*log)(void *log_ctx, const char *line);  // may be NULL; must be thread-safe (the capture writer logs too)
  void *log_ctx;
} KidConfig;

// Fills *cfg with the defaults above (audio = bleep, words_path = NULL, capture_max_gb = 0 (20 GiB), everything else
// NULL / 0).
void kid_config_init(KidConfig *cfg);

// NULL on OOM only. A missing or bad words/bleeps file falls back to built-ins / no A1 with one log line.
KidMode *kid_mode_create(const KidConfig *cfg);
// Another KID_AUDIO_ mode while it runs, from any thread; it holds from the next block of sound on.
void kid_mode_set_audio(KidMode *k, int audio);
// Flushes every capture slot still filling, joins the capture writer (index.tsv is complete afterwards), frees.
void kid_mode_destroy(KidMode *k);

// Text: masks whole profane words in s[0..n). Never changes n, never reads or writes outside s[0..n), never writes inside markup (~...~, <...>,
// &...;, $font), keeps valid UTF-8 valid. Returns the number of words masked. Thread-safe: the word lists are immutable after create. It also records
// where the masked words are in a thread-local KidMaskInfo, which the next kid_mode_subtitle_event(k, ., n) on the same thread with the same KidMode
// and length consumes, so call the two back to back.
size_t kid_mode_mask_utf8_inplace(const KidMode *k, char *s, size_t n);
// Same, filling *info (may be NULL) explicitly instead of the thread-local record.
size_t kid_mode_mask_utf8_info(const KidMode *k, char *s, size_t n, KidMaskInfo *info);
// Subtitle (A2) event; call only when kid_mode_mask_utf8_inplace returned > 0. Any thread. Uses this thread's
// record of the last mask call when it matches (k, text_len); otherwise (no record) the window is the whole line.
void kid_mode_subtitle_event(KidMode *k, uint64_t now_ns, size_t text_len);
// Same with explicit word positions (info NULL: whole line). info->severe == 0: no audio event (counted in a2_mild).
void kid_mode_subtitle_event_info(KidMode *k, uint64_t now_ns, size_t text_len, const KidMaskInfo *info);
// Spoken length assumed for a text_len-byte line (A2 voice and final-mix windows): 500 ms + 85 ms/byte, clamped to [2 s, 12 s].
uint64_t kid_line_dur_ns(size_t text_len);
// Window of one word, in ns relative to the subtitle event, for spoken units [s0, s1) of a `spoken`-unit line: lo = s0 * 55 ms - 450 ms, hi = 1.15 *
// s1 * max(kid_line_dur_ns(spoken) / spoken, 85 ms) + 750 ms, clamped to [-pre_ms, kid_line_dur_ns(text_len)]: covers a word spoken at 18 down to 10
// characters per second, up to 450 ms ahead of the subtitle. Short lines (<= ~20 units) get about the whole line; long ones ~1.6-3.5 s per word.
void kid_word_window_ns(size_t text_len, uint32_t spoken, uint32_t s0, uint32_t s1, uint32_t pre_ms, int64_t *lo,
                        int64_t *hi);
// Text counters for the heartbeat: one hooked line, `words` of them masked (0: clean). Any thread.
void kid_mode_text_line(KidMode *k, size_t words);

// Audio: one KidVoice per decoder voice, owned by that voice's codec thread only (no locks). Zero-initialise it
// before the first kid_voice_open.
#define KID_VOICE_WIN 4  // A2 windows per voice (more are merged, closest first)
typedef struct {
  uint64_t key, nsamp, open_ns, a2_seen, a2_until_samp, a2_from_samp;  // a2_from/until: hull of the A2 windows
  uint64_t a2_ws[KID_VOICE_WIN], a2_we[KID_VOICE_WIN];               // A2 windows [ws, we) in samples
  uint32_t a2_nwin;
  uint64_t last_poll_ns;  // clock (KidConfig.now_ns) at the previous decode call
  uint64_t warm;          // unmasked frames seen by the rms / speech_rms EMAs
  const struct KidWin *w;
  uint32_t nw, wi, rate, ch;
  float rms;         // EMA of the per-frame mean square (tau 50 ms), updated only while unmasked
  float dmx_rms;     // same EMA of the channel mean (downmix) squared
  float speech_rms;  // ... of the 300-3400 Hz band-passed downmix; speech share = speech_rms / dmx_rms
  float bp_b0, bp_a1, bp_a2, bp_z1, bp_z2;  // band-pass biquad (set by kid_voice_open)
  float phase;  // bleep oscillator phase, radians
  uint8_t keyed, cap_on;
  uint8_t codec;  // 'X' / 'O' from kid_voice_key (0: not keyed yet); diagnostics only
  uint32_t cap_slot;
} KidVoice;

// Resets the counters and key (hands a capture in progress to the writer first). Also call it when a codec context
// starts a new clip on a reused stream, so open_ns (A2) and the key (A1) describe that clip.
void kid_voice_open(KidMode *k, KidVoice *v, uint32_t rate, uint32_t ch, uint64_t now_ns);
// Once per clip: codec 'X' (XMA, first 2048-byte packet) or 'O' (Opus, whole first packet).
void kid_voice_key(KidMode *k, KidVoice *v, uint8_t codec, const void *first_pkt, size_t n);
// Interleaved PCM, processed in place. Chunking is irrelevant: state is per sample index.
void kid_mode_audio_process_i16(KidMode *k, KidVoice *v, int16_t *pcm, uint32_t frames);
void kid_mode_audio_process_f32(KidMode *k, KidVoice *v, float *pcm, uint32_t frames);

// Final-mix filter. Interleaved float PCM (ch 1..8, any rate), processed in place: the frames written back are the input delayed by mix_delay_ms
// (silence while the line fills), ducked inside every subtitle window (one per masked word, kid_word_window_ns; the whole line [t - mix_pre_ms, t +
// kid_line_dur_ns(text_len)] without positions). Bleep mode removes 150 Hz - 8 kHz and adds the 1 kHz tone (full level for 1.2 s of a continuous
// duck, then eased down to 35% over 0.4 s so long windows do not drone); mute mode ducks everything by 60 dB. k NULL: returns at once, pcm untouched.
// One caller at a time (the final mix is serialised by its own lock); now_ns is the same clock as kid_mode_subtitle_event. A change of ch or rate
// restarts the line. The delay buffer is allocated on the first call.
void kid_mode_mix_process(KidMode *k, float *pcm, uint32_t frames, uint32_t ch, uint32_t rate, uint64_t now_ns);
// Drops the delayed audio and pending windows (output stream reset). Same thread rule as kid_mode_mix_process.
void kid_mode_mix_reset(KidMode *k);

// 64-bit FNV-1a continuing from h (start with KID_FNV_SEED).
#define KID_FNV_SEED 0xcbf29ce484222325ull
uint64_t kid_fnv1a64(uint64_t h, const void *p, size_t n);
// The clip key: fnv1a64(fnv1a64(SEED, {codec u8, ch u8, rate u32 LE}), first_pkt[0..n)).
uint64_t kid_clip_key(uint8_t codec, uint32_t ch, uint32_t rate, const void *first_pkt, size_t n);

typedef struct {
  uint32_t keys;        // kid_voice_key calls
  uint32_t a1_hits;     // keys with an A1 entry
  uint32_t a2;          // A2 masks started (voices matched to a subtitle event)
  uint32_t cap;         // clips written by the capture writer
  uint32_t drops;       // clips not captured: pool full, over 120 s, allocation failure, or past the size cap
  uint32_t a1_entries;  // entries in the loaded A1 table (0: no table / rejected)
  uint32_t a2_events;   // kid_mode_subtitle_event calls
  uint64_t lines;       // kid_mode_text_line calls (hooked text lines)
  uint64_t masked_lines;  // ... with at least one masked word
  uint64_t masked_words;  // words masked in them
  // Final-mix filter
  uint32_t mix_delay_ms;  // configured delay (0 also when the mix never ran)
  uint32_t mix_windows;   // subtitle events turned into mix windows
  uint64_t mix_frames;    // frames through kid_mode_mix_process
  uint64_t mix_ducked_ms; // output time with a non-zero duck amount
  uint32_t a2_skipped;    // A2 candidates refused (inactive, not speech-like, or over the per-event cap)
  uint32_t a2_fresh;      // A2 claims by voices opened at most 1 s before their event
  uint32_t a2_unclaimed;  // events (all but the latest) for which no voice was claimed
  uint32_t a2_mild;       // subtitle events with only mild words (text masked, no audio event)
  uint32_t a2_local;      // subtitle events with word positions (localized windows)
} KidStats;
void kid_mode_stats(const KidMode *k, KidStats *out);
// Logs one [KID] line with the counters above.
void kid_mode_log_stats(const KidMode *k);

#ifdef __cplusplus
}
#endif
#endif
