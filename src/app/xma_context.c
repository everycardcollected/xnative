// XMA2 decode contexts: 64 bytes each, shared with the title, as the title's own code writes and reads them.
//  0 [11:0] packets in buffer 0, [19:12] loop count (255: for ever), [20]/[21] buffer 0/1 valid,
//    [26:22] output ring size, [31:27] output write position (256-byte blocks)
//  1 [11:0] packets in buffer 1, [13:12] last subframe of the loop end frame, [19:17] subframes skipped in the loop
//    start frame, [26:24] subframes skipped in the first frame, [28:27] rate, [29] stereo, [31] the ring has room
//  2/3/4 [25:0] bit offsets: next frame, loop start frame, loop end frame; 4 [31] current buffer
//  5/6 input buffers, 7 output ring, 8 work area (addresses of the decode hardware); 9 [4:0] output read position
// Write position == read position means empty while 1[31] is set and full when it is clear.
// The title copies the work area from one context to the next to carry the overlap between two pieces of a stream. The
// overlap itself is in the decoder, so the work area holds the decoder's number and a context that finds another's
// number there takes that decoder over.
#include "xnative_codec.h"
#include "kid_mode.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define PKT_BITS 16384u
#define MAGIC    0x584e584d41444543ull

typedef struct {
  XnXmaDec *dec;
  uint32_t rate, ch;
  uint64_t id;          // what the work area says while this decoder belongs to it; 0 = no history
  int enabled, started, stalled;
  int ended;            // ran dry (an `end`) and was not resumed in place: the next adoption starts a new clip
  uint32_t dry;         // frames in a row that gave the title nothing
  uint32_t skip;        // subframes to leave out of the next frame
  uint32_t have, at;    // pcm bytes decoded / written
  KidVoice kv;          // Kid Mode state of the stream this decoder plays (moves with the decoder on adoption)
  uint8_t pcm[XN_XMA_FRAME * 4];
} Ctx;

struct XnXma {
  XnCodecMem m;
  uint64_t va;
  uint32_t n;
  Ctx *c;
  uint64_t next_id;
  KidMode *kid;         // NULL: Kid Mode off (the default); read and written under mu
  XnXmaStats st;
  uint32_t nlog;
  pthread_mutex_t mu;
  pthread_cond_t cv;
  pthread_t thr;
  int worker, stop, work;
};

static void say(XnXma *x, const char *fmt, uint32_t i, const char *why, uint32_t v) {
  char b[320];
  if (!x->m.log || x->nlog++ >= 40) return;
  snprintf(b, sizeof b, fmt, i, why, v);
  x->m.log(x->m.ctx, b);
}
// The title writes these words while we decode, a second buffer's valid bit above all, and takes no lock of ours. So only our own bits of word k are
// changed, not the word of the copy `w` put back.
static void own(XnXma *x, uint32_t i, const uint32_t *w, uint32_t k, uint32_t mask, uint32_t v) {
  uint32_t found = w[k];
  if (!x->m.change(x->m.ctx, x->va + i * 64ull + k * 4, mask, v, &found) && ((found ^ w[k]) & ~mask)) x->st.late++;
}

static uint32_t bit(const uint8_t *p, uint32_t at) { return p[at >> 3] >> (7 - (at & 7)) & 1; }

typedef struct { XnXma *x; const uint32_t *w; uint32_t buf; uint64_t va[2]; uint32_t n[2]; uint8_t p[2048]; uint32_t in, pk; int ok; } In;
static int load(In *t, uint32_t b, uint32_t k) {
  if (t->ok && t->in == b && t->pk == k) return 0;
  t->ok = 0;
  if (!(t->w[0] >> (20 + b) & 1) || k >= t->n[b] || !t->va[b]) return -1;
  if (t->x->m.read(t->x->m.ctx, t->va[b] + k * 2048ull, t->p, 2048)) return -1;
  t->in = b; t->pk = k; t->ok = 1;
  return 0;
}
static uint32_t count(const uint8_t *p) { return p[0] >> 2; }
static uint32_t first(const uint8_t *p) { return 32u + ((uint32_t)(p[0] & 3) << 13 | (uint32_t)p[1] << 5 | p[2] >> 3); }

// The first frame at or after `off` of the current buffer: its bits and where the next one starts (UINT32_MAX: not in
// this buffer). Frames chain through the packets; every packet says where the first frame that starts in it is, how many
// do, and how many packets of other streams follow it. -1: there is none.
typedef struct { uint32_t off, next, bits; } Frame;
static int at_frame(In *t, uint32_t off, Frame *f) {
  int hit = 0;
  for (uint32_t k = off / PKT_BITS; k < t->n[t->buf] && !load(t, t->buf, k); ) {
    uint32_t c = count(t->p), o = first(t->p), step = 1u + t->p[3];
    for (uint32_t j = 0; j < c && o < PKT_BITS; j++) {
      uint32_t a = k * PKT_BITS + o, len = 0, kk = k, oo = o;
      if (hit) { f->next = a; return 0; }
      for (uint32_t b = 0; b < 15; b++, oo++) { // the length can itself continue in the next packet
        if (oo == PKT_BITS) { kk = k + step; oo = 32; if (load(t, t->buf, kk)) { len = 0; break; } }
        len = len << 1 | bit(t->p, oo);
      }
      if (kk != k && load(t, t->buf, k)) return -1;
      if (a >= off) { hit = 1; f->off = a; f->bits = len; f->next = UINT32_MAX; }
      if (len < 24) break;
      o += len; // past the end: the next frame is in the next packet
    }
    k += step;
  }
  return hit ? 0 : -1;
}

static int bits_of(In *t, uint32_t off, uint32_t n, uint8_t *out) {
  uint32_t b = t->buf, k = off / PKT_BITS, o = off % PKT_BITS;
  memset(out, 0, (XN_XMA_MAX_FRAME_BITS + 7) / 8 + 8);
  for (uint32_t i = 0; i < n; i++, o++) {
    if (o == PKT_BITS) {
      if (load(t, b, k)) return -1;
      k += 1u + t->p[3]; o = 32;
      if (k >= t->n[b]) { k = 0; b ^= 1; } // a frame can end in the other buffer
    }
    if (load(t, b, k)) return -1;
    out[i >> 3] |= (uint8_t)(bit(t->p, o) << (7 - (i & 7)));
  }
  return 0;
}

static int token(XnXma *x, uint32_t work, uint64_t *id) {
  uint64_t v[2] = {0, 0}, va = x->m.apu_va(x->m.ctx, work);
  if (!va || x->m.read(x->m.ctx, va, v, 16) || v[0] != MAGIC) return -1;
  *id = v[1];
  return 0;
}

// The first frame after an enable: whose overlap is it decoded with?
static int begin(XnXma *x, uint32_t i, const uint32_t *w, In *t) {
  static const uint32_t rates[4] = {24000, 32000, 44100, 48000};
  Ctx *c = &x->c[i];
  uint32_t rate = rates[w[1] >> 27 & 3], ch = (w[1] >> 29 & 1) + 1;
  uint64_t id = 0;
  if (!token(x, w[8], &id) && id) {
    for (uint32_t k = 0; k < x->n; k++) {
      Ctx *o = &x->c[k];
      if (o->id != id || !o->dec || o->rate != rate || o->ch != ch || (k != i && o->enabled)) continue;
      if (k != i) {
        XnXmaDec *d = c->dec; c->dec = o->dec; o->dec = d;
        uint32_t r = c->rate, h = c->ch; c->rate = o->rate; c->ch = o->ch; o->rate = r; o->ch = h;
        if (__builtin_expect(x->kid != NULL, 0)) { KidVoice kv = c->kv; c->kv = o->kv; o->kv = kv; } // keeps counter and key
        int e = c->ended; c->ended = o->ended; o->ended = e;
        o->id = 0; c->id = id;
        x->st.adopted++;
      }
      // Kid Mode: the stream ended and is re-enabled on the same work area, so a new clip starts. Re-open the voice (fresh open_ns for the A2 window)
      // and re-key it. Decoder state and the output are untouched.
      if (__builtin_expect(x->kid != NULL, 0) && c->ended) {
        kid_voice_open(x->kid, &c->kv, rate, ch, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
        if (!load(t, t->buf, 0)) kid_voice_key(x->kid, &c->kv, 'X', t->p, 2048);
      }
      c->ended = 0;
      return 0;
    }
  }
  if (c->dec && (c->rate != rate || c->ch != ch)) { xnXmaClose(c->dec); c->dec = NULL; }
  if (c->dec) xnXmaReset(c->dec);
  else {
    const char *why = NULL;
    if (!(c->dec = xnXmaOpen(rate, ch, &why))) { say(x, "XMA context %u: %s (%u Hz): silent", i, why, rate); return -1; }
  }
  c->rate = rate; c->ch = ch;
  // A start in the middle of a piece: the frame before it is in the same buffer and gives the overlap.
  Frame f;
  uint8_t b[4104]; int16_t pcm[XN_XMA_FRAME * 2];
  uint32_t off = w[2] & 0x3ffffff, n = 0;
  if (!at_frame(t, 32, &f) && f.off < off) {
    while (f.next < off && n++ < 1u << 16 && !at_frame(t, f.next, &f)) {}
    if (f.next == off && !bits_of(t, f.off, f.bits, b)) xnXmaFrame(c->dec, b, f.bits, pcm);
  }
  c->id = ++x->next_id;
  c->ended = 0;
  if (__builtin_expect(x->kid != NULL, 0)) { // a new stream: reset the voice, key it on its buffer's first packet
    kid_voice_open(x->kid, &c->kv, rate, ch, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
    if (!load(t, t->buf, 0)) kid_voice_key(x->kid, &c->kv, 'X', t->p, 2048);
  }
  uint64_t v[2] = {MAGIC, c->id}, va = x->m.apu_va(x->m.ctx, w[8]);
  if (va) x->m.write(x->m.ctx, va, v, 16);
  return 0;
}

static void halt(XnXma *x, uint32_t i) { if (x->c[i].enabled) { x->c[i].enabled = 0; x->st.enabled--; } }

// One step of one context: hand out what is decoded, or decode one frame. 1: something was done.
static int step(XnXma *x, uint32_t i) {
  Ctx *c = &x->c[i];
  uint32_t w[16];
  if (!c->enabled || x->m.read(x->m.ctx, x->va + i * 64ull, w, 64)) return 0;
  uint32_t size = w[0] >> 22 & 31, wr = w[0] >> 27, rd = w[9] & 31;
  if (!size || wr >= size || rd >= size) return 0;
  if (c->at < c->have) {
    uint64_t out = x->m.apu_va(x->m.ctx, w[7]);
    uint32_t room = wr == rd ? (w[1] >> 31 ? size : 0) : (rd + size - wr) % size, n = (c->have - c->at) / 256;
    if (n > room) n = room;
    if (!n || !out) return 0;
    for (uint32_t k = 0; k < n; k++)
      if (x->m.write(x->m.ctx, out + ((wr + k) % size) * 256ull, c->pcm + c->at + k * 256, 256)) return 0;
    c->at += n * 256;
    wr = (wr + n) % size;
    x->st.blocks += n;
    atomic_thread_fence(memory_order_release); // the samples are there before the position says so
    if (wr == rd) own(x, i, w, 1, 0x80000000u, 0);
    own(x, i, w, 0, 0xf8000000u, wr << 27);
    return 1;
  }
  uint32_t buf = w[4] >> 31;
  if (!(w[0] >> (20 + buf) & 1)) {
    if (!c->stalled) { c->stalled = 1; x->st.ends++; c->ended = 1; }
    return 0;
  }
  c->stalled = 0;
  if (c->started) c->ended = 0; // resumed in place after running dry: the same clip goes on
  In t = {.x = x, .w = w, .buf = buf, .n = {w[0] & 0xfff, w[1] & 0xfff}};
  t.va[0] = x->m.apu_va(x->m.ctx, w[5]); t.va[1] = x->m.apu_va(x->m.ctx, w[6]);
  if (!c->started) {
    if (begin(x, i, w, &t)) { halt(x, i); x->st.errors++; return 0; }
    c->started = 1;
    c->skip = w[1] >> 24 & 7;
  }
  Frame f;
  uint8_t b[4104];
  uint32_t off = w[2] & 0x3ffffff, loops = w[0] >> 12 & 255, lend = w[4] & 0x3ffffff;
  if (at_frame(&t, off, &f)) {
    if (!t.va[buf]) { halt(x, i); x->st.errors++; say(x, "XMA context %u: %s 0x%08x is not mapped", i, "input", w[5 + buf]); return 0; }
    goto done_buffer;
  }
  if (bits_of(&t, f.off, f.bits, b) || xnXmaFrame(c->dec, b, f.bits, (int16_t *)(void *)c->pcm)) {
    memset(c->pcm, 0, sizeof c->pcm);
    x->st.errors++;
    say(x, "XMA context %u: %sframe of %u bits did not decode", i, "", f.bits);
  }
  x->st.frames++;
  uint32_t last = 4, skip = c->skip > 4 ? 4 : c->skip, sub = 256u * c->ch;
  c->skip = 0;
  int looped = loops && lend && f.off == lend;
  if (looped) { last = (w[1] >> 12 & 3) + 1; if (last < skip) last = skip; }
  c->at = skip * sub; c->have = last * sub;
  c->dry = c->at < c->have ? 0 : c->dry + 1;
  if (c->dry > 1024) { halt(x, i); x->st.errors++; say(x, "XMA context %u: %sloop without samples", i, "", 0); return 0; }
  for (uint32_t k = c->at; k + 1 < c->have; k += 2) {
    int32_t v = (int16_t)(c->pcm[k] | c->pcm[k + 1] << 8);
    if (v < 0) v = -v;
    if ((uint32_t)v > x->st.peak) x->st.peak = (uint32_t)v;
  }
  if (__builtin_expect(x->kid != NULL, 0) && c->at < c->have)
    kid_mode_audio_process_i16(x->kid, &c->kv, (int16_t *)(void *)(c->pcm + c->at), (c->have - c->at) / (2 * c->ch));
  if (looped) {
    c->skip = w[1] >> 17 & 7;
    x->st.loops++;
    if (loops != 255) own(x, i, w, 0, 0xff000u, (loops - 1) << 12);
    own(x, i, w, 2, 0x3ffffffu, w[3]);
    return 1;
  }
  if (f.next != UINT32_MAX) { own(x, i, w, 2, 0x3ffffffu, f.next); return 1; }
done_buffer:
  own(x, i, w, 2, 0x3ffffffu, 32);
  own(x, i, w, 4, 0x80000000u, ~w[4]);
  own(x, i, w, 0, 1u << (20 + buf), 0);
  return 1;
}

static int pass(XnXma *x) { // one step of every context
  int any = 0;
  for (uint32_t i = 0; i < x->n; i++) {
    if (!x->c[i].enabled) continue;
    any |= step(x, i);
    if (!x->worker) continue;
    pthread_mutex_unlock(&x->mu); // a command of the title waits for one frame at most
    pthread_mutex_lock(&x->mu);
    if (x->stop) return 0;
  }
  return any;
}

static void *worker(void *arg) {
  XnXma *x = arg;
  pthread_setname_np("xma decode");
  pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
  pthread_mutex_lock(&x->mu);
  while (!x->stop) {
    x->work = 0;
    if (pass(x) || x->work) continue;
    if (x->stop) break;
    if (!x->st.enabled) { while (!x->work && !x->stop) pthread_cond_wait(&x->cv, &x->mu); continue; }
    struct timespec t = {0, 4000000}; // the title can hand over a second buffer without a command
    if (!x->work) pthread_cond_timedwait_relative_np(&x->cv, &x->mu, &t);
  }
  pthread_mutex_unlock(&x->mu);
  return NULL;
}

XnXma *xnXmaCreate(const XnCodecMem *mem, uint64_t va, uint32_t n, int threaded) {
  XnXma *x = calloc(1, sizeof *x);
  if (!x || !(x->c = calloc(n ? n : 1, sizeof *x->c))) { free(x); return NULL; }
  x->m = *mem; x->va = va; x->n = n;
  pthread_mutex_init(&x->mu, NULL);
  pthread_cond_init(&x->cv, NULL);
  x->worker = threaded && pthread_create(&x->thr, NULL, worker, x) == 0;
  return x;
}
void xnXmaDestroy(XnXma *x) {
  if (!x) return;
  pthread_mutex_lock(&x->mu); x->stop = 1; pthread_cond_signal(&x->cv); pthread_mutex_unlock(&x->mu);
  if (x->worker) pthread_join(x->thr, NULL);
  for (uint32_t i = 0; i < x->n; i++) xnXmaClose(x->c[i].dec);
  pthread_cond_destroy(&x->cv); pthread_mutex_destroy(&x->mu);
  free(x->c); free(x);
}
void xnXmaEnable(XnXma *x, uint32_t i) {
  if (i >= x->n) return;
  pthread_mutex_lock(&x->mu);
  Ctx *c = &x->c[i];
  if (!c->enabled) { c->enabled = 1; c->started = c->stalled = 0; c->have = c->at = c->skip = 0; x->st.enables++; x->st.enabled++; }
  x->work = 1; pthread_cond_signal(&x->cv);
  pthread_mutex_unlock(&x->mu);
}
void xnXmaDisable(XnXma *x, uint32_t i) {
  if (i >= x->n) return;
  pthread_mutex_lock(&x->mu);
  halt(x, i);
  pthread_mutex_unlock(&x->mu);
}
void xnXmaAdvance(XnXma *x, uint32_t i, uint32_t blocks) {
  if (i >= x->n || !blocks) return;
  pthread_mutex_lock(&x->mu);
  uint32_t w[16];
  if (!x->m.read(x->m.ctx, x->va + i * 64ull, w, 64)) {
    uint32_t size = w[0] >> 22 & 31;
    if (size) {
      own(x, i, w, 9, 31u, ((w[9] & 31) + blocks) % size);
      own(x, i, w, 1, 0x80000000u, 0x80000000u);
    }
  }
  x->work = 1; pthread_cond_signal(&x->cv);
  pthread_mutex_unlock(&x->mu);
}
void xnXmaRun(XnXma *x) { pthread_mutex_lock(&x->mu); while (pass(x)) {} pthread_mutex_unlock(&x->mu); }
int xnXmaLetGo(XnXma *x, uint32_t apu, uint32_t size, void (*gone)(void *arg), void *arg) {
  int used = 0;
  pthread_mutex_lock(&x->mu); // no step is between looking an address up and using it
  for (uint32_t i = 0; i < x->n && !used; i++) {
    uint32_t w[16] = {0};
    if (!x->c[i].enabled) continue;
    used = x->m.read(x->m.ctx, x->va + i * 64ull, w, 64) != 0;
    for (uint32_t k = 5; k <= 8; k++) used |= w[k] - apu < size; // both inputs, the ring, the work area
  }
  if (!used) gone(arg);
  pthread_mutex_unlock(&x->mu);
  return !used;
}
void xnXmaSetKidMode(XnXma *x, struct KidMode *k) {
  if (!x) return;
  pthread_mutex_lock(&x->mu); // every step runs under mu
  if (x->kid != k)            // a voice points into the word table of the old one; what plays now goes on under the new one, without a key
    for (uint32_t i = 0; i < x->n; i++) {
      Ctx *c = &x->c[i];
      memset(&c->kv, 0, sizeof c->kv);
      if (k && c->dec) kid_voice_open(k, &c->kv, c->rate, c->ch, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
    }
  x->kid = k;
  pthread_mutex_unlock(&x->mu);
}
XnXmaStats xnXmaStats(XnXma *x) { pthread_mutex_lock(&x->mu); XnXmaStats s = x->st; x->st.peak = 0; pthread_mutex_unlock(&x->mu); return s; }
