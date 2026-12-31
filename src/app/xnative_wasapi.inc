// WASAPI + Spatial Audio COM objects (IMMDeviceEnumerator, IMMDevice, IAudioClient, IAudioRenderClient, IAudioClock, ISpatialAudioClient,
// IAudioFormatEnumerator, ISpatialAudioObjectRenderStream, ISpatialAudioObject) over XnAudioRing and the CoreAudio DefaultOutput AudioUnit.

#include "xnative_audio.h"
#include "xnative_audio_macos.h"
#include "xn_sound_watch.h"

#define WASAPI_BUF_FRAMES    2048u
#define WASAPI_RING_CAP      32768u
#define SPATIAL_MAX_STREAMS  8u
#define SPATIAL_MAX_OBJS     32u
#define SPATIAL_FRAME_COUNT  480u  // 10.0 ms @ 48 kHz (standard console/Windows spatial audio packet)
#define SPATIAL_OBJ_STRIDE   2048u // >= SPATIAL_FRAME_COUNT * 4 bytes

typedef struct XnSpatialStream XnSpatialStream;

typedef struct {
  XnSpatialStream *stream;
  uint32_t obj_idx;
  uint32_t type;       // AudioObjectType bitmask (0x1=Dynamic, 0x2=FL, 0x4=FR, 0x8=FC, ...)
  uint64_t buf_va;     // guest RW mono float32 buffer
  float px, py, pz;
  float volume;
  int active;
  int touched;
} XnSpatialObj;

struct XnSpatialStream {
  uint32_t idx;
  int in_use;
  int stream_live;
  uint32_t obj_refs;
  int started;
  uint32_t static_mask;
  uint32_t min_dyn;
  uint32_t max_dyn;
  uint32_t frame_count;
  uint64_t event_handle;
  uint32_t n_objs;
  XnSpatialObj objs[SPATIAL_MAX_OBJS];
  float pending[SPATIAL_FRAME_COUNT * 2u];
  uint32_t pending_fc;
  uint64_t pending_ns;
  int has_pending;
};

typedef struct {
  XnAudioRing ring;
  XnMacAudioOut *mac_out;
  int ring_inited;
  int started;
  int audio_enabled;
  uint32_t sample_rate;
  uint32_t channels;
  uint32_t bits_per_sample;
  int is_float;
  uint32_t buf_frames;
  uint64_t event_handle;
  uint64_t staging_va;      // guest RW buffer: spatial obj buffers + WASAPI staging + format structs
  uint64_t staging_bytes;
  uint64_t spatial_base_va; // start of spatial object float32 buffers
  uint64_t mix_fmt_va;      // 2ch 48 kHz float32 WAVEFORMATEXTENSIBLE (IAudioClient::GetMixFormat)
  uint64_t spatial_fmt_va;  // 1ch 48 kHz float32 WAVEFORMATEX (IAudioFormatEnumerator::GetFormat)
  uint64_t dev_id_va;
  _Atomic uint64_t frames_written;
  _Atomic uint32_t peak_milli;
  _Atomic uint32_t recent_peak_milli;
  _Atomic uint64_t nonzero_blocks;
  pthread_mutex_t mu;
  int mu_inited;
  _Atomic int pace_started;
  XnSpatialStream streams[SPATIAL_MAX_STREAMS];
} XnWasapiState;

static XnWasapiState g_wasapi;

// The sound output has three users: the game's threads start it, whoever ends the runtime stops it, the heartbeat reads its counts. Not under
// g_wasapi.mu, which the game's mixer takes. Every stop is for good: the game notices one and starts a new stream while the exit is still running.
static pthread_mutex_t g_wasapi_out_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_wasapi_out_closed, g_wasapi_out_again;   // again: the old one is being closed, nobody else opens one
static void wasapi_out_start(void) {
  pthread_mutex_lock(&g_wasapi_out_mu);
  if (!g_wasapi_out_closed && !g_wasapi_out_again && g_wasapi.audio_enabled && g_wasapi.ring_inited && !g_wasapi.mac_out) {
    g_wasapi.mac_out = xnMacAudioStart(&g_wasapi.ring);
    rt_log("WASAPI CoreAudio output -> %s", g_wasapi.mac_out ? "LIVE" : "silent");
  }
  pthread_mutex_unlock(&g_wasapi_out_mu);
}
static void wasapi_out_stop(void) {
  pthread_mutex_lock(&g_wasapi_out_mu);
  XnMacAudioOut *out = g_wasapi.mac_out;
  g_wasapi.mac_out = NULL;
  g_wasapi_out_closed = 1;
  pthread_mutex_unlock(&g_wasapi_out_mu);
  xnMacAudioStop(out);   // nobody else has it now; it waits for the callback, so outside the lock
}
// The output asks for nothing any more, or never opened: close it and open it again. On a thread of its own, both can take long.
static void wasapi_out_reopen(void *unused) {
  (void)unused;
  pthread_mutex_lock(&g_wasapi_out_mu);
  XnMacAudioOut *out = g_wasapi.mac_out;
  const bool go = !g_wasapi_out_closed && !g_wasapi_out_again && g_wasapi.audio_enabled;
  if (go) { g_wasapi.mac_out = NULL; g_wasapi_out_again = 1; }
  pthread_mutex_unlock(&g_wasapi_out_mu);
  if (!go) return;
  static _Atomic uint32_t said;
  if (atomic_fetch_add(&said, 1) < 20u) rt_log("WASAPI CoreAudio output has stopped asking for sound: opening it again");
  xnMacAudioStop(out);
  pthread_mutex_lock(&g_wasapi_out_mu);
  g_wasapi_out_again = 0;
  pthread_mutex_unlock(&g_wasapi_out_mu);
  wasapi_out_start();
}
static void wasapi_out_stats(uint64_t *cb_calls, uint64_t *underrun_cbs, uint32_t *out_peak_milli, int *primed) {
  pthread_mutex_lock(&g_wasapi_out_mu);
  xnMacAudioStats(g_wasapi.mac_out, cb_calls, underrun_cbs, out_peak_milli, primed);
  pthread_mutex_unlock(&g_wasapi_out_mu);
}

// The only writer of the ring CoreAudio plays (spatial flush + IAudioRenderClient::ReleaseBuffer; the XAudio2 master ring in audio_ring.c is never
// played by the runtime), so every output sample passes Kid Mode's final-mix delay line exactly once. Callers hold g_wasapi.mu, which serialises
// kid_mode_mix_process. Kid Mode off (rt->kid NULL): one relaxed load, then the PCM goes to the ring untouched and undelayed.
static void wasapi_ring_write_locked(float *pcm, uint32_t frames) {
  XnRuntime *rt = g_rt;
  if (__builtin_expect(rt != NULL && atomic_load_explicit(&rt->kid, memory_order_relaxed) != NULL, 0)) {
    atomic_fetch_add(&rt->kid_users, 1);  // rt_kid_stop cannot free it under us
    KidMode *k = atomic_load(&rt->kid);
    if (k)
      kid_mode_mix_process(k, pcm, frames, g_wasapi.ring.channels, g_wasapi.ring.sample_rate,
                           clock_gettime_nsec_np(CLOCK_UPTIME_RAW));  // the clock of kid_mode_subtitle_event
    atomic_fetch_sub(&rt->kid_users, 1);
  }
  xnAudioRingWrite(&g_wasapi.ring, pcm, frames);
}

// Drops Kid Mode's delayed audio along with a ring reset (g_wasapi.mu held).
static void wasapi_kid_mix_reset_locked(void) {
  XnRuntime *rt = g_rt;
  if (__builtin_expect(rt == NULL || atomic_load_explicit(&rt->kid, memory_order_relaxed) == NULL, 1)) return;
  atomic_fetch_add(&rt->kid_users, 1);
  KidMode *k = atomic_load(&rt->kid);
  if (k) kid_mode_mix_reset(k);
  atomic_fetch_sub(&rt->kid_users, 1);
}

static void wasapi_flush_spatial_locked(void) {
  float mix[SPATIAL_FRAME_COUNT * 2u];
  memset(mix, 0, sizeof mix);
  uint32_t max_fc = 0;
  for (uint32_t i = 0; i < SPATIAL_MAX_STREAMS; i++) {
    XnSpatialStream *s = &g_wasapi.streams[i];
    if (!s->in_use || !s->has_pending) continue;
    uint32_t fc = s->pending_fc;
    if (fc > SPATIAL_FRAME_COUNT) fc = SPATIAL_FRAME_COUNT;
    if (fc > max_fc) max_fc = fc;
    for (uint32_t k = 0; k < fc * 2u; k++) mix[k] += s->pending[k];
    s->has_pending = 0;
    s->pending_ns = 0;
  }
  if (!max_fc) return;
  float blk_peak = 0.0f;
  for (uint32_t k = 0; k < max_fc * 2u; k++) {
    if (mix[k] > 1.0f) mix[k] = 1.0f;
    else if (mix[k] < -1.0f) mix[k] = -1.0f;
    float a = mix[k] < 0.0f ? -mix[k] : mix[k];
    if (a > blk_peak) blk_peak = a;
  }
  if (blk_peak > 1e-5f) {
    atomic_fetch_add_explicit(&g_wasapi.nonzero_blocks, 1, memory_order_relaxed);
    uint32_t pm = (uint32_t)(blk_peak * 1000.0f + 0.5f);
    uint32_t cur = atomic_load_explicit(&g_wasapi.peak_milli, memory_order_relaxed);
    while (pm > cur && !atomic_compare_exchange_weak_explicit(
               &g_wasapi.peak_milli, &cur, pm, memory_order_relaxed, memory_order_relaxed)) {}
    uint32_t rcur = atomic_load_explicit(&g_wasapi.recent_peak_milli, memory_order_relaxed);
    while (pm > rcur && !atomic_compare_exchange_weak_explicit(
               &g_wasapi.recent_peak_milli, &rcur, pm, memory_order_relaxed, memory_order_relaxed)) {}
  }
  if (g_wasapi.ring_inited) wasapi_ring_write_locked(mix, max_fc);
  atomic_fetch_add_explicit(&g_wasapi.frames_written, max_fc, memory_order_relaxed);
}

static void *wasapi_pace_thread(void *arg) {
  XnRuntime *rt = (XnRuntime *)arg;
  // Only the dedicated mixer wakeup thread is ours. CoreAudio owns
  // the realtime render callback and its scheduling policy.
  if (g_wasapi.audio_enabled)
    (void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
  XnSoundWatch watch = {0};
  XnSoundState sound = {0};
  uint64_t next_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  while (!atomic_load(&rt->stopping)) {
    uint64_t tick_now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    pthread_mutex_lock(&g_wasapi.mu);
    // Only flush stale pending spatial audio if another started stream missed a period (>=15 ms),
    // so concurrently active streams mix additively via the all_ready gate instead of appending sequentially.
    int stale_pending = 0;
    for (uint32_t i = 0; i < SPATIAL_MAX_STREAMS; i++) {
      XnSpatialStream *s = &g_wasapi.streams[i];
      if (s->in_use && s->has_pending && s->pending_ns && (tick_now - s->pending_ns) >= 15000000ull) {
        stale_pending = 1;
        break;
      }
    }
    if (stale_pending) wasapi_flush_spatial_locked();
    pthread_mutex_unlock(&g_wasapi.mu);
    uint32_t avail = g_wasapi.ring_inited ? xnAudioRingAvailableRead(&g_wasapi.ring) : 0u;
    if (!pthread_mutex_trylock(&g_wasapi_out_mu)) {   // held while the output opens, and that takes long
      uint64_t calls = 0;
      xnMacAudioStats(g_wasapi.mac_out, &calls, NULL, NULL, NULL);
      sound = xnSoundLook(&watch, calls, tick_now);
      pthread_mutex_unlock(&g_wasapi_out_mu);
      if (sound.reopen && g_wasapi.audio_enabled) dispatch_async_f(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), NULL, wasapi_out_reopen);
    }
    // While the output stands the mixer runs by the clock and the ring drops what does not fit: without a wake the game opens stream after stream.
    if (rt->glue && (avail < 6720u || !sound.runs)) {
      OsWin32Runtime *w32 = m30GlueWin32(rt->glue);
      if (g_wasapi.started && g_wasapi.event_handle) {
        osSetEvent(w32, (OS_HANDLE)(uintptr_t)g_wasapi.event_handle);
      }
      for (uint32_t i = 0; i < SPATIAL_MAX_STREAMS; i++) {
        if (g_wasapi.streams[i].in_use && g_wasapi.streams[i].started && g_wasapi.streams[i].event_handle) {
          osSetEvent(w32, (OS_HANDLE)(uintptr_t)g_wasapi.streams[i].event_handle);
        }
      }
    }
    // Pacing by the ring: holds the guest's 480-frame (10 ms) mixer to CoreAudio's 48 kHz DAC clock with a ~60 ms cushion, so CoreAudio does not
    // underrun.
    uint64_t period_ns = 10000000ull;
    if (g_wasapi.audio_enabled && sound.runs) {
      if (avail < 2400u)      period_ns = 5000000ull;  // prefill / catch up (<50 ms buffered)
      else if (avail > 3840u) period_ns = 13000000ull; // ease off (>80 ms buffered)
    }
    next_ns += period_ns;
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (next_ns + 50000000ull < now) next_ns = now;
    if (next_ns > now) {
      uint64_t rem = next_ns - now;
      struct timespec ts = {(time_t)(rem / 1000000000ull), (long)(rem % 1000000000ull)};
      nanosleep(&ts, NULL);
    }
  }
  rt_bg_worker_leave(rt);
  return NULL;
}

static void wasapi_start_pacing(XnRuntime *rt) {
  wasapi_out_start();
  int expected = 0;
  if (atomic_compare_exchange_strong_explicit(&g_wasapi.pace_started, &expected, 1,
                                              memory_order_acq_rel, memory_order_acquire)) {
    if (rt_bg_worker_try_enter(rt)) {
      pthread_t pt;
      if (pthread_create(&pt, NULL, wasapi_pace_thread, rt) == 0) {
        pthread_detach(pt);
      } else {
        rt_bg_worker_leave(rt);
        atomic_store_explicit(&g_wasapi.pace_started, 0, memory_order_release);
      }
    } else {
      atomic_store_explicit(&g_wasapi.pace_started, 0, memory_order_release);
    }
  }
}

static void wasapi_ensure_mem(XnRuntime *rt) {
  if (!g_wasapi.mu_inited) {
    pthread_mutex_init(&g_wasapi.mu, NULL);
    g_wasapi.mu_inited = 1;
  }
  if (g_wasapi.staging_va) return;
  // 256 KiB WASAPI staging + 512 KiB spatial object buffers (8 * 32 * 2 KiB = 512 KiB) + 64 KiB metadata = 832 KiB
  g_wasapi.staging_bytes = 832ull * 1024ull;
  if (memReserve(rt->mem, 0, g_wasapi.staging_bytes, MEM_PAGE, MEM_LO, MEM_HI, &g_wasapi.staging_va) == MEM_OK &&
      memCommit(rt->mem, g_wasapi.staging_va, g_wasapi.staging_bytes, MEM_R | MEM_W, 0) == MEM_OK) {
    HostRt *hrt = m30GlueHostRt(rt->glue);
    g_wasapi.spatial_base_va = g_wasapi.staging_va + 256ull * 1024ull;
    g_wasapi.mix_fmt_va      = g_wasapi.staging_va + g_wasapi.staging_bytes - 512ull;
    g_wasapi.spatial_fmt_va  = g_wasapi.staging_va + g_wasapi.staging_bytes - 256ull;
    g_wasapi.dev_id_va       = g_wasapi.staging_va + g_wasapi.staging_bytes - 128ull;

    // 1) Stereo 48 kHz 32-bit IEEE float WAVEFORMATEXTENSIBLE for IAudioClient::GetMixFormat
    uint8_t wf[40];
    memset(wf, 0, sizeof wf);
    uint16_t fmt_tag = 0xFFFEu, ch = 2u, block_align = 8u, bits = 32u, cb_size = 22u, valid_bits = 32u;
    uint32_t rate = 48000u, avg_bytes = 48000u * 8u, ch_mask = 3u;
    static const uint8_t kIeeeFloat[16] = {
      0x03,0x00,0x00,0x00, 0x00,0x00,0x10,0x00, 0x80,0x00,0x00,0xaa,0x00,0x38,0x9b,0x71
    };
    memcpy(wf + 0,  &fmt_tag, 2);
    memcpy(wf + 2,  &ch, 2);
    memcpy(wf + 4,  &rate, 4);
    memcpy(wf + 8,  &avg_bytes, 4);
    memcpy(wf + 12, &block_align, 2);
    memcpy(wf + 14, &bits, 2);
    memcpy(wf + 16, &cb_size, 2);
    memcpy(wf + 18, &valid_bits, 2);
    memcpy(wf + 20, &ch_mask, 4);
    memcpy(wf + 24, kIeeeFloat, 16);
    hostWrite(hrt, g_wasapi.mix_fmt_va, wf, sizeof wf);

    // 2) Mono 48 kHz 32-bit IEEE float WAVEFORMATEX for ISpatialAudioClient / IAudioFormatEnumerator
    uint8_t sf[18];
    memset(sf, 0, sizeof sf);
    uint16_t sf_tag = 3u, sf_ch = 1u, sf_align = 4u, sf_bits = 32u, sf_cb = 0u;
    uint32_t sf_rate = 48000u, sf_avg = 48000u * 4u;
    memcpy(sf + 0,  &sf_tag, 2);
    memcpy(sf + 2,  &sf_ch, 2);
    memcpy(sf + 4,  &sf_rate, 4);
    memcpy(sf + 8,  &sf_avg, 4);
    memcpy(sf + 12, &sf_align, 2);
    memcpy(sf + 14, &sf_bits, 2);
    memcpy(sf + 16, &sf_cb, 2);
    hostWrite(hrt, g_wasapi.spatial_fmt_va, sf, sizeof sf);

    static const uint16_t kDevId[] = {'x','n','a','t','i','v','e','-','a','u','d','i','o',0};
    hostWrite(hrt, g_wasapi.dev_id_va, kDevId, sizeof kDevId);
  }
  if (!g_wasapi.ring_inited) {
    g_wasapi.sample_rate = 48000u;
    g_wasapi.channels = 2u;
    g_wasapi.bits_per_sample = 32u;
    g_wasapi.is_float = 1;
    g_wasapi.buf_frames = WASAPI_BUF_FRAMES;
    if (xnAudioRingInit(&g_wasapi.ring, WASAPI_RING_CAP, 2u, 48000u) == 0)
      g_wasapi.ring_inited = 1;
  }
}

static void com_dispatch_wasapi(XnRuntime *rt, cpu_ctx *ctx, uint32_t kind, uint32_t slot, uint64_t obj_va, void *host_ptr) {
  uint64_t *g = cpu_ctx_gpr(ctx);
  HostRt *hrt = m30GlueHostRt(rt->glue);

  static _Atomic uint32_t wasapi_log_n = 0;
  if (slot >= 3 && atomic_fetch_add(&wasapi_log_n, 1) < 40) {
    rt_log("WASAPI call kind=%u slot=%u rdx=0x%llx r8=0x%llx r9=0x%llx",
           kind, slot, (unsigned long long)g[CPU_RDX], (unsigned long long)g[CPU_R8], (unsigned long long)g[CPU_R9]);
  }

  if (slot == 0) { // QueryInterface
    if (!g[CPU_R8]) { g[CPU_RAX] = (uint64_t)(uint32_t)E_POINTER; return; }
    if (kind != COM_KIND_WASAPI_ENUM) com_proxy_addref(rt, obj_va);
    hostWrite(hrt, g[CPU_R8], &obj_va, 8);
    g[CPU_RAX] = 0; return;
  }
  if (slot == 1) { // AddRef
    g[CPU_RAX] = (kind == COM_KIND_WASAPI_ENUM) ? 2u : com_proxy_addref(rt, obj_va);
    return;
  }
  if (slot == 2) { // Release
    if (kind == COM_KIND_WASAPI_ENUM) { g[CPU_RAX] = 1u; return; } // stateless interned singleton factory
    int freed = 0;
    uint32_t rc = com_proxy_release(rt, obj_va, &freed);
    if (kind == COM_KIND_WASAPI_SPATIAL_STREAM || kind == COM_KIND_WASAPI_SPATIAL_OBJ) {   // why do old streams keep their places?
      static _Atomic uint32_t said;
      const XnSpatialStream *s = !host_ptr ? NULL : kind == COM_KIND_WASAPI_SPATIAL_STREAM ? host_ptr : ((XnSpatialObj *)host_ptr)->stream;
      if (atomic_fetch_add(&said, 1) < 64u)
        rt_log("WASAPI spatial %s of stream %d released, %u references left", kind == COM_KIND_WASAPI_SPATIAL_STREAM ? "stream" : "object", s ? (int)s->idx : -1, rc);
    }
    if (freed && host_ptr) {
      if (kind == COM_KIND_WASAPI_SPATIAL_STREAM) {
        XnSpatialStream *st = (XnSpatialStream *)host_ptr;
        pthread_mutex_lock(&g_wasapi.mu);
        st->started = 0;
        st->has_pending = 0;
        st->pending_ns = 0;
        st->stream_live = 0;
        if (st->obj_refs == 0) st->in_use = 0;
        pthread_mutex_unlock(&g_wasapi.mu);
      } else if (kind == COM_KIND_WASAPI_SPATIAL_OBJ) {
        XnSpatialObj *o = (XnSpatialObj *)host_ptr;
        if (o->stream) {
          pthread_mutex_lock(&g_wasapi.mu);
          if (o->stream->obj_refs > 0) o->stream->obj_refs--;
          if (!o->stream->stream_live && o->stream->obj_refs == 0) o->stream->in_use = 0;
          pthread_mutex_unlock(&g_wasapi.mu);
        }
      }
    }
    g[CPU_RAX] = rc;
    return;
  }

  if (kind == COM_KIND_WASAPI_ENUM) {
    if (slot == 3) { // EnumAudioEndpoints(this, dataFlow, dwStateMask, **ppDevices)
      uint64_t coll_va = com_alloc_proxy(rt, COM_KIND_WASAPI_COLL, &g_wasapi, NULL);
      if (g[CPU_R9]) hostWrite(hrt, g[CPU_R9], &coll_va, 8);
      static _Atomic uint32_t log_enum = 0;
      if (atomic_fetch_add_explicit(&log_enum, 1, memory_order_relaxed) < 4u)
        rt_log("WASAPI IMMDeviceEnumerator::EnumAudioEndpoints -> S_OK coll=0x%llx", (unsigned long long)coll_va);
      g[CPU_RAX] = 0; return;
    }
    if (slot == 4 || slot == 5) { // GetDefaultAudioEndpoint / GetDevice
      uint64_t pp_va = (slot == 4) ? g[CPU_R9] : g[CPU_R8];
      uint64_t dev_va = com_alloc_proxy(rt, COM_KIND_WASAPI_DEV, &g_wasapi, NULL);
      if (pp_va) hostWrite(hrt, pp_va, &dev_va, 8);
      static _Atomic uint32_t log_def = 0;
      if (atomic_fetch_add_explicit(&log_def, 1, memory_order_relaxed) < 4u)
        rt_log("WASAPI IMMDeviceEnumerator::GetDefaultAudioEndpoint -> S_OK dev=0x%llx", (unsigned long long)dev_va);
      g[CPU_RAX] = 0; return;
    }
    if (slot == 6 || slot == 7) { g[CPU_RAX] = 0; return; } // Register/UnregisterEndpointNotificationCallback
    g[CPU_RAX] = (uint64_t)(uint32_t)E_NOTIMPL; return;
  }

  if (kind == COM_KIND_WASAPI_COLL) {
    if (slot == 3) { // GetCount
      uint32_t n = 1u;
      if (g[CPU_RDX]) hostWrite(hrt, g[CPU_RDX], &n, 4);
      g[CPU_RAX] = 0; return;
    }
    if (slot == 4) { // Item
      uint64_t dev_va = com_alloc_proxy(rt, COM_KIND_WASAPI_DEV, &g_wasapi, NULL);
      if (g[CPU_R8]) hostWrite(hrt, g[CPU_R8], &dev_va, 8);
      g[CPU_RAX] = 0; return;
    }
    g[CPU_RAX] = 0; return;
  }

  if (kind == COM_KIND_WASAPI_DEV) {
    if (slot == 3) { // Activate(this, riid, clsCtx, params, **ppv@stack5)
      uint8_t iid[16] = {0};
      char is[40] = {0};
      if (g[CPU_RDX]) { hostRead(hrt, g[CPU_RDX], iid, 16); fmt_guid_le(iid, is); }
      uint64_t ppv_va = xgr_stack_u64(rt, g[CPU_RSP], 5);
      int is_client = (strcmp(is, "1cb9ad4c-dbfa-4c32-b178-c2f568a703b2") == 0 ||
                       strcmp(is, "726778cd-f60a-4eda-82de-e47610cd78aa") == 0 ||
                       strcmp(is, "7ed4ee07-8e67-4cd4-8c1a-2b7a5987ad42") == 0);
      int is_spatial = (strcmp(is, "bbf8e066-aaaa-49be-9a4d-fd2a858ea27f") == 0 ||
                        strcmp(is, "caabe452-a66a-4bee-a93e-e320463f6a53") == 0);
      if (is_spatial) {
        uint64_t sp_va = com_alloc_proxy(rt, COM_KIND_WASAPI_SPATIAL_CLIENT, &g_wasapi, NULL);
        if (ppv_va) hostWrite(hrt, ppv_va, &sp_va, 8);
        static _Atomic uint32_t log_act_sp = 0;
        if (atomic_fetch_add_explicit(&log_act_sp, 1, memory_order_relaxed) < 4u)
          rt_log("WASAPI IMMDevice::Activate(ISpatialAudioClient %s) -> S_OK proxy=0x%llx", is, (unsigned long long)sp_va);
        g[CPU_RAX] = 0; return;
      }
      if (!is_client) {
        uint64_t z = 0;
        if (ppv_va) hostWrite(hrt, ppv_va, &z, 8);
        static _Atomic uint32_t log_act_no = 0;
        if (atomic_fetch_add_explicit(&log_act_no, 1, memory_order_relaxed) < 4u)
          rt_log("WASAPI IMMDevice::Activate(iid=%s) -> E_NOINTERFACE", is);
        g[CPU_RAX] = 0x80004002u; // E_NOINTERFACE
        return;
      }
      uint64_t cli_va = com_alloc_proxy(rt, COM_KIND_WASAPI_CLIENT, &g_wasapi, NULL);
      if (ppv_va) hostWrite(hrt, ppv_va, &cli_va, 8);
      static _Atomic uint32_t log_act_cli = 0;
      if (atomic_fetch_add_explicit(&log_act_cli, 1, memory_order_relaxed) < 4u)
        rt_log("WASAPI IMMDevice::Activate(IAudioClient %s) -> S_OK client=0x%llx", is, (unsigned long long)cli_va);
      g[CPU_RAX] = 0; return;
    }
    if (slot == 5) { // GetId
      if (g[CPU_RDX]) hostWrite(hrt, g[CPU_RDX], &g_wasapi.dev_id_va, 8);
      g[CPU_RAX] = 0; return;
    }
    if (slot == 6) { // GetState -> DEVICE_STATE_ACTIVE (1)
      uint32_t st = 1u;
      if (g[CPU_RDX]) hostWrite(hrt, g[CPU_RDX], &st, 4);
      g[CPU_RAX] = 0; return;
    }
    g[CPU_RAX] = (uint64_t)(uint32_t)E_NOTIMPL; return;
  }

  // ISpatialAudioClient
  if (kind == COM_KIND_WASAPI_SPATIAL_CLIENT) {
    switch (slot) {
      case 3: { // GetStaticObjectPosition(this, type, *x, *y, *z@stack5)
        uint32_t type = (uint32_t)g[CPU_RDX];
        float x = 0.0f, y = 0.0f, z = 1.0f;
        if (type == 0x2u)       { x = -1.0f; z =  1.0f; } // FrontLeft
        else if (type == 0x4u)  { x =  1.0f; z =  1.0f; } // FrontRight
        else if (type == 0x8u)  { x =  0.0f; z =  1.0f; } // FrontCenter
        else if (type == 0x20u) { x = -1.0f; z = -1.0f; } // BackLeft
        else if (type == 0x40u) { x =  1.0f; z = -1.0f; } // BackRight
        else if (type == 0x100u){ x = -1.0f; z =  0.0f; } // SideLeft
        else if (type == 0x200u){ x =  1.0f; z =  0.0f; } // SideRight
        if (g[CPU_R8]) hostWrite(hrt, g[CPU_R8], &x, 4);
        if (g[CPU_R9]) hostWrite(hrt, g[CPU_R9], &y, 4);
        uint64_t z_va = xgr_stack_u64(rt, g[CPU_RSP], 5);
        if (z_va) hostWrite(hrt, z_va, &z, 4);
        g[CPU_RAX] = 0; return;
      }
      case 4: { // GetNativeStaticObjectTypeMask(this, *mask) -> FrontLeft | FrontRight (0x6)
        uint32_t mask = 0x00000006u;
        if (g[CPU_RDX]) hostWrite(hrt, g[CPU_RDX], &mask, 4);
        g[CPU_RAX] = 0; return;
      }
      case 5: { // GetMaxDynamicObjectCount(this, *value) -> 16
        uint32_t cnt = 16u;
        if (g[CPU_RDX]) hostWrite(hrt, g[CPU_RDX], &cnt, 4);
        g[CPU_RAX] = 0; return;
      }
      case 6: { // GetSupportedAudioObjectFormatEnumerator(this, **ppEnum)
        uint64_t enum_va = com_alloc_proxy(rt, COM_KIND_WASAPI_FMT_ENUM, &g_wasapi, NULL);
        if (g[CPU_RDX]) hostWrite(hrt, g[CPU_RDX], &enum_va, 8);
        g[CPU_RAX] = 0; return;
      }
      case 7: { // GetMaxFrameCount(this, *pFmt, *pFrameCount)
        uint32_t fc = SPATIAL_FRAME_COUNT;
        if (g[CPU_R8]) hostWrite(hrt, g[CPU_R8], &fc, 4);
        g[CPU_RAX] = 0; return;
      }
      case 8: { // IsAudioObjectFormatSupported(this, *pFmt) -> S_OK
        g[CPU_RAX] = 0; return;
      }
      case 9: { // IsSpatialAudioStreamAvailable(this, riid, auxInfo) -> S_OK
        g[CPU_RAX] = 0; return;
      }
      case 10: { // ActivateSpatialAudioStream(this, *pPropVariant, riid, **ppStream)
        uint64_t pv_va = g[CPU_RDX], pp_va = g[CPU_R9];
        uint32_t static_mask = 0x6u, min_dyn = 0u, max_dyn = 16u;
        uint64_t evt_h = 0;
        if (pv_va) {
          uint8_t pv[24] = {0};
          if (hostRead(hrt, pv_va, pv, sizeof pv) == 0) {
            uint16_t vt = 0; uint32_t cb = 0; uint64_t blob_va = 0;
            memcpy(&vt, pv + 0, 2); memcpy(&cb, pv + 8, 4); memcpy(&blob_va, pv + 16, 8);
            if (vt == 0x41u && blob_va && cb >= 32u) { // VT_BLOB -> SpatialAudioObjectRenderStreamActivationParams
              uint8_t ap[40] = {0};
              if (hostRead(hrt, blob_va, ap, cb < 40u ? cb : 40u) == 0) {
                memcpy(&static_mask, ap + 8, 4);
                memcpy(&min_dyn, ap + 12, 4);
                memcpy(&max_dyn, ap + 16, 4);
                memcpy(&evt_h, ap + 24, 8);
              }
            }
          }
        }
        pthread_mutex_lock(&g_wasapi.mu);
        XnSpatialStream *st = NULL;
        for (uint32_t i = 0; i < SPATIAL_MAX_STREAMS; i++) {
          if (!g_wasapi.streams[i].in_use) {
            st = &g_wasapi.streams[i];
            memset(st, 0, sizeof *st);
            st->idx = i;
            st->in_use = 1;
            st->stream_live = 1;
            st->obj_refs = 0;
            st->static_mask = static_mask;
            st->min_dyn = min_dyn;
            st->max_dyn = max_dyn;
            st->frame_count = SPATIAL_FRAME_COUNT;
            st->event_handle = evt_h;
            break;
          }
        }
        pthread_mutex_unlock(&g_wasapi.mu);
        if (!st) { g[CPU_RAX] = (uint64_t)(uint32_t)E_OUTOFMEMORY; return; }
        uint64_t st_va = com_alloc_proxy(rt, COM_KIND_WASAPI_SPATIAL_STREAM, st, NULL);
        if (!st_va) {
          pthread_mutex_lock(&g_wasapi.mu);
          st->stream_live = 0;
          st->in_use = 0;
          pthread_mutex_unlock(&g_wasapi.mu);
          g[CPU_RAX] = (uint64_t)(uint32_t)E_OUTOFMEMORY; return;
        }
        if (pp_va) hostWrite(hrt, pp_va, &st_va, 8);
        static _Atomic uint32_t log_sp_stream = 0;
        if (atomic_fetch_add_explicit(&log_sp_stream, 1, memory_order_relaxed) < 8u)
          rt_log("WASAPI ISpatialAudioClient::ActivateSpatialAudioStream(idx=%u static=0x%x dyn=%u..%u evt=0x%llx) -> S_OK proxy=0x%llx",
                 st->idx, st->static_mask, st->min_dyn, st->max_dyn,
                 (unsigned long long)st->event_handle, (unsigned long long)st_va);
        g[CPU_RAX] = 0; return;
      }
      case 11: { // IsOffloadCapable (ISpatialAudioClient2)
        uint32_t no = 0;
        if (g[CPU_R8]) hostWrite(hrt, g[CPU_R8], &no, 4);
        g[CPU_RAX] = 0; return;
      }
      case 12: { // GetMaxFrameCountForCategory (ISpatialAudioClient2)
        uint32_t fc = SPATIAL_FRAME_COUNT;
        uint64_t out_va = xgr_stack_u64(rt, g[CPU_RSP], 5);
        if (out_va) hostWrite(hrt, out_va, &fc, 4);
        g[CPU_RAX] = 0; return;
      }
      default: g[CPU_RAX] = 0; return;
    }
  }

  // IAudioFormatEnumerator
  if (kind == COM_KIND_WASAPI_FMT_ENUM) {
    if (slot == 3) { // GetCount(this, *count)
      uint32_t n = 1u;
      if (g[CPU_RDX]) hostWrite(hrt, g[CPU_RDX], &n, 4);
      g[CPU_RAX] = 0; return;
    }
    if (slot == 4) { // GetFormat(this, idx, **ppFormat)
      uint32_t idx = (uint32_t)g[CPU_RDX];
      if (idx != 0) { g[CPU_RAX] = 0x80070057u; return; }
      if (g[CPU_R8]) hostWrite(hrt, g[CPU_R8], &g_wasapi.spatial_fmt_va, 8);
      g[CPU_RAX] = 0; return;
    }
    g[CPU_RAX] = 0; return;
  }

  // ISpatialAudioObjectRenderStream
  if (kind == COM_KIND_WASAPI_SPATIAL_STREAM) {
    XnSpatialStream *st = (XnSpatialStream *)host_ptr;
    if (!st) { g[CPU_RAX] = 0x80070057u; return; }
    switch (slot) {
      case 3: { // GetAvailableDynamicObjectCount(this, *val)
        uint32_t v = st->max_dyn ? st->max_dyn : 16u;
        if (g[CPU_RDX]) hostWrite(hrt, g[CPU_RDX], &v, 4);
        g[CPU_RAX] = 0; return;
      }
      case 4: { // GetService(this, riid, **ppv)
        uint64_t z = 0;
        if (g[CPU_R8]) hostWrite(hrt, g[CPU_R8], &z, 8);
        g[CPU_RAX] = 0x80004002u; return;
      }
      case 5: { // Start()
        pthread_mutex_lock(&g_wasapi.mu);
        st->started = 1;
        pthread_mutex_unlock(&g_wasapi.mu);
        static _Atomic uint32_t log_sp_start = 0;
        if (atomic_fetch_add_explicit(&log_sp_start, 1, memory_order_relaxed) < 8u)
          rt_log("WASAPI ISpatialAudioObjectRenderStream[%u]::Start (evt=0x%llx)",
                 st->idx, (unsigned long long)st->event_handle);
        wasapi_start_pacing(rt);
        if (st->event_handle && rt->glue) {
          osSetEvent(m30GlueWin32(rt->glue), (OS_HANDLE)(uintptr_t)st->event_handle);
        }
        g[CPU_RAX] = 0; return;
      }
      case 6: { // Stop()
        static _Atomic uint32_t said;
        if (atomic_fetch_add(&said, 1) < 32u) rt_log("WASAPI spatial stream %u stopped", st->idx);
        pthread_mutex_lock(&g_wasapi.mu);
        st->started = 0;
        st->has_pending = 0;
        st->pending_ns = 0;
        pthread_mutex_unlock(&g_wasapi.mu);
        g[CPU_RAX] = 0; return;
      }
      case 7: { // Reset()
        pthread_mutex_lock(&g_wasapi.mu);
        st->has_pending = 0;
        st->pending_ns = 0;
        pthread_mutex_unlock(&g_wasapi.mu);
        g[CPU_RAX] = 0; return;
      }
      case 8: { // BeginUpdatingAudioObjects(this, *availableDynamicObjectCount, *frameCountPerBuffer)
        uint32_t dyn = st->max_dyn ? st->max_dyn : 16u;
        uint32_t fc = st->frame_count ? st->frame_count : SPATIAL_FRAME_COUNT;
        if (g[CPU_RDX]) hostWrite(hrt, g[CPU_RDX], &dyn, 4);
        if (g[CPU_R8])  hostWrite(hrt, g[CPU_R8],  &fc,  4);
        for (uint32_t i = 0; i < st->n_objs; i++) st->objs[i].touched = 0;
        g[CPU_RAX] = 0; return;
      }
      case 9: { // EndUpdatingAudioObjects(this) -> mix all touched mono objects into the stereo ring
        uint32_t fc = st->frame_count ? st->frame_count : SPATIAL_FRAME_COUNT;
        if (fc > SPATIAL_FRAME_COUNT) fc = SPATIAL_FRAME_COUNT;
        float stereo[SPATIAL_FRAME_COUNT * 2u];
        memset(stereo, 0, (size_t)fc * 2u * sizeof(float));
        float mono[SPATIAL_FRAME_COUNT];
        for (uint32_t oi = 0; oi < st->n_objs; oi++) {
          XnSpatialObj *o = &st->objs[oi];
          if (!o->touched || !o->buf_va) continue;
          if (hostRead(hrt, o->buf_va, mono, (size_t)fc * sizeof(float)) != 0) continue;
          float gL = 0.707f, gR = 0.707f;
          if (o->type == 0x2u)       { gL = 1.0f; gR = 0.0f; } // FrontLeft
          else if (o->type == 0x4u)  { gL = 0.0f; gR = 1.0f; } // FrontRight
          else if (o->type == 0x8u)  { gL = 0.707f; gR = 0.707f; } // FrontCenter
          else if (o->type == 0x10u) { gL = 0.5f; gR = 0.5f; } // LFE
          else if (o->type == 0x20u || o->type == 0x100u) { gL = 0.75f; gR = 0.15f; } // Back/Side Left
          else if (o->type == 0x40u || o->type == 0x200u) { gL = 0.15f; gR = 0.75f; } // Back/Side Right
          else if (o->type == 0x1u) { // Dynamic 3D object: simple horizontal pan by x
            float pan = o->px;
            if (pan < -1.0f) pan = -1.0f;
            if (pan > 1.0f)  pan = 1.0f;
            gL = (0.5f - 0.5f * pan) * o->volume;
            gR = (0.5f + 0.5f * pan) * o->volume;
          }
          for (uint32_t s = 0; s < fc; s++) {
            stereo[s * 2 + 0] += mono[s] * gL;
            stereo[s * 2 + 1] += mono[s] * gR;
          }
        }
        // Mix additively across all active spatial streams instead of appending sequentially.
        pthread_mutex_lock(&g_wasapi.mu);
        if (st->has_pending) wasapi_flush_spatial_locked();
        memcpy(st->pending, stereo, (size_t)fc * 2u * sizeof(float));
        st->pending_fc = fc;
        st->pending_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        st->has_pending = 1;
        int all_ready = 1;
        for (uint32_t i = 0; i < SPATIAL_MAX_STREAMS; i++) {
          if (g_wasapi.streams[i].in_use && g_wasapi.streams[i].started && !g_wasapi.streams[i].has_pending) {
            all_ready = 0; break;
          }
        }
        if (all_ready) wasapi_flush_spatial_locked();
        pthread_mutex_unlock(&g_wasapi.mu);
        g[CPU_RAX] = 0; return;
      }
      case 10: { // ActivateSpatialAudioObject(this, AudioObjectType type, **ppObj)
        uint32_t type = (uint32_t)g[CPU_RDX];
        uint64_t pp_va = g[CPU_R8];
        pthread_mutex_lock(&g_wasapi.mu);
        XnSpatialObj *o = NULL;
        // Reuse existing static object of same type, or inactive dynamic slot, or allocate new
        for (uint32_t i = 0; i < st->n_objs; i++) {
          if ((type != 0x1u && st->objs[i].type == type) || (type == 0x1u && !st->objs[i].active)) {
            o = &st->objs[i];
            break;
          }
        }
        if (!o && st->n_objs < SPATIAL_MAX_OBJS) {
          uint32_t oi = st->n_objs++;
          o = &st->objs[oi];
          memset(o, 0, sizeof *o);
          o->stream = st;
          o->obj_idx = oi;
          o->buf_va = g_wasapi.spatial_base_va + ((uint64_t)(st->idx * SPATIAL_MAX_OBJS + oi)) * SPATIAL_OBJ_STRIDE;
        }
        if (!o) { pthread_mutex_unlock(&g_wasapi.mu); g[CPU_RAX] = 0x88890105u; return; } // SPTLAUDCLNT_E_NO_MORE_OBJECTS
        o->type = type;
        o->volume = 1.0f;
        o->px = o->py = 0.0f; o->pz = 1.0f;
        o->active = 1;
        o->touched = 0;
        st->obj_refs++;
        pthread_mutex_unlock(&g_wasapi.mu);
        uint64_t ova = com_alloc_proxy(rt, COM_KIND_WASAPI_SPATIAL_OBJ, o, NULL);
        if (!ova) {
          pthread_mutex_lock(&g_wasapi.mu);
          if (st->obj_refs > 0) st->obj_refs--;
          if (!st->stream_live && st->obj_refs == 0) st->in_use = 0;
          pthread_mutex_unlock(&g_wasapi.mu);
          g[CPU_RAX] = (uint64_t)(uint32_t)E_OUTOFMEMORY; return;
        }
        if (pp_va) hostWrite(hrt, pp_va, &ova, 8);
        g[CPU_RAX] = 0; return;
      }
      default: g[CPU_RAX] = 0; return;
    }
  }

  // ISpatialAudioObject
  if (kind == COM_KIND_WASAPI_SPATIAL_OBJ) {
    XnSpatialObj *o = (XnSpatialObj *)host_ptr;
    if (!o || !o->stream) { g[CPU_RAX] = 0x80070057u; return; }
    switch (slot) {
      case 3: { // GetBuffer(this, **ppBuffer, *pBufferLength)
        uint32_t bytes = (o->stream->frame_count ? o->stream->frame_count : SPATIAL_FRAME_COUNT) * 4u;
        if (g[CPU_RDX]) hostWrite(hrt, g[CPU_RDX], &o->buf_va, 8);
        if (g[CPU_R8])  hostWrite(hrt, g[CPU_R8],  &bytes, 4);
        o->touched = 1;
        g[CPU_RAX] = 0; return;
      }
      case 4: { // SetEndOfStream(this, frameCount)
        o->active = 0;
        g[CPU_RAX] = 0; return;
      }
      case 5: { // IsActive(this, *pIsActive)
        uint32_t act = o->active ? 1u : 0u;
        if (g[CPU_RDX]) hostWrite(hrt, g[CPU_RDX], &act, 4);
        g[CPU_RAX] = 0; return;
      }
      case 6: { // GetAudioObjectType(this, *pType)
        if (g[CPU_RDX]) hostWrite(hrt, g[CPU_RDX], &o->type, 4);
        g[CPU_RAX] = 0; return;
      }
      case 7: { // SetPosition(this, float x, float y, float z) -> XMM1, XMM2, XMM3
        cpu_ymm y1, y2, y3;
        cpu_ctx_get_ymm(ctx, 1, &y1); cpu_ctx_get_ymm(ctx, 2, &y2); cpu_ctx_get_ymm(ctx, 3, &y3);
        memcpy(&o->px, &y1, 4); memcpy(&o->py, &y2, 4); memcpy(&o->pz, &y3, 4);
        g[CPU_RAX] = 0; return;
      }
      case 8: { // SetVolume(this, float volume) -> XMM1
        cpu_ymm y1;
        cpu_ctx_get_ymm(ctx, 1, &y1);
        memcpy(&o->volume, &y1, 4);
        g[CPU_RAX] = 0; return;
      }
      default: g[CPU_RAX] = 0; return;
    }
  }

  if (kind == COM_KIND_WASAPI_CLIENT) {
    switch (slot) {
      case 3: { // Initialize(this, shareMode, flags, hnsBufDur, hnsPeriod@stack5, *pFmt@stack6, *guid@stack7)
        uint64_t fmt_va = xgr_stack_u64(rt, g[CPU_RSP], 6);
        uint8_t wf[40] = {0};
        if (fmt_va && hostRead(hrt, fmt_va, wf, 18) == 0) {
          uint16_t tag = 0, ch = 2, bits = 32; uint32_t rate = 48000;
          memcpy(&tag, wf + 0, 2); memcpy(&ch, wf + 2, 2);
          memcpy(&rate, wf + 4, 4); memcpy(&bits, wf + 14, 2);
          g_wasapi.channels = ch ? ch : 2u;
          g_wasapi.sample_rate = rate ? rate : 48000u;
          g_wasapi.bits_per_sample = bits ? bits : 32u;
          g_wasapi.is_float = (tag == 3u || (tag == 0xFFFEu && bits == 32u)) ? 1 : 0;
        }
        static _Atomic uint32_t log_init = 0;
        if (atomic_fetch_add_explicit(&log_init, 1, memory_order_relaxed) < 4u)
          rt_log("WASAPI IAudioClient::Initialize(rate=%u ch=%u bits=%u float=%d buf=%u) -> S_OK",
                 g_wasapi.sample_rate, g_wasapi.channels, g_wasapi.bits_per_sample,
                 g_wasapi.is_float, g_wasapi.buf_frames);
        g[CPU_RAX] = 0; return;
      }
      case 4: { // GetBufferSize
        uint32_t sz = g_wasapi.buf_frames ? g_wasapi.buf_frames : WASAPI_BUF_FRAMES;
        if (g[CPU_RDX]) hostWrite(hrt, g[CPU_RDX], &sz, 4);
        g[CPU_RAX] = 0; return;
      }
      case 5: { // GetStreamLatency -> 10 ms
        int64_t lat = 100000;
        if (g[CPU_RDX]) hostWrite(hrt, g[CPU_RDX], &lat, 8);
        g[CPU_RAX] = 0; return;
      }
      case 6: { // GetCurrentPadding
        uint32_t pad = g_wasapi.ring_inited ? xnAudioRingAvailableRead(&g_wasapi.ring) : 0u;
        uint32_t maxp = g_wasapi.buf_frames ? g_wasapi.buf_frames : WASAPI_BUF_FRAMES;
        if (pad > maxp) pad = maxp;
        if (g[CPU_RDX]) hostWrite(hrt, g[CPU_RDX], &pad, 4);
        g[CPU_RAX] = 0; return;
      }
      case 7: { // IsFormatSupported -> S_OK
        if (g[CPU_R9]) { uint64_t z = 0; hostWrite(hrt, g[CPU_R9], &z, 8); }
        g[CPU_RAX] = 0; return;
      }
      case 8: { // GetMixFormat
        if (g[CPU_RDX]) hostWrite(hrt, g[CPU_RDX], &g_wasapi.mix_fmt_va, 8);
        g[CPU_RAX] = 0; return;
      }
      case 9: { // GetDevicePeriod
        int64_t def_p = 100000, min_p = 50000;
        if (g[CPU_RDX]) hostWrite(hrt, g[CPU_RDX], &def_p, 8);
        if (g[CPU_R8])  hostWrite(hrt, g[CPU_R8], &min_p, 8);
        g[CPU_RAX] = 0; return;
      }
      case 10: { // Start
        if (!g_wasapi.started) {
          g_wasapi.started = 1;
          wasapi_start_pacing(rt);
        }
        g[CPU_RAX] = 0; return;
      }
      case 11: { g_wasapi.started = 0; g[CPU_RAX] = 0; return; }
      case 12: {
        pthread_mutex_lock(&g_wasapi.mu);
        if (g_wasapi.ring_inited && !g_wasapi.mac_out) {
          xnAudioRingReset(&g_wasapi.ring);
          wasapi_kid_mix_reset_locked();
        }
        pthread_mutex_unlock(&g_wasapi.mu);
        g[CPU_RAX] = 0; return;
      }
      case 13: { g_wasapi.event_handle = g[CPU_RDX]; g[CPU_RAX] = 0; return; }
      case 14: { // GetService
        uint8_t iid[16] = {0};
        if (g[CPU_RDX]) hostRead(hrt, g[CPU_RDX], iid, 16);
        char is[40]; fmt_guid_le(iid, is);
        uint32_t out_kind = (strcmp(is, "cd63314f-3fba-4a1b-812c-ef96358728e7") == 0)
                            ? COM_KIND_WASAPI_CLOCK : COM_KIND_WASAPI_RENDER;
        uint64_t svc_va = com_alloc_proxy(rt, out_kind, &g_wasapi, NULL);
        if (g[CPU_R8]) hostWrite(hrt, g[CPU_R8], &svc_va, 8);
        static _Atomic uint32_t log_svc = 0;
        if (atomic_fetch_add_explicit(&log_svc, 1, memory_order_relaxed) < 4u)
          rt_log("WASAPI IAudioClient::GetService(%s) -> S_OK proxy=0x%llx", is, (unsigned long long)svc_va);
        g[CPU_RAX] = 0; return;
      }
      case 15: { uint32_t no = 0; if (g[CPU_R8]) hostWrite(hrt, g[CPU_R8], &no, 4); g[CPU_RAX] = 0; return; }
      case 16: { g[CPU_RAX] = 0; return; }
      case 17: {
        int64_t mn = 50000, mx = 1000000;
        if (g[CPU_R9]) hostWrite(hrt, g[CPU_R9], &mn, 8);
        uint64_t mx_va = xgr_stack_u64(rt, g[CPU_RSP], 5);
        if (mx_va) hostWrite(hrt, mx_va, &mx, 8);
        g[CPU_RAX] = 0; return;
      }
      default: g[CPU_RAX] = 0; return;
    }
  }

  if (kind == COM_KIND_WASAPI_RENDER) {
    if (slot == 3) { // GetBuffer
      if (g[CPU_R8]) hostWrite(hrt, g[CPU_R8], &g_wasapi.staging_va, 8);
      g[CPU_RAX] = 0; return;
    }
    if (slot == 4) { // ReleaseBuffer
      uint32_t nframes = (uint32_t)g[CPU_RDX];
      uint32_t flags = (uint32_t)g[CPU_R8];
      if (nframes > 0 && nframes <= WASAPI_BUF_FRAMES * 2u && g_wasapi.ring_inited && g_wasapi.staging_va) {
        float stereo[WASAPI_BUF_FRAMES * 2u * 2u];
        if (flags & 2u) {
          memset(stereo, 0, (size_t)nframes * 2u * sizeof(float));
        } else {
          uint32_t ch = g_wasapi.channels ? g_wasapi.channels : 2u;
          uint32_t bpf = ch * (g_wasapi.bits_per_sample / 8u);
          size_t raw_bytes = (size_t)nframes * bpf;
          uint8_t *raw = (raw_bytes <= 256u * 1024u) ? malloc(raw_bytes) : NULL;
          if (raw && hostRead(hrt, g_wasapi.staging_va, raw, raw_bytes) == 0) {
            if (g_wasapi.is_float && g_wasapi.bits_per_sample == 32u) {
              const float *f = (const float *)raw;
              for (uint32_t i = 0; i < nframes; i++) {
                float L = f[i * ch + 0];
                float R = (ch > 1u) ? f[i * ch + 1] : L;
                if (ch >= 6u) {
                  float C = f[i * ch + 2] * 0.707f;
                  float SL = f[i * ch + 4] * 0.5f, SR = f[i * ch + 5] * 0.5f;
                  L += C + SL; R += C + SR;
                }
                stereo[i * 2 + 0] = L; stereo[i * 2 + 1] = R;
              }
            } else if (g_wasapi.bits_per_sample == 16u) {
              const int16_t *s = (const int16_t *)raw;
              for (uint32_t i = 0; i < nframes; i++) {
                stereo[i * 2 + 0] = (float)s[i * ch + 0] / 32768.0f;
                stereo[i * 2 + 1] = (float)s[i * ch + (ch > 1u ? 1 : 0)] / 32768.0f;
              }
            } else {
              memset(stereo, 0, (size_t)nframes * 2u * sizeof(float));
            }
          } else {
            memset(stereo, 0, (size_t)nframes * 2u * sizeof(float));
          }
          free(raw);
        }
        pthread_mutex_lock(&g_wasapi.mu);
        wasapi_ring_write_locked(stereo, nframes);
        pthread_mutex_unlock(&g_wasapi.mu);
        atomic_fetch_add_explicit(&g_wasapi.frames_written, nframes, memory_order_relaxed);
      }
      g[CPU_RAX] = 0; return;
    }
    g[CPU_RAX] = 0; return;
  }

  if (kind == COM_KIND_WASAPI_CLOCK) {
    if (slot == 3) {
      uint64_t f = g_wasapi.sample_rate ? g_wasapi.sample_rate : 48000ull;
      if (g[CPU_RDX]) hostWrite(hrt, g[CPU_RDX], &f, 8);
      g[CPU_RAX] = 0; return;
    }
    if (slot == 4) {
      uint64_t pos = atomic_load_explicit(&g_wasapi.frames_written, memory_order_relaxed);
      uint64_t qpc = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 100ull;
      if (g[CPU_RDX]) hostWrite(hrt, g[CPU_RDX], &pos, 8);
      if (g[CPU_R8])  hostWrite(hrt, g[CPU_R8], &qpc, 8);
      g[CPU_RAX] = 0; return;
    }
    g[CPU_RAX] = 0; return;
  }
}

static uint64_t wasapi_create_enumerator(XnRuntime *rt) {
  os_unfair_lock_lock(&rt->com_mu);
  com_register_kind_locked(rt, COM_KIND_WASAPI_ENUM,           "IMMDeviceEnumerator",             8,  com_dispatch_wasapi);
  com_register_kind_locked(rt, COM_KIND_WASAPI_COLL,           "IMMDeviceCollection",             6,  com_dispatch_wasapi);
  com_register_kind_locked(rt, COM_KIND_WASAPI_DEV,            "IMMDevice",                       8,  com_dispatch_wasapi);
  com_register_kind_locked(rt, COM_KIND_WASAPI_CLIENT,         "IAudioClient",                    20, com_dispatch_wasapi);
  com_register_kind_locked(rt, COM_KIND_WASAPI_RENDER,         "IAudioRenderClient",              6,  com_dispatch_wasapi);
  com_register_kind_locked(rt, COM_KIND_WASAPI_CLOCK,          "IAudioClock",                     6,  com_dispatch_wasapi);
  com_register_kind_locked(rt, COM_KIND_WASAPI_SPATIAL_CLIENT, "ISpatialAudioClient",             14, com_dispatch_wasapi);
  com_register_kind_locked(rt, COM_KIND_WASAPI_FMT_ENUM,       "IAudioFormatEnumerator",          6,  com_dispatch_wasapi);
  com_register_kind_locked(rt, COM_KIND_WASAPI_SPATIAL_STREAM, "ISpatialAudioObjectRenderStream", 12, com_dispatch_wasapi);
  com_register_kind_locked(rt, COM_KIND_WASAPI_SPATIAL_OBJ,    "ISpatialAudioObject",             10, com_dispatch_wasapi);
  uint64_t va = com_alloc_proxy_locked(rt, COM_KIND_WASAPI_ENUM, &g_wasapi, NULL, 1);
  os_unfair_lock_unlock(&rt->com_mu);
  wasapi_ensure_mem(rt);
  return va;
}
