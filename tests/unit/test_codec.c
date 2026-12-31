// The console audio decoders, driven as the title drives them, against decodes made by the ffmpeg command line.
// test_codec -: only what needs no streams. test_codec <dir>: for every x.xma (packets) there is x.f32 = `ffmpeg -flags2 +skip_manual -i <x.xma in RIFF> -f f32le`,
// for every x.opus (u16 length, packet)* x.f32 = another Opus decode: ffmpeg's own decoder, or (*_ref) libopus, the
// reference decoder, for hybrid and stereo streams: ffmpeg's
// decoder is two samples off in the first and differs in some frames of the second. The streams come from a game's files, so
// neither they nor their decodes are in the repository.
#include "xnative_codec.h"
#include "kid_mode.h"
#include <dirent.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static uint8_t *G;            // title memory: "addresses" are offsets into it
#define GSIZE (16u << 20)
#define CTX   0x1000u
#define WORK  0x10000u
#define RING  0x20000u
#define INPUT 0x400000u
static void (*g_on_read)(uint64_t va, size_t n), (*g_on_write)(uint64_t va);   // the title at work on another thread, at a moment the test chooses
static uint32_t g_copy[16]; static uint64_t g_copy_va;                           // the context as it was read last
static int rd(void *c, uint64_t va, void *p, size_t n) {
  (void)c; if (va > GSIZE || n > GSIZE - va) return 1;
  memcpy(p, G + va, n);
  if (n == 64) { memcpy(g_copy, p, 64); g_copy_va = va; }
  if (g_on_read) g_on_read(va, n);
  return 0;
}
static int wr(void *c, uint64_t va, const void *p, size_t n) { (void)c; if (va > GSIZE || n > GSIZE - va) return 1; if (g_on_write) g_on_write(va); memcpy(G + va, p, n); return 0; }
static int g_whole;   // the rule before: the word of the copy goes back with our bits in it
static int change(void *c, uint64_t va, uint32_t mask, uint32_t value, uint32_t *found) {
  (void)c; if (va > GSIZE - 4) return 1;
  uint32_t w; memcpy(&w, G + va, 4); *found = w;
  if (g_whole) w = g_copy[(va - g_copy_va) / 4];
  w = (w & ~mask) | (value & mask); memcpy(G + va, &w, 4);
  return 0;
}
static uint64_t unmap(void *c, uint32_t a) { (void)c; return a < GSIZE ? a : 0; }
static int logs;
static void say(void *c, const char *s) { (void)c; if (logs++ < 5) printf("  log: %s\n", s); }
static const XnCodecMem M = {NULL, rd, wr, change, unmap, say};
static int fails;
#define CHECK(x, ...) do { if (!(x)) { fails++; printf("FAIL %s:%d ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static void *slurp(const char *dir, const char *base, const char *ext, size_t *n) {
  char p[1200]; snprintf(p, sizeof p, "%s/%s%s", dir, base, ext);
  FILE *f = fopen(p, "rb"); if (!f) return NULL;
  fseek(f, 0, SEEK_END); *n = (size_t)ftell(f); rewind(f);
  void *b = malloc(*n + 64); if (fread(b, 1, *n, f) != *n) *n = 0; fclose(f); return b;
}
static uint32_t bits(const uint8_t *p, uint64_t at, uint32_t n) { uint32_t v = 0; while (n--) { v = v << 1 | (p[at >> 3] >> (7 - (at & 7)) & 1); at++; } return v; }
static void put(uint8_t *p, uint64_t at, uint32_t v, uint32_t n) { while (n--) { p[at >> 3] = (uint8_t)((p[at >> 3] & ~(0x80 >> (at & 7))) | ((v >> n & 1) << (7 - (at & 7)))); at++; } }

typedef struct { uint32_t off, len; } Fr;
static Fr fr[65536]; static uint32_t nfr;
static void index_frames(const uint8_t *d, size_t n) {
  nfr = 0;
  for (size_t k = 0; k < n / 2048; k++) {
    const uint8_t *p = d + k * 2048;
    uint64_t o = 32 + bits(p, 6, 15);
    for (uint32_t c = p[0] >> 2; c--; ) {
      uint32_t len = 0; uint64_t a = k * 16384 + o, x = a;
      for (int b = 0; b < 15; b++, x++) { if (x % 16384 == 0) x += 32; len = len << 1 | bits(d, x, 1); }
      fr[nfr++] = (Fr){(uint32_t)a, len}; o += len;
    }
  }
}
// frames [a, b) as a piece of their own, packets of 2048 bytes; returns the packet count
static uint32_t pack(const uint8_t *d, uint32_t a, uint32_t b, uint8_t *out) {
  uint64_t o = 32; uint32_t pk = 0;
  memset(out, 0, 2048); out[2] = 1; out[3] = 0;
  int first = 1;
  for (uint32_t k = a; k < b; k++) {
    if (o == 16384) { pk++; memset(out + pk * 2048, 0, 2048); out[pk * 2048 + 2] = 1; o = 32; first = 1; }
    uint8_t *p = out + pk * 2048;
    if (first) { uint32_t v = (uint32_t)o - 32; p[0] = (uint8_t)(v >> 13); p[1] = (uint8_t)(v >> 5); p[2] = (uint8_t)(v << 3 | 1); first = 0; }
    p[0] = (uint8_t)(p[0] + 4);
    uint64_t x = fr[k].off;
    for (uint32_t i = 0; i < fr[k].len; i++, x++, o++) {
      if (x % 16384 == 0) x += 32;
      if (o == 16384) { pk++; memset(out + pk * 2048, 0, 2048); out[pk * 2048 + 2] = 1; o = 32; first = 1; }
      put(out + pk * 2048, o, bits(d, x, 1), 1);
    }
  }
  return pk + 1;
}
static uint32_t *dw(uint32_t i) { return (uint32_t *)(void *)(G + CTX + i * 64); }
static void setup(uint32_t i, uint32_t in, uint32_t packets, uint32_t off, uint32_t sub, uint32_t rate, uint32_t ch) {
  uint32_t *w = dw(i); memset(w, 0, 64);
  memset(G + WORK + i * 512, 0, 512);
  w[0] = packets | 1u << 20 | 23u << 22;
  w[1] = 4u << 20 | sub << 24 | rate << 27 | (ch - 1) << 29 | 1u << 31;
  w[2] = off; w[5] = w[6] = in; w[7] = RING + i * 0x1800; w[8] = WORK + i * 512;
}
static uint32_t avail(uint32_t i) { uint32_t *w = dw(i), wp = w[0] >> 27, rp = w[9] & 31, n = w[0] >> 22 & 31; return wp > rp ? wp - rp : wp == rp ? (w[1] >> 31 ? 0 : n) : n - rp + wp; }
// takes up to `max` blocks, as the title does
static uint32_t take(XnXma *x, uint32_t i, uint32_t max, int16_t *out) {
  uint32_t n = avail(i); if (n > max) n = max;
  for (uint32_t k = 0, r = dw(i)[9] & 31; k < n; k++) memcpy(out + k * 128, G + RING + i * 0x1800 + ((r + k) % 23) * 256, 256);
  if (n) xnXmaAdvance(x, i, n);
  return n;
}
static uint32_t drain(XnXma *x, uint32_t i, int16_t *out, uint32_t cap) { // samples
  uint32_t got = 0, n;
  for (xnXmaRun(x); got + 23 * 128 <= cap && (n = take(x, i, 1 + (uint32_t)rand() % 23, out + got)); got += n * 128) xnXmaRun(x);
  return got;
}
static uint32_t diff(const int16_t *a, const int16_t *b, uint32_t n, int *worst) {
  uint32_t d = 0; *worst = 0;
  for (uint32_t k = 0; k < n; k++) { int e = abs(a[k] - b[k]); d += e != 0; if (e > *worst) *worst = e; }
  return d;
}

// Kid Mode: a KidMode with nothing to mask leaves every sample as it is; an A2 subtitle event mutes in
// mute mode and bleeps in bleep mode
static const uint32_t khz[4] = {24000, 32000, 44100, 48000};
static KidMode *kid_new(int audio) {
  KidConfig c; kid_config_init(&c); c.words_path = ""; c.audio = audio; return kid_mode_create(&c);
}
static uint64_t kid_now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); } // the codecs' clock
// A2 muted [10 ms, 1.4 s) to exact zero and left [1.51 s, n) untouched (the event's line lasts 1.5 s)
// Returns the live (non-zero) reference samples in the line: Kid Mode leaves a silent voice undecided (no A2 claim).
static uint32_t kid_check_a2(const char *what, const char *base, const float *o, const float *ref, uint32_t frames, uint32_t ch, uint32_t hz) {
  uint32_t lo = hz / 100, hi = hz * 14 / 10, after = hz * 151 / 100, nz = 0, live = 0, changed = 0;
  for (uint32_t k = lo * ch; k < (hi < frames ? hi : frames) * ch; k++) { nz += o[k] != 0; live += ref[k] != 0; }
  for (uint32_t k = after * ch; k < frames * ch; k++) changed += o[k] != ref[k];
  CHECK(!nz && !changed, "%s %s: A2 left %u samples in the line, changed %u after it", what, base, nz, changed);
  printf("  kid %s: A2 muted %u live samples, %u after the line untouched%s\n", what, live, frames > after ? frames - after : 0,
         live ? "" : " (the stream is silent there: the mute is not observable)");
  return live;
}
// One XMA stream three times in a fresh decoder: kid NULL, kid idle, kid with a subtitle event just before the start.
static void xma_kid(const uint8_t *d, size_t n, uint32_t rate, uint32_t frames, const char *base) {
  uint32_t total = frames * 512, cap = total + 8192;
  int16_t *o[3]; float *f[3];
  KidMode *k = kid_new(KID_AUDIO_MUTE);
  CHECK(k, "kid_mode_create");
  for (int run = 0; run < 3 && k; run++) {
    memcpy(G + INPUT, d, n);
    XnXma *x = xnXmaCreate(&M, CTX, 8, 0);
    if (run) xnXmaSetKidMode(x, k);
    setup(5, INPUT, (uint32_t)(n / 2048), 32, 0, rate, 1);
    if (run == 2) kid_mode_subtitle_event(k, kid_now(), 1);
    xnXmaEnable(x, 5);
    o[run] = calloc(cap, 2); f[run] = calloc(cap, 4);
    uint32_t got = drain(x, 5, o[run], cap);
    xnXmaDestroy(x);
    CHECK(got == total, "kid run %d %s: %u samples, %u expected", run, base, got, total);
    for (uint32_t i = 0; i < total; i++) f[run][i] = o[run][i];
  }
  if (k) {
    CHECK(!memcmp(o[0], o[1], total * 2), "%s: XMA with an idle KidMode is not byte-identical to kid NULL", base);
    const uint32_t live = kid_check_a2("xma", base, f[2], f[0], total, 1, khz[rate]);
    KidStats st; kid_mode_stats(k, &st);
    CHECK(st.keys == 2 && st.a2 == (live ? 1u : 0u), "%s: XMA kid keys %u (2), a2 %u (%u: silent voices stay undecided)",
          base, st.keys, st.a2, live ? 1u : 0u);
    for (int run = 0; run < 3; run++) { free(o[run]); free(f[run]); }
  }
  kid_mode_destroy(k);
}
// A context that ran dry and is re-enabled on the same work area (the adoption path keeps the decoder)
// starts a new clip, so Kid Mode re-opens and re-keys its voice; re-enabling without running dry does not. The
// samples stay byte-identical to kid NULL.
static void xma_kid_reenable(const uint8_t *d, size_t n, uint32_t rate, uint32_t frames, const char *base) {
  uint32_t total = frames * 512, cap = 2 * total + 8192;
  int16_t *o[2] = {calloc(cap, 2), calloc(cap, 2)};
  uint32_t got[2] = {0, 0};
  KidMode *k = kid_new(KID_AUDIO_BLEEP);
  CHECK(k && o[0] && o[1], "kid_mode_create");
  for (int run = 0; run < 2 && k && o[0] && o[1]; run++) {
    memcpy(G + INPUT, d, n);
    XnXma *x = xnXmaCreate(&M, CTX, 8, 0);
    if (run) xnXmaSetKidMode(x, k);
    setup(5, INPUT, (uint32_t)(n / 2048), 32, 0, rate, 1);
    xnXmaEnable(x, 5);
    xnXmaRun(x);
    got[run] = take(x, 5, 4, o[run]) * 128;  // part of the clip
    xnXmaDisable(x, 5); xnXmaEnable(x, 5);   // re-enabled before it ran dry: adopted, the same clip (no re-key)
    got[run] += drain(x, 5, o[run] + got[run], cap - got[run]);  // to the end: buffer 1 never valid -> ran dry
    uint32_t *w = dw(5);
    w[0] |= 1u << 20; w[2] = (w[2] & 0xfc000000u) | 32; w[4] &= 0x7fffffffu;  // the title hands buffer 0 back
    xnXmaDisable(x, 5); xnXmaEnable(x, 5);   // same work area token: adopted by itself, a new clip
    got[run] += drain(x, 5, o[run] + got[run], cap - got[run]);
    XnXmaStats xs = xnXmaStats(x);
    CHECK(xs.ends >= 1, "%s: re-enable run %d: the context never ran dry", base, run);
    xnXmaDestroy(x);
  }
  if (k && o[0] && o[1]) {
    CHECK(got[0] > total && got[1] == got[0], "%s: re-enable runs gave %u/%u samples (> %u expected)", base, got[0], got[1], total);
    CHECK(!memcmp(o[0], o[1], (size_t)got[0] * 2), "%s: XMA re-enable with an idle KidMode is not byte-identical to kid NULL", base);
    KidStats st; kid_mode_stats(k, &st);
    CHECK(st.keys == 2 && st.a2 == 0, "%s: XMA re-enable kid keys %u (2: first clip + the clip after running dry), a2 %u (0)", base, st.keys, st.a2);
    printf("  kid xma re-enable: %u samples byte-identical, keys %u\n", got[0], st.keys);
  }
  kid_mode_destroy(k);
  free(o[0]); free(o[1]);
}
// A mono XMA stream of decoder priming frames (no coefficients, 31 bits) in one packet: the XMA hooks run without game
// streams (the PCM is silent, so the A2 mute itself is checked on Opus and on game streams).
// The title hands over buffer 1 (the same packets once more) while the decoder is between its reading of the context and its writing.
static uint32_t g_packets, g_last; static int g_when, g_handed;
static void hand_over(void) {
  if (g_handed++) return;
  dw(5)[0] |= 1u << 21;
  if (g_when == 1) dw(5)[1] |= g_packets;   // its length, too, which is in the word with "the ring has room"
}
static void at_ring(uint64_t va) { if (va == RING + 5 * 0x1800 + (g_when == 1 ? 22 : 0) * 256) hand_over(); }   // 22: the block that fills the ring
static void at_last(uint64_t va, size_t n) { (void)va; if (n == 2048 && (dw(5)[2] & 0x3ffffff) == g_last) hand_over(); }
static void xma_second_buffer(const uint8_t *d, uint32_t packets, uint32_t last, uint32_t frames) {
  static const char *const when[3] = {"the first samples go out", "the ring gets full", "the last frame is read"};
  static int16_t o[2 * 63 * 512 + 8192];
  for (int whole = 0; whole < 2; whole++) for (int k = 0; k < 3; k++) {
    memcpy(G + INPUT, d, packets * 2048ull);
    XnXma *x = xnXmaCreate(&M, CTX, 8, 0);
    setup(5, INPUT, packets, 32, 0, 3, 1);
    if (k != 1) dw(5)[1] |= packets;
    g_packets = packets; g_last = last; g_when = k; g_handed = 0; g_whole = whole;
    if (k < 2) g_on_write = at_ring; else g_on_read = at_last;
    xnXmaEnable(x, 5);
    const uint32_t got = drain(x, 5, o, sizeof o / 2), want = (whole ? 1 : 2) * frames * 512;
    const XnXmaStats s = xnXmaStats(x);
    g_on_write = NULL; g_on_read = NULL; g_whole = 0;
    xnXmaDestroy(x);
    CHECK(g_handed && got == want && s.late, "a second buffer while %s%s: %u samples, %u expected, late %llu", when[k], whole ? ", the old rule" : "", got, want, (unsigned long long)s.late);
  }
  printf("  second buffer handed over in between: heard, and lost by the old rule\n");
}
static void xma_kid_synth(void) {
  static uint8_t s[16384], d[8 * 2048];
  const uint32_t frames = 63; // a packet counts at most 63 frames that start in it
  memset(s, 0, sizeof s); nfr = 0;
  uint64_t x = 32;
  for (uint32_t k = 0; k < frames; k++) {
    fr[nfr++] = (Fr){(uint32_t)x, 31};
    for (uint32_t i = 0; i < 31; i++, x++) {
      if (x % 16384 == 0) x += 32;
      put(s, x, i < 15 ? 31u >> (14 - i) & 1 : i == 15, 1);
    }
  }
  uint32_t pk = pack(s, 0, frames, d);
  xma_kid(d, pk * 2048ull, 3, frames, "synthetic priming frames");
  xma_kid_reenable(d, pk * 2048ull, 3, frames, "synthetic priming frames");
  xma_second_buffer(d, pk, fr[frames - 1].off, frames);
}

static void xma(const char *dir, const char *base, uint32_t rate) {
  size_t n, rn;
  uint8_t *d = slurp(dir, base, ".xma", &n); float *rf = slurp(dir, base, ".f32", &rn);
  if (!d || !rf) { CHECK(0, "%s: no reference", base); return; }
  int16_t *ref = calloc(rn / 4 + 1, 2); rn /= 4;
  for (size_t k = 0; k < rn; k++) { float v = rf[k] * 32768.0f; ref[k] = v >= 32767 ? 32767 : v <= -32768 ? -32768 : (int16_t)lrintf(v); }
  index_frames(d, n);
  uint32_t total = nfr * 512, cap = total + 8192, want = total - 512; int worst;
  int16_t *o = calloc(cap, 2), *full = calloc(cap, 2);
  if (rn < want) { printf("%s: ffmpeg gives %zu of %u samples: the rest is not compared\n", base, rn, want); CHECK(want - rn <= 512, "%s: short reference", base); want = (uint32_t)rn; }
  memcpy(G + INPUT, d, n);
  XnXma *x = xnXmaCreate(&M, CTX, 8, 0);
  // the whole stream: ffmpeg leaves out the first frame
  setup(0, INPUT, (uint32_t)(n / 2048), 32, 0, rate, 1); xnXmaEnable(x, 0);
  struct timespec t0, t1; clock_gettime(CLOCK_MONOTONIC, &t0);
  uint32_t got = drain(x, 0, full, cap);
  clock_gettime(CLOCK_MONOTONIC, &t1);
  double ms = (double)(t1.tv_sec - t0.tv_sec) * 1e3 + (double)(t1.tv_nsec - t0.tv_nsec) / 1e6;
  CHECK(got == total, "%s: %u samples, %u expected", base, got, total);
  uint32_t bad = diff(full + 512, ref, want, &worst);
  CHECK(!bad, "%s: %u of %u samples differ (worst %d)", base, bad, want, worst);
  CHECK(!(dw(0)[0] >> 20 & 1), "%s: buffer still valid", base);
  printf("%s: %u frames, %u samples, %u differ, %.1f us a frame\n", base, nfr, got, bad, ms * 1000 / nfr);
  // starts in the middle of the stream, at every subframe
  uint32_t seeks = 0, sbad = 0;
  for (uint32_t k = 0; k < 200; k++) {
    uint32_t f = (uint32_t)rand() % nfr, s = (uint32_t)rand() % 4, i = k % 8;
    xnXmaDisable(x, i); setup(i, INPUT, (uint32_t)(n / 2048), fr[f].off, s, rate, 1); xnXmaEnable(x, i);
    got = drain(x, i, o, cap);
    CHECK(got == total - f * 512 - s * 128, "%s: seek %u.%u gave %u", base, f, s, got);
    sbad += diff(o, full + f * 512 + s * 128, got, &worst) != 0; seeks++;
  }
  CHECK(!sbad, "%s: %u of %u seeks differ", base, sbad, seeks);
  // two pieces in two contexts, the work area copied over; and the negative control: not copied
  for (int carry = 1; carry >= 0; carry--) {
    uint32_t cut = nfr / 2, pa = pack(d, 0, cut, G + INPUT), in2 = INPUT + (pa + 1) * 2048, pb = pack(d, cut, nfr, G + in2);
    xnXmaDisable(x, 0); setup(0, INPUT, pa, 32, 0, rate, 1); xnXmaEnable(x, 0);
    xnXmaDisable(x, 1); setup(1, in2, pb, 32, 0, rate, 1);
    got = drain(x, 0, o, cap);
    if (carry) memcpy(G + WORK + 512, G + WORK, 512);
    xnXmaDisable(x, 0); xnXmaEnable(x, 1);
    got += drain(x, 1, o + got, cap - got);
    CHECK(got == total, "%s: pieces gave %u", base, got);
    bad = diff(o, full, total, &worst);
    if (carry) CHECK(!bad, "%s: %u samples differ across the pieces", base, bad);
    else CHECK(bad, "%s: the pieces match without the work area: the test proves nothing", base);
    printf("  %u seeks equal; two pieces, work area %s: %u samples differ\n", seeks - sbad, carry ? "copied" : "not copied", bad);
  }
  // a loop for ever, with subframes at both ends
  memcpy(G + INPUT, d, n);
  uint32_t ls = nfr / 4, le = nfr / 2, lskip = 1, lend = 2, pass = (le - ls) * 512 - lskip * 128 + (lend + 1) * 128, lead = le * 512 + (lend + 1) * 128;
  xnXmaDisable(x, 2); setup(2, INPUT, (uint32_t)(n / 2048), 32, 0, rate, 1);
  dw(2)[0] |= 255u << 12; dw(2)[1] |= lend << 12 | lskip << 17; dw(2)[3] = fr[ls].off; dw(2)[4] = fr[le].off;
  xnXmaEnable(x, 2);
  uint32_t lcap = lead + 2 * pass + 8192; int16_t *l = calloc(lcap, 2);
  got = drain(x, 2, l, lcap);
  CHECK(got >= lead + 2 * pass, "%s: loop gave %u", base, got);
  bad = diff(l, full, lead, &worst);
  for (uint32_t k = 0; k < 2; k++) bad += diff(l + lead + k * pass + 512, full + ls * 512 + lskip * 128 + 512, pass - 512, &worst); // its first frame overlaps the loop end
  CHECK(!bad, "%s: %u samples of the loop differ", base, bad);
  printf("  loop: %u samples a pass, twice, %u differ\n", pass, bad);
  // the worker, with a title that reads in real time order
  xnXmaDestroy(x); x = xnXmaCreate(&M, CTX, 8, 1);
  setup(3, INPUT, (uint32_t)(n / 2048), 32, 0, rate, 1); xnXmaEnable(x, 3);
  for (uint32_t k = got = 0; got < total && k < 20000; k++) { got += take(x, 3, 23, o + got) * 128; usleep(200); }
  CHECK(got == total && !diff(o, full, total, &worst), "%s: worker gave %u", base, got);
  // damage: nothing may crash or read past its memory, and a frame that does not decode is silence
  logs = 1000;
  for (uint32_t k = 0; k < 60; k++) {
    for (uint32_t j = 0; j < n; j++) G[INPUT + j] = k < 30 ? (rand() % 100 ? d[j] : (uint8_t)rand()) : (uint8_t)rand();
    xnXmaDisable(x, 4); setup(4, INPUT, (uint32_t)(n / 2048), (uint32_t)rand() % (uint32_t)(n * 8), 0, rate, 1 + k % 2);
    if (k % 3 == 0) { dw(4)[0] |= 255u << 12; dw(4)[3] = (uint32_t)rand() & 0xfffff; dw(4)[4] = 32; }
    xnXmaEnable(x, 4);
    for (int j = 0; j < 20; j++) { take(x, 4, 23, o); usleep(50); }
  }
  xnXmaDestroy(x); logs = 0;
  xma_kid(d, n, rate, nfr, base);
  free(d); free(rf); free(ref); free(o); free(full); free(l);
}

// The whole Opus stream through a fresh XApu, kid as given; returns the frames written to out.
static uint32_t opus_pass(const uint8_t *d, size_t n, uint32_t ch, KidMode *k, float *out, uint32_t cap) {
  uint32_t in = 0x100000, ov = in + 0x14000, cmd = 0x800, done = 0, *c = (uint32_t *)(void *)(G + cmd); uint8_t r[80];
  XnXapu *x = xnXapuCreate(&M, in, 0x200000);
  xnXapuSetKidMode(x, k);
  memset(c, 0, 0x40); c[0] = 1; c[1] = 7; c[6] = ch; CHECK(!xnXapuEnqueue(x, cmd), "kid open");
  for (int t = 0; t < 2000 && !xnXapuDequeue(x, r); t++) usleep(100);
  for (size_t at = 0; at + 2 <= n;) {
    uint32_t len = d[at] | d[at + 1] << 8; uint64_t iv = in;
    memcpy(G + iv, d + at + 2, len); at += 2 + len;
    memset(c, 0, 0x40); c[0] = 3; c[1] = 7; c[9] = 960; c[10] = len; memcpy(c + 11, &iv, 8); c[13] = 0xf00 * ch;
    uint64_t o64 = ov; memcpy(c + 14, &o64, 8);
    CHECK(!xnXapuEnqueue(x, cmd), "kid decode");
    int ok = 0; for (int t = 0; t < 20000 && !(ok = xnXapuDequeue(x, r)); t++) usleep(5);
    uint32_t got; memcpy(&got, r + 0x34, 4); got /= 4 * ch;
    if (!ok || done + got > cap) break;
    memcpy(out + done * ch, G + ov, (size_t)got * ch * 4); done += got;
  }
  xnXapuSetKidMode(x, NULL);
  xnXapuDestroy(x);
  return done;
}
static void opus_kid(const uint8_t *d, size_t n, uint32_t ch, const char *base) {
  const uint32_t cap = 48000 * 30;
  float *o[4];
  KidMode *k = kid_new(KID_AUDIO_MUTE), *kb = kid_new(KID_AUDIO_BLEEP);
  CHECK(k && kb, "kid_mode_create");
  if (!k || !kb) { kid_mode_destroy(k); kid_mode_destroy(kb); return; }
  uint32_t got[4];
  for (int run = 0; run < 4; run++) {
    o[run] = calloc((size_t)cap * ch, 4);
    if (run == 2) kid_mode_subtitle_event(k, kid_now(), 1);
    if (run == 3) kid_mode_subtitle_event(kb, kid_now(), 1);
    got[run] = opus_pass(d, n, ch, run == 3 ? kb : run ? k : NULL, o[run], cap);
  }
  {  // bleep mode: inside the line only the bleep (|y| <= 0.25, not the stream), after it untouched
    uint32_t lo = 48000 / 100, hi = 48000 * 14 / 10, after = 48000 * 151 / 100, big = 0, same = 0, live = 0, changed = 0;
    for (uint32_t i = lo * ch; i < (hi < got[3] ? hi : got[3]) * ch; i++) {
      big += fabsf(o[3][i]) > 0.25f + 1e-6f; same += o[3][i] == o[0][i] && o[0][i] != 0; live += o[0][i] != 0;
    }
    for (uint32_t i = after * ch; i < got[3] * ch; i++) changed += o[3][i] != o[0][i];
    CHECK(got[3] == got[0] && !big && !changed && (!live || same < live / 100 + 1),
          "%s: A2 bleep: %u over 0.25, %u of %u live samples unchanged, %u changed after the line", base, big, same, live, changed);
  }
  CHECK(got[0] && got[0] == got[1] && got[0] == got[2], "%s: Opus kid runs gave %u/%u/%u frames", base, got[0], got[1], got[2]);
  CHECK(!memcmp(o[0], o[1], (size_t)got[0] * ch * 4), "%s: Opus with an idle KidMode is not byte-identical to kid NULL", base);
  kid_check_a2("opus", base, o[2], o[0], got[0], ch, 48000);
  KidStats st; kid_mode_stats(k, &st);
  CHECK(st.keys == 2 && st.a2 == 1, "%s: Opus kid keys %u (2), a2 %u (1)", base, st.keys, st.a2);
  kid_mode_stats(kb, &st);
  CHECK(st.keys == 1 && st.a2 == 1, "%s: Opus bleep kid keys %u (1), a2 %u (1)", base, st.keys, st.a2);
  kid_mode_destroy(k);
  kid_mode_destroy(kb);
  for (int run = 0; run < 4; run++) free(o[run]);
}

static void opus(const char *dir, const char *base, uint32_t ch) {
  size_t n, rn;
  uint8_t *d = slurp(dir, base, ".opus", &n); float *ref = slurp(dir, base, ".f32", &rn);
  if (!d || !ref) { CHECK(0, "%s: no reference", base); return; }
  uint32_t in = 0x100000, out = in + 0x14000, cmd = 0x800, done = 0, pk = 0; uint8_t r[80];
  XnXapu *x = xnXapuCreate(&M, in, 0x200000);
  double sum = 0, pow2 = 0, worst = 0;
  CHECK(xnXapuResultCount(x) == 0 && !xnXapuDequeue(x, r), "a result before a command");
  uint32_t stream = 255, *c = (uint32_t *)(void *)(G + cmd), slot = 0;
  memset(c, 0, 0x40); c[0] = 1; c[1] = stream; c[6] = ch; CHECK(!xnXapuEnqueue(x, cmd), "open");
  for (int k = 0; k < 2000 && !xnXapuResultCount(x); k++) usleep(100);
  CHECK(xnXapuDequeue(x, r) && r[0] == 1 && r[4] == 255, "%s: open result", base);
  struct timespec t0, t1; clock_gettime(CLOCK_MONOTONIC, &t0);
  for (size_t at = 0; at + 2 <= n; pk++) {
    uint32_t len = d[at] | d[at + 1] << 8; uint64_t iv = in + slot * 0x280, ov = out + slot * 0x1e00;
    memcpy(G + iv, d + at + 2, len); at += 2 + len;
    memset(c, 0, 0x40); c[0] = 3; c[1] = stream; c[9] = 960; c[10] = len; memcpy(c + 11, &iv, 8); c[13] = 0xf00 * ch; memcpy(c + 14, &ov, 8);
    CHECK(!xnXapuEnqueue(x, cmd), "decode");
    for (int k = 0; k < 20000 && !xnXapuDequeue(x, r); k++) usleep(5);
    uint32_t got; memcpy(&got, r + 0x34, 4); got /= 4;
    CHECK(r[0] == 3 && got && done + got <= rn / 4, "%s: packet %u gave %u (%zu wanted)", base, pk, got, rn / 4);
    for (uint32_t k = 0; k < got && done < rn / 4; k++, done++) {
      float v; memcpy(&v, G + ov + k * 4, 4);
      double e = fabs((double)v - (double)ref[done]); sum += e * e; pow2 += (double)ref[done] * (double)ref[done]; if (e > worst) worst = e;
    }
    slot = (slot + 1) % 128;
  }
  clock_gettime(CLOCK_MONOTONIC, &t1);
  CHECK(done == rn / 4, "%s: %u samples, %zu expected", base, done, rn / 4);
  double snr = 10 * log10(pow2 / (sum > 0 ? sum : 1e-30));
  CHECK(snr > 80, "%s: %.1f dB against the other decoder", base, snr);
  printf("%s: %u packets, %u samples, %u ch: worst difference %.2g, %.1f dB from the other decode\n", base, pk, done, ch, worst, snr);
  // reset gives the first packet's samples again; a skip leaves out frames; bad buffers give 0 bytes and still complete
  uint32_t len = d[0] | d[1] << 8; uint64_t iv = in, ov = out; memcpy(G + iv, d + 2, len);
  for (uint32_t skip = 0; skip < 2; skip++) {
    memset(c, 0, 0x40); c[0] = 5; c[1] = stream; CHECK(!xnXapuEnqueue(x, cmd), "reset");
    memset(c, 0, 0x40); c[0] = 3; c[1] = stream; c[8] = skip * 100; c[9] = 960; c[10] = len; memcpy(c + 11, &iv, 8); c[13] = 0xf00 * ch; memcpy(c + 14, &ov, 8);
    CHECK(!xnXapuEnqueue(x, cmd), "decode");
    for (int k = 0; k < 2000 && xnXapuResultCount(x) < 2; k++) usleep(50);
    CHECK(xnXapuDequeue(x, r) && r[0] == 5 && xnXapuDequeue(x, r) && r[0] == 3, "results in order");
    uint32_t got; memcpy(&got, r + 0x34, 4); got /= 4;
    float e = 0; for (uint32_t k = 0; k < got; k++) { float v; memcpy(&v, G + ov + k * 4, 4); float q = fabsf(v - ref[k + skip * 100 * ch]); if (q > e) e = q; }
    CHECK(got == (960 - skip * 100) * ch && e < 1e-3f, "%s: after a reset, skip %u: %u samples, worst %g", base, skip * 100, got, (double)e);
  }
  logs = 1000;
  uint64_t far = 0x10; memcpy(c + 11, &far, 8); CHECK(!xnXapuEnqueue(x, cmd), "bad input is accepted");
  for (int k = 0; k < 2000 && !xnXapuResultCount(x); k++) usleep(50);
  CHECK(xnXapuDequeue(x, r) && r[0] == 3 && !r[0x34] && !r[0x35], "bad input completes with nothing");
  c[1] = 256; CHECK(xnXapuEnqueue(x, cmd), "stream 256");
  logs = 0;
  xnXapuDestroy(x);
  opus_kid(d, n, ch, base);
  free(d); free(ref);
}

int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  if (argc < 2) { printf("usage: test_codec <dir>|-\n"); return 2; }
  G = calloc(1, GSIZE); srand(1);
  // a stereo frame without coefficients: the decoder takes it as it is, so the one that goes first is well formed too
  // Frames without coefficients, as the decoder's own priming frame: well formed at exactly one length, at every rate.
  static const uint32_t rates[4] = {24000, 32000, 44100, 48000};
  for (uint32_t ch = 1; ch < 3; ch++) for (uint32_t r = 0; r < 4; r++) {
    const char *why; XnXmaDec *s = xnXmaOpen(rates[r], ch, &why); CHECK(s, "%s", why ? why : "");
    if (!s) break;
    uint8_t f[64]; int16_t o[1024]; uint32_t ok = 0, n = 0;
    for (uint32_t b = 24; b < 60; b++) { memset(f, 0, 64); put(f, 0, b, 15); put(f, 15, 1, 1); if (ch == 2) put(f, 31, 1, 1); if (!xnXmaFrame(s, f, b, o)) { ok = b; n++; } }
    CHECK(n == 1 && ok == (ch == 1 ? 31 : 36), "%u channels, %u Hz: %u lengths decode, the last %u", ch, rates[r], n, ok);
    xnXmaClose(s);
  }
  xma_kid_synth();
  if (!strcmp(argv[1], "-")) { printf("without streams: %d failures\n", fails); return fails != 0; }
  DIR *dir = opendir(argv[1]); struct dirent *e; uint32_t files = 0;
  while (dir && (e = readdir(dir))) {
    char b[256]; strlcpy(b, e->d_name, sizeof b); char *dot = strrchr(b, '.');
    if (!dot) continue;
    int is_x = !strcmp(dot, ".xma"), is_o = !strcmp(dot, ".opus"); *dot = 0;
    if (is_x) { xma(argv[1], b, strstr(b, "r24") ? 0 : strstr(b, "r44") || strstr(b, "odd") ? 2 : strstr(b, "r48") ? 3 : 1); files++; }
    if (is_o) { opus(argv[1], b, strstr(b, "stereo") ? 2 : 1); files++; }
  }
  if (dir) closedir(dir);
  CHECK(files, "no streams in %s", argv[1]);
  printf("%u streams, %d failures\n", files, fails);
  return fails != 0;
}
