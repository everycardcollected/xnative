// GameInput keeps a history of gamepad readings and delivers reading and device callbacks.

#include "xnative_gameinput.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// Public GameInput IIDs
const GUID IID_IGameInput = {
  0x11be2a7eu, 0x4254u, 0x445au, {0x9cu, 0x09u, 0xffu, 0xc4u, 0x0fu, 0x00u, 0x69u, 0x18u}
};
const GUID IID_IGameInputReading = {
  0x2156947au, 0xe1fau, 0x4de0u, {0xa3u, 0x0bu, 0xd8u, 0x12u, 0x93u, 0x1du, 0xbdu, 0x8du}
};
const GUID IID_IGameInputDevice = {
  0x31dd86fbu, 0x4c1bu, 0x408au, {0x86u, 0x8fu, 0x43u, 0x9bu, 0x3cu, 0xd4u, 0x71u, 0x25u}
};

enum {
  GI_RING_CAP  = XN_GAMEINPUT_RING_CAPACITY,
  GI_RING_MASK = XN_GAMEINPUT_RING_CAPACITY - 1,
  GI_MAX_CBS   = 32
};

static uint64_t gi_now_us(void) {
  return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000ull;
}

// Forward Internal Types
typedef struct GiSystem GiSystem;
typedef struct GiDevice GiDevice;
typedef struct GiReading GiReading;

// Ring Snapshot Payload
typedef struct GiSnapshot {
  uint64_t seq;
  uint64_t timestamp_us;
  uint32_t kind;
  uint32_t device_slot;
  GameInputGamepadState gamepad;
} GiSnapshot;

typedef struct GiRingSlot {
  _Atomic uint64_t ver; // even (seq*2) = stable, odd (seq*2 - 1) = writer updating
  GiSnapshot snap;
} GiRingSlot;

// IGameInputDevice
struct GiDevice {
  const IGameInputDeviceVtbl *v;
  _Atomic ULONG refcnt;
  uint32_t slot;
  _Atomic uint32_t status;
  GameInputDeviceInfo info;
  GameInputRumbleParams last_rumble;
};

static HRESULT gi_dev_qi(void *This, REFIID riid, void **ppv) {
  if (!ppv) return E_POINTER;
  *ppv = NULL;
  if (!riid) return E_INVALIDARG;
  if (xnGuidEqual(riid, &XN_IID_IUnknown) || xnGuidEqual(riid, &IID_IGameInputDevice)) {
    GiDevice *d = (GiDevice *)This;
    atomic_fetch_add_explicit(&d->refcnt, 1u, memory_order_relaxed);
    *ppv = d;
    return S_OK;
  }
  return E_NOINTERFACE;
}

static ULONG gi_dev_addref(void *This) {
  GiDevice *d = (GiDevice *)This;
  return atomic_fetch_add_explicit(&d->refcnt, 1u, memory_order_relaxed) + 1u;
}

static ULONG gi_dev_release(void *This) {
  GiDevice *d = (GiDevice *)This;
  ULONG prev = atomic_fetch_sub_explicit(&d->refcnt, 1u, memory_order_acq_rel);
  if (prev == 1u) {
    free(d);
    return 0u;
  }
  return prev - 1u;
}

static const GameInputDeviceInfo *gi_dev_get_info(void *This) {
  GiDevice *d = (GiDevice *)This;
  return &d->info;
}

static uint32_t gi_dev_get_status(void *This) {
  GiDevice *d = (GiDevice *)This;
  return atomic_load_explicit(&d->status, memory_order_acquire);
}

static void gi_dev_get_battery(void *This, void *state) {
  (void)This;
  if (state) memset(state, 0, 16);
}

static HRESULT gi_dev_create_ffb(void *This, uint32_t m, const void *p, void **eff) {
  (void)This; (void)m; (void)p;
  if (eff) *eff = NULL;
  return GAMEINPUT_E_FEEDBACK_NOT_SUPPORTED;
}

static uint8_t gi_dev_ffb_on(void *This, uint32_t m) { (void)This; (void)m; return 0u; }
static void gi_dev_ffb_gain(void *This, uint32_t m, float g) { (void)This; (void)m; (void)g; }
static HRESULT gi_dev_haptic(void *This, uint32_t m, const void *p) {
  (void)This; (void)m; (void)p;
  return GAMEINPUT_E_FEEDBACK_NOT_SUPPORTED;
}

static void gi_dev_set_rumble(void *This, const GameInputRumbleParams *params) {
  GiDevice *d = (GiDevice *)This;
  if (params) {
    d->last_rumble = *params;
  } else {
    memset(&d->last_rumble, 0, sizeof(d->last_rumble));
  }
}

static void gi_dev_set_sync(void *This, uint8_t en) { (void)This; (void)en; }
static void gi_dev_send_sync_hint(void *This) { (void)This; }
static void gi_dev_power_off(void *This) { (void)This; }
static HRESULT gi_dev_create_raw(void *This, uint32_t id, uint32_t k, void **r) {
  (void)This; (void)id; (void)k; if (r) *r = NULL; return E_NOTIMPL;
}
static HRESULT gi_dev_get_raw_feat(void *This, uint32_t id, void **r) {
  (void)This; (void)id; if (r) *r = NULL; return E_NOTIMPL;
}
static HRESULT gi_dev_set_raw_feat(void *This, void *r) { (void)This; (void)r; return E_NOTIMPL; }
static HRESULT gi_dev_send_raw_out(void *This, void *r) { (void)This; (void)r; return E_NOTIMPL; }
static HRESULT gi_dev_send_raw_out_resp(void *This, void *req, void **resp) {
  (void)This; (void)req; if (resp) *resp = NULL; return E_NOTIMPL;
}
static HRESULT gi_dev_raw_ioctl(void *This, uint32_t c, size_t is, const void *ib, size_t os, void *ob, size_t *out) {
  (void)This; (void)c; (void)is; (void)ib; (void)os; (void)ob; if (out) *out = 0; return E_NOTIMPL;
}
static uint8_t gi_dev_acq_raw(void *This, uint64_t t) { (void)This; (void)t; return 0u; }
static void gi_dev_rel_raw(void *This) { (void)This; }

static const IGameInputDeviceVtbl g_gi_device_vtbl = {
  .QueryInterface = gi_dev_qi,
  .AddRef = gi_dev_addref,
  .Release = gi_dev_release,
  .GetDeviceInfo = gi_dev_get_info,
  .GetDeviceStatus = gi_dev_get_status,
  .GetBatteryState = gi_dev_get_battery,
  .CreateForceFeedbackEffect = gi_dev_create_ffb,
  .IsForceFeedbackMotorPoweredOn = gi_dev_ffb_on,
  .SetForceFeedbackMotorGain = gi_dev_ffb_gain,
  .SetHapticMotorState = gi_dev_haptic,
  .SetRumbleState = gi_dev_set_rumble,
  .SetInputSynchronizationState = gi_dev_set_sync,
  .SendInputSynchronizationHint = gi_dev_send_sync_hint,
  .PowerOff = gi_dev_power_off,
  .CreateRawDeviceReport = gi_dev_create_raw,
  .GetRawDeviceFeature = gi_dev_get_raw_feat,
  .SetRawDeviceFeature = gi_dev_set_raw_feat,
  .SendRawDeviceOutput = gi_dev_send_raw_out,
  .SendRawDeviceOutputWithResponse = gi_dev_send_raw_out_resp,
  .ExecuteRawDeviceIoControl = gi_dev_raw_ioctl,
  .AcquireExclusiveRawDeviceAccess = gi_dev_acq_raw,
  .ReleaseExclusiveRawDeviceAccess = gi_dev_rel_raw
};

static GiDevice *gi_device_create(uint32_t slot, uint32_t supported_input, uint8_t connected) {
  GiDevice *d = (GiDevice *)calloc(1, sizeof(*d));
  if (!d) return NULL;
  d->v = &g_gi_device_vtbl;
  atomic_init(&d->refcnt, 1u);
  d->slot = slot;
  uint32_t st = connected ? (GameInputDeviceConnected | GameInputDeviceInputEnabled | GameInputDeviceOutputEnabled)
                          : GameInputDeviceNoStatus;
  atomic_init(&d->status, st);
  d->info.infoSize = (uint32_t)sizeof(GameInputDeviceInfo);
  d->info.vendorId = 0x045Eu; // Virtual console controller vendor
  d->info.productId = (uint16_t)(0x0B12u + slot);
  d->info.revisionNumber = 1u;
  d->info.supportedInput = supported_input;
  d->info.deviceId[0] = (uint8_t)(slot + 1u);
  d->info.deviceRootId[0] = (uint8_t)(slot + 1u);
  return d;
}

// IGameInputReading
struct GiReading {
  const IGameInputReadingVtbl *v;
  _Atomic ULONG refcnt;
  GiSnapshot snap;
  GiDevice *device;
};

static HRESULT gi_read_qi(void *This, REFIID riid, void **ppv) {
  if (!ppv) return E_POINTER;
  *ppv = NULL;
  if (!riid) return E_INVALIDARG;
  if (xnGuidEqual(riid, &XN_IID_IUnknown) || xnGuidEqual(riid, &IID_IGameInputReading)) {
    GiReading *r = (GiReading *)This;
    atomic_fetch_add_explicit(&r->refcnt, 1u, memory_order_relaxed);
    *ppv = r;
    return S_OK;
  }
  return E_NOINTERFACE;
}

static ULONG gi_read_addref(void *This) {
  GiReading *r = (GiReading *)This;
  return atomic_fetch_add_explicit(&r->refcnt, 1u, memory_order_relaxed) + 1u;
}

static ULONG gi_read_release(void *This) {
  GiReading *r = (GiReading *)This;
  ULONG prev = atomic_fetch_sub_explicit(&r->refcnt, 1u, memory_order_acq_rel);
  if (prev == 1u) {
    if (r->device) {
      r->device->v->Release(r->device);
      r->device = NULL;
    }
    free(r);
    return 0u;
  }
  return prev - 1u;
}

static uint32_t gi_read_get_kind(void *This) {
  return ((GiReading *)This)->snap.kind;
}

static uint64_t gi_read_get_seq(void *This, uint32_t inputKind) {
  GiReading *r = (GiReading *)This;
  if ((r->snap.kind & inputKind) == 0) return 0u;
  return r->snap.seq;
}

static uint64_t gi_read_get_ts(void *This) {
  return ((GiReading *)This)->snap.timestamp_us;
}

static void gi_read_get_device(void *This, IGameInputDevice **device) {
  GiReading *r = (GiReading *)This;
  if (!device) return;
  if (r->device) {
    r->device->v->AddRef(r->device);
    *device = (IGameInputDevice *)r->device;
  } else {
    *device = NULL;
  }
}

static uint8_t gi_read_get_raw(void *This, void **report) {
  (void)This; if (report) *report = NULL; return 0u;
}
static uint32_t gi_read_axis_cnt(void *This) { (void)This; return 0u; }
static uint32_t gi_read_axis_st(void *This, uint32_t c, float *a) { (void)This; (void)c; (void)a; return 0u; }
static uint32_t gi_read_btn_cnt(void *This) { (void)This; return 0u; }
static uint32_t gi_read_btn_st(void *This, uint32_t c, uint8_t *a) { (void)This; (void)c; (void)a; return 0u; }
static uint32_t gi_read_sw_cnt(void *This) { (void)This; return 0u; }
static uint32_t gi_read_sw_st(void *This, uint32_t c, uint32_t *a) { (void)This; (void)c; (void)a; return 0u; }

static uint32_t gi_read_key_cnt(void *This) { (void)This; return 0u; }

static uint32_t gi_read_key_st(void *This, uint32_t count, GameInputKeyState *arr) {
  (void)This; (void)count; (void)arr; return 0u;
}

static uint8_t gi_read_mouse_st(void *This, GameInputMouseState *state) {
  (void)This; (void)state; return 0u;
}

static uint32_t gi_read_touch_cnt(void *This) { (void)This; return 0u; }
static uint32_t gi_read_touch_st(void *This, uint32_t c, void *a) { (void)This; (void)c; (void)a; return 0u; }
static uint8_t gi_read_motion_st(void *This, void *s) { (void)This; (void)s; return 0u; }
static uint8_t gi_read_arcade_st(void *This, void *s) { (void)This; (void)s; return 0u; }
static uint8_t gi_read_flight_st(void *This, void *s) { (void)This; (void)s; return 0u; }

static uint8_t gi_read_gamepad_st(void *This, GameInputGamepadState *state) {
  GiReading *r = (GiReading *)This;
  if (!state || !(r->snap.kind & GameInputKindGamepad)) return 0u;
  *state = r->snap.gamepad;
  return 1u;
}

static uint8_t gi_read_wheel_st(void *This, void *s) { (void)This; (void)s; return 0u; }
static uint8_t gi_read_uinav_st(void *This, void *s) { (void)This; (void)s; return 0u; }

static const IGameInputReadingVtbl g_gi_reading_vtbl = {
  .QueryInterface = gi_read_qi,
  .AddRef = gi_read_addref,
  .Release = gi_read_release,
  .GetInputKind = gi_read_get_kind,
  .GetSequenceNumber = gi_read_get_seq,
  .GetTimestamp = gi_read_get_ts,
  .GetDevice = gi_read_get_device,
  .GetRawReport = gi_read_get_raw,
  .GetControllerAxisCount = gi_read_axis_cnt,
  .GetControllerAxisState = gi_read_axis_st,
  .GetControllerButtonCount = gi_read_btn_cnt,
  .GetControllerButtonState = gi_read_btn_st,
  .GetControllerSwitchCount = gi_read_sw_cnt,
  .GetControllerSwitchState = gi_read_sw_st,
  .GetKeyCount = gi_read_key_cnt,
  .GetKeyState = gi_read_key_st,
  .GetMouseState = gi_read_mouse_st,
  .GetTouchCount = gi_read_touch_cnt,
  .GetTouchState = gi_read_touch_st,
  .GetMotionState = gi_read_motion_st,
  .GetArcadeStickState = gi_read_arcade_st,
  .GetFlightStickState = gi_read_flight_st,
  .GetGamepadState = gi_read_gamepad_st,
  .GetRacingWheelState = gi_read_wheel_st,
  .GetUiNavigationState = gi_read_uinav_st
};

// Callback Entries
typedef struct GiReadingCbEntry {
  int in_use;
  int active;
  GameInputCallbackToken token;
  IGameInputDevice *device_filter;
  uint32_t kind_filter;
  float analog_threshold;
  void *context;
  GameInputReadingCallback fn;
} GiReadingCbEntry;

typedef struct GiDeviceCbEntry {
  int in_use;
  int active;
  GameInputCallbackToken token;
  IGameInputDevice *device_filter;
  uint32_t kind_filter;
  uint32_t status_filter;
  void *context;
  GameInputDeviceCallback fn;
} GiDeviceCbEntry;

// IGameInput
struct GiSystem {
  const IGameInputVtbl *v;
  _Atomic ULONG refcnt;

  // Reading ring (writers serialize via write_mu; readers never lock)
  pthread_mutex_t write_mu;
  _Atomic uint64_t published_seq;
  GiRingSlot ring[GI_RING_CAP];

  // Virtual host devices: 0..3 = gamepads, 4 = keyboard, 5 = mouse, 6..7 = extra
  GiDevice *devices[XN_GAMEINPUT_MAX_DEVICES];

  // Callback registry
  pthread_mutex_t cb_mu;
  uint64_t next_token;
  GiReadingCbEntry reading_cbs[GI_MAX_CBS];
  GiDeviceCbEntry device_cbs[GI_MAX_CBS];
  _Atomic uint32_t focus_policy;
};

static GiReading *gi_reading_from_snap(GiSystem *gi, const GiSnapshot *snap) {
  GiReading *r = (GiReading *)calloc(1, sizeof(*r));
  if (!r) return NULL;
  r->v = &g_gi_reading_vtbl;
  atomic_init(&r->refcnt, 1u);
  r->snap = *snap;
  if (snap->device_slot < XN_GAMEINPUT_MAX_DEVICES && gi->devices[snap->device_slot]) {
    r->device = gi->devices[snap->device_slot];
    r->device->v->AddRef(r->device);
  }
  return r;
}

// Lock-free seqlock read of sequence `seq`. Returns 1 if exact snapshot `seq` was read consistently.
static int gi_ring_read_seq(const GiSystem *gi, uint64_t seq, GiSnapshot *out) {
  if (seq == 0) return 0;
  const GiRingSlot *slot = &gi->ring[(seq - 1u) & GI_RING_MASK];
  for (int attempt = 0; attempt < 8; attempt++) {
    uint64_t v1 = atomic_load_explicit(&slot->ver, memory_order_acquire);
    if ((v1 & 1u) != 0) continue; // writer active
    if ((v1 >> 1) != seq) return 0; // overwritten or uninitialized
    GiSnapshot tmp = slot->snap;
    atomic_thread_fence(memory_order_acquire);
    uint64_t v2 = atomic_load_explicit(&slot->ver, memory_order_acquire);
    if (v1 == v2) {
      *out = tmp;
      return 1;
    }
  }
  return 0;
}

static int gi_match_filter(const GiSystem *gi, const GiSnapshot *snap,
                           uint32_t kind, IGameInputDevice *device) {
  if ((snap->kind & kind) == 0) return 0;
  if (device) {
    if (snap->device_slot >= XN_GAMEINPUT_MAX_DEVICES) return 0;
    if ((IGameInputDevice *)gi->devices[snap->device_slot] != device) return 0;
  }
  return 1;
}

// The newest reading of from .. oldest (oldest >= 1) that fits and is not later than `latest_us`.
static HRESULT gi_find_back(GiSystem *gi, uint64_t from, uint64_t oldest, uint32_t kind, IGameInputDevice *device, uint64_t latest_us,
                            IGameInputReading **reading) {
  for (uint64_t s = from; s >= oldest; s--) {
    GiSnapshot snap;
    if (gi_ring_read_seq(gi, s, &snap) && gi_match_filter(gi, &snap, kind, device) && snap.timestamp_us <= latest_us) {
      GiReading *r = gi_reading_from_snap(gi, &snap);
      if (!r) return E_OUTOFMEMORY;
      *reading = (IGameInputReading *)r;
      return S_OK;
    }
  }
  return GAMEINPUT_E_READING_NOT_FOUND;
}

static HRESULT gi_sys_qi(void *This, REFIID riid, void **ppv) {
  if (!ppv) return E_POINTER;
  *ppv = NULL;
  if (!riid) return E_INVALIDARG;
  if (xnGuidEqual(riid, &XN_IID_IUnknown) || xnGuidEqual(riid, &IID_IGameInput)) {
    GiSystem *gi = (GiSystem *)This;
    atomic_fetch_add_explicit(&gi->refcnt, 1u, memory_order_relaxed);
    *ppv = gi;
    return S_OK;
  }
  return E_NOINTERFACE;
}

static ULONG gi_sys_addref(void *This) {
  GiSystem *gi = (GiSystem *)This;
  return atomic_fetch_add_explicit(&gi->refcnt, 1u, memory_order_relaxed) + 1u;
}

static ULONG gi_sys_release(void *This) {
  GiSystem *gi = (GiSystem *)This;
  ULONG prev = atomic_fetch_sub_explicit(&gi->refcnt, 1u, memory_order_acq_rel);
  if (prev == 1u) {
    for (uint32_t i = 0; i < XN_GAMEINPUT_MAX_DEVICES; i++) {
      if (gi->devices[i]) {
        gi->devices[i]->v->Release(gi->devices[i]);
        gi->devices[i] = NULL;
      }
    }
    pthread_mutex_destroy(&gi->cb_mu);
    pthread_mutex_destroy(&gi->write_mu);
    free(gi);
    return 0u;
  }
  return prev - 1u;
}

static uint64_t gi_sys_get_timestamp(void *This) {
  (void)This;
  return gi_now_us();
}

static HRESULT gi_sys_get_current_reading(void *This, uint32_t inputKind,
                                          IGameInputDevice *device,
                                          IGameInputReading **reading) {
  GiSystem *gi = (GiSystem *)This;
  if (!reading) return E_POINTER;
  *reading = NULL;
  if (inputKind == GameInputKindUnknown) return E_INVALIDARG;

  uint64_t pub = atomic_load_explicit(&gi->published_seq, memory_order_acquire);
  if (pub == 0) return GAMEINPUT_E_READING_NOT_FOUND;

  uint64_t oldest = (pub > GI_RING_CAP) ? (pub - GI_RING_CAP + 1u) : 1u;
  return gi_find_back(gi, pub, oldest, inputKind, device, UINT64_MAX, reading);
}

static HRESULT gi_sys_get_next_reading(void *This, IGameInputReading *ref,
                                       uint32_t inputKind, IGameInputDevice *device,
                                       IGameInputReading **reading) {
  GiSystem *gi = (GiSystem *)This;
  if (!reading) return E_POINTER;
  *reading = NULL;
  if (!ref || inputKind == GameInputKindUnknown) return E_INVALIDARG;

  GiReading *rr = (GiReading *)ref;
  uint64_t ref_seq = rr->snap.seq;
  uint64_t pub = atomic_load_explicit(&gi->published_seq, memory_order_acquire);
  if (pub == 0 || ref_seq == 0) return GAMEINPUT_E_READING_NOT_FOUND;

  uint64_t oldest = (pub > GI_RING_CAP) ? (pub - GI_RING_CAP + 1u) : 1u;
  if (ref_seq < oldest) {
    return GAMEINPUT_E_REFERENCE_READING_TOO_OLD;
  }
  if (ref_seq >= pub) {
    return GAMEINPUT_E_READING_NOT_FOUND;
  }

  for (uint64_t s = ref_seq + 1u; s <= pub; s++) {
    GiSnapshot snap;
    if (gi_ring_read_seq(gi, s, &snap) && gi_match_filter(gi, &snap, inputKind, device)) {
      GiReading *r = gi_reading_from_snap(gi, &snap);
      if (!r) return E_OUTOFMEMORY;
      *reading = (IGameInputReading *)r;
      return S_OK;
    }
  }
  return GAMEINPUT_E_READING_NOT_FOUND;
}

static HRESULT gi_sys_get_previous_reading(void *This, IGameInputReading *ref,
                                           uint32_t inputKind, IGameInputDevice *device,
                                           IGameInputReading **reading) {
  GiSystem *gi = (GiSystem *)This;
  if (!reading) return E_POINTER;
  *reading = NULL;
  if (!ref || inputKind == GameInputKindUnknown) return E_INVALIDARG;

  GiReading *rr = (GiReading *)ref;
  uint64_t ref_seq = rr->snap.seq;
  uint64_t pub = atomic_load_explicit(&gi->published_seq, memory_order_acquire);
  if (pub == 0 || ref_seq == 0) return GAMEINPUT_E_READING_NOT_FOUND;

  uint64_t oldest = (pub > GI_RING_CAP) ? (pub - GI_RING_CAP + 1u) : 1u;
  if (ref_seq < oldest) {
    return GAMEINPUT_E_REFERENCE_READING_TOO_OLD;
  }
  if (ref_seq <= oldest) {
    return GAMEINPUT_E_READING_NOT_FOUND;
  }

  return gi_find_back(gi, ref_seq - 1u, oldest, inputKind, device, UINT64_MAX, reading);
}

static HRESULT gi_sys_get_temporal_reading(void *This, uint64_t timestamp,
                                           IGameInputDevice *device,
                                           IGameInputReading **reading) {
  GiSystem *gi = (GiSystem *)This;
  if (!reading) return E_POINTER;
  *reading = NULL;

  uint64_t pub = atomic_load_explicit(&gi->published_seq, memory_order_acquire);
  if (pub == 0) return GAMEINPUT_E_READING_NOT_FOUND;

  uint64_t oldest = (pub > GI_RING_CAP) ? (pub - GI_RING_CAP + 1u) : 1u;
  return gi_find_back(gi, pub, oldest, 0xFFFFFFFFu, device, timestamp, reading);
}

static HRESULT gi_sys_register_reading_cb(void *This, IGameInputDevice *device,
                                          uint32_t inputKind, float analogThreshold,
                                          void *context, GameInputReadingCallback callbackFunc,
                                          GameInputCallbackToken *callbackToken) {
  GiSystem *gi = (GiSystem *)This;
  if (!callbackFunc || inputKind == GameInputKindUnknown) return E_INVALIDARG;

  pthread_mutex_lock(&gi->cb_mu);
  int slot = -1;
  for (int i = 0; i < GI_MAX_CBS; i++) {
    if (!gi->reading_cbs[i].in_use) {
      slot = i;
      break;
    }
  }
  if (slot < 0) {
    pthread_mutex_unlock(&gi->cb_mu);
    return E_OUTOFMEMORY;
  }

  GameInputCallbackToken tok = ++gi->next_token;
  gi->reading_cbs[slot].in_use = 1;
  gi->reading_cbs[slot].active = 1;
  gi->reading_cbs[slot].token = tok;
  gi->reading_cbs[slot].device_filter = device;
  gi->reading_cbs[slot].kind_filter = inputKind;
  gi->reading_cbs[slot].analog_threshold = analogThreshold;
  gi->reading_cbs[slot].context = context;
  gi->reading_cbs[slot].fn = callbackFunc;
  pthread_mutex_unlock(&gi->cb_mu);

  if (callbackToken) *callbackToken = tok;
  return S_OK;
}

static HRESULT gi_sys_register_device_cb(void *This, IGameInputDevice *device,
                                         uint32_t inputKind, uint32_t statusFilter,
                                         uint32_t enumerationKind, void *context,
                                         GameInputDeviceCallback callbackFunc,
                                         GameInputCallbackToken *callbackToken) {
  GiSystem *gi = (GiSystem *)This;
  if (!callbackFunc) return E_INVALIDARG;

  pthread_mutex_lock(&gi->cb_mu);
  int slot = -1;
  for (int i = 0; i < GI_MAX_CBS; i++) {
    if (!gi->device_cbs[i].in_use) {
      slot = i;
      break;
    }
  }
  if (slot < 0) {
    pthread_mutex_unlock(&gi->cb_mu);
    return E_OUTOFMEMORY;
  }

  GameInputCallbackToken tok = ++gi->next_token;
  gi->device_cbs[slot].in_use = 1;
  gi->device_cbs[slot].active = 1;
  gi->device_cbs[slot].token = tok;
  gi->device_cbs[slot].device_filter = device;
  gi->device_cbs[slot].kind_filter = inputKind;
  gi->device_cbs[slot].status_filter = statusFilter;
  gi->device_cbs[slot].context = context;
  gi->device_cbs[slot].fn = callbackFunc;
  pthread_mutex_unlock(&gi->cb_mu);

  if (callbackToken) *callbackToken = tok;

  if (enumerationKind != GameInputNoEnumeration) {
    uint64_t ts = gi_now_us();
    for (uint32_t i = 0; i < XN_GAMEINPUT_MAX_DEVICES; i++) {
      GiDevice *d = gi->devices[i];
      if (!d) continue;
      uint32_t st = atomic_load_explicit(&d->status, memory_order_acquire);
      if ((st & statusFilter) && (d->info.supportedInput & inputKind) &&
          (!device || device == (IGameInputDevice *)d)) {
        callbackFunc(tok, context, (IGameInputDevice *)d, ts, st, GameInputDeviceNoStatus);
      }
    }
  }
  return S_OK;
}

static HRESULT gi_sys_reg_sysbtn_cb(void *This, IGameInputDevice *d, uint32_t b,
                                    void *ctx, void *fn, GameInputCallbackToken *tok) {
  (void)This; (void)d; (void)b; (void)ctx; (void)fn;
  if (tok) *tok = 0;
  return E_NOTIMPL;
}

static HRESULT gi_sys_reg_kbdlayout_cb(void *This, IGameInputDevice *d,
                                       void *ctx, void *fn, GameInputCallbackToken *tok) {
  (void)This; (void)d; (void)ctx; (void)fn;
  if (tok) *tok = 0;
  return E_NOTIMPL;
}

static void gi_sys_stop_cb(void *This, GameInputCallbackToken token) {
  GiSystem *gi = (GiSystem *)This;
  pthread_mutex_lock(&gi->cb_mu);
  for (int i = 0; i < GI_MAX_CBS; i++) {
    if (gi->reading_cbs[i].in_use && gi->reading_cbs[i].token == token) {
      gi->reading_cbs[i].active = 0;
    }
    if (gi->device_cbs[i].in_use && gi->device_cbs[i].token == token) {
      gi->device_cbs[i].active = 0;
    }
  }
  pthread_mutex_unlock(&gi->cb_mu);
}

static uint8_t gi_sys_unregister_cb(void *This, GameInputCallbackToken token, uint64_t timeoutUs) {
  (void)timeoutUs;
  GiSystem *gi = (GiSystem *)This;
  uint8_t found = 0u;
  pthread_mutex_lock(&gi->cb_mu);
  for (int i = 0; i < GI_MAX_CBS; i++) {
    if (gi->reading_cbs[i].in_use && gi->reading_cbs[i].token == token) {
      memset(&gi->reading_cbs[i], 0, sizeof(gi->reading_cbs[i]));
      found = 1u;
    }
    if (gi->device_cbs[i].in_use && gi->device_cbs[i].token == token) {
      memset(&gi->device_cbs[i], 0, sizeof(gi->device_cbs[i]));
      found = 1u;
    }
  }
  pthread_mutex_unlock(&gi->cb_mu);
  return found;
}

static HRESULT gi_sys_create_disp(void *This, void **d) { (void)This; if (d) *d = NULL; return E_NOTIMPL; }
static HRESULT gi_sys_create_agg(void *This, uint32_t k, IGameInputDevice **d) {
  (void)This; (void)k; if (d) *d = NULL; return E_NOTIMPL;
}
static HRESULT gi_sys_find_id(void *This, const void *v, IGameInputDevice **d) {
  (void)This; (void)v; if (d) *d = NULL; return GAMEINPUT_E_DEVICE_NOT_FOUND;
}
static HRESULT gi_sys_find_obj(void *This, XnIUnknown *v, IGameInputDevice **d) {
  (void)This; (void)v; if (d) *d = NULL; return GAMEINPUT_E_DEVICE_NOT_FOUND;
}
static HRESULT gi_sys_find_hdl(void *This, HANDLE v, IGameInputDevice **d) {
  (void)This; (void)v; if (d) *d = NULL; return GAMEINPUT_E_DEVICE_NOT_FOUND;
}
static HRESULT gi_sys_find_str(void *This, const WCHAR *v, IGameInputDevice **d) {
  (void)This; (void)v; if (d) *d = NULL; return GAMEINPUT_E_DEVICE_NOT_FOUND;
}
static HRESULT gi_sys_oem(void *This, uint16_t vid, uint16_t pid, uint8_t i, uint8_t c) {
  (void)This; (void)vid; (void)pid; (void)i; (void)c; return S_OK;
}
static void gi_sys_focus(void *This, uint32_t policy) {
  GiSystem *gi = (GiSystem *)This;
  atomic_store_explicit(&gi->focus_policy, policy, memory_order_relaxed);
}

static const IGameInputVtbl g_gi_system_vtbl = {
  .QueryInterface = gi_sys_qi,
  .AddRef = gi_sys_addref,
  .Release = gi_sys_release,
  .GetCurrentTimestamp = gi_sys_get_timestamp,
  .GetCurrentReading = gi_sys_get_current_reading,
  .GetNextReading = gi_sys_get_next_reading,
  .GetPreviousReading = gi_sys_get_previous_reading,
  .GetTemporalReading = gi_sys_get_temporal_reading,
  .RegisterReadingCallback = gi_sys_register_reading_cb,
  .RegisterDeviceCallback = gi_sys_register_device_cb,
  .RegisterSystemButtonCallback = gi_sys_reg_sysbtn_cb,
  .RegisterKeyboardLayoutCallback = gi_sys_reg_kbdlayout_cb,
  .StopCallback = gi_sys_stop_cb,
  .UnregisterCallback = gi_sys_unregister_cb,
  .CreateDispatcher = gi_sys_create_disp,
  .CreateAggregateDevice = gi_sys_create_agg,
  .FindDeviceFromId = gi_sys_find_id,
  .FindDeviceFromObject = gi_sys_find_obj,
  .FindDeviceFromPlatformHandle = gi_sys_find_hdl,
  .FindDeviceFromPlatformString = gi_sys_find_str,
  .EnableOemDeviceSupport = gi_sys_oem,
  .SetFocusPolicy = gi_sys_focus
};

// Internal Publish & Callback Dispatch
static HRESULT gi_publish_snapshot(GiSystem *gi, GiSnapshot *snap) {
  pthread_mutex_lock(&gi->write_mu);
  uint64_t seq = atomic_load_explicit(&gi->published_seq, memory_order_relaxed) + 1u;
  snap->seq = seq;
  if (snap->timestamp_us == 0) {
    snap->timestamp_us = gi_now_us();
  }

  GiRingSlot *slot = &gi->ring[(seq - 1u) & GI_RING_MASK];
  // Seqlock write protocol: odd = updating, write payload, even = committed.
  atomic_store_explicit(&slot->ver, seq * 2u - 1u, memory_order_release);
  atomic_thread_fence(memory_order_release);
  slot->snap = *snap;
  atomic_store_explicit(&slot->ver, seq * 2u, memory_order_release);
  atomic_store_explicit(&gi->published_seq, seq, memory_order_release);
  pthread_mutex_unlock(&gi->write_mu);

  // Snapshot matching active callbacks without holding cb_mu during callback invocation.
  GiReadingCbEntry to_fire[GI_MAX_CBS];
  int fire_count = 0;
  IGameInputDevice *dev_ptr = (snap->device_slot < XN_GAMEINPUT_MAX_DEVICES)
                                  ? (IGameInputDevice *)gi->devices[snap->device_slot]
                                  : NULL;

  pthread_mutex_lock(&gi->cb_mu);
  for (int i = 0; i < GI_MAX_CBS; i++) {
    GiReadingCbEntry *e = &gi->reading_cbs[i];
    if (!e->in_use || !e->active || !e->fn) continue;
    if ((e->kind_filter & snap->kind) == 0) continue;
    if (e->device_filter && e->device_filter != dev_ptr) continue;
    to_fire[fire_count++] = *e;
  }
  pthread_mutex_unlock(&gi->cb_mu);

  if (fire_count > 0) {
    GiReading *r = gi_reading_from_snap(gi, snap);
    if (r) {
      for (int i = 0; i < fire_count; i++) {
        to_fire[i].fn(to_fire[i].token, to_fire[i].context, (IGameInputReading *)r, 0u);
      }
      r->v->Release(r);
    }
  }
  return S_OK;
}

// Public Entry Point (GameInput.dll #1)
HRESULT GameInputCreate(IGameInput **gameInput) {
  if (!gameInput) return E_POINTER;
  *gameInput = NULL;

  GiSystem *gi = (GiSystem *)calloc(1, sizeof(*gi));
  if (!gi) return E_OUTOFMEMORY;

  gi->v = &g_gi_system_vtbl;
  atomic_init(&gi->refcnt, 1u);
  atomic_init(&gi->published_seq, 0u);
  atomic_init(&gi->focus_policy, 0u);
  pthread_mutex_init(&gi->write_mu, NULL);
  pthread_mutex_init(&gi->cb_mu, NULL);

  for (uint32_t i = 0; i < GI_RING_CAP; i++) {
    atomic_init(&gi->ring[i].ver, 0u);
  }

  // Create default virtual device slots: 0..3 gamepads, 4 keyboard, 5 mouse.
  for (uint32_t i = 0; i < 4; i++) {
    gi->devices[i] = gi_device_create(i, GameInputKindGamepad | GameInputKindController, (i == 0) ? 1u : 0u);
  }
  gi->devices[4] = gi_device_create(4u, GameInputKindKeyboard, 1u);
  gi->devices[5] = gi_device_create(5u, GameInputKindMouse, 1u);

  *gameInput = (IGameInput *)gi;
  return S_OK;
}

// Host Event Injection API
HRESULT xnativeGameInputPushGamepad(IGameInput *iface, uint32_t device_slot,
                                    const GameInputGamepadState *state,
                                    uint64_t timestamp_us) {
  if (!iface || !state || device_slot >= 4u) return E_INVALIDARG;
  GiSystem *gi = (GiSystem *)iface;
  if (gi->devices[device_slot]) {
    uint32_t cur = atomic_load_explicit(&gi->devices[device_slot]->status, memory_order_acquire);
    if ((cur & GameInputDeviceConnected) == 0) {
      atomic_store_explicit(&gi->devices[device_slot]->status,
                            GameInputDeviceConnected | GameInputDeviceInputEnabled | GameInputDeviceOutputEnabled,
                            memory_order_release);
    }
  }
  GiSnapshot snap;
  memset(&snap, 0, sizeof(snap));
  snap.timestamp_us = timestamp_us;
  snap.kind = GameInputKindGamepad;
  snap.device_slot = device_slot;
  snap.gamepad = *state;
  return gi_publish_snapshot(gi, &snap);
}

HRESULT xnativeGameInputSetDeviceConnected(IGameInput *iface, uint32_t device_slot,
                                           uint32_t supported_input, uint8_t connected,
                                           IGameInputDevice **out_device) {
  if (out_device) *out_device = NULL;
  if (!iface || device_slot >= XN_GAMEINPUT_MAX_DEVICES) return E_INVALIDARG;

  GiSystem *gi = (GiSystem *)iface;
  if (!gi->devices[device_slot]) {
    gi->devices[device_slot] = gi_device_create(device_slot, supported_input, connected);
    if (!gi->devices[device_slot]) return E_OUTOFMEMORY;
  }

  GiDevice *d = gi->devices[device_slot];
  if (supported_input != 0) {
    d->info.supportedInput = supported_input;
  }
  uint32_t new_st = connected
                        ? (GameInputDeviceConnected | GameInputDeviceInputEnabled | GameInputDeviceOutputEnabled)
                        : GameInputDeviceNoStatus;
  uint32_t old_st = atomic_exchange_explicit(&d->status, new_st, memory_order_acq_rel);

  if (out_device) {
    d->v->AddRef(d);
    *out_device = (IGameInputDevice *)d;
  }

  if (old_st != new_st) {
    GiDeviceCbEntry to_fire[GI_MAX_CBS];
    int fire_count = 0;
    pthread_mutex_lock(&gi->cb_mu);
    for (int i = 0; i < GI_MAX_CBS; i++) {
      GiDeviceCbEntry *e = &gi->device_cbs[i];
      if (!e->in_use || !e->active || !e->fn) continue;
      if (e->device_filter && e->device_filter != (IGameInputDevice *)d) continue;
      if ((e->kind_filter & d->info.supportedInput) == 0) continue;
      if (((new_st ^ old_st) & e->status_filter) == 0) continue;
      to_fire[fire_count++] = *e;
    }
    pthread_mutex_unlock(&gi->cb_mu);

    uint64_t ts = gi_now_us();
    for (int i = 0; i < fire_count; i++) {
      to_fire[i].fn(to_fire[i].token, to_fire[i].context, (IGameInputDevice *)d, ts, new_st, old_st);
    }
  }
  return S_OK;
}
