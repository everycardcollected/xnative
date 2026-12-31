// Audio: XAudio2_9, AcpHal / Apu, xapu, chad, and the lock-free ring of float32 PCM that CoreAudio (AURenderCallback / AudioQueue) pulls from.
#ifndef XNATIVE_AUDIO_H
#define XNATIVE_AUDIO_H

#include "xnative_com.h"
#include <stdatomic.h>

#ifdef __cplusplus
extern "C" {
#endif

// Public XAudio2 Constants & Structs
extern const GUID IID_IXAudio2;

#define XAUDIO2_MAX_QUEUED_BUFFERS  64u
#define XAUDIO2_DEFAULT_CHANNELS    0u
#define XAUDIO2_DEFAULT_SAMPLERATE  0u

#define XN_WAVE_FORMAT_PCM          1u
#define XN_WAVE_FORMAT_IEEE_FLOAT   3u

#define XAUDIO2_E_INVALID_CALL          ((HRESULT)0x88960001u)

typedef struct XnWaveFormatEx {
  uint16_t wFormatTag;
  uint16_t nChannels;
  uint32_t nSamplesPerSec;
  uint32_t nAvgBytesPerSec;
  uint16_t nBlockAlign;
  uint16_t wBitsPerSample;
  uint16_t cbSize;
} XnWaveFormatEx;

#pragma pack(push, 1)
typedef struct XAUDIO2_BUFFER {
  uint32_t Flags;
  uint32_t AudioBytes;
  const uint8_t *pAudioData;
  uint32_t PlayBegin;
  uint32_t PlayLength;
  uint32_t LoopBegin;
  uint32_t LoopLength;
  uint32_t LoopCount;
  void *pContext;
} XAUDIO2_BUFFER;

typedef struct XAUDIO2_VOICE_STATE {
  void *pCurrentBufferContext;
  uint32_t BuffersQueued;
  uint64_t SamplesPlayed;
} XAUDIO2_VOICE_STATE;
#pragma pack(pop)

_Static_assert(sizeof(XAUDIO2_BUFFER) == 44, "XAUDIO2_BUFFER must be pack(1) 44 bytes (Win64 ABI)");
_Static_assert(offsetof(XAUDIO2_BUFFER, pContext) == 36, "XAUDIO2_BUFFER.pContext must be at +36");
_Static_assert(sizeof(XAUDIO2_VOICE_STATE) == 20, "XAUDIO2_VOICE_STATE must be pack(1) 20 bytes (Win64 ABI)");
_Static_assert(offsetof(XAUDIO2_VOICE_STATE, SamplesPlayed) == 12, "XAUDIO2_VOICE_STATE.SamplesPlayed must be at +12");

typedef struct XAUDIO2_VOICE_DETAILS {
  uint32_t CreationFlags;
  uint32_t ActiveFlags;
  uint32_t InputChannels;
  uint32_t InputSampleRate;
} XAUDIO2_VOICE_DETAILS;

// Lock-free ring of float32 PCM: one producer and one CoreAudio consumer.
typedef struct XnAudioRing {
  float *samples;             // interleaved [frame_capacity * channels]
  uint32_t frame_capacity;    // power of 2
  uint32_t frame_mask;
  uint32_t channels;
  uint32_t sample_rate;
  _Atomic uint64_t write_pos; // total frames written
  _Atomic uint64_t read_pos;  // total frames read
  _Atomic uint64_t overruns;
  _Atomic uint64_t underruns;
} XnAudioRing;

// Initialize ring with power-of-2 frame capacity (rounded up if needed). Returns 0 on success.
int xnAudioRingInit(XnAudioRing *ring, uint32_t frame_capacity, uint32_t channels, uint32_t sample_rate);
void xnAudioRingDestroy(XnAudioRing *ring);
void xnAudioRingReset(XnAudioRing *ring);

uint32_t xnAudioRingAvailableRead(const XnAudioRing *ring);

// Producer: pushes up to `frames` interleaved float32 frames. Returns frames actually written.
uint32_t xnAudioRingWrite(XnAudioRing *ring, const float *in_pcm, uint32_t frames);

// Consumer (real-time safe, lock-free): pulls `frames` interleaved float32 frames.
// Zero-fills any missing tail frames on underrun and increments `underruns`.
// Returns number of real frames pulled from ring (<= frames).
uint32_t xnAudioRingRead(XnAudioRing *ring, float *out_pcm, uint32_t frames);

// The reader's: with more than `full` frames waiting, all but the newest `keep` go. Returns how many went.
uint32_t xnAudioRingSkip(XnAudioRing *ring, uint32_t full, uint32_t keep);

// XAudio2 COM / C++ vtables
typedef struct IXAudio2 IXAudio2;
typedef struct IXAudio2Voice IXAudio2Voice;
typedef struct IXAudio2MasteringVoice IXAudio2MasteringVoice;
typedef struct IXAudio2SourceVoice IXAudio2SourceVoice;
typedef struct IXAudio2VoiceCallback IXAudio2VoiceCallback;

// Base voice vtable (matches public IXAudio2Voice layout).
#define XN_VT_XAUDIO2_VOICE \
  XN_M(void, GetVoiceDetails, XAUDIO2_VOICE_DETAILS *) \
  XN_M(HRESULT, SetOutputVoices, const void *) \
  XN_M(HRESULT, SetEffectChain, const void *) \
  XN_M(HRESULT, EnableEffect, uint32_t, uint32_t) \
  XN_M(HRESULT, DisableEffect, uint32_t, uint32_t) \
  XN_M(void, GetEffectState, uint32_t, int32_t *) \
  XN_M(HRESULT, SetEffectParameters, uint32_t, const void *, uint32_t, uint32_t) \
  XN_M(HRESULT, GetEffectParameters, uint32_t, void *, uint32_t) \
  XN_M(HRESULT, SetFilterParameters, const void *, uint32_t) \
  XN_M(void, GetFilterParameters, void *) \
  XN_M(HRESULT, SetOutputFilterParameters, IXAudio2Voice *, const void *, uint32_t) \
  XN_M(void, GetOutputFilterParameters, IXAudio2Voice *, void *) \
  XN_M(HRESULT, SetVolume, float, uint32_t) \
  XN_M(void, GetVolume, float *) \
  XN_M(HRESULT, SetChannelVolumes, uint32_t, const float *, uint32_t) \
  XN_M(void, GetChannelVolumes, uint32_t, float *) \
  XN_M(HRESULT, SetOutputMatrix, IXAudio2Voice *, uint32_t, uint32_t, const float *, uint32_t) \
  XN_M(void, GetOutputMatrix, IXAudio2Voice *, uint32_t, uint32_t, float *) \
  XN_M0(void, DestroyVoice)

typedef struct IXAudio2MasteringVoiceVtbl {
  XN_VT_XAUDIO2_VOICE
  XN_M(HRESULT, GetChannelMask, DWORD *)
} IXAudio2MasteringVoiceVtbl;

struct IXAudio2MasteringVoice {
  const IXAudio2MasteringVoiceVtbl *v;
};

XN_VT_SLOT(IXAudio2MasteringVoiceVtbl, SetVolume, 12);
XN_VT_SLOT(IXAudio2MasteringVoiceVtbl, DestroyVoice, 18);
XN_VT_SLOT(IXAudio2MasteringVoiceVtbl, GetChannelMask, 19);

typedef struct IXAudio2SourceVoiceVtbl {
  XN_VT_XAUDIO2_VOICE
  XN_M(HRESULT, Start, uint32_t, uint32_t)
  XN_M(HRESULT, Stop, uint32_t, uint32_t)
  XN_M(HRESULT, SubmitSourceBuffer, const XAUDIO2_BUFFER *, const void *)
  XN_M0(HRESULT, FlushSourceBuffers)
  XN_M0(HRESULT, Discontinuity)
  XN_M(HRESULT, ExitLoop, uint32_t)
  XN_M(void, GetState, XAUDIO2_VOICE_STATE *, uint32_t)
  XN_M(HRESULT, SetFrequencyRatio, float, uint32_t)
  XN_M(void, GetFrequencyRatio, float *)
  XN_M(HRESULT, SetSourceSampleRate, uint32_t)
} IXAudio2SourceVoiceVtbl;

struct IXAudio2SourceVoice {
  const IXAudio2SourceVoiceVtbl *v;
};

XN_VT_SLOT(IXAudio2SourceVoiceVtbl, Start, 19);
XN_VT_SLOT(IXAudio2SourceVoiceVtbl, Stop, 20);
XN_VT_SLOT(IXAudio2SourceVoiceVtbl, SubmitSourceBuffer, 21);
XN_VT_SLOT(IXAudio2SourceVoiceVtbl, FlushSourceBuffers, 22);
XN_VT_SLOT(IXAudio2SourceVoiceVtbl, GetState, 25);

typedef struct IXAudio2Vtbl {
  XN_VT_UNKNOWN
  XN_M(HRESULT, RegisterForCallbacks, void *)
  XN_M(void, UnregisterForCallbacks, void *)
  XN_M(HRESULT, CreateSourceVoice, IXAudio2SourceVoice **, const XnWaveFormatEx *, uint32_t, float,
       IXAudio2VoiceCallback *, const void *, const void *)
  XN_M(HRESULT, CreateSubmixVoice, void **, uint32_t, uint32_t, uint32_t, uint32_t, const void *, const void *)
  XN_M(HRESULT, CreateMasteringVoice, IXAudio2MasteringVoice **, uint32_t, uint32_t, uint32_t,
       const WCHAR *, const void *, uint32_t)
  XN_M0(HRESULT, StartEngine)
  XN_M0(void, StopEngine)
  XN_M(HRESULT, CommitChanges, uint32_t)
  XN_M(void, GetPerformanceData, void *)
  XN_M(void, SetDebugConfiguration, const void *, void *)
} IXAudio2Vtbl;

struct IXAudio2 {
  const IXAudio2Vtbl *v;
};

XN_VT_SLOT(IXAudio2Vtbl, CreateSourceVoice, 5);
XN_VT_SLOT(IXAudio2Vtbl, CreateMasteringVoice, 7);
XN_VT_SLOT(IXAudio2Vtbl, StartEngine, 8);
XN_VT_SLOT(IXAudio2Vtbl, StopEngine, 9);

// Public XAudio2_9.dll ordinal #1 entry point.
HRESULT XAudio2Create(IXAudio2 **ppXAudio2, uint32_t flags, uint32_t processor);

// Console audio HAL / APU / DSP entry points (AcpHal.dll, xapu.dll, chad.dll): the 19 audio imports that are not XAudio2 (census/imports.tsv).
typedef uint32_t XN_APU_ADDRESS;

// AcpHal.dll (9 imports)
HRESULT ApuCreateHeap(uint32_t cachedSizeInBytes, uint32_t nonCachedSizeInBytes);
HRESULT ApuAlloc(void **virtualAddress, XN_APU_ADDRESS *apuAddress, uint32_t sizeInBytes, uint32_t alignmentInBytes, uint32_t flags);
HRESULT ApuFree(void *virtualAddress);
int32_t ApuIsVirtualAddressValid(const void *virtualAddress, uint32_t physicalAlignmentInBytes);
XN_APU_ADDRESS ApuMapVirtualAddress(const void *virtualAddress);
void *ApuMapApuAddress(XN_APU_ADDRESS apuAddress);
HRESULT AcpHalCreate(void **hal);
HRESULT AcpHalAllocateShapeContexts(void *contextCounts);
HRESULT AcpHalReleaseShapeContexts(void);

// xapu.dll (5 imports)
HRESULT XApuConnect(void *params, void **session);
HRESULT XApuDisconnect(void *session);
HRESULT XApuEnqueueCommand(void *session, const void *cmd, uint32_t cmd_bytes);
HRESULT XApuGetResultCount(void *session, uint32_t *out_count);
HRESULT XApuDequeueResult(void *session, void *result_out, uint32_t result_bytes);

// chad.dll (5 imports)
HRESULT XDspConnectWithMaximumStreamLimit(uint32_t max_streams, void **dsp);
HRESULT XDspDisconnect(void *dsp);
HRESULT XDspActivate(void *dsp);
HRESULT XDspDeactivate(void *dsp);
HRESULT XDspSubmitCommand(void *dsp, const void *cmd, uint32_t cmd_bytes);

#ifdef __cplusplus
}
#endif

#endif
