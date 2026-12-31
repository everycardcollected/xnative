// macOS sound output: a CoreAudio DefaultOutput AudioUnit that pulls from XnAudioRing.

#import <AudioToolbox/AudioToolbox.h>
#include "xnative_audio_macos.h"
#include "xn_sound_watch.h"
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

_Atomic int g_xn_audio_off;   // the player's switch: the sound runs on and is not heard

struct XnMacAudioOut {
  AudioComponentInstance unit;
  XnAudioRing *ring;
  int started;
  _Atomic int primed;
  float last_l;
  float last_r;
  float gain;   // the callback's: follows g_xn_audio_off within 10 ms
  _Atomic uint64_t cb_calls;
  _Atomic uint64_t underrun_cbs;
  _Atomic uint32_t peak_milli;
};

static OSStatus xn_audio_render_cb(void *inRefCon,
                                   AudioUnitRenderActionFlags *ioActionFlags,
                                   const AudioTimeStamp *inTimeStamp,
                                   UInt32 inBusNumber,
                                   UInt32 inNumberFrames,
                                   AudioBufferList *ioData) {
  (void)ioActionFlags; (void)inTimeStamp; (void)inBusNumber;
  XnMacAudioOut *out = (XnMacAudioOut *)inRefCon;
  if (!out || !out->ring || !ioData || ioData->mNumberBuffers == 0) return noErr;
  float *dst = (float *)ioData->mBuffers[0].mData;
  if (!dst) return noErr;
  atomic_fetch_add_explicit(&out->cb_calls, 1u, memory_order_relaxed);
  (void)xnAudioRingSkip(out->ring, XN_SOUND_FULL, XN_SOUND_KEEP);   // the output had stopped: what waited since then is old
  if (!atomic_load_explicit(&out->primed, memory_order_relaxed)) {
    if (xnAudioRingAvailableRead(out->ring) < 1440u) { // wait for 30 ms prebuffer
      memset(dst, 0, (size_t)inNumberFrames * 2u * sizeof(float));
      return noErr;
    }
    atomic_store_explicit(&out->primed, 1, memory_order_relaxed);
  }
  uint32_t got = xnAudioRingRead(out->ring, dst, inNumberFrames);
  if (got > 0u) {
    float peak = 0.0f;
    for (uint32_t i = 0; i < got * 2u; i++) {
      float a = dst[i] < 0.0f ? -dst[i] : dst[i];
      if (a > peak) peak = a;
    }
    uint32_t pm = (uint32_t)(peak * 1000.0f + 0.5f);
    uint32_t cur = atomic_load_explicit(&out->peak_milli, memory_order_relaxed);
    while (pm > cur && !atomic_compare_exchange_weak_explicit(
               &out->peak_milli, &cur, pm, memory_order_relaxed, memory_order_relaxed)) {}
    out->last_l = dst[(size_t)(got - 1u) * 2u + 0u];
    out->last_r = dst[(size_t)(got - 1u) * 2u + 1u];
  }
  if (got < inNumberFrames) {
    // Smooth micro-fade to 0 on underrun (no pops or clicks), then fill the cushion again
    atomic_fetch_add_explicit(&out->underrun_cbs, 1u, memory_order_relaxed);
    uint32_t rem = inNumberFrames - got;
    uint32_t fade = rem < 32u ? rem : 32u;
    for (uint32_t i = 0; i < fade; i++) {
      float t = (float)(fade - 1u - i) / (float)fade;
      dst[(size_t)(got + i) * 2u + 0u] = out->last_l * t;
      dst[(size_t)(got + i) * 2u + 1u] = out->last_r * t;
    }
    if (rem > fade) {
      memset(dst + (size_t)(got + fade) * 2u, 0, (size_t)(rem - fade) * 2u * sizeof(float));
    }
    out->last_l = 0.0f;
    out->last_r = 0.0f;
    atomic_store_explicit(&out->primed, 0, memory_order_relaxed);
  }
  const float want = atomic_load_explicit(&g_xn_audio_off, memory_order_relaxed) ? 0.0f : 1.0f;
  if (out->gain != 1.0f || want != 1.0f)
    for (uint32_t i = 0; i < inNumberFrames; i++) {
      out->gain = want > out->gain ? fminf(want, out->gain + 1.0f / 480.0f) : fmaxf(want, out->gain - 1.0f / 480.0f);
      dst[(size_t)i * 2u] *= out->gain;
      dst[(size_t)i * 2u + 1u] *= out->gain;
    }
  return noErr;
}

XnMacAudioOut *xnMacAudioStart(XnAudioRing *ring) {
  if (!ring || ring->channels != 2u || ring->sample_rate == 0u) return NULL;
  AudioComponentDescription desc = {
    .componentType = kAudioUnitType_Output,
    .componentSubType = kAudioUnitSubType_DefaultOutput,
    .componentManufacturer = kAudioUnitManufacturer_Apple,
    .componentFlags = 0,
    .componentFlagsMask = 0,
  };
  AudioComponent comp = AudioComponentFindNext(NULL, &desc);
  if (!comp) return NULL;

  XnMacAudioOut *out = (XnMacAudioOut *)calloc(1, sizeof(*out));
  if (!out) return NULL;
  out->ring = ring;
  out->gain = atomic_load(&g_xn_audio_off) ? 0.0f : 1.0f;

  if (AudioComponentInstanceNew(comp, &out->unit) != noErr || !out->unit) {
    free(out);
    return NULL;
  }

  AudioStreamBasicDescription asbd = {
    .mSampleRate = (Float64)ring->sample_rate,
    .mFormatID = kAudioFormatLinearPCM,
    .mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked,
    .mBytesPerPacket = 8,
    .mFramesPerPacket = 1,
    .mBytesPerFrame = 8,
    .mChannelsPerFrame = 2,
    .mBitsPerChannel = 32,
  };
  OSStatus st = AudioUnitSetProperty(out->unit, kAudioUnitProperty_StreamFormat,
                                     kAudioUnitScope_Input, 0, &asbd, sizeof(asbd));
  if (st != noErr) {
    AudioComponentInstanceDispose(out->unit);
    free(out);
    return NULL;
  }

  AURenderCallbackStruct cb = {.inputProc = xn_audio_render_cb, .inputProcRefCon = out};
  st = AudioUnitSetProperty(out->unit, kAudioUnitProperty_SetRenderCallback,
                            kAudioUnitScope_Input, 0, &cb, sizeof(cb));
  if (st != noErr || AudioUnitInitialize(out->unit) != noErr || AudioOutputUnitStart(out->unit) != noErr) {
    AudioComponentInstanceDispose(out->unit);
    free(out);
    return NULL;
  }
  out->started = 1;
  return out;
}

void xnMacAudioStats(XnMacAudioOut *out, uint64_t *cb_calls, uint64_t *underrun_cbs,
                     uint32_t *out_peak_milli, int *primed) {
  if (!out) {
    if (cb_calls) *cb_calls = 0;
    if (underrun_cbs) *underrun_cbs = 0;
    if (out_peak_milli) *out_peak_milli = 0;
    if (primed) *primed = 0;
    return;
  }
  if (cb_calls) *cb_calls = atomic_load_explicit(&out->cb_calls, memory_order_relaxed);
  if (underrun_cbs) *underrun_cbs = atomic_load_explicit(&out->underrun_cbs, memory_order_relaxed);
  if (out_peak_milli) *out_peak_milli = atomic_exchange_explicit(&out->peak_milli, 0u, memory_order_relaxed);
  if (primed) *primed = atomic_load_explicit(&out->primed, memory_order_relaxed);
}

void xnMacAudioStop(XnMacAudioOut *out) {
  if (!out) return;
  if (out->unit) {
    if (out->started) AudioOutputUnitStop(out->unit);
    AudioUnitUninitialize(out->unit);
    AudioComponentInstanceDispose(out->unit);
  }
  free(out);
}
