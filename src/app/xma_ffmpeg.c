// XMA2 frame decoder over FFmpeg's libavcodec, loaded at run time. This is the only file that touches FFmpeg.
//
// Licence: FFmpeg is LGPL-2.1-or-later, but the Homebrew build loaded here is configured --enable-gpl --enable-version3,
// so the process that loads it is a GPL-3.0-or-later combination. A build for distribution needs an LGPL libavcodec.
//
// XMA2 is WMA Pro with a fixed configuration and other packets. FFmpeg's xma2 decoder takes whole packets and holds
// back 4,160 samples, which a 23-block output ring cannot wait for. Its wmapro decoder shares the frame decoder and
// returns each frame at once, so each XMA frame is put in a WMA Pro packet of its own.
#include "xnative_codec.h"
#include <dlfcn.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <libavcodec/avcodec.h>

#define PACKET      2048u   // log2(2048) + 4 = 15: the frame length field an XMA frame starts with
#define HEAD_BITS   21u     // sequence 4, reserved 2, bits of the previous frame 15
#define FLAGS       0x10d6u // XMA's decode flags: 512-sample frames, up to 4 subframes, length prefix, range control

static struct {
  const AVCodec *(*find)(enum AVCodecID);
  AVCodecContext *(*alloc)(const AVCodec *);
  int (*open)(AVCodecContext *, const AVCodec *, AVDictionary **);
  void (*free_ctx)(AVCodecContext **);
  int (*send)(AVCodecContext *, const AVPacket *);
  int (*receive)(AVCodecContext *, AVFrame *);
  void (*flush)(AVCodecContext *);
  AVPacket *(*packet)(void);
  void (*free_packet)(AVPacket **);
  unsigned (*version)(void);
  AVFrame *(*frame)(void);
  void (*free_frame)(AVFrame **);
  void *(*mallocz)(size_t);
  void (*layout)(AVChannelLayout *, int);
  void (*log_level)(int);
  const AVCodec *codec;
  const char *why;
} ff;

static void load(void) {
  ff.why = "libavcodec is not installed (brew install ffmpeg)";
#define STR2(x) #x
#define STR(x) STR2(x)
#define LIB(n, v) (dlopen("/opt/homebrew/opt/ffmpeg/lib/" n "." STR(v) ".dylib", RTLD_NOW | RTLD_LOCAL))
  void *c = LIB("libavcodec", LIBAVCODEC_VERSION_MAJOR), *u = LIB("libavutil", LIBAVUTIL_VERSION_MAJOR);
  if (!c || !u) { const char *e = dlerror(); static char m[600]; if (e) { strlcpy(m, e, sizeof m); ff.why = m; } return; }
  ff.why = "libavcodec lacks a function this decoder needs";
#define SYM(l, f, n) if (!(*(void **)(&ff.f) = dlsym(l, n))) return
  SYM(c, find, "avcodec_find_decoder"); SYM(c, alloc, "avcodec_alloc_context3"); SYM(c, open, "avcodec_open2");
  SYM(c, free_ctx, "avcodec_free_context"); SYM(c, send, "avcodec_send_packet"); SYM(c, receive, "avcodec_receive_frame");
  SYM(c, flush, "avcodec_flush_buffers"); SYM(c, packet, "av_packet_alloc"); SYM(c, free_packet, "av_packet_free");
  SYM(c, version, "avcodec_version"); SYM(u, frame, "av_frame_alloc"); SYM(u, free_frame, "av_frame_free");
  SYM(u, mallocz, "av_mallocz"); SYM(u, layout, "av_channel_layout_default"); SYM(u, log_level, "av_log_set_level");
  if (ff.version() >> 16 != LIBAVCODEC_VERSION_MAJOR) { ff.why = "libavcodec's major version is not the one this was built for"; return; }
  ff.log_level(AV_LOG_QUIET);
  if (!(ff.codec = ff.find(AV_CODEC_ID_WMAPRO))) { ff.why = "libavcodec has no wmapro decoder"; return; }
  ff.why = NULL;
}

struct XnXmaDec {
  AVCodecContext *c;
  AVPacket *p;
  AVFrame *f;
  uint32_t ch, seq;
  uint8_t data[PACKET * 2 + AV_INPUT_BUFFER_PADDING_SIZE];
};

static uint32_t get(const uint8_t *p, uint32_t *at, uint32_t n) {
  uint32_t v = 0;
  while (n--) { v = v << 1 | (p[*at >> 3] >> (7 - (*at & 7)) & 1); ++*at; }
  return v;
}
static void put(uint8_t *p, uint32_t at, uint32_t v, uint32_t n) { // into zeroed bytes
  while (n--) { if (v >> n & 1) p[at >> 3] |= (uint8_t)(0x80 >> (at & 7)); at++; }
}
static void copy(uint8_t *d, uint32_t at, const uint8_t *s, uint32_t from, uint32_t n) {
  while (n) { uint32_t k = n > 24 ? 24 : n, v = get(s, &from, k); put(d, at, v, k); at += k; n -= k; }
}

static int submit(XnXmaDec *d) { // the packet in d->data; 1: a frame of 512 samples is in d->f, 0: none, < 0: error
  d->p->data = d->data; d->p->size = (int)PACKET;
  d->seq = (d->seq + 1) & 15;
  int r = ff.send(d->c, d->p);
  if (r < 0) return r;
  r = ff.receive(d->c, d->f);
  if (r == AVERROR(EAGAIN)) return 0;
  return r < 0 ? r : 1;
}

// wmapro drops the first frame after a reset, and takes its window from the previous frame. A frame with no coefficients
// goes first: it is the one dropped, and what it leaves for the next frame is silence.
static void prime(XnXmaDec *d) {
  memset(d->data, 0, sizeof d->data);
  put(d->data, 0, d->seq, 4);
  // Length, then one layout for all channels; zeros after that mean one subframe, no trim, no extension and, for each
  // channel, no coefficients. With two channels the pair transform comes before those: it covers every band.
  put(d->data, HEAD_BITS, d->ch == 1 ? 31 : 36, 15);
  put(d->data, HEAD_BITS + 15, 1, 1);
  if (d->ch == 2) put(d->data, HEAD_BITS + 31, 1, 1);
  submit(d);
}

XnXmaDec *xnXmaOpen(uint32_t rate, uint32_t ch, const char **why) {
  static pthread_once_t once = PTHREAD_ONCE_INIT;
  pthread_once(&once, load);
  *why = ff.why;
  if (ff.why) return NULL;
  *why = "libavcodec refused the stream format";
  if (ch < 1 || ch > 2) return NULL;
  XnXmaDec *d = calloc(1, sizeof *d);
  if (!d) return NULL;
  d->ch = ch;
  d->c = ff.alloc(ff.codec); d->p = ff.packet(); d->f = ff.frame();
  if (!d->c || !d->p || !d->f) { xnXmaClose(d); return NULL; }
  d->c->sample_rate = (int)rate;
  d->c->block_align = (int)PACKET;
  d->c->bit_rate = 0;
  d->c->flags2 |= AV_CODEC_FLAG2_SKIP_MANUAL;
  d->c->thread_count = 1;
  ff.layout(&d->c->ch_layout, (int)ch);
  if (!(d->c->extradata = ff.mallocz(18 + AV_INPUT_BUFFER_PADDING_SIZE))) { xnXmaClose(d); return NULL; }
  d->c->extradata_size = 18;
  d->c->extradata[0] = 16;                       // bits per sample
  d->c->extradata[2] = ch == 1 ? 4 : 3;          // channel mask
  d->c->extradata[14] = FLAGS & 255; d->c->extradata[15] = FLAGS >> 8;
  if (ff.open(d->c, ff.codec, NULL) < 0) { xnXmaClose(d); return NULL; }
  prime(d);
  *why = NULL;
  return d;
}

void xnXmaClose(XnXmaDec *d) {
  if (!d) return;
  if (d->c) ff.free_ctx(&d->c);
  if (d->p) ff.free_packet(&d->p);
  if (d->f) ff.free_frame(&d->f);
  free(d);
}

void xnXmaReset(XnXmaDec *d) { ff.flush(d->c); d->seq = 0; prime(d); }

// Where the frame's trim flag is. The fields before it: the layout of the subframes (one subframe length per group of
// channels that start at the same sample), the post-processing matrix (more than one channel) and the range control.
static int trim_flag(const uint8_t *p, uint32_t bits, uint32_t ch, uint32_t *out) {
  uint32_t at = 15, len[2] = {0, 0}, fixed = get(p, &at, 1);
  for (;;) {
    uint32_t lo = XN_XMA_FRAME, n = 0, in[2] = {0, 0};
    for (uint32_t c = 0; c < ch; c++) if (len[c] < lo) lo = len[c];
    if (lo >= XN_XMA_FRAME) break;
    for (uint32_t c = 0; c < ch; c++) n += len[c] == lo;
    for (uint32_t c = 0; c < ch; c++)
      if (len[c] == lo) in[c] = fixed || n == 1 || lo == XN_XMA_FRAME - 128 ? 1 : get(p, &at, 1);
    uint32_t sub = lo == XN_XMA_FRAME - 128 ? 128 : get(p, &at, 1) ? XN_XMA_FRAME >> (1 + get(p, &at, 1)) : XN_XMA_FRAME;
    if (!in[0] && !in[1]) return -1;
    for (uint32_t c = 0; c < ch; c++) if (in[c] && (len[c] += sub) > XN_XMA_FRAME) return -1;
    if (at + 64 > bits + 512) return -1;
  }
  if (ch > 1 && get(p, &at, 1) && get(p, &at, 1)) at += 4 * ch * ch;
  *out = at + 8;
  return *out < bits ? 0 : -1;
}

int xnXmaFrame(XnXmaDec *d, const uint8_t *frame, uint32_t bits, int16_t *pcm) {
  memset(pcm, 0, XN_XMA_FRAME * d->ch * 2);
  if (bits < 24 || bits > PACKET * 8 - HEAD_BITS) return -1;
  // The decode hardware returns 512 samples for every frame; the title trims. So the frame goes in without its trim fields.
  uint32_t flag = 0, cut = 0, at;
  if (trim_flag(frame, bits, d->ch, &flag)) return -1;
  at = flag;
  if (get(frame, &at, 1)) {
    if (get(frame, &at, 1)) at += 10;
    if (get(frame, &at, 1)) at += 10;
    cut = at - flag - 1;
  } else at = flag + 1;
  if (at >= bits) return -1;
  memset(d->data, 0, sizeof d->data);
  put(d->data, 0, d->seq, 4);
  put(d->data, HEAD_BITS, bits - cut, 15);
  copy(d->data, HEAD_BITS + 15, frame, 15, flag - 15);
  copy(d->data, HEAD_BITS + flag + 1, frame, at, bits - at - 1); // the last bit, "another frame follows", stays 0
  int r = submit(d);
  if (r <= 0 || d->f->nb_samples != (int)XN_XMA_FRAME) { xnXmaReset(d); return -1; }
  for (uint32_t c = 0; c < d->ch; c++) {
    const float *s = (const float *)(const void *)d->f->extended_data[c];
    for (uint32_t k = 0; k < XN_XMA_FRAME; k++) {
      float v = s[k] * 32768.0f;
      pcm[k * d->ch + c] = v >= 32767.0f ? 32767 : v <= -32768.0f ? -32768 : (int16_t)lrintf(v);
    }
  }
  return 0;
}
