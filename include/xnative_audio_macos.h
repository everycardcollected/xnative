// xnative_audio_macos.h: Live CoreAudio DefaultOutput AudioUnit pulling from XnAudioRing.
#ifndef XNATIVE_AUDIO_MACOS_H
#define XNATIVE_AUDIO_MACOS_H

#include "xnative_audio.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct XnMacAudioOut XnMacAudioOut;

// Starts a live 48 kHz float32 stereo CoreAudio AudioUnit pulling from `ring` (must be 2-channel 48 kHz).
// Returns NULL on failure (e.g. no audio device); caller can run silently.
XnMacAudioOut *xnMacAudioStart(XnAudioRing *ring);

// Stops and disposes the AudioUnit cleanly.
void xnMacAudioStop(XnMacAudioOut *out);

// Snapshots and resets rolling output telemetry (for heartbeat diagnostics).
void xnMacAudioStats(XnMacAudioOut *out, uint64_t *cb_calls, uint64_t *underrun_cbs,
                     uint32_t *out_peak_milli, int *primed);

#ifdef __cplusplus
}
#endif

#endif
