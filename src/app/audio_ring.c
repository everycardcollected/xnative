// Lock-free PCM ring, XAudio2_9 mastering/source voices, plus the AcpHal / xapu / chad entry points.

#include "xnative_audio.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

const GUID IID_IXAudio2 = {
  0x2b02e3cfu, 0x2e0bu, 0x4ec3u, {0xbeu, 0x45u, 0x1bu, 0x2au, 0x3fu, 0xe7u, 0x21u, 0x0du}
};

// 1. Lock-Free SPSC Float32 PCM Ring Buffer
static uint32_t next_pow2_u32(uint32_t v) {
  if (v < 64u) return 64u;
  v--;
  v |= v >> 1;
  v |= v >> 2;
  v |= v >> 4;
  v |= v >> 8;
  v |= v >> 16;
  return v + 1u;
}

int xnAudioRingInit(XnAudioRing *ring, uint32_t frame_capacity,
                    uint32_t channels, uint32_t sample_rate) {
  if (!ring || channels == 0 || channels > 8u || sample_rate == 0) return -1;
  memset(ring, 0, sizeof(*ring));
  uint32_t cap = next_pow2_u32(frame_capacity);
  float *buf = (float *)calloc((size_t)cap * (size_t)channels, sizeof(float));
  if (!buf) return -1;

  ring->samples = buf;
  ring->frame_capacity = cap;
  ring->frame_mask = cap - 1u;
  ring->channels = channels;
  ring->sample_rate = sample_rate;
  atomic_init(&ring->write_pos, 0u);
  atomic_init(&ring->read_pos, 0u);
  atomic_init(&ring->overruns, 0u);
  atomic_init(&ring->underruns, 0u);
  return 0;
}

void xnAudioRingDestroy(XnAudioRing *ring) {
  if (!ring) return;
  free(ring->samples);
  memset(ring, 0, sizeof(*ring));
}

void xnAudioRingReset(XnAudioRing *ring) {
  if (!ring) return;
  atomic_store_explicit(&ring->read_pos, 0u, memory_order_release);
  atomic_store_explicit(&ring->write_pos, 0u, memory_order_release);
}

uint32_t xnAudioRingAvailableRead(const XnAudioRing *ring) {
  if (!ring || !ring->samples) return 0u;
  uint64_t w = atomic_load_explicit(&ring->write_pos, memory_order_acquire);
  uint64_t r = atomic_load_explicit(&ring->read_pos, memory_order_acquire);
  return (w >= r) ? (uint32_t)(w - r) : 0u;
}

uint32_t xnAudioRingWrite(XnAudioRing *ring, const float *in_pcm, uint32_t frames) {
  if (!ring || !ring->samples || !in_pcm || frames == 0) return 0u;
  uint64_t w = atomic_load_explicit(&ring->write_pos, memory_order_relaxed);
  uint64_t r = atomic_load_explicit(&ring->read_pos, memory_order_acquire);
  uint32_t used = (uint32_t)(w - r);
  uint32_t avail = (used < ring->frame_capacity) ? (ring->frame_capacity - used) : 0u;

  uint32_t to_write = (frames <= avail) ? frames : avail;
  if (frames > avail) {
    atomic_fetch_add_explicit(&ring->overruns, (uint64_t)(frames - avail), memory_order_relaxed);
  }
  if (to_write == 0) return 0u;

  uint32_t ch = ring->channels;
  uint32_t start = (uint32_t)(w & ring->frame_mask);
  uint32_t first = ring->frame_capacity - start;
  if (first > to_write) first = to_write;

  memcpy(ring->samples + (size_t)start * ch, in_pcm, (size_t)first * ch * sizeof(float));
  if (to_write > first) {
    uint32_t second = to_write - first;
    memcpy(ring->samples, in_pcm + (size_t)first * ch, (size_t)second * ch * sizeof(float));
  }

  atomic_store_explicit(&ring->write_pos, w + to_write, memory_order_release);
  return to_write;
}

uint32_t xnAudioRingSkip(XnAudioRing *ring, uint32_t full, uint32_t keep) {
  const uint32_t avail = xnAudioRingAvailableRead(ring);
  if (avail <= full || avail <= keep) return 0u;
  atomic_fetch_add_explicit(&ring->read_pos, avail - keep, memory_order_release);
  return avail - keep;
}

uint32_t xnAudioRingRead(XnAudioRing *ring, float *out_pcm, uint32_t frames) {
  if (!ring || !ring->samples || !out_pcm || frames == 0) return 0u;
  uint64_t r = atomic_load_explicit(&ring->read_pos, memory_order_relaxed);
  uint64_t w = atomic_load_explicit(&ring->write_pos, memory_order_acquire);
  uint32_t avail = (w >= r) ? (uint32_t)(w - r) : 0u;
  uint32_t to_read = (frames <= avail) ? frames : avail;
  uint32_t ch = ring->channels;

  if (to_read > 0) {
    uint32_t start = (uint32_t)(r & ring->frame_mask);
    uint32_t first = ring->frame_capacity - start;
    if (first > to_read) first = to_read;

    memcpy(out_pcm, ring->samples + (size_t)start * ch, (size_t)first * ch * sizeof(float));
    if (to_read > first) {
      uint32_t second = to_read - first;
      memcpy(out_pcm + (size_t)first * ch, ring->samples, (size_t)second * ch * sizeof(float));
    }
    atomic_store_explicit(&ring->read_pos, r + to_read, memory_order_release);
  }

  if (to_read < frames) {
    uint32_t missing = frames - to_read;
    memset(out_pcm + (size_t)to_read * ch, 0, (size_t)missing * ch * sizeof(float));
    atomic_fetch_add_explicit(&ring->underruns, (uint64_t)missing, memory_order_relaxed);
  }
  return to_read;
}

// 2. XAudio2 Mastering & Source Voice State Machine
enum {
  XA_MAX_VOICES = 64,
  XA_MAX_CHANNELS = 8
};

typedef struct XaEngine XaEngine;
typedef struct XaMasterVoice XaMasterVoice;
typedef struct XaSourceVoice XaSourceVoice;

struct XaSourceVoice {
  const IXAudio2SourceVoiceVtbl *v;
  XaEngine *engine;
  XnWaveFormatEx fmt;
  uint32_t creation_flags;
  float volume;
  float channel_volumes[XA_MAX_CHANNELS];
  float freq_ratio;
  void *current_context;
  uint32_t q_count;
};

struct XaMasterVoice {
  const IXAudio2MasteringVoiceVtbl *v;
  XaEngine *engine;
  uint32_t channels;
  uint32_t sample_rate;
  float volume;
  float channel_volumes[XA_MAX_CHANNELS];
  XnAudioRing ring;
};

struct XaEngine {
  const IXAudio2Vtbl *v;
  _Atomic ULONG refcnt;
  pthread_mutex_t mu;
  XaMasterVoice *master;
  XaSourceVoice *voices[XA_MAX_VOICES];
  uint32_t voice_count;
};

// Shared Base Voice Helpers
static void xa_master_get_details(void *This, XAUDIO2_VOICE_DETAILS *d) {
  XaMasterVoice *m = (XaMasterVoice *)This;
  if (!d) return;
  memset(d, 0, sizeof(*d));
  d->InputChannels = m->channels;
  d->InputSampleRate = m->sample_rate;
}

static HRESULT xa_voice_noop_hr1(void *This, const void *a) { (void)This; (void)a; return S_OK; }
static HRESULT xa_voice_noop_hr2(void *This, uint32_t a, uint32_t b) { (void)This; (void)a; (void)b; return S_OK; }
static void xa_voice_get_eff_st(void *This, uint32_t i, int32_t *e) { (void)This; (void)i; if (e) *e = 0; }
static HRESULT xa_voice_set_eff_p(void *This, uint32_t i, const void *p, uint32_t sz, uint32_t op) {
  (void)This; (void)i; (void)p; (void)sz; (void)op; return S_OK;
}
static HRESULT xa_voice_get_eff_p(void *This, uint32_t i, void *p, uint32_t sz) {
  (void)This; (void)i; (void)p; (void)sz; return S_OK;
}
static HRESULT xa_voice_set_flt(void *This, const void *p, uint32_t op) { (void)This; (void)p; (void)op; return S_OK; }
static void xa_voice_get_flt(void *This, void *p) { (void)This; (void)p; }
static HRESULT xa_voice_set_oflt(void *This, IXAudio2Voice *d, const void *p, uint32_t op) {
  (void)This; (void)d; (void)p; (void)op; return S_OK;
}
static void xa_voice_get_oflt(void *This, IXAudio2Voice *d, void *p) { (void)This; (void)d; (void)p; }
static HRESULT xa_voice_set_mat(void *This, IXAudio2Voice *d, uint32_t sc, uint32_t dc, const float *m, uint32_t op) {
  (void)This; (void)d; (void)sc; (void)dc; (void)m; (void)op; return S_OK;
}
static void xa_voice_get_mat(void *This, IXAudio2Voice *d, uint32_t sc, uint32_t dc, float *m) {
  (void)This; (void)d; (void)sc; (void)dc; (void)m;
}

static HRESULT xa_master_set_vol(void *This, float vol, uint32_t op) {
  (void)op;
  XaMasterVoice *m = (XaMasterVoice *)This;
  pthread_mutex_lock(&m->engine->mu);
  m->volume = vol;
  pthread_mutex_unlock(&m->engine->mu);
  return S_OK;
}

static void xa_master_get_vol(void *This, float *vol) {
  XaMasterVoice *m = (XaMasterVoice *)This;
  if (!vol) return;
  pthread_mutex_lock(&m->engine->mu);
  *vol = m->volume;
  pthread_mutex_unlock(&m->engine->mu);
}

static HRESULT xa_master_set_ch_vol(void *This, uint32_t ch, const float *vols, uint32_t op) {
  (void)op;
  XaMasterVoice *m = (XaMasterVoice *)This;
  if (!vols || ch == 0 || ch > XA_MAX_CHANNELS) return E_INVALIDARG;
  pthread_mutex_lock(&m->engine->mu);
  for (uint32_t i = 0; i < ch; i++) m->channel_volumes[i] = vols[i];
  pthread_mutex_unlock(&m->engine->mu);
  return S_OK;
}

static void xa_master_get_ch_vol(void *This, uint32_t ch, float *vols) {
  XaMasterVoice *m = (XaMasterVoice *)This;
  if (!vols || ch == 0 || ch > XA_MAX_CHANNELS) return;
  pthread_mutex_lock(&m->engine->mu);
  for (uint32_t i = 0; i < ch; i++) vols[i] = m->channel_volumes[i];
  pthread_mutex_unlock(&m->engine->mu);
}

static void xa_master_destroy(void *This) {
  XaMasterVoice *m = (XaMasterVoice *)This;
  XaEngine *eng = m->engine;
  pthread_mutex_lock(&eng->mu);
  if (eng->master == m) eng->master = NULL;
  pthread_mutex_unlock(&eng->mu);
  xnAudioRingDestroy(&m->ring);
  free(m);
}

static HRESULT xa_master_get_ch_mask(void *This, DWORD *mask) {
  XaMasterVoice *m = (XaMasterVoice *)This;
  if (!mask) return E_POINTER;
  switch (m->channels) {
    case 1: *mask = 0x4u; break;   // SPEAKER_FRONT_CENTER
    case 2: *mask = 0x3u; break;   // SPEAKER_STEREO
    case 6: *mask = 0x3Fu; break;  // SPEAKER_5POINT1
    case 8: *mask = 0x63Fu; break; // SPEAKER_7POINT1_SURROUND
    default: *mask = 0x3u; break;
  }
  return S_OK;
}

static const IXAudio2MasteringVoiceVtbl g_xa_master_vtbl = {
  .GetVoiceDetails = xa_master_get_details,
  .SetOutputVoices = xa_voice_noop_hr1,
  .SetEffectChain = xa_voice_noop_hr1,
  .EnableEffect = xa_voice_noop_hr2,
  .DisableEffect = xa_voice_noop_hr2,
  .GetEffectState = xa_voice_get_eff_st,
  .SetEffectParameters = xa_voice_set_eff_p,
  .GetEffectParameters = xa_voice_get_eff_p,
  .SetFilterParameters = xa_voice_set_flt,
  .GetFilterParameters = xa_voice_get_flt,
  .SetOutputFilterParameters = xa_voice_set_oflt,
  .GetOutputFilterParameters = xa_voice_get_oflt,
  .SetVolume = xa_master_set_vol,
  .GetVolume = xa_master_get_vol,
  .SetChannelVolumes = xa_master_set_ch_vol,
  .GetChannelVolumes = xa_master_get_ch_vol,
  .SetOutputMatrix = xa_voice_set_mat,
  .GetOutputMatrix = xa_voice_get_mat,
  .DestroyVoice = xa_master_destroy,
  .GetChannelMask = xa_master_get_ch_mask
};

// Source Voice
static void xa_src_get_details(void *This, XAUDIO2_VOICE_DETAILS *d) {
  XaSourceVoice *sv = (XaSourceVoice *)This;
  if (!d) return;
  memset(d, 0, sizeof(*d));
  d->CreationFlags = sv->creation_flags;
  d->InputChannels = sv->fmt.nChannels;
  d->InputSampleRate = sv->fmt.nSamplesPerSec;
}

static HRESULT xa_src_set_vol(void *This, float vol, uint32_t op) {
  (void)op;
  XaSourceVoice *sv = (XaSourceVoice *)This;
  pthread_mutex_lock(&sv->engine->mu);
  sv->volume = vol;
  pthread_mutex_unlock(&sv->engine->mu);
  return S_OK;
}

static void xa_src_get_vol(void *This, float *vol) {
  XaSourceVoice *sv = (XaSourceVoice *)This;
  if (!vol) return;
  pthread_mutex_lock(&sv->engine->mu);
  *vol = sv->volume;
  pthread_mutex_unlock(&sv->engine->mu);
}

static HRESULT xa_src_set_ch_vol(void *This, uint32_t ch, const float *vols, uint32_t op) {
  (void)op;
  XaSourceVoice *sv = (XaSourceVoice *)This;
  if (!vols || ch == 0 || ch > XA_MAX_CHANNELS) return E_INVALIDARG;
  pthread_mutex_lock(&sv->engine->mu);
  for (uint32_t i = 0; i < ch; i++) sv->channel_volumes[i] = vols[i];
  pthread_mutex_unlock(&sv->engine->mu);
  return S_OK;
}

static void xa_src_get_ch_vol(void *This, uint32_t ch, float *vols) {
  XaSourceVoice *sv = (XaSourceVoice *)This;
  if (!vols || ch == 0 || ch > XA_MAX_CHANNELS) return;
  pthread_mutex_lock(&sv->engine->mu);
  for (uint32_t i = 0; i < ch; i++) vols[i] = sv->channel_volumes[i];
  pthread_mutex_unlock(&sv->engine->mu);
}

static void xa_src_destroy(void *This) {
  XaSourceVoice *sv = (XaSourceVoice *)This;
  XaEngine *eng = sv->engine;
  pthread_mutex_lock(&eng->mu);
  for (uint32_t i = 0; i < eng->voice_count; i++) {
    if (eng->voices[i] == sv) {
      eng->voices[i] = eng->voices[eng->voice_count - 1u];
      eng->voices[eng->voice_count - 1u] = NULL;
      eng->voice_count--;
      break;
    }
  }
  pthread_mutex_unlock(&eng->mu);
  free(sv);
}

static HRESULT xa_src_start(void *This, uint32_t flags, uint32_t op) {
  (void)flags; (void)op;
  XaSourceVoice *sv = (XaSourceVoice *)This;
  pthread_mutex_lock(&sv->engine->mu);
  pthread_mutex_unlock(&sv->engine->mu);
  return S_OK;
}

static HRESULT xa_src_stop(void *This, uint32_t flags, uint32_t op) {
  (void)flags; (void)op;
  XaSourceVoice *sv = (XaSourceVoice *)This;
  pthread_mutex_lock(&sv->engine->mu);
  pthread_mutex_unlock(&sv->engine->mu);
  return S_OK;
}

static HRESULT xa_src_submit_buffer(void *This, const XAUDIO2_BUFFER *buf, const void *wmwa) {
  (void)wmwa;
  XaSourceVoice *sv = (XaSourceVoice *)This;
  if (!buf || !buf->pAudioData || buf->AudioBytes == 0) return E_INVALIDARG;

  uint32_t frame_bytes = (uint32_t)sv->fmt.nChannels * ((uint32_t)sv->fmt.wBitsPerSample / 8u);
  if (frame_bytes == 0 || (buf->AudioBytes % frame_bytes) != 0) return XAUDIO2_E_INVALID_CALL;
  uint32_t total_frames = buf->AudioBytes / frame_bytes;
  uint32_t start = buf->PlayBegin;
  if (start >= total_frames || buf->PlayLength > total_frames - start) return XAUDIO2_E_INVALID_CALL;

  pthread_mutex_lock(&sv->engine->mu);
  if (sv->q_count >= XAUDIO2_MAX_QUEUED_BUFFERS) {
    pthread_mutex_unlock(&sv->engine->mu);
    return XAUDIO2_E_INVALID_CALL;
  }
  if (!sv->q_count) sv->current_context = buf->pContext;
  sv->q_count++;
  pthread_mutex_unlock(&sv->engine->mu);
  return S_OK;
}

static HRESULT xa_src_flush(void *This) {
  XaSourceVoice *sv = (XaSourceVoice *)This;
  pthread_mutex_lock(&sv->engine->mu);
  sv->q_count = 0;
  pthread_mutex_unlock(&sv->engine->mu);
  return S_OK;
}

static HRESULT xa_src_discontinuity(void *This) { (void)This; return S_OK; }
static HRESULT xa_src_exit_loop(void *This, uint32_t op) { (void)This; (void)op; return S_OK; }

static void xa_src_get_state(void *This, XAUDIO2_VOICE_STATE *st, uint32_t flags) {
  (void)flags;
  XaSourceVoice *sv = (XaSourceVoice *)This;
  if (!st) return;
  pthread_mutex_lock(&sv->engine->mu);
  st->BuffersQueued = sv->q_count;
  st->pCurrentBufferContext = (sv->q_count > 0) ? sv->current_context : NULL;
  st->SamplesPlayed = 0;
  pthread_mutex_unlock(&sv->engine->mu);
}

static HRESULT xa_src_set_freq(void *This, float ratio, uint32_t op) {
  (void)op;
  XaSourceVoice *sv = (XaSourceVoice *)This;
  if (ratio <= 0.0f) return E_INVALIDARG;
  pthread_mutex_lock(&sv->engine->mu);
  sv->freq_ratio = ratio;
  pthread_mutex_unlock(&sv->engine->mu);
  return S_OK;
}

static void xa_src_get_freq(void *This, float *ratio) {
  XaSourceVoice *sv = (XaSourceVoice *)This;
  if (!ratio) return;
  pthread_mutex_lock(&sv->engine->mu);
  *ratio = sv->freq_ratio;
  pthread_mutex_unlock(&sv->engine->mu);
}

static HRESULT xa_src_set_rate(void *This, uint32_t rate) {
  XaSourceVoice *sv = (XaSourceVoice *)This;
  if (rate == 0) return E_INVALIDARG;
  pthread_mutex_lock(&sv->engine->mu);
  sv->fmt.nSamplesPerSec = rate;
  pthread_mutex_unlock(&sv->engine->mu);
  return S_OK;
}

static const IXAudio2SourceVoiceVtbl g_xa_source_vtbl = {
  .GetVoiceDetails = xa_src_get_details,
  .SetOutputVoices = xa_voice_noop_hr1,
  .SetEffectChain = xa_voice_noop_hr1,
  .EnableEffect = xa_voice_noop_hr2,
  .DisableEffect = xa_voice_noop_hr2,
  .GetEffectState = xa_voice_get_eff_st,
  .SetEffectParameters = xa_voice_set_eff_p,
  .GetEffectParameters = xa_voice_get_eff_p,
  .SetFilterParameters = xa_voice_set_flt,
  .GetFilterParameters = xa_voice_get_flt,
  .SetOutputFilterParameters = xa_voice_set_oflt,
  .GetOutputFilterParameters = xa_voice_get_oflt,
  .SetVolume = xa_src_set_vol,
  .GetVolume = xa_src_get_vol,
  .SetChannelVolumes = xa_src_set_ch_vol,
  .GetChannelVolumes = xa_src_get_ch_vol,
  .SetOutputMatrix = xa_voice_set_mat,
  .GetOutputMatrix = xa_voice_get_mat,
  .DestroyVoice = xa_src_destroy,
  .Start = xa_src_start,
  .Stop = xa_src_stop,
  .SubmitSourceBuffer = xa_src_submit_buffer,
  .FlushSourceBuffers = xa_src_flush,
  .Discontinuity = xa_src_discontinuity,
  .ExitLoop = xa_src_exit_loop,
  .GetState = xa_src_get_state,
  .SetFrequencyRatio = xa_src_set_freq,
  .GetFrequencyRatio = xa_src_get_freq,
  .SetSourceSampleRate = xa_src_set_rate
};

// IXAudio2
static HRESULT xa_qi(void *This, REFIID riid, void **ppv) {
  if (!ppv) return E_POINTER;
  *ppv = NULL;
  if (!riid) return E_INVALIDARG;
  if (xnGuidEqual(riid, &XN_IID_IUnknown) || xnGuidEqual(riid, &IID_IXAudio2)) {
    XaEngine *e = (XaEngine *)This;
    atomic_fetch_add_explicit(&e->refcnt, 1u, memory_order_relaxed);
    *ppv = e;
    return S_OK;
  }
  return E_NOINTERFACE;
}

static ULONG xa_addref(void *This) {
  XaEngine *e = (XaEngine *)This;
  return atomic_fetch_add_explicit(&e->refcnt, 1u, memory_order_relaxed) + 1u;
}

static ULONG xa_release(void *This) {
  XaEngine *e = (XaEngine *)This;
  ULONG prev = atomic_fetch_sub_explicit(&e->refcnt, 1u, memory_order_acq_rel);
  if (prev == 1u) {
    for (uint32_t i = 0; i < e->voice_count; i++) {
      free(e->voices[i]);
    }
    if (e->master) {
      xnAudioRingDestroy(&e->master->ring);
      free(e->master);
    }
    pthread_mutex_destroy(&e->mu);
    free(e);
    return 0u;
  }
  return prev - 1u;
}

static HRESULT xa_reg_cb(void *This, void *cb) { (void)This; (void)cb; return S_OK; }
static void xa_unreg_cb(void *This, void *cb) { (void)This; (void)cb; }

static HRESULT xa_create_source_voice(void *This, IXAudio2SourceVoice **ppVoice,
                                      const XnWaveFormatEx *fmt, uint32_t flags,
                                      float maxFreqRatio, IXAudio2VoiceCallback *callback,
                                      const void *sendList, const void *effectChain) {
  (void)maxFreqRatio; (void)callback; (void)sendList; (void)effectChain;
  XaEngine *e = (XaEngine *)This;
  if (!ppVoice) return E_POINTER;
  *ppVoice = NULL;
  if (!fmt || fmt->nChannels == 0 || fmt->nChannels > XA_MAX_CHANNELS || fmt->nSamplesPerSec == 0) {
    return E_INVALIDARG;
  }
  int ok_fmt = (fmt->wFormatTag == XN_WAVE_FORMAT_IEEE_FLOAT && fmt->wBitsPerSample == 32u) ||
               (fmt->wFormatTag == XN_WAVE_FORMAT_PCM && fmt->wBitsPerSample == 16u);
  if (!ok_fmt) return XAUDIO2_E_INVALID_CALL;

  pthread_mutex_lock(&e->mu);
  if (e->voice_count >= XA_MAX_VOICES) {
    pthread_mutex_unlock(&e->mu);
    return E_OUTOFMEMORY;
  }

  XaSourceVoice *sv = (XaSourceVoice *)calloc(1, sizeof(*sv));
  if (!sv) {
    pthread_mutex_unlock(&e->mu);
    return E_OUTOFMEMORY;
  }
  sv->v = &g_xa_source_vtbl;
  sv->engine = e;
  sv->fmt = *fmt;
  sv->creation_flags = flags;
  sv->volume = 1.0f;
  sv->freq_ratio = 1.0f;
  for (uint32_t i = 0; i < XA_MAX_CHANNELS; i++) sv->channel_volumes[i] = 1.0f;

  e->voices[e->voice_count++] = sv;
  pthread_mutex_unlock(&e->mu);

  *ppVoice = (IXAudio2SourceVoice *)sv;
  return S_OK;
}

static HRESULT xa_create_submix_voice(void *This, void **ppv, uint32_t ch, uint32_t sr,
                                      uint32_t flags, uint32_t stage, const void *sl, const void *ec) {
  (void)This; (void)ch; (void)sr; (void)flags; (void)stage; (void)sl; (void)ec;
  if (ppv) *ppv = NULL;
  return E_NOTIMPL;
}

static HRESULT xa_create_mastering_voice(void *This, IXAudio2MasteringVoice **ppVoice,
                                         uint32_t channels, uint32_t sampleRate, uint32_t flags,
                                         const WCHAR *devId, const void *effectChain, uint32_t cat) {
  (void)flags; (void)devId; (void)effectChain; (void)cat;
  XaEngine *e = (XaEngine *)This;
  if (!ppVoice) return E_POINTER;
  *ppVoice = NULL;

  uint32_t ch = (channels == XAUDIO2_DEFAULT_CHANNELS) ? 2u : channels;
  uint32_t sr = (sampleRate == XAUDIO2_DEFAULT_SAMPLERATE) ? 48000u : sampleRate;
  if (ch > XA_MAX_CHANNELS) return E_INVALIDARG;

  pthread_mutex_lock(&e->mu);
  if (e->master != NULL) {
    pthread_mutex_unlock(&e->mu);
    return XAUDIO2_E_INVALID_CALL;
  }
  XaMasterVoice *m = (XaMasterVoice *)calloc(1, sizeof(*m));
  if (!m) {
    pthread_mutex_unlock(&e->mu);
    return E_OUTOFMEMORY;
  }
  if (xnAudioRingInit(&m->ring, 4096u, ch, sr) != 0) {
    free(m);
    pthread_mutex_unlock(&e->mu);
    return E_OUTOFMEMORY;
  }
  m->v = &g_xa_master_vtbl;
  m->engine = e;
  m->channels = ch;
  m->sample_rate = sr;
  m->volume = 1.0f;
  for (uint32_t i = 0; i < XA_MAX_CHANNELS; i++) m->channel_volumes[i] = 1.0f;

  e->master = m;
  pthread_mutex_unlock(&e->mu);

  *ppVoice = (IXAudio2MasteringVoice *)m;
  return S_OK;
}

static HRESULT xa_start_engine(void *This) {
  XaEngine *e = (XaEngine *)This;
  pthread_mutex_lock(&e->mu);
  pthread_mutex_unlock(&e->mu);
  return S_OK;
}

static void xa_stop_engine(void *This) {
  XaEngine *e = (XaEngine *)This;
  pthread_mutex_lock(&e->mu);
  pthread_mutex_unlock(&e->mu);
}

static HRESULT xa_commit(void *This, uint32_t op) { (void)This; (void)op; return S_OK; }
static void xa_perf(void *This, void *p) { (void)This; if (p) memset(p, 0, 64); }
static void xa_debug(void *This, const void *c, void *r) { (void)This; (void)c; (void)r; }

static const IXAudio2Vtbl g_xa_vtbl = {
  .QueryInterface = xa_qi,
  .AddRef = xa_addref,
  .Release = xa_release,
  .RegisterForCallbacks = xa_reg_cb,
  .UnregisterForCallbacks = xa_unreg_cb,
  .CreateSourceVoice = xa_create_source_voice,
  .CreateSubmixVoice = xa_create_submix_voice,
  .CreateMasteringVoice = xa_create_mastering_voice,
  .StartEngine = xa_start_engine,
  .StopEngine = xa_stop_engine,
  .CommitChanges = xa_commit,
  .GetPerformanceData = xa_perf,
  .SetDebugConfiguration = xa_debug
};

HRESULT XAudio2Create(IXAudio2 **ppXAudio2, uint32_t flags, uint32_t processor) {
  (void)flags; (void)processor;
  if (!ppXAudio2) return E_POINTER;
  *ppXAudio2 = NULL;

  XaEngine *e = (XaEngine *)calloc(1, sizeof(*e));
  if (!e) return E_OUTOFMEMORY;
  e->v = &g_xa_vtbl;
  atomic_init(&e->refcnt, 1u);
  pthread_mutex_init(&e->mu, NULL);

  *ppXAudio2 = (IXAudio2 *)e;
  return S_OK;
}

// AcpHal / xapu / chad entry points
enum { XN_APU_MAX_ALLOCS = 128 };

typedef struct XnApuSlot {
  void *ptr;
  XN_APU_ADDRESS apu_addr;
  uint32_t size;
  int in_use;
} XnApuSlot;

static pthread_mutex_t g_apu_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_apu_heap_ready = 0;
static uint32_t g_apu_next_addr = 0x10000000u;
static XnApuSlot g_apu_slots[XN_APU_MAX_ALLOCS];

HRESULT ApuCreateHeap(uint32_t cachedSizeInBytes, uint32_t nonCachedSizeInBytes) {
  (void)cachedSizeInBytes;
  (void)nonCachedSizeInBytes;
  pthread_mutex_lock(&g_apu_mu);
  g_apu_heap_ready = 1;
  pthread_mutex_unlock(&g_apu_mu);
  return S_OK;
}

HRESULT ApuAlloc(void **virtualAddress, XN_APU_ADDRESS *apuAddress,
                 uint32_t sizeInBytes, uint32_t alignmentInBytes, uint32_t flags) {
  (void)flags;
  if (!virtualAddress || sizeInBytes == 0) return E_INVALIDARG;
  *virtualAddress = NULL;
  if (apuAddress) *apuAddress = 0;

  size_t align = alignmentInBytes < 64u ? 64u : alignmentInBytes;
  if ((align & (align - 1u)) != 0) return E_INVALIDARG;

  void *mem = NULL;
  if (posix_memalign(&mem, align, sizeInBytes) != 0 || !mem) {
    return E_OUTOFMEMORY;
  }
  memset(mem, 0, sizeInBytes);

  pthread_mutex_lock(&g_apu_mu);
  int slot = -1;
  for (int i = 0; i < XN_APU_MAX_ALLOCS; i++) {
    if (!g_apu_slots[i].in_use) { slot = i; break; }
  }
  if (slot < 0) {
    pthread_mutex_unlock(&g_apu_mu);
    free(mem);
    return E_OUTOFMEMORY;
  }
  uint32_t aligned_addr = (g_apu_next_addr + (uint32_t)(align - 1u)) & ~(uint32_t)(align - 1u);
  g_apu_next_addr = aligned_addr + sizeInBytes;
  g_apu_slots[slot] = (XnApuSlot){ mem, aligned_addr, sizeInBytes, 1 };
  pthread_mutex_unlock(&g_apu_mu);

  *virtualAddress = mem;
  if (apuAddress) *apuAddress = aligned_addr;
  return S_OK;
}

HRESULT ApuFree(void *virtualAddress) {
  if (!virtualAddress) return E_INVALIDARG;
  pthread_mutex_lock(&g_apu_mu);
  for (int i = 0; i < XN_APU_MAX_ALLOCS; i++) {
    if (g_apu_slots[i].in_use && g_apu_slots[i].ptr == virtualAddress) {
      g_apu_slots[i].in_use = 0;
      g_apu_slots[i].ptr = NULL;
      pthread_mutex_unlock(&g_apu_mu);
      free(virtualAddress);
      return S_OK;
    }
  }
  pthread_mutex_unlock(&g_apu_mu);
  return E_INVALIDARG;
}

int32_t ApuIsVirtualAddressValid(const void *virtualAddress, uint32_t physicalAlignmentInBytes) {
  if (!virtualAddress) return 0;
  if (physicalAlignmentInBytes > 1u &&
      (((uintptr_t)virtualAddress & (physicalAlignmentInBytes - 1u)) != 0)) {
    return 0;
  }
  pthread_mutex_lock(&g_apu_mu);
  int found = 0;
  for (int i = 0; i < XN_APU_MAX_ALLOCS; i++) {
    if (g_apu_slots[i].in_use) {
      uintptr_t base = (uintptr_t)g_apu_slots[i].ptr;
      uintptr_t addr = (uintptr_t)virtualAddress;
      if (addr >= base && addr < base + g_apu_slots[i].size) {
        found = 1;
        break;
      }
    }
  }
  pthread_mutex_unlock(&g_apu_mu);
  return found;
}

XN_APU_ADDRESS ApuMapVirtualAddress(const void *virtualAddress) {
  if (!virtualAddress) return 0u;
  pthread_mutex_lock(&g_apu_mu);
  XN_APU_ADDRESS res = 0u;
  for (int i = 0; i < XN_APU_MAX_ALLOCS; i++) {
    if (g_apu_slots[i].in_use) {
      uintptr_t base = (uintptr_t)g_apu_slots[i].ptr;
      uintptr_t addr = (uintptr_t)virtualAddress;
      if (addr >= base && addr < base + g_apu_slots[i].size) {
        res = g_apu_slots[i].apu_addr + (uint32_t)(addr - base);
        break;
      }
    }
  }
  pthread_mutex_unlock(&g_apu_mu);
  return res;
}

void *ApuMapApuAddress(XN_APU_ADDRESS apuAddress) {
  if (apuAddress == 0u) return NULL;
  pthread_mutex_lock(&g_apu_mu);
  void *res = NULL;
  for (int i = 0; i < XN_APU_MAX_ALLOCS; i++) {
    if (g_apu_slots[i].in_use) {
      uint32_t base = g_apu_slots[i].apu_addr;
      if (apuAddress >= base && apuAddress < base + g_apu_slots[i].size) {
        res = (uint8_t *)g_apu_slots[i].ptr + (apuAddress - base);
        break;
      }
    }
  }
  pthread_mutex_unlock(&g_apu_mu);
  return res;
}

HRESULT AcpHalCreate(void **hal) {
  if (hal) *hal = NULL;
  return E_NOTIMPL; // the title falls back to CPU / XAudio2 when SHAPE hardware offload returns E_NOTIMPL
}

HRESULT AcpHalAllocateShapeContexts(void *contextCounts) {
  (void)contextCounts;
  return E_NOTIMPL;
}

HRESULT AcpHalReleaseShapeContexts(void) {
  return S_OK;
}

HRESULT XApuConnect(void *params, void **session) {
  (void)params;
  if (session) *session = NULL;
  return E_NOTIMPL;
}
HRESULT XApuDisconnect(void *session) { (void)session; return S_OK; }
HRESULT XApuEnqueueCommand(void *session, const void *cmd, uint32_t cmd_bytes) {
  (void)session; (void)cmd; (void)cmd_bytes; return E_NOTIMPL;
}
HRESULT XApuGetResultCount(void *session, uint32_t *out_count) {
  (void)session;
  if (!out_count) return E_POINTER;
  *out_count = 0;
  return S_OK;
}
HRESULT XApuDequeueResult(void *session, void *result_out, uint32_t result_bytes) {
  (void)session; (void)result_out; (void)result_bytes; return E_NOTIMPL;
}

HRESULT XDspConnectWithMaximumStreamLimit(uint32_t max_streams, void **dsp) {
  (void)max_streams;
  if (dsp) *dsp = NULL;
  return E_NOTIMPL;
}
HRESULT XDspDisconnect(void *dsp) { (void)dsp; return S_OK; }
HRESULT XDspActivate(void *dsp) { (void)dsp; return E_NOTIMPL; }
HRESULT XDspDeactivate(void *dsp) { (void)dsp; return S_OK; }
HRESULT XDspSubmitCommand(void *dsp, const void *cmd, uint32_t cmd_bytes) {
  (void)dsp; (void)cmd; (void)cmd_bytes; return E_NOTIMPL;
}
