// test_xn_sound_watch.c: the output stands still for a while and comes back; the game's mixer never misses a wake.
#include "xn_sound_watch.h"
#include "xnative_audio.h"
#include <stdio.h>
#include <string.h>
static int g_fail;
#define CHECK(c) do { if (!(c)) { g_fail++; fprintf(stderr, "[FAIL] line %d: %s\n", __LINE__, #c); } } while (0)
#define MS 1000000ull
int main(void) {
  XnSoundWatch w = {0};
  uint64_t t = 5000 * MS, calls = 0;
  int reopened = 0;
  // No output at all: never "runs", and tried again.
  for (int i = 0; i < 700; i++, t += 10 * MS) { XnSoundState s = xnSoundLook(&w, 0, t); CHECK(!s.runs); reopened += s.reopen; }
  CHECK(reopened == 2);   // after 2 s and 4 s more
  // It runs: a call every 10 ms, sometimes 40 ms apart.
  reopened = 0;
  for (int i = 0; i < 1000; i++, t += 10 * MS) { calls += i % 4 == 0; XnSoundState s = xnSoundLook(&w, calls, t); CHECK(s.runs); reopened += s.reopen; }
  CHECK(!reopened);
  // It stands for 40 s.
  int late = 0;
  const uint64_t stood = t;
  for (int i = 0; i < 4000; i++, t += 10 * MS) { XnSoundState s = xnSoundLook(&w, calls, t); late += s.runs; if (s.reopen && !reopened++) CHECK(t - stood >= 1900 * MS && t - stood <= 2100 * MS); }
  CHECK(late <= 10 && reopened == 4);   // 2, 6, 14 and 30 s
  CHECK(xnSoundLook(&w, 1, t).runs);    // a new output counts from the start again
  CHECK(!xnSoundLook(&w, 1, t + 100 * MS).runs);

  // Old sound goes, the newest stays; what a running output keeps waiting is never touched.
  XnAudioRing r = {0};
  static float pcm[2 * 16384], got[2 * XN_SOUND_KEEP];
  CHECK(!xnAudioRingInit(&r, 32768u, 2u, 48000u));
  for (int i = 0; i < 16384; i++) pcm[2 * i] = pcm[2 * i + 1] = (float)i;
  CHECK(xnAudioRingWrite(&r, pcm, 10080) == 10080 && !xnAudioRingSkip(&r, XN_SOUND_FULL, XN_SOUND_KEEP) && xnAudioRingAvailableRead(&r) == 10080);
  CHECK(xnAudioRingWrite(&r, pcm, 16384) == 16384 && xnAudioRingSkip(&r, XN_SOUND_FULL, XN_SOUND_KEEP) == 26464 - XN_SOUND_KEEP);
  CHECK(xnAudioRingRead(&r, got, XN_SOUND_KEEP) == XN_SOUND_KEEP && got[0] == (float)(16384 - XN_SOUND_KEEP) && got[2 * XN_SOUND_KEEP - 1] == 16383.0f);
  CHECK(!xnAudioRingAvailableRead(&r));
  xnAudioRingDestroy(&r);
  printf("test_xn_sound_watch: %s\n", g_fail ? "FAILED" : "all good");
  return g_fail != 0;
}
