// XApu's Opus decoder over libopus (BSD-3-Clause): 256 streams, one packet in, up to 960 frames of 48 kHz float out.
// A command is copied when it is accepted; a worker decodes in order, and a result is visible only after its samples.
// Commands (u32 kind, u32 stream): 1 open (+0x18 channels), 2 close, 3 decode (+0x20 frames to leave out at the start,
// +0x24 frames wanted, +0x28/+0x2c input bytes/pointer, +0x34/+0x38 output bytes/pointer), 5 reset. Result: kind,
// stream, +0x34 bytes of PCM.
#include "xnative_codec.h"
#include "kid_mode.h"
#include <opus.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define STREAMS 256u
#define QUEUE   2048u
#define MAX_FRAMES 5760 // 120 ms, the longest packet

typedef struct { uint8_t cmd[0x40]; } Cmd;
typedef struct { uint32_t kind, stream, bytes; } Res;
struct XnXapu {
  XnCodecMem m;
  uint64_t va, size;
  OpusDecoder *dec[STREAMS];
  uint32_t ch[STREAMS];
  Cmd q[QUEUE]; uint32_t qh, qn;
  Res r[QUEUE]; uint32_t rh, rn;
  uint32_t busy, nlog;
  KidMode *kid;               // Kid Mode (NULL: off), set under mu while no command runs
  KidVoice kv[STREAMS];       // touched by the worker, and by xnXapuSetKidMode while it holds the worker back
  int hold;
  XnXapuStats st;
  pthread_mutex_t mu;
  pthread_cond_t cv;
  pthread_t thr;
  int stop, threaded;
};

static uint32_t u32(const uint8_t *p, uint32_t o) { uint32_t v; memcpy(&v, p + o, 4); return v; }
static uint64_t u64(const uint8_t *p, uint32_t o) { uint64_t v; memcpy(&v, p + o, 8); return v; }
static int inside(XnXapu *x, uint64_t va, uint64_t n) { return va >= x->va && n <= x->size && va - x->va <= x->size - n; }

static void bad(XnXapu *x, const char *what, uint32_t stream, int v) {
  x->st.errors++;
  if (!x->m.log || x->nlog++ >= 40) return;
  char b[160];
  snprintf(b, sizeof b, "XApu stream %u: %s (%d)", stream, what, v);
  x->m.log(x->m.ctx, b);
}

static uint32_t run(XnXapu *x, const uint8_t *c, KidMode *k) {
  uint32_t kind = u32(c, 0), s = u32(c, 4);
  OpusDecoder **d = &x->dec[s];
  if (kind == 1) {
    uint32_t ch = u32(c, 0x18);
    if (*d) opus_decoder_destroy(*d);
    *d = NULL; x->st.opens++;
    int e = OPUS_BAD_ARG;
    if (ch == 1 || ch == 2) *d = opus_decoder_create(48000, (int)ch, &e);
    if (!*d) bad(x, "open failed", s, e);
    x->ch[s] = ch;
    if (__builtin_expect(k != NULL, 0)) kid_voice_open(k, &x->kv[s], 48000, ch, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
  } else if (kind == 2) {
    if (*d) opus_decoder_destroy(*d);
    *d = NULL; x->st.closes++;
  } else if (kind == 5) {
    if (*d) opus_decoder_ctl(*d, OPUS_RESET_STATE);
    if (__builtin_expect(k != NULL, 0)) kid_voice_open(k, &x->kv[s], 48000, x->ch[s], clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
  } else if (kind == 3) {
    static _Thread_local float pcm[MAX_FRAMES * 2];
    uint8_t in[4096];
    uint32_t n = u32(c, 0x28), cap = u32(c, 0x34), skip = u32(c, 0x20), want = u32(c, 0x24), ch = x->ch[s];
    uint64_t iv = u64(c, 0x2c), ov = u64(c, 0x38);
    x->st.packets++;
    if (!*d) { bad(x, "decode without open", s, 0); return 0; }
    if (!n || n > sizeof in || !inside(x, iv, n) || !inside(x, ov, cap) || x->m.read(x->m.ctx, iv, in, n)) {
      bad(x, "bad packet or buffer", s, (int)n); return 0;
    }
    if (__builtin_expect(k != NULL, 0) && !x->kv[s].keyed) kid_voice_key(k, &x->kv[s], 'O', in, n); // before any output
    int got = opus_decode_float(*d, in, (opus_int32)n, pcm, MAX_FRAMES, 0);
    if (got < 0) { bad(x, "packet did not decode", s, got); return 0; }
    if (skip >= (uint32_t)got) { if (skip > (uint32_t)got) x->st.short_skip++; return 0; }
    uint32_t f = (uint32_t)got - skip;
    if (f > want || f > cap / (4 * ch)) { bad(x, "more samples than the buffer holds", s, got); f = want < cap / (4 * ch) ? want : cap / (4 * ch); }
    float peak = 0;
    for (uint32_t k = skip * ch; k < (skip + f) * ch; k++) { float a = pcm[k] < 0 ? -pcm[k] : pcm[k]; if (a > peak) peak = a; }
    if (__builtin_expect(k != NULL, 0)) kid_mode_audio_process_f32(k, &x->kv[s], pcm + skip * ch, f);
    if (x->m.write(x->m.ctx, ov, pcm + skip * ch, (size_t)f * ch * 4)) { bad(x, "output not writable", s, 0); return 0; }
    x->st.frames += f;
    uint32_t p = peak >= 8 ? 262144 : (uint32_t)(peak * 32768);
    if (p > x->st.peak) x->st.peak = p;
    return f * ch * 4;
  } else bad(x, "unknown command", s, (int)kind);
  return 0;
}

static void *worker(void *arg) {
  XnXapu *x = arg;
  pthread_setname_np("opus decode");
  pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
  pthread_mutex_lock(&x->mu);
  for (;;) {
    while ((!x->qn || x->hold) && !x->stop) pthread_cond_wait(&x->cv, &x->mu);
    if (x->stop) break;
    Cmd c = x->q[x->qh];
    x->qh = (x->qh + 1) % QUEUE; x->qn--; x->busy = 1;
    KidMode *k = x->kid;
    pthread_mutex_unlock(&x->mu);
    uint32_t bytes = run(x, c.cmd, k);
    pthread_mutex_lock(&x->mu);
    x->busy = 0;
    x->r[(x->rh + x->rn) % QUEUE] = (Res){u32(c.cmd, 0), u32(c.cmd, 4), bytes}; // room kept by xnXapuEnqueue
    x->rn++;
  }
  pthread_mutex_unlock(&x->mu);
  return NULL;
}

XnXapu *xnXapuCreate(const XnCodecMem *mem, uint64_t va, uint64_t size) {
  XnXapu *x = calloc(1, sizeof *x);
  if (!x) return NULL;
  x->m = *mem; x->va = va; x->size = size;
  pthread_mutex_init(&x->mu, NULL);
  pthread_cond_init(&x->cv, NULL);
  x->threaded = pthread_create(&x->thr, NULL, worker, x) == 0;
  if (!x->threaded) { xnXapuDestroy(x); return NULL; }
  return x;
}
void xnXapuDestroy(XnXapu *x) {
  if (!x) return;
  pthread_mutex_lock(&x->mu); x->stop = 1; pthread_cond_signal(&x->cv); pthread_mutex_unlock(&x->mu);
  if (x->threaded) pthread_join(x->thr, NULL);
  for (uint32_t i = 0; i < STREAMS; i++) if (x->dec[i]) opus_decoder_destroy(x->dec[i]);
  pthread_cond_destroy(&x->cv); pthread_mutex_destroy(&x->mu);
  free(x);
}
int xnXapuEnqueue(XnXapu *x, uint64_t va) {
  Cmd c; memset(&c, 0, sizeof c);
  uint32_t head[2];
  if (x->m.read(x->m.ctx, va, head, 8) || head[1] >= STREAMS) return -1;
  size_t n = head[0] == 1 ? 0x1c : head[0] == 3 ? 0x40 : 12; // what the title writes for each kind
  if (x->m.read(x->m.ctx, va, c.cmd, n)) return -1;
  pthread_mutex_lock(&x->mu);
  int full = x->qn + x->rn + x->busy >= QUEUE;
  if (full) x->st.overflow++;
  else { x->q[(x->qh + x->qn) % QUEUE] = c; x->qn++; pthread_cond_signal(&x->cv); }
  pthread_mutex_unlock(&x->mu);
  return full ? -1 : 0;
}
uint32_t xnXapuResultCount(XnXapu *x) { pthread_mutex_lock(&x->mu); uint32_t n = x->rn; pthread_mutex_unlock(&x->mu); return n; }
int xnXapuDequeue(XnXapu *x, uint8_t out[80]) {
  pthread_mutex_lock(&x->mu);
  int have = x->rn > 0;
  if (have) {
    Res r = x->r[x->rh];
    x->rh = (x->rh + 1) % QUEUE; x->rn--;
    memset(out, 0, 80);
    memcpy(out, &r.kind, 4); memcpy(out + 4, &r.stream, 4); memcpy(out + 0x34, &r.bytes, 4);
  }
  pthread_mutex_unlock(&x->mu);
  return have;
}
void xnXapuSetKidMode(XnXapu *x, struct KidMode *k) {
  if (!x) return;
  pthread_mutex_lock(&x->mu);
  x->hold++;           // the worker starts nothing new
  while (x->busy) {    // a decode in progress still has the old value: wait for it (rare: setup, exit, the player's switch)
    pthread_mutex_unlock(&x->mu);
    usleep(100);
    pthread_mutex_lock(&x->mu);
  }
  if (x->kid != k)     // as xnXmaSetKidMode
    for (uint32_t i = 0; i < STREAMS; i++) {
      memset(&x->kv[i], 0, sizeof x->kv[i]);
      if (k && x->dec[i]) { kid_voice_open(k, &x->kv[i], 48000, x->ch[i], clock_gettime_nsec_np(CLOCK_UPTIME_RAW)); x->kv[i].keyed = 1; }   // its first packet is gone
    }
  x->kid = k;
  x->hold--;
  pthread_cond_signal(&x->cv);
  pthread_mutex_unlock(&x->mu);
}
XnXapuStats xnXapuStats(XnXapu *x) { // counters of the worker: a torn read costs a log line its exactness, nothing else
  XnXapuStats s = x->st; x->st.peak = 0; return s;
}
