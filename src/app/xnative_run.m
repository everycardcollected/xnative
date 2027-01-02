// xnative_run.m: Native macOS arm64 / Metal 4 console runtime launcher.
// Boots a real x86-64 console PE32+ executable directly on mem + tex + exec + gpuc + gfx (d3d12_xs + FSSM)
// + os (PE/SEH/FH4/TLS/Win32) + cpu_aot + host_rt + m30_glue + app (DirectStorage/GameInput/PresentX/Audio).
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <CoreGraphics/CoreGraphics.h>
#import <ImageIO/ImageIO.h>
#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <execinfo.h>
#include <fcntl.h>
#include <limits.h>
#include <mach/mach.h>
#include <math.h>
#include <os/lock.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "xn_match.h"
#include "xn_looks.h"
#include "xn_hdr.h"
#include "xn_tm_direct.h"
#include "mem.h"
#include "xn_direct_copy.h"
#include "xn_config.h"
#include "xn_repo_paths.h"
#include "xn_keys_parse.h"
#include "xn_prod_defaults.h"
#include "xn_stream_gov.h"
#include "xn_refill.h"
#include "xn_edit_runs.h"
#include "xn_rawpages.h"
#include "../tex/tex_twins.h"
#include "xn_ledger.h"
#include "xn_copy_tree.h"
#include "xn_tm_again.h"
#include "xn_tm_cost.h"
#include "xn_tm_game.h"
#include "xn_tm_check.h"
#include "tex.h"
#include "../tex/tex_internal.h"
#include "exec.h"
#include "../exec/exec_dev.h"
#include "../exec/exec_rt_prebuild.h"
#include "../exec/exec_exit_drain.h"
#include "../exec/exec_maps_hold.h"
#include "capture.h"
#include "shader.h"
#include "xn_waketrace.h"
#include "xn_prof.h"
#include "../exec/xn_pass_trace.h"
#include "xn_alarm.h"
#include "xn_audit.h"
#include "gfx.h"
#include "gfx_d3d12_xs.h"
#include "gfx_front.h"
#include "gfx_show_even.h"
#include "xn_input_fresh.h"
#include "xn_host_walk.h"
#include "xn_picture.h"
#include "xn_fg_pace.h"
#include "xnative_precompile_ui.h"
#include "gfx_blob.h"
#include "xn_ra.h"
#include "xn_sampler_filter.h"
#include "gfx_fssm_adapter.h"
#include "os_pe.h"
#include "os_mem_xn.h"
#include "os_eh.h"
#include "os_win32_io.h"
#include "../os/os_win32_internal.h"
#include "cpu_aot.h"
#include "host_rt.h"
#include "../host/xg_suggest.h"
#include "m30_glue.h"
#include "xn_hunt.h"
#include "xnative_gameinput.h"
#include "xnative_dstorage.h"
#include "xnative_audio.h"
#include "xnative_codec.h"
#include "xn_apu_blocks.h"
#include "kid_mode.h"
#include "xnative_window.h"
extern void xnWindowDisplayedStats(const XnWindow *win, uint64_t *out_displayed,
                                   uint64_t *out_replaced, uint64_t *out_last_cadence_ns);
typedef struct XnThumbCtx XnThumbCtx;
extern XnThumbCtx *xnThumbCreate(void *mtl_device, const char *thumbs_path, const char *events_dir);
extern void xnThumbSubmitAsync(XnThumbCtx *ctx, void *mtl_tex, const GfxThumbFrameMeta *meta,
                               void (*release_fn)(void *), void *release_ctx);
extern void xnThumbFlush(XnThumbCtx *ctx, int flush_tail);
extern void xnThumbStats(const XnThumbCtx *ctx, uint64_t *out_frames, uint64_t *out_events,
                         uint64_t *out_fullres_pngs, uint64_t *out_dropped_slots,
                         uint64_t *out_write_errors, uint64_t *out_cap_skipped);
extern void xnThumbDestroy(XnThumbCtx *ctx);
extern int xnThumbRunSelfTest(void *mtl_device, const char *out_dir);
#include "xnative_scale.h"
#include "xnative_memguard.h"
#include "xnative_gpustat.h"
#include "xnative_gpustall.h"
#include "../replay/xcap_extract.h"

#define DYN_THUNK_BASE  (HOST_VA_LO + 0x01000000ull)
#define DYN_THUNK_MAX   2048u
#define XGR_THUNK_BASE  (HOST_VA_LO + 0x02000000ull)
#define XGR_MAX_IFACES  32u
#define XGR_MAX_SLOTS   96u
#define COM_THUNK_BASE  (HOST_VA_LO + 0x03000000ull)
#define COM_MAX_KINDS   48u
#define COM_MAX_SLOTS   200u
#define COM_OBJ_SIZE    64u
#define COM_MAX_ENTRIES 262144u

#include "xnative_com_slot.h"

typedef enum {
  COM_KIND_NONE = 0,
  COM_KIND_GAMEINPUT,
  COM_KIND_GI_DEVICE,
  COM_KIND_GI_READING,
  COM_KIND_DS_FACTORY,
  COM_KIND_DS_FILE,
  COM_KIND_DS_QUEUE,
  COM_KIND_DS_STATUS,
  COM_KIND_XAUDIO2,
  COM_KIND_XA_MASTER,
  COM_KIND_XA_SOURCE,
  COM_KIND_D3D_DEV,
  COM_KIND_D3D_QUEUE,
  COM_KIND_D3D_LIST,
  COM_KIND_D3D_ALLOC,
  COM_KIND_D3D_FENCE,
  COM_KIND_D3D_RES,
  COM_KIND_D3D_HEAP,
  COM_KIND_D3D_RS,
  COM_KIND_D3D_PSO,
  COM_KIND_D3D_CMDSIG,
  COM_KIND_D3D_QHEAP,
  COM_KIND_D3D_MEMHEAP,
  COM_KIND_D3D_BLOB,
  COM_KIND_DXGI_DEV,
  COM_KIND_DXGI_ADAPTER,
  COM_KIND_DXGI_OUTPUT,
  COM_KIND_DXGI_FACTORY,
  COM_KIND_ACPHAL,
  COM_KIND_WASAPI_ENUM,
  COM_KIND_WASAPI_COLL,
  COM_KIND_WASAPI_DEV,
  COM_KIND_WASAPI_CLIENT,
  COM_KIND_WASAPI_RENDER,
  COM_KIND_WASAPI_CLOCK,
  COM_KIND_WASAPI_SPATIAL_CLIENT,
  COM_KIND_WASAPI_FMT_ENUM,
  COM_KIND_WASAPI_SPATIAL_STREAM,
  COM_KIND_WASAPI_SPATIAL_OBJ,
} XnComKind;

typedef struct XnRuntime XnRuntime;
typedef void (*XnComDispatchFn)(XnRuntime *rt, cpu_ctx *ctx, uint32_t kind, uint32_t slot, uint64_t obj_va, void *host_ptr);

typedef struct {
  uint32_t kind;
  uint32_t slot;
} XnComSlot;

typedef struct {
  const char *name;
  uint32_t nslots;
  uint64_t vtbl_va;
  XnComDispatchFn fn;
  XnComSlot slots[COM_MAX_SLOTS];
} XnComKindInfo;

typedef struct XnRuntime XnRuntime;
typedef void (*XnDynFn)(XnRuntime *rt, cpu_ctx *ctx, uint64_t caller_rip, const char *dll, const char *name, uint32_t ord);

typedef struct {
  uint32_t iface_idx;
  uint32_t slot;
} XnXgrSlot;

typedef struct {
  uint8_t clsid[16];
  uint8_t iid[16];
  char label[64];
  uint64_t obj_va;
  uint64_t vtbl_va;
  XnXgrSlot slots[XGR_MAX_SLOTS];
} XnXgrIface;

typedef struct {
  char dll[96];
  char name[128];
  uint32_t ordinal;
  uint64_t va;
  XnDynFn fn;
  _Atomic uint64_t calls;
} XnDynThunk;

typedef struct {
  struct XnRuntime *rt;
  ExecFence *fence;
  uint64_t cell;
  _Atomic uint64_t pending_seq;
} XnPaceSlotFence;

// XN_INPUT_TAPE_BEGIN (pure C: tests/unit/test_input_tape.c compiles these lines as they are, up to XN_INPUT_TAPE_END)
// Count from the first 3D frame because the number of presents during startup varies. Tape rows are tab separated.
//   # xn_input_tape v1
//   f3d  buttons_hex  lx  ly  rx  ry  lt  rt
// One row at the first 3D frame and one per change after it; a row holds until the next. %.9g reads back the same float.
#define XN_INPUT_TAPE_MAGIC "# xn_input_tape v1"

typedef struct XnInputTapeEvent {
  uint64_t f3d;
  GameInputGamepadState st;
} XnInputTapeEvent;

typedef struct XnInputTape {  // loaded for replay; read-only afterwards
  XnInputTapeEvent *ev;       // f3d never decreases
  size_t n;
} XnInputTape;

typedef struct XnInputTapeRec {
  int on;              // set by xnInputTapeRecOpen before any other thread can record
  pthread_mutex_t mu;  // everything below: the present thread records, an exit path closes
  FILE *fp;            // NULL once closed
  GameInputGamepadState prev;
  uint64_t events, first_f3d, last_f3d;  // last_f3d: the last frame seen, not the last row
  uint64_t event_f3d;                    // the last row's frame
  uint64_t stalled;    // rows that share a frame with the row before (f3d stands still while loading): replay sees the last
  int io_error;
} XnInputTapeRec;

static int xnInputTapeParseRow(const char *s, XnInputTapeEvent *out) {
  char *end = NULL;
  if (!isdigit((unsigned char)*s)) return 0;
  errno = 0;
  unsigned long long f3d = strtoull(s, &end, 10);
  if (errno || *end != '\t') return 0;
  s = end + 1;
  if (!isxdigit((unsigned char)*s)) return 0;
  unsigned long long buttons = strtoull(s, &end, 16);
  if (errno || buttons > UINT32_MAX) return 0;
  float v[6];
  for (int i = 0; i < 6; i++) {
    if (*end != '\t') return 0;
    s = end + 1;
    if (isspace((unsigned char)*s)) return 0;  // strtof would skip an empty field
    v[i] = strtof(s, &end);
    if (end == s || !isfinite(v[i])) return 0;
  }
  while (isspace((unsigned char)*end)) end++;
  if (*end) return 0;
  *out = (XnInputTapeEvent){.f3d = f3d, .st = {.buttons = (uint32_t)buttons,
                                              .leftThumbstickX = v[0], .leftThumbstickY = v[1],
                                              .rightThumbstickX = v[2], .rightThumbstickY = v[3],
                                              .leftTrigger = v[4], .rightTrigger = v[5]}};
  return 1;
}

static void xnInputTapeFree(XnInputTape *t) {
  free(t->ev);
  *t = (XnInputTape){0};
}

// The number of events loaded, or 0 with the reason in err (a tape without one is an error: nothing would replay).
// Rows at f3d 0 (menus, where --keys runs) are skipped.
static size_t xnInputTapeLoad(XnInputTape *t, const char *path, char *err, size_t err_cap) {
  *t = (XnInputTape){0};
  err[0] = '\0';
  FILE *fp = fopen(path, "r");
  if (!fp) {
    snprintf(err, err_cap, "%s", strerror(errno));
    return 0;
  }
  char *line = NULL;
  size_t line_cap = 0, cap = 0;
  unsigned lineno = 0;
  while (!err[0] && getline(&line, &line_cap, fp) >= 0) {
    line[strcspn(line, "\r\n")] = '\0';
    if (++lineno == 1u) {
      if (strcmp(line, XN_INPUT_TAPE_MAGIC)) snprintf(err, err_cap, "line 1 is not \"%s\"", XN_INPUT_TAPE_MAGIC);
      continue;
    }
    if (!line[0] || line[0] == '#' || !strncmp(line, "f3d\t", 4)) continue;
    XnInputTapeEvent e;
    if (!xnInputTapeParseRow(line, &e)) {
      snprintf(err, err_cap, "line %u is malformed", lineno);
    } else if (e.f3d && t->n && e.f3d < t->ev[t->n - 1].f3d) {
      snprintf(err, err_cap, "line %u goes back from f3d %llu to %llu", lineno,
               (unsigned long long)t->ev[t->n - 1].f3d, (unsigned long long)e.f3d);
    } else if (e.f3d) {
      if (t->n == cap) {
        size_t new_cap = cap ? cap * 2u : 1024u;
        XnInputTapeEvent *ev = realloc(t->ev, new_cap * sizeof *ev);
        if (!ev) {
          snprintf(err, err_cap, "out of memory");
          break;
        }
        t->ev = ev;
        cap = new_cap;
      }
      t->ev[t->n++] = e;
    }
  }
  if (!err[0] && ferror(fp)) snprintf(err, err_cap, "read error");
  else if (!err[0] && !t->n) snprintf(err, err_cap, "no events with f3d >= 1");
  free(line);
  fclose(fp);
  if (err[0]) xnInputTapeFree(t);
  return t->n;
}

// The state at f3d: the last row at or before it (the later row on a tie), held past the end; neutral before the first.
static GameInputGamepadState xnInputTapeAt(const XnInputTape *t, uint64_t f3d) {
  size_t lo = 0, hi = t->n;  // the first row after f3d
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2u;
    if (t->ev[mid].f3d <= f3d) lo = mid + 1u;
    else hi = mid;
  }
  return lo ? t->ev[lo - 1u].st : (GameInputGamepadState){0};
}

// 0, or an errno. Replaces an existing file, as the other output flags do.
static int xnInputTapeRecOpen(XnInputTapeRec *r, const char *path) {
  *r = (XnInputTapeRec){0};
  r->fp = fopen(path, "w");
  if (!r->fp) return errno ? errno : EIO;
  if (fputs(XN_INPUT_TAPE_MAGIC "\nf3d\tbuttons_hex\tlx\tly\trx\try\tlt\trt\n", r->fp) < 0 || fflush(r->fp)) {
    int e = errno ? errno : EIO;
    fclose(r->fp);
    r->fp = NULL;
    return e;
  }
  pthread_mutex_init(&r->mu, NULL);
  r->on = 1;
  return 0;
}

// Each row is flushed as it is written, so even a SIGKILL keeps the tape so far.
static void xnInputTapeRecord(XnInputTapeRec *r, uint64_t f3d, const GameInputGamepadState *st) {
  if (!r->on || !f3d) return;
  pthread_mutex_lock(&r->mu);
  if (r->fp) {
    if (f3d < r->last_f3d) f3d = r->last_f3d;  // two presents racing here must not write a tape that goes back
    r->last_f3d = f3d;
    if (!r->first_f3d) r->first_f3d = f3d;
    if (!r->events || memcmp(&r->prev, st, sizeof *st)) {
      if (r->events && f3d == r->event_f3d) r->stalled++;
      if (fprintf(r->fp, "%llu\t0x%x\t%.9g\t%.9g\t%.9g\t%.9g\t%.9g\t%.9g\n", (unsigned long long)f3d, st->buttons,
                  (double)st->leftThumbstickX, (double)st->leftThumbstickY, (double)st->rightThumbstickX,
                  (double)st->rightThumbstickY, (double)st->leftTrigger, (double)st->rightTrigger) < 0 ||
          fflush(r->fp))
        r->io_error = 1;
      r->prev = *st;
      r->event_f3d = f3d;
      r->events++;
    }
  }
  pthread_mutex_unlock(&r->mu);
}

// 1 for the one call that closed the tape (its counters are final then), 0 for every other.
static int xnInputTapeRecClose(XnInputTapeRec *r) {
  if (!r->on) return 0;
  pthread_mutex_lock(&r->mu);
  int closed = r->fp != NULL;
  if (closed && fclose(r->fp)) r->io_error = 1;
  r->fp = NULL;
  pthread_mutex_unlock(&r->mu);
  return closed;
}
// XN_INPUT_TAPE_END

struct XnRuntime {
  struct XnTmGame *tm;   // the read-only textures; set by rt_texmem_start, NULL before it and after teardown
  id<MTLDevice> mtl_dev;
  Mem *mem;
  Tex *tex;
  Exec *exec;
  _Atomic(ID3D12Device2 *) inner_gfx_dev;
  GfxXsDevice *xs_dev;
  GfxFssmAdapterCtx fssm_ctx;
  uint64_t guest_d3d_dev_va;
  _Atomic uint64_t present_count;
  _Atomic uint64_t last_ended_ticket;
  OsSpace space;
  M30Glue *glue;
  cpu_aot *aot;

  // Dynamic console/extra thunk table (d3d12_xs, xapu, chad, xgameruntime, GameInput#1, catch-all traps)
  pthread_mutex_t dyn_mu;
  XnDynThunk dyn[DYN_THUNK_MAX];
  uint32_t ndyn;

  // Virtual host DLL handles for LoadLibrary*/GetProcAddress (e.g. xgameruntime.dll)
  char vmod_name[64][96];
  uint32_t nvmod;

  // xgameruntime.dll QueryApiImpl COM objects
  XnXgrIface xgr[XGR_MAX_IFACES];
  uint32_t nxgr;
  uint64_t xgr_mem_va;
  uint64_t xgr_mem_off;
  _Atomic uint64_t next_tq_handle;

  // Reusable Guest COM Proxy Slab (shared vtables + validated/recycled 64B guest COM objects)
  // Every dispatch pins and unpins its receiver. Avoid handing off this
  // process-wide lock to a sleeping waiter on each short critical section.
  os_unfair_lock com_mu;
  XnComKindInfo com_kinds[COM_MAX_KINDS];
  uint64_t com_slab_va;
  uint64_t com_slab_size;
  uint64_t com_vtbl_off;
  _Atomic uint64_t com_objs_base;
  XnComEntry *com_entries;
  uint32_t com_nentries;
  uint32_t com_free_head;
  uint32_t com_free_tail;
  uint32_t com_free_count;
  XnComLists com_lists;
  IGameInput *host_gameinput;
  uint64_t guest_gameinput_va;
  uint64_t guest_gi_devinfo_va;
  IGameInputDevice *host_gi_gamepad;
  uint64_t guest_gi_gamepad_va;
  // Scripted --keys "frame:TOKEN:dur,..." gamepad schedule + live window input state
  XnKeyEvent key_events[128];
  uint32_t nkey_events;
  _Atomic uint32_t last_pushed_buttons;
  _Atomic int last_pushed_analog;
  XnLiveInput live_input;
  XnMacGameControllerBridge *pads; // win_mu, interactive window only
  XnInputTape input_tape;          // --replay-input (n == 0: off)
  XnInputTapeRec input_rec;        // --record-input (on == 0: off)
  XnWindow *win;
  int enable_window;
  float hdr_nits;                // XNATIVE_HDR: the brightest value the game is told; 0: SDR. Set before the game starts
  int enable_audio;
  pthread_mutex_t cpm_mu;
  pthread_cond_t cpm_cv;
  XnWtWaker cpm_wk; uint32_t cpm_waiters;   // wake trace, under cpm_mu
  struct XnPendingCpm *cpm_pending;
  XnEditWaits cpm_waited[2];   // under cpm_mu: rt_cpm_wait_va, rt_cpm_wait_runs
  uint32_t cpm_async_pending; // MAPS-queue execMapAsync in-flight count only (excludes title-queue CopyPageMappingsBatchX)
  // guest pure unmaps held until their causal epoch is met
  // (src/exec/exec_maps_hold.h). Lock order: maps_hold.mu -> cpm_mu -> exec's lock.
  XnMapsHold maps_hold;
  IDStorageFactory *host_ds_factory;
  uint64_t guest_ds_factory_va;
  IXAudio2 *host_xaudio2;
  uint64_t guest_xaudio2_va;
  const char *root_dir;
  const char *temp_dir;
  const char *dump_frames_dir;
  uint64_t xmem_hooks_va;
  uint64_t title_base;
  uint64_t bink_base;   // Bink2Scarlett.dll base once its NULL-framebuffer guard is armed (0 = not armed)
  uint64_t upload_ring_va;
  uint64_t upload_ring_size;
  uint64_t upload_ring_off;
  pthread_mutex_t upload_ring_mu;
  uint64_t ffx_ver_str_va;
  XnScaleConfig scale;
  uint32_t sx_slab_mib;
  XcapExtractor *xcap;
  // Versioned v2 frame capture (--capture-frame <N> --capture-dir <dir>)
  uint64_t capture_v2_frame;
  char capture_v2_dir_buf[PATH_MAX];
  const char *capture_v2_dir;
  pthread_rwlock_t cap_v2_rwlock;
  pthread_mutex_t cap_v2_pub_mu;
  pthread_mutex_t cap_v2_gate_mu;
  pthread_cond_t cap_v2_gate_cv;
  int cap_v2_gate_busy;
  // Pure leaf lock/cv gating ExecuteCommandLists & post-order_turn PSO refusal log/callback
  // flushes so teardown _exit paths never discard [PSO_WAIT_TIMEOUT]/[PSO_SUBMIT_FAIL] or fault callbacks,
  // and normal headless cleanup drains/quiesces submitters before destroying mutexes or freeing rt.
  pthread_mutex_t pso_refusal_flush_mu;
  pthread_cond_t pso_refusal_flush_cv;
  int pso_refusal_flushes_closed;
  int teardown_closed;
  uint32_t pso_refusal_flushes_pending;
  XnComLane com_lanes[XN_COM_THREADS + 1];
  uint32_t guest_cpu_in_flight;
  uint32_t bg_workers_live;
  _Atomic int capture_v2_phase;
  _Atomic uint64_t capture_v2_gated_since_ns;
  _Atomic int capture_v2_done;
  _Atomic int capture_v2_failed;
  _Atomic int capture_v2_tsv_flushed;

  // Trace & stop controls
  int trace;
  int trace_all_calls;
  int no_pace, async_pso;
  uint64_t stop_frame;
  uint64_t dump_frames_at[32], dump_frames_to[32]; // frames [at, to] (to == at: one frame)
  uint32_t ndump_frames_at;
  int dump_frames_3d;   // the numbers count 3D frames (xnProf3dFrame), as the input tape does
  _Atomic int stopping;
  _Atomic int stop_file_pending;  // heartbeat offers the next PresentX ownership of the stop-file drain
  _Atomic int exit_code;
  _Atomic uint64_t total_traps;
  _Atomic uint64_t total_faults;
  _Atomic uint64_t stat_ds_reqs;
  _Atomic uint64_t stat_ds_subs;
  _Atomic uint64_t stat_pso_ok;
  _Atomic uint64_t stat_pso_fail;
  _Atomic uint64_t stat_exec_lists;
  _Atomic uint64_t stat_draws;
  _Atomic uint64_t stat_dispatches;
  _Atomic uint64_t stat_presents;
  _Atomic uint64_t stat_host_only_commits;
  _Atomic uint64_t stat_copy_desc_oversize;
  _Atomic uint64_t stat_exec_faults;
  _Atomic uint64_t stat_exec_failed_tickets;
  _Atomic uint64_t stat_exec_exit_skipped;   // tickets the exit gate refused (EXEC_ENDED_EXIT_SKIPPED)
  _Atomic uint64_t peak_metal_bytes;
  _Atomic uint64_t peak_rss_bytes;
  _Atomic uint64_t max_exec_lag;
  _Atomic uint64_t longest_commit_gap_ms;
  _Atomic uint64_t retired_guest_cpu_ns;
  GfxPageMapCounters page_map_counters;
  GfxPacingTable pacing_table;
  GfxFramePacer pacer;
  XnPaceSlotFence pace_fences[GFX_PACER_RING_CAP];
  pthread_mutex_t present_submit_mu;
  pthread_mutex_t win_mu;
  pthread_mutex_t mem_guard_mu;
  _Atomic int has_window_flag;
  void *mem_guard_q;
  void *mem_guard_timer;
  void *stall_watch_q, *stall_watch_timer;   // with mem_guard_mu
  _Atomic int mem_guard_stopped;
  GfxConsoleStateCounters console_state;
  GfxSplitBarrierTracker split_tracker;
  GfxPixCounters pix_counters;
  const char *counters_file_path;
  const char *frames_tsv_path;
  const char *thumbs_path;
  const char *events_dir;
  _Atomic(XnThumbCtx *) thumb;
  FILE *frames_tsv_fp;
  pthread_mutex_t frames_tsv_mu;
  pthread_mutex_t counters_io_mu;
  pthread_mutex_t thumb_life_mu;
  pthread_mutex_t tw_snap_mu;
  GfxFlashTripwireInfo tw_snap;
  struct {
    uint64_t frame_id;
    uint64_t ticket;
    uint64_t draws;
    uint32_t flags;
    GfxFlashTripwireInfo tw;
  } present_meta[64];
  _Atomic uint32_t probe_1draw_video_n;
  _Atomic uint32_t probe_1draw_load_n;
  _Atomic uint32_t probe_video_armed;
  _Atomic uint32_t probe_load_armed;
  int stop_after_load;

  // Loaded file buffers (must outlive OsSpace)
  NSData *loaded_files[OS_MAX_MODULES];
  uint32_t nloaded_files;

  // Live guest threads for stall diagnostics
  pthread_mutex_t thr_mu;
  struct {
    int active;
    mach_port_t mach_thr;
    uint64_t cpu0;   // its processor time before this call: a pool worker comes back many times
    uint64_t entry_va, start_arg;
    cpu_ctx *ctx;
    const char *last_fn;
    uint64_t last_caller;
    uint64_t last_rcx;
    uint64_t last_rdx;
    uint64_t wait_ns;   // when the thread entered its last wait thunk (CLOCK_UPTIME_RAW)
    uint8_t in_wait;    // 1 while inside that wait thunk (last_* then names what it is blocked on)
    // a guest thread retired by a CPU fault keeps its slot (never reused) so hang dumps list it: whatever
    // lock it held is still held.
    int dead;
    uint64_t dead_entry_rip, dead_fault_rip;
    char dead_mod[40];
    uint64_t dead_mod_off;
  } live_thrs[XN_COM_THREADS];
  _Atomic uint32_t dead_guest_threads;   // guest threads retired by a CPU fault (shown as [hb] dead_thr=)

  // Kid Mode (include/kid_mode.h): NULL unless --kid-mode / XNATIVE_KID_MODE=1. kid_users counts the text thunks
  // using it, so rt_kid_stop frees it only once none is inside.
  _Atomic(KidMode *) kid;
  _Atomic uint32_t kid_users;
};

static XnRuntime *g_rt = NULL;
static _Thread_local cpu_ctx *tls_cpu_ctx = NULL;
static _Thread_local int tls_thr_slot = -1;

static void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void mkdir_p(const char *path);
static _Noreturn void rt_stop_file_exit(XnRuntime *rt);
static void rt_log_mem_breakdown(XnRuntime *rt, const char *reason);   // the exit X-rays (bridge stop-frame)
static void rt_guard_report(XnRuntime *rt);

static void rt_atomic_max_u64(_Atomic uint64_t *dst, uint64_t val) {
  uint64_t cur = atomic_load_explicit(dst, memory_order_relaxed);
  while (val > cur &&
         !atomic_compare_exchange_weak_explicit(dst, &cur, val,
                                                memory_order_relaxed, memory_order_relaxed)) {}
}

static uint64_t rt_snapshot_guest_cpu_ns(XnRuntime *rt) {
  if (!rt) return 0ull;
  uint64_t sum = atomic_load_explicit(&rt->retired_guest_cpu_ns, memory_order_relaxed);
  pthread_mutex_lock(&rt->thr_mu);
  for (int i = 0; i < 128; i++) {
    if (rt->live_thrs[i].active && rt->live_thrs[i].mach_thr != MACH_PORT_NULL) {
      const uint64_t now = gfxFrontMachThreadCpuNs((uint32_t)rt->live_thrs[i].mach_thr);
      if (now > rt->live_thrs[i].cpu0) sum += now - rt->live_thrs[i].cpu0;
    }
  }
  pthread_mutex_unlock(&rt->thr_mu);
  return sum;
}

static void rt_record_tripwire_and_present_meta(XnRuntime *rt, const ExecTripwires *tw,
                                                const char *row_hist, int store_present,
                                                uint64_t fno, uint64_t ticket,
                                                uint64_t draws, uint32_t flags) {
  if (!rt || !tw) return;
  const uint32_t cur[4] = {
    tw->view_gen_mismatch, tw->dummy_tex_sampled,
    tw->view_foreign_desc, tw->uav_write_dropped,
  };
  pthread_mutex_lock(&rt->tw_snap_mu);
  for (int k = 0; k < 4; k++) {
    if (cur[k] > rt->tw_snap.counts[k]) {
      rt->tw_snap.first_op[k] = tw->first[k].tag;
      rt->tw_snap.first_row[k] = tw->first[k].row;
      rt->tw_snap.first_aux0[k] = tw->first[k].aux0;
      rt->tw_snap.first_aux1[k] = tw->first[k].aux1;
    }
    rt->tw_snap.counts[k] = cur[k];
  }
  if (row_hist && row_hist[0]) {
    snprintf(rt->tw_snap.row_history, sizeof rt->tw_snap.row_history, "%s", row_hist);
  }
  if (store_present) {
    uint32_t slot = (uint32_t)(fno & 63u);
    rt->present_meta[slot].frame_id = fno;
    rt->present_meta[slot].ticket = ticket;
    rt->present_meta[slot].draws = draws;
    rt->present_meta[slot].flags = flags;
    rt->present_meta[slot].tw = rt->tw_snap;
  }
  pthread_mutex_unlock(&rt->tw_snap_mu);
}

static int rt_read_present_meta(XnRuntime *rt, uint64_t fno, uint64_t *out_ticket,
                                uint64_t *out_draws, uint32_t *out_flags,
                                GfxFlashTripwireInfo *out_tw) {
  if (out_ticket) *out_ticket = 0ull;
  if (out_draws) *out_draws = 0ull;
  if (out_flags) *out_flags = 0u;
  if (out_tw) memset(out_tw, 0, sizeof *out_tw);
  if (!rt) return 0;
  uint32_t slot = (uint32_t)(fno & 63u);
  int hit = 0;
  pthread_mutex_lock(&rt->tw_snap_mu);
  if (rt->present_meta[slot].frame_id == fno) {
    hit = 1;
    if (out_ticket) *out_ticket = rt->present_meta[slot].ticket;
    if (out_draws) *out_draws = rt->present_meta[slot].draws;
    if (out_flags) *out_flags = rt->present_meta[slot].flags;
    if (out_tw) *out_tw = rt->present_meta[slot].tw;
  }
  pthread_mutex_unlock(&rt->tw_snap_mu);
  return hit;
}

static void rt_read_tripwire_snapshot(XnRuntime *rt, GfxFlashTripwireInfo *out) {
  if (!out) return;
  memset(out, 0, sizeof *out);
  if (!rt) return;
  pthread_mutex_lock(&rt->tw_snap_mu);
  *out = rt->tw_snap;
  pthread_mutex_unlock(&rt->tw_snap_mu);
}

static void rt_snapshot_window_stats(XnRuntime *rt, int *out_has_win,
                                     uint64_t *out_displayed, uint64_t *out_replaced,
                                     uint64_t *out_cadence_ns) {
  if (out_has_win) *out_has_win = 0;
  if (out_displayed) *out_displayed = 0ull;
  if (out_replaced) *out_replaced = 0ull;
  if (out_cadence_ns) *out_cadence_ns = 0ull;
  if (!rt) return;
  pthread_mutex_lock(&rt->win_mu);
  if (rt->win) {
    if (out_has_win) *out_has_win = 1;
    xnWindowDisplayedStats(rt->win, out_displayed, out_replaced, out_cadence_ns);
  }
  pthread_mutex_unlock(&rt->win_mu);
}

static void rt_collect_always_on_summary(XnRuntime *rt, GfxAlwaysOnSummary *out) {
  memset(out, 0, sizeof *out);
  if (!rt) return;
  out->frames_submitted = atomic_load_explicit(&rt->present_count, memory_order_relaxed);
  uint64_t cad_ns = 0;
  rt_snapshot_window_stats(rt, NULL, &out->frames_displayed, &out->frames_replaced, &cad_ns);
  out->exec_faults = atomic_load_explicit(&rt->stat_exec_faults, memory_order_relaxed);
  out->exec_failed_tickets = atomic_load_explicit(&rt->stat_exec_failed_tickets, memory_order_relaxed);
  if (rt->exec) {
    ExecCounts ec = execCount(rt->exec);
    out->exec_descriptor_faults = ec.descriptor_faults;
    ExecFaultCounts efc = execFaultCounts(rt->exec);
    if (efc.total > out->exec_faults) out->exec_faults = efc.total;
    ExecBreakdown eb = {0};
    execMemStats(rt->exec, &eb);
    rt_atomic_max_u64(&rt->peak_metal_bytes, eb.mtl_allocated_bytes);
    uint64_t cc[7] = {0};
    // cold compiles on demand paths only. The idle boot-CS prewarm's (speculative: no frame waits for them)
    // are reported apart as idle_prewarm_compiles / idle_prewarm_stage_misses.
    if (execCacheCounters(rt->exec, cc)) {
      const uint64_t spec = execCacheSpecCompiled(rt->exec);
      out->idle_prewarm_compiles = spec;
      out->cold_pso_compiles = cc[3] > spec ? cc[3] - spec : 0;
    }
  }
  out->exec_exit_skipped_tickets = atomic_load_explicit(&rt->stat_exec_exit_skipped, memory_order_relaxed);
  uint64_t sc_cnt[2] = {0};
  gfxStageCacheCounters(sc_cnt);
  const uint64_t sc_spec = gfxStageCacheSpecMisses();
  out->idle_prewarm_stage_misses = sc_spec;
  out->stage_cache_misses = sc_cnt[1] > sc_spec ? sc_cnt[1] - sc_spec : 0;
  uint64_t ml_cnt[4] = {0};
  shaderMetallibCounters(ml_cnt);
  out->metallib_compiles = ml_cnt[2];
  // Non-destructive read from the shared per-frame snapshot (never steals execTripwires details from FRAME_PROF).
  GfxFlashTripwireInfo tws;
  uint64_t checked[2];
  gfxCheckedStages(checked);
  out->tripwire_stages = checked[0];
  out->fault_trap_stages = checked[1];
  rt_read_tripwire_snapshot(rt, &tws);
  out->tripwire_gen_mis = tws.counts[0];
  out->tripwire_dummy = tws.counts[1];
  out->tripwire_foreign = tws.counts[2];
  out->tripwire_uav_drop = tws.counts[3];
  ID3D12Device2 *idev = atomic_load_explicit(&rt->inner_gfx_dev, memory_order_acquire);
  if (idev) {
    GfxDropCounts dc = gfxDropCounts(idev);
    out->draws_dropped = dc.late_draw + dc.failed_draw + dc.fmt_draw + dc.as_draw + dc.rect_indexed_draw;
    out->live_budget_skipped = dc.live_budget_skipped;
    out->live_budget_stipple_skipped = dc.live_budget_stipple_skipped;
    out->live_budget_fallback_skipped = dc.live_budget_fallback_skipped;
    out->live_budget_wait_ns = dc.live_budget_wait_ns;
    out->async_pso_skipped = dc.async_pso_skipped;
    out->draws_not_drawn = out->draws_dropped + dc.live_budget_skipped + dc.live_budget_fallback_skipped + dc.async_pso_skipped;
    out->drops_measured = 1;
    out->dispatches_dropped = dc.late_disp + dc.failed_disp;
  }
  out->host_only_commits = atomic_load_explicit(&rt->stat_host_only_commits, memory_order_relaxed);
  out->copy_desc_oversize = atomic_load_explicit(&rt->stat_copy_desc_oversize, memory_order_relaxed);
  rt_atomic_max_u64(&rt->peak_rss_bytes, xnProfProcessFootprintBytes());
  out->metal_peak_bytes = atomic_load_explicit(&rt->peak_metal_bytes, memory_order_relaxed);
  out->host_rss_peak_bytes = atomic_load_explicit(&rt->peak_rss_bytes, memory_order_relaxed);
  if (rt->mem) out->guest_page_faults = memCount(rt->mem).faults;
  out->max_exec_lag = atomic_load_explicit(&rt->max_exec_lag, memory_order_relaxed);
  out->longest_commit_gap_ms = atomic_load_explicit(&rt->longest_commit_gap_ms, memory_order_relaxed);
  GfxFramePacerStats pst;
  gfxFramePacerGetStats(&rt->pacer, &pst);
  out->present_dropped = (rt->exec ? execPresent2Dropped(rt->exec) : 0ull) + pst.do_not_wait_drops;
  out->pacer_tokens_minted = pst.tokens_minted;
  out->pacer_unimpl_total = pst.unimpl_total;
  out->pacer_do_not_wait_drops = pst.do_not_wait_drops;
  out->pacer_handoff_wedge_recoveries = pst.handoff_wedge_recoveries;
  out->pacer_present_wedge_recoveries = pst.present_wedge_recoveries;
  out->pacer_ring_evictions = pst.ring_evictions;
  out->pacer_flip_null_token_calls = pst.flip_null_token_calls;
  out->pacer_max_in_flight = pst.max_in_flight_observed;
  out->pacer_unimpl_mask = pst.unimpl_mask;
}

static void rt_log_page_map_counters(const XnRuntime *rt, const char *tag) {
  if (!rt) return;
  rt_log("[PAGE_MAP_COUNTERS %s] calls=%llu none=%llu no_hazard=%llu refused_2mb=%llu unknown_flags=%llu skip=%llu",
         tag ? tag : "exit",
         (unsigned long long)atomic_load_explicit(&rt->page_map_counters.calls, memory_order_relaxed),
         (unsigned long long)atomic_load_explicit(&rt->page_map_counters.flag_none, memory_order_relaxed),
         (unsigned long long)atomic_load_explicit(&rt->page_map_counters.no_hazard, memory_order_relaxed),
         (unsigned long long)atomic_load_explicit(&rt->page_map_counters.refused_2mb, memory_order_relaxed),
         (unsigned long long)atomic_load_explicit(&rt->page_map_counters.unknown_flags, memory_order_relaxed),
         (unsigned long long)atomic_load_explicit(&rt->page_map_counters.skip_ranges, memory_order_relaxed));
}

static XnOverlayStats rt_overlay_stats(void *ctx) {
  XnRuntime *rt = ctx;
  GfxPsoStats pso = gfxPsoStats(atomic_load_explicit(&rt->inner_gfx_dev, memory_order_acquire));
  uint32_t now = 0; uint64_t begun = 0, stage[2] = {0}, lib[4] = {0};
  execCompiling(&now, &begun);
  gfxStageCacheCounters(stage);   // [1]: shaders that had to be translated
  shaderMetallibCounters(lib);    // [2]: shader libraries compiled from text
  return (XnOverlayStats){atomic_load_explicit(&rt->present_count, memory_order_relaxed),
                          pso.async_pso_inflight, pso.async_pso_completed, now, begun + stage[1] + lib[2]};
}

static void d3d_ebar_g1_log(const char *tag);

// Every exit path comes here (most through rt_flush_front_counters); only the first call finds the tape open.
static void rt_input_tape_close(XnRuntime *rt) {
  XnInputTapeRec *r = &rt->input_rec;
  if (!xnInputTapeRecClose(r)) return;
  if (r->events)
    rt_log("[INPUT_TAPE] saved %llu events (f3d %llu..%llu)", (unsigned long long)r->events,
           (unsigned long long)r->first_f3d, (unsigned long long)r->last_f3d);
  else rt_log("[INPUT_TAPE] saved 0 events (no 3D frame was presented)");
  if (r->stalled)
    rt_log("[INPUT_TAPE] %llu input changes came while f3d stood still (loading); replay applies the last of each run",
           (unsigned long long)r->stalled);
  if (r->io_error) rt_log("[INPUT_TAPE] WARN: a write failed; the tape is incomplete");
}

// The [HUNT] line (xn_hunt.h): every 10 seconds from the heartbeat, and at every exit.
static void rt_hunt(int now) {
  static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
  static uint64_t told_ns;
  static const XnHuntId core[2] = {XN_HUNT_A33, XN_HUNT_A34E};
  pthread_mutex_lock(&mu);
  for (uint32_t k = 0; k < 2u; k++) {   // counted in Rust: only the last address is known here
    uint64_t at = 0;
    const uint64_t n = xn_coh_hunt(k, &at), was = xnHuntGet(core[k]);
    if (n == was) continue;
    if (was < XN_HUNT_TOLD) xnHuntSay(core[k], at, n);
    atomic_store_explicit(&g_xn_hunt[core[k]], n, memory_order_relaxed);
  }
  const uint64_t ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  if (now || ns - told_ns >= 10000000000ull) {
    told_ns = ns;
    uint64_t n[XN_HUNT_N];
    for (int i = 0; i < XN_HUNT_N; i++) n[i] = xnHuntGet((XnHuntId)i);
    char line[1024];
    if (xnHuntLine(line, sizeof line, xnProf3dFrame(), n)) rt_log("%s", line);
  }
  pthread_mutex_unlock(&mu);
}
static void rt_flush_front_counters(XnRuntime *rt, const char *tag, int log_summary) {
  if (!rt) return;
  if (log_summary) rt_hunt(1);
  if (log_summary) rt_input_tape_close(rt);
  pthread_mutex_lock(&rt->counters_io_mu);
  GfxAlwaysOnSummary sum;
  rt_collect_always_on_summary(rt, &sum);
  if (log_summary && rt->async_pso) {
    GfxDropCounts counts = gfxDropCounts(rt->inner_gfx_dev);
    rt_log("[LIVE_BUDGET] live_budget_skipped=%llu live_budget_stipple_skipped=%llu live_budget_fallback_skipped=%llu wait_ns=%llu",
           (unsigned long long)counts.live_budget_skipped, (unsigned long long)counts.live_budget_stipple_skipped,
           (unsigned long long)counts.live_budget_fallback_skipped, (unsigned long long)counts.live_budget_wait_ns);
    rt_log("[ASYNC_PSO] async_pso_skipped=%llu stipple_skipped=%llu depth_write_skipped=%llu",
           (unsigned long long)counts.async_pso_skipped, (unsigned long long)counts.async_stipple_skipped,
           (unsigned long long)counts.async_depth_write_skipped);
  }
  if (log_summary && rt->inner_gfx_dev) {
    // Save this session's cold compiles before reporting prewarm totals.
    (void)gfxPsoAutoHintFlush();
    gfxQueryReport(rt->inner_gfx_dev, tag ? tag : "exit");
    GfxDropCounts c = gfxDropCounts(rt->inner_gfx_dev);
    rt_log("[LIVE_BUDGET] %s: budget_ms=%d class=%s live_wait_cnt=%llu live_wait_ready=%llu live_wait_max_ms=%.1f "
           "live_wait_skipped=%llu live_depthonly_skipped=%llu live_nodepth_skipped=%llu sib_queued=%llu sib_warmed=%llu "
           "sib_hit=%llu auto_hints_added=%llu",
           tag ? tag : "exit", c.live_budget_ms, c.live_class_vodka ? "vodka" : "default",
           (unsigned long long)c.live_wait_cnt, (unsigned long long)c.live_wait_ready, (double)c.live_wait_max_ns / 1e6,
           (unsigned long long)c.live_wait_skipped, (unsigned long long)c.live_depthonly_skipped,
           (unsigned long long)c.live_nodepth_skipped, (unsigned long long)c.sib_queued,
           (unsigned long long)c.sib_warmed, (unsigned long long)c.sib_hit, (unsigned long long)c.auto_hints_added);
    // strict-first prewarm switch / handed / warmed, cold strict first uses (of them still on the
    // idle queue), waits that joined a low-QoS compile, synchronous native-bind fallbacks (count, longest).
    rt_log("[PSO_STRICT_WAIT] %s: waits=%llu ge16=%llu ge100=%llu ge1000=%llu max_ms=%.1f dispatch=%llu display_rt=%llu "
           "stores_image=%llu query=%llu not_live=%llu strict_pw=%d strict_queued=%llu strict_warmed=%llu "
           "strict_cold_first_use=%llu cold_in_idle_q=%llu joined_lowqos=%llu nb_sync_fb_n=%llu nb_sync_fb_max_ms=%.1f",
           tag ? tag : "exit", (unsigned long long)c.strict_wait_n, (unsigned long long)c.strict_wait_ge16,
           (unsigned long long)c.strict_wait_ge100, (unsigned long long)c.strict_wait_ge1000,
           (double)c.strict_wait_max_ns / 1e6, (unsigned long long)c.strict_why[0], (unsigned long long)c.strict_why[1],
           (unsigned long long)c.strict_why[2], (unsigned long long)c.strict_why[3], (unsigned long long)c.strict_why[4],
           c.strict_pw_on, (unsigned long long)c.strict_pw_queued, (unsigned long long)c.strict_pw_warmed,
           (unsigned long long)c.strict_cold_first_use, (unsigned long long)c.strict_cold_idle_q,
           (unsigned long long)c.strict_joined_lowqos, (unsigned long long)c.nb_sync_fb_n,
           (double)c.nb_sync_fb_max_ns / 1e6);
    rt_log("[KEPT_WAIT] %s: waits=%llu sum_ms=%.1f max_ms=%.1f", tag ? tag : "exit", (unsigned long long)c.kept_wait_n, (double)c.kept_wait_ns / 1e6, (double)c.kept_wait_max_ns / 1e6);
    { extern size_t execBoomLine(char *, size_t); char boom[640]; if (execBoomLine(boom, sizeof boom)) rt_log("%s", boom); }   // exec_boom_list.inc: the faults have to be 0
  }
  if (log_summary) d3d_ebar_g1_log(tag);
  if (log_summary) gfxPsoIdleCsLog(tag);
  if (log_summary) gfxPsoConvLog(tag);     // shader-converter lock waits per class
  if (log_summary && rt->aot) {
    cpu_stats cs = {0};
    cpu_aot_stats(rt->aot, &cs);
    rt_log("[PIECES] %llu exits into another piece of the same function, %s", (unsigned long long)cs.piece_exits,
           cs.piece_tail ? "taken for tail calls (XNATIVE_PIECE_TAIL=1)" : "flags kept");
  }
  if (rt->counters_file_path && *rt->counters_file_path) {
    int wrc = gfxFrontWriteCountersFile(rt->counters_file_path, &rt->pacing_table,
                                        &rt->console_state, &rt->page_map_counters,
                                        &rt->pix_counters, &sum);
    if (wrc != 0 && log_summary) {
      rt_log("[T2_COUNTERS %s] WARN: failed to write %s", tag ? tag : "exit", rt->counters_file_path);
    }
  }
  pthread_mutex_unlock(&rt->counters_io_mu);
  // Flush thumbs under its dedicated lifecycle mutex (never holding counters_io_mu across flush/fsync).
  uint64_t tf = 0, te = 0, tp = 0, td = 0, twerr = 0, tcskip = 0;
  int have_thumb = 0;
  if (log_summary) {
    pthread_mutex_lock(&rt->thumb_life_mu);
    XnThumbCtx *th = atomic_load_explicit(&rt->thumb, memory_order_acquire);
    if (th) {
      xnThumbFlush(th, 1);
      xnThumbStats(th, &tf, &te, &tp, &td, &twerr, &tcskip);
      have_thumb = 1;
    }
    pthread_mutex_unlock(&rt->thumb_life_mu);
  }
  // Flush frames.tsv under its own dedicated mutex (never serialized behind JSON fsync).
  if (log_summary && rt->frames_tsv_fp) {
    pthread_mutex_lock(&rt->frames_tsv_mu);
    if (rt->frames_tsv_fp) fflush(rt->frames_tsv_fp);
    pthread_mutex_unlock(&rt->frames_tsv_mu);
  }
  if (have_thumb) {
    rt_log("[THUMBS %s] frames=%llu events=%llu fullres_pngs=%llu drops=%llu werr=%llu cap_skip=%llu",
           tag ? tag : "exit", (unsigned long long)tf, (unsigned long long)te,
           (unsigned long long)tp, (unsigned long long)td,
           (unsigned long long)twerr, (unsigned long long)tcskip);
  }
  if (log_summary) {
    rt_log_page_map_counters(rt, tag);
    const GfxPacingTable *pt = &rt->pacing_table;
    const GfxConsoleStateCounters *cs = &rt->console_state;
    const GfxPixCounters *px = &rt->pix_counters;
    rt_log("[T2_COUNTERS %s] pacing(n=%llu,unk=%llu,unk_ev=%llu,imm=%llu,dnw=%llu,srect=%llu) "
           "state(resetx_nz=%llu/0x%x,dh=%llu/%llu,sm_na=%llu,vrs_n1=%llu,vrs_img=%llu,crtv_ff=%llu,cq_nz=%llu,cc_nz=%llu,"
           "sb_leg=%llu/%llu/%llu/%llu,sb_enh=%llu/%llu/%llu/%llu) "
           "pix(q=%llu/%llu/%llu/%llu/%llu,l=%llu/%llu/%llu/%llu/%llu,dec=%llu) "
           "disp=%llu/%llu lag=%llu gap=%llums efault=%llu "
           "f12b(pdrop=%llu dnwd=%llu hwedge=%llu pwedge=%llu evict=%llu max_infl=%u tok=%llu unimpl=%llu/0x%x)",
           tag ? tag : "exit",
           (unsigned long long)atomic_load_explicit(&pt->total_calls, memory_order_relaxed),
           (unsigned long long)atomic_load_explicit(&pt->unknown_flags, memory_order_relaxed),
           (unsigned long long)atomic_load_explicit(&pt->unknown_event_types, memory_order_relaxed),
           (unsigned long long)atomic_load_explicit(&pt->present_immediate, memory_order_relaxed),
           (unsigned long long)atomic_load_explicit(&pt->present_do_not_wait, memory_order_relaxed),
           (unsigned long long)atomic_load_explicit(&pt->present_src_rect_calls, memory_order_relaxed),
           (unsigned long long)atomic_load_explicit(&cs->resetx_nonzero_flags, memory_order_relaxed),
           atomic_load_explicit(&cs->resetx_flags_or, memory_order_relaxed),
           (unsigned long long)atomic_load_explicit(&cs->driver_hint_list_calls, memory_order_relaxed),
           (unsigned long long)atomic_load_explicit(&cs->driver_hint_dev_calls, memory_order_relaxed),
           (unsigned long long)atomic_load_explicit(&cs->om_sample_mask_non_all_ones, memory_order_relaxed),
           (unsigned long long)atomic_load_explicit(&cs->rs_shading_rate_non_1x1, memory_order_relaxed),
           (unsigned long long)atomic_load_explicit(&cs->rs_shading_rate_image_non_null, memory_order_relaxed),
           (unsigned long long)atomic_load_explicit(&cs->clear_rtv_numrects_all_ones, memory_order_relaxed),
           (unsigned long long)atomic_load_explicit(&cs->copy_queue_nonzero_flags, memory_order_relaxed),
           (unsigned long long)atomic_load_explicit(&cs->copy_cmd_nonzero_flags, memory_order_relaxed),
           (unsigned long long)atomic_load_explicit(&cs->split_legacy_begin, memory_order_relaxed),
           (unsigned long long)atomic_load_explicit(&cs->split_legacy_end, memory_order_relaxed),
           (unsigned long long)atomic_load_explicit(&cs->split_legacy_same_list_pairs, memory_order_relaxed),
           (unsigned long long)atomic_load_explicit(&cs->split_legacy_cross_list_begins, memory_order_relaxed),
           (unsigned long long)atomic_load_explicit(&cs->split_enhanced_begin, memory_order_relaxed),
           (unsigned long long)atomic_load_explicit(&cs->split_enhanced_end, memory_order_relaxed),
           (unsigned long long)atomic_load_explicit(&cs->split_enhanced_same_list_pairs, memory_order_relaxed),
           (unsigned long long)atomic_load_explicit(&cs->split_enhanced_cross_list_begins, memory_order_relaxed),
           (unsigned long long)atomic_load_explicit(&px->queue_slots[0], memory_order_relaxed),
           (unsigned long long)atomic_load_explicit(&px->queue_slots[1], memory_order_relaxed),
           (unsigned long long)atomic_load_explicit(&px->queue_slots[2], memory_order_relaxed),
           (unsigned long long)atomic_load_explicit(&px->queue_slots[3], memory_order_relaxed),
           (unsigned long long)atomic_load_explicit(&px->queue_slots[4], memory_order_relaxed),
           (unsigned long long)atomic_load_explicit(&px->list_slots[0], memory_order_relaxed),
           (unsigned long long)atomic_load_explicit(&px->list_slots[1], memory_order_relaxed),
           (unsigned long long)atomic_load_explicit(&px->list_slots[2], memory_order_relaxed),
           (unsigned long long)atomic_load_explicit(&px->list_slots[3], memory_order_relaxed),
           (unsigned long long)atomic_load_explicit(&px->list_slots[4], memory_order_relaxed),
           (unsigned long long)atomic_load_explicit(&px->decoded_labels, memory_order_relaxed),
           (unsigned long long)sum.frames_displayed,
           (unsigned long long)sum.frames_replaced,
           (unsigned long long)sum.max_exec_lag,
           (unsigned long long)sum.longest_commit_gap_ms,
           (unsigned long long)sum.exec_faults,
           (unsigned long long)sum.present_dropped,
           (unsigned long long)sum.pacer_do_not_wait_drops,
           (unsigned long long)sum.pacer_handoff_wedge_recoveries,
           (unsigned long long)sum.pacer_present_wedge_recoveries,
           (unsigned long long)sum.pacer_ring_evictions,
           sum.pacer_max_in_flight,
           (unsigned long long)sum.pacer_tokens_minted,
           (unsigned long long)sum.pacer_unimpl_total,
           sum.pacer_unimpl_mask);
  }
}

static void rt_parse_keys(XnRuntime *rt, const char *spec) {
  if (!rt || !spec || !*spec) return;
  xnKeysParseSpec(spec, rt->key_events, (uint32_t)(sizeof rt->key_events / sizeof rt->key_events[0]), &rt->nkey_events);
}

// The merged state of the primary pad, as the guest's next reading sees it: the bridge merges the controllers into its own
// copy and publishes slot 0 last. *out is left alone when there is no reading.
static void rt_gamepad_read_back(IGameInput *gi, GameInputGamepadState *out) {
  IGameInputReading *rd = NULL;
  if (gi->v->GetCurrentReading(gi, GameInputKindGamepad, NULL, &rd) != S_OK || !rd) return;
  GameInputGamepadState st;
  if (rd->v->GetGamepadState(rd, &st)) *out = st;
  rd->v->Release(rd);
}

static int g_fixed_step;   // XNATIVE_FIXED_STEP=1: comparisons only (xn_fixed_step.h)
static int g_ctl_on;       // XNATIVE_CONTROL (xnative_control.inc)
static int rt_control_tick(XnRuntime *rt, uint64_t f3d, GameInputGamepadState *gs);
static void rt_texmem_frame(XnRuntime *rt, uint64_t f3d);
static void rt_title_tick(XnRuntime *rt, uint64_t fno);        // xnative_title.inc
static void rt_title_report(XnRuntime *rt, const char *why);
static void rt_waketrace_tick(XnRuntime *rt, uint64_t fno, uint64_t f3d);   // xnative_waketrace.inc
static void rt_skip_tick(uint64_t fno, uint64_t f3d);          // xnative_skip.inc
static void rt_looks_tick(uint64_t f3d);                       // xnative_looks.inc
static int rt_gm_pads(void *user, GameInputGamepadState *st, uint32_t n);   // xnative_gfxmenu.inc
static XnInputFresh g_input_fresh;       // win_mu, but for the time of the newest read
// The keyboard as the window left it. taps: this sample is the game's read.
static void rt_keys_now(XnRuntime *rt, GameInputGamepadState *gs, bool taps) {
  XnLiveInput *in = &rt->live_input;
  const uint32_t keys = atomic_load_explicit(&in->buttons, memory_order_relaxed);
  gs->buttons = taps ? xnTapRead(&in->taps, keys, clock_gettime_nsec_np(CLOCK_UPTIME_RAW)) : keys;
  gs->leftThumbstickX = atomic_load_explicit(&in->left_x, memory_order_relaxed);
  gs->leftThumbstickY = atomic_load_explicit(&in->left_y, memory_order_relaxed);
  gs->rightThumbstickX = atomic_load_explicit(&in->right_x, memory_order_relaxed);
  gs->rightThumbstickY = atomic_load_explicit(&in->right_y, memory_order_relaxed);
  gs->leftTrigger = atomic_load_explicit(&in->left_trigger, memory_order_relaxed);
  gs->rightTrigger = atomic_load_explicit(&in->right_trigger, memory_order_relaxed);
}
// The game is about to read the pad. At the first read of a turn of its main loop the ring gets a sample of now; PresentX's own may be a whole frame old.
// Taking it, the menu's filter and publishing are one step under win_mu, as in rt_tick_input: an older sample never lands behind a newer one.
static void rt_fresh_input(XnRuntime *rt) {
  if (!xnInputTurn(&g_input_fresh, clock_gettime_nsec_np(CLOCK_UPTIME_RAW))) return;
  // A script, a tape, --keys and a recording go by presents: what the game sees must be what PresentX wrote.
  if (g_ctl_on || rt->input_tape.n || rt->nkey_events || rt->input_rec.on) return;
  char line[320];
  size_t n = 0;
  pthread_mutex_lock(&rt->win_mu);
  if (rt->pads) {   // PresentX starts them, the end of the window takes them away under this lock
    GameInputGamepadState gs = {0};
    const uint64_t at = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    rt_keys_now(rt, &gs, true);
    if (xnativeGameInputMacBridgePollMerged(rt->pads, &gs, true)) xnTapUsed(&rt->live_input.taps, gs.buttons);
    n = xnInputRead(&g_input_fresh, at, clock_gettime_nsec_np(CLOCK_UPTIME_RAW), line, sizeof line);
  }
  pthread_mutex_unlock(&rt->win_mu);
  if (n) rt_log("%s", line);
}
static void rt_tick_input(XnRuntime *rt, uint64_t fno) {
  if (!rt || !rt->host_gameinput) return;
  // 3D presents finished before this one: PresentX counts its own only after this tick, so a recording and its replay
  // read the same value at the same frame.
  rt_title_tick(rt, fno);
  const uint64_t f3d = xnProf3dFrame();
  rt_texmem_frame(rt, f3d);
  rt_waketrace_tick(rt, fno, f3d);
  rt_skip_tick(fno, f3d);
  rt_looks_tick(f3d);
  if (__builtin_expect(g_fixed_step, 0)) hostFixedStep(rt->title_base, f3d >= 1);
  GameInputGamepadState ctl;
  if (__builtin_expect(g_ctl_on, 0) && rt_control_tick(rt, f3d, &ctl)) {   // from the first 3D frame the script is the only input
    rt_gm_pads(NULL, &ctl, 1);
    xnativeGameInputPushGamepad(rt->host_gameinput, 0, &ctl, 0);
    return;
  }
  if (rt->input_tape.n && f3d) {   // --replay-input: from here the tape is the only input (no --keys, keyboard or pads)
    const GameInputGamepadState tape = xnInputTapeAt(&rt->input_tape, f3d);
    uint32_t was = atomic_exchange_explicit(&rt->last_pushed_buttons, tape.buttons, memory_order_relaxed);
    if (tape.buttons != was)
      rt_log("GameInput frame #%llu buttons=0x%x -> 0x%x (tape f3d=%llu)", (unsigned long long)fno, was, tape.buttons,
             (unsigned long long)f3d);
    xnativeGameInputPushGamepad(rt->host_gameinput, 0, &tape, 0);
    return;
  }
  uint32_t mask = atomic_load_explicit(&rt->live_input.buttons, memory_order_relaxed);
  float lx = atomic_load_explicit(&rt->live_input.left_x, memory_order_relaxed);
  float ly = atomic_load_explicit(&rt->live_input.left_y, memory_order_relaxed);
  float rx = atomic_load_explicit(&rt->live_input.right_x, memory_order_relaxed);
  float ry = atomic_load_explicit(&rt->live_input.right_y, memory_order_relaxed);
  float lt = atomic_load_explicit(&rt->live_input.left_trigger, memory_order_relaxed);
  float rt_t = atomic_load_explicit(&rt->live_input.right_trigger, memory_order_relaxed);
  xnKeysEvalFrame(rt->key_events, rt->nkey_events, fno, &mask, &lx, &ly, &rx, &ry, &lt, &rt_t);
  int analog = (lx != 0.0f || ly != 0.0f || rx != 0.0f || ry != 0.0f || lt != 0.0f || rt_t != 0.0f);
  uint32_t prev = atomic_exchange_explicit(&rt->last_pushed_buttons, mask, memory_order_relaxed);
  int prev_analog = atomic_exchange_explicit(&rt->last_pushed_analog, analog, memory_order_relaxed);
  const int recording = rt->input_rec.on;
  // --keys alone turns the pads off; a recording may use it for the menus and still be driven with a controller.
  int interactive = (!rt->nkey_events || recording) && atomic_load_explicit(&rt->has_window_flag, memory_order_acquire);
  GameInputGamepadState gs = {0};
  gs.buttons = mask;
  gs.leftThumbstickX = lx; gs.leftThumbstickY = ly;
  gs.rightThumbstickX = rx; gs.rightThumbstickY = ry;
  gs.leftTrigger = lt; gs.rightTrigger = rt_t;
  if (mask != prev || analog || prev_analog || interactive) {
    if (mask != prev)
      rt_log("GameInput frame #%llu buttons=0x%x -> 0x%x", (unsigned long long)fno, prev, mask);
    if (interactive) {
      pthread_mutex_lock(&rt->win_mu);
      if (rt->win && !rt->pads) rt->pads = xnativeGameInputMacBridgeStart(rt->host_gameinput);
      // Short presses go into the sample the game reads (rt_fresh_input), not into this one: it would use them up before the game looks.
      if (!rt->nkey_events) rt_keys_now(rt, &gs, false);   // again, under the lock: rt_fresh_input may have published newer keys since
      if (rt->pads) {
        xnInputPresent(&g_input_fresh, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
        if (xnativeGameInputMacBridgePollMerged(rt->pads, &gs, false)) xnTapUsed(&rt->live_input.taps, gs.buttons);
        if (recording) rt_gamepad_read_back(rt->host_gameinput, &gs);
      } else {
        xnativeGameInputPushGamepad(rt->host_gameinput, 0, &gs, 0);
      }
      pthread_mutex_unlock(&rt->win_mu);
    } else {
      xnativeGameInputPushGamepad(rt->host_gameinput, 0, &gs, 0);
    }
  }
  if (recording) xnInputTapeRecord(&rt->input_rec, f3d, &gs);
}

static void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void rt_log(const char *fmt, ...) {
  va_list ap; va_start(ap, fmt);
  flockfile(stderr);   // one line stays one line; and the time below is the write's own, not the wait for another thread's
  const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  fprintf(stderr, "[xnative] ");
  vfprintf(stderr, fmt, ap);
  fputc('\n', stderr);
  fflush(stderr);
  // The log lies on a drive. A drive that stops answering stops every thread that logs, and the game with them: say so, or it looks like a hang of the game.
  const uint64_t ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0;
  if (__builtin_expect(ns > 1000000000ull, 0)) { fprintf(stderr, "[LOG_BLOCKED] a write to the log took %.1f s\n", (double)ns / 1e9); fflush(stderr); }
  funlockfile(stderr);
  va_end(ap);
}

// Capture lifecycle phases, bounded gate watchdog, exit-code preservation,
// and zero-overhead submission quiesce rwlock (B1/B2/B3).
enum {
  CAP_V2_PHASE_OFF       = 0,
  CAP_V2_PHASE_ARMED     = 1,
  CAP_V2_PHASE_GATED     = 2,
  CAP_V2_PHASE_RECORDING = 3,
  CAP_V2_PHASE_DONE      = 4,
  CAP_V2_PHASE_FAILED    = 5,
};
enum { CAP_V2_GATE_WATCHDOG_SEC = 30u };

static _Thread_local int tls_cap_v2_rd_depth = 0;

static inline int rt_cap_v2_submit_enter(XnRuntime *rt) {
  if (__builtin_expect(!rt || rt->capture_v2_frame == 0ull, 1)) return 0;
  if (tls_cap_v2_rd_depth++ == 0) pthread_rwlock_rdlock(&rt->cap_v2_rwlock);
  return 1;
}

static inline void rt_cap_v2_submit_leave(XnRuntime *rt, int held) {
  if (__builtin_expect(held, 0)) {
    if (--tls_cap_v2_rd_depth == 0) pthread_rwlock_unlock(&rt->cap_v2_rwlock);
  }
}

static void rt_set_exit_code_if_zero(XnRuntime *rt, int code) {
  if (!rt || code == 0) return;
  int expected = 0;
  atomic_compare_exchange_strong_explicit(&rt->exit_code, &expected, code,
                                          memory_order_acq_rel, memory_order_acquire);
}

static inline int rt_capture_v2_is_paused(const XnRuntime *rt) {
  if (__builtin_expect(!rt || rt->capture_v2_frame == 0ull, 1)) return 0;
  int ph = atomic_load_explicit(&rt->capture_v2_phase, memory_order_acquire);
  return ph == CAP_V2_PHASE_GATED || ph == CAP_V2_PHASE_RECORDING;
}

static void rt_capture_v2_unblock_on_abort(XnRuntime *rt) {
  if (!rt || rt->capture_v2_frame == 0ull) return;
  int cur = atomic_load_explicit(&rt->capture_v2_phase, memory_order_acquire);
  while (cur == CAP_V2_PHASE_ARMED || cur == CAP_V2_PHASE_GATED) {
    if (atomic_compare_exchange_weak_explicit(&rt->capture_v2_phase, &cur, CAP_V2_PHASE_FAILED,
                                              memory_order_acq_rel, memory_order_acquire)) {
      atomic_store_explicit(&rt->capture_v2_gated_since_ns, 0ull, memory_order_release);
      atomic_store_explicit(&rt->capture_v2_failed, 1, memory_order_release);
      if (rt->exec) execGate(rt->exec, 0);
      break;
    }
  }
  pthread_mutex_lock(&rt->cap_v2_gate_mu);
  pthread_cond_broadcast(&rt->cap_v2_gate_cv);
  pthread_mutex_unlock(&rt->cap_v2_gate_mu);
}

// Guest slots have stable indices while executing a thunk. Unregistered
// callers share the extra lane. Keep the lane across nested guest callbacks.
static inline XnComLane *rt_com_lane(XnRuntime *rt) {
  unsigned slot = (unsigned)tls_thr_slot;
  return &rt->com_lanes[slot < XN_COM_THREADS ? slot : XN_COM_THREADS];
}

static uint64_t rt_total_thunks(XnRuntime *rt) {
  uint64_t total = 0;
  for (unsigned i = 0; i <= XN_COM_THREADS; ++i)
    total += atomic_load_explicit(&rt->com_lanes[i].thunks, memory_order_relaxed);
  return total;
}

static void rt_pso_exec_leave(XnRuntime *rt, XnComLane *lane) {
  if (xnComLeaveOpen(lane)) return;
  // Keep the reference until we hold the drain mutex. Teardown must
  // not see zero and destroy the mutex before this last wakeup.
  pthread_mutex_lock(&rt->pso_refusal_flush_mu);
  if (xnComLeaveClosed(lane)) pthread_cond_broadcast(&rt->pso_refusal_flush_cv);
  pthread_mutex_unlock(&rt->pso_refusal_flush_mu);
}

static int rt_guest_cpu_enter(XnRuntime *rt) {
  if (!rt) return 0;
  pthread_mutex_lock(&rt->pso_refusal_flush_mu);
  if (rt->teardown_closed) {
    pthread_mutex_unlock(&rt->pso_refusal_flush_mu);
    return 0;
  }
  rt->guest_cpu_in_flight++;
  pthread_mutex_unlock(&rt->pso_refusal_flush_mu);
  return 1;
}

static void rt_guest_cpu_leave(XnRuntime *rt) {
  if (!rt) return;
  pthread_mutex_lock(&rt->pso_refusal_flush_mu);
  if (rt->guest_cpu_in_flight > 0u) rt->guest_cpu_in_flight--;
  if (rt->guest_cpu_in_flight == 0u) {
    pthread_cond_broadcast(&rt->pso_refusal_flush_cv);
  }
  pthread_mutex_unlock(&rt->pso_refusal_flush_mu);
}

static void rt_guest_cpu_cleanup(void *arg) {
  rt_guest_cpu_leave((XnRuntime *)arg);
}

static int rt_bg_worker_try_enter(XnRuntime *rt) {
  if (!rt) return 0;
  pthread_mutex_lock(&rt->pso_refusal_flush_mu);
  if (rt->teardown_closed) {
    pthread_mutex_unlock(&rt->pso_refusal_flush_mu);
    return 0;
  }
  rt->bg_workers_live++;
  pthread_mutex_unlock(&rt->pso_refusal_flush_mu);
  return 1;
}

static void rt_bg_worker_leave(XnRuntime *rt) {
  if (!rt) return;
  pthread_mutex_lock(&rt->pso_refusal_flush_mu);
  if (rt->bg_workers_live > 0u) rt->bg_workers_live--;
  if (rt->bg_workers_live == 0u) {
    pthread_cond_broadcast(&rt->pso_refusal_flush_cv);
  }
  pthread_mutex_unlock(&rt->pso_refusal_flush_mu);
}

static int rt_pso_refusal_flush_try_begin(XnRuntime *rt) {
  if (!rt) return 0;
  pthread_mutex_lock(&rt->pso_refusal_flush_mu);
  if (rt->pso_refusal_flushes_closed) {
    pthread_mutex_unlock(&rt->pso_refusal_flush_mu);
    return 0;
  }
  rt->pso_refusal_flushes_pending++;
  pthread_mutex_unlock(&rt->pso_refusal_flush_mu);
  return 1;
}

static void rt_pso_refusal_flush_end(XnRuntime *rt) {
  if (!rt) return;
  pthread_mutex_lock(&rt->pso_refusal_flush_mu);
  if (rt->pso_refusal_flushes_pending > 0u) rt->pso_refusal_flushes_pending--;
  if (rt->pso_refusal_flushes_pending == 0u) pthread_cond_broadcast(&rt->pso_refusal_flush_cv);
  pthread_mutex_unlock(&rt->pso_refusal_flush_mu);
}

// Close new refusal admissions (and, when wait_exec != 0 for destructive teardown, also close
// COM/guest-CPU/background-worker admissions) and wait for pending post-order_turn refusal flushes
// (plus in-flight COM thunks, guest workers, and detached runtime threads when wait_exec != 0)
// to finish under a bounded timeout. Fast-_exit paths pass wait_exec == 0 so live guest workers
// never receive stubbed 0/NULL COM returns while stop-file/stop-frame flushes run before _exit().
// Returns 1 if fully drained, 0 on timeout.
static int rt_pso_refusal_flush_drain(XnRuntime *rt, uint64_t timeout_ms, int wait_exec) {
  if (!rt) return 1;
  uint64_t dl_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + timeout_ms * 1000000ull;
  if (wait_exec && rt->glue) {
    osWin32CloseThreads(m30GlueWin32(rt->glue));
  }
  pthread_mutex_lock(&rt->pso_refusal_flush_mu);
  rt->pso_refusal_flushes_closed = 1;
  if (wait_exec) {
    rt->teardown_closed = 1;
    xnComCloseLanes(rt->com_lanes);
  }
  while (rt->pso_refusal_flushes_pending > 0u ||
         (wait_exec && (xnComBusy(rt->com_lanes) ||
                        rt->guest_cpu_in_flight > 0u ||
                        rt->bg_workers_live > 0u))) {
    uint64_t now_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (now_ns >= dl_ns) break;
    uint64_t rem_ns = dl_ns - now_ns;
    struct timespec rel = { (time_t)(rem_ns / 1000000000ull), (long)(rem_ns % 1000000000ull) };
    (void)pthread_cond_timedwait_relative_np(&rt->pso_refusal_flush_cv, &rt->pso_refusal_flush_mu, &rel);
  }
  int drained = (rt->pso_refusal_flushes_pending == 0u &&
                 (!wait_exec || (!xnComBusy(rt->com_lanes) &&
                                 rt->guest_cpu_in_flight == 0u &&
                                 rt->bg_workers_live == 0u))) ? 1 : 0;
  pthread_mutex_unlock(&rt->pso_refusal_flush_mu);
  if (drained && wait_exec && rt->glue) {
    uint64_t now_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    uint64_t rem_ms = (now_ns < dl_ns) ? ((dl_ns - now_ns + 999999ull) / 1000000ull) : 0ull;
    if (!osWin32DrainThreads(m30GlueWin32(rt->glue), rem_ms)) {
      drained = 0;
    } else {
      // Re-check runtime counters once Win32 threads have all exited.
      pthread_mutex_lock(&rt->pso_refusal_flush_mu);
      if (rt->pso_refusal_flushes_pending > 0u || xnComBusy(rt->com_lanes) ||
          rt->guest_cpu_in_flight > 0u || rt->bg_workers_live > 0u) {
        drained = 0;
      }
      pthread_mutex_unlock(&rt->pso_refusal_flush_mu);
    }
  }
  // Only flush stderr if fully drained; a stalled logger holding stderr's lock must never
  // block the timeout fallback past the deadline.
  if (drained) fflush(stderr);
  return drained;
}

static int rt_capture_v2_enter_gated(XnRuntime *rt) {
  if (!rt || !rt->exec || rt->capture_v2_frame == 0ull) return 0;
  if (atomic_load_explicit(&rt->stopping, memory_order_acquire) ||
      execIsDead(rt->exec) ||
      atomic_load_explicit(&rt->capture_v2_phase, memory_order_acquire) != CAP_V2_PHASE_ARMED) {
    return 0;
  }
  // Shut execGate(1) BEFORE publishing CAP_V2_PHASE_GATED so an abort that observes GATED
  // can never reopen execGate(0) and lose to a subsequent execGate(1).
  atomic_store_explicit(&rt->capture_v2_gated_since_ns, clock_gettime_nsec_np(CLOCK_UPTIME_RAW), memory_order_relaxed);
  execGate(rt->exec, 1);
  int expected = CAP_V2_PHASE_ARMED;
  if (!atomic_compare_exchange_strong_explicit(&rt->capture_v2_phase, &expected, CAP_V2_PHASE_GATED,
                                               memory_order_acq_rel, memory_order_acquire)) {
    atomic_store_explicit(&rt->capture_v2_gated_since_ns, 0ull, memory_order_release);
    execGate(rt->exec, 0);
    return 0;
  }
  // Wake any thread parked in rt_cpm_wait_budget() immediately so gated capture
  // frames with >128 async maps never stall waiting for MAPS to drain behind execGate(1).
  // Lock hierarchy matches rt_gpu_map_async_maps(): cap_v2_rwlock -> cpm_mu.
  pthread_mutex_lock(&rt->cpm_mu);
  pthread_cond_broadcast(&rt->cpm_cv);
  pthread_mutex_unlock(&rt->cpm_mu);
  if (atomic_load_explicit(&rt->stopping, memory_order_acquire) || execIsDead(rt->exec)) {
    rt_capture_v2_unblock_on_abort(rt);
    return 0;
  }
  return 1;
}

static void rt_capture_v2_wait_not_recording(XnRuntime *rt, uint64_t max_ms) {
  if (!rt || rt->capture_v2_frame == 0ull) return;
  uint64_t dl = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + max_ms * 1000000ull;
  while (atomic_load_explicit(&rt->capture_v2_phase, memory_order_acquire) == CAP_V2_PHASE_RECORDING) {
    if (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) >= dl) break;
    usleep(2000);
  }
}

static int rt_capture_v2_fence_publish_on_teardown(XnRuntime *rt, const char *reason) {
  if (!rt || rt->capture_v2_frame == 0ull) return 0;
  pthread_mutex_lock(&rt->cap_v2_pub_mu);
  int done = atomic_load_explicit(&rt->capture_v2_done, memory_order_acquire);
  int failed = atomic_load_explicit(&rt->capture_v2_failed, memory_order_acquire);
  if (!done || failed) {
    // Prevent any concurrent publisher from calling rename() after teardown decides failure.
    atomic_store_explicit(&rt->capture_v2_failed, 1, memory_order_release);
  }
  pthread_mutex_unlock(&rt->cap_v2_pub_mu);
  if (!done || failed) {
    rt_log("[CAPTURE_V2_FAIL] %s before target frame #%llu completed (done=%d failed=%d)",
           reason ? reason : "teardown",
           (unsigned long long)rt->capture_v2_frame, done, failed);
    return 1;
  }
  return 0;
}

static int rt_mkdir_p_checked(const char *path) {
  if (!path || !*path) { errno = EINVAL; return -1; }
  char tmp[PATH_MAX];
  int n = snprintf(tmp, sizeof tmp, "%s", path);
  if (n <= 0 || (size_t)n >= sizeof tmp) { errno = ENAMETOOLONG; return -1; }
  while (n > 1 && tmp[n - 1] == '/') tmp[--n] = '\0';
  for (char *p = tmp + 1; *p; p++) {
    if (*p == '/') {
      *p = '\0';
      if (mkdir(tmp, 0755) != 0) {
        if (errno != EEXIST) return -1;
        struct stat st;
        if (lstat(tmp, &st) != 0) return -1;
        if (!S_ISDIR(st.st_mode)) { errno = ENOTDIR; return -1; }
      }
      *p = '/';
    }
  }
  if (mkdir(tmp, 0755) != 0) {
    if (errno != EEXIST) return -1;
    struct stat st;
    if (lstat(tmp, &st) != 0) return -1;
    if (!S_ISDIR(st.st_mode)) { errno = ENOTDIR; return -1; }
  }
  return 0;
}

static void rt_rm_tree(const char *dir) {
  if (!dir || !*dir) return;
  struct stat root_st;
  if (lstat(dir, &root_st) != 0) return;
  if (!S_ISDIR(root_st.st_mode)) {
    (void)unlink(dir);
    return;
  }
  DIR *d = opendir(dir);
  if (d) {
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
      if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
      char child[PATH_MAX];
      int n = snprintf(child, sizeof child, "%s/%s", dir, ent->d_name);
      if (n <= 0 || (size_t)n >= sizeof child) continue;
      struct stat st;
      if (lstat(child, &st) == 0 && S_ISDIR(st.st_mode)) rt_rm_tree(child);
      else (void)unlink(child);
    }
    closedir(d);
  }
  (void)rmdir(dir);
}

static int rt_wait_pace_fence_ns(XnRuntime *rt, XnPaceSlotFence *pf, uint64_t target_seq, uint64_t timeout_ns) {
  if (!rt || !rt->exec || !pf || target_seq == 0ull) return 0;
  uint64_t dl = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + timeout_ns;
  for (;;) {
    if (__atomic_load_n(&pf->cell, __ATOMIC_ACQUIRE) >= target_seq) {
      return !execIsDead(rt->exec);
    }
    if (atomic_load_explicit(&rt->stopping, memory_order_acquire) || execIsDead(rt->exec) || execFenceFailed(pf->fence, target_seq)) return 0;
    if (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) >= dl) return 0;
    usleep(1000);
  }
}

// Never _exit with an MTL4 queue blocked
// on an event while a mapping edit waits behind it (the driver then keeps the heap: 16 GiB a run, until a restart).
// g_exit_drain_exec is the live executor the drain may touch: set after execCreate, cleared
// before the guest-exit teardown destroys it.
static _Atomic(Exec *) g_exit_drain_exec;
static XnExitDrainThread g_exit_drain_thr;
// Bounds on the time in which no queue finishes anything (execUnblockAndDrain); a GPU that still finishes work is waited for.
// GPU stalls of 4 to 8.2 s that ended by themselves have been seen, so a clean exit waits well past those. It must end well
// before 40 s without progress, when the system may end the login session (xnative_memguard.h).
// The host-memory guard exits on a GPU wedge with host memory short: its drain gets a shorter bound, unless a clean exit had
// already begun (g_clean_exit).
static _Atomic int g_clean_exit;
enum { XN_EXIT_DRAIN_MS = 25000, XN_EXIT_DRAIN_MEMGUARD_MS = 1000, XN_EXIT_DRAIN_CRASH_MS = 2500, XN_EXIT_DRAIN_CRASH_WAIT_MS = 3000 };
// The normal window and stop-file paths use _exit, which skips atexit.
static _Atomic(void *) g_runtime_activity;
static void rt_end_activity(void) {
  void *token = atomic_exchange(&g_runtime_activity, NULL);
  if (token) [[NSProcessInfo processInfo] endActivity:CFBridgingRelease(token)];
}

// Count page changes by guest API and committed bytes by backing type.
enum { MO_OTHER, MO_MAP, MO_SCATTER, MO_COMMIT, MO_DECOMMIT, MO_RELEASE, MO_CPMSYNC, MO_N };
enum { MOK_UNMAP, MOK_REMAP, MOK_MIXED, MOK_FRESH, MOK_N };
enum { MO_RING = 64 };
static __thread uint8_t t_maps_origin;   // MO_*: the guest API on this thread's stack (0: none / internal)
static _Atomic uint64_t g_maps_origin[MO_N][MOK_N], g_maps_unmap_remap_1f[MO_N];
typedef struct { uint64_t lo, hi, pres; uint8_t origin, live; } XnMapsRingEnt;
static pthread_mutex_t g_maps_ring_mu = PTHREAD_MUTEX_INITIALIZER;
static XnMapsRingEnt g_maps_ring[MO_RING];
static uint32_t g_maps_ring_next;
static _Atomic uint32_t g_maps_ring_live;
static XnRefill g_refill = {.page = MEM_PAGE};          // under g_maps_ring_mu
static _Atomic uint64_t g_refill_title_queue;          // pages that came through the title's queue, which are not looked at
static int rt_refill_on(void) {
  static _Atomic int on = -1;
  int v = atomic_load_explicit(&on, memory_order_relaxed);
  if (v < 0) atomic_store_explicit(&on, v = xnTmGateEvery(getenv("XNATIVE_MEMGATE"), NULL) != 0, memory_order_relaxed);
  return v;
}
static inline void rt_maps_origin_restore(uint8_t *prev) { t_maps_origin = *prev; }
#define RT_MAPS_ORIGIN_SCOPE(o_) \
  uint8_t mo_prev_ __attribute__((cleanup(rt_maps_origin_restore))) = t_maps_origin; t_maps_origin = (uint8_t)(o_)
// [gpu, non_gpu] x [bytes, calls]; non_gpu_mapped: OS_GPU unset but GPU-mapped (Step B's ceiling); gpu_host_only: OS_GPU
// set but committed host-only (unaligned / guard / exec, or the GPU commit failed).
static _Atomic uint64_t g_commit_osgpu_bytes[2], g_commit_osgpu_calls[2], g_commit_non_gpu_mapped, g_commit_gpu_host_only;
static void rt_mem_commit_osgpu_log(const char *why) {
  const double mib = 1048576.0;
  rt_log("[MEM_COMMIT_OSGPU] %s: gpu_mib=%.1f non_gpu_mib=%.1f gpu_calls=%llu non_gpu_calls=%llu "
         "non_gpu_gpumapped_mib=%.1f gpu_hostonly_mib=%.1f", why ? why : "exit",
         (double)atomic_load_explicit(&g_commit_osgpu_bytes[1], memory_order_relaxed) / mib,
         (double)atomic_load_explicit(&g_commit_osgpu_bytes[0], memory_order_relaxed) / mib,
         (unsigned long long)atomic_load_explicit(&g_commit_osgpu_calls[1], memory_order_relaxed),
         (unsigned long long)atomic_load_explicit(&g_commit_osgpu_calls[0], memory_order_relaxed),
         (double)atomic_load_explicit(&g_commit_non_gpu_mapped, memory_order_relaxed) / mib,
         (double)atomic_load_explicit(&g_commit_gpu_host_only, memory_order_relaxed) / mib);
}
// One [MAPS_ORIGIN] line per run (+ the commit census), next to the exec's [P2_BUBBLE] report (execRbReport).
static void rt_maps_origin_report(const char *why) {
  static _Atomic int reported;
  if (atomic_exchange(&reported, 1)) return;
  char b[MO_N][96];
  for (int o = 0; o < MO_N; o++)
    snprintf(b[o], sizeof b[o], "%llu/%llu/%llu/%llu",
             (unsigned long long)atomic_load_explicit(&g_maps_origin[o][MOK_UNMAP], memory_order_relaxed),
             (unsigned long long)atomic_load_explicit(&g_maps_origin[o][MOK_REMAP], memory_order_relaxed),
             (unsigned long long)atomic_load_explicit(&g_maps_origin[o][MOK_MIXED], memory_order_relaxed),
             (unsigned long long)atomic_load_explicit(&g_maps_origin[o][MOK_FRESH], memory_order_relaxed));
  uint64_t q[MO_N];
  for (int o = 0; o < MO_N; o++) q[o] = atomic_load_explicit(&g_maps_unmap_remap_1f[o], memory_order_relaxed);
  rt_log("[MAPS_ORIGIN] %s: (u/r/m/f runs) map=%s scatter=%s commit=%s decommit=%s release=%s cpmsync=%s other=%s "
         "unmap_remap_1f=%llu/%llu/%llu/%llu/%llu/%llu/%llu (map/scatter/commit/decommit/release/cpmsync/other)",
         why ? why : "exit", b[MO_MAP], b[MO_SCATTER], b[MO_COMMIT], b[MO_DECOMMIT], b[MO_RELEASE], b[MO_CPMSYNC],
         b[MO_OTHER], (unsigned long long)q[MO_MAP], (unsigned long long)q[MO_SCATTER], (unsigned long long)q[MO_COMMIT],
         (unsigned long long)q[MO_DECOMMIT], (unsigned long long)q[MO_RELEASE], (unsigned long long)q[MO_CPMSYNC],
         (unsigned long long)q[MO_OTHER]);
  if (rt_refill_on()) {
    pthread_mutex_lock(&g_maps_ring_mu);
    const XnRefill *f = &g_refill;
    const uint64_t v[5] = {f->out, f->back, f->lost, f->in, f->swapped};
    pthread_mutex_unlock(&g_maps_ring_mu);
    rt_log("[MAPS_REFILL] %s: pages taken_out=%llu filled_again_1f=%llu not_known=%llu put_in=%llu swapped=%llu title_queue=%llu", why ? why : "exit",
           (unsigned long long)v[0], (unsigned long long)v[1], (unsigned long long)v[2], (unsigned long long)v[3], (unsigned long long)v[4],
           (unsigned long long)atomic_load_explicit(&g_refill_title_queue, memory_order_relaxed));
  }
  rt_mem_commit_osgpu_log(why);
}

// the device's linear-texture alignments for every format a
// linear texture may have, and mem's read-only placement probe, for tex's [LIN_ELIG] telemetry.
static uint32_t rt_lin_probe(void *ctx, uint64_t va, uint64_t length, uint32_t *extent, uint32_t *first_page,
                             uint32_t *page_count, uint64_t *offset) {
  MemLinearBinding b;
  const uint32_t r = memCheckLinearBinding((Mem *)ctx, va, length, &b);
  *extent = b.extent; *first_page = b.first_page; *page_count = b.page_count; *offset = b.offset;
  return r;
}
static void rt_lin_elig_setup(id<MTLDevice> dev, Mem *mem) {
  char line[2048]; int at = snprintf(line, sizeof line, "[LIN_ELIG] min linear texture alignment (metal fmt=bytes):");
  uint8_t seen[256] = {0};
  for (uint32_t f = 0; f < 256; f++) {
    uint32_t metal = 0;
    if (!texLinFormatOk(f, &metal) || metal >= 256 || seen[metal]) continue;
    seen[metal] = 1;
    const NSUInteger a = [dev minimumLinearTextureAlignmentForPixelFormat:(MTLPixelFormat)metal];
    texLinEligSetAlign(metal, (uint32_t)a);
    if (at > 0 && (size_t)at < sizeof line) at += snprintf(line + at, sizeof line - (size_t)at, " %u=%lu", metal, (unsigned long)a);
  }
  texLinEligSetProbe(rt_lin_probe, mem);
  rt_log("%s", line);
}
// Shared linear textures: wait for the writer (and readers if asked) before a fault or a remap, detach them, and follow a change of usage.
_Static_assert(sizeof(TexSlTarget) == sizeof(ExecPwTarget), "TexSlTarget is ExecPwTarget");
_Static_assert((uint32_t)TEX_SL_WAIT_READERS == (uint32_t)EXEC_PW_READERS, "readers mode");
static int on_sl_wait(void *ctx, const TexSlTarget *tg, uint32_t n, uint64_t epoch, uint32_t flags, uint32_t mode,
                      TexSlWaitOut *o) {
  XnRuntime *rt = (XnRuntime *)ctx;
  enum { CAP = 64 };
  ExecPwTarget pt[CAP];
  uint32_t ef = flags & (EXEC_RB_UNKNOWN | EXEC_RB_ALIAS | EXEC_RB_ALIAS_VA);
  if ((flags & TEX_SL_WAIT_ALL) || n > CAP) ef |= EXEC_RB_UNKNOWN;
  const uint32_t m = n < CAP ? n : CAP;
  for (uint32_t k = 0; k < m; k++) {
    pt[k] = (ExecPwTarget){.texture = tg[k].handle, .va = tg[k].va, .bytes = tg[k].bytes};
    const uint32_t mf = tg[k].bytes ? memGpuRangeRbAlias(rt->mem, tg[k].va, tg[k].bytes) : 0u;   // as on_tex_run_scoped
    if (mf & MEM_RB_UNBACKED) ef |= EXEC_RB_ALIAS_MEM;
    if (mf & MEM_RB_MULTI_VA) ef |= EXEC_RB_ALIAS_VA;
  }
  ExecProducerWait w;
  const int r = execProducerWait(rt->exec, pt, m, epoch, ef, (mode & TEX_SL_WAIT_READERS) ? EXEC_PW_READERS : 0u, &w);
  if (o) *o = (TexSlWaitOut){.ntickets = w.ntickets, .held_skip = w.held_skip, .precommit = w.precommit,
                             .n_epoch = w.n_epoch, .n_uav_extra = w.n_uav_extra,
                             .waited = w.waited, .failed = w.failed, .dead = w.dead, .fallback = w.fallback};
  return r;
}
static int on_sl_detach(void *ctx, uint32_t h) { return execTextureSharedDetach(((XnRuntime *)ctx)->exec, h); }
static uint32_t on_sl_flip(void *ctx, ExecHandle h) { return texSlFlipHandle(((XnRuntime *)ctx)->tex, h); }
static void on_sl_done(void *ctx, ExecHandle h, int swapped) { texSlDoneHandle(((XnRuntime *)ctx)->tex, h, swapped); }
// [SHARED_LIN]: once (exit / crash / window close).
static void rt_shared_lin_report(const char *why) {
  static _Atomic int done;
  XnRuntime *rt = g_rt;
  if (!rt || !rt->tex || !rt->exec || atomic_exchange(&done, 1)) return;
  uint64_t tx[TEX_SL_NSTATS], co[TEX_SL_COH_NSTATS], rej[5] = {0};
  texSharedLinStats(rt->tex, tx, co);
  ExecSharedLinStats es;
  execSharedLinStats(rt->exec, &es);
  MemLinearStats ms = {0};
  if (rt->mem) memLinearStats(rt->mem, &ms);
  ID3D12Device2 *gd = atomic_load_explicit(&rt->inner_gfx_dev, memory_order_acquire);
  if (gd) gfxSharedLinRej(gd, rej);
  rt_log("[SHARED_LIN] %s: on=%d created=%llu live=%llu rej_tex=%llu rej_usage=%llu rej_join=%llu rej_mem=%llu rej_mtl=%llu "
         "to_private=%llu to_private_fail=%llu upgrade_to_private=%llu uploads_skipped=%llu exports_skipped=%llu "
         "reads_nowait=%llu reads_wait=%llu read_wait_ms=%.3f writes_nowait=%llu writes_wait=%llu write_wait_ms=%.3f "
         "wait_tickets=%llu held_skip=%llu precommit=%llu scope_all=%llu olds_wait=%llu failed=%llu coh_failed=%llu dead=%llu "
         "done_marks=%llu pending_marks=%llu wg_retry=%llu raw_keep=%llu leases_acq=%llu leases_rel=%llu leases_ret=%llu "
         "leases_live=%llu zombies=%llu slots_lazy_acq=%llu slots_overflow=%llu slot_free_tickets=%llu "
         "cpu_write_to_private=%llu nbr_pt_read_skipped=%llu nbr_pt_write_skipped=%llu nbr_write_byhand=%llu wait_epoch=%llu "
         "wait_uav_extra=%llu done_settled=%llu direct_marks=%llu flip_revokes=%llu cpu_write_kept=%llu",
         why ? why : "exit", gd ? gfxSharedLinOn(gd) : 0, (unsigned long long)es.n[EXEC_SL_CREATED],
         (unsigned long long)(es.n[EXEC_SL_LEASES_ACQ] - es.n[EXEC_SL_LEASES_REL]),
         (unsigned long long)rej[0], (unsigned long long)rej[1], (unsigned long long)rej[2], (unsigned long long)(rej[3]),
         (unsigned long long)(rej[4]), (unsigned long long)es.n[EXEC_SL_TO_PRIVATE], (unsigned long long)es.n[EXEC_SL_TO_PRIVATE_FAIL],
         (unsigned long long)es.n[EXEC_SL_UPGRADE_TO_PRIVATE], (unsigned long long)co[XN_COH_SL_UPLOADS_SKIPPED],
         (unsigned long long)co[XN_COH_SL_EXPORTS_SKIPPED], (unsigned long long)tx[TEX_SL_READS_NOWAIT],
         (unsigned long long)tx[TEX_SL_READS_WAIT], tx[TEX_SL_READ_WAIT_NS] / 1e6, (unsigned long long)tx[TEX_SL_WRITES_NOWAIT],
         (unsigned long long)tx[TEX_SL_WRITES_WAIT], tx[TEX_SL_WRITE_WAIT_NS] / 1e6, (unsigned long long)tx[TEX_SL_WAIT_TICKETS],
         (unsigned long long)tx[TEX_SL_HELD_SKIP], (unsigned long long)tx[TEX_SL_PRECOMMIT], (unsigned long long)tx[TEX_SL_SCOPE_ALL],
         (unsigned long long)tx[TEX_SL_OLDS_WAIT], (unsigned long long)tx[TEX_SL_FAILED], (unsigned long long)co[XN_COH_SL_FAILED],
         (unsigned long long)tx[TEX_SL_DEAD], (unsigned long long)co[XN_COH_SL_DONE_MARKS], (unsigned long long)co[XN_COH_SL_PENDING_MARKS],
         (unsigned long long)co[XN_COH_SL_WG_RETRY], (unsigned long long)co[XN_COH_SL_RAW_KEEP], (unsigned long long)ms.acquired,
         (unsigned long long)ms.released, (unsigned long long)ms.retired, (unsigned long long)ms.live, (unsigned long long)ms.zombie_drops,
         (unsigned long long)es.n[EXEC_SL_SLOT_ACQ],
         (unsigned long long)es.n[EXEC_SL_SLOT_OVERFLOW], (unsigned long long)es.n[EXEC_SL_SLOT_NONE],
         (unsigned long long)co[XN_COH_SL_CPU_WRITE_TO_PRIVATE], (unsigned long long)co[XN_COH_SL_NBR_PT_READ_SKIPPED],
         (unsigned long long)co[XN_COH_SL_NBR_PT_WRITE_SKIPPED], (unsigned long long)co[XN_COH_SL_NBR_WRITE_BYHAND],
         (unsigned long long)tx[TEX_SL_WAIT_EPOCH], (unsigned long long)tx[TEX_SL_WAIT_UAV_EXTRA],
         (unsigned long long)co[XN_COH_SL_DONE_SETTLED],
         (unsigned long long)co[XN_COH_SL_DIRECT_MARKS], (unsigned long long)co[XN_COH_SL_FLIP_REVOKES],
         (unsigned long long)co[XN_COH_SL_CPU_WRITE_KEPT]);
  rt_log("[SHARED_LIN] rej_mem by reason: range=%llu unmapped=%llu cpu_gpu_mismatch=%llu pending_edit=%llu discontig=%llu "
         "cross_extent=%llu no_dense=%llu; exec rej desc=%llu format=%llu usage=%llu align=%llu mem=%llu mtl=%llu upgrade_refused=%llu",
         (unsigned long long)es.rej_mem[1], (unsigned long long)es.rej_mem[2], (unsigned long long)es.rej_mem[3],
         (unsigned long long)es.rej_mem[4], (unsigned long long)es.rej_mem[5], (unsigned long long)es.rej_mem[6],
         (unsigned long long)es.rej_mem[7], (unsigned long long)es.n[EXEC_SL_REJ_DESC_N], (unsigned long long)es.n[EXEC_SL_REJ_FORMAT_N],
         (unsigned long long)es.n[EXEC_SL_REJ_USAGE_N], (unsigned long long)es.n[EXEC_SL_REJ_ALIGN_N], (unsigned long long)es.n[EXEC_SL_REJ_MEM_N],
         (unsigned long long)es.n[EXEC_SL_REJ_MTL_N], (unsigned long long)es.n[EXEC_SL_UPGRADE_REFUSED]);
}
// [HAND], XNATIVE_MEMGATE=1: what write protection costs the game's threads, per 3D frame since the last line. Faults, and the loads and
// stores at places that have faulted before, which go through memory's tables without a fault. Of these every 64th is timed, of the faults
// each. next_to_linear: stores the old engine left protected beside a linear texture; both kinds can be among them.
static bool g_hand_on;
static struct { _Atomic uint64_t faults, fault_ns, by_hand, loads, stores, refused, timed, timed_ns; } g_hand;
#define HAND(k, v) atomic_fetch_add_explicit(&g_hand.k, (uint64_t)(v), memory_order_relaxed)
static void rt_hand_line(XnRuntime *rt, uint64_t f3d) {
  static uint64_t was[9], last;
  uint64_t tx[TEX_SL_NSTATS], co[TEX_SL_COH_NSTATS], v[9], d[9];
  texSharedLinStats(rt->tex, tx, co);
  _Atomic uint64_t *const at[8] = {&g_hand.faults, &g_hand.fault_ns, &g_hand.by_hand, &g_hand.loads, &g_hand.stores, &g_hand.refused, &g_hand.timed, &g_hand.timed_ns};
  for (int i = 0; i < 8; i++) v[i] = atomic_load_explicit(at[i], memory_order_relaxed);
  v[8] = co[XN_COH_SL_NBR_WRITE_BYHAND];
  for (int i = 0; i < 9; i++) { d[i] = v[i] - was[i]; was[i] = v[i]; }
  const double n = f3d > last ? (double)(f3d - last) : 1.0;
  last = f3d;
  const double each = d[6] ? (double)d[7] / (double)d[6] : 0.0;
  fprintf(stderr, "[HAND] f3d=%llu frames=%.0f faults=%.1f fault_ms=%.3f faults_by_hand=%.1f loads=%.1f stores=%.1f refused=%.1f each_ns=%.0f hand_ms=%.3f next_to_linear=%.1f\n", (unsigned long long)f3d, n, (double)d[0] / n,
          (double)d[1] / n / 1e6, (double)d[2] / n, (double)d[3] / n, (double)d[4] / n, (double)d[5] / n, each, each * (double)(d[3] + d[4] + d[5]) / n / 1e6, (double)d[8] / n);
}
static void rt_maps_hold_exit(XnRuntime *rt);
static void rt_maps_epoch_report(XnRuntime *rt, const char *why);
static void rt_looks_report(const char *why);                          // xnative_looks.inc
static void rt_alarms_report(void) {
  static _Atomic int done;
  if (!atomic_exchange(&done, 1)) xnAlarmsPrint(stderr);
}
// [COM_PLACES], once: how full the table of the title's objects is, and how many command lists came and went.
static void rt_com_places_report(XnRuntime *rt, const char *why) {
  static _Atomic int done;
  if (!rt || atomic_exchange(&done, 1)) return;
  const int locked = os_unfair_lock_trylock(&rt->com_mu);   // an exit never waits here; without the lock the numbers may be one off
  const uint32_t used = rt->com_nentries, single = rt->com_free_count;
  const XnComLists l = rt->com_lists;
  if (locked) os_unfair_lock_unlock(&rt->com_mu);
  rt_log("[COM_PLACES] %s: used=%u of %u (%.1f%%), free again: %u single, %u list blocks of %u; lists made=%llu released=%llu", why, used,
         COM_MAX_ENTRIES, 100.0 * used / COM_MAX_ENTRIES, single, l.waiting, (unsigned)XN_COM_LIST_SLOTS, (unsigned long long)l.made,
         (unsigned long long)l.released);
}
static void rt_saves_finish(uint32_t ms);                              // xnative_xgr.inc
static void rt_gm_exit(void);                                          // behind xnative_gfxmenu.inc
static void rt_exit_drain(const char *why, uint32_t ms) {
  rt_saves_finish(ms < 5000u ? ms : 5000u);   // a save the game has handed over is written to its end
  rt_gm_exit();
  rt_end_activity();
  static _Atomic int fixed_reported;
  if (g_fixed_step && !atomic_exchange(&fixed_reported, 1)) {
    char seeds[400];
    hostFixedStepReport(seeds, sizeof seeds);
    rt_log("[FIXED_STEP] seed hits by return address:%s", seeds);
  }
  Exec *e = atomic_load_explicit(&g_exit_drain_exec, memory_order_acquire);
  execRbReport(e, why);        // [RB_SCOPED] totals, once (no-op without an exec)
  rt_maps_hold_exit(g_rt);     // no held unmap may stay behind the drain (sent unproven unless met)
  rt_maps_origin_report(why);  // [MAPS_ORIGIN] + [MEM_COMMIT_OSGPU], once
  rt_maps_epoch_report(g_rt, why);   // [MAPS_EPOCH], once
  rt_alarms_report();          // [ALARMS]: what went wrong without a word
  rt_com_places_report(g_rt, why);   // [COM_PLACES], once
  static _Atomic int title_reported;
  if (g_rt && !atomic_exchange(&title_reported, 1)) rt_title_report(g_rt, why);   // [TITLE]: what end-search found
  rt_looks_report(why);        // [LOOK_NO_MARKS]: what a look switch left out, once
  texLinEligReport(why);       // [LIN_ELIG_SUM] + [LIN_ELIG_VA], once (XNATIVE_RB_DIAG)
  rt_shared_lin_report(why);   // [SHARED_LIN], once
  xnProfReadbackSplitReport(why);   // [READBACK_SPLIT], once
  xnFltHistReport(why);
  xnRbDiagReport(why);
  xnAuditReport(why);
  gfxDiscardReport(why);            // [DISCARD], once
  if (g_rt) gfxOwnRowReport(g_rt->inner_gfx_dev, why);   // [OWN_ROW], with own rows on (XN_TEXMEM_OWN_ROWS)
  gfxRawExportReport(why);          // [RAW_EXPORT], once (only when a raw read was exported)
  if (!e) return;
  rt_log("[EXIT_DRAIN] %s: unblocking and draining the GPU queues before exit (gives up after %u ms without progress)", why, ms);
  (void)execUnblockAndDrain(e, (uint64_t)ms * 1000000ull);
}
// The exit-drain thread's work after a crash signal (on_host_crash only wakes it).
static int rt_exit_drain_crash(void *ctx) {
  (void)ctx;
  Exec *e = atomic_load_explicit(&g_exit_drain_exec, memory_order_acquire);
  // the run's readback / in-stream write-back totals survive a crash (each prints once; plain atomics and
  // stderr on this ordinary thread, before the bounded drain that may not return).
  execRbReport(e, "crash");
  rt_com_places_report(g_rt, "crash");   // waits for no lock
  rt_maps_origin_report("crash");
  xnProfReadbackSplitReport("crash");
  xnFltHistReport("crash");
  xnRbDiagReport("crash");
  texLinEligReport("crash");  // bounded lock wait
  rt_shared_lin_report("crash");
  xnAuditReport("crash");
  XnRuntime *rt = g_rt;  // Kid Mode totals survive a crash too (atomics; the kid_users ref as the thunks)
  if (rt) {
    atomic_fetch_add(&rt->kid_users, 1);
    KidMode *k = atomic_load(&rt->kid);
    if (k) kid_mode_log_stats(k);
    atomic_fetch_sub(&rt->kid_users, 1);
  }
  return e ? execUnblockAndDrain(e, (uint64_t)XN_EXIT_DRAIN_CRASH_MS * 1000000ull) : 1;
}
static void rt_exit_drain_atexit(void) { rt_exit_drain("exit", XN_EXIT_DRAIN_MS); }

// Host-memory wedge guard (include/xnative_memguard.h): end the run when the GPU has stopped finishing work while
// host memory is short, so the wedge cannot freeze the window server and the login session.
static const int kMemGuardQueueKey = 1;

// the forward-progress crumbs of the oldest unended ticket, the next one, and the newest committed (when
// different): which queue wait / event / encoder kind the stall sits behind.
static void rt_log_stall_crumbs(Exec *e, const ExecStallProbe *sp, const char *tag) {
  if (!e || !sp || sp->committed < sp->next) return;
  char cb[1536];
  const uint64_t ts[3] = {sp->next, sp->next + 1 <= sp->committed ? sp->next + 1 : 0,
                          sp->committed > sp->next + 1 ? sp->committed : 0};
  static const char *const which[3] = {"oldest", "next", "newest"};
  for (int i = 0; i < 3; i++) {
    if (!ts[i]) continue;
    if (execTicketCrumb(e, ts[i], cb, sizeof cb))
      rt_log("[HOST_MEM_GUARD %scrumb %s] ticket=%llu %s", tag, which[i], (unsigned long long)ts[i], cb);
  }
}
static _Atomic uint32_t g_stream_pressure_level = 0u;
static _Atomic int g_last_vm_pressure = 0;
enum { RT_VM_PRESSURE_CRITICAL = 4 };   // kern.memorystatus_vm_pressure_level: 1 normal, 2 warn, 4 critical
static int g_stream_gov_armed = 0;

static uint64_t vm_since(int ok, uint64_t now, uint64_t then) { return ok && now > then ? now - then : 0; }
// On threads of its own: the guard goes on at once, whatever the driver does. No Metal call.
typedef struct { char when[12]; uint64_t out, in; } GpuStatLog;
static void *gpu_stat_log(void *arg) {
  const GpuStatLog l = *(GpuStatLog *)arg;
  free(arg);
  XnGpuStat s;
  if (xnGpuStatRead(&s, 1000u))
    rt_log("[HOST_MEM_GUARD gpu %s] device=%lld%% renderer=%lld%% gpu_memory_in_use=%.2fGB allocated=%.2fGB driver_resets=%lld swapped_since_last_progress=%llu out, %llu in (pages)",
           l.when, (long long)s.device_pct, (long long)s.renderer_pct, (double)s.in_use_bytes / 1073741824.0, (double)s.alloc_bytes / 1073741824.0,
           (long long)s.resets, (unsigned long long)l.out, (unsigned long long)l.in);
  else
    rt_log("[HOST_MEM_GUARD gpu %s] the driver did not answer within 1 s; swapped_since_last_progress=%llu out, %llu in (pages)", l.when,
           (unsigned long long)l.out, (unsigned long long)l.in);
  return NULL;
}
static void rt_log_gpu_stat(const char *when, uint64_t out, uint64_t in) {
  GpuStatLog *l = calloc(1, sizeof *l);
  pthread_t t;
  if (!l) return;
  snprintf(l->when, sizeof l->when, "%s", when);
  l->out = out;
  l->in = in;
  if (pthread_create(&t, NULL, gpu_stat_log, l)) free(l); else pthread_detach(t);
}

// XNATIVE_STALL_LOOK=1 (exec_stall_look.inc): on a thread of its own as well, it asks the driver for counter values.
typedef struct { uint64_t ticket; char when[12]; } StallLook;
static void *stall_look(void *arg) {
  const StallLook l = *(StallLook *)arg;
  free(arg);
  execStallLook(l.ticket, l.when);
  return NULL;
}
static void rt_stall_look(uint64_t ticket, const char *when) {
  StallLook *l = calloc(1, sizeof *l);
  pthread_t t;
  if (!l) return;
  l->ticket = ticket;
  snprintf(l->when, sizeof l->when, "%s", when);
  if (pthread_create(&t, NULL, stall_look, l)) free(l); else pthread_detach(t);
}

// [GPU_STALL] (xnative_gpustall.h): every 50 ms one host_statistics64 and some atomic reads, on a queue of its own. It takes
// no lock of the ledger or the executor; nothing per ticket. The crumb and the queues' event values are read only for a line.
static void rt_stall_watch_tick(XnRuntime *rt) {
  static XnGpuStall g;
  static uint64_t said, noted_run;   // slow requests printed; the static request `noted` belongs to
  static char noted[2400];
  static XnLedgerResidWatch w;
  if (atomic_load_explicit(&rt->mem_guard_stopped, memory_order_acquire) || !rt->exec || !rt->mem) return;
  const int ledger_ok = xnLedgerResidWatch(memLedger(rt->mem), &w);   // before the sample: a request that has ended has one after it
  XnVmStats vm = {0};
  (void)xnMemGuardVmStats(&vm);
  XnGpuStallSample s = {.wired = vm.wired_bytes, .free = vm.free_bytes, .inactive = vm.inactive_bytes, .compressed = vm.compressor_bytes,
                        .swapins = vm.swapins, .swapouts = vm.swapouts};
  execProgressPeek(rt->exec, &s.committed, &s.ended);
  s.t_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  const XnGpuStallEvent ev = xnGpuStallStep(&g, &s);
  char line[1600], crumb[1536], queues[1024];
  const uint64_t run = w.running_since[XN_LEDGER_BUCKET_STATIC];
  if (run && run != noted_run && s.t_ns > run + 20000000ull) {   // the state while it runs; printed when it has ended
    noted_run = run;
    if (s.committed <= s.ended || !execTicketCrumb(rt->exec, s.ended + 1, crumb, sizeof crumb)) snprintf(crumb, sizeof crumb, "none");
    (void)execQueueProgress(rt->exec, queues, sizeof queues);
    snprintf(noted, sizeof noted, "%.0f ms into it: oldest=%llu %s queues: %s", (double)(s.t_ns - run) / 1e6, (unsigned long long)s.ended + 1, crumb, queues);
  }
  if (ev == XN_GS_STUCK) {
    (void)xnGpuStallStuckText(&g, &w, ledger_ok, line, sizeof line);
    rt_log("[GPU_STALL stuck] %s", line);
    if (!execTicketCrumb(rt->exec, g.stuck, crumb, sizeof crumb)) snprintf(crumb, sizeof crumb, "no crumb");
    (void)execQueueProgress(rt->exec, queues, sizeof queues);
    rt_log("[GPU_STALL stuck crumb] ticket=%llu %s queues: %s", (unsigned long long)g.stuck, crumb, queues);
    rt_stall_look(g.stuck, "stuck");
    rt_log_gpu_stat("stuck", s.swapouts - g.from.swapouts, s.swapins - g.from.swapins);
  } else if (ev == XN_GS_MOVED) {
    (void)xnGpuStallMovedText(&g, &w, ledger_ok, line, sizeof line);
    rt_log("[GPU_STALL moved] %s", line);
  }
  for (uint32_t bk = 0; bk < XN_LEDGER_BUCKET_COUNT; bk++) {
    if (!xnGpuStallRunning(&g, &w, bk)) continue;
    (void)xnGpuStallRunningText(&g, &w, ledger_ok, bk, line, sizeof line);
    rt_log("[GPU_STALL running] %s", line);
    if (bk == XN_LEDGER_BUCKET_STATIC && run == noted_run) rt_log("[GPU_STALL running state] %s", noted);
  }
  if (!ledger_ok) return;
  if (w.slow_total - said > XN_LEDGER_SLOW_RING) {
    rt_log("[GPU_STALL request] %llu slow requests not shown", (unsigned long long)(w.slow_total - said - XN_LEDGER_SLOW_RING));
    said = w.slow_total - XN_LEDGER_SLOW_RING;
  }
  for (; said < w.slow_total; said++) {
    const XnLedgerResidRec *r = &w.slow[said % XN_LEDGER_SLOW_RING];
    (void)xnGpuStallRequestText(&g, r, &w.quiet[said % XN_LEDGER_SLOW_RING], line, sizeof line);
    rt_log("[GPU_STALL request] %s", line);
    if (r->bucket == XN_LEDGER_BUCKET_STATIC && r->start_ns == noted_run) rt_log("[GPU_STALL request state] %s", noted);
  }
}
static void rt_start_stall_watch(XnRuntime *rt) {   // mem_guard_mu held; rt_stop_mem_guard ends it
  dispatch_queue_t q = dispatch_queue_create("xnative.stall_watch", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0));
  dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, q);
  dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, 0), XN_GPU_STALL_PERIOD_MS * NSEC_PER_MSEC, 5 * NSEC_PER_MSEC);
  dispatch_source_set_event_handler(timer, ^{ rt_stall_watch_tick(rt); });
  rt->stall_watch_q = (void *)CFBridgingRetain(q);
  rt->stall_watch_timer = (void *)CFBridgingRetain(timer);
  dispatch_resume(timer);
}

static void rt_start_mem_guard(XnRuntime *rt) {
  if (!rt) return;
  static XnMemGuard guard;
  static XnStreamGov stream_gov;
  const uint64_t phys = [NSProcessInfo processInfo].physicalMemory;
  const uint64_t rec_ws = rt->mtl_dev ? (uint64_t)[rt->mtl_dev recommendedMaxWorkingSetSize] : 0ull;
  // Serialize timer publication against concurrent rt_stop_mem_guard (e.g. signal handler).
  pthread_mutex_lock(&rt->mem_guard_mu);
  if (atomic_load_explicit(&rt->mem_guard_stopped, memory_order_acquire) ||
      atomic_load_explicit(&rt->stopping, memory_order_acquire) ||
      rt->mem_guard_timer != NULL) {
    pthread_mutex_unlock(&rt->mem_guard_mu);
    return;
  }
  dispatch_queue_t q = dispatch_queue_create("xnative.mem_guard", DISPATCH_QUEUE_SERIAL);
  dispatch_queue_set_specific(q, &kMemGuardQueueKey, (void *)&kMemGuardQueueKey, NULL);
  dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, q);
  dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, (int64_t)XN_MEMGUARD_PERIOD_MS * NSEC_PER_MSEC),
                            (uint64_t)XN_MEMGUARD_PERIOD_MS * NSEC_PER_MSEC, 25 * NSEC_PER_MSEC);
  rt->mem_guard_q = (void *)CFBridgingRetain(q);
  rt->mem_guard_timer = (void *)CFBridgingRetain(timer);
  // VM counters at the onset of a reported stall, for the recovered / trip deltas (timer queue only).
  static XnVmStats stall_vm0;
  static uint64_t stall_onset_ns;
  static int stall_vm0_ok;
  static uint64_t prog_swapouts, prog_swapins;   // when a ticket last ended: the start of a stall, if one follows
  rt_log_gpu_stat("start", 0, 0);   // the driver's reset count before this run
  dispatch_source_set_event_handler(timer, ^{
    if (atomic_load_explicit(&rt->mem_guard_stopped, memory_order_acquire) || guard.tripped || !rt->exec) return;
    // Publish pressure even when the host has no free pages.
    const int pressure = xnMemGuardVmPressureLevel();
    atomic_store_explicit(&g_last_vm_pressure, pressure, memory_order_relaxed);
    gfxPsoIdleSetMemPressure(pressure);
    // On Darwin free pages include speculative pages, and purgeable pages overlap the active and inactive counts.
    XnVmStats sg_vm = {0};
    const int sg_vm_ok = xnMemGuardVmStats(&sg_vm);
    const uint64_t host_free = sg_vm_ok ? sg_vm.free_bytes : 0ull;
    const uint64_t host_avail = sg_vm_ok ? (sg_vm.free_bytes + sg_vm.inactive_bytes) : 0ull;
    // Encode a genuinely-sampled 0 available bytes as 1 byte so downstream `host_avail == 0`
    // ("unknown") checks still trigger emergency guardrails when free + inactive hits 0.
    const uint64_t pub_avail = (sg_vm_ok && host_avail == 0ull) ? 1ull : host_avail;
    const uint64_t gpu = (uint64_t)[rt->mtl_dev currentAllocatedSize];
    const uint64_t committed = execCommitted(rt->exec), ended = execEnded(rt->exec);
    const ExecFaultCounts mg_fc = execFaultCounts(rt->exec);
    const int gpu_faulted = mg_fc.device_lost > 0 || execFirstFailedTicket(rt->exec) != 0;
    const uint64_t now_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (g_stream_gov_armed) {
      // Use non-overlapping reclaimable available RAM (free + inactive), system VM
      // compressor bytes, and process graphics-compressed bytes for governor decisions.
      const uint64_t comp_bytes = sg_vm_ok ? sg_vm.compressor_bytes : 0ull;
      XnFootprintSplit fs = {0};
      xnProfFootprintSplit(&fs);
      const uint64_t gfx_comp_bytes = (fs.ok && fs.has_gfx) ? fs.gfx_compressed : 0ull;
      const uint32_t prev_lvl = stream_gov.level;
      const uint32_t new_lvl = xnStreamGovStep(&stream_gov, now_ns, gpu, rec_ws, phys, pub_avail,
                                               comp_bytes, gfx_comp_bytes, pressure);
      if (new_lvl != prev_lvl) {
        atomic_store_explicit(&g_stream_pressure_level, new_lvl, memory_order_release);
        rt_log("[STREAM_GOV] level=%u->%u (mtl=%.2fGB host_avail=%.2fGB comp=%.2fGB gcomp=%.2fGB vm_p=%s)",
               prev_lvl, new_lvl, (double)gpu / 1073741824.0, (double)host_avail / 1073741824.0,
               (double)comp_bytes / 1073741824.0, (double)gfx_comp_bytes / 1073741824.0,
               xnMemGuardPressureName(pressure));
      }
    }
    const uint64_t prog_ns0 = guard.last_progress_ns, ended0 = guard.last_ended;
    // Pass UINT64_MAX when VM stats sampling failed so sampling errors never falsely trigger short_mem,
    // while genuine host_free == 0 (sg_vm_ok == 1) is delivered faithfully to xnMemGuardStep.
    const XnMemGuardEvent mev = xnMemGuardStep(&guard, now_ns, sg_vm_ok ? host_free : UINT64_MAX,
                                               gpu, phys, committed, ended, gpu_faulted);
    const uint64_t since_out = vm_since(sg_vm_ok, sg_vm.swapouts, prog_swapouts), since_in = vm_since(sg_vm_ok, sg_vm.swapins, prog_swapins);
    if (sg_vm_ok && guard.last_progress_ns == now_ns) { prog_swapouts = sg_vm.swapouts; prog_swapins = sg_vm.swapins; }
    if (mev == XN_MG_OK) return;
    rt_log_gpu_stat(mev == XN_MG_STALL ? "stall" : mev == XN_MG_RECOVERED ? "recovered" : "trip", since_out, since_in);
    const double gib = 1073741824.0;
    const XnVmStats vm = sg_vm;
    const int vm_ok = sg_vm_ok;
    const long long d_swapout = (vm_ok && stall_vm0_ok) ? (long long)vm.swapouts - (long long)stall_vm0.swapouts : 0;
    const double d_comp_mb = (vm_ok && stall_vm0_ok)
                                 ? ((double)vm.compressor_bytes - (double)stall_vm0.compressor_bytes) / 1048576.0 : 0.0;
    char qp[768];
    (void)execQueueProgress(rt->exec, qp, sizeof qp);
    if (mev == XN_MG_STALL) {
      stall_vm0 = vm;
      stall_vm0_ok = vm_ok;
      stall_onset_ns = prog_ns0;
      ExecStallProbe sp;
      execStallProbe(rt->exec, &sp);
      rt_log("[HOST_MEM_GUARD stall] no ticket ended for %.0f ms (ended=%llu committed=%llu) host free %.2f GB, %.2f GB "
             "Metal (physical %.0f GB) pressure=%s: logging only (fatal at %u ms)",
             now_ns > prog_ns0 ? (double)(now_ns - prog_ns0) / 1e6 : 0.0, (unsigned long long)ended,
             (unsigned long long)committed, (double)host_free / gib, (double)gpu / gib, (double)phys / gib,
             xnMemGuardPressureName(pressure), XN_MEMGUARD_FATAL_MS);
      rt_log("[HOST_MEM_GUARD stall vm] free=%.2fGB spec=%.2fGB inact=%.2fGB purge=%.2fGB ext=%.2fGB comp=%.2fGB "
             "pageins=%llu swapin=%llu swapout=%llu up_ms=%.1f last_end_up_ms=%.1f",
             (double)vm.free_bytes / gib, (double)vm.spec_bytes / gib, (double)vm.inactive_bytes / gib,
             (double)vm.purgeable_bytes / gib, (double)vm.external_bytes / gib, (double)vm.compressor_bytes / gib,
             (unsigned long long)vm.pageins, (unsigned long long)vm.swapins, (unsigned long long)vm.swapouts, now_ns / 1e6, prog_ns0 / 1e6);
      rt_log("[HOST_MEM_GUARD stall oldest] ticket=%llu state=%u failed=%u retire_hold=%llu%s queues: %s",
             (unsigned long long)sp.next, sp.next_state, sp.next_failed, (unsigned long long)sp.retire_hold,
             sp.locked ? "" : " (exec lock busy: racy read)", qp);
      rt_log_stall_crumbs(rt->exec, &sp, "stall ");
      return;
    }
    if (mev == XN_MG_RECOVERED) {
      rt_log("[HOST_MEM_GUARD recovered] after %.0f ms (+%llu tickets, recoveries=%u, pressure=%s, d_swapout=%+lld, "
             "d_comp=%+.1fMB)",
             now_ns > stall_onset_ns ? (double)(now_ns - stall_onset_ns) / 1e6 : 0.0,
             (unsigned long long)(ended >= ended0 ? ended - ended0 : 0), guard.recoveries, xnMemGuardPressureName(pressure),
             d_swapout, d_comp_mb);
      stall_vm0_ok = 0;
      return;
    }
    // XN_MG_TRIP
    dispatch_source_cancel(timer);
    rt_set_exit_code_if_zero(rt, XN_MEMGUARD_EXIT_CODE);
    int mg_rc = atomic_load_explicit(&rt->exit_code, memory_order_acquire);
    if (!mg_rc) mg_rc = XN_MEMGUARD_EXIT_CODE;
    rt_log("[HOST_MEM_GUARD] reason=%s: GPU finished no ticket for %.0f ms (ended=%llu committed=%llu) with host free "
           "%.2f GB and %.2f GB of Metal allocations (physical %.0f GB), pressure=%s, device_lost=%llu first_failed=%llu, "
           "d_swapout=%+lld d_comp=%+.1fMB since the stall report: stopping the run; exit %d",
           gpu_faulted ? "device_lost" : "gpu_stall_8s",
           now_ns > prog_ns0 ? (double)(now_ns - prog_ns0) / 1e6 : 0.0, (unsigned long long)ended,
           (unsigned long long)committed, (double)host_free / gib, (double)gpu / gib, (double)phys / gib,
           xnMemGuardPressureName(pressure), (unsigned long long)mg_fc.device_lost,
           (unsigned long long)execFirstFailedTicket(rt->exec), d_swapout, d_comp_mb, mg_rc);
    rt_log("[HOST_MEM_GUARD queues] %s", qp);
    {
      // Measure the stall from the last progress and sample memory when the guard trips.
      ExecStallProbe sp;
      execStallProbe(rt->exec, &sp);
      rt_log("[HOST_MEM_GUARD vm] stall_ms=%.0f free=%.2fGB spec=%.2fGB inact=%.2fGB purge=%.2fGB ext=%.2fGB comp=%.2fGB "
             "pageins=%llu swapin=%llu swapout=%llu",
             now_ns > prog_ns0 ? (double)(now_ns - prog_ns0) / 1e6 : 0.0,
             (double)vm.free_bytes / gib, (double)vm.spec_bytes / gib, (double)vm.inactive_bytes / gib,
             (double)vm.purgeable_bytes / gib, (double)vm.external_bytes / gib, (double)vm.compressor_bytes / gib,
             (unsigned long long)vm.pageins, (unsigned long long)vm.swapins, (unsigned long long)vm.swapouts);
      rt_log("[HOST_MEM_GUARD oldest] ticket=%llu state=%u failed=%u retire_hold=%llu ended=%llu committed=%llu%s",
             (unsigned long long)sp.next, sp.next_state, sp.next_failed, (unsigned long long)sp.retire_hold,
             (unsigned long long)sp.ended, (unsigned long long)sp.committed, sp.locked ? "" : " (exec lock busy: racy read)");
      rt_log_stall_crumbs(rt->exec, &sp, "");
      rt_stall_look(sp.next, "trip");   // the drain below gives it the time
    }
    atomic_store(&rt->stopping, 1);
    gfxFramePacerShutdown(&rt->pacer);
    rt_capture_v2_unblock_on_abort(rt);
    rt_capture_v2_wait_not_recording(rt, 1500u);
    int cap_incomp = rt_capture_v2_fence_publish_on_teardown(rt, "host-mem-guard");
    (void)rt_pso_refusal_flush_drain(rt, 1000u, 0);
    rt_guard_report(rt);
    const uint64_t wi_ended0 = execEnded(rt->exec), wi_t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    int idle = execWaitIdleNoFault(rt->exec, (uint64_t)XN_MEMGUARD_DRAIN_MS * 1000000ull);
    const uint64_t wi_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - wi_t0, wi_ended1 = execEnded(rt->exec);
    rt_log("[HOST_MEM_GUARD] in-flight GPU work %s after %.1f ms (ended %llu -> %llu, +%llu since trip ended=%llu); exiting",
           idle ? "drained" : "did not drain", (double)wi_ns / 1e6, (unsigned long long)wi_ended0,
           (unsigned long long)wi_ended1, (unsigned long long)(wi_ended1 >= ended ? wi_ended1 - ended : 0),
           (unsigned long long)ended);
    int final_mg_rc = atomic_load_explicit(&rt->exit_code, memory_order_acquire);
    if (!final_mg_rc) final_mg_rc = mg_rc ? mg_rc : (cap_incomp ? 1 : XN_MEMGUARD_EXIT_CODE);
    rt_input_tape_close(rt);
    rt_exit_drain("host-mem-guard", atomic_load(&g_clean_exit) ? XN_EXIT_DRAIN_MS : XN_EXIT_DRAIN_MEMGUARD_MS);
    fflush(stderr); fflush(stdout);
    _exit(final_mg_rc);
  });
  dispatch_resume(timer);
  rt_start_stall_watch(rt);
  pthread_mutex_unlock(&rt->mem_guard_mu);
}

static void rt_stop_mem_guard(XnRuntime *rt) {
  if (!rt) return;
  pthread_mutex_lock(&rt->mem_guard_mu);
  atomic_store_explicit(&rt->mem_guard_stopped, 1, memory_order_release);
  void *raw_timer = rt->mem_guard_timer;
  void *raw_q = rt->mem_guard_q;
  rt->mem_guard_timer = NULL;
  rt->mem_guard_q = NULL;
  void *raw_watch = rt->stall_watch_timer, *raw_watch_q = rt->stall_watch_q;
  rt->stall_watch_timer = rt->stall_watch_q = NULL;
  pthread_mutex_unlock(&rt->mem_guard_mu);
  if (raw_watch) dispatch_source_cancel((dispatch_source_t)CFBridgingRelease(raw_watch));
  if (raw_watch_q) dispatch_sync((dispatch_queue_t)CFBridgingRelease(raw_watch_q), ^{});   // it never calls back into this function
  if (raw_timer) {
    dispatch_source_t timer = (dispatch_source_t)CFBridgingRelease(raw_timer);
    dispatch_source_cancel(timer);
  }
  if (raw_q) {
    dispatch_queue_t q = (dispatch_queue_t)CFBridgingRelease(raw_q);
    // Avoid waiting on the current queue.
    if (dispatch_get_specific(&kMemGuardQueueKey) != (void *)&kMemGuardQueueKey) {
      dispatch_sync(q, ^{});
    }
  }
}

typedef struct {
  _Atomic int refs;
  void (*orig_fn)(void *);
  void *orig_ctx;
} XnPresentRef;

static void rt_present_ref_drop(void *v) {
  XnPresentRef *r = (XnPresentRef *)v;
  if (!r) return;
  if (atomic_fetch_sub_explicit(&r->refs, 1, memory_order_acq_rel) == 1) {
    if (r->orig_fn) r->orig_fn(r->orig_ctx);
    free(r);
  }
}

static void rt_on_pace_slot_gpu_done_ex(void *ctx, int err) {
  XnPaceSlotFence *pf = (XnPaceSlotFence *)ctx;
  if (!pf || !pf->rt) return;
  XnRuntime *rt = pf->rt;
  if (err) {
    uint64_t pseq = atomic_load_explicit(&pf->pending_seq, memory_order_acquire);
    if (pseq) gfxFramePacerFailPresent(&rt->pacer, pseq);
    return;
  }
  uint64_t done_seq = __atomic_load_n(&pf->cell, __ATOMIC_ACQUIRE);
  gfxFramePacerMarkGpuDone(&rt->pacer, done_seq);
}

// Drain before _exit if the idle wait times out, including at the stop frame and after capture.
static void rt_drain_and_detach_present_ex(XnRuntime *rt, int then_exit) {
  if (!rt) return;
  gfxPsoIdleCsHalt();   // no new idle boot-CS compile during teardown (a running one is never waited for)
  gfxFramePacerShutdown(&rt->pacer);
  rt_stop_mem_guard(rt);
  if (!rt->exec) return;
  // Reopen capture gate if GATED (never mid-RECORDING while execCaptureLiveBegin is walking queues).
  rt_capture_v2_unblock_on_abort(rt);
  if (rt->capture_v2_frame > 0ull &&
      atomic_load_explicit(&rt->capture_v2_phase, memory_order_acquire) != CAP_V2_PHASE_RECORDING) {
    execGate(rt->exec, 0);
  }
  // Drain already-accepted presents through t_present2 -> t_show2 -> rt_present_sink BEFORE detaching sink.
  int idle = execWaitIdleNoFault(rt->exec, 2000000000ull);
  if (!idle) {
    rt_log("WARN: rt_drain_and_detach_present timed out waiting 2s for exec idle; detaching present sink");
  }
  execSetPresentSink(rt->exec, NULL, NULL, NULL);
  execSetPresentPairSink(rt->exec, NULL, NULL);
  if (!idle && then_exit) rt_exit_drain("exec idle wait timed out", XN_EXIT_DRAIN_MS);
}
static void rt_drain_and_detach_present(XnRuntime *rt) { rt_drain_and_detach_present_ex(rt, 1); }

static void rt_destroy_thumb(XnRuntime *rt) {
  if (!rt) return;
  pthread_mutex_lock(&rt->thumb_life_mu);
  XnThumbCtx *th = atomic_exchange_explicit(&rt->thumb, NULL, memory_order_acq_rel);
  pthread_mutex_unlock(&rt->thumb_life_mu);
  if (th) xnThumbDestroy(th);
}

static void rt_present_size(void *ctx, uint32_t *out_w, uint32_t *out_h) {
  XnRuntime *rt = (XnRuntime *)ctx;
  if (out_w) *out_w = 0u;
  if (out_h) *out_h = 0u;
  if (!rt) return;
  pthread_mutex_lock(&rt->win_mu);
  if (rt->win) xnWindowBackingSize(rt->win, out_w, out_h);
  pthread_mutex_unlock(&rt->win_mu);
}

// Frame generation was switched: the game's frames wait for the window the way they do from the start. Both sinks ask, because after
// switching off (a menu, a restart picture) no pair may come any more.
static void rt_pacer_follow_frame_gen(XnRuntime *rt) {
  static _Atomic int decoupled = -1;
  const int fg = xnFrameGenOn();
  if (xnFgTurned(&decoupled, fg)) gfxFramePacerSetDecoupleHandoff(&rt->pacer, fg);
}

static void rt_present_pair_sink(void *ctx, void *interp_mtl_tex, void *real_mtl_tex,
                                 uint64_t frame_no, uint64_t real_frame_ns,
                                 void (*release_fn)(void *), void *release_ctx) {
  XnRuntime *rt = (XnRuntime *)ctx;
  if (!rt || !real_mtl_tex) {
    if (release_fn) release_fn(release_ctx);
    return;
  }
  XnThumbCtx *thumb = atomic_load_explicit(&rt->thumb, memory_order_acquire);
  GfxThumbFrameMeta meta;
  if (thumb) {
    memset(&meta, 0, sizeof meta);
    meta.frame_id = frame_no;
    rt_snapshot_window_stats(rt, NULL, &meta.displayed_frame_id, NULL, NULL);
    meta.has_tw = (uint32_t)rt_read_present_meta(rt, frame_no, &meta.ticket, &meta.draws, &meta.flags, &meta.tw);
    rt_collect_always_on_summary(rt, &meta.summary);
  }
  int handed_win = 0;
  int handed_thumb = 0;
  XnPresentRef *ref = NULL;
  rt_pacer_follow_frame_gen(rt);
  pthread_mutex_lock(&rt->win_mu);
  XnWindow *win = rt->win;
  if (win && thumb) {
    ref = (XnPresentRef *)malloc(sizeof *ref);
    if (!ref) {
      xnWindowPresentPairSink(win, interp_mtl_tex, real_mtl_tex, frame_no, real_frame_ns, release_fn, release_ctx);
      handed_win = 1;
    } else {
      atomic_init(&ref->refs, 2);
      ref->orig_fn = release_fn;
      ref->orig_ctx = release_ctx;
      xnWindowPresentPairSink(win, interp_mtl_tex, real_mtl_tex, frame_no, real_frame_ns, rt_present_ref_drop, ref);
      handed_win = 1;
      handed_thumb = 1;
    }
  } else if (win) {
    xnWindowPresentPairSink(win, interp_mtl_tex, real_mtl_tex, frame_no, real_frame_ns, release_fn, release_ctx);
    handed_win = 1;
  }
  pthread_mutex_unlock(&rt->win_mu);
  if (handed_win) {
    gfxFramePacerMarkPresented(&rt->pacer, frame_no);
    if (handed_thumb) xnThumbSubmitAsync(thumb, real_mtl_tex, &meta, rt_present_ref_drop, ref);
  } else if (thumb) {
    xnThumbSubmitAsync(thumb, real_mtl_tex, &meta, release_fn, release_ctx);
  } else {
    if (release_fn) release_fn(release_ctx);
  }
}

static void rt_present_sink(void *ctx, void *mtl_tex, uint64_t frame_no,
                            void (*release_fn)(void *), void *release_ctx) {
  rt_present_pair_sink(ctx, NULL, mtl_tex, frame_no, 0, release_fn, release_ctx);
}

static XnConfig g_xn_config;   // tentative: defined (initialized) below, with the env read

// cpu_aot thunks return with a guest RET. Replay the verified first PUSH
// below that return target, leaving the caller's return address in place.
static void sx_resume_push(XnRuntime *rt, uint64_t *g, uint64_t next, uint64_t saved) {
  uint64_t frame[] = {rt->title_base + next, saved};
  if (g[CPU_RSP] < sizeof frame ||
      hostWrite(m30GlueHostRt(rt->glue), g[CPU_RSP] - sizeof frame, frame, sizeof frame)) {
    rt_log("FATAL: Series X display thunk stack write failed");
    exit(1);
  }
  g[CPU_RSP] -= sizeof frame;
}

// At +1e0fb30 the guest builds its display descriptor from the graphics
// settings. Set the source fields before the mode lookup so later settings
// application (+22434a0) and post-FX sizing (+26192a0) agree with it.
static void dyn_sx_display(cpu_ctx *ctx, void *user) {
  XnRuntime *rt = user;
  uint64_t *g = cpu_ctx_gpr(ctx);
  HostRt *hrt = m30GlueHostRt(rt->glue);
  uint32_t scene[] = {rt->scale.display_w, rt->scale.display_h}, ui[] = {3840, 2160};
  uint8_t split = 1;
  uint64_t cfg = g[CPU_RCX];
  if (!cfg || cfg > UINT64_MAX - 0x20c ||
      hostWrite(hrt, cfg + 0x204, scene, sizeof scene) ||
      hostWrite(hrt, cfg + 0x1ec, ui, sizeof ui) ||
      hostWrite(hrt, cfg + 0x1e8, &split, sizeof split)) {
    rt_log("FATAL: Series X display settings write failed");
    exit(1);
  }
  rt_log("[SCALE] Series X display %ux%u + %ux%u UI", scene[0], scene[1], ui[0], ui[1]);
  sx_resume_push(rt, g, 0x1e0fb32, g[CPU_R15]);
}

// +247ad64 registers the slab allocator with R8 = {cursor, capacity}.
// Scope the override to this callback. Preserve the guest allocator, its
// 64 KiB rounding and both the overflow and unused-space checks.
static void dyn_sx_budget(cpu_ctx *ctx, void *user) {
  XnRuntime *rt = user;
  uint64_t *g = cpu_ctx_gpr(ctx);
  if (g[CPU_RDX] == rt->title_base + 0x56a2a60) {
    uint64_t size = (uint64_t)rt->sx_slab_mib << 20;
    uint64_t ret, desc[2];
    HostRt *hrt = m30GlueHostRt(rt->glue);
    if (hostRead(hrt, g[CPU_RSP], &ret, sizeof ret) || ret != rt->title_base + 0x247ad69 ||
        hostRead(hrt, g[CPU_R8], desc, sizeof desc) || desc[0] || desc[1] != 0x4000000 ||
        hostWrite(hrt, g[CPU_R8] + 8, &size, sizeof size)) {
      rt_log("FATAL: Series X backbuffer budget write failed");
      exit(1);
    }
    rt_log("[SCALE] backbuffer budget %llu MiB", (unsigned long long)(size >> 20));
  }
  sx_resume_push(rt, g, 0x5c8f991, g[CPU_RSI]);
}

static int scale_signature(XnRuntime *rt, uint32_t rva, const char *sig, size_t n) {
  uint8_t buf[64];
  return n <= sizeof buf && !hostRead(m30GlueHostRt(rt->glue), rt->title_base + rva, buf, n) &&
         !memcmp(buf, sig, n);
}

static int sx_install_display(XnRuntime *rt) {
  static const char mode[] = "\x41\x57\x41\x56\x56\x57\x55\x53\x48\x83\xec\x58\x48\x8b\x81\xf4\x01\x00\x00";
  static const char allocator[] = "\x56\x57\x53\x48\x83\xec\x20\x48\x89\xcf\x48\x8d\x0d\xe7\xff\x52\x01";
  static const char slab[] = "\xb8\x00\x00\x20\x05\xb9\x00\x00\x00\x04\x48\x8d\x15\x0a\x7d\x22\x03"
                             "\x49\x89\xf8\x48\x0f\x45\xc8\x48\x89\x4f\x08\x48\x89\xf1\xe8\x27\x4c\x81\x03";
  static const char fields[] = "\x8a\x87\xe8\x01\x00\x00\x88\x86\x3c\x01\x00\x00\xc4\xe3\x79\x04"
                               "\x87\xfc\x01\x00\x00\x4e\xc5\xf8\x11\x86\x14\x01\x00\x00";
  return scale_signature(rt, 0x1e0fb30, mode, sizeof mode - 1) &&
         scale_signature(rt, 0x1e0fb69, fields, sizeof fields - 1) &&
         scale_signature(rt, 0x5c8f990, allocator, sizeof allocator - 1) &&
         scale_signature(rt, 0x247ad45, slab, sizeof slab - 1) &&
         cpu_aot_add_thunk2(rt->aot, rt->title_base + 0x1e0fb30, dyn_sx_display, rt) == CPU_OK &&
         cpu_aot_add_thunk2(rt->aot, rt->title_base + 0x5c8f990, dyn_sx_budget, rt) == CPU_OK;
}

// Keep stream records longer so a turning camera can reuse assets within the game's pool budget.
static _Atomic uint64_t g_keep_calls, g_keep_held, g_keep_ended;
enum { STREAM_KEEP_MS = 4000 };
static uint64_t dyn_stream_expired(uint64_t rcx, uint64_t rdx, uint64_t r8, void *user, cpu_ctx *ctx) {
  (void)r8; (void)ctx;
  const uint32_t age = (uint16_t)rcx, timeout = (uint16_t)rdx;
  // Under memory pressure (the stream governor's level) the title's own rule applies again.
  uint32_t keep = timeout + (atomic_load_explicit(&g_stream_pressure_level, memory_order_relaxed) ? 0u : STREAM_KEEP_MS);
  if (keep > 0xffffu) keep = 0xffffu;   // the age saturates there
  if (keep < timeout) keep = timeout;
  const int end = age >= keep;
  const uint64_t n = atomic_fetch_add_explicit(&g_keep_calls, 1, memory_order_relaxed) + 1;
  if (end) atomic_fetch_add_explicit(&g_keep_ended, 1, memory_order_relaxed);
  else if (age >= timeout) atomic_fetch_add_explicit(&g_keep_held, 1, memory_order_relaxed);
  if (!(n & 0xfffffu)) {
    XnRuntime *rt = user;
    uint64_t used[2] = {0}, pool[1] = {0};
    (void)hostRead(m30GlueHostRt(rt->glue), rt->title_base + 0x98d26d0, used, sizeof used);
    (void)hostRead(m30GlueHostRt(rt->glue), rt->title_base + 0x9c3e060, pool, sizeof pool);
    rt_log("[STREAM_KEEP] checks=%llu past_timeout=%llu ended=%llu starved=%llx used=%llu MiB pool=%llu MiB",
           (unsigned long long)n, (unsigned long long)atomic_load_explicit(&g_keep_held, memory_order_relaxed),
           (unsigned long long)atomic_load_explicit(&g_keep_ended, memory_order_relaxed),
           (unsigned long long)used[0], (unsigned long long)(used[1] >> 20), (unsigned long long)(pool[0] >> 20));
  }
  return (uint64_t)end;
}
static void stream_keep_install(XnRuntime *rt) {
  static const char expired[] = "\x66\x39\xd1\x0f\x93\xc0\xc3";
  static const char call[] = "\x41\x0f\xb7\x4e\x14\x41\x0f\xb7\x56\x16\xe8\xec\x02\x00\x00\x84\xc0";
  if (!scale_signature(rt, 0x4e467d0, expired, sizeof expired - 1) ||
      !scale_signature(rt, 0x4e464d5, call, sizeof call - 1) ||
      cpu_aot_add_thunk_fast3(rt->aot, rt->title_base + 0x4e467d0, dyn_stream_expired, rt) != CPU_OK) {
    rt_log("[STREAM_KEEP] signature mismatch, not installed");
    return;
  }
  rt_log("[STREAM_KEEP] armed: +%u ms", (unsigned)STREAM_KEEP_MS);
}

static int rt_cpu_call(void *ctx, HostRt *hrt, uint64_t rip, const uint64_t *args, int nargs, uint64_t *ret);
#include "xnative_waketrace.inc"
#include "xnative_skip.inc"
#include "xnative_looks.inc"
#include "xnative_control.inc"
static bool rt_kid_switch(XnRuntime *rt, bool on, int audio);   // behind the decoders
static int rt_kid_start(XnRuntime *rt);
extern _Atomic int g_xn_audio_off;   // xnative_audio_macos.m
#include "xnative_gfxmenu.inc"
// The game ends, maybe with the menu still open: what the player chose there is kept, as when the menu closes (Kid Mode too). Never holds up the end for long.
static void rt_gm_exit(void) {
  for (int i = 0; i < 100; i++) {
    if (!pthread_mutex_trylock(&g_gm.mu)) { rt_gm_save(); pthread_mutex_unlock(&g_gm.mu); return; }
    usleep(1000);
  }
}
#include "xnative_hud.inc"
#include "xnative_title.inc"
#include "xnative_pool.inc"

// Mask the temporary string before +2a91fe0 copies it into the segments drawn on screen.
// Installed only on the exact exe (TimeDateStamp + SizeOfImage) with every prologue and call-site signature matching.
enum { KID_H1_RVA = 0x2a91fe0u, KID_H2_RVA = 0x27f7a70u, KID_TEXT_MAX = 8192u };
typedef struct {
  XnRuntime *rt;
  const char *name;
  uint32_t resume_rva;  // after the replayed first PUSH
  int find;             // --kid-find-text: log every line ([KID-FIND], 400 at most per hook)
  _Atomic uint32_t n;
} KidHook;
static KidHook g_kid_h1 = {.name = "H1", .resume_rva = KID_H1_RVA + 2};  // push r15 (2 B)
static KidHook g_kid_h2 = {.name = "H2", .resume_rva = KID_H2_RVA + 1};  // push rsi (1 B)

// Call before sx_resume_push: [rsp] is still the caller's return address.
static void kid_find_log(KidHook *hk, const uint64_t *g, const char *s, size_t n) {
  if (atomic_fetch_add(&hk->n, 1) >= 400) return;
  XnRuntime *rt = hk->rt;
  uint64_t ret = 0;
  hostRead(m30GlueHostRt(rt->glue), g[CPU_RSP], &ret, sizeof ret);
  char t[256];
  size_t m = n < sizeof t - 1 ? n : sizeof t - 1;
  for (size_t i = 0; i < m; i++) t[i] = (uint8_t)s[i] < 0x20 || s[i] == '"' ? '.' : s[i];
  t[m] = 0;
  rt_log("[KID-FIND] %s ret=+%llx len=%zu text=\"%s\"", hk->name, (unsigned long long)(ret - rt->title_base), n, t);
}

// H1: read the atString (16 B: b = byte[15]; b & 0x80: inline, data at +0, len b & 0x7f; else data = *(char **)+0,
// NULL = "", len = u16[+8]), mask it in place (same length), write back only when a word was masked. Every line counts
// toward the [KID hb] totals; a line with a masked word is an A2 (subtitle -> voice) event even if the write failed.
static void dyn_kid_h1(cpu_ctx *ctx, void *user) {
  KidHook *hk = user;
  XnRuntime *rt = hk->rt;
  uint64_t *g = cpu_ctx_gpr(ctx);
  HostRt *h = m30GlueHostRt(rt->glue);
  static _Thread_local char buf[KID_TEXT_MAX];
  uint64_t sv = g[CPU_RDX], p = 0;
  uint32_t n = 0;
  uint8_t hdr[16];
  if (sv && !hostRead(h, sv, hdr, sizeof hdr)) {
    if (hdr[15] & 0x80) { p = sv; n = hdr[15] & 0x7fu; if (n > 15) n = 0; }
    else { memcpy(&p, hdr, 8); n = (uint32_t)hdr[8] | (uint32_t)hdr[9] << 8; }
  }
  if (!hk->find && !atomic_load_explicit(&rt->kid, memory_order_relaxed)) { sx_resume_push(rt, g, hk->resume_rva, g[CPU_R15]); return; }   // off, but the menu can turn it on
  if (p && n && n <= KID_TEXT_MAX && !hostRead(h, p, buf, n)) {
    atomic_fetch_add(&rt->kid_users, 1);  // seq_cst against rt_kid_stop's store of NULL
    KidMode *k = atomic_load(&rt->kid);
    size_t masked = k ? kid_mode_mask_utf8_inplace(k, buf, n) : 0;
    if (k) kid_mode_text_line(k, masked);
    if (masked) {
      const int wrote = !hostWrite(h, p, buf, n);
      kid_mode_subtitle_event(k, clock_gettime_nsec_np(CLOCK_UPTIME_RAW), n);
      static _Atomic uint32_t nlog;  // per-line detail only; [KID hb] always has the running totals
      if (atomic_fetch_add(&nlog, 1) < 20)
        rt_log("[KID] masked %zu word(s) in a %u B line%s", masked, n, wrote ? "" : " (write-back FAILED)");
    }
    atomic_fetch_sub(&rt->kid_users, 1);
    if (hk->find) kid_find_log(hk, g, buf, n);
  } else if (hk->find) {
    kid_find_log(hk, g, "", 0);
  }
  sx_resume_push(rt, g, hk->resume_rva, g[CPU_R15]);
}

// H2 (--kid-find-text only): sprintf(buf, "~HC_0x%08x~%s:~s~ %s", colour, name, msg); msg is the 5th argument.
static void dyn_kid_h2(cpu_ctx *ctx, void *user) {
  KidHook *hk = user;
  XnRuntime *rt = hk->rt;
  uint64_t *g = cpu_ctx_gpr(ctx);
  HostRt *h = m30GlueHostRt(rt->glue);
  char t[256];
  size_t n = 0;
  uint64_t m = 0;
  if (g[CPU_RSP] <= UINT64_MAX - 0x30 && !hostRead(h, g[CPU_RSP] + 0x28, &m, sizeof m) && m) {
    for (; n < sizeof t - 1 && !hostRead(h, m + n, &t[n], 1) && t[n]; n++) {}  // diagnostic: byte reads are fine
  }
  kid_find_log(hk, g, t, n);
  sx_resume_push(rt, g, hk->resume_rva, g[CPU_RSI]);
}

// After the title is loaded: H1 when Kid Mode or --kid-find-text is on, H2 with --kid-find-text. A different exe or a
// signature mismatch leaves the text alone (one log line); Kid Mode's audio is exe-agnostic and stays on.
static void kid_install_text_hooks(XnRuntime *rt, const OsModule *title) {
  const int kid = atomic_load(&rt->kid) != NULL, find = g_xn_config.kid_find_text;
  if (!kid && !find && !g_gm.on) return;   // the menu can turn Kid Mode on later
  // +2a91fe0: push r15/r14/r13/r12/rsi/rdi/rbp/rbx; sub rsp, 0x98. Call site +2a90da6: the +2a91eb0 and +2a91fe0
  // calls with rcx = rsi (element), rdx = rbx (&s).
  static const char h1[] = "\x41\x57\x41\x56\x41\x55\x41\x54\x56\x57\x55\x53\x48\x81\xec\x98";
  static const char h1_call[] = "\x48\x89\xf1\x48\x89\xda\xe8\xff\x10\x00\x00\x48\x89\xf1\x48\x89\xda\xe8\x24\x12\x00\x00";
  static const char h2[] = "\x56\x48\x83\xec\x30\x48\x8d\x44\x24\x50\xba\x00\x18\x00\x00\x48";
  if (title->img.timestamp != 0x6af783d4u || title->img.image_size != 0xb06d000u) {
    rt_log("[KID] text hooks disabled: image mismatch (ts=%08x size=%x)", title->img.timestamp, title->img.image_size);
    return;
  }
  if (!scale_signature(rt, KID_H1_RVA, h1, sizeof h1 - 1) || !scale_signature(rt, 0x2a90da6, h1_call, sizeof h1_call - 1)) {
    rt_log("[KID] text hooks disabled: H1 signature mismatch (ts=%08x)", title->img.timestamp);
    return;
  }
  g_kid_h1.rt = g_kid_h2.rt = rt;
  g_kid_h1.find = g_kid_h2.find = find;
  if (cpu_aot_add_thunk2(rt->aot, rt->title_base + KID_H1_RVA, dyn_kid_h1, &g_kid_h1) != CPU_OK) {
    rt_log("[KID] text hooks disabled: H1 thunk registration failed");
    return;
  }
  int h2_on = 0;
  if (find) {
    if (!scale_signature(rt, KID_H2_RVA, h2, sizeof h2 - 1)) rt_log("[KID] H2 (chat) signature mismatch: not hooked");
    else h2_on = cpu_aot_add_thunk2(rt->aot, rt->title_base + KID_H2_RVA, dyn_kid_h2, &g_kid_h2) == CPU_OK;
  }
  rt_log("[KID] text hooks armed: H1 +%x (%s)%s", KID_H1_RVA, kid ? (find ? "mask + find-text log" : "mask") : find ? "find-text log" : "for the menu's Kid Mode",
         h2_on ? ", H2 +27f7a70 (find-text log)" : "");
}

// Skip deblocking a null framebuffer in BinkClose so a fault cannot leave the movie lock held and block the phone.
// Installed only on the exact DLL (TimeDateStamp) with the exact 12-byte prologue; no guest byte is patched.
enum { BINK_DEBLOCK_RVA = 0xf550u, BINK_DEBLOCK_RESUME_RVA = 0xf55cu, BINK_TIMESTAMP = 0x63e342e6u };
static _Atomic uint32_t g_bink_guard_hits;

static void dyn_bink_deblock_null_guard(cpu_ctx *ctx, void *user) {
  XnRuntime *rt = user;
  uint64_t *g = cpu_ctx_gpr(ctx);
  HostRt *hrt = m30GlueHostRt(rt->glue);
  if (g[CPU_RCX] == 0) {
    uint32_t n = atomic_fetch_add_explicit(&g_bink_guard_hits, 1u, memory_order_relaxed) + 1u;
    if (n <= 8u) {
      uint64_t ret = 0;
      (void)hostRead(hrt, g[CPU_RSP], &ret, sizeof ret);
      uint32_t flags = 0, f44 = 0, f4c = 0, f130 = 0, f134 = 0;
      uint64_t fb = 0, gpu = 0, f6b0 = 0;
      const uint64_t bk = g[CPU_RBX];
      if (bk >= 0x10000 && bk <= UINT64_MAX - 0x6b8) {
        (void)hostRead(hrt, bk + 0x20, &flags, sizeof flags);
        (void)hostRead(hrt, bk + 0x44, &f44, sizeof f44);
        (void)hostRead(hrt, bk + 0x4c, &f4c, sizeof f4c);
        (void)hostRead(hrt, bk + 0xb0, &fb, sizeof fb);
        (void)hostRead(hrt, bk + 0x130, &f130, sizeof f130);
        (void)hostRead(hrt, bk + 0x134, &f134, sizeof f134);
        (void)hostRead(hrt, bk + 0x1c0, &gpu, sizeof gpu);
        (void)hostRead(hrt, bk + 0x6b0, &f6b0, sizeof f6b0);
      }
      rt_log("[BINK_GUARD] skipped NULL-fb CPU deblock (#%u) ret=+0x%llx bink=0x%llx flags=%08x f44=%u f4c=%u fb=%llx "
             "f130=%u/%u gpu=%llx f6b0=%llx",
             n, (unsigned long long)(ret >= rt->bink_base ? ret - rt->bink_base : ret), (unsigned long long)bk, flags,
             f44, f4c, (unsigned long long)fb, f130, f134, (unsigned long long)gpu, (unsigned long long)f6b0);
    }
    g[CPU_RAX] = 0;
    return;   // the thunk's guest RET pops the caller's return address: back in the caller with rax = 0
  }
  // Normal deblock: replay the verified prologue (mov rax, rsp; mov [rax+0x10], rdx; mov [rax+8], rcx; push rdi),
  // then resume at +0xf55c via a frame the thunk's RET pops, as sx_resume_push does.
  const uint64_t rax = g[CPU_RSP];
  g[CPU_RAX] = rax;
  uint64_t resume_frame[2] = {rt->bink_base + BINK_DEBLOCK_RESUME_RVA, g[CPU_RDI]};
  if (rax < 16 || rax > UINT64_MAX - 0x18 ||
      hostWrite(hrt, rax + 0x08, &g[CPU_RCX], 8) ||
      hostWrite(hrt, rax + 0x10, &g[CPU_RDX], 8) ||
      hostWrite(hrt, rax - 16, resume_frame, sizeof resume_frame)) {
    rt_log("FATAL: BINK_GUARD prologue replay failed");
    exit(1);
  }
  g[CPU_RSP] = rax - 16;
}

static void bink_install_null_fb_guard(XnRuntime *rt, const OsModule *bink) {
  if (!rt || !bink || !rt->aot) return;
  static const uint8_t prologue[12] = {0x48, 0x8b, 0xc4, 0x48, 0x89, 0x50, 0x10, 0x48, 0x89, 0x48, 0x08, 0x57};
  uint8_t buf[sizeof prologue];
  if (bink->img.timestamp != BINK_TIMESTAMP ||
      hostRead(m30GlueHostRt(rt->glue), bink->base + BINK_DEBLOCK_RVA, buf, sizeof buf) ||
      memcmp(buf, prologue, sizeof prologue) != 0) {
    rt_log("[BINK_GUARD] signature mismatch (ts=%08x), skipped", bink->img.timestamp);
    return;
  }
  rt->bink_base = bink->base;
  if (cpu_aot_add_thunk2(rt->aot, bink->base + BINK_DEBLOCK_RVA, dyn_bink_deblock_null_guard, rt) != CPU_OK) {
    rt->bink_base = 0;
    rt_log("[BINK_GUARD] thunk registration failed, skipped");
    return;
  }
  rt_log("[BINK_GUARD] armed at Bink2Scarlett.dll+0x%x", BINK_DEBLOCK_RVA);
}

static void rt_kid_log(void *ctx, const char *line) { (void)ctx; rt_log("%s", line); }

// g_kid_mu: turning it on and off, and the making of a decoder, which takes it along. NULL only when out of memory.
static pthread_mutex_t g_kid_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_kid_over;   // the game ends: nobody turns it on again
static KidMode *rt_kid_make(void) {
  static const char *const amode[] = {"off", "bleep", "mute"};
  char words[1024] = "", bleeps[1024] = "";
  xnRepoPath(words, sizeof words, "data/config/kidmode/words.txt");
  xnRepoPath(bleeps, sizeof bleeps, "data/config/kidmode/audio_bleeps.bin");
  KidConfig kc;
  kid_config_init(&kc);
  kc.audio = g_xn_config.kid_audio;
  kc.words_path = words[0] && access(words, R_OK) == 0 ? words : "";       // absent: the built-in list
  kc.bleeps_path = bleeps[0] ? bleeps : NULL;  // absent: A2 (subtitle) only; kid_mode logs the path + how to build it
  kc.capture_dir = g_xn_config.kid_capture[0] ? g_xn_config.kid_capture : NULL;
  kc.capture_max_gb = g_xn_config.kid_capture_max_gb;
  kc.audio_diag = g_xn_config.kid_audio_diag;
  kc.mix_delay_ms = g_xn_config.kid_audio_delay_ms;
  kc.mix_pre_ms = g_xn_config.kid_audio_pre_ms;
  kc.log = rt_kid_log;
  KidMode *k = kid_mode_create(&kc);
  if (!k) return NULL;
  KidStats st;
  kid_mode_stats(k, &st);
  rt_log("[KID] on: audio=%s words=%s A1=%u entries%s capture=%s mix_delay_ms=%u mix_pre_ms=%u",
         amode[kc.audio < 0 || kc.audio > 2 ? 1 : kc.audio], kc.words_path[0] ? kc.words_path : "built-in",
         st.a1_entries, st.a1_entries ? "" : " (A2 subtitle fallback only)", kc.capture_dir ? kc.capture_dir : "off",
         st.mix_delay_ms, kc.mix_pre_ms < st.mix_delay_ms ? kc.mix_pre_ms : st.mix_delay_ms);
  return k;
}
// Once, before the title loads. Returns -1 only when Kid Mode was asked for and cannot run (out of memory): a child
// safety switch fails closed.
static int rt_kid_start(XnRuntime *rt) {
  if (!g_xn_config.kid_mode || atomic_load(&rt->kid)) return 0;
  KidMode *k = rt_kid_make();
  if (!k) { rt_log("FATAL: [KID] Kid Mode could not start (out of memory)"); return -1; }
  atomic_store(&rt->kid, k);
  return 0;
}

// When enabled, the Series X upscaler uses FSR so the game can request frame generation.
static void dyn_upscaler_picker_fsr(cpu_ctx *ctx, void *user) {
  XnRuntime *rt = (XnRuntime *)user;
  HostRt *hrt = m30GlueHostRt(rt->glue);
  uint64_t *g = cpu_ctx_gpr(ctx);
  if (rt->title_base) {
    uint32_t avail = 0u;
    uint64_t avail_va = rt->title_base + 0x7b9846cull;
    if (hostRead(hrt, avail_va, &avail, 4) == 0 && (avail & 0x40u) == 0u) {
      avail |= 0x60u;
      (void)hostWrite(hrt, avail_va, &avail, 4);
    }
  }
  static _Atomic uint32_t pick_log = 0;
  if (atomic_fetch_add(&pick_log, 1) == 0) {
    rt_log("[SCALE] Series X upscaler picker override -> FSR/MetalFX (kind 7)");
  }
  g[CPU_RAX] = 7ull;
}

// Opt-in lower internal resolution override (--render-scale / --perf-mode, strictly OFF by default).
// Intercepts frame_upscaler_fsr_render_size(fsr, *out_w, *out_h, disp_w, disp_h) -> int32_t
// via cpu_aot thunk without modifying guest code bytes; only armed if entry signature matches.
static void dyn_fsr_render_size_override(cpu_ctx *ctx, void *user) {
  XnRuntime *rt = (XnRuntime *)user;
  HostRt *hrt = m30GlueHostRt(rt->glue);
  uint64_t *g = cpu_ctx_gpr(ctx);
  uint64_t fsr_va = g[CPU_RCX];
  uint64_t w_va = g[CPU_RDX];
  uint64_t h_va = g[CPU_R8];
  uint32_t disp_w = (uint32_t)g[CPU_R9];
  uint32_t disp_h = 0u;
  if (g[CPU_RSP] <= UINT64_MAX - 0x28ull) {
    (void)hostRead(hrt, g[CPU_RSP] + 0x28ull, &disp_h, 4);
  }
  if (disp_w < 64u || disp_w > 8192u) disp_w = (g_xn_config.console_mode == 0x64u) ? 3840u : 1920u;
  if (disp_h < 64u || disp_h > 8192u) disp_h = (g_xn_config.console_mode == 0x64u) ? 2160u : 1080u;
  uint32_t rw = disp_w, rh = disp_h;
  if (rt->scale.render_scale_set) {
    xnScaleRenderDims(&rt->scale, disp_w, disp_h, &rw, &rh);
  } else {
    rw = xnScaleRoundDim(disp_w, 2.0f / 3.0f, XN_SCALE_ALIGN);
    rh = xnScaleRoundDim(disp_h, 2.0f / 3.0f, XN_SCALE_ALIGN);
  }
  if (fsr_va) {
    uint32_t qm = 1u;
    (void)hostWrite(hrt, fsr_va + 0x90ull, &qm, 4);
  }
  atomic_store_explicit(&g_hud.render_wh, (uint64_t)rw << 32 | rh, memory_order_relaxed);
  atomic_store_explicit(&g_hud.display_wh, (uint64_t)disp_w << 32 | disp_h, memory_order_relaxed);
  int32_t rw_i = (int32_t)rw, rh_i = (int32_t)rh;
  if (w_va) hostWrite(hrt, w_va, &rw_i, 4);
  if (h_va) hostWrite(hrt, h_va, &rh_i, 4);
  static _Atomic uint32_t rs_log = 0;
  if (atomic_fetch_add(&rs_log, 1) < 4) {
    rt_log("[SCALE] render-size override: %ux%u -> %ux%u (scale=%.3f)",
           disp_w, disp_h, rw, rh,
           rt->scale.render_scale_set ? rt->scale.render_scale : (2.0f / 3.0f));
  }
  g[CPU_RAX] = (uint64_t)(uint32_t)rh_i;
}

// Closed-loop stream-pool memory governor hook on `tex_stream_band_from_thresholds` (+0x4F50520).
// Windows x64 leaf ABI: d2 in XMM0 (float), thresholds in RDX (const float*), n in R8D (uint32_t),
// scale in XMM3 (float); returns streaming band (0..3, 3 = finest) in RAX.
// cpu_aot_add_thunk2() pops the guest return address on exit automatically.
static void dyn_tex_stream_band_gov(cpu_ctx *ctx, void *user) {
  XnRuntime *rt = (XnRuntime *)user;
  HostRt *hrt = m30GlueHostRt(rt->glue);
  uint64_t *g = cpu_ctx_gpr(ctx);
  const uint8_t *xmm = (const uint8_t *)cpu_ctx_xmm(ctx);
  float d2 = 0.0f, scale = 0.0f;
  memcpy(&d2, xmm, sizeof(float));
  memcpy(&scale, xmm + 3u * 16u, sizeof(float));
  uint64_t thr_va = g[CPU_RDX];
  uint32_t n = (uint32_t)g[CPU_R8];
  if (n > XN_STREAM_GOV_MAX_THRESHOLDS) n = XN_STREAM_GOV_MAX_THRESHOLDS;
  float thr[XN_STREAM_GOV_MAX_THRESHOLDS];
  if (n > 0u && (!thr_va || hostRead(hrt, thr_va, thr, (size_t)n * sizeof(float)) != 0)) {
    n = 0u;
  }
  const uint32_t base_band = xnStreamGovBaseBand(d2, thr, n, scale);
  const uint32_t lvl = atomic_load_explicit(&g_stream_pressure_level, memory_order_acquire);
  g[CPU_RAX] = (uint64_t)xnStreamGovApplyDrop(base_band, lvl);
}

static void on_exec_fault(void *ctx, const char *name, const char *detail) {
  XnRuntime *rt = (XnRuntime *)ctx;
  if (rt) {
    atomic_fetch_add_explicit(&rt->stat_exec_faults, 1u, memory_order_relaxed);
    // Only a lost device stops the executor and frame pacer.
    if (!rt->exec || execIsDead(rt->exec)) {
      gfxFramePacerShutdown(&rt->pacer);
      rt_capture_v2_unblock_on_abort(rt);
    }
  }
  rt_log("EXEC FAULT [%s]: %s", name ? name : "?", detail ? detail : "?");
}
static void on_gfx_fault(void *ctx, const char *name, const char *detail) {
  (void)ctx;
  rt_log("GFX FAULT [%s]: %s", name ? name : "?", detail ? detail : "?");
}
static void on_exec_ended(void *ctx, uint64_t ticket, int failed) {
  XnRuntime *rt = (XnRuntime *)ctx;
  // a ticket refused by the exit drain's gate never reached the GPU: counted apart, not as a failed ticket.
  if (rt && failed == EXEC_ENDED_EXIT_SKIPPED) atomic_fetch_add_explicit(&rt->stat_exec_exit_skipped, 1u, memory_order_relaxed);
  else if (rt && failed) atomic_fetch_add_explicit(&rt->stat_exec_failed_tickets, 1u, memory_order_relaxed);
  uint64_t cur = atomic_load_explicit(&rt->last_ended_ticket, memory_order_relaxed);
  while (ticket > cur &&
         !atomic_compare_exchange_weak_explicit(&rt->last_ended_ticket, &cur, ticket,
                                                memory_order_release, memory_order_relaxed)) {}
  ID3D12Device2 *dev = atomic_load_explicit(&rt->inner_gfx_dev, memory_order_acquire);
  if (dev) gfxEnded(dev, ticket, failed);
}
// VA map-fence preventing AB-BA deadlock between map_run -> texMapped -> wait_turn
// and current()/touch() -> slot.busy -> MAINT 16 / execProducerWait.
static int on_mem_map_acquire(void *ctx, uint64_t fence_id, const ExecMap *maps, uint32_t nmaps) {
  XnRuntime *rt = (XnRuntime *)ctx;
  if (!rt->tex || !maps || !nmaps) return 1;
  TexMapRange rstack[256];
  TexMapRange *rv = nmaps <= 256u ? rstack : malloc((size_t)nmaps * sizeof *rv);
  if (!rv) return 1;
  for (uint32_t i = 0; i < nmaps; i++) rv[i] = (TexMapRange){.va = maps[i].va, .pages = maps[i].pages, .pad = 0};
  const int ok = texMapAcquire(rt->tex, fence_id, rv, nmaps);
  if (rv != rstack) free(rv);
  return ok;
}
static void on_mem_map_release(void *ctx, uint64_t fence_id) {
  XnRuntime *rt = (XnRuntime *)ctx;
  if (!rt->tex) return;
  texMapRelease(rt->tex, fence_id);
}
// exec, before staging a run of page edits: the export jobs of PrivateTwin parts whose newest
// bytes are only on the GPU, encoded in a ticket committed before the edits (texRemapExport).
static uint32_t on_mem_premap(void *ctx, uint64_t va, const uint32_t *pages, uint32_t n,
                              GpuConvertJob *jobs, uint32_t max) {
  XnRuntime *rt = (XnRuntime *)ctx;
  if (!rt->tex) return 0;
  return texRemapExport(rt->tex, va, pages, n, jobs, max);
}
static uint32_t on_mem_mapped(void *ctx, uint64_t va, const uint32_t *pages, uint32_t n,
                              GpuConvertJob *jobs, uint32_t max) {
  XnRuntime *rt = (XnRuntime *)ctx;
  if (!rt->tex) return 0;
  uint32_t mine = 0;
  if (rt->tm) {   // the read-only textures' jobs first, then the writable ones' in what is left of the buffer
    mine = xnTmGameMapped(rt->tm, va, pages, n, jobs, max);
    if (mine > max) return mine;
  }
  const uint32_t nj = texMapped(rt->tex, va, pages, n, jobs + mine, max - mine);
  texConvNote(rt->tex, TEX_CONV_MAP, jobs + mine, nj < max - mine ? nj : max - mine);
  if (rt->tm && nj <= max - mine) xnTmGameMappedDone(rt->tm);
  return mine + nj;
}
// XN_TEXMEM_MAPS: one word for all page edits of a run, ahead of their on_mem_mapped calls.
_Static_assert(sizeof(ExecEdit) == sizeof(XnTmEdit) && offsetof(ExecEdit, n) == offsetof(XnTmEdit, n), "ExecEdit is XnTmEdit");
_Static_assert(sizeof(ExecEdit) == sizeof(TexEdit) && offsetof(ExecEdit, n) == offsetof(TexEdit, n), "ExecEdit is TexEdit");
static void on_mem_mapped_run(void *ctx, const ExecEdit *e, uint32_t n) {
  XnRuntime *rt = (XnRuntime *)ctx;
  if (!rt->tex) return;
  if (rt->tm) xnTmGameMappedRun(rt->tm, (const XnTmEdit *)e, n);
  texMappedRun(rt->tex, (const TexEdit *)e, n);
}
static void on_edit_queued(void *ctx, uint64_t va, const uint32_t *pages, uint32_t n) {
  XnRuntime *rt = (XnRuntime *)ctx;
  if (rt->tm) xnTmGameEditQueued(rt->tm, va, pages, n);
}
static int on_tex_demat(void *ctx, uint32_t exec_handle, int flags) {
  XnRuntime *rt = (XnRuntime *)ctx;
  if (!rt || !rt->exec || !exec_handle) return 0;
  return execTextureDematerializeEx(rt->exec, exec_handle, (uint32_t)flags);
}
// The owner of the read-only textures. Nothing else gives their storage back, so there is no run without it: 0 ends the start.
static int rt_texmem_start(XnRuntime *rt) {
  rt->tm = xnTmGameCreate(rt->mem, rt->tex, rt->exec, 262144u);
  if (!rt->tm) { rt_log("[RED] texmem: the texture memory did not start"); return 0; }
  g_xn_tm_direct_on = g_xn_config.tm_direct;
  const int shared = xnTmGameShare(rt->tm);
  if (shared == 1) rt_log("[RED] texmem: no memory to follow the needed levels: large textures have ALL their levels, which takes far more memory");
  if (!shared) rt_log("[RED] texmem: no shared heaps: every texture has ALL its levels, in storage of its own, which takes far more memory");
  rt_log("[TEXMEM] on: mode=%s frees=1 ownrow=%d parts=0x%x", shared ? "shared" : "new", (g_xn_config.texmem_parts & XN_TEXMEM_OWN_ROWS) != 0, g_xn_config.texmem_parts);   // tools/texmem/tm_gate.py reads it, also from older runs
  g_xn_tm_again = g_xn_stall_on;
  rt_log("[TM_AGAIN] source=%s", g_xn_tm_again ? "on" : "off");
  XnVmStats vm = {0};
  if (xnMemGuardVmStats(&vm))
    rt_log("[TEXMEM] start, MiB: compressed=%.1f free=%.1f inactive=%.1f swapped_out_pages=%llu", (double)vm.compressor_bytes / 1048576.0,
           (double)vm.free_bytes / 1048576.0, (double)vm.inactive_bytes / 1048576.0, (unsigned long long)vm.swapouts);
  return 1;
}
// Bytes converted again although the game's data had not changed: MiB since the start, and as *_pf for each 3D frame since the
// line before. No byte is in two of same, in_place and moved; one of unknown origin can be in `same` as well.
//   same      a copy that came back over the same pages at the same versions (counted by the owner)
//   in_place  read from the same place in the same file again, to the same address
//   moved     the same, to another address
//   unknown   not known where the bytes came from (the two limits in xn_tm_again.h)
//   unwatched parts whose writes the owner could not see. n/a: it has no such state, a protection that fails ends the process.
// writable: all bytes the store of the writable textures converts (tex.h; with read-only ones that joined a target).
// lower = same + in_place + moved; upper = lower + unknown, at most conv. What is not measured is n/a, never 0.
// forgotten: bytes of ended records that `same` would miss if they came back. parts, spent_ms: how much the counter behind
// moved, in_place and unknown judged (it runs while g_xn_tm_again), and what it cost on all threads together.
static void rt_texmem_again(XnRuntime *rt, uint64_t f3d) {
  enum { CONV, SAME, IN_PLACE, MOVED, UNKNOWN, WRITABLE, LOWER, UPPER, N };
  static const char *const name[N] = {"conv", "same", "in_place", "moved", "unknown", "writable", "lower", "upper"};
  static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
  static double last[N];
  static uint64_t last_f3d;
  XnTmStats s = {0};
  XnTmAgain a = {0};
  TexConvStats w;
  xnTmStatsGet(xnTmGameOwner(rt->tm), &s);
  xnTmAgainGet(&a);
  texConvStats(rt->tex, &w);
  uint64_t old = 0;
  for (int i = 0; i < TEX_CONV_NSRC; i++) old += w.bytes[i];
  const uint64_t lower = s.refilled + a.in_place + a.moved;
  const uint64_t v[N] = {s.converted, s.refilled, a.in_place, a.moved, a.unknown, old, lower, lower + a.unknown < s.converted ? lower + a.unknown : s.converted};
  char l[1024];
  size_t n = (size_t)snprintf(l, sizeof l, "[TM_AGAIN] f3d=%llu source=%s", (unsigned long long)f3d, g_xn_tm_again ? "on" : "off");
  pthread_mutex_lock(&mu);
  for (int pf = 0; pf < 2; pf++) {
    const double frames = pf ? (double)(f3d - last_f3d) : 1;
    for (int i = 0; i < N && n < sizeof l; i++) {
      const double mib = (double)v[i] / (1 << 20), x = pf ? (mib - last[i]) / frames : mib;
      const int known = (g_xn_tm_again || i == CONV || i == SAME || i == WRITABLE) && (!pf || f3d > last_f3d);
      n += (size_t)(known ? snprintf(l + n, sizeof l - n, " %s%s=%.2f", name[i], pf ? "_pf" : "", x)
                          : snprintf(l + n, sizeof l - n, " %s%s=n/a", name[i], pf ? "_pf" : ""));
    }
    if (n < sizeof l) n += (size_t)snprintf(l + n, sizeof l - n, " unwatched%s=n/a", pf ? "_pf" : "");
  }
  for (int i = 0; i < N; i++) last[i] = (double)v[i] / (1 << 20);
  last_f3d = f3d;
  pthread_mutex_unlock(&mu);
#define MIB(x) ((double)(x) / (1 << 20))
  if (n < sizeof l) n += (size_t)snprintf(l + n, sizeof l - n, " forgotten=%.2f", MIB(s.forgotten));
  if (g_xn_tm_again && n < sizeof l)
    snprintf(l + n, sizeof l - n, " first=%.2f full=%.2f parts=%llu spent_ms=%.2f", MIB(a.first), MIB(a.full), (unsigned long long)a.parts, (double)a.spent_ns / 1e6);
  fprintf(stderr, "%s\n", l);
#undef MIB
}
static pthread_mutex_t g_texmem30_mu = PTHREAD_MUTEX_INITIALIZER;
// Conversions left out because their pages had gone. older: put before the edit that took the page; must be 0, the first 8 are named by exec.
static void gone_line(Exec *e, XnTmGame *tm, uint64_t f3d) {
  ExecGoneStats s;
  XnTmGameStats g = {0};
  if (!e || !execGoneOrder(e, &s)) return;
  if (tm) xnTmGameStatsGet(tm, &g);
  fprintf(stderr, "[TM_GONE] f3d=%llu older=%llu | put behind an unmap that waited=%llu put when the page had gone=%llu made by an edit=%llu (the part filled before=%llu, never filled=%llu, texture ended=%llu) no unmap known=%llu | in part: older=%llu waited=%llu gone=%llu edit=%llu unknown=%llu | mapped later by an older edit: pages=%llu\n",
          (unsigned long long)f3d, (unsigned long long)s.left[0], (unsigned long long)s.left[1], (unsigned long long)s.left[2], (unsigned long long)s.left[3], (unsigned long long)g.left_edit[0], (unsigned long long)g.left_edit[1], (unsigned long long)g.left_edit[2], (unsigned long long)s.left[4],
          (unsigned long long)s.half[0], (unsigned long long)s.half[1], (unsigned long long)s.half[2], (unsigned long long)s.half[3], (unsigned long long)s.half[4], (unsigned long long)s.before_map);
}
static char g_texmem30[1536];   // the last [TEXMEM30] line, for the memory guard
// Unreachable copies that still have storage, by reason: count/MiB (xn_tm_game.h).
static void rt_texmem_kept(const XnTmGameStats *g, char *out, size_t cap) {
  static const char *const name[XN_TM_DEAD_KINDS] = {"kept_stencil", "kept_uncompressed", "kept_small", "kept_other"};
  size_t n = 0;
  out[0] = 0;
  for (uint32_t i = 0; i < XN_TM_DEAD_KINDS && n < cap; i++)
    n += (size_t)snprintf(out + n, cap - n, "%s%s=%llu/%.1f", i ? " " : "", name[i], (unsigned long long)g->dead_count[i], (double)g->dead_bytes[i] / (1 << 20));
  if (n < cap) snprintf(out + n, cap - n, " small_under_16k=%llu/%.1f", (unsigned long long)g->tiny_count, (double)g->tiny_bytes / (1 << 20));
}
static void rt_texmem_frame(XnRuntime *rt, uint64_t f3d) {
  static uint64_t last;   // present thread only
  static uint64_t seen;
  static int levels = -1;
  static XnTmLevelsLine lv;
  if (levels < 0) {
    levels = xnTmGateEvery(getenv("XNATIVE_MEMGATE"), NULL) != 0;
    if (levels) xnTmCostOn();
    if (levels && rt->tm) xnTmTimesOn(xnTmGameOwner(rt->tm));
  }
  if (levels && rt->tm && f3d != seen) {
    seen = f3d;
    XnTmLevels now;
    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    xnTmLevelsFrame(xnTmGameOwner(rt->tm), &now);
    xnTmLevelsAdd(&lv, &now, (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1e6);
  }
  static XnCohUndrawn undrawn;   // the last frame's count
  static uint64_t undrawn_at = UINT64_MAX;
  if (levels && rt->tex && f3d != undrawn_at) {
    static const char *const kind[XN_COH_UNDRAWN_KINDS] = {"spared, cpu store", "spared, gpu read by address", "spared, gpu read in the batch that draws", "WRITTEN BACK, only created or activated"};
    const uint32_t told = undrawn.nnamed;
    undrawn_at = f3d;
    texUndrawnFrame(rt->tex, f3d, &undrawn);
    for (uint32_t i = told; i < undrawn.nnamed; i++)
      fprintf(stderr, "[UNDRAWN] f3d=%llu va=%llx bytes=%llu levels=%x texture=%u format=%u size=%ux%u: %s\n", (unsigned long long)undrawn.named[i].frame,
              (unsigned long long)undrawn.named[i].va, (unsigned long long)undrawn.named[i].bytes, undrawn.named[i].levels, undrawn.named[i].handle,
              undrawn.named[i].format, undrawn.named[i].width, undrawn.named[i].height, kind[undrawn.named[i].kind & 3]);
  }
  if (f3d < last + 30u || !rt->mem) return;
  last = f3d;
  if (levels && rt->tex)
    fprintf(stderr, "[UNDRAWN] f3d=%llu write-backs of levels nobody drew: spared at_cpu_stores=%llu/%.1f at_gpu_reads=%llu/%.1f in_the_batch=%llu/%.1f MiB | still done "
            "only_created_or_activated=%llu/%.1f MiB | whole textures marked for lack of a level: barriers=%llu rows=%llu scalers=%llu\n", (unsigned long long)f3d,
            (unsigned long long)undrawn.n[0], (double)undrawn.bytes[0] / (1 << 20), (unsigned long long)undrawn.n[1], (double)undrawn.bytes[1] / (1 << 20),
            (unsigned long long)undrawn.n[2], (double)undrawn.bytes[2] / (1 << 20), (unsigned long long)undrawn.n[3], (double)undrawn.bytes[3] / (1 << 20),
            (unsigned long long)gfxWholeMarks(0), (unsigned long long)gfxWholeMarks(1), (unsigned long long)gfxWholeMarks(2));
  XnLedgerStats ls = {0};
  uint32_t ro = 0, wr = 0;
  xnLedgerSnapshot(memLedger(rt->mem), &ls);
  gfxTexClasses(&ro, &wr);
  fprintf(stderr, "[RESID_LIST] f3d=%llu entries=%llu classes_ro=%u classes_wr=%u requests=%llu request_ms=%.2f request_ms_max=%.2f commits=%llu\n",
          (unsigned long long)f3d, (unsigned long long)ls.live_count, ro, wr, (unsigned long long)ls.resid_req_cnt, ls.resid_req_ms_total,
          ls.resid_req_ms_max, (unsigned long long)ls.total_commits);
  const uint64_t mtl = rt->mtl_dev ? (uint64_t)[rt->mtl_dev currentAllocatedSize] : 0;
  XnTmStats s = {0};
  XnTmGameStats g = {0};
  XnVmStats vm = {0};
  const int vm_ok = xnMemGuardVmStats(&vm);
  char kept[256] = "kept=n/a", tex[512] = "unreachable=n/a reachable=n/a at_f3d=n/a freed=n/a same=n/a guest_dead=n/a kept=n/a", sys[96] = "free=n/a inactive=n/a compressed=n/a";
#define MIB(x) ((double)(x) / (1 << 20))
  if (rt->tm) {
    xnTmStatsGet(xnTmGameOwner(rt->tm), &s);
    xnTmGameStatsGet(rt->tm, &g);
    rt_texmem_kept(&g, kept, sizeof kept);
    snprintf(tex, sizeof tex, "unreachable=%.1f reachable=%.1f at_f3d=%llu freed=%.1f same=%.1f guest_dead=%.1f %s", MIB(g.real_dead), MIB(g.real_live),
             (unsigned long long)g.real_f3d, MIB(g.freed_bytes), MIB(s.refilled), MIB(s.dead_bytes), kept);
  }
  if (vm_ok) snprintf(sys, sizeof sys, "free=%.1f inactive=%.1f compressed=%.1f", MIB(vm.free_bytes), MIB(vm.inactive_bytes), MIB(vm.compressor_bytes));
  // before_unmap: MiB converted from pages that a queued unmap takes away. left_out: conversions whose pages were gone when they ran.
  // half, half_mib: conversions with some pages gone, and what of them was gone.
  const ExecCounts ec = rt->exec ? execCount(rt->exec) : (ExecCounts){0};
  // MiB. unreachable and reachable: Metal memory behind the new owner's textures. slow_req: requests of 20 ms or more.
  char line30[1536];
  ExecPlacesStats pl = {0};
  char places[384] = "";
  // Shared heaps, MiB: free is inside heaps, in so many holes, waiting is in places whose texture is gone while the GPU works. copies_freed: all kinds.
  if (rt->exec && execPlacesStats(rt->exec, &pl))
    snprintf(places, sizeof places, " places=%llu/%.1f places_waiting=%.1f places_heaps=%llu/%.1f places_free=%.1f heaps_made=%llu/%.1f heaps_late=%llu late_max_ms=%.2f heaps_released=%llu/%.1f places_own=%llu places_rows=%llu copies_freed=%llu holes=%llu",
             (unsigned long long)pl.places, MIB(pl.place_bytes), MIB(pl.waiting_bytes), (unsigned long long)pl.heaps, MIB(pl.heap_bytes), MIB(pl.free_bytes), (unsigned long long)pl.made,
             MIB(pl.heap_bytes + pl.returned_bytes), (unsigned long long)pl.made_late, (double)pl.late_max_ns / 1e6, (unsigned long long)pl.returned, MIB(pl.returned_bytes), (unsigned long long)pl.own,
             (unsigned long long)pl.rows_alone, (unsigned long long)g.given_back, (unsigned long long)pl.holes);
  snprintf(line30, sizeof line30, "[TEXMEM30] f3d=%llu mode=new mtl=%.1f %s list=%llu slow_req=%llu slow_max_ms=%.1f %s before_unmap=%.1f left_out=%llu half=%llu half_mib=%.1f%s", (unsigned long long)f3d,
          MIB(mtl), tex, (unsigned long long)ls.live_count, (unsigned long long)ls.resid_slow_cnt, ls.resid_slow_cnt ? ls.resid_req_ms_max : 0.0, sys,
          MIB(s.before_unmap), (unsigned long long)ec.converts_left, (unsigned long long)ec.converts_half, MIB(ec.half_bytes), places);
  fprintf(stderr, "%s\n", line30);
  if (places[0])
    fprintf(stderr, "[TM_GIVE_BACK] f3d=%llu prompts=%llu freed_mib=%.1f ms=%.2f max_ms=%.2f since_mib=%.1f since_most_mib=%.1f\n", (unsigned long long)f3d, (unsigned long long)pl.prompts, MIB(pl.prompt_freed),
            (double)pl.prompt_ns / 1e6, (double)pl.prompt_max_ns / 1e6, MIB(pl.since_bytes), MIB(pl.since_most));
  if (levels && rt->exec) {
    // MiB. outside: what Metal has allocated and our ledger doesn't know. waiting: out of the ledger, still alive until their set is committed.
    // releasing: committed out, but their last release waits on its queue; with the oldest one's wait, and the most MiB there so far.
    // commands: Metal's memory for the commands of the tickets' frames; from given_back to first_most: ExecCommandStats, since the start; given_alive: given back, not freed yet. thrown_out: ring chunks the pool didn't keep, since the start; alive: of them, not freed yet.
    ExecBreakdown b;
    execMemStats(rt->exec, &b);
    XnReleaseStats rel;
    (void)memLedgerReleaseStats(&rel);
    fprintf(stderr, "[MTL_GAP] f3d=%llu outside=%.1f mtl=%.1f ledger=%.1f | waiting=%llu/%.1f releasing=%llu/%.1f oldest_ms=%.1f most=%.1f commands=%llu/%.1f given_back=%llu/%.1f given_alive=%llu/%.1f made_again=%llu tickets=%llu in_flight=%llu most=%llu sum=%llu first=%llu/%.1f first_most=%.1f | ring chunks: thrown_out=%llu/%.1f alive=%llu/%.1f made=%llu | shared/private: pool=%.1f/%.1f in_use=%.1f/%.1f, limit of both pools %.1f\n", (unsigned long long)f3d,
            MIB(mtl) - MIB(ls.live_bytes), MIB(mtl), MIB(ls.live_bytes), (unsigned long long)ls.waiting_n, MIB(ls.waiting_bytes),
            (unsigned long long)rel.waiting, MIB(rel.waiting_bytes), (double)rel.oldest_ns / 1e6, MIB(rel.most_bytes), (unsigned long long)b.frames, MIB(b.frame_command_bytes),
            (unsigned long long)b.commands.given_back, MIB(b.commands.given_back_bytes), (unsigned long long)b.commands_gone_live, MIB(b.commands_gone_live_bytes), (unsigned long long)b.commands.made_again, (unsigned long long)b.commands.tickets, (unsigned long long)b.commands.flight,
            (unsigned long long)b.commands.flight_most, (unsigned long long)b.commands.flight_sum, (unsigned long long)b.commands.first, MIB(b.commands.first_bytes), MIB(b.commands.first_most), (unsigned long long)b.chunks_evicted,
            MIB(b.chunks_evicted_bytes), (unsigned long long)b.chunks_gone_live, MIB(b.chunks_gone_live_bytes), (unsigned long long)b.chunks_alloc, MIB(b.ring_shared_pool_bytes), MIB(b.ring_private_pool_bytes),
            MIB(b.ring_shared_flight_bytes), MIB(b.ring_private_flight_bytes), MIB(b.ring_shared_pool_cap + b.ring_private_pool_cap));
  }
  if (levels) {
    const ExecNbBacks b = execNbBacks();
    fprintf(stderr, "[NB_BACKS] f3d=%llu binds refused only for a conversion over their descriptor: %llu fell_back=%llu left_out=%llu build_ms=%.2f | notes=%llu note_ms=%.2f full=%llu\n", (unsigned long long)f3d,
            (unsigned long long)b.binds, (unsigned long long)b.fell_back, (unsigned long long)b.left_out, (double)b.build_ns / 1e6, (unsigned long long)b.notes, (double)b.note_ns / 1e6, (unsigned long long)b.overflows);
  }
  if (places[0] && pl.big_made)   // a heap for each large texture, MiB
    fprintf(stderr, "[TM_BIG] heaps=%llu/%.1f waiting=%.1f made=%llu max_ms=%.2f released=%llu/%.1f\n", (unsigned long long)pl.big, MIB(pl.big_bytes), MIB(pl.big_waiting_bytes),
            (unsigned long long)pl.big_made, (double)pl.big_max_ns / 1e6, (unsigned long long)pl.big_returned, MIB(pl.big_returned_bytes));
  ExecLevelsStats big = {0};
  if (rt->exec) execLevelsStats(rt->exec, &big);
  if (g.by_level_count || big.finer)   // XNATIVE_TEXMEM=shared-all: large textures from the first needed level on. named, paged: [TM_LEVELS]
    fprintf(stderr, "[TM_WAY4] f3d=%llu textures=%llu held=%.1f finer=%llu coarser=%llu to_shrink=%llu copied=%.1f zeroed=%.1f ms=%.2f max_ms=%.2f left_out=%llu held_named=%.1f held_waiting=%.1f held_floor=%.1f held_late=%.1f held_unnamed=%.1f held_padding=%.1f heaps_leaving=%llu heaps_emptied=%llu heaps_stuck=%llu moved=%llu/%.1f move_ms=%.2f move_max_ms=%.2f move_frame_max_ms=%.2f heaps_fill=%llu/%llu/%llu/%llu heaps_sizes=%llu/%llu/%llu/%llu finest_by=%llu/%llu/%llu/%llu finest_seen_later=%llu\n", (unsigned long long)f3d, (unsigned long long)g.by_level_count, MIB(g.by_level_bytes),
            (unsigned long long)big.finer, (unsigned long long)big.coarser, (unsigned long long)big.waiting, MIB(big.copied_bytes), MIB(big.zero_bytes), (double)big.ns / 1e6, (double)big.max_ns / 1e6, (unsigned long long)g.by_level_left, MIB(g.by_level_why[XN_TM_HELD_NAMED]), MIB(g.by_level_why[XN_TM_HELD_WAITING]),
            MIB(g.by_level_why[XN_TM_HELD_FLOOR]), MIB(g.by_level_why[XN_TM_HELD_LATE]), MIB(g.by_level_why[XN_TM_HELD_UNNAMED]), MIB(g.by_level_why[XN_TM_HELD_PADDING]),
            (unsigned long long)pl.leaving, (unsigned long long)pl.emptied, (unsigned long long)pl.stuck, (unsigned long long)big.moved, MIB(big.moved_bytes), (double)big.move_ns / 1e6, (double)big.move_max_ns / 1e6, (double)big.move_frame_max_ns / 1e6,
            (unsigned long long)pl.fill[0], (unsigned long long)pl.fill[1], (unsigned long long)pl.fill[2], (unsigned long long)pl.fill[3], (unsigned long long)pl.sizes[0], (unsigned long long)pl.sizes[1], (unsigned long long)pl.sizes[2], (unsigned long long)pl.sizes[3],
            (unsigned long long)g.finest[0], (unsigned long long)g.finest[1], (unsigned long long)g.finest[2], (unsigned long long)g.finest[3], (unsigned long long)g.finest_seen_later);
#define U(x) (unsigned long long)(x)
  if (g.by_level_count || big.finer) {
    const double fr = f3d ? (double)f3d : 1;
    // The MiB a delay costs: mean over the run, a little too high.
    fprintf(stderr, "[TM_WAY4_SHRINK] f3d=%llu n=%llu/%llu/%llu/%llu mib=%.1f/%.1f/%.1f/%.1f grew_after=%llu/%llu/%llu/%llu/%llu/%llu went_after=%llu/%llu/%llu/%llu/%llu/%llu delay_saves=%llu/%llu/%llu/%llu delay_mib=%.1f/%.1f/%.1f/%.1f check_ms=%.3f\n", U(f3d),
            U(big.shrunk[0]), U(big.shrunk[1]), U(big.shrunk[2]), U(big.shrunk[3]), MIB(big.shrunk_bytes[0]), MIB(big.shrunk_bytes[1]), MIB(big.shrunk_bytes[2]), MIB(big.shrunk_bytes[3]),
            U(big.grew_after[0]), U(big.grew_after[1]), U(big.grew_after[2]), U(big.grew_after[3]), U(big.grew_after[4]), U(big.grew_after[5]),
            U(big.went_after[0]), U(big.went_after[1]), U(big.went_after[2]), U(big.went_after[3]), U(big.went_after[4]), U(big.went_after[5]),
            U(big.delay_saves[0]), U(big.delay_saves[1]), U(big.delay_saves[2]), U(big.delay_saves[3]),
            MIB(big.delay_byte_frames[0]) / fr, MIB(big.delay_byte_frames[1]) / fr, MIB(big.delay_byte_frames[2]) / fr, MIB(big.delay_byte_frames[3]) / fr, (double)big.check_ns / 1e6);
    if (g_xn_levels_check) {   // the same by what each gave back, up to 64 KiB, 256 KiB, 1 MiB, more: textures that ended within 8/30/120/480 frames, and the MiB
      char t[512];
      int at = 0;
      for (uint32_t k = 0; k < 4; k++) {
        const uint64_t *const n = big.delay_ended[k], *const m = big.delay_size_byte_frames[k];
        at += snprintf(t + at, sizeof t - (size_t)at, " size%u=%llu/%llu/%llu/%llu mib%u=%.1f/%.1f/%.1f/%.1f", k, U(n[0]), U(n[1]), U(n[2]), U(n[3]), k, MIB(m[0]) / fr, MIB(m[1]) / fr, MIB(m[2]) / fr, MIB(m[3]) / fr);
      }
      fprintf(stderr, "[TM_SHRINK_WAIT] f3d=%llu%s\n", U(f3d), t);
    }
  }
#undef U
  if (big.cleared) {   // most_*: the 3D frame since the last line in which exec's thread cleared longest
    uint64_t most_f3d = 0, most_ns = 0, most_n = 0;
    (void)execClearMost(rt->exec, &most_f3d, &most_ns, &most_n);
    fprintf(stderr, "[TM_CLEAR] f3d=%llu cleared=%llu cleared_mib=%.1f clear_ms=%.2f no_page=%llu no_page_parts=%llu kept_young=%llu no_clear=%llu most_f3d=%llu most_ms=%.2f most_cleared=%llu\n", (unsigned long long)xnProf3dFrame(),
            (unsigned long long)big.cleared, MIB(big.cleared_bytes), (double)big.clear_ns / 1e6, (unsigned long long)g.no_page, (unsigned long long)g.no_page_parts, (unsigned long long)big.kept_young, (unsigned long long)big.no_clear,
            (unsigned long long)most_f3d, (double)most_ns / 1e6, (unsigned long long)most_n);
  }
  if (rt->exec) execLeftBoundSay(rt->exec, 0);
  gone_line(rt->exec, rt->tm, f3d);
  if (rt->exec) execNoStorageSay(rt->exec, 0);
  if (big.gaps)   // XNATIVE_MEMGATE=1. open_frames: so far, of those that still wait
    fprintf(stderr, "[TM_WAY4_GAP] f3d=%llu finer_levels_held_back=%llu frames=%llu max_frames=%llu open=%llu open_frames=%llu\n", (unsigned long long)f3d, (unsigned long long)big.gaps, (unsigned long long)big.gap_frames,
            (unsigned long long)big.gap_max_frames, (unsigned long long)big.gap_open, (unsigned long long)(big.gap_open * (f3d + 1) - big.gap_open_since));
  if (g.by_level_count || big.finer)   // ExecLevelsStats
    fprintf(stderr, "[TM_WAY4_ORDER] f3d=%llu off_queue0=%llu/%llu/%llu switches=%llu switches_held=%llu late_parts=%llu staged_met=%llu rows_of_others=%llu rows_ended=%llu rows_looked=%llu rows_wrong=%llu staged_late=%llu wait_tickets=%llu wait_ms=%.2f wait_max_ms=%.2f late_filled=%llu/%llu/%llu shown_never=%llu shown_queued=%llu held_long=%llu shown_part=%llu shown_ahead=%llu staged_ahead=%llu shown_due=%llu shown_no_page=%llu shown_last=%llu present_rows=%llu tail_rows=%llu rows_slept=%llu changes=%llu/%llu due_held=%llu due_alone=%llu due_long=%llu late_page_there=%llu late_page_later=%llu under_draw=%llu/%llu/%llu stage_busy=%llu row_late=%llu/%llu/%llu row_gaps=%llu/%llu row_gaps_beside=%llu staged_kept_old=%llu late_black=%llu/%llu staged_no_storage=%llu\n", (unsigned long long)f3d,
            (unsigned long long)big.off0[0], (unsigned long long)big.off0[1], (unsigned long long)big.off0[2], (unsigned long long)big.switches, (unsigned long long)big.switches_held, (unsigned long long)big.late_parts,
            (unsigned long long)big.staged_met, (unsigned long long)big.rows_of_others, (unsigned long long)big.rows_ended, (unsigned long long)big.rows_looked, (unsigned long long)big.rows_wrong, (unsigned long long)big.staged_late, (unsigned long long)big.wait_tickets, (double)big.wait_ns / 1e6, (double)big.wait_max_ns / 1e6,
            (unsigned long long)big.late_filled[0], (unsigned long long)big.late_filled[1], (unsigned long long)big.late_filled[2], (unsigned long long)big.shown_never, (unsigned long long)big.shown_queued, (unsigned long long)big.held_long, (unsigned long long)big.shown_part, (unsigned long long)big.shown_ahead, (unsigned long long)big.staged_ahead, (unsigned long long)big.shown_due, (unsigned long long)big.shown_no_page, (unsigned long long)big.shown_last,
            (unsigned long long)big.present_rows, (unsigned long long)big.tail_rows, (unsigned long long)big.rows_slept, (unsigned long long)big.changes_awake, (unsigned long long)big.changes_asleep, (unsigned long long)big.due_held, (unsigned long long)big.due_alone, (unsigned long long)big.due_long, (unsigned long long)big.late_page_there, (unsigned long long)big.late_page_later, (unsigned long long)big.under_draw, (unsigned long long)big.under_draw_ahead, (unsigned long long)big.under_draw_whole,
            (unsigned long long)big.stage_busy, (unsigned long long)big.row_late, (unsigned long long)big.row_late_black, (unsigned long long)big.row_late_other, (unsigned long long)big.row_gaps, (unsigned long long)big.row_unfilled, (unsigned long long)big.row_gaps_beside, (unsigned long long)big.staged_kept_old, (unsigned long long)big.late_black_staged, (unsigned long long)big.late_black_refused, (unsigned long long)big.staged_no_storage);
  if (big.rows_released_most)   // changed: rows that work before their release still reads, and that got their levels after it
    fprintf(stderr, "[TM_ROW_RELEASED] f3d=%llu waiting=%llu waiting_most=%llu changed=%llu\n", (unsigned long long)f3d, (unsigned long long)big.rows_released, (unsigned long long)big.rows_released_most, (unsigned long long)big.rows_released_changed);
  if (big.early[0] | big.early[1] | big.early[2] | big.past_older)   // XNATIVE_MEMGATE=1, ExecLevelsStats.early
    fprintf(stderr, "[TM_ROW_EARLY] f3d=%llu held back: overtaken=%llu (tickets=%llu ms=%.3f waits=%llu) new_storage=%llu new_usage=%llu, of the last two more_uploads=%llu unfinished_beside=%llu; changed before older work was encoded=%llu (tickets=%llu)\n", (unsigned long long)f3d, (unsigned long long)big.early[2],
            (unsigned long long)big.early_tickets, (double)big.early_ns / 1e6, (unsigned long long)big.early_waits, (unsigned long long)big.early[0],
            (unsigned long long)big.early[1], (unsigned long long)big.early_more, (unsigned long long)big.early_beside, (unsigned long long)big.past_older, (unsigned long long)big.past_tickets);
  if (xnTmDirectState() != XN_TMD_STATE_CHECKING) {   // XNATIVE_TM_DIRECT=1 only
    char direct[1536];
    xnTmDirectLine(direct, sizeof direct);
    fprintf(stderr, "%s\n", direct);
    if (xnTmDirectShapeLine(direct, sizeof direct)) fprintf(stderr, "%s\n", direct);
  }
  pthread_mutex_lock(&g_texmem30_mu);
  memcpy(g_texmem30, line30, sizeof g_texmem30);
  pthread_mutex_unlock(&g_texmem30_mu);
#undef MIB
  if (levels) {
    char cost[2560];
    XnTmTimes t;
    if (rt->tm) xnTmTimesGet(xnTmGameOwner(rt->tm), &t);
    xnTmCostFormat(cost, sizeof cost, f3d, rt->tm ? &t : NULL);
    fprintf(stderr, "%s\n", cost);
    rt_hand_line(rt, f3d);
  }
  if (!rt->tm) return;
  if (levels) {
    char out[2048];
    xnTmLevelsFormat(out, sizeof out, f3d, &lv);
    fprintf(stderr, "%s\n", out);
  }
  rt_texmem_again(rt, f3d);
  char words[256];
  if (xnTmGameWords(rt->tm, "[TM_WORDS]", words, sizeof words)) fprintf(stderr, "%s\n", words);
  char late[1536];
  if (xnTmGameLate(rt->tm, f3d, late, sizeof late)) fprintf(stderr, "%s\n", late);
  s.live_bytes = g.real_live;   // the guest sizes count copies that have no storage, or only some
  s.dead_bytes = g.real_dead;
  char line[512];
  xnTmGateFormat(line, sizeof line, &(XnTmGate){.f3d = f3d, .mtl = mtl}, &s);
  fprintf(stderr, "%s\n", line);
}
static void rt_texmem_report(XnRuntime *rt) {
  static atomic_int once;
  if (atomic_exchange(&once, 1)) return;
  if (rt->mem) xnLedgerResidencyReport(memLedger(rt->mem), "stop");
  if (!rt->tm) return;
  XnTmStats s = {0};
  XnTmGameStats g = {0};
  xnTmGameQuit(rt->tm);   // prints [TM_FREE]; an exit does not wait for the scans
  rt_texmem_again(rt, xnProf3dFrame());
  char words[256];
  if (xnTmGameWords(rt->tm, "[ALARM] descriptor_words", words, sizeof words)) rt_log("%s", words);
  char late[1536];
  if (xnTmGameLate(rt->tm, xnProf3dFrame(), late, sizeof late)) rt_log("%s", late);
  xnTmStatsGet(xnTmGameOwner(rt->tm), &s);
  xnTmGameStatsGet(rt->tm, &g);
  const ExecCounts ec = rt->exec ? execCount(rt->exec) : (ExecCounts){0};
#define U(x) (unsigned long long)(x)
  rt_log("[TM_ORDER] exit sync_waits=%llu copy_waits=%llu same_texture=%llu raw_pages_left_out=%llu"
         " | lock: copies=%llu held %.3f ms max %.3f, copies waited %llu times %.3f ms max %.3f, syncs waited %.3f ms max %.3f",
         U(g.sync_waits), U(g.copy_waits), U(g.copy_hits), U(gfxRawEditedPages()), U(g.pairs), g.pair_ns / 1e6, g.pair_max / 1e6,
         U(g.begin_waits), g.begin_wait_ns / 1e6, g.begin_wait_max / 1e6, g.sync_wait_ns / 1e6, g.sync_wait_max / 1e6);
  rt_log("[TEXMEM] exit: records=%llu holding=%llu releases=%llu trimmed=%llu bad_use=%llu late=%llu behind=%llu scans=%llu crowd=%llu guest_live=%llu guest_dead=%llu live_bytes=%llu dead_bytes=%llu forgotten=%llu before_unmap=%llu left_out=%llu half=%llu half_bytes=%llu left_out_parts: named=%llu wrong=%llu made_since=%llu without_page=%llu owed=%llu"
         " left_shows: small=%llu/%llu/%llu/%llu by_level=%llu/%llu/%llu/%llu unnamed=%llu left_row: small=%llu/%llu frames=%llu/%llu by_level=%llu/%llu frames=%llu/%llu max=%llu same=%llu open=%llu",
         U(s.records), U(s.holding), U(s.releases), U(s.trimmed), U(s.bad_use), U(s.late), U(s.behind), U(s.scans), U(s.crowd), U(s.live_bytes), U(s.dead_bytes), U(g.real_live), U(g.real_dead), U(s.forgotten),
         U(s.before_unmap), U(ec.converts_left), U(ec.converts_half), U(ec.half_bytes), U(s.left_out_named), U(s.left_out_wrong), U(s.left_out_made), U(s.left_out_gone), U(s.left_out_owed),
         U(g.left_shows[0][0]), U(g.left_shows[0][1]), U(g.left_shows[0][2]), U(g.left_shows[0][3]), U(g.left_shows[1][0]), U(g.left_shows[1][1]), U(g.left_shows[1][2]), U(g.left_shows[1][3]), U(g.left_unnamed),
         U(s.left_row[0][0]), U(s.left_row[0][1]), U(s.left_row_frames[0][0]), U(s.left_row_frames[0][1]), U(s.left_row[1][0]), U(s.left_row[1][1]), U(s.left_row_frames[1][0]), U(s.left_row_frames[1][1]),
         U(s.left_row_max), U(s.left_row_same), U(s.left_row_open));
  if (rt->exec) execLeftBoundSay(rt->exec, 64);
  if (rt->exec) execTypeViewSay(rt->exec);
  gone_line(rt->exec, rt->tm, xnProf3dFrame());
  ExecGoneStats o = {0};
  if (rt->exec) (void)execGoneOrder(rt->exec, &o);
  rt_log("[TEXMEM] exit, fills left out as they should be, their memory had gone in the game's own order: %llu put behind the unmap, %llu when the page had gone, %llu made by an edit; in part: %llu %llu %llu | pages unmapped=%llu, kept in %llu KiB",
         U(o.left[1]), U(o.left[2]), U(o.left[3]), U(o.half[1]), U(o.half[2]), U(o.half[3]), U(o.taken), U(o.table_bytes >> 10));
  if (rt->exec) execNoStorageSay(rt->exec, 64);
  rt_log("[TEXMEM] exit: taken=%llu shared=%llu refused=%llu jobs=%llu job_bytes=%llu early=%llu conservative=%llu exports=%llu copied_into=%llu held_writes=%llu mark_late=%llu mark_late_maybe=%llu "
         "reported_again=%llu given_back=%llu freed_bytes=%llu kept=%llu ended=%llu waiting=%llu ended_use=%llu sync_ms=%.1f sync_max_ms=%.2f joined=%llu joined_bytes=%llu",
         U(g.taken), U(g.shared), U(g.refused), U(g.jobs), U(g.job_bytes), U(g.early), U(g.conservative), U(g.exports), U(g.copied), U(g.held_writes), U(g.late), U(g.late_maybe),
         U(g.reported_again), U(g.given_back), U(g.freed_bytes), U(g.kept), U(g.ended), U(g.waiting), U(g.ended_use), g.sync_ns / 1e6, g.sync_max_ns / 1e6, U(g_xn_tm_joined[0]), U(g_xn_tm_joined[1]));
  const uint64_t f3d = xnProf3dFrame();
  const double pf = f3d ? 1.0 / (double)f3d : 0;
  rt_log("[TEXMEM] exit, bytes back to guest memory: waits=%llu waits_5ms=%llu left_to_surfaces=%llu spared_waits=%llu made_without=%llu parts_home=%llu refused=%llu claims_kept=%llu skipped=%llu copy_maybe_queued=%llu skipped_copy_maybe_queued=%llu late_after_home=%llu late_claims_after_home=%llu newer_asked=%llu newer_yes=%llu behind_long=%llu behind_frames=%llu behind_same_long=%llu behind_same_frames=%llu same_surface=%llu barriers=%llu barrier_waits=%llu barrier_ms=%.1f barrier_max_ms=%.2f planes=%llu wait_ms=%.1f wait_max_ms=%.2f named_only=%llu copies=%llu writebacks=%llu splits=%llu into_surfaces=%llu; per 3D frame (%llu): waits=%.3f wait_ms=%.4f copies=%.2f writebacks=%.2f splits=%.2f",
         U(g.homes), U(g.home_long), U(g.home_unseen), U(g.home_spared), U(g.home_made), U(g.homed), U(g.home_refused), U(g.claims_kept), U(g.home_skipped), U(g.behind_write), U(g.skipped_behind_write), U(g.late_no_news), U(g.late_claims), U(g.newer_asked), U(g.newer_yes), U(s.left_long[0]), U(s.left_frames[0]), U(s.left_long[1]), U(s.left_frames[1]), U(g.same_surface), U(g_xn_tm_events[XN_TM_BARRIERS]), U(g.barrier_waits), g.barrier_ns / 1e6, g.barrier_max_ns / 1e6, U(g_xn_tm_events[XN_TM_PLANES]), g.home_ns / 1e6, g.home_max_ns / 1e6, U(g.exports), U(g.copied), U(g.writebacks), U(g.splits), U(g.copied_up), U(f3d), g.homes * pf, g.home_ns / 1e6 * pf, g.copied * pf, g.writebacks * pf, g.splits * pf);
  xnTmGameLeftsOpen(rt->tm);
  if (gfxNotesOn())
    rt_log("[TEXMEM] exit, marks: lists_ending_on_a_merged_barrier=%llu marks_there=%llu unnamed_level_marks=%llu wider_than_named=%llu | barriers from layout UNDEFINED: all=%llu of_owner=%llu of_owner_without_discard=%llu | old aliasing barriers: other=%llu of_owner=%llu | lists with a shader store while a handed-over surface is still in the store state=%llu",
           U(gfxNoted(GFX_N_LAST_LISTS)), U(gfxNoted(GFX_N_LAST_MARKS)), U(gfxNoted(GFX_N_STORE_MARKS)), U(gfxNoted(GFX_N_STORE_WIDER)), U(gfxNoted(GFX_N_UNDEFINED)), U(gfxNoted(GFX_N_UNDEFINED_TM)),
           U(gfxNoted(GFX_N_UNDEFINED_TM_KEEPS)), U(gfxNoted(GFX_N_ALIAS)), U(gfxNoted(GFX_N_ALIAS_TM)), U(gfxNoted(GFX_N_STORE_AFTER_OVER)));
  char kept[256];
  rt_texmem_kept(&g, kept, sizeof kept);
  rt_log("[TEXMEM] exit, unreachable with storage at f3d=%llu, count/MiB: %s", U(g.real_f3d), kept);
#undef U
}
// The memory guard ends the run while the GPU stands still, and any thread may be stuck with a lock. So: counters that need
// none, and the last [TEXMEM30] line if nobody holds it. The whole report and the memory breakdown take locks: not here.
static void rt_guard_report(XnRuntime *rt) {
  if (rt->tm) {
    XnTmGameStats g = {0};
    xnTmGameStatsGet(rt->tm, &g);   // atomics only
#define U(x) (unsigned long long)(x)
    rt_log("[TEXMEM] guard: taken=%llu refused=%llu jobs=%llu given_back=%llu freed_bytes=%llu kept=%llu ended=%llu live_bytes=%llu dead_bytes=%llu at_f3d=%llu",
           U(g.taken), U(g.refused), U(g.jobs), U(g.given_back), U(g.freed_bytes), U(g.kept), U(g.ended), U(g.real_live), U(g.real_dead), U(g.real_f3d));
#undef U
  }
  if (pthread_mutex_trylock(&g_texmem30_mu)) return;
  if (g_texmem30[0]) rt_log("[TEXMEM] guard, last line: %s", g_texmem30);
  pthread_mutex_unlock(&g_texmem30_mu);
}
static uint64_t on_tex_run(void *ctx, const GpuConvertJob *jobs, uint32_t n) {
  XnRuntime *rt = (XnRuntime *)ctx;
  uint64_t t = execConvertSync(rt->exec, jobs, n);
  uint64_t ended = atomic_load_explicit(&rt->last_ended_ticket, memory_order_acquire);
  return t > ended ? t : ended;
}
// the coherence's write epochs come from the exec's arrival counter (read after the writer was put).
static uint64_t on_tex_rb_epoch(void *ctx) { return execArrivalEpoch(((XnRuntime *)ctx)->exec); }
static uint64_t on_tex_executed(void *ctx) { return execExecutedArrival(((XnRuntime *)ctx)->exec); }
// A guest page with no GPU backing is
// ALIAS_MEM (the all-HW path); one whose physical page has another guest VA is ALIAS_VA (the scoped readback also
// waits on every in-flight convert). Called from mem's touch callback, mem's lock down.
static uint64_t on_tex_run_scoped(void *ctx, const GpuConvertJob *jobs, uint32_t n, uint64_t epoch, uint32_t flags,
                                  int *out_scoped) {
  XnRuntime *rt = (XnRuntime *)ctx;
  _Static_assert((uint32_t)XN_COH_RB_UNKNOWN == EXEC_RB_UNKNOWN && (uint32_t)XN_COH_RB_ALIAS == EXEC_RB_ALIAS &&
                 (uint32_t)XN_COH_RB_ALIAS_VA == EXEC_RB_ALIAS_VA,
                 "coherence and exec readback-scope flags agree");
  ExecRbScope sc = {.epoch = epoch, .flags = flags & (EXEC_RB_UNKNOWN | EXEC_RB_ALIAS | EXEC_RB_ALIAS_VA)};
  for (uint32_t k = 0; k < n && !(sc.flags & EXEC_RB_ALIAS_MEM); k++) {
    const uint32_t mf = memGpuRangeRbAlias(rt->mem, jobs[k].va, jobs[k].bytes);
    if (mf & MEM_RB_UNBACKED) sc.flags |= EXEC_RB_ALIAS_MEM;
    if (mf & MEM_RB_MULTI_VA) sc.flags |= EXEC_RB_ALIAS_VA;
  }
  uint64_t t = execConvertSyncScoped(rt->exec, jobs, n, &sc, out_scoped);
  uint64_t ended = atomic_load_explicit(&rt->last_ended_ticket, memory_order_acquire);
  return t > ended ? t : ended;
}
static void on_host_log(void *ctx, const char *utf8) {
  (void)ctx;
  fprintf(stderr, "[guest] %s", utf8 ? utf8 : "");
  if (utf8 && *utf8 && utf8[strlen(utf8) - 1] != '\n') fputc('\n', stderr);
  fflush(stderr);
}

static int on_host_trap(void *ctx, const HostThunkEntry *e, const char *detail) {
  XnRuntime *rt = (XnRuntime *)ctx;
  uint64_t n = atomic_fetch_add(&rt->total_traps, 1) + 1;
  uint64_t caller = 0;
  if (tls_cpu_ctx) {
    uint64_t rsp = cpu_ctx_gpr(tls_cpu_ctx)[CPU_RSP];
    uint64_t bad = 0;
    void *p = memHostBegin(rt->mem, rsp, 8, MEM_R, &bad);
    if (p) { memcpy(&caller, p, 8); memHostEnd(rt->mem, rsp, 8); }
  }
  OsModule *m = caller ? osModuleAt(&rt->space, caller) : NULL;
  rt_log("TRAP #%llu: %s!%s (#%u, tier=%s, ms=%s) caller=0x%llx (%s+0x%llx): %s",
         (unsigned long long)n,
         e && e->dll ? e->dll : "?",
         e && e->name ? e->name : "(ord)",
         e ? e->ordinal : 0u,
         e && e->tier ? e->tier : "?",
         e && e->milestone ? e->milestone : "?",
         (unsigned long long)caller,
         m ? m->name : "?",
         m ? (unsigned long long)(caller - m->base) : 0ull,
         detail ? detail : "");
  atomic_store(&rt->stopping, 1);
  gfxFramePacerShutdown(&rt->pacer);
  rt_capture_v2_unblock_on_abort(rt);
  return 1; // return HOST_TRAPPED cleanly instead of abort()
}

static void on_host_exit(void *ctx, const char *kind, int code, const char *detail) {
  XnRuntime *rt = (XnRuntime *)ctx;
  rt_log("GUEST EXIT (%s, code=%d): %s", kind ? kind : "?", code, detail ? detail : "");
  rt_set_exit_code_if_zero(rt, code);
  atomic_store(&rt->stopping, 1);
  gfxFramePacerShutdown(&rt->pacer);
  rt_capture_v2_unblock_on_abort(rt);
}

// ---- Unified Mach Fault Callback (Single Owner: cpu_aot Mach Server) ----
// In legacy texture coherence an unchanged byte does not dirty any
// texture. Keep every access visible during capture or shadow tracking.
static bool rt_try_store8(void *user, uint64_t addr, uint8_t value) {
  XnRuntime *rt = user;
  ID3D12Device2 *dev = atomic_load_explicit(&rt->inner_gfx_dev, memory_order_acquire);
  if (!dev || gfxFaultIsInline(dev, addr)) return false;
  return memTrySameStore8(rt->mem, addr, value) != 0;
}

static bool rt_try_store64(void *user, uint64_t addr, uint64_t value) {
  XnRuntime *rt = user;
  ID3D12Device2 *dev = atomic_load_explicit(&rt->inner_gfx_dev, memory_order_acquire);
  if (dev && gfxFaultIsInline(dev, addr)) return false;
  return memTryStore64(rt->mem, addr, value) != 0;
}

static bool rt_try_scalar_in(XnRuntime *rt, uint64_t addr, unsigned bytes, bool write, void (*perform)(void *, void *), void *arg) {
  ID3D12Device2 *dev = atomic_load_explicit(&rt->inner_gfx_dev, memory_order_acquire);
  if (dev && gfxFaultIsInline(dev, addr)) return false;
  // cpu_aot passes an unaligned address only for a plain load / store (cpu_aot.h try_scalar).
  if (bytes > 8 || addr & (bytes - 1)) return memTryScalarUnaligned(rt->mem, addr, bytes, write ? MEM_W : MEM_R, perform, arg) != 0;
  return memTryScalar(rt->mem, addr, bytes, write ? MEM_W : MEM_R, perform, arg) != 0;
}

static bool rt_try_scalar(void *user, uint64_t addr, unsigned bytes, bool write, void (*perform)(void *, void *), void *arg) {
  if (__builtin_expect(!g_hand_on, 1)) return rt_try_scalar_in(user, addr, bytes, write, perform, arg);
  static _Thread_local uint32_t nth;
  const uint64_t t0 = ++nth & 63u ? 0 : clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  const bool ok = rt_try_scalar_in(user, addr, bytes, write, perform, arg);
  if (t0) { HAND(timed_ns, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0); HAND(timed, 1); }
  if (!ok) HAND(refused, 1); else if (write) HAND(stores, 1); else HAND(loads, 1);
  return ok;
}

static void rt_by_hand_done(void *user, cpu_fault *f) {
  XnRuntime *rt = (XnRuntime *)user;
  memFaultDone(rt->mem, f->addr, f->bytes ? f->bytes : 4u);
}

static cpu_fault_action rt_fault_cb_impl(void *user, cpu_fault *f) {
  XnRuntime *rt = (XnRuntime *)user;
  atomic_fetch_add(&rt->total_faults, 1);
  ID3D12Device2 *idev = atomic_load_explicit(&rt->inner_gfx_dev, memory_order_acquire);
  if (idev && gfxFaultIsInline(idev, f->addr)) {
    rt_log("FAULT [inline-write] rip=0x%llx addr=0x%llx",
           (unsigned long long)f->guest_rip, (unsigned long long)f->addr);
    return f->can_raise ? CPU_FAULT_TITLE : CPU_FAULT_NOT_OURS;
  }
  // Undecoded or non-JIT host helper (e.g. h_maskmov): by hand is impossible (aot_fault cannot emulate outside JIT),
  // so ask the tracker without BY_HAND (write grant covers reads) and retry cleanly.
  const int no_hand = f->undecoded || !f->in_jit;
  MemVerdict mv = no_hand ? memFaultNoHand(rt->mem, f->addr, f->bytes ? f->bytes : 4u)
                          : memFault(rt->mem, f->addr, f->bytes ? f->bytes : 4u, (f->access & CPU_ACCESS_W) ? MEM_W : MEM_R);
  if (mv.what == MEM_FAULT_RETRY) return CPU_FAULT_RETRY;
  if (no_hand && mv.what == MEM_FAULT_NOT_OURS && f->addr >= MEM_LO && f->addr < MEM_HI) {
    rt_log("FAULT [undecoded-no-hand] rip=0x%llx addr=0x%llx in_jit=%d: no host right to retry with",
           (unsigned long long)f->guest_rip, (unsigned long long)f->addr, (int)f->in_jit);
    return CPU_FAULT_NOT_OURS;
  }
  if (mv.what == MEM_FAULT_BY_HAND) {
    f->hand = mv.hand;
    f->done = rt_by_hand_done;
    return CPU_FAULT_BY_HAND;
  }
  OsModule *m = osModuleAt(&rt->space, f->guest_rip);
  MemInfo mi = {0};
  memQuery(rt->mem, f->addr, &mi);
  uint64_t fva = 0, fbytes = 0, ftick = 0;
  int hit_freed = gfxVaRecentlyFreed(f->addr, &fva, &fbytes, &ftick);
  rt_log("GUEST ACCESS FAULT: rip=0x%llx (%s+0x%llx) addr=0x%llx access=%u verdict=%d in_jit=%d mem_state=%d rights=0x%x%s",
         (unsigned long long)f->guest_rip,
         m ? m->name : "?",
         m ? (unsigned long long)(f->guest_rip - m->base) : 0ull,
         (unsigned long long)f->addr, f->access, (int)mv.what, (int)f->in_jit,
         (int)mi.state, mi.rights,
         hit_freed ? " [RECENTLY_FREED_GFX_VA]" : "");
  if (hit_freed) {
    rt_log("  [FAULT_ATTR] addr=0x%llx lies in recently freed gfx VA [0x%llx + 0x%llx] retired_at_ticket=%llu",
           (unsigned long long)f->addr, (unsigned long long)fva, (unsigned long long)fbytes, (unsigned long long)ftick);
  }
  return f->can_raise ? CPU_FAULT_TITLE : CPU_FAULT_NOT_OURS;
}

// From frame 100 on, group fault times by frame modulo three, guest RIP, address and response.
static cpu_fault_action __attribute__((noinline)) rt_fault_cb_hist(void *user, cpu_fault *f) {
  const uint64_t f3d = xnProf3dFrame();
  if (f3d < 100) return rt_fault_cb_impl(user, f);
  g_xn_flt_tls = 0;
  g_xn_flt_touch_ns = 0;
  const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  const cpu_fault_action act = rt_fault_cb_impl(user, f);
  const uint64_t ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0;
  const uint32_t flags = g_xn_flt_tls;
  g_xn_flt_tls = 0;
  const int verdict = act == CPU_FAULT_BY_HAND ? XN_FLT_V_BY_HAND : act == CPU_FAULT_RETRY ? XN_FLT_V_RETRY : XN_FLT_V_OTHER;
  const uint32_t acc = f->undecoded || !f->access ? XN_FLT_ACC_UNK : (f->access & CPU_ACCESS_W) ? XN_FLT_ACC_WR : XN_FLT_ACC_RD;
  xnFltHistRecord(f3d, f->guest_rip, f->addr, f->bytes, acc, f->undecoded || !f->in_jit, act == CPU_FAULT_BY_HAND,
                  xnFltClassify(flags, verdict), ns, g_xn_flt_touch_ns);
  return act;
}
static cpu_fault_action rt_fault_cb(void *user, cpu_fault *f) {
  if (__builtin_expect(!g_hand_on, 1)) return __builtin_expect(g_xn_flt_hist_on, 0) ? rt_fault_cb_hist(user, f) : rt_fault_cb_impl(user, f);
  const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  const cpu_fault_action act = g_xn_flt_hist_on ? rt_fault_cb_hist(user, f) : rt_fault_cb_impl(user, f);
  HAND(fault_ns, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0);
  HAND(faults, 1);
  if (act == CPU_FAULT_BY_HAND) HAND(by_hand, 1);
  return act;
}

// ---- Dynamic console & Catch-All Handlers ----
static void dyn_trap_unimpl(XnRuntime *rt, cpu_ctx *ctx, uint64_t caller,
                            const char *dll, const char *name, uint32_t ord) {
  uint64_t *g = cpu_ctx_gpr(ctx);
  OsModule *m = osModuleAt(&rt->space, caller);
  rt_log("DYN TRAP: %s!%s (#%u) caller=0x%llx (%s+0x%llx) rcx=0x%llx rdx=0x%llx r8=0x%llx r9=0x%llx",
         dll, name[0] ? name : "(ord)", ord,
         (unsigned long long)caller,
         m ? m->name : "?",
         m ? (unsigned long long)(caller - m->base) : 0ull,
         (unsigned long long)g[CPU_RCX], (unsigned long long)g[CPU_RDX],
         (unsigned long long)g[CPU_R8], (unsigned long long)g[CPU_R9]);
  atomic_store(&rt->stopping, 1);
  gfxFramePacerShutdown(&rt->pacer);
  g[CPU_RAX] = (uint64_t)(uint32_t)E_NOTIMPL;
}

static void dyn_ret_s_ok(XnRuntime *rt, cpu_ctx *ctx, uint64_t caller,
                         const char *dll, const char *name, uint32_t ord) {
  (void)caller; (void)ord;
  static _Atomic uint32_t ok_log = 0;
  if (rt->trace && name && strcmp(name, "XApuGetResultCount") != 0 &&
      atomic_fetch_add(&ok_log, 1) < 20) {
    rt_log("CALL %s!%s -> S_OK", dll, name);
  }
  cpu_ctx_gpr(ctx)[CPU_RAX] = 0;
}

static void read_guest_wstr_ascii(XnRuntime *rt, uint64_t va, char *out, size_t cap) {
  out[0] = '\0';
  if (!va || cap < 2) return;
  size_t i = 0;
  for (; i + 1 < cap; i++) {
    uint16_t ch = 0;
    if (hostRead(m30GlueHostRt(rt->glue), va + i * 2, &ch, 2) != 0 || ch == 0) break;
    out[i] = (ch < 128) ? (char)ch : '?';
  }
  out[i] = '\0';
}

static void dyn_reg_open(XnRuntime *rt, cpu_ctx *ctx, uint64_t caller,
                         const char *dll, const char *name, uint32_t ord) {
  (void)caller; (void)dll; (void)ord;
  uint64_t *g = cpu_ctx_gpr(ctx);
  char sub[256];
  read_guest_wstr_ascii(rt, g[CPU_RDX], sub, sizeof sub);
  uint64_t phk_va = 0;
  if (strcmp(name, "RegOpenKeyW") == 0) phk_va = g[CPU_R8];
  else hostRead(m30GlueHostRt(rt->glue), g[CPU_RSP] + 0x28, &phk_va, 8);
  rt_log("Registry %s(hkey=0x%llx, sub='%s')", name, (unsigned long long)g[CPU_RCX], sub);
  if (strcasestr(sub, "OEM") != NULL || strcasestr(sub, "CurrentVersion") != NULL) {
    uint64_t h = 0x5245470000000001ull;
    if (phk_va) hostWrite(m30GlueHostRt(rt->glue), phk_va, &h, 8);
    g[CPU_RAX] = 0; // ERROR_SUCCESS
  } else {
    g[CPU_RAX] = 2; // ERROR_FILE_NOT_FOUND
  }
}

// The game reads ConsoleMode as 0x60 for Series S or 0x64 for Series X and can hit a breakpoint for other values.
static XnConfig g_xn_config = {0x60u, 0, XN_HUD_COMPACT, 0,
                               0, 0, 0, {0}, 0, 0.0, 0, 400u, 350u, 1, 0, 0, 0};
#define g_console_mode (g_xn_config.console_mode) // 0x60 = Lockhart / Series S (not Series X)

// Returns -1 on an invalid value (err filled), 1 when the env var set a mode, 0 when unset.
static int rt_console_mode_from_env(char *err, size_t cap) {
  if (xn_config_load(&g_xn_config, err, cap) < 0) return -1;
  return g_xn_config.console_mode_explicit;
}

static const char *rt_console_form_name(void) {
  return g_console_mode == 0x60u ? "Xbox Series S" : "Xbox Series X";
}

static void dyn_reg_query(XnRuntime *rt, cpu_ctx *ctx, uint64_t caller,
                          const char *dll, const char *name, uint32_t ord) {
  (void)caller; (void)dll; (void)name; (void)ord;
  uint64_t *g = cpu_ctx_gpr(ctx);
  char val[128];
  read_guest_wstr_ascii(rt, g[CPU_RDX], val, sizeof val);
  uint64_t type_va = g[CPU_R9];
  uint64_t data_va = 0, cb_va = 0;
  hostRead(m30GlueHostRt(rt->glue), g[CPU_RSP] + 0x28, &data_va, 8);
  hostRead(m30GlueHostRt(rt->glue), g[CPU_RSP] + 0x30, &cb_va, 8);
  rt_log("Registry RegQueryValueExW(hkey=0x%llx, val='%s')", (unsigned long long)g[CPU_RCX], val);
  if (strcasecmp(val, "ConsoleMode") == 0) {
    uint32_t ty = 4 /* REG_DWORD */, v = g_console_mode, sz = 4;
    if (g_xn_config.console_mode_explicit) rt_log("Registry ConsoleMode -> 0x%x (%s)", v, v == 0x64u ? "Anaconda/Series X" : "Lockhart/Series S");
    if (type_va) hostWrite(m30GlueHostRt(rt->glue), type_va, &ty, 4);
    if (data_va) hostWrite(m30GlueHostRt(rt->glue), data_va, &v, 4);
    if (cb_va)   hostWrite(m30GlueHostRt(rt->glue), cb_va, &sz, 4);
    g[CPU_RAX] = 0;
  } else {
    g[CPU_RAX] = 2; // ERROR_FILE_NOT_FOUND
  }
}

static int rt_resolve_ex(XnRuntime *rt, const char *dll, const char *name, uint32_t ordinal, uint64_t *va, int allow_catchall);
static int rt_resolve(void *ctx, const char *dll, const char *name, uint32_t ordinal, uint64_t *va);
static int rt_cpu_call(void *ctx, HostRt *hrt, uint64_t rip, const uint64_t *args, int nargs, uint64_t *ret);

static uint64_t rt_xmem_hook_alloc(XnRuntime *rt, uint64_t bytes, uint64_t attr) {
  if (!rt->xmem_hooks_va) return 0;
  HostRt *hrt = m30GlueHostRt(rt->glue);
  uint64_t alloc_va = 0;
  if (hostRead(hrt, rt->xmem_hooks_va, &alloc_va, 8) != 0 || !alloc_va) return 0;
  uint64_t args[2] = {bytes, attr};
  uint64_t res = 0;
  if (rt_cpu_call(rt, hrt, alloc_va, args, 2, &res) != 0) return 0;
  return res;
}

static void read_guest_cstr(XnRuntime *rt, uint64_t va, char *out, size_t cap) {
  out[0] = '\0';
  if (!va || cap < 2) return;
  HostRt *hrt = m30GlueHostRt(rt->glue);
  size_t i = 0;
  while (i + 1 < cap) {
    uint64_t cur = va + i;
    size_t page_rem = 4096u - (size_t)(cur & 4095u);
    size_t chunk = cap - 1u - i;
    if (chunk > 64u) chunk = 64u;
    if (chunk > page_rem) chunk = page_rem;
    if (hostRead(hrt, cur, out + i, chunk) != 0) {
      // Fallback byte-by-byte at boundary
      for (; i + 1 < cap; i++) {
        char ch = 0;
        if (hostRead(hrt, va + i, &ch, 1) != 0 || ch == 0) break;
        out[i] = ch;
      }
      break;
    }
    const char *z = memchr(out + i, '\0', chunk);
    if (z) { i = (size_t)(z - out); break; }
    i += chunk;
  }
  out[i] = '\0';
}

#define VMOD_BASE 0x7f0000000000ull
#define VMOD_STEP 0x000000010000ull

static uint64_t get_or_add_vmod(XnRuntime *rt, const char *base_name) {
  pthread_mutex_lock(&rt->dyn_mu);
  for (uint32_t i = 0; i < rt->nvmod; i++) {
    if (strcasecmp(rt->vmod_name[i], base_name) == 0) {
      pthread_mutex_unlock(&rt->dyn_mu);
      return VMOD_BASE + (uint64_t)i * VMOD_STEP;
    }
  }
  if (rt->nvmod >= 64) { pthread_mutex_unlock(&rt->dyn_mu); return 0; }
  uint32_t idx = rt->nvmod++;
  snprintf(rt->vmod_name[idx], sizeof rt->vmod_name[idx], "%s", base_name);
  pthread_mutex_unlock(&rt->dyn_mu);
  return VMOD_BASE + (uint64_t)idx * VMOD_STEP;
}

static const char *lookup_vmod(XnRuntime *rt, uint64_t h) {
  if (h < VMOD_BASE || ((h - VMOD_BASE) % VMOD_STEP) != 0) return NULL;
  uint64_t idx = (h - VMOD_BASE) / VMOD_STEP;
  if (idx >= rt->nvmod) return NULL;
  return rt->vmod_name[idx];
}

static void dyn_load_library(XnRuntime *rt, cpu_ctx *ctx, uint64_t caller,
                             const char *dll, const char *name, uint32_t ord) {
  (void)caller; (void)dll; (void)ord;
  uint64_t *g = cpu_ctx_gpr(ctx);
  int is_wide = (name[strlen(name) - 1] == 'W');
  int is_get_handle = (strncmp(name, "GetModuleHandle", 15) == 0);
  if (!g[CPU_RCX]) {
    g[CPU_RAX] = (is_get_handle && rt->space.nmodules > 0) ? rt->space.module[0]->base : 0;
    return;
  }
  char raw[256];
  if (is_wide) read_guest_wstr_ascii(rt, g[CPU_RCX], raw, sizeof raw);
  else read_guest_cstr(rt, g[CPU_RCX], raw, sizeof raw);
  const char *base = raw;
  for (const char *p = raw; *p; p++) if (*p == '\\' || *p == '/' || *p == ':') base = p + 1;
  char norm[128];
  snprintf(norm, sizeof norm, "%s", base);
  size_t len = strlen(norm);
  if (len < 4 || strcasecmp(norm + len - 4, ".dll") != 0) {
    if (len + 4 < sizeof norm) strcat(norm, ".dll");
  }
  OsModule *m = osFindModule(&rt->space, norm);
  if (m) {
    g[CPU_RAX] = m->base;
    return;
  }
  // Known virtual host DLLs
  static const char *const kHostDlls[] = {
    "xgameruntime.dll", "d3d12_xs.dll", "d3d12.dll", "xmem.dll", "xapu.dll", "chad.dll",
    "GameInput.dll", "dstorage_xs.dll", "xg_xs.dll", "xaudio2_9.dll", "kernel32.dll",
    "kernelbase.dll", "ntdll.dll", "advapi32.dll", "user32.dll", "ucrtbase.dll",
    "vcruntime140.dll", "vcruntime140_1.dll", "msvcp140.dll", "ws2_32.dll", "winhttp.dll",
    "bcrypt.dll", "ole32.dll", "combase.dll", "crypt32.dll", "mfplat.dll", "mfreadwrite.dll",
  };
  int known = (strncasecmp(norm, "api-ms-win-", 11) == 0 || strncasecmp(norm, "ext-ms-win-", 11) == 0);
  for (size_t i = 0; !known && i < sizeof kHostDlls / sizeof *kHostDlls; i++) {
    if (strcasecmp(norm, kHostDlls[i]) == 0) known = 1;
  }
  if (known) {
    uint64_t h = get_or_add_vmod(rt, norm);
    rt_log("%s('%s') -> vmod 0x%llx", name, norm, (unsigned long long)h);
    g[CPU_RAX] = h;
    return;
  }
  rt_log("%s('%s') -> NULL (not found)", name, raw);
  osSetLastError(126); // ERROR_MOD_NOT_FOUND
  g[CPU_RAX] = 0;
}

static void dyn_get_proc_address(XnRuntime *rt, cpu_ctx *ctx, uint64_t caller,
                                 const char *dll, const char *name, uint32_t ord) {
  (void)caller; (void)dll; (void)name; (void)ord;
  uint64_t *g = cpu_ctx_gpr(ctx);
  uint64_t hmod = g[CPU_RCX], proc = g[CPU_RDX];
  char sym_buf[256] = {0};
  const char *sym = NULL;
  uint32_t pord = 0;
  if (proc >> 16) {
    read_guest_cstr(rt, proc, sym_buf, sizeof sym_buf);
    sym = sym_buf;
  } else {
    pord = (uint32_t)proc;
  }
  const char *vname = lookup_vmod(rt, hmod);
  if (vname) {
    uint64_t va = 0;
    if (rt_resolve_ex(rt, vname, sym, pord, &va, 0) && va != 0) {
      rt_log("GetProcAddress(%s, %s/#%u) -> 0x%llx", vname, sym ? sym : "(ord)", pord, (unsigned long long)va);
      osSetLastError(0);
      g[CPU_RAX] = va;
      return;
    }
    rt_log("GetProcAddress(%s, %s/#%u) -> NULL (not exported)", vname, sym ? sym : "(ord)", pord);
    osSetLastError(127); // ERROR_PROC_NOT_FOUND
    g[CPU_RAX] = 0;
    return;
  }
  // Loaded PE module
  for (uint32_t i = 0; i < rt->space.nmodules; i++) {
    OsModule *m = rt->space.module[i];
    if (m && m->base == hmod) {
      uint64_t va = 0; uint32_t which = 0; OsDiag diag = {0};
      OsResolver r = {.ctx = rt, .resolve = rt_resolve};
      if (osExportResolve(&rt->space, &r, m->name, sym, pord, &va, &which, &diag) == OS_OK) {
        osSetLastError(0);
        g[CPU_RAX] = va;
      } else {
        osSetLastError(127);
        g[CPU_RAX] = 0;
      }
      return;
    }
  }
  rt_log("GetProcAddress(0x%llx, %s/#%u) -> NULL", (unsigned long long)hmod, sym ? sym : "(ord)", pord);
  osSetLastError(127);
  g[CPU_RAX] = 0;
}

static void dyn_free_library(XnRuntime *rt, cpu_ctx *ctx, uint64_t caller,
                             const char *dll, const char *name, uint32_t ord) {
  (void)rt; (void)caller; (void)dll; (void)name; (void)ord;
  cpu_ctx_gpr(ctx)[CPU_RAX] = 1;
}

static void dyn_get_logical_proc_info(XnRuntime *rt, cpu_ctx *ctx, uint64_t caller,
                                      const char *dll, const char *name, uint32_t ord) {
  (void)caller; (void)dll; (void)name; (void)ord;
  uint64_t *g = cpu_ctx_gpr(ctx);
  uint64_t buf_va = g[CPU_RCX], len_va = g[CPU_RDX];
  if (!len_va) { osSetLastError(87); g[CPU_RAX] = 0; return; }
  uint32_t avail = 0;
  hostRead(m30GlueHostRt(rt->glue), len_va, &avail, 4);
  // Build 8 cores + 1 NUMA node + 1 package + L1d/L1i/L2 per core + 1 shared L3 = 35 entries (32B each = 1120B)
  struct {
    uint64_t mask;
    uint32_t rel;
    uint32_t pad;
    uint8_t  data[16];
  } entries[35];
  memset(entries, 0, sizeof entries);
  uint32_t n = 0;
  for (uint32_t i = 0; i < 8; i++) {
    entries[n].mask = 1ull << i;
    entries[n].rel = 0; // RelationProcessorCore
    entries[n].data[0] = 0; // Flags = 0 (1 logical processor per core)
    n++;
  }
  entries[n].mask = 0xffull; entries[n].rel = 1; n++; // RelationNumaNode (node 0)
  entries[n].mask = 0xffull; entries[n].rel = 3; n++; // RelationProcessorPackage
  for (uint32_t i = 0; i < 8; i++) {
    // L1 Data 32 KiB, 8-way, 64B line
    entries[n].mask = 1ull << i; entries[n].rel = 2;
    entries[n].data[0] = 1; entries[n].data[1] = 8;
    uint16_t ls = 64; uint32_t sz = 32768, ty = 2 /* CacheData */;
    memcpy(entries[n].data + 2, &ls, 2); memcpy(entries[n].data + 4, &sz, 4); memcpy(entries[n].data + 8, &ty, 4);
    n++;
    // L1 Inst 32 KiB
    entries[n].mask = 1ull << i; entries[n].rel = 2;
    entries[n].data[0] = 1; entries[n].data[1] = 8; ty = 1 /* CacheInstruction */;
    memcpy(entries[n].data + 2, &ls, 2); memcpy(entries[n].data + 4, &sz, 4); memcpy(entries[n].data + 8, &ty, 4);
    n++;
    // L2 Unified 512 KiB
    entries[n].mask = 1ull << i; entries[n].rel = 2;
    entries[n].data[0] = 2; entries[n].data[1] = 8; sz = 512 * 1024; ty = 0 /* CacheUnified */;
    memcpy(entries[n].data + 2, &ls, 2); memcpy(entries[n].data + 4, &sz, 4); memcpy(entries[n].data + 8, &ty, 4);
    n++;
  }
  // Shared L3 8 MiB
  entries[n].mask = 0xffull; entries[n].rel = 2;
  entries[n].data[0] = 3; entries[n].data[1] = 16;
  { uint16_t ls = 64; uint32_t sz = 8 * 1024 * 1024, ty = 0;
    memcpy(entries[n].data + 2, &ls, 2); memcpy(entries[n].data + 4, &sz, 4); memcpy(entries[n].data + 8, &ty, 4); }
  n++;
  uint32_t need = n * 32u;
  hostWrite(m30GlueHostRt(rt->glue), len_va, &need, 4);
  if (!buf_va || avail < need) {
    osSetLastError(122); // ERROR_INSUFFICIENT_BUFFER
    g[CPU_RAX] = 0;
    return;
  }
  hostWrite(m30GlueHostRt(rt->glue), buf_va, entries, need);
  osSetLastError(0);
  g[CPU_RAX] = 1;
}

static void dyn_register_app_notify(XnRuntime *rt, cpu_ctx *ctx, uint64_t caller,
                                    const char *dll, const char *name, uint32_t ord) {
  (void)caller; (void)dll; (void)ord;
  uint64_t *g = cpu_ctx_gpr(ctx);
  if (strncmp(name, "Register", 8) == 0 && g[CPU_R8]) {
    uint64_t h = 0x50534d0000000001ull;
    hostWrite(m30GlueHostRt(rt->glue), g[CPU_R8], &h, 8);
  }
  g[CPU_RAX] = 0; // ERROR_SUCCESS
}

static _Thread_local uint32_t tls_wsa_err = 0;

static void dyn_ws2_startup(XnRuntime *rt, cpu_ctx *ctx, uint64_t caller,
                            const char *dll, const char *name, uint32_t ord) {
  (void)caller; (void)dll; (void)name; (void)ord;
  uint64_t *g = cpu_ctx_gpr(ctx);
  uint16_t ver = (uint16_t)g[CPU_RCX];
  uint64_t wsa_va = g[CPU_RDX];
  if (wsa_va) {
    uint8_t data[408];
    memset(data, 0, sizeof data);
    uint16_t hi = 0x0202;
    memcpy(data + 0, &ver, 2);
    memcpy(data + 2, &hi, 2);
    snprintf((char *)data + 8, 256, "WinSock 2.0");
    snprintf((char *)data + 265, 128, "Running");
    hostWrite(m30GlueHostRt(rt->glue), wsa_va, data, sizeof data);
  }
  tls_wsa_err = 0;
  rt_log("WSAStartup(0x%04x) -> 0", ver);
  g[CPU_RAX] = 0;
}

static void dyn_ws2_call(XnRuntime *rt, cpu_ctx *ctx, uint64_t caller,
                         const char *dll, const char *name, uint32_t ord) {
  (void)caller; (void)dll;
  uint64_t *g = cpu_ctx_gpr(ctx);
  if ((name && strcmp(name, "WSACleanup") == 0) || (!name && ord == 116)) {
    g[CPU_RAX] = 0; return;
  }
  if ((name && strcmp(name, "WSAGetLastError") == 0) || (!name && ord == 111)) {
    g[CPU_RAX] = tls_wsa_err; return;
  }
  if ((name && strcmp(name, "WSASetLastError") == 0) || (!name && ord == 112)) {
    tls_wsa_err = (uint32_t)g[CPU_RCX]; g[CPU_RAX] = 0; return;
  }
  if ((name && strcmp(name, "gethostname") == 0) || (!name && ord == 57)) {
    const char *hn = "xbox-scarlett";
    int nlen = (int)(uint32_t)g[CPU_RDX];
    if (g[CPU_RCX] && nlen > (int)strlen(hn)) {
      hostWrite(m30GlueHostRt(rt->glue), g[CPU_RCX], hn, strlen(hn) + 1);
      tls_wsa_err = 0;
      g[CPU_RAX] = 0;
    } else {
      tls_wsa_err = 10014; // WSAEFAULT
      g[CPU_RAX] = (uint64_t)(uint32_t)-1;
    }
    return;
  }
  if (name && strcmp(name, "getaddrinfo") == 0) {
    uint64_t zero = 0;
    if (g[CPU_R9]) hostWrite(m30GlueHostRt(rt->glue), g[CPU_R9], &zero, 8);
    tls_wsa_err = 11001; // WSAHOST_NOT_FOUND (offline)
    g[CPU_RAX] = 11001;
    return;
  }
  if (name && strcmp(name, "freeaddrinfo") == 0) {
    g[CPU_RAX] = 0; return;
  }
  if ((name && strcmp(name, "gethostbyname") == 0) || (!name && ord == 52)) {
    tls_wsa_err = 11001;
    g[CPU_RAX] = 0; return;
  }
  if ((name && strcmp(name, "htons") == 0) || (!name && ord == 9)) {
    uint16_t v = (uint16_t)g[CPU_RCX];
    g[CPU_RAX] = (uint16_t)((v >> 8) | (v << 8)); return;
  }
  if ((name && strcmp(name, "inet_addr") == 0) || (!name && ord == 11)) {
    char s[64] = {0};
    if (g[CPU_RCX]) hostRead(m30GlueHostRt(rt->glue), g[CPU_RCX], s, sizeof s - 1);
    unsigned a = 0, b = 0, c = 0, d = 0;
    if (sscanf(s, "%u.%u.%u.%u", &a, &b, &c, &d) == 4 && a < 256 && b < 256 && c < 256 && d < 256) {
      g[CPU_RAX] = (uint32_t)(a | (b << 8) | (c << 16) | (d << 24));
    } else {
      g[CPU_RAX] = 0xffffffffu; // INADDR_NONE
    }
    return;
  }
  if ((name && strcmp(name, "__WSAFDIsSet") == 0) || (!name && ord == 151)) {
    g[CPU_RAX] = 0; return;
  }
  if ((name && strcmp(name, "socket") == 0) || (!name && ord == 23)) {
    tls_wsa_err = 10051; // WSAENETUNREACH
    g[CPU_RAX] = ~0ull; // INVALID_SOCKET
    return;
  }
  if ((name && strcmp(name, "closesocket") == 0) || (!name && ord == 3)) {
    tls_wsa_err = 0; g[CPU_RAX] = 0; return;
  }
  // Other Winsock2 calls (bind, connect, send, recv, select, ioctlsocket, setsockopt, etc.) -> SOCKET_ERROR offline
  tls_wsa_err = 10051; // WSAENETUNREACH
  g[CPU_RAX] = (uint64_t)(uint32_t)-1;
}

static uint64_t wasapi_create_enumerator(XnRuntime *rt);

static void fmt_guid_le(const uint8_t b[16], char out[40]) {
  uint32_t d1 = 0; uint16_t d2 = 0, d3 = 0;
  memcpy(&d1, b, 4); memcpy(&d2, b + 4, 2); memcpy(&d3, b + 6, 2);
  snprintf(out, 40, "%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
           d1, d2, d3, b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
}

static void dyn_com_core(XnRuntime *rt, cpu_ctx *ctx, uint64_t caller,
                         const char *dll, const char *name, uint32_t ord) {
  (void)caller; (void)dll; (void)ord;
  uint64_t *g = cpu_ctx_gpr(ctx);
  if (strcmp(name, "CoCreateInstance") == 0) {
    // CoCreateInstance(rclsid=RCX, pUnkOuter=RDX, dwClsContext=R8, riid=R9, ppv=[RSP+0x28])
    uint64_t ppv_va = 0;
    hostRead(m30GlueHostRt(rt->glue), g[CPU_RSP] + 0x28, &ppv_va, 8);
    uint64_t zero = 0;
    if (ppv_va) hostWrite(m30GlueHostRt(rt->glue), ppv_va, &zero, 8);
    uint8_t clsid[16] = {0}, iid[16] = {0};
    if (g[CPU_RCX]) hostRead(m30GlueHostRt(rt->glue), g[CPU_RCX], clsid, 16);
    if (g[CPU_R9])  hostRead(m30GlueHostRt(rt->glue), g[CPU_R9], iid, 16);
    char cs[40], is[40];
    fmt_guid_le(clsid, cs);
    fmt_guid_le(iid, is);
    if (strcmp(cs, "bcde0395-e52f-467c-8e3d-c4579291692e") == 0) {
      if (!ppv_va) { g[CPU_RAX] = (uint64_t)(uint32_t)E_POINTER; return; }
      // CLSID_MMDeviceEnumerator -> WASAPI COM proxy backed by XnAudioRing + CoreAudio
      uint64_t enum_va = wasapi_create_enumerator(rt);
      hostWrite(m30GlueHostRt(rt->glue), ppv_va, &enum_va, 8);
      static _Atomic uint32_t wasapi_cci_log = 0;
      uint32_t lc = atomic_fetch_add_explicit(&wasapi_cci_log, 1, memory_order_relaxed);
      if (lc < 4u) {
        rt_log("CoCreateInstance(CLSID_MMDeviceEnumerator, iid=%s) -> S_OK proxy=0x%llx",
               is, (unsigned long long)enum_va);
      } else if (lc == 4u) {
        rt_log("CoCreateInstance(CLSID_MMDeviceEnumerator): further repetitive calls suppressed");
      }
      g[CPU_RAX] = 0;
      return;
    }
    rt_log("CoCreateInstance(clsid=%s, iid=%s) -> REGDB_E_CLASSNOTREG", cs, is);
    g[CPU_RAX] = 0x80040154u; // REGDB_E_CLASSNOTREG
    return;
  }
  if (strcmp(name, "CoCreateGuid") == 0) {
    if (g[CPU_RCX]) {
      static _Atomic uint64_t seq = 0x1000;
      uint64_t v[2] = {0x584e415449564500ull ^ atomic_fetch_add(&seq, 1), clock_gettime_nsec_np(CLOCK_UPTIME_RAW)};
      hostWrite(m30GlueHostRt(rt->glue), g[CPU_RCX], v, 16);
    }
    g[CPU_RAX] = 0; return;
  }
  if (strcmp(name, "StringFromGUID2") == 0) {
    uint8_t b[16] = {0};
    if (g[CPU_RCX]) hostRead(m30GlueHostRt(rt->glue), g[CPU_RCX], b, 16);
    uint32_t d1 = 0; uint16_t d2 = 0, d3 = 0;
    memcpy(&d1, b, 4); memcpy(&d2, b + 4, 2); memcpy(&d3, b + 6, 2);
    char s[48];
    snprintf(s, sizeof s, "{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
             d1, d2, d3, b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
    int cch = (int)(uint32_t)g[CPU_R8];
    int need = (int)strlen(s) + 1;
    if (g[CPU_RDX] && cch >= need) {
      uint16_t w[48];
      for (int i = 0; i < need; i++) w[i] = (uint16_t)(unsigned char)s[i];
      hostWrite(m30GlueHostRt(rt->glue), g[CPU_RDX], w, (size_t)need * 2);
      g[CPU_RAX] = (uint64_t)need;
    } else {
      g[CPU_RAX] = 0;
    }
    return;
  }
  // CoInitializeEx, CoUninitialize, CoTaskMemFree, PropVariantClear -> S_OK
  g[CPU_RAX] = 0;
}

static void dyn_env_and_fmt(XnRuntime *rt, cpu_ctx *ctx, uint64_t caller,
                            const char *dll, const char *name, uint32_t ord) {
  (void)caller; (void)dll; (void)ord;
  uint64_t *g = cpu_ctx_gpr(ctx);
  HostRt *hrt = m30GlueHostRt(rt->glue);
  if (strcmp(name, "_putenv_s") == 0) { g[CPU_RAX] = 0; return; }
  if (strcmp(name, "SetEnvironmentVariableA") == 0 || strcmp(name, "SetEnvironmentVariableW") == 0) { g[CPU_RAX] = 1; return; }
  if (strcmp(name, "GetEnvironmentVariableA") == 0 || strcmp(name, "GetEnvironmentVariableW") == 0) {
    osSetLastError(203); // ERROR_ENVVAR_NOT_FOUND
    g[CPU_RAX] = 0; return;
  }
  if (strcmp(name, "FormatMessageW") == 0) {
    // (dwFlags, lpSource, dwMessageId, dwLanguageId, lpBuffer=[RSP+0x28], nSize=[RSP+0x30], Arguments=[RSP+0x38])
    uint64_t buf_va = 0, nsz = 0;
    hostRead(hrt, g[CPU_RSP] + 0x28, &buf_va, 8);
    hostRead(hrt, g[CPU_RSP] + 0x30, &nsz, 8);
    const char *msg = "HRESULT error";
    size_t len = strlen(msg);
    if (buf_va && nsz > len) {
      uint16_t w[32];
      for (size_t i = 0; i <= len; i++) w[i] = (uint16_t)(unsigned char)msg[i];
      hostWrite(hrt, buf_va, w, (len + 1) * 2);
      g[CPU_RAX] = len;
    } else {
      g[CPU_RAX] = 0;
    }
    return;
  }
  if (strcmp(name, "wcstombs_s") == 0) {
    // (size_t *pRet, char *mbstr, size_t sizeInBytes, const wchar_t *wcstr, size_t count=[RSP+0x28])
    uint64_t pret = g[CPU_RCX], dst = g[CPU_RDX], sz = g[CPU_R8], src = g[CPU_R9];
    size_t out_n = 0;
    if (dst && sz > 0) {
      char buf[512];
      size_t lim = sz - 1; if (lim >= sizeof buf) lim = sizeof buf - 1;
      size_t i = 0;
      for (; i < lim && src; i++) {
        uint16_t ch = 0;
        if (hostRead(hrt, src + i * 2, &ch, 2) != 0 || ch == 0) break;
        buf[i] = (ch < 128) ? (char)ch : '?';
      }
      buf[i] = '\0';
      hostWrite(hrt, dst, buf, i + 1);
      out_n = i + 1;
    }
    if (pret) hostWrite(hrt, pret, &out_n, 8);
    g[CPU_RAX] = 0; return;
  }
  g[CPU_RAX] = 0;
}

#include "xnative_xgr.inc"

static void xgr_slot_trampoline(cpu_ctx *ctx, void *user) {
  XnXgrSlot *xs = (XnXgrSlot *)user;
  XnRuntime *rt = g_rt;
  XnXgrIface *iface = &rt->xgr[xs->iface_idx];
  uint64_t *g = cpu_ctx_gpr(ctx);
  uint32_t slot = xs->slot;
  atomic_fetch_add_explicit(&rt_com_lane(rt)->thunks, 1, memory_order_relaxed);

  if (slot == 0) { // QueryInterface(this, riid, ppv)
    if (g[CPU_R8]) hostWrite(m30GlueHostRt(rt->glue), g[CPU_R8], &iface->obj_va, 8);
    g[CPU_RAX] = 0;
    return;
  }
  if (slot == 1) { g[CPU_RAX] = 2; return; } // AddRef
  if (slot == 2) { g[CPU_RAX] = 1; return; } // Release

  // IXThreadingImpl (073b7dcb-1fcf-4030-94be-e3c9eb623428)
  if (strcmp(iface->label, "IXThreadingImpl") == 0) {
    if (xgr_handle_threading(rt, slot, g)) return;
  }
  // IXUserImpl (01acd177-91f9-4763-a38e-ccbb55ce32e0 / eb9bf948-18dc-4d82-bbcc-40e0a809c4c0)
  if (strcmp(iface->label, "IXUserImpl") == 0) {
    if (xgr_handle_user(rt, slot, g)) return;
  }
  // IXUserGamertagImpl (cef4fac0-7676-4a94-a119-4c43f9eb5b74)
  if (strcmp(iface->label, "IXUserGamertagImpl") == 0) {
    if (slot == 3) { // GetGamertag(this, user, comp, size, buf, *used)
      uint64_t buf_va = xgr_stack_u64(rt, g[CPU_RSP], 5);
      uint64_t used_va = xgr_stack_u64(rt, g[CPU_RSP], 6);
      g[CPU_RAX] = (uint64_t)xgr_write_gamertag(rt, (uint32_t)g[CPU_R8], g[CPU_R9], buf_va, used_va);
      return;
    }
  }
  // IXUserDeviceImpl (0cc6a956-e7e1-4fdf-9341-9d5da649ebc8)
  if (strcmp(iface->label, "IXUserDeviceImpl") == 0) {
    if (slot == 3) { g[CPU_RAX] = XGR_E_USER_NOT_FOUND; return; }
    if (slot == 4) {
      uint64_t tok_va = xgr_stack_u64(rt, g[CPU_RSP], 5);
      uint64_t tok = 0x5544000000000000ull + atomic_fetch_add(&g_xgr_token, 1);
      if (tok_va) hostWrite(m30GlueHostRt(rt->glue), tok_va, &tok, 8);
      g[CPU_RAX] = 0; return;
    }
    if (slot == 5) { g[CPU_RAX] = 1; return; }
  }
  // IXGameSaveImpl (704c3f58-e629-4cc2-b197-30511b996fe2 / 1bfff3af-f14a-40a3-8e35-9ada906593f9)
  if (strcmp(iface->label, "IXGameSaveImpl") == 0) {
    if (xgr_handle_gamesave(rt, slot, g)) return;
  }
  // IXStoreImpl (0dd112ac-... / b09d803c-... / 2d42fea5-...)
  if (strcmp(iface->label, "IXStoreImpl") == 0) {
    if (xgr_handle_store(rt, slot, g)) return;
  }
  // IXNetworkingImpl (37e56907-2f10-41e8-b72f-36edb185331a / bf2346b2-39af-4658-b5ea-44713c7e83b3)
  if (strcmp(iface->label, "IXNetworkingImpl") == 0) {
    if (slot == 15) { // XNetworkingGetConnectivityHint(this, *hint) -> sizeof(XNetworkingConnectivityHint)==16, networkInitialized=1 @ +0x0c
      uint8_t hint[16] = {0};
      hint[12] = 1; // networkInitialized = true
      if (g[CPU_RDX]) hostWrite(m30GlueHostRt(rt->glue), g[CPU_RDX], hint, sizeof hint);
      static _Atomic uint32_t net_log = 0;
      if (atomic_fetch_add(&net_log, 1) < 3)
        rt_log("XGR IXNetworkingImpl::XNetworkingGetConnectivityHint -> S_OK (offline=None, initialized=1)");
      g[CPU_RAX] = 0; return;
    }
    if (slot == 16) { // XNetworkingRegisterConnectivityHintChanged(this, queue, ctx, cb, *token)
      uint64_t cb_ctx = g[CPU_R8], cb_rip = g[CPU_R9];
      uint64_t tok_va = 0;
      hostRead(m30GlueHostRt(rt->glue), g[CPU_RSP] + 0x28, &tok_va, 8);
      uint64_t tok = 0x4e45540000000001ull;
      if (tok_va) hostWrite(m30GlueHostRt(rt->glue), tok_va, &tok, 8);
      rt_log("XGR IXNetworkingImpl::RegisterConnectivityHintChanged(cb=0x%llx, ctx=0x%llx) -> S_OK (firing initial offline hint)",
             (unsigned long long)cb_rip, (unsigned long long)cb_ctx);
      if (cb_rip) {
        // Reserve 64 bytes at end of xgr_mem_va for offline XNetworkingConnectivityHint (initialized=1 @ +0x0c)
        uint64_t hint_va = rt->xgr_mem_va + 256 * 1024 - 64;
        uint8_t hint[64] = {0};
        hint[12] = 1; // networkInitialized = true
        hostWrite(m30GlueHostRt(rt->glue), hint_va, hint, sizeof hint);
        uint64_t cb_args[2] = {cb_ctx, hint_va};
        rt_cpu_call(rt, m30GlueHostRt(rt->glue), cb_rip, cb_args, 2, NULL);
      }
      g[CPU_RAX] = 0; return;
    }
    if (slot == 17) { // XNetworkingUnregisterConnectivityHintChanged
      g[CPU_RAX] = 1; return;
    }
  }
  // IXDisplayImpl (03f0fe74-fdd9-4e5c-b630-f9339c47acc5 / 35f07670-706e-4bfb-9476-090798c5ebf3)
  if (strcmp(iface->label, "IXDisplayImpl") == 0) {
    if (slot == 4) { // XDisplayTryEnableHdrMode(this, pref, *info) -> XDisplayHdrModeResult (2 = Disabled/SDR)
      XnHdrInfo info;
      const uint32_t answer = xnHdrAnswer(rt->hdr_nits, &info);
      if (g[CPU_R8]) hostWrite(m30GlueHostRt(rt->glue), g[CPU_R8], &info, sizeof info);
      if (answer == 1u) rt_log("[HDR] the game asked for HDR (preference %u): enabled, up to %.0f nits", (uint32_t)g[CPU_RDX], (double)rt->hdr_nits);
      else rt_log("XGR IXDisplayImpl::XDisplayTryEnableHdrMode -> Disabled (2, SDR)");
      g[CPU_RAX] = answer; return;
    }
  }
  // IXPersistentLocalStorageImpl (41a4e10c-5a7e-41d9-8c37-37bde62a07d6)
  if (strcmp(iface->label, "IXPersistentLocalStorageImpl") == 0) {
    if (slot == 4) { // XPersistentLocalStorageGetPath(this, pathSize, char *path, size_t *used)
      // With a trailing separator: the game appends names directly (without it, T:\pls + "settings" -> T:\plssettings,
      // which is not where seed_save_snapshot puts a saved profile).
      const char *pls = "T:\\pls\\";
      char host_pls[512];
      snprintf(host_pls, sizeof host_pls, "%s/pls", rt->temp_dir ? rt->temp_dir : "data/t_drive");
      mkdir(host_pls, 0755);
      size_t len = strlen(pls) + 1;
      if (g[CPU_R8] && g[CPU_RDX] >= len) hostWrite(m30GlueHostRt(rt->glue), g[CPU_R8], pls, len);
      if (g[CPU_R9]) hostWrite(m30GlueHostRt(rt->glue), g[CPU_R9], &len, 8);
      rt_log("XGR IXPersistentLocalStorageImpl::GetPath -> S_OK ('%s')", pls);
      g[CPU_RAX] = 0; return;
    }
  }
  // IXSystemImpl (b884675d-b738-4a9c-815d-9a9a1e0c6c9b)
  if (strcmp(iface->label, "IXSystemImpl") == 0) {
    if (slot == 3) { // XSystemGetAnalyticsInfo(this, XSystemAnalyticsInfo *ret) -> returns ret in RAX!
      struct {
        uint16_t os[4];
        uint16_t host[4];
        char family[64];
        char form[64];
      } info;
      memset(&info, 0, sizeof info);
      info.os[0] = 10; info.os[1] = 0; info.os[2] = 22621; info.os[3] = 1;
      info.host[0] = 10; info.host[1] = 0; info.host[2] = 22621; info.host[3] = 1;
      snprintf(info.family, sizeof info.family, "Xbox");
      snprintf(info.form, sizeof info.form, "%s", rt_console_form_name());
      if (g[CPU_RDX]) hostWrite(m30GlueHostRt(rt->glue), g[CPU_RDX], &info, sizeof info);
      rt_log("XGR IXSystemImpl::GetAnalyticsInfo -> '%s' (ret=0x%llx)", rt_console_form_name(), (unsigned long long)g[CPU_RDX]);
      g[CPU_RAX] = g[CPU_RDX]; return;
    }
    if (slot == 4) { // XSystemGetDeviceType: 6 Lockhart, 7 Anaconda; follows ConsoleMode
      uint64_t dt = g_console_mode == 0x64u ? 7u : 6u;
      rt_log("XGR IXSystemImpl::GetDeviceType -> %s (%llu)", dt == 7u ? "XboxScarlettAnaconda" : "XboxScarlettLockhart",
             (unsigned long long)dt);
      g[CPU_RAX] = dt; return;
    }
  }
  // IXSystemLiveImpl (1861cf2e-e18b-4834-a9f5-b4a4e6efb4cf)
  if (strcmp(iface->label, "IXSystemXboxLiveImpl") == 0) {
    if (slot == 4) { // GetLiveSandboxId(this, size, char *buf, size_t *used)
      const char *sb = "RETAIL";
      size_t len = strlen(sb) + 1;
      if (g[CPU_R8] && g[CPU_RDX] >= len) hostWrite(m30GlueHostRt(rt->glue), g[CPU_R8], sb, len);
      if (g[CPU_R9]) hostWrite(m30GlueHostRt(rt->glue), g[CPU_R9], &len, 8);
      rt_log("XGR IXSystemXboxLiveImpl::GetXboxLiveSandboxId -> S_OK ('%s')", sb);
      g[CPU_RAX] = 0; return;
    }
  }
  // IXPackageImpl (af406016-e850-4aa8-a88d-2f3dcb9dac7e / 0b9d556e-...)
  if (strcmp(iface->label, "IXPackageImpl") == 0) {
    if (xgr_handle_package(rt, slot, g)) return;
  }
  uint64_t caller = 0;
  hostRead(m30GlueHostRt(rt->glue), g[CPU_RSP], &caller, 8);
  OsModule *m = osModuleAt(&rt->space, caller);
  rt_log("XGR CALL %s slot=%u caller=0x%llx (%s+0x%llx) rdx=0x%llx r8=0x%llx r9=0x%llx -> S_OK",
         iface->label, slot, (unsigned long long)caller, m ? m->name : "?",
         m ? (unsigned long long)(caller - m->base) : 0ull,
         (unsigned long long)g[CPU_RDX], (unsigned long long)g[CPU_R8], (unsigned long long)g[CPU_R9]);
  g[CPU_RAX] = 0;
}

static void dyn_xgr_query_api_impl(XnRuntime *rt, cpu_ctx *ctx, uint64_t caller,
                                   const char *dll, const char *name, uint32_t ord) {
  (void)caller; (void)dll; (void)name; (void)ord;
  uint64_t *g = cpu_ctx_gpr(ctx);
  uint64_t clsid_va = g[CPU_RCX], iid_va = g[CPU_RDX], ppv_va = g[CPU_R8];
  uint8_t clsid[16] = {0}, iid[16] = {0};
  if (clsid_va) hostRead(m30GlueHostRt(rt->glue), clsid_va, clsid, 16);
  if (iid_va)   hostRead(m30GlueHostRt(rt->glue), iid_va, iid, 16);

  pthread_mutex_lock(&rt->dyn_mu);
  for (uint32_t i = 0; i < rt->nxgr; i++) {
    if (memcmp(rt->xgr[i].clsid, clsid, 16) == 0 && memcmp(rt->xgr[i].iid, iid, 16) == 0) {
      uint64_t obj = rt->xgr[i].obj_va;
      pthread_mutex_unlock(&rt->dyn_mu);
      if (ppv_va) hostWrite(m30GlueHostRt(rt->glue), ppv_va, &obj, 8);
      g[CPU_RAX] = 0;
      return;
    }
  }
  if (rt->nxgr >= XGR_MAX_IFACES) { pthread_mutex_unlock(&rt->dyn_mu); g[CPU_RAX] = (uint64_t)(uint32_t)E_OUTOFMEMORY; return; }
  if (!rt->xgr_mem_va) {
    if (memReserve(rt->mem, 0, 256 * 1024, MEM_PAGE, MEM_LO, MEM_HI, &rt->xgr_mem_va) != MEM_OK ||
        memCommit(rt->mem, rt->xgr_mem_va, 256 * 1024, MEM_R | MEM_W, 0) != MEM_OK) {
      pthread_mutex_unlock(&rt->dyn_mu); g[CPU_RAX] = (uint64_t)(uint32_t)E_OUTOFMEMORY; return;
    }
    rt->xgr_mem_off = 0;
  }
  uint32_t idx = rt->nxgr++;
  XnXgrIface *iface = &rt->xgr[idx];
  memset(iface, 0, sizeof *iface);
  memcpy(iface->clsid, clsid, 16);
  memcpy(iface->iid, iid, 16);
  char gstr_c[40], gstr_i[40];
  fmt_guid_le(clsid, gstr_c);
  fmt_guid_le(iid, gstr_i);
  if (strcmp(gstr_i, "073b7dcb-1fcf-4030-94be-e3c9eb623428") == 0) snprintf(iface->label, sizeof iface->label, "IXThreadingImpl");
  else if (strcmp(gstr_c, "37e56907-2f10-41e8-b72f-36edb185331a") == 0 ||
           strcmp(gstr_i, "bf2346b2-39af-4658-b5ea-44713c7e83b3") == 0) snprintf(iface->label, sizeof iface->label, "IXNetworkingImpl");
  else if (strcmp(gstr_i, "01acd177-91f9-4763-a38e-ccbb55ce32e0") == 0 ||
           strcmp(gstr_i, "eb9bf948-18dc-4d82-bbcc-40e0a809c4c0") == 0) snprintf(iface->label, sizeof iface->label, "IXUserImpl");
  else if (strcmp(gstr_i, "cef4fac0-7676-4a94-a119-4c43f9eb5b74") == 0) snprintf(iface->label, sizeof iface->label, "IXUserGamertagImpl");
  else if (strcmp(gstr_i, "0cc6a956-e7e1-4fdf-9341-9d5da649ebc8") == 0 ||
           strcmp(gstr_c, "7d824997-10dc-45ab-86b7-2737767c0bf1") == 0) snprintf(iface->label, sizeof iface->label, "IXUserDeviceImpl");
  else if (strcmp(gstr_i, "8ca467f7-22e8-4096-8456-bb8aa13f79d8") == 0) snprintf(iface->label, sizeof iface->label, "IXErrorImpl");
  else if (strcmp(gstr_i, "3720de07-e8e4-44a3-ad32-b359e8adbe55") == 0 ||
           strcmp(gstr_c, "af406016-e850-4aa8-a88d-2f3dcb9dac7e") == 0) snprintf(iface->label, sizeof iface->label, "IXPackageImpl");
  else if (strcmp(gstr_i, "35f07670-706e-4bfb-9476-090798c5ebf3") == 0 ||
           strcmp(gstr_c, "03f0fe74-fdd9-4e5c-b630-f9339c47acc5") == 0) snprintf(iface->label, sizeof iface->label, "IXDisplayImpl");
  else if (strcmp(gstr_i, "41a4e10c-5a7e-41d9-8c37-37bde62a07d6") == 0 ||
           strcmp(gstr_c, "f4faf4d4-2d04-4fce-b3e0-474a713a3e84") == 0) snprintf(iface->label, sizeof iface->label, "IXPersistentLocalStorageImpl");
  else if (strcmp(gstr_i, "b884675d-b738-4a9c-815d-9a9a1e0c6c9b") == 0) snprintf(iface->label, sizeof iface->label, "IXSystemImpl");
  else if (strcmp(gstr_i, "1861cf2e-e18b-4834-a9f5-b4a4e6efb4cf") == 0 ||
           strcmp(gstr_c, "e349bd1a-fc20-4e40-b99c-4178cc6b409f") == 0) snprintf(iface->label, sizeof iface->label, "IXSystemXboxLiveImpl");
  else if (strcmp(gstr_i, "704c3f58-e629-4cc2-b197-30511b996fe2") == 0 ||
           strcmp(gstr_i, "1bfff3af-f14a-40a3-8e35-9ada906593f9") == 0 ||
           strcmp(gstr_c, "704c3f58-e629-4cc2-b197-30511b996fe2") == 0) snprintf(iface->label, sizeof iface->label, "IXGameSaveImpl");
  else if (strcmp(gstr_i, "b09d803c-2414-4a05-82c6-66dfdc9e9a44") == 0 ||
           strcmp(gstr_i, "2d42fea5-e71d-4b76-97cd-c50afbb3ae5d") == 0 ||
           strcmp(gstr_c, "0dd112ac-7c24-448c-b92b-3960fb5bd30c") == 0) snprintf(iface->label, sizeof iface->label, "IXStoreImpl");
  else snprintf(iface->label, sizeof iface->label, "XGR(%s)", gstr_i);

  iface->vtbl_va = rt->xgr_mem_va + rt->xgr_mem_off;
  rt->xgr_mem_off += XGR_MAX_SLOTS * 8ull;
  iface->obj_va = rt->xgr_mem_va + rt->xgr_mem_off;
  rt->xgr_mem_off += 64ull;

  uint64_t vtbl[XGR_MAX_SLOTS];
  for (uint32_t s = 0; s < XGR_MAX_SLOTS; s++) {
    iface->slots[s] = (XnXgrSlot){.iface_idx = idx, .slot = s};
    uint64_t tva = XGR_THUNK_BASE + ((uint64_t)idx * XGR_MAX_SLOTS + s) * HOST_STRIDE;
    cpu_aot_add_thunk2(rt->aot, tva, xgr_slot_trampoline, &iface->slots[s]);
    vtbl[s] = tva;
  }
  hostWrite(m30GlueHostRt(rt->glue), iface->vtbl_va, vtbl, sizeof vtbl);
  hostWrite(m30GlueHostRt(rt->glue), iface->obj_va, &iface->vtbl_va, 8);
  uint64_t obj = iface->obj_va;
  pthread_mutex_unlock(&rt->dyn_mu);

  rt_log("QueryApiImpl(%s, %s) -> %s @ 0x%llx", gstr_c, gstr_i, iface->label, (unsigned long long)obj);
  if (ppv_va) hostWrite(m30GlueHostRt(rt->glue), ppv_va, &obj, 8);
  g[CPU_RAX] = 0;
}

// ---- Reusable Validated & Recycled Guest COM Proxy Engine ----
// First 256 KiB of com_slab_va holds shared vtables + static metadata (e.g. GameInputDeviceInfo).
// Remaining space holds COM_MAX_ENTRIES 64-byte guest objects with host-side validation, interning, and free-list recycling.
#define COM_VTBL_RESERVE (256ull * 1024ull)

static void com_ensure_slab_locked(XnRuntime *rt) {
  if (rt->com_slab_va) return;
  rt->com_slab_size = COM_VTBL_RESERVE + (uint64_t)COM_MAX_ENTRIES * COM_OBJ_SIZE;
  if (memReserve(rt->mem, 0, rt->com_slab_size, MEM_PAGE, MEM_LO, MEM_HI, &rt->com_slab_va) != MEM_OK ||
      memCommit(rt->mem, rt->com_slab_va, rt->com_slab_size, MEM_R | MEM_W, 0) != MEM_OK) {
    rt_log("FATAL: failed to allocate COM proxy slab");
    abort();
  }
  rt->com_vtbl_off = 0;
  rt->com_entries = calloc(COM_MAX_ENTRIES, sizeof(XnComEntry));
  rt->com_nentries = 0;
  rt->com_free_head = UINT32_MAX;
  rt->com_free_tail = UINT32_MAX;
  rt->com_free_count = 0;
  xnComListsInit(&rt->com_lists);
  atomic_store_explicit(&rt->com_objs_base, rt->com_slab_va + COM_VTBL_RESERVE, memory_order_release);
}

static void com_enqueue_free_locked(XnRuntime *rt, uint32_t idx) {
  rt->com_entries[idx].next_free = UINT32_MAX;
  if (rt->com_free_tail != UINT32_MAX) rt->com_entries[rt->com_free_tail].next_free = idx;
  else rt->com_free_head = idx;
  rt->com_free_tail = idx;
  rt->com_free_count++;
}

static uint32_t com_slot_index(const XnRuntime *rt, uint64_t va) {
  uint64_t base = atomic_load_explicit(&rt->com_objs_base, memory_order_acquire);
  uint64_t delta = va - base;
  if (!base || delta % COM_OBJ_SIZE || delta / COM_OBJ_SIZE >= COM_MAX_ENTRIES) return UINT32_MAX;
  return (uint32_t)(delta / COM_OBJ_SIZE);
}

static void com_unpin_proxy(XnRuntime *rt, uint32_t idx) {
  if (idx == UINT32_MAX) return;
  XnComEntry *e = &rt->com_entries[idx];
  if (!xnComDrop(e)) return;
  // Lists occupy multiple contiguous slots: they wait in a FIFO of their own, never in the single-slot one.
  os_unfair_lock_lock(&rt->com_mu);
  if (e->kind == COM_KIND_D3D_LIST) xnComListGive(rt->com_entries, &rt->com_lists, idx);
  else com_enqueue_free_locked(rt, idx);
  os_unfair_lock_unlock(&rt->com_mu);
}

static void *com_unwrap_proxy_pin(XnRuntime *rt, uint64_t obj_va, XnComKind expected_kind, uint32_t *out_idx) {
  *out_idx = UINT32_MAX;
  uint32_t idx = com_slot_index(rt, obj_va);
  if (idx == UINT32_MAX) return NULL;
  // The slab is fixed for the runtime's lifetime. Unallocated slots and
  // command-list padding have zero pins and cannot admit a caller.
  XnComEntry *e = &rt->com_entries[idx];
  if (!xnComTryPin(e)) return NULL;
  if (!e->host_ptr || (expected_kind != COM_KIND_NONE && e->kind != (uint32_t)expected_kind)) {
    com_unpin_proxy(rt, idx);
    return NULL;
  }
  *out_idx = idx;
  return e->host_ptr;
}

static void *com_unwrap_proxy(XnRuntime *rt, uint64_t obj_va, XnComKind expected_kind) {
  uint32_t idx;
  void *hp = com_unwrap_proxy_pin(rt, obj_va, expected_kind, &idx);
  com_unpin_proxy(rt, idx);
  return hp;
}

static uint32_t com_proxy_addref(XnRuntime *rt, uint64_t obj_va) {
  uint32_t idx = com_slot_index(rt, obj_va);
  if (idx == UINT32_MAX) return 0;
  os_unfair_lock_lock(&rt->com_mu);
  XnComEntry *e = &rt->com_entries[idx];
  uint32_t rc = xnComIsOpen(e) ? ++e->refs : 0;
  os_unfair_lock_unlock(&rt->com_mu);
  return rc;
}

static uint32_t com_release_slot(XnRuntime *rt, uint64_t obj_va, int counted, int *out_freed) {
  if (out_freed) *out_freed = 0;
  uint32_t idx = com_slot_index(rt, obj_va);
  if (idx == UINT32_MAX) return 0;
  XnComEntry *e = &rt->com_entries[idx];
  uint32_t rc = 0;
  int freed = 0;
  os_unfair_lock_lock(&rt->com_mu);
  if (xnComIsOpen(e)) {
    if (counted && e->refs > 1u) rc = --e->refs;
    else {
      xnComClose(e);
      freed = 1;
    }
  }
  os_unfair_lock_unlock(&rt->com_mu);
  if (freed) {
    uint64_t zeros[8] = {0};
    hostWrite(m30GlueHostRt(rt->glue), obj_va, zeros, sizeof zeros);
    com_unpin_proxy(rt, idx);
    if (out_freed) *out_freed = 1;
  }
  return rc;
}

static void com_release_proxy(XnRuntime *rt, uint64_t obj_va) {
  com_release_slot(rt, obj_va, 0, NULL);
}

static uint32_t com_proxy_release(XnRuntime *rt, uint64_t obj_va, int *out_freed) {
  return com_release_slot(rt, obj_va, 1, out_freed);
}

static int com_is_sret_slot(uint32_t kind, uint32_t slot);
static int d3d_slot_pretrap(XnRuntime *rt, cpu_ctx *ctx, uint32_t kind, uint32_t slot);

static void com_slot_trampoline(cpu_ctx *ctx, void *user) {
  XnComSlot *cs = (XnComSlot *)user;
  XnRuntime *rt = g_rt;
  uint64_t *g = cpu_ctx_gpr(ctx);
  // Bracket the entire COM thunk (from before the first com_entries pin through the final
  // unpin) under the admission gate so normal headless teardown never frees com_entries or
  // rt while a detached CreateThread guest worker is still in a COM dispatch.
  XnComLane *lane = rt ? rt_com_lane(rt) : NULL;
  if (!lane || !xnComEnter(lane)) {
    g[CPU_RAX] = 0;
    return;
  }
  // a refused or unknown slot of a gated D3D12 kind traps here (SLOT_UNKNOWN, E_NOTIMPL in RAX) before
  // receiver validation, so its register shape (C sret included) cannot turn the trap into E_INVALIDARG. Admitted
  // slots return 0 untouched and keep the exact path below.
  if (d3d_slot_pretrap(rt, ctx, cs->kind, cs->slot)) {
    atomic_fetch_add_explicit(&lane->thunks, 1, memory_order_relaxed);
    rt_pso_exec_leave(rt, lane);
    return;
  }
  uint64_t obj_va = g[CPU_RCX];
  void *host_ptr = NULL;
  uint32_t pinned_idx = UINT32_MAX;
  if (com_is_sret_slot(cs->kind, cs->slot)) {
    // Auto-detect C sret (RCX=&ret, RDX=This) vs C++ sret (RCX=This, RDX=&ret)
    host_ptr = com_unwrap_proxy_pin(rt, g[CPU_RDX], (XnComKind)cs->kind, &pinned_idx);
    if (host_ptr) {
      obj_va = g[CPU_RDX];
    } else {
      host_ptr = com_unwrap_proxy_pin(rt, g[CPU_RCX], (XnComKind)cs->kind, &pinned_idx);
      if (host_ptr) {
        // Normalize to C-style (RCX=&ret, RDX=This) expected by bridge handlers
        uint64_t tmp = g[CPU_RCX]; g[CPU_RCX] = g[CPU_RDX]; g[CPU_RDX] = tmp;
        obj_va = g[CPU_RDX];
      }
    }
  } else {
    host_ptr = com_unwrap_proxy_pin(rt, obj_va, (XnComKind)cs->kind, &pinned_idx);
  }
  atomic_fetch_add_explicit(&lane->thunks, 1, memory_order_relaxed);
  if (!host_ptr) {
    rt_log("COM BAD THIS: kind=%u slot=%u rcx=0x%llx rdx=0x%llx", cs->kind, cs->slot,
           (unsigned long long)g[CPU_RCX], (unsigned long long)g[CPU_RDX]);
    g[CPU_RAX] = (uint64_t)(uint32_t)E_INVALIDARG;
    rt_pso_exec_leave(rt, lane);
    return;
  }
  XnComKindInfo *ki = &rt->com_kinds[cs->kind];
  const uint64_t span_t0 = xnSpanT0();
  if (ki->fn) ki->fn(rt, ctx, cs->kind, cs->slot, obj_va, host_ptr);
  else g[CPU_RAX] = (uint64_t)(uint32_t)E_NOTIMPL;
  if (__builtin_expect(span_t0 != 0, 0)) xnPassTraceCall(ki->name ? ki->name : "?", cs->slot, cs->kind == COM_KIND_D3D_QUEUE, span_t0, xnProfNowNs());
  com_unpin_proxy(rt, pinned_idx);
  rt_pso_exec_leave(rt, lane);
}

static void com_register_kind_locked(XnRuntime *rt, XnComKind kind, const char *name, uint32_t nslots, XnComDispatchFn fn) {
  com_ensure_slab_locked(rt);
  if (rt->com_kinds[kind].vtbl_va) return;
  if (nslots > COM_MAX_SLOTS) nslots = COM_MAX_SLOTS;
  XnComKindInfo *ki = &rt->com_kinds[kind];
  ki->name = name;
  ki->nslots = nslots;
  ki->fn = fn;
  rt->com_vtbl_off = (rt->com_vtbl_off + 15ull) & ~15ull;
  ki->vtbl_va = rt->com_slab_va + rt->com_vtbl_off;
  rt->com_vtbl_off += (uint64_t)nslots * 8ull;
  uint64_t vtbl[COM_MAX_SLOTS];
  for (uint32_t s = 0; s < nslots; s++) {
    ki->slots[s] = (XnComSlot){.kind = (uint32_t)kind, .slot = s};
    uint64_t tva = COM_THUNK_BASE + ((uint64_t)kind * COM_MAX_SLOTS + s) * HOST_STRIDE;
    cpu_aot_add_thunk2(rt->aot, tva, com_slot_trampoline, &ki->slots[s]);
    vtbl[s] = tva;
  }
  hostWrite(m30GlueHostRt(rt->glue), ki->vtbl_va, vtbl, (uint64_t)nslots * 8ull);
}

static uint64_t com_alloc_proxy_locked(XnRuntime *rt, XnComKind kind, void *host_ptr, const uint64_t inline_words[6], int intern) {
  com_ensure_slab_locked(rt);
  if (intern && host_ptr) {
    for (uint32_t i = 0; i < rt->com_nentries; i++) {
      if (xnComIsOpen(&rt->com_entries[i]) && rt->com_entries[i].kind == (uint32_t)kind &&
          rt->com_entries[i].host_ptr == host_ptr) {
        return rt->com_entries[i].obj_va;
      }
    }
  }
  uint32_t idx;
  if (kind == COM_KIND_D3D_LIST) {
    // Console ID3D12GraphicsCommandList inline state extends past +0x564 (up to ~0x960);
    // reserve 4096 bytes (64 contiguous slots) so title inline writes never clobber adjacent proxies.
    idx = xnComListTake(rt->com_entries, &rt->com_lists, &rt->com_nentries, COM_MAX_ENTRIES);
    if (idx == UINT32_MAX) {
      rt_log("FATAL: COM proxy table exhausted for D3D_LIST (%u places used, %llu lists made, %llu released)", rt->com_nentries,
             (unsigned long long)rt->com_lists.made, (unsigned long long)rt->com_lists.released);
      return 0;
    }
    uint8_t zbuf[XN_COM_LIST_SLOTS * COM_OBJ_SIZE] = {0};
    hostWrite(m30GlueHostRt(rt->glue), rt->com_objs_base + (uint64_t)idx * COM_OBJ_SIZE, zbuf, sizeof zbuf);
  } else if (rt->com_free_head != UINT32_MAX &&
             (rt->com_free_count >= 1024u || rt->com_nentries >= COM_MAX_ENTRIES)) {
    idx = rt->com_free_head;
    rt->com_free_head = rt->com_entries[idx].next_free;
    if (rt->com_free_head == UINT32_MAX) rt->com_free_tail = UINT32_MAX;
    if (rt->com_free_count) rt->com_free_count--;
  } else if (rt->com_nentries < COM_MAX_ENTRIES) {
    idx = rt->com_nentries++;
  } else {
    rt_log("FATAL: COM proxy table exhausted (%u live)", COM_MAX_ENTRIES);
    return 0;
  }
  uint64_t obj_va = rt->com_objs_base + (uint64_t)idx * COM_OBJ_SIZE;
  uint64_t words[8] = {0};
  words[0] = rt->com_kinds[kind].vtbl_va;
  words[1] = (uint64_t)idx; // validated slot index (never raw host pointer!)
  if (inline_words) memcpy(&words[2], inline_words, 6 * sizeof(uint64_t));
  hostWrite(m30GlueHostRt(rt->glue), obj_va, words, sizeof words);
  xnComPublish(&rt->com_entries[idx], (uint32_t)kind, host_ptr, obj_va);
  return obj_va;
}

static uint64_t com_alloc_proxy(XnRuntime *rt, XnComKind kind, void *host_ptr, const uint64_t inline_words[6]) {
  os_unfair_lock_lock(&rt->com_mu);
  uint64_t va = com_alloc_proxy_locked(rt, kind, host_ptr, inline_words, 0);
  os_unfair_lock_unlock(&rt->com_mu);
  return va;
}

// ---- Guest COM Proxies for GameInput (IGameInput, IGameInputDevice, IGameInputReading) ----
static void com_dispatch_gameinput(XnRuntime *rt, cpu_ctx *ctx, uint32_t kind, uint32_t slot, uint64_t obj_va, void *host_ptr) {
  uint64_t *g = cpu_ctx_gpr(ctx);
  if (kind == COM_KIND_GAMEINPUT) {
    IGameInput *gi = (IGameInput *)host_ptr;
    switch (slot) {
      case 0: // QueryInterface(this, riid, ppv)
        if (!g[CPU_R8]) { g[CPU_RAX] = (uint64_t)(uint32_t)E_POINTER; return; }
        gi->v->AddRef(gi);
        hostWrite(m30GlueHostRt(rt->glue), g[CPU_R8], &obj_va, 8);
        g[CPU_RAX] = 0; return;
      case 1: g[CPU_RAX] = gi->v->AddRef(gi); return;
      case 2: { uint32_t rc = gi->v->Release(gi); if (rc == 0) com_release_proxy(rt, obj_va); g[CPU_RAX] = rc; return; }
      case 3: g[CPU_RAX] = gi->v->GetCurrentTimestamp(gi); return;
      case 4: { // GetCurrentReading(this, inputKind, device, **reading)
        IGameInputDevice *dev = (IGameInputDevice *)com_unwrap_proxy(rt, g[CPU_R8], COM_KIND_GI_DEVICE);
        IGameInputReading *rd = NULL;
        gfxShowInput();   // gfx_show_even.h
        rt_scene_step(rt, ctx);   // xnative_control.inc
        if (g[CPU_RDX] & GameInputKindGamepad) rt_fresh_input(rt);   // behind the hold of SHOW_EVEN 8
        HRESULT hr = gi->v->GetCurrentReading(gi, (uint32_t)g[CPU_RDX], dev, &rd);
        uint64_t out_va = (XN_SUCCEEDED(hr) && rd) ? com_alloc_proxy(rt, COM_KIND_GI_READING, rd, NULL) : 0;
        if (g[CPU_R9]) hostWrite(m30GlueHostRt(rt->glue), g[CPU_R9], &out_va, 8);
        g[CPU_RAX] = (uint64_t)(uint32_t)hr; return;
      }
      case 5: { // GetNextReading(this, refReading, inputKind, device, **reading)
        IGameInputReading *ref = (IGameInputReading *)com_unwrap_proxy(rt, g[CPU_RDX], COM_KIND_GI_READING);
        IGameInputDevice *dev = (IGameInputDevice *)com_unwrap_proxy(rt, g[CPU_R9], COM_KIND_GI_DEVICE);
        uint64_t pp_va = 0; hostRead(m30GlueHostRt(rt->glue), g[CPU_RSP] + 0x28, &pp_va, 8);
        IGameInputReading *rd = NULL;
        HRESULT hr = gi->v->GetNextReading(gi, ref, (uint32_t)g[CPU_R8], dev, &rd);
        uint64_t out_va = (XN_SUCCEEDED(hr) && rd) ? com_alloc_proxy(rt, COM_KIND_GI_READING, rd, NULL) : 0;
        if (pp_va) hostWrite(m30GlueHostRt(rt->glue), pp_va, &out_va, 8);
        g[CPU_RAX] = (uint64_t)(uint32_t)hr; return;
      }
      case 6: { // GetPreviousReading
        IGameInputReading *ref = (IGameInputReading *)com_unwrap_proxy(rt, g[CPU_RDX], COM_KIND_GI_READING);
        IGameInputDevice *dev = (IGameInputDevice *)com_unwrap_proxy(rt, g[CPU_R9], COM_KIND_GI_DEVICE);
        uint64_t pp_va = 0; hostRead(m30GlueHostRt(rt->glue), g[CPU_RSP] + 0x28, &pp_va, 8);
        IGameInputReading *rd = NULL;
        HRESULT hr = gi->v->GetPreviousReading(gi, ref, (uint32_t)g[CPU_R8], dev, &rd);
        uint64_t out_va = (XN_SUCCEEDED(hr) && rd) ? com_alloc_proxy(rt, COM_KIND_GI_READING, rd, NULL) : 0;
        if (pp_va) hostWrite(m30GlueHostRt(rt->glue), pp_va, &out_va, 8);
        g[CPU_RAX] = (uint64_t)(uint32_t)hr; return;
      }
      case 8:   // RegisterReadingCallback(this, dev, kind, thresh, ctx, cb, *token@+0x38)
      case 10:  // RegisterSystemButtonCallback(this, dev, filt, ctx, cb, *token@+0x30)
      case 11: { // RegisterKeyboardLayoutCallback(this, dev, ctx, cb, *token@+0x28)
        uint64_t tok_off = (slot == 8) ? 0x38 : (slot == 10) ? 0x30 : 0x28;
        uint64_t tok_va = 0;
        hostRead(m30GlueHostRt(rt->glue), g[CPU_RSP] + tok_off, &tok_va, 8);
        uint64_t tok = 0x4749000000000001ull + slot;
        if (tok_va) hostWrite(m30GlueHostRt(rt->glue), tok_va, &tok, 8);
        g[CPU_RAX] = 0; return;
      }
      case 9: { // RegisterDeviceCallback(this, dev, kind, statusFilter, enumKind, ctx@+0x30, cb@+0x38, *token@+0x40)
        uint32_t kind_mask = (uint32_t)g[CPU_R8];
        uint32_t status_filt = (uint32_t)g[CPU_R9];
        uint64_t enum_kind = 0, ctx_va = 0, cb_va = 0, tok_va = 0;
        HostRt *hrt = m30GlueHostRt(rt->glue);
        hostRead(hrt, g[CPU_RSP] + 0x28, &enum_kind, 8);
        hostRead(hrt, g[CPU_RSP] + 0x30, &ctx_va, 8);
        hostRead(hrt, g[CPU_RSP] + 0x38, &cb_va, 8);
        hostRead(hrt, g[CPU_RSP] + 0x40, &tok_va, 8);
        uint64_t tok = 0x4749000000000009ull + atomic_fetch_add(&g_xgr_token, 1);
        if (tok_va) hostWrite(hrt, tok_va, &tok, 8);
        rt_log("GameInput RegisterDeviceCallback(kind=0x%x filt=0x%x enum=%llu cb=0x%llx)",
               kind_mask, status_filt, (unsigned long long)enum_kind, (unsigned long long)cb_va);
        if ((kind_mask & GameInputKindGamepad) && cb_va && (enum_kind & 3u) != 0 && rt->guest_gi_gamepad_va) {
          uint64_t ts = gi->v->GetCurrentTimestamp(gi);
          uint64_t cb_args[6] = {
            tok, ctx_va, rt->guest_gi_gamepad_va, ts,
            (uint64_t)(GameInputDeviceConnected | GameInputDeviceInputEnabled), 0ull
          };
          rt_cpu_call(rt, hrt, cb_va, cb_args, 6, NULL);
        }
        g[CPU_RAX] = 0; return;
      }
      case 12: g[CPU_RAX] = 0; return; // StopCallback
      case 13: g[CPU_RAX] = 1; return; // UnregisterCallback -> TRUE
      case 15: { // CreateAggregateDevice(this, inputKind, **device)
        IGameInputDevice *dev = NULL;
        HRESULT hr = gi->v->CreateAggregateDevice(gi, (uint32_t)g[CPU_RDX], &dev);
        uint64_t out_va = (XN_SUCCEEDED(hr) && dev) ? com_alloc_proxy(rt, COM_KIND_GI_DEVICE, dev, NULL) : 0;
        if (g[CPU_R8]) hostWrite(m30GlueHostRt(rt->glue), g[CPU_R8], &out_va, 8);
        g[CPU_RAX] = (uint64_t)(uint32_t)hr; return;
      }
      case 16: { // FindDeviceFromId(this, *id[32], **device)
        uint8_t want[32] = {0};
        if (g[CPU_RDX]) hostRead(m30GlueHostRt(rt->glue), g[CPU_RDX], want, 32);
        uint8_t ours[32] = {0};
        hostRead(m30GlueHostRt(rt->glue), rt->guest_gi_devinfo_va + 0x20, ours, 32);
        if (rt->guest_gi_gamepad_va && memcmp(want, ours, 32) == 0) {
          if (rt->host_gi_gamepad) rt->host_gi_gamepad->v->AddRef(rt->host_gi_gamepad);
          if (g[CPU_R8]) hostWrite(m30GlueHostRt(rt->glue), g[CPU_R8], &rt->guest_gi_gamepad_va, 8);
          g[CPU_RAX] = 0;
        } else {
          uint64_t z = 0;
          if (g[CPU_R8]) hostWrite(m30GlueHostRt(rt->glue), g[CPU_R8], &z, 8);
          g[CPU_RAX] = (uint64_t)(uint32_t)GAMEINPUT_E_DEVICE_NOT_FOUND;
        }
        return;
      }
      case 17: case 18: case 19: { // FindDeviceFromObject / PlatformHandle / PlatformString
        uint64_t z = 0;
        if (g[CPU_R8]) hostWrite(m30GlueHostRt(rt->glue), g[CPU_R8], &z, 8);
        g[CPU_RAX] = (uint64_t)(uint32_t)GAMEINPUT_E_DEVICE_NOT_FOUND; return;
      }
      case 20: case 21: g[CPU_RAX] = 0; return; // EnableOemDeviceSupport, SetFocusPolicy
      default:
        rt_log("GameInput IGameInput unimpl slot=%u -> E_NOTIMPL", slot);
        g[CPU_RAX] = (uint64_t)(uint32_t)E_NOTIMPL; return;
    }
  } else if (kind == COM_KIND_GI_READING) {
    IGameInputReading *rd = (IGameInputReading *)host_ptr;
    switch (slot) {
      case 0:
        if (!g[CPU_R8]) { g[CPU_RAX] = (uint64_t)(uint32_t)E_POINTER; return; }
        rd->v->AddRef(rd);
        hostWrite(m30GlueHostRt(rt->glue), g[CPU_R8], &obj_va, 8);
        g[CPU_RAX] = 0; return;
      case 1: g[CPU_RAX] = rd->v->AddRef(rd); return;
      case 2: { uint32_t rc = rd->v->Release(rd); if (rc == 0) com_release_proxy(rt, obj_va); g[CPU_RAX] = rc; return; }
      case 3: g[CPU_RAX] = rd->v->GetInputKind(rd); return;
      case 4: g[CPU_RAX] = rd->v->GetSequenceNumber(rd, (uint32_t)g[CPU_RDX]); return;
      case 5: g[CPU_RAX] = rd->v->GetTimestamp(rd); return;
      case 6: { // GetDevice(this, **dev)
        IGameInputDevice *dev = NULL;
        rd->v->GetDevice(rd, &dev);
        uint64_t out_va = 0;
        if (dev && dev == rt->host_gi_gamepad && rt->guest_gi_gamepad_va) {
          out_va = rt->guest_gi_gamepad_va;
        } else if (dev) {
          out_va = com_alloc_proxy(rt, COM_KIND_GI_DEVICE, dev, NULL);
        }
        if (g[CPU_RDX]) hostWrite(m30GlueHostRt(rt->glue), g[CPU_RDX], &out_va, 8);
        g[CPU_RAX] = 0; return;
      }
      case 14: g[CPU_RAX] = rd->v->GetKeyCount(rd); return;
      case 15: { // GetKeyState(this, count, *states)
        uint32_t cnt = (uint32_t)g[CPU_RDX];
        if (cnt > 16) cnt = 16;
        GameInputKeyState ks[16] = {0};
        uint32_t got = cnt ? rd->v->GetKeyState(rd, cnt, ks) : 0;
        if (got && g[CPU_R8]) hostWrite(m30GlueHostRt(rt->glue), g[CPU_R8], ks, got * sizeof(GameInputKeyState));
        g[CPU_RAX] = got; return;
      }
      case 16: { // GetMouseState
        GameInputMouseState ms = {0};
        uint8_t ok = rd->v->GetMouseState(rd, &ms);
        if (ok && g[CPU_RDX]) hostWrite(m30GlueHostRt(rt->glue), g[CPU_RDX], &ms, sizeof ms);
        g[CPU_RAX] = ok; return;
      }
      case 22: { // GetGamepadState
        GameInputGamepadState gs = {0};
        uint8_t ok = rd->v->GetGamepadState(rd, &gs);
        if (ok && gs.buttons) {
          static _Atomic uint32_t gp_nz_log = 0;
          if (atomic_fetch_add(&gp_nz_log, 1) < 8)
            rt_log("GameInput GetGamepadState -> ok=%u buttons=0x%x", ok, gs.buttons);
        }
        if (ok && g[CPU_RDX]) hostWrite(m30GlueHostRt(rt->glue), g[CPU_RDX], &gs, sizeof gs);
        g[CPU_RAX] = ok; return;
      }
      default: g[CPU_RAX] = 0; return;
    }
  } else if (kind == COM_KIND_GI_DEVICE) {
    IGameInputDevice *dev = (IGameInputDevice *)host_ptr;
    switch (slot) {
      case 0:
        if (!g[CPU_R8]) { g[CPU_RAX] = (uint64_t)(uint32_t)E_POINTER; return; }
        dev->v->AddRef(dev);
        hostWrite(m30GlueHostRt(rt->glue), g[CPU_R8], &obj_va, 8);
        g[CPU_RAX] = 0; return;
      case 1: g[CPU_RAX] = dev->v->AddRef(dev); return;
      case 2: { uint32_t rc = dev->v->Release(dev); if (rc == 0) com_release_proxy(rt, obj_va); g[CPU_RAX] = rc; return; }
      case 3: g[CPU_RAX] = rt->guest_gi_devinfo_va; return; // GetDeviceInfo -> valid guest GameInputDeviceInfo*
      case 4: g[CPU_RAX] = dev->v->GetDeviceStatus(dev); return;
      case 10: g[CPU_RAX] = 0; return; // SetRumbleState
      default: g[CPU_RAX] = (uint64_t)(uint32_t)E_NOTIMPL; return;
    }
  }
}

static void dyn_gameinput_create(XnRuntime *rt, cpu_ctx *ctx, uint64_t caller,
                                 const char *dll, const char *name, uint32_t ord) {
  (void)caller; (void)dll; (void)name; (void)ord;
  uint64_t *g = cpu_ctx_gpr(ctx);
  uint64_t pp_va = g[CPU_RCX];
  if (!pp_va) { g[CPU_RAX] = (uint64_t)(uint32_t)E_POINTER; return; }
  os_unfair_lock_lock(&rt->com_mu);
  if (!rt->host_gameinput) {
    IGameInput *gi = NULL;
    HRESULT hr = GameInputCreate(&gi);
    if (XN_FAILED(hr) || !gi) { os_unfair_lock_unlock(&rt->com_mu); g[CPU_RAX] = (uint64_t)(uint32_t)hr; return; }
    IGameInputDevice *gp_dev = NULL;
    xnativeGameInputSetDeviceConnected(gi, 0, GameInputKindGamepad, 1, &gp_dev);
    GameInputGamepadState init_gs = {0};
    xnativeGameInputPushGamepad(gi, 0, &init_gs, 0);
    com_register_kind_locked(rt, COM_KIND_GAMEINPUT,  "IGameInput",        24, com_dispatch_gameinput);
    com_register_kind_locked(rt, COM_KIND_GI_DEVICE,  "IGameInputDevice",  24, com_dispatch_gameinput);
    com_register_kind_locked(rt, COM_KIND_GI_READING, "IGameInputReading", 28, com_dispatch_gameinput);
    // Reserve guest GameInputDeviceInfo struct (exact 320-byte public layout, deviceId @ +0x20)
    rt->com_vtbl_off = (rt->com_vtbl_off + 15ull) & ~15ull;
    rt->guest_gi_devinfo_va = rt->com_slab_va + rt->com_vtbl_off;
    rt->com_vtbl_off += 320ull;
    uint8_t devinfo[320];
    memset(devinfo, 0, sizeof devinfo);
    uint32_t info_sz = 320u;
    uint16_t vid = 0x045Eu, pid = 0x0B12u, rev = 1u;
    uint32_t sup_in = GameInputKindGamepad, sup_rmb = 3u;
    memcpy(devinfo + 0x00, &info_sz, 4);
    memcpy(devinfo + 0x04, &vid, 2);
    memcpy(devinfo + 0x06, &pid, 2);
    memcpy(devinfo + 0x08, &rev, 2);
    memcpy(devinfo + 0x20, "xnative-pad", 11); devinfo[0x3F] = 1;
    memcpy(devinfo + 0x40, "xnative-pad", 11); devinfo[0x5F] = 1;
    memcpy(devinfo + 0x68, &sup_in, 4);
    memcpy(devinfo + 0x6C, &sup_rmb, 4);
    hostWrite(m30GlueHostRt(rt->glue), rt->guest_gi_devinfo_va, devinfo, sizeof devinfo);
    rt->guest_gameinput_va = com_alloc_proxy_locked(rt, COM_KIND_GAMEINPUT, gi, NULL, 1);
    rt->host_gameinput = gi;
    rt->host_gi_gamepad = gp_dev;
    if (gp_dev) rt->guest_gi_gamepad_va = com_alloc_proxy_locked(rt, COM_KIND_GI_DEVICE, gp_dev, NULL, 1);
  }
  rt->host_gameinput->v->AddRef(rt->host_gameinput);
  uint64_t proxy_va = rt->guest_gameinput_va;
  os_unfair_lock_unlock(&rt->com_mu);
  hostWrite(m30GlueHostRt(rt->glue), pp_va, &proxy_va, 8);
  rt_log("GameInputCreate -> S_OK guest_proxy=0x%llx", (unsigned long long)proxy_va);
  g[CPU_RAX] = 0;
}

// ---- Guest COM Proxies for DirectStorage (XCRDAPI.dll) ----
extern int xn_bcpack_decode(uint8_t fmt, const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_len);

// Each exec queue's head and first unreleased item.
typedef struct { uint64_t n, unrel; uint64_t head_arr, head_num, unrel_arr; int head_kind, head_rel, unrel_kind, any;
                 uint64_t head_va, head_want, head_mask; uint32_t head_word; int head_cmp; } RtDumpQ;
static void rt_statedump_q(void *ctx, const ExecQueued *x) {
  RtDumpQ *qs = (RtDumpQ *)ctx;
  if (x->queue > EXEC_MAINT_QUEUE) return;
  RtDumpQ *q = &qs[x->queue];
  if (!q->any) {
    q->any = 1; q->head_arr = x->arrival; q->head_num = x->number; q->head_kind = (int)x->kind; q->head_rel = x->released;
    if (x->kind == EXEC_Q_WAIT_LABEL) q->head_va = x->va, q->head_want = x->value, q->head_mask = x->mask, q->head_word = x->word, q->head_cmp = (int)x->cmp;
  }
  q->n++;
  if (!x->released) {
    if (!q->unrel) { q->unrel_arr = x->arrival; q->unrel_kind = (int)x->kind; }
    q->unrel++;
  }
}
static void *ds_mem_begin(void *ctx, uint64_t va, uint64_t bytes, uint32_t access, uint64_t *bad) {
  XnRuntime *rt = (XnRuntime *)ctx;
  if (access & MEM_W && rt->tm) xnTmGameLoaded(rt->tm, va, bytes);
  return memHostBegin(rt->mem, va, bytes, access, bad);
}
static void ds_mem_end(void *ctx, uint64_t va, uint64_t bytes) {
  XnRuntime *rt = (XnRuntime *)ctx;
  memHostEnd(rt->mem, va, bytes);
}
static void *ds_phys_page_begin(void *ctx, uint64_t pfn, uint32_t offset, uint32_t bytes) {
  XnRuntime *rt = (XnRuntime *)ctx;
  if ((pfn & 0xfull) != 0ull) return NULL;
  uint64_t idx = pfn >> 4;
  if (idx == 0ull || idx > (uint64_t)MEM_NONE) return NULL;
  uint32_t pg = (uint32_t)(idx - 1ull);
  if (rt->tm) xnTmGameLoadedPage(rt->tm, pg, offset, bytes);
  return memPageHostBegin(rt->mem, pg, offset, bytes);
}
static void ds_phys_page_end(void *ctx, uint64_t pfn) {
  XnRuntime *rt = (XnRuntime *)ctx;
  if ((pfn & 0xfull) != 0ull) return;
  uint64_t idx = pfn >> 4;
  if (idx == 0ull || idx > (uint64_t)MEM_NONE) return;
  uint32_t pg = (uint32_t)(idx - 1ull);
  memPageHostEnd(rt->mem, pg);
}
static HRESULT ds_decompress_bcpack(void *ctx, DSTORAGE_COMPRESSION_FORMAT fmt,
                                    const void *src, size_t src_bytes,
                                    void *dst, size_t dst_bytes,
                                    size_t *out_bytes) {
  (void)ctx;
  if ((fmt & 0xf0u) != 0x80u) return E_NOTIMPL;
  uint8_t bc = (uint8_t)(fmt & 0x0fu);
  if (bc < 1u || bc > 7u) return E_DSTORAGE_INVALIDBCPACKMODE;
  {
    static _Atomic uint32_t n[8];
    const uint32_t k = atomic_fetch_add(&n[bc], 1) + 1;
    const char *dir = getenv("XNATIVE_BCPACK_SAVE");
    if (!(k & (k - 1))) rt_log("[dstorage] packed textures so far: BC%u %u", bc, k);
    if (dir && k <= (bc == 7u ? 400u : 20u)) {
      char to[PATH_MAX];
      snprintf(to, sizeof to, "%s/bc%u-%04u-%zu.bin", dir, bc, k, dst_bytes);
      FILE *f = fopen(to, "wb");
      if (f) { fwrite(src, 1, src_bytes, f); fclose(f); }
    }
  }
  int rc = xn_bcpack_decode(bc, (const uint8_t *)src, src_bytes, (uint8_t *)dst, dst_bytes);
  if (rc != 0) return E_DSTORAGE_DECOMPRESSION_ERROR;
  if (out_bytes) *out_bytes = dst_bytes;
  return S_OK;
}
static void ds_set_event(void *ctx, HANDLE ev) {
  XnRuntime *rt = (XnRuntime *)ctx;
  if (rt && rt->exec) execPromoteDsEarlyHw2(rt->exec, 1);
  if (ev) osSetEvent(m30GlueWin32(rt->glue), (OS_HANDLE)(uintptr_t)ev);
}
static int ds_resolve_path(void *ctx, const WCHAR *guest_path, char *out_path, size_t out_cap) {
  XnRuntime *rt = (XnRuntime *)ctx;
  char utf8[768];
  size_t i = 0;
  for (; i + 1 < sizeof utf8 && guest_path[i]; i++) {
    utf8[i] = (guest_path[i] < 128) ? (char)guest_path[i] : '?';
  }
  utf8[i] = '\0';
  const char *p = utf8;
  if (strncmp(p, "\\\\?\\", 4) == 0 || strncmp(p, "\\\\.\\", 4) == 0) p += 4;
  const char *base = rt->root_dir ? rt->root_dir : ".";
  if (((p[0] >= 'A' && p[0] <= 'Z') || (p[0] >= 'a' && p[0] <= 'z')) && p[1] == ':') {
    if (p[0] == 'T' || p[0] == 't' || p[0] == 'C' || p[0] == 'c') base = rt->temp_dir ? rt->temp_dir : "data/t_drive";
    p += 2;
  }
  while (*p == '\\' || *p == '/') p++;
  size_t blen = strlen(base);
  if (blen + strlen(p) + 2 >= out_cap) return -1;
  memcpy(out_path, base, blen);
  out_path[blen] = '/';
  size_t o = blen + 1;
  for (; *p; p++) {
    if (*p == ':') return -1;
    out_path[o++] = (*p == '\\') ? '/' : *p;
  }
  out_path[o] = '\0';
  // Reject any ".." path segment to preserve VFS sandbox
  for (const char *q = out_path + blen + 1; q; q = strchr(q, '/'), q = q ? q + 1 : NULL) {
    if (q[0] == '.' && q[1] == '.' && (q[2] == '/' || q[2] == '\0')) return -1;
  }
  return 0;
}

static void com_dispatch_dstorage(XnRuntime *rt, cpu_ctx *ctx, uint32_t kind, uint32_t slot, uint64_t obj_va, void *host_ptr) {
  uint64_t *g = cpu_ctx_gpr(ctx);
  if (kind == COM_KIND_DS_FACTORY) {
    IDStorageFactory *fac = (IDStorageFactory *)host_ptr;
    switch (slot) {
      case 0:
        if (!g[CPU_R8]) { g[CPU_RAX] = (uint64_t)(uint32_t)E_POINTER; return; }
        fac->v->AddRef(fac);
        hostWrite(m30GlueHostRt(rt->glue), g[CPU_R8], &obj_va, 8);
        g[CPU_RAX] = 0; return;
      case 1: g[CPU_RAX] = fac->v->AddRef(fac); return;
      case 2: { uint32_t rc = fac->v->Release(fac); if (rc == 0) com_release_proxy(rt, obj_va); g[CPU_RAX] = rc; return; }
      case 3:
      case 10: { // CreateQueue / CreateQueue2 (IDStorageFactoryX2 slot 10)
        uint8_t raw_desc[64] = {0};
        if (g[CPU_RDX]) hostRead(m30GlueHostRt(rt->glue), g[CPU_RDX], raw_desc, sizeof raw_desc);
        DSTORAGE_QUEUE_DESC qd = {0};
        memcpy(&qd.SourceType, raw_desc + 0, 8);
        memcpy(&qd.Capacity, raw_desc + 8, 2);
        memcpy(&qd.Priority, raw_desc + 10, 1);
        if (qd.Capacity < DSTORAGE_MIN_QUEUE_CAPACITY) qd.Capacity = DSTORAGE_MIN_QUEUE_CAPACITY;
        if (qd.Capacity > DSTORAGE_MAX_QUEUE_CAPACITY) qd.Capacity = DSTORAGE_MAX_QUEUE_CAPACITY;
        if (qd.SourceType > 1) qd.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
        IDStorageQueue *q = NULL;
        HRESULT hr = fac->v->CreateQueue(fac, &qd, &IID_IDStorageQueue1, (void **)&q);
        uint64_t out_va = (XN_SUCCEEDED(hr) && q) ? com_alloc_proxy(rt, COM_KIND_DS_QUEUE, q, NULL) : 0;
        if (g[CPU_R9]) hostWrite(m30GlueHostRt(rt->glue), g[CPU_R9], &out_va, 8);
        static _Atomic uint32_t dsq_log_n = 0;
        if (atomic_fetch_add(&dsq_log_n, 1) < 4 || XN_FAILED(hr)) {
          rt_log("DStorageFactory::CreateQueue(slot=%u src=%llu cap=%u prio=%d) -> 0x%08x proxy=0x%llx",
                 slot, (unsigned long long)qd.SourceType, qd.Capacity, (int)qd.Priority, (unsigned)hr, (unsigned long long)out_va);
        }
        g[CPU_RAX] = (uint64_t)(uint32_t)hr; return;
      }
      case 4: { // OpenFile(this, pathW, riid, **ppv)
        uint16_t wpath[512] = {0};
        for (size_t i = 0; i < 511 && g[CPU_RDX]; i++) {
          if (hostRead(m30GlueHostRt(rt->glue), g[CPU_RDX] + i * 2, &wpath[i], 2) != 0 || wpath[i] == 0) break;
        }
        char apath[512] = {0};
        read_guest_wstr_ascii(rt, g[CPU_RDX], apath, sizeof apath);
        IDStorageFile *f = NULL;
        HRESULT hr = fac->v->OpenFile(fac, wpath, &IID_IDStorageFile, (void **)&f);
        uint64_t out_va = (XN_SUCCEEDED(hr) && f) ? com_alloc_proxy(rt, COM_KIND_DS_FILE, f, NULL) : 0;
        if (g[CPU_R9]) hostWrite(m30GlueHostRt(rt->glue), g[CPU_R9], &out_va, 8);
        rt_log("DStorageFactory::OpenFile('%s') -> 0x%08x proxy=0x%llx", apath, (unsigned)hr, (unsigned long long)out_va);
        g[CPU_RAX] = (uint64_t)(uint32_t)hr; return;
      }
      case 5: { // CreateStatusArray(this, capacity, name, riid, **ppv)
        uint64_t ppv_va = 0; hostRead(m30GlueHostRt(rt->glue), g[CPU_RSP] + 0x28, &ppv_va, 8);
        IDStorageStatusArray *sa = NULL;
        HRESULT hr = fac->v->CreateStatusArray(fac, (uint32_t)g[CPU_RDX], NULL, &IID_IDStorageStatusArray, (void **)&sa);
        uint64_t out_va = (XN_SUCCEEDED(hr) && sa) ? com_alloc_proxy(rt, COM_KIND_DS_STATUS, sa, NULL) : 0;
        if (ppv_va) hostWrite(m30GlueHostRt(rt->glue), ppv_va, &out_va, 8);
        rt_log("DStorageFactory::CreateStatusArray(cap=%u) -> 0x%08x proxy=0x%llx", (uint32_t)g[CPU_RDX], (unsigned)hr, (unsigned long long)out_va);
        g[CPU_RAX] = (uint64_t)(uint32_t)hr; return;
      }
      case 6: fac->v->SetDebugFlags(fac, (uint32_t)g[CPU_RDX]); g[CPU_RAX] = 0; return;
      case 7: g[CPU_RAX] = (uint64_t)(uint32_t)fac->v->SetStagingBufferSize(fac, (uint32_t)g[CPU_RDX]); return;
      default:
        rt_log("DStorageFactory slot=%u rdx=0x%llx r8=0x%llx r9=0x%llx -> S_OK",
               slot, (unsigned long long)g[CPU_RDX], (unsigned long long)g[CPU_R8], (unsigned long long)g[CPU_R9]);
        g[CPU_RAX] = 0; return;
    }
  } else if (kind == COM_KIND_DS_FILE) {
    IDStorageFile *f = (IDStorageFile *)host_ptr;
    switch (slot) {
      case 0:
        if (!g[CPU_R8]) { g[CPU_RAX] = (uint64_t)(uint32_t)E_POINTER; return; }
        f->v->AddRef(f);
        hostWrite(m30GlueHostRt(rt->glue), g[CPU_R8], &obj_va, 8);
        g[CPU_RAX] = 0; return;
      case 1: g[CPU_RAX] = f->v->AddRef(f); return;
      case 2: { uint32_t rc = f->v->Release(f); if (rc == 0) com_release_proxy(rt, obj_va); g[CPU_RAX] = rc; return; }
      case 3: f->v->Close(f); g[CPU_RAX] = 0; return;
      case 4: { // GetFileInformation
        DSTORAGE_BY_HANDLE_FILE_INFORMATION info = {0};
        HRESULT hr = f->v->GetFileInformation(f, &info);
        if (XN_SUCCEEDED(hr) && g[CPU_RDX]) hostWrite(m30GlueHostRt(rt->glue), g[CPU_RDX], &info, sizeof info);
        g[CPU_RAX] = (uint64_t)(uint32_t)hr; return;
      }
      default: g[CPU_RAX] = (uint64_t)(uint32_t)E_NOTIMPL; return;
    }
  } else if (kind == COM_KIND_DS_STATUS) {
    IDStorageStatusArray *sa = (IDStorageStatusArray *)host_ptr;
    switch (slot) {
      case 0:
        if (!g[CPU_R8]) { g[CPU_RAX] = (uint64_t)(uint32_t)E_POINTER; return; }
        sa->v->AddRef(sa);
        hostWrite(m30GlueHostRt(rt->glue), g[CPU_R8], &obj_va, 8);
        g[CPU_RAX] = 0; return;
      case 1: g[CPU_RAX] = sa->v->AddRef(sa); return;
      case 2: { uint32_t rc = sa->v->Release(sa); if (rc == 0) com_release_proxy(rt, obj_va); g[CPU_RAX] = rc; return; }
      case 3: {
        uint32_t c = sa->v->IsComplete(sa, (uint32_t)g[CPU_RDX]);
        if (c && rt && rt->exec) execPromoteDsEarlyHw2(rt->exec, 1);
        static _Atomic uint32_t dsc_n = 0;
        if (atomic_fetch_add(&dsc_n, 1) < 4) rt_log("DStorageStatus::IsComplete(%u) -> %u", (uint32_t)g[CPU_RDX], c);
        g[CPU_RAX] = c; return;
      }
      case 4: {
        HRESULT hr = sa->v->GetHResult(sa, (uint32_t)g[CPU_RDX]);
        if (rt && rt->exec) execPromoteDsEarlyHw2(rt->exec, 1);
        static _Atomic uint32_t dsh_n = 0;
        if (atomic_fetch_add(&dsh_n, 1) < 4 || XN_FAILED(hr)) rt_log("DStorageStatus::GetHResult(%u) -> 0x%08x", (uint32_t)g[CPU_RDX], (unsigned)hr);
        g[CPU_RAX] = (uint64_t)(uint32_t)hr; return;
      }
      default: g[CPU_RAX] = (uint64_t)(uint32_t)E_NOTIMPL; return;
    }
  } else if (kind == COM_KIND_DS_QUEUE) {
    IDStorageQueue *q = (IDStorageQueue *)host_ptr;
    switch (slot) {
      case 0:
        if (!g[CPU_R8]) { g[CPU_RAX] = (uint64_t)(uint32_t)E_POINTER; return; }
        q->v->AddRef(q);
        hostWrite(m30GlueHostRt(rt->glue), g[CPU_R8], &obj_va, 8);
        g[CPU_RAX] = 0; return;
      case 1: g[CPU_RAX] = q->v->AddRef(q); return;
      case 2: { uint32_t rc = q->v->Release(q); if (rc == 0) com_release_proxy(rt, obj_va); g[CPU_RAX] = rc; return; }
      case 3: { // EnqueueRequest(this, *xb_req) — console 64-byte DSTORAGE_REQUEST layout
        typedef struct {
          uint64_t options;      // +0x00: bit 0 = Zlib(1), bit 22 (0x400000) = MemorySource
          uint64_t dst_va;       // +0x08
          uint64_t dst_pad;      // +0x10
          uint32_t dst_size;     // +0x18
          uint32_t pad1;         // +0x1c
          uint64_t src_ptr;      // +0x20 (IDStorageFile proxy if file, else src memory VA)
          uint64_t file_offset;  // +0x28
          uint32_t src_size;     // +0x30
          uint32_t inter_size;   // +0x34
          uint64_t cancel_tag;   // +0x38
        } XbDStorageReq;
        XbDStorageReq xr = {0};
        if (g[CPU_RDX]) hostRead(m30GlueHostRt(rt->glue), g[CPU_RDX], &xr, sizeof xr);
        DSTORAGE_REQUEST req = {0};
        int is_mem   = (xr.options & 0x400000ull) != 0;
        int is_paged = (xr.options & 0x200000ull) != 0;
        int is_zlib  = (xr.options & 0x1ull) != 0;
        uint8_t bc   = (uint8_t)((xr.options >> 1) & 0xfull);
        req.Options.SourceType = is_mem ? DSTORAGE_REQUEST_SOURCE_MEMORY : DSTORAGE_REQUEST_SOURCE_FILE;
        req.Options.DestinationType = is_paged
            ? DSTORAGE_REQUEST_DESTINATION_PHYSICAL_PAGES
            : DSTORAGE_REQUEST_DESTINATION_MEMORY;
        if (bc && is_zlib)      req.Options.CompressionFormat = (uint8_t)(0x90u | bc);
        else if (bc)            req.Options.CompressionFormat = (uint8_t)(0x80u | bc);
        else if (is_zlib)       req.Options.CompressionFormat = DSTORAGE_COMPRESSION_FORMAT_ZLIB;
        else                    req.Options.CompressionFormat = DSTORAGE_COMPRESSION_FORMAT_NONE;
        req.Options.Reserved = (xr.dst_pad & 0xffffull) | ((uint64_t)xr.inter_size << 16);
        if (is_mem) {
          req.Source.Memory.Source = (const void *)(uintptr_t)xr.src_ptr;
          req.Source.Memory.Size = xr.src_size;
        } else {
          req.Source.File.Source = (IDStorageFile *)com_unwrap_proxy(rt, xr.src_ptr, COM_KIND_DS_FILE);
          req.Source.File.Offset = xr.file_offset;
          req.Source.File.Size = xr.src_size;
        }
        req.Destination.Memory.Buffer = (void *)(uintptr_t)xr.dst_va;
        req.Destination.Memory.Size = xr.dst_size;
        req.UncompressedSize = xr.dst_size;
        req.CancellationTag = xr.cancel_tag;
        req.Name = NULL;
        static _Atomic uint32_t dsr_log_n = 0;
        uint32_t dsn = atomic_fetch_add(&dsr_log_n, 1);
        if (dsn < 8 || (xr.options & ~0x60001full) != 0) {
          rt_log("DStorageQueue::EnqueueRequest(#%u opts=0x%llx mem=%d paged=%d zlib=%d bc=%u off=0x%llx src=%u inter=%u -> dst=0x%llx+0x%llx sz=%u)",
                 dsn, (unsigned long long)xr.options, is_mem, is_paged, is_zlib, (unsigned)bc,
                 (unsigned long long)xr.file_offset, xr.src_size, xr.inter_size,
                 (unsigned long long)xr.dst_va, (unsigned long long)(xr.dst_pad & 0xffffull), xr.dst_size);
        }
        atomic_fetch_add_explicit(&rt->stat_ds_reqs, 1, memory_order_relaxed);
        q->v->EnqueueRequest(q, &req);
        g[CPU_RAX] = 0; return;
      }
      case 4: { // EnqueueStatus(this, *statusArray, index)
        IDStorageStatusArray *sa = (IDStorageStatusArray *)com_unwrap_proxy(rt, g[CPU_RDX], COM_KIND_DS_STATUS);
        static _Atomic uint32_t dses_n = 0;
        if (atomic_fetch_add(&dses_n, 1) < 4) rt_log("DStorageQueue::EnqueueStatus(sa=%p idx=%u)", sa, (uint32_t)g[CPU_R8]);
        if (sa) q->v->EnqueueStatus(q, sa, (uint32_t)g[CPU_R8]);
        g[CPU_RAX] = 0; return;
      }
      case 5: {
        void *fence = com_unwrap_proxy(rt, g[CPU_RDX], COM_KIND_D3D_FENCE);
        static _Atomic uint32_t dssig_n = 0;
        if (atomic_fetch_add(&dssig_n, 1) < 4) rt_log("DStorageQueue::EnqueueSignal(fence=%p val=%llu)", fence, (unsigned long long)g[CPU_R8]);
        q->v->EnqueueSignal(q, fence, g[CPU_R8]);
        g[CPU_RAX] = 0; return;
      }
      case 6: {
        static _Atomic uint32_t dssub_n = 0;
        if (atomic_fetch_add(&dssub_n, 1) < 4) rt_log("DStorageQueue::Submit()");
        atomic_fetch_add_explicit(&rt->stat_ds_subs, 1, memory_order_relaxed);
        q->v->Submit(q); g[CPU_RAX] = 0; return;
      }
      case 7: q->v->CancelRequestsWithTag(q, g[CPU_RDX], g[CPU_R8]); g[CPU_RAX] = 0; return;
      case 8: q->v->Close(q); g[CPU_RAX] = 0; return;
      case 9: g[CPU_RAX] = (uint64_t)(uintptr_t)q->v->GetErrorEvent(q); return;
      case 10: {
        DSTORAGE_ERROR_RECORD rec = {0};
        q->v->RetrieveErrorRecord(q, &rec);
        if (g[CPU_RDX]) hostWrite(m30GlueHostRt(rt->glue), g[CPU_RDX], &rec, sizeof rec);
        g[CPU_RAX] = 0; return;
      }
      case 11: {
        DSTORAGE_QUEUE_INFO info = {0};
        q->v->Query(q, &info);
        if (g[CPU_RDX]) hostWrite(m30GlueHostRt(rt->glue), g[CPU_RDX], &info, sizeof info);
        g[CPU_RAX] = 0; return;
      }
      case 12: q->v->EnqueueSetEvent(q, (HANDLE)(uintptr_t)g[CPU_RDX]); g[CPU_RAX] = 0; return;
      default:
        rt_log("DStorageQueue slot=%u rdx=0x%llx r8=0x%llx r9=0x%llx -> S_OK",
               slot, (unsigned long long)g[CPU_RDX], (unsigned long long)g[CPU_R8], (unsigned long long)g[CPU_R9]);
        g[CPU_RAX] = 0; return;
    }
  }
}

static HRESULT ds_signal_fence(void *ctx, void *fence, uint64_t value) {
  XnRuntime *rt = (XnRuntime *)ctx;
  uint64_t own_lo = 0, own_hi = 0;
  // unwrap/check GfxXsFence or raw GfxFence BEFORE choosing owned MAINT conversion scope so
  // live guest fences route through MAINT (and non-Gfx fences fall back to signalless upload scope).
  int can_maint = (fence && rt && rt->exec && gfxFenceCanSignalMaint(fence));
  if (rt && rt->tex && rt->exec) {
    // Flush DirectStorage CPU->twin conversions onto MAINT strictly BEFORE signaling the fence
    // on MAINT so a GPU wait on the fence also waits for the conversion.
    enum { DS_SYNC_CHUNK = 512 };
    GpuConvertJob jobs[DS_SYNC_CHUNK];
    for (;;) {
      uint32_t nj = texSync(rt->tex, jobs, DS_SYNC_CHUNK);
      if (!nj) break;
      uint32_t send = nj < DS_SYNC_CHUNK ? nj : DS_SYNC_CHUNK;
      texConvNote(rt->tex, TEX_CONV_DS_FENCE, jobs, send);
      if (can_maint) {
        uint64_t seq = execConvertMaintOwned(rt->exec, jobs, send);
        if (seq) { if (!own_lo) own_lo = seq; own_hi = seq; }
      } else {
        execConvertMaintUpload(rt->exec, jobs, send);
      }
      if (nj <= DS_SYNC_CHUNK) break;
    }
    texHanded(rt->tex);
  }
  if (rt && rt->tm) xnTmGameFence(rt->tm, can_maint, &own_lo, &own_hi);
  if (rt && rt->exec) execPromoteDsEarlyHw2(rt->exec, 1);
  if (!fence) return S_OK;
  if (can_maint) return gfxFenceSignalMaintOwned(fence, value, own_lo, own_hi);
  ID3D12Fence *f = (ID3D12Fence *)fence;
  return f->v->Signal(f, value);
}

// The title retires DirectStorage batches with EnqueueStatus / EnqueueSetEvent, never
// EnqueueSignal. At each such retirement (dstorage.c ds_retire_fifo_locked: every earlier request's writes done, the
// completion not yet visible to the guest) the uploads of the textures it streamed go to MAINT right away. A consumer
// submitted after the guest saw the completion waits for them (need_maint_seq >= this maint_conv_seq).
static void ds_on_batch_complete(void *ctx, uint32_t reqs) {
  XnRuntime *rt = (XnRuntime *)ctx;
  (void)reqs;
  if (rt && rt->tm) xnTmGameEarly(rt->tm);
}

static void dyn_dstorage_get_factory(XnRuntime *rt, cpu_ctx *ctx, uint64_t caller,
                                     const char *dll, const char *name, uint32_t ord) {
  (void)caller; (void)dll; (void)name; (void)ord;
  uint64_t *g = cpu_ctx_gpr(ctx);
  uint64_t ppv_va = g[CPU_RDX];
  if (!ppv_va) { g[CPU_RAX] = (uint64_t)(uint32_t)E_POINTER; return; }
  os_unfair_lock_lock(&rt->com_mu);
  if (!rt->host_ds_factory) {
    XnDStorageHostOps ops = {
      .ctx = rt,
      .resolve_path = ds_resolve_path,
      .mem_host_begin = ds_mem_begin,
      .mem_host_end = ds_mem_end,
      .signal_fence = ds_signal_fence,
      .set_event = ds_set_event,
      .decompress = ds_decompress_bcpack,
      .root_dir = rt->root_dir,
      .worker_threads = 6,
      .phys_page_begin = ds_phys_page_begin,
      .phys_page_end = ds_phys_page_end,
      .on_batch_complete = ds_on_batch_complete,
    };
    IDStorageFactory *fac = NULL;
    HRESULT hr = xnativeDStorageCreateFactory(&ops, &IID_IDStorageFactory, (void **)&fac);
    if (XN_FAILED(hr) || !fac) { os_unfair_lock_unlock(&rt->com_mu); g[CPU_RAX] = (uint64_t)(uint32_t)hr; return; }
    com_register_kind_locked(rt, COM_KIND_DS_FACTORY, "IDStorageFactoryX2", 16, com_dispatch_dstorage);
    com_register_kind_locked(rt, COM_KIND_DS_FILE,    "IDStorageFileX",     8,  com_dispatch_dstorage);
    com_register_kind_locked(rt, COM_KIND_DS_QUEUE,   "IDStorageQueueX2",   20, com_dispatch_dstorage);
    com_register_kind_locked(rt, COM_KIND_DS_STATUS,  "IDStorageStatusX",   8,  com_dispatch_dstorage);
    rt->guest_ds_factory_va = com_alloc_proxy_locked(rt, COM_KIND_DS_FACTORY, fac, NULL, 1);
    rt->host_ds_factory = fac;
  }
  rt->host_ds_factory->v->AddRef(rt->host_ds_factory);
  uint64_t proxy_va = rt->guest_ds_factory_va;
  os_unfair_lock_unlock(&rt->com_mu);
  hostWrite(m30GlueHostRt(rt->glue), ppv_va, &proxy_va, 8);
  rt_log("DStorageGetFactory -> S_OK guest_proxy=0x%llx", (unsigned long long)proxy_va);
  g[CPU_RAX] = 0;
}

// ---- Guest COM Proxies for XAudio2 (XAudio2_9.dll) & AcpHal Guest Memory ----
static void com_dispatch_xaudio2(XnRuntime *rt, cpu_ctx *ctx, uint32_t kind, uint32_t slot, uint64_t obj_va, void *host_ptr) {
  uint64_t *g = cpu_ctx_gpr(ctx);
  if (kind == COM_KIND_XAUDIO2) {
    IXAudio2 *xa = (IXAudio2 *)host_ptr;
    switch (slot) {
      case 0:
        if (!g[CPU_R8]) { g[CPU_RAX] = (uint64_t)(uint32_t)E_POINTER; return; }
        xa->v->AddRef(xa); hostWrite(m30GlueHostRt(rt->glue), g[CPU_R8], &obj_va, 8); g[CPU_RAX] = 0; return;
      case 1: g[CPU_RAX] = xa->v->AddRef(xa); return;
      case 2: { uint32_t rc = xa->v->Release(xa); if (rc == 0) com_release_proxy(rt, obj_va); g[CPU_RAX] = rc; return; }
      case 3: case 4: g[CPU_RAX] = 0; return; // Register/UnregisterForCallbacks
      case 5: { // CreateSourceVoice(this, **pp, *fmt, flags, maxFreq, *cb, *sendList, *effectChain)
        XnWaveFormatEx fmt = {0};
        if (g[CPU_R8]) hostRead(m30GlueHostRt(rt->glue), g[CPU_R8], &fmt, sizeof fmt);
        IXAudio2SourceVoice *sv = NULL;
        HRESULT hr = xa->v->CreateSourceVoice(xa, &sv, &fmt, (uint32_t)g[CPU_R9], 2.0f, NULL, NULL, NULL);
        uint64_t out_va = (XN_SUCCEEDED(hr) && sv) ? com_alloc_proxy(rt, COM_KIND_XA_SOURCE, sv, NULL) : 0;
        if (g[CPU_RDX]) hostWrite(m30GlueHostRt(rt->glue), g[CPU_RDX], &out_va, 8);
        g[CPU_RAX] = (uint64_t)(uint32_t)hr; return;
      }
      case 7: { // CreateMasteringVoice(this, **pp, ch, rate, flags, devId, *effectChain, streamCat)
        IXAudio2MasteringVoice *mv = NULL;
        HRESULT hr = xa->v->CreateMasteringVoice(xa, &mv, (uint32_t)g[CPU_R8], (uint32_t)g[CPU_R9], 0, NULL, NULL, 0);
        uint64_t out_va = (XN_SUCCEEDED(hr) && mv) ? com_alloc_proxy(rt, COM_KIND_XA_MASTER, mv, NULL) : 0;
        if (g[CPU_RDX]) hostWrite(m30GlueHostRt(rt->glue), g[CPU_RDX], &out_va, 8);
        g[CPU_RAX] = (uint64_t)(uint32_t)hr; return;
      }
      case 8: g[CPU_RAX] = (uint64_t)(uint32_t)xa->v->StartEngine(xa); return;
      case 9: xa->v->StopEngine(xa); g[CPU_RAX] = 0; return;
      case 10: g[CPU_RAX] = (uint64_t)(uint32_t)xa->v->CommitChanges(xa, (uint32_t)g[CPU_RDX]); return;
      case 11: case 12: g[CPU_RAX] = 0; return; // GetPerformanceData, SetDebugConfiguration
      default: g[CPU_RAX] = (uint64_t)(uint32_t)E_NOTIMPL; return;
    }
  } else if (kind == COM_KIND_XA_MASTER) {
    IXAudio2MasteringVoice *mv = (IXAudio2MasteringVoice *)host_ptr;
    switch (slot) {
      case 0: {
        XAUDIO2_VOICE_DETAILS d = {0};
        mv->v->GetVoiceDetails(mv, &d);
        if (g[CPU_RDX]) hostWrite(m30GlueHostRt(rt->glue), g[CPU_RDX], &d, sizeof d);
        g[CPU_RAX] = 0; return;
      }
      case 18: mv->v->DestroyVoice(mv); com_release_proxy(rt, obj_va); g[CPU_RAX] = 0; return;
      case 19: {
        DWORD mask = 0x3;
        HRESULT hr = mv->v->GetChannelMask(mv, &mask);
        if (g[CPU_RDX]) hostWrite(m30GlueHostRt(rt->glue), g[CPU_RDX], &mask, 4);
        g[CPU_RAX] = (uint64_t)(uint32_t)hr; return;
      }
      default: g[CPU_RAX] = 0; return;
    }
  } else if (kind == COM_KIND_XA_SOURCE) {
    IXAudio2SourceVoice *sv = (IXAudio2SourceVoice *)host_ptr;
    switch (slot) {
      case 0: {
        XAUDIO2_VOICE_DETAILS d = {0};
        sv->v->GetVoiceDetails(sv, &d);
        if (g[CPU_RDX]) hostWrite(m30GlueHostRt(rt->glue), g[CPU_RDX], &d, sizeof d);
        g[CPU_RAX] = 0; return;
      }
      case 18: sv->v->DestroyVoice(sv); com_release_proxy(rt, obj_va); g[CPU_RAX] = 0; return;
      case 19: g[CPU_RAX] = (uint64_t)(uint32_t)sv->v->Start(sv, (uint32_t)g[CPU_RDX], (uint32_t)g[CPU_R8]); return;
      case 20: g[CPU_RAX] = (uint64_t)(uint32_t)sv->v->Stop(sv, (uint32_t)g[CPU_RDX], (uint32_t)g[CPU_R8]); return;
      case 21: { // SubmitSourceBuffer(this, *buf, *bufWma)
        XAUDIO2_BUFFER buf = {0};
        if (g[CPU_RDX]) hostRead(m30GlueHostRt(rt->glue), g[CPU_RDX], &buf, sizeof buf);
        g[CPU_RAX] = (uint64_t)(uint32_t)sv->v->SubmitSourceBuffer(sv, &buf, NULL); return;
      }
      case 22: g[CPU_RAX] = (uint64_t)(uint32_t)sv->v->FlushSourceBuffers(sv); return;
      case 23: g[CPU_RAX] = (uint64_t)(uint32_t)sv->v->Discontinuity(sv); return;
      case 24: g[CPU_RAX] = (uint64_t)(uint32_t)sv->v->ExitLoop(sv, (uint32_t)g[CPU_RDX]); return;
      case 25: {
        XAUDIO2_VOICE_STATE st = {0};
        sv->v->GetState(sv, &st, (uint32_t)g[CPU_R8]);
        if (g[CPU_RDX]) hostWrite(m30GlueHostRt(rt->glue), g[CPU_RDX], &st, sizeof st);
        g[CPU_RAX] = 0; return;
      }
      default: g[CPU_RAX] = 0; return;
    }
  }
}

static void dyn_xaudio2_create(XnRuntime *rt, cpu_ctx *ctx, uint64_t caller,
                               const char *dll, const char *name, uint32_t ord) {
  (void)caller; (void)dll; (void)name; (void)ord;
  uint64_t *g = cpu_ctx_gpr(ctx);
  uint64_t pp_va = g[CPU_RCX];
  if (!pp_va) { g[CPU_RAX] = (uint64_t)(uint32_t)E_POINTER; return; }
  os_unfair_lock_lock(&rt->com_mu);
  if (!rt->host_xaudio2) {
    IXAudio2 *xa = NULL;
    HRESULT hr = XAudio2Create(&xa, (uint32_t)g[CPU_RDX], (uint32_t)g[CPU_R8]);
    if (XN_FAILED(hr) || !xa) { os_unfair_lock_unlock(&rt->com_mu); g[CPU_RAX] = (uint64_t)(uint32_t)hr; return; }
    com_register_kind_locked(rt, COM_KIND_XAUDIO2,   "IXAudio2",               16, com_dispatch_xaudio2);
    com_register_kind_locked(rt, COM_KIND_XA_MASTER, "IXAudio2MasteringVoice", 24, com_dispatch_xaudio2);
    com_register_kind_locked(rt, COM_KIND_XA_SOURCE, "IXAudio2SourceVoice",    32, com_dispatch_xaudio2);
    rt->guest_xaudio2_va = com_alloc_proxy_locked(rt, COM_KIND_XAUDIO2, xa, NULL, 1);
    rt->host_xaudio2 = xa;
  }
  rt->host_xaudio2->v->AddRef(rt->host_xaudio2);
  uint64_t proxy_va = rt->guest_xaudio2_va;
  os_unfair_lock_unlock(&rt->com_mu);
  hostWrite(m30GlueHostRt(rt->glue), pp_va, &proxy_va, 8);
  rt_log("XAudio2Create -> S_OK guest_proxy=0x%llx", (unsigned long long)proxy_va);
  g[CPU_RAX] = 0;
}

typedef struct __attribute__((packed)) {
  uint32_t kind;
  uint32_t dropped;
  uint32_t usec;
  uint8_t  data[16];
} XnAcpMsg;

// The console's audio decoders (xma_context.c, xapu_opus.c) reach title memory through this.
static int codec_read(void *ctx, uint64_t va, void *out, size_t n) { return hostRead(m30GlueHostRt(((XnRuntime *)ctx)->glue), va, out, n); }
static int codec_write(void *ctx, uint64_t va, const void *in, size_t n) { return hostWrite(m30GlueHostRt(((XnRuntime *)ctx)->glue), va, in, n); }
static int codec_change(void *ctx, uint64_t va, uint32_t mask, uint32_t value, uint32_t *found) { return !memHostChange32(((XnRuntime *)ctx)->mem, va, mask, value, found); }
static uint64_t acp_unmap_apu(uint32_t apu);
static uint64_t codec_apu(void *ctx, uint32_t apu) { (void)ctx; return acp_unmap_apu(apu); }
static void codec_log(void *ctx, const char *line) { (void)ctx; rt_log("%s", line); }
static XnCodecMem codec_mem(XnRuntime *rt) { return (XnCodecMem){rt, codec_read, codec_write, codec_change, codec_apu, codec_log}; }
static _Atomic(XnXapu *) g_xapu;

#define ACP_MSG_CAP 256u
typedef struct {
  pthread_mutex_t mu;
  XnApuBlocks blocks;
  uint64_t allocs, frees, reused, unknown;   // unknown: ApuFree of an address that no block begins at
  int connected;
  uint32_t mask;
  uint32_t cap;
  uint32_t dropped;
  uint64_t t0_ns;
  XnAcpMsg msgs[ACP_MSG_CAP];
  uint32_t head, tail, count;
  _Atomic(XnXma *) xma;
} XnAcpState;

static XnAcpState g_acp = { .mu = PTHREAD_MUTEX_INITIALIZER };

// Kid Mode teardown: the codecs stop using it first (each setter returns once no decode holds the old value), then
// the text thunks drain (bounded), then the stats line, then destroy (joins the capture writer, flushes index.tsv).
// A thunk still inside after 200 ms leaves it allocated: the process is exiting.
static void rt_kid_drop(XnRuntime *rt) {   // under g_kid_mu
  KidMode *k = atomic_load(&rt->kid);
  if (!k) return;
  xnXmaSetKidMode(atomic_load(&g_acp.xma), NULL);
  xnXapuSetKidMode(atomic_load(&g_xapu), NULL);
  atomic_store(&rt->kid, NULL);
  for (int i = 0; i < 2000 && atomic_load(&rt->kid_users); i++) usleep(100);
  kid_mode_log_stats(k);
  if (atomic_load(&rt->kid_users)) { rt_log("[KID] a text hook is still running: KidMode left allocated"); return; }
  kid_mode_destroy(k);
}
static void rt_kid_stop(XnRuntime *rt) {
  pthread_mutex_lock(&g_kid_mu);
  g_kid_over = 1;
  rt_kid_drop(rt);
  pthread_mutex_unlock(&g_kid_mu);
}
// The menu's row, in the running game. Not on a thread that shows pictures: it reads files and waits for decoders. False: it could not be turned on.
static bool rt_kid_switch(XnRuntime *rt, bool on, int audio) {
  bool ok = true;
  pthread_mutex_lock(&g_kid_mu);
  g_xn_config.kid_audio = audio;
  KidMode *k = atomic_load(&rt->kid);
  if (g_kid_over) {}
  else if (on && k) kid_mode_set_audio(k, audio);
  else if (on) {
    k = rt_kid_make();
    ok = k != NULL;
    atomic_store(&rt->kid, k);
    xnXmaSetKidMode(atomic_load(&g_acp.xma), k);
    xnXapuSetKidMode(atomic_load(&g_xapu), k);
  } else if (k) { rt_kid_drop(rt); rt_log("[KID] off, by the menu"); }
  pthread_mutex_unlock(&g_kid_mu);
  if (!ok) rt_log("[KID] could not be turned on (out of memory): it stays off");
  return ok;
}

// ApuFree. A block an enabled context still points into stays as it is until a later ApuFree finds it unused.
typedef struct { uint64_t va; uint32_t apu; } AcpGone;
static void acp_gone(void *arg) {   // no context decodes now
  const AcpGone *q = arg;
  pthread_mutex_lock(&g_acp.mu);
  XnApuBlock *b = xnApuAt(&g_acp.blocks, q->apu);
  if (b && b->va == q->va && b->state == XN_APU_LEAVING) b->state = XN_APU_IDLE;
  pthread_mutex_unlock(&g_acp.mu);
}
static void acp_free_block(uint64_t va) {
  pthread_mutex_lock(&g_acp.mu);
  if (xnApuFreed(&g_acp.blocks, va)) g_acp.frees++; else g_acp.unknown++;
  pthread_mutex_unlock(&g_acp.mu);
  XnXma *x = atomic_load(&g_acp.xma);
  XnApuBlock b = {0};
  for (;;) {
    pthread_mutex_lock(&g_acp.mu);   // not held around the decoder, which asks for addresses under its own lock
    const int more = xnApuLeaving(&g_acp.blocks, b.apu, &b);
    pthread_mutex_unlock(&g_acp.mu);
    if (!more) return;
    AcpGone q = {b.va, b.apu};
    if (x) (void)xnXmaLetGo(x, b.apu, b.size, acp_gone, &q); else acp_gone(&q);
  }
}

static uint32_t acp_alloc_block(XnRuntime *rt, uint64_t size, uint64_t align, int own, uint64_t *out_va) {
  if (!size) size = 64;
  if (align < 16) align = 16;
  while (align & (align - 1)) align += align & -align;   // up to a power of two
  if (size > UINT32_MAX || align > UINT32_MAX) return 0;
  uint64_t bytes = (size + MEM_PAGE - 1) & ~(MEM_PAGE - 1);
  uint64_t va_align = align < MEM_PAGE ? MEM_PAGE : align;
  uint64_t va = 0;
  pthread_mutex_lock(&g_acp.mu);
  int again = xnApuReuse(&g_acp.blocks, bytes, va_align, &va, &bytes);
  pthread_mutex_unlock(&g_acp.mu);
  static const uint8_t zero[16384];   // new memory is zero, and a work area with an old decoder's number in it would take that decoder over
  for (uint64_t at = 0; again && at < bytes; at += sizeof zero)
    if (hostWrite(m30GlueHostRt(rt->glue), va + at, zero, sizeof zero)) again = 0;   // the title has changed it: left alone
  if (!again) {
    bytes = (size + MEM_PAGE - 1) & ~(MEM_PAGE - 1);
    if (memReserve(rt->mem, 0, bytes, va_align, MEM_LO, MEM_HI, &va) != MEM_OK) return 0;
    if (memCommit(rt->mem, va, bytes, MEM_R | MEM_W, 0) != MEM_OK) { memRelease(rt->mem, va, bytes); return 0; }
  }
  pthread_mutex_lock(&g_acp.mu);
  const uint32_t apu = xnApuAdd(&g_acp.blocks, va, bytes, size, (uint32_t)align, own);
  if (apu) { g_acp.allocs++; g_acp.reused += (uint64_t)again; }
  pthread_mutex_unlock(&g_acp.mu);
  if (!apu) { memDecommit(rt->mem, va, bytes); memRelease(rt->mem, va, bytes); return 0; }   // better no memory than some the decoder can't find
  if (out_va) *out_va = va;
  return apu;
}

static uint64_t acp_unmap_apu(uint32_t apu) {
  pthread_mutex_lock(&g_acp.mu);
  const uint64_t res = xnApuToVa(&g_acp.blocks, apu);
  pthread_mutex_unlock(&g_acp.mu);
  return res;
}

static uint32_t acp_map_va(uint64_t va) {
  pthread_mutex_lock(&g_acp.mu);
  const uint32_t res = xnApuFromVa(&g_acp.blocks, va);
  pthread_mutex_unlock(&g_acp.mu);
  return res;
}

static void dyn_apu_alloc(XnRuntime *rt, cpu_ctx *ctx, uint64_t caller,
                          const char *dll, const char *name, uint32_t ord) {
  (void)caller; (void)dll; (void)name; (void)ord;
  uint64_t *g = cpu_ctx_gpr(ctx);
  uint64_t out_va_ptr = g[CPU_RCX], out_apu_ptr = g[CPU_RDX];
  uint64_t sz = (uint32_t)g[CPU_R8], align = (uint32_t)g[CPU_R9];
  uint64_t va = 0;
  uint32_t apu = acp_alloc_block(rt, sz, align, 0, &va);
  if (!apu) { g[CPU_RAX] = (uint64_t)(uint32_t)E_OUTOFMEMORY; return; }
  if (out_va_ptr)  hostWrite(m30GlueHostRt(rt->glue), out_va_ptr, &va, 8);
  if (out_apu_ptr) hostWrite(m30GlueHostRt(rt->glue), out_apu_ptr, &apu, 4);
  g[CPU_RAX] = 0;
}

// ApuFree(va)
static void dyn_apu_free(XnRuntime *rt, cpu_ctx *ctx, uint64_t caller,
                         const char *dll, const char *name, uint32_t ord) {
  (void)rt; (void)caller; (void)dll; (void)name; (void)ord;
  uint64_t *g = cpu_ctx_gpr(ctx);
  if (g[CPU_RCX]) acp_free_block(g[CPU_RCX]);
  g[CPU_RAX] = 0;
}

static void dyn_apu_map_va(XnRuntime *rt, cpu_ctx *ctx, uint64_t caller,
                           const char *dll, const char *name, uint32_t ord) {
  (void)rt; (void)caller; (void)dll; (void)name; (void)ord;
  uint64_t *g = cpu_ctx_gpr(ctx);
  g[CPU_RAX] = acp_map_va(g[CPU_RCX]);
}

static void dyn_apu_map_apu(XnRuntime *rt, cpu_ctx *ctx, uint64_t caller,
                            const char *dll, const char *name, uint32_t ord) {
  (void)rt; (void)caller; (void)dll; (void)name; (void)ord;
  uint64_t *g = cpu_ctx_gpr(ctx);
  g[CPU_RAX] = acp_unmap_apu((uint32_t)g[CPU_RCX]);
}

static void dyn_apu_is_va_valid(XnRuntime *rt, cpu_ctx *ctx, uint64_t caller,
                                const char *dll, const char *name, uint32_t ord) {
  (void)rt; (void)caller; (void)dll; (void)name; (void)ord;
  uint64_t *g = cpu_ctx_gpr(ctx);
  uint32_t apu = acp_map_va(g[CPU_RCX]);
  uint32_t align = (uint32_t)g[CPU_RDX];
  g[CPU_RAX] = (apu != 0 && (align == 0 || (apu % align) == 0)) ? 1u : 0u;
}

static void acp_post_locked(uint32_t kind, const void *data, size_t len) {
  if ((g_acp.mask & kind) == 0) return;
  uint32_t lim = g_acp.cap ? g_acp.cap : ACP_MSG_CAP;
  if (lim > ACP_MSG_CAP) lim = ACP_MSG_CAP;
  if (g_acp.count >= lim) { g_acp.dropped++; return; }
  uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  if (!g_acp.t0_ns) g_acp.t0_ns = now;
  XnAcpMsg m; memset(&m, 0, sizeof m);
  m.kind = kind;
  m.dropped = g_acp.dropped; g_acp.dropped = 0;
  m.usec = (uint32_t)((now - g_acp.t0_ns) / 1000ull);
  if (data && len) memcpy(m.data, data, len > 16 ? 16 : len);
  g_acp.msgs[g_acp.tail] = m;
  g_acp.tail = (g_acp.tail + 1u) % ACP_MSG_CAP;
  g_acp.count++;
}

static void com_dispatch_acphal(XnRuntime *rt, cpu_ctx *ctx, uint32_t kind, uint32_t slot, uint64_t obj_va, void *host_ptr) {
  (void)kind; (void)obj_va; (void)host_ptr;
  uint64_t *g = cpu_ctx_gpr(ctx);
  HostRt *hrt = m30GlueHostRt(rt->glue);
  // IAcpHal vtable starts directly at slot 0 (NOT IUnknown):
  // 0: Connect(this, cmds, msgs), 1: Disconnect(this), 2: SubmitCommand(this, cmd, id, frame, data, notif_apu),
  // 3: PopMessage(this, *msg) -> bool, 4: GetMessageCount(this) -> u32, 5: Release(this)
  switch (slot) {
    case 0: { // Connect
      pthread_mutex_lock(&g_acp.mu);
      g_acp.connected = 1;
      g_acp.cap = (uint32_t)g[CPU_R8];
      if (!g_acp.t0_ns) g_acp.t0_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
      pthread_mutex_unlock(&g_acp.mu);
      rt_log("IAcpHal::Connect(cmds=%u msgs=%u) -> S_OK", (uint32_t)g[CPU_RDX], (uint32_t)g[CPU_R8]);
      g[CPU_RAX] = 0; return;
    }
    case 1: { // Disconnect
      pthread_mutex_lock(&g_acp.mu);
      acp_post_locked(0x80u, NULL, 0);
      g_acp.connected = 0;
      pthread_mutex_unlock(&g_acp.mu);
      g[CPU_RAX] = 0; return;
    }
    case 2: { // SubmitCommand(this, cmd=RDX, id=R8, frame=R9, data=stack5, notif_apu=stack6)
      uint32_t cmd = (uint32_t)g[CPU_RDX];
      uint64_t id = g[CPU_R8];
      uint64_t data_va = xgr_stack_u64(rt, g[CPU_RSP], 5);
      uint32_t notif_apu = (uint32_t)xgr_stack_u64(rt, g[CPU_RSP], 6);
      uint32_t words[4] = {0};
      // A payload is as long as its command says: a context number for 5 and 7, and a block count after it for 0x12.
      if (data_va) hostRead(hrt, data_va, words, cmd == 0x12u || cmd == 1u ? 8 : 4);
      static _Atomic uint32_t sub_log = 0;
      if (atomic_fetch_add(&sub_log, 1) < 12)
        rt_log("IAcpHal::SubmitCommand(cmd=%u id=0x%llx w=[0x%x,0x%x] notif=0x%x)", cmd, (unsigned long long)id, words[0], words[1], notif_apu);
      // 5: decode this XMA context, 7: stop, 0x12: so many blocks of its output have been read
      XnXma *xma = atomic_load(&g_acp.xma);
      if (xma && cmd == 5u) xnXmaEnable(xma, words[0]);
      else if (xma && cmd == 7u) xnXmaDisable(xma, words[0]);
      else if (xma && cmd == 0x12u) xnXmaAdvance(xma, words[0], words[1]);
      pthread_mutex_lock(&g_acp.mu);
      if (cmd == 2u) g_acp.mask |= words[0];       // REGISTER_MESSAGES
      else if (cmd == 3u) g_acp.mask &= ~words[0]; // UNREGISTER_MESSAGES
      else if (cmd == 1u) acp_post_locked(0x02u, &words[1], 4); // LOAD_FLOWGRAPH -> FLOWGRAPH_COMPLETED
      if (id != 0) {
        uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        uint32_t fr = (uint32_t)(((now - g_acp.t0_ns) / 1000ull) * 375ull / 1000000ull);
        uint8_t done[16];
        memcpy(done + 0, &cmd, 4);
        memcpy(done + 4, &id, 8);
        memcpy(done + 12, &fr, 4);
        acp_post_locked(0x10u, done, 16); // COMMAND_COMPLETED
      }
      pthread_mutex_unlock(&g_acp.mu);
      if (notif_apu) {
        uint64_t nva = acp_unmap_apu(notif_apu);
        if (nva) { uint32_t one = 1u; hostWrite(hrt, nva, &one, 4); }
      }
      g[CPU_RAX] = 0; return;
    }
    case 3: { // PopMessage(this, *out) -> bool
      XnAcpMsg m; int have = 0;
      pthread_mutex_lock(&g_acp.mu);
      if (g_acp.count > 0) {
        m = g_acp.msgs[g_acp.head];
        g_acp.head = (g_acp.head + 1u) % ACP_MSG_CAP;
        g_acp.count--;
        have = 1;
      }
      pthread_mutex_unlock(&g_acp.mu);
      if (have && g[CPU_RDX]) hostWrite(hrt, g[CPU_RDX], &m, sizeof m);
      g[CPU_RAX] = have ? 1u : 0u; return;
    }
    case 4: { // GetMessageCount
      pthread_mutex_lock(&g_acp.mu);
      uint32_t n = g_acp.count;
      pthread_mutex_unlock(&g_acp.mu);
      g[CPU_RAX] = n; return;
    }
    default: g[CPU_RAX] = 0; return;
  }
}

static void dyn_acphal_alloc_shape_contexts(XnRuntime *rt, cpu_ctx *ctx, uint64_t caller,
                                            const char *dll, const char *name, uint32_t ord) {
  (void)caller; (void)dll; (void)name; (void)ord;
  uint64_t *g = cpu_ctx_gpr(ctx);
  uint64_t sc_va = g[CPU_RCX];
  if (!sc_va) { g[CPU_RAX] = (uint64_t)(uint32_t)E_INVALIDARG; return; }
  // Packed ShapeContexts: counts[6] (+0x00), arrays[6] (+0x18, so arrays[4] @ +0x38), apu[6] (+0x48)
  static const uint32_t kCtxBytes[6] = { 32u, 256u, 256u, 16u, 64u, 256u };
  uint32_t counts[6] = {0};
  hostRead(m30GlueHostRt(rt->glue), sc_va, counts, sizeof counts);
  uint64_t arrays[6] = {0};
  uint32_t apus[6] = {0};
  for (int i = 0; i < 6; i++) {
    if (!counts[i]) continue;
    uint64_t sz = (uint64_t)counts[i] * kCtxBytes[i];
    uint64_t va = 0;
    uint32_t apu = acp_alloc_block(rt, sz, 256, 1, &va);
    if (!apu) { g[CPU_RAX] = (uint64_t)(uint32_t)E_OUTOFMEMORY; return; }
    arrays[i] = va;
    apus[i] = apu;
  }
  hostWrite(m30GlueHostRt(rt->glue), sc_va + 0x18, arrays, sizeof arrays);
  hostWrite(m30GlueHostRt(rt->glue), sc_va + 0x48, apus, sizeof apus);
  if (counts[4]) { // a second allocation would leave the first one's contexts without a decoder; titles allocate once
    XnCodecMem cm = codec_mem(rt);
    XnXma *x = xnXmaCreate(&cm, arrays[4], counts[4], 1), *none = NULL;
    pthread_mutex_lock(&g_kid_mu);
    KidMode *kid = atomic_load(&rt->kid);
    if (__builtin_expect(kid != NULL, 0)) xnXmaSetKidMode(x, kid);
    const bool in_use = x && atomic_compare_exchange_strong(&g_acp.xma, &none, x);
    pthread_mutex_unlock(&g_kid_mu);
    if (!in_use) {
      xnXmaDestroy(x);
      rt_log("XMA contexts: no decoder for this allocation");
    }
  }
  rt_log("AcpHalAllocateShapeContexts(nXma=%u) -> S_OK va=0x%llx apu=0x%x", counts[4], (unsigned long long)arrays[4], apus[4]);
  g[CPU_RAX] = 0;
}

static void dyn_acphal_create(XnRuntime *rt, cpu_ctx *ctx, uint64_t caller,
                              const char *dll, const char *name, uint32_t ord) {
  (void)caller; (void)dll; (void)name; (void)ord;
  uint64_t *g = cpu_ctx_gpr(ctx);
  uint64_t pp_va = g[CPU_RCX];
  if (!pp_va) { g[CPU_RAX] = (uint64_t)(uint32_t)E_POINTER; return; }
  os_unfair_lock_lock(&rt->com_mu);
  com_register_kind_locked(rt, COM_KIND_ACPHAL, "IAcpHal", 16, com_dispatch_acphal);
  static int acphal_sentinel = 1;
  uint64_t proxy_va = com_alloc_proxy_locked(rt, COM_KIND_ACPHAL, &acphal_sentinel, NULL, 1);
  os_unfair_lock_unlock(&rt->com_mu);
  hostWrite(m30GlueHostRt(rt->glue), pp_va, &proxy_va, 8);
  rt_log("AcpHalCreate -> S_OK proxy=0x%llx", (unsigned long long)proxy_va);
  g[CPU_RAX] = 0;
}

static uint64_t rt_alloc_upload_ring(XnRuntime *rt, uint64_t size, uint64_t align);
static int rt_phys_scatter(void *ctx, const uint64_t *vas, const uint32_t *pages, uint32_t n, uint32_t rights);
static int rt_gpu_map_scatter(XnRuntime *rt, const uint64_t *vas, const uint32_t *pages, uint32_t n);
static int rt_gpu_map_queue_scatter(XnRuntime *rt, void *inner_queue, const uint64_t *vas, const uint32_t *pages, uint32_t n);
static void rt_view_rows_kick(XnRuntime *rt, uint64_t cur_pres);
static void rt_view_rows_quiesce(void);
// the present number of the last exact descriptor-heap census (0: none yet); `cage` is its age.
static _Atomic uint64_t g_exact_census_pres;
static void rt_cpm_wait_va(XnRuntime *rt, uint64_t va, uint64_t bytes);
static void rt_maps_hold_pump(XnRuntime *rt, int force);
#include "xnative_wasapi.inc"
#include "xnative_d3d12_bridge.inc"

// ---- Native AMD FidelityFX API -> Metal 4 Upscale ----
static void dyn_ffx_api(XnRuntime *rt, cpu_ctx *ctx, uint64_t caller,
                        const char *dll, const char *name, uint32_t ord) {
  (void)caller; (void)dll; (void)ord;
  uint64_t *g = cpu_ctx_gpr(ctx);
  HostRt *hrt = m30GlueHostRt(rt->glue);
  if (!name) { g[CPU_RAX] = 0; return; }

  if (strcmp(name, "ffxCreateContext") == 0) {
    uint64_t ctx_ptr = g[CPU_RCX], desc_va = g[CPU_RDX];
    uint64_t handle = 0x4646580000000001ull;
    if (ctx_ptr) hostWrite(hrt, ctx_ptr, &handle, 8);
    uint64_t cur = desc_va;
    for (int hop = 0; cur && hop < 8; hop++) {
      uint64_t hdr[6] = {0};
      if (hostRead(hrt, cur, hdr, sizeof hdr) != 0) break;
      rt_log("FFX ffxCreateContext header[%d] type=0x%llx words=[0x%llx, 0x%llx, 0x%llx, 0x%llx]",
             hop, (unsigned long long)hdr[0], (unsigned long long)hdr[2], (unsigned long long)hdr[3],
             (unsigned long long)hdr[4], (unsigned long long)hdr[5]);
      cur = hdr[1];
    }
    g[CPU_RAX] = 0; return;
  }

  if (strcmp(name, "ffxDestroyContext") == 0) {
    uint64_t zero = 0;
    if (g[CPU_RCX]) hostWrite(hrt, g[CPU_RCX], &zero, 8);
    execResetScalers();
    g[CPU_RAX] = 0; return;
  }

  if (strcmp(name, "ffxConfigure") == 0) {
    static _Atomic uint32_t cfg_n = 0;
    uint64_t type = 0;
    if (g[CPU_RDX]) hostRead(hrt, g[CPU_RDX], &type, 8);
    if (atomic_fetch_add(&cfg_n, 1) < 12)
      rt_log("FFX ffxConfigure(type=0x%llx) -> OK", (unsigned long long)type);
    g[CPU_RAX] = 0; return;
  }

  if (strcmp(name, "ffxQuery") == 0) {
    uint64_t desc_va = g[CPU_RDX];
    uint64_t hdr[8] = {0};
    if (!desc_va || hostRead(hrt, desc_va, hdr, sizeof hdr) != 0) { g[CPU_RAX] = 0; return; }
    uint64_t type = hdr[0];
    static _Atomic uint32_t q_log = 0;
    if (atomic_fetch_add(&q_log, 1) < 20)
      rt_log("FFX ffxQuery(type=0x%llx)", (unsigned long long)type);
    if (type == 0x00000004ull) { // FFX_API_QUERY_DESC_TYPE_GET_VERSIONS
      uint64_t out_cnt_va = hdr[4], ids_va = hdr[5], names_va = hdr[6];
      uint64_t one = 1ull, vid = 0x00030001ull;
      if (!rt->ffx_ver_str_va) {
        uint64_t va = 0;
        if (memReserve(rt->mem, 0, MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &va) == MEM_OK &&
            memCommit(rt->mem, va, MEM_PAGE, MEM_R | MEM_W, 0) == MEM_OK) {
          static const char vs[] = "3.1.0";
          hostWrite(hrt, va, vs, sizeof vs);
          rt->ffx_ver_str_va = va;
        }
      }
      if (out_cnt_va) hostWrite(hrt, out_cnt_va, &one, 8);
      if (ids_va) hostWrite(hrt, ids_va, &vid, 8);
      if (names_va && rt->ffx_ver_str_va) hostWrite(hrt, names_va, &rt->ffx_ver_str_va, 8);
    } else if (type == 0x00010002ull) { // GETUPSCALERATIOFROMQUALITYMODE
      uint32_t qm = (uint32_t)hdr[2];
      uint64_t out_va = hdr[3];
      float ratio;
      if (rt->scale.render_scale_set) {
        ratio = xnScaleFfxRatio(&rt->scale);
      } else {
        ratio = (qm == 0) ? 1.0f : (qm == 1) ? 1.5f : (qm == 2) ? 1.7f : (qm == 3) ? 2.0f : (qm == 4) ? 3.0f : 1.5f;
      }
      if (out_va) hostWrite(hrt, out_va, &ratio, 4);
    } else if (type == 0x00010003ull) { // GETRENDERRESOLUTIONFROMQUALITYMODE
      uint32_t dw = (uint32_t)(hdr[2] & 0xffffffffu), dh = (uint32_t)(hdr[2] >> 32);
      uint32_t qm = (uint32_t)hdr[3];
      uint64_t rw_va = hdr[4], rh_va = hdr[5];
      uint32_t rw = dw, rh = dh;
      if (rt->scale.render_scale_set) {
        xnScaleRenderDims(&rt->scale, dw, dh, &rw, &rh);
      } else {
        float ratio = (qm == 0) ? 1.0f : (qm == 1) ? 1.5f : (qm == 2) ? 1.7f : (qm == 3) ? 2.0f : (qm == 4) ? 3.0f : 1.5f;
        rw = (uint32_t)((float)dw / ratio + 0.5f);
        rh = (uint32_t)((float)dh / ratio + 0.5f);
        if (rw < 64) rw = dw;
        if (rh < 64) rh = dh;
      }
      if (rw_va) hostWrite(hrt, rw_va, &rw, 4);
      if (rh_va) hostWrite(hrt, rh_va, &rh, 4);
    } else if (type == 0x00010004ull) { // GETJITTERPHASECOUNT
      int32_t phase = 8;
      if (rt->scale.metalfx_spatial > 0) {
        phase = 1;
      } else {
        uint32_t rw_ = (uint32_t)hdr[2], dw_ = (uint32_t)(hdr[2] >> 32);
        if (rw_ && dw_) { float q = (float)dw_ / (float)rw_; phase = (int32_t)(8.0f * q * q); }
      }
      if (hdr[3]) hostWrite(hrt, hdr[3], &phase, 4);
    } else if (type == 0x00010005ull) { // GETJITTEROFFSET (Halton 2, 3 centered in [-0.5, 0.5))
      float v[2] = {0.0f, 0.0f};
      if (rt->scale.metalfx_spatial <= 0) {
        int32_t index = (int32_t)hdr[2], phases = (int32_t)(hdr[2] >> 32);
        for (int k = 0; k < 2 && phases > 0; k++) {
          float fr = 1.0f;
          for (int n = (index % phases) + 1; n > 0; n /= 2 + k) {
            fr /= (float)(2 + k);
            v[k] += fr * (float)(n % (2 + k));
          }
          v[k] -= 0.5f;
        }
      }
      if (hdr[3]) hostWrite(hrt, hdr[3], &v[0], 4);
      if (hdr[4]) hostWrite(hrt, hdr[4], &v[1], 4);
    }
    g[CPU_RAX] = 0; return;
  }

  if (strcmp(name, "ffxDispatch") == 0) {
    uint64_t desc_va = g[CPU_RDX];
    uint8_t buf[0x200] = {0};
    if (!desc_va || hostRead(hrt, desc_va, buf, sizeof buf) != 0) { g[CPU_RAX] = 0; return; }
    uint64_t type = 0, cl_va = 0;
    memcpy(&type, buf + 0x00, 8);
    memcpy(&cl_va, buf + 0x10, 8);
    static _Atomic uint32_t disp_log = 0;
    uint32_t dn = atomic_fetch_add(&disp_log, 1);
    if (type == 0x00010001ull) { // FFX_API_DISPATCH_DESC_TYPE_UPSCALE
      void *cl = com_unwrap_proxy(rt, cl_va, COM_KIND_D3D_LIST);
      uint64_t src_va = 0, dst_va = 0;
      memcpy(&src_va, buf + 0x18, 8);
      memcpy(&dst_va, buf + 0x138, 8);
      void *src_res = com_unwrap_proxy(rt, src_va, COM_KIND_D3D_RES);
      void *dst_res = com_unwrap_proxy(rt, dst_va, COM_KIND_D3D_RES);
      if (dn < 5 || !src_res || !dst_res) {
        // Scan all 8-byte aligned slots for D3D12 resource proxies to verify exact struct layout
        void *first_r = NULL, *last_r = NULL;
        for (uint32_t off = 0x18; off + 8 <= 0x1a0; off += 8) {
          uint64_t p = 0; memcpy(&p, buf + off, 8);
          void *r = com_unwrap_proxy(rt, p, COM_KIND_D3D_RES);
          if (r) {
            uint32_t rw = 0, rh = 0, rf = 0;
            ExecHandle th = gfxXsResourceTex(r, &rw, &rh, &rf);
            if (dn < 3) rt_log("  FFX Dispatch res @ +0x%x: proxy=0x%llx tex=%u %ux%u fmt=%u",
                               off, (unsigned long long)p, th, rw, rh, rf);
            if (!first_r) first_r = r;
            last_r = r;
          }
        }
        if (!src_res) src_res = first_r;
        if (!dst_res) dst_res = last_r;
      }
      uint32_t rw = 0, rh = 0, uw = 0, uh = 0;
      memcpy(&rw, buf + 0x178, 4); memcpy(&rh, buf + 0x17c, 4);
      memcpy(&uw, buf + 0x180, 4); memcpy(&uh, buf + 0x184, 4);
      uint32_t sw = 0, sh = 0, sf = 0, dw = 0, dh = 0, df = 0;
      if (src_res) gfxXsResourceTex(src_res, &sw, &sh, &sf);
      if (dst_res) gfxXsResourceTex(dst_res, &dw, &dh, &df);
      if (rw > 0 && rw <= sw && rh > 0 && rh <= sh) { sw = rw; sh = rh; }
      if (uw > 0 && uw <= dw && uh > 0 && uh <= dh) { dw = uw; dh = uh; }
      GfxScale sp = {.color = src_res, .output = dst_res, .in = {sw, sh}, .out = {dw, dh}, .flags = 2u | 4u};
      uint64_t zva = 0, mva = 0, rva2 = 0;
      memcpy(&zva, buf + 0x48, 8); memcpy(&mva, buf + 0x78, 8); memcpy(&rva2, buf + 0xd8, 8);
      sp.depth = com_unwrap_proxy(rt, zva, COM_KIND_D3D_RES);
      sp.motion = com_unwrap_proxy(rt, mva, COM_KIND_D3D_RES);
      sp.reactive = rva2 ? com_unwrap_proxy(rt, rva2, COM_KIND_D3D_RES) : NULL;
      memcpy(sp.jitter, buf + 0x168, 8);
      memcpy(sp.motion_scale, buf + 0x170, 8);
      memcpy(&sp.pre_exposure, buf + 0x194, 4);
      if (g_xn_frame_gen_can) {
        memcpy(sp.camera, buf + 0x19c, sizeof sp.camera);
        memcpy(&sp.frame_time_delta_ms, buf + 0x190, 4);   // -> MetalFX fi.deltaTime (XNATIVE_FG_FFX_DT)
      }
      if (buf[0x198]) sp.flags |= 1u;
      HRESULT hr = (cl && src_res && dst_res && sp.depth && sp.motion) ? gfxXsScale(cl, &sp) : E_INVALIDARG;
      if (hr != S_OK && cl && src_res && dst_res) hr = gfxXsBlitUpscale(cl, src_res, sw, sh, dst_res, dw, dh);
      if (dn < 12) {
        uint8_t en_sharp = buf[0x188]; float sharp_val = 0.0f; memcpy(&sharp_val, buf + 0x18c, 4);
        rt_log("FFX ffxDispatch(UPSCALE) cl=%p src=%p(%ux%u fmt=%u) -> dst=%p(%ux%u fmt=%u) jitter=(%.4f,%.4f) mv_scale=(%.4f,%.4f) pre=%.4f reset=%u sharp=%u(%.3f) hr=0x%08x",
               cl, src_res, sw, sh, sf, dst_res, dw, dh, df,
               sp.jitter[0], sp.jitter[1], sp.motion_scale[0], sp.motion_scale[1],
               sp.pre_exposure, (unsigned)(sp.flags & 1u), (unsigned)en_sharp, sharp_val, (unsigned)hr);
      }
    } else if (dn < 10) {
      rt_log("FFX ffxDispatch(type=0x%llx cl=0x%llx) -> OK", (unsigned long long)type, (unsigned long long)cl_va);
    }
    g[CPU_RAX] = 0; return;
  }
  g[CPU_RAX] = 0;
}

// ---- Guest BVH Builder Metal 4 HW RT Post-Hook Bridge ----
// Intercepts title calls to the guest BVH builder build/copy/rehydrate exports via IAT patching:
// Only mode answers Prebuild from Metal and records the other calls without entering the DLL.
// Beside mode keeps the guest builder for unreplaced shaders.
// 1. Pre-hook saves (caller_rip, cmdlist_va, args) in TLS and redirects into the real guest
//    BVH builder export (so guest RDNA2 BVH4 buffers remain 100% intact for metadata/fallback).
// 2. When the guest BVH builder returns, post-hook records native Metal 4 EXEC_OP_BUILD_AS / EXEC_OP_COPY_AS
//    directly on the same command list (strictly ordered AFTER guest BVH4 build dispatches).
enum {
  BVH_HOOK_PREBUILD = 0,
  BVH_HOOK_BUILD_ONE = 1,
  BVH_HOOK_BUILD_BATCH2X = 2,
  BVH_HOOK_COPY = 3,
  BVH_HOOK_REHYDRATE_BATCH = 4,
};
typedef struct {
  uint64_t caller_rip;
  uint64_t entry_rsp;
  uint64_t cl_va;
  uint64_t arg2;
  uint64_t arg3;
  uint32_t arg4;
  uint32_t kind;
} XnBvhCallFrame;
static __thread XnBvhCallFrame g_bvh_stk[8];
static __thread int g_bvh_depth = 0;
static uint64_t g_bvh_post_va = 0;
typedef struct {
  const char *export_name;
  uint32_t kind;
  uint64_t real_va;
  uint64_t thunk_va;
} XnBvhHookSlot;
static XnBvhHookSlot g_bvh_hooks[] = {
  {"?GetRaytracingAccelerationStructurePrebuildInfo@XboxBvhBuilder@@", BVH_HOOK_PREBUILD, 0, 0},
  {"?BuildRaytracingAccelerationStructure@XboxBvhBuilder@@QEAAXPEAUID3D12GraphicsCommandList4@@PEBUD3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC@@IPEBUD3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC@@@Z", BVH_HOOK_BUILD_ONE, 0, 0},
  {"?BuildRaytracingAccelerationStructureBatched2X@XboxBvhBuilder@@QEAAXPEAUID3D12GraphicsCommandList6@@IPEBUD3D12XBOX_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_BATCHED_DESC2@@@Z", BVH_HOOK_BUILD_BATCH2X, 0, 0},
  {"?CopyRaytracingAccelerationStructure@XboxBvhBuilder@@QEAAXPEAUID3D12GraphicsCommandList4@@_K1W4D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE@@@Z", BVH_HOOK_COPY, 0, 0},
  {"?RehydrateRaytracingAccelerationStructureBatched2X@XboxBvhBuilder@@QEAAJPEAUID3D12GraphicsCommandList8@@IPEBUD3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC@@PEB_K@Z", BVH_HOOK_REHYDRATE_BATCH, 0, 0},
  {"?RehydrateRaytracingAccelerationStructureBatchedX@XboxBvhBuilder@@QEAAJPEAUID3D12GraphicsCommandList8@@IPEBUD3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC@@@Z", BVH_HOOK_REHYDRATE_BATCH, 0, 0},
};
static _Atomic uint64_t g_bvh_hook_calls = 0;

static int bvh_read(void *hrt, uint64_t va, void *dst, size_t bytes) {
  return hostRead(hrt, va, dst, bytes);
}

static void bvh_record(XnRuntime *rt, XnBvhCallFrame f, uint64_t post) {
  void *cl = f.cl_va ? com_unwrap_proxy(rt, f.cl_va, COM_KIND_D3D_LIST) : NULL;
  if (cl) {
    uint64_t n = atomic_fetch_add_explicit(&g_bvh_hook_calls, 1, memory_order_relaxed);
    if (f.kind == BVH_HOOK_BUILD_ONE) {
      if (gfxXsBuildAS(cl, f.arg2) == S_OK && post)
        gfxXsPostBuildAS(cl, f.arg2, (uint32_t)f.arg3, post);
    } else if (f.kind == BVH_HOOK_BUILD_BATCH2X) {
      if (xnHwRtMode() == XN_HW_RT_ONLY)
        (void)gfxXsBuildASBatched2XWithPost(cl, (uint32_t)f.arg2, f.arg3);
      else
        (void)gfxXsBuildASBatched2X(cl, (uint32_t)f.arg2, f.arg3, 80u);
    } else if (f.kind == BVH_HOOK_REHYDRATE_BATCH) {
      (void)gfxXsRehydrateASBatched(cl, (uint32_t)f.arg2, f.arg3);
    } else if (f.kind == BVH_HOOK_COPY) {
      (void)gfxXsCopyAS(cl, f.arg2, f.arg3, f.arg4);
    }
    if (n < 8) {
      rt_log("[HW_RT] XboxBvhBuilder record kind=%u cl=%p arg2=0x%llx arg3=0x%llx",
             f.kind, cl, (unsigned long long)f.arg2, (unsigned long long)f.arg3);
    }
  }
}

static void dyn_bvh_post(XnRuntime *rt, cpu_ctx *ctx, uint64_t caller,
                         const char *dll, const char *name, uint32_t ord) {
  (void)caller; (void)dll; (void)name; (void)ord;
  if (g_bvh_depth <= 0) return;
  uint64_t *g = cpu_ctx_gpr(ctx);
  int match = g_bvh_depth - 1;
  while (match >= 0 && g_bvh_stk[match].entry_rsp + 8ull != g[CPU_RSP]) match--;
  if (match < 0) return;
  XnBvhCallFrame f = g_bvh_stk[match];
  g_bvh_depth = match;
  bvh_record(rt, f, 0);
  // Return to original caller preserving RAX & RSP.
  g[CPU_RSP] -= 8;
  hostWrite(m30GlueHostRt(rt->glue), g[CPU_RSP], &f.caller_rip, 8);
}

static void dyn_bvh_pre(XnRuntime *rt, cpu_ctx *ctx, uint64_t caller,
                        const char *dll, const char *name, uint32_t ord) {
  (void)dll; (void)name;
  uint64_t *g = cpu_ctx_gpr(ctx);
  if (ord >= sizeof g_bvh_hooks / sizeof *g_bvh_hooks) return;
  const XnBvhHookSlot *slot = &g_bvh_hooks[ord];
  if (!slot->real_va) return;
  uint32_t arg4 = 0;
  if (slot->kind == BVH_HOOK_COPY) {
    hostRead(m30GlueHostRt(rt->glue), g[CPU_RSP] + 0x28u, &arg4, 4);
  }
  if (xnHwRtMode() == XN_HW_RT_ONLY) {
    HostRt *hrt = m30GlueHostRt(rt->glue);
    if (slot->kind == BVH_HOOK_PREBUILD) {
      uint64_t sizes[3] = {0};
      XnRtShape shape;
      if (xnRtReadShape(bvh_read, hrt, g[CPU_RDX], &shape)) {
        execRtPrebuild(rt->mtl_dev, &shape, sizes);
      }
      if (g[CPU_R9]) hostWrite(hrt, g[CPU_R9], sizes, sizeof sizes);
      static _Atomic unsigned logged;
      if (atomic_fetch_add_explicit(&logged, 1, memory_order_relaxed) < 4)
        rt_log("[HW_RT] Metal prebuild bytes=%llu scratch=%llu refit=%llu", sizes[0], sizes[1], sizes[2]);
    } else {
      uint64_t post = 0;
      if (slot->kind == BVH_HOOK_BUILD_ONE && g[CPU_R9])
        hostRead(hrt, g[CPU_RSP] + 0x28u, &post, sizeof post);
      bvh_record(rt, (XnBvhCallFrame){caller, g[CPU_RSP], g[CPU_RDX], g[CPU_R8], g[CPU_R9], arg4, slot->kind}, post);
    }
    g[CPU_RAX] = 0; // S_OK for rehydrate. The thunk returns to the original caller.
    return;
  }
  if (slot->kind != BVH_HOOK_PREBUILD && g_bvh_depth < 8 && g_bvh_post_va) {
    g_bvh_stk[g_bvh_depth++] = (XnBvhCallFrame){
      .caller_rip = caller,
      .entry_rsp = g[CPU_RSP],
      .cl_va = g[CPU_RDX],
      .arg2 = g[CPU_R8],
      .arg3 = g[CPU_R9],
      .arg4 = arg4,
      .kind = slot->kind,
    };
    // Replace return address at [rsp] with post-hook, then push real_va to tail-call the guest BVH builder.
    hostWrite(m30GlueHostRt(rt->glue), g[CPU_RSP], &g_bvh_post_va, 8);
  }
  g[CPU_RSP] -= 8;
  hostWrite(m30GlueHostRt(rt->glue), g[CPU_RSP], &slot->real_va, 8);
}

static uint64_t alloc_dyn_thunk(XnRuntime *rt, const char *dll, const char *name, uint32_t ord, XnDynFn fn);

static void install_xbox_bvh_hooks(XnRuntime *rt, const OsImportTable *itab) {
  if (!xnHwRtMode()) return;
  if (!rt || !itab) return;
  g_bvh_post_va = alloc_dyn_thunk(rt, "XboxBvhBuilder.dll", "__xn_bvh_post__", 0, dyn_bvh_post);
  if (!g_bvh_post_va) return;
  uint32_t patched = 0;
  HostRt *hrt = m30GlueHostRt(rt->glue);
  for (uint32_t i = 0; i < itab->n; i++) {
    const OsImport *r = &itab->rows[i];
    if (!r->dll || strcasecmp(r->dll, "XboxBvhBuilder.dll") != 0 || !r->name || !r->target) continue;
    for (size_t k = 0; k < sizeof g_bvh_hooks / sizeof *g_bvh_hooks; k++) {
      const char *symbol = g_bvh_hooks[k].export_name;
      if (g_bvh_hooks[k].kind == BVH_HOOK_PREBUILD) {
        if (strncmp(r->name, symbol, strlen(symbol))) continue;
      } else if (strcmp(symbol, r->name)) continue;
      if (!g_bvh_hooks[k].real_va) g_bvh_hooks[k].real_va = r->target;
      if (!g_bvh_hooks[k].thunk_va) {
        char tname[48];
        snprintf(tname, sizeof tname, "__xn_bvh_pre_%zu__", k);
        g_bvh_hooks[k].thunk_va = alloc_dyn_thunk(rt, "XboxBvhBuilder.dll", tname, (uint32_t)k, dyn_bvh_pre);
      }
      if (g_bvh_hooks[k].thunk_va && r->module < rt->space.nmodules) {
        uint64_t iat_va = rt->space.module[r->module]->base + r->iat_rva;
        uint32_t oldp = 0;
        if (memProtect(rt->mem, iat_va & ~0xfffull, 0x1000u, MEM_R | MEM_W, &oldp) == MEM_OK) {
          hostWrite(hrt, iat_va, &g_bvh_hooks[k].thunk_va, 8);
          if (oldp) (void)memProtect(rt->mem, iat_va & ~0xfffull, 0x1000u, oldp, NULL);
          patched++;
        }
      }
      break;
    }
  }
  if (patched) rt_log("[HW_RT] installed %u XboxBvhBuilder.dll hooks mode=%s", patched,
                      xnHwRtMode() == XN_HW_RT_ONLY ? "only" : "beside");
}

static void dyn_win32_window(XnRuntime *rt, cpu_ctx *ctx, uint64_t caller,
                             const char *dll, const char *name, uint32_t ord) {
  (void)caller; (void)dll; (void)ord;
  uint64_t *g = cpu_ctx_gpr(ctx);
  if (strcmp(name, "RegisterClassExA") == 0 || strcmp(name, "RegisterClassExW") == 0) {
    g[CPU_RAX] = 0xc001u; // non-zero ATOM
  } else if (strcmp(name, "CreateWindowExA") == 0 || strcmp(name, "CreateWindowExW") == 0) {
    rt_log("%s -> HWND 0x574e4401", name);
    g[CPU_RAX] = 0x574e4401ull;
  } else if (strcmp(name, "ShowWindow") == 0 || strcmp(name, "UpdateWindow") == 0 ||
             strcmp(name, "DestroyWindow") == 0 || strcmp(name, "SetWindowPos") == 0 ||
             strcmp(name, "TranslateMessage") == 0 || strcmp(name, "DispatchMessageA") == 0 ||
             strcmp(name, "DispatchMessageW") == 0) {
    g[CPU_RAX] = 1;
  } else if (strcmp(name, "PeekMessageA") == 0 || strcmp(name, "PeekMessageW") == 0) {
    g[CPU_RAX] = 0; // no messages
  } else if (strcmp(name, "GetClientRect") == 0 || strcmp(name, "GetWindowRect") == 0) {
    int32_t w = rt->scale.display_res_set ? (int32_t)rt->scale.display_w : 1920;
    int32_t h = rt->scale.display_res_set ? (int32_t)rt->scale.display_h : 1080;
    int32_t rect[4] = {0, 0, w, h};
    if (g[CPU_RDX]) hostWrite(m30GlueHostRt(rt->glue), g[CPU_RDX], rect, sizeof rect);
    g[CPU_RAX] = 1;
  } else if (strcmp(name, "GetSystemMetrics") == 0) {
    uint32_t idx = (uint32_t)g[CPU_RCX];
    uint32_t w = rt->scale.display_res_set ? rt->scale.display_w : 1920u;
    uint32_t h = rt->scale.display_res_set ? rt->scale.display_h : 1080u;
    g[CPU_RAX] = (idx == 0) ? w : (idx == 1) ? h : 0;
  } else {
    g[CPU_RAX] = 0;
  }
}

static void dyn_etw_register(XnRuntime *rt, cpu_ctx *ctx, uint64_t caller,
                             const char *dll, const char *name, uint32_t ord) {
  (void)caller; (void)dll; (void)ord;
  uint64_t *g = cpu_ctx_gpr(ctx);
  uint64_t h = 0x4554570000000001ull;
  if (strcmp(name, "EventRegister") == 0) {
    if (g[CPU_R9]) hostWrite(m30GlueHostRt(rt->glue), g[CPU_R9], &h, 8);
  } else if (strncmp(name, "RegisterTraceGuids", 18) == 0) {
    uint64_t out_va = 0;
    if (hostRead(m30GlueHostRt(rt->glue), g[CPU_RSP] + 0x40, &out_va, 8) == 0 && out_va) {
      hostWrite(m30GlueHostRt(rt->glue), out_va, &h, 8);
    }
  }
  g[CPU_RAX] = 0; // ERROR_SUCCESS
}

static void dyn_xapu_connect(XnRuntime *rt, cpu_ctx *ctx, uint64_t caller,
                             const char *dll, const char *name, uint32_t ord) {
  (void)caller; (void)dll; (void)name; (void)ord;
  uint64_t *g = cpu_ctx_gpr(ctx);
  uint64_t desc_va = g[CPU_RCX], caps_va = g[CPU_RDX], conn_va = g[CPU_R8];
  uint64_t sz = 0x200000ull;
  if (desc_va) {
    uint32_t w3 = 0;
    if (hostRead(m30GlueHostRt(rt->glue), desc_va + 12, &w3, 4) == 0 && w3 > sz && w3 <= 0x10000000u)
      sz = (w3 + 0xffffull) & ~0xffffull;
  }
  uint64_t shared_va = 0;
  if (memReserve(rt->mem, 0, sz, MEM_PAGE, MEM_LO, MEM_HI, &shared_va) != MEM_OK ||
      memCommit(rt->mem, shared_va, sz, MEM_R | MEM_W, 0) != MEM_OK) {
    g[CPU_RAX] = (uint64_t)(uint32_t)E_OUTOFMEMORY;
    return;
  }
  uint64_t caps[2] = {shared_va, 0};
  uint64_t handle = 0x5841505500000001ull;
  hostWrite(m30GlueHostRt(rt->glue), caps_va, caps, sizeof caps);
  hostWrite(m30GlueHostRt(rt->glue), conn_va, &handle, 8);
  XnCodecMem cm = codec_mem(rt);
  XnXapu *xapu = xnXapuCreate(&cm, shared_va, sz), *none = NULL;
  pthread_mutex_lock(&g_kid_mu);
  KidMode *kid = atomic_load(&rt->kid);
  if (__builtin_expect(kid != NULL, 0)) xnXapuSetKidMode(xapu, kid);
  const bool in_use = xapu && atomic_compare_exchange_strong(&g_xapu, &none, xapu);
  pthread_mutex_unlock(&g_kid_mu);
  if (!in_use) {
    xnXapuDestroy(xapu);
    g[CPU_RAX] = (uint64_t)(uint32_t)E_OUTOFMEMORY;
    return;
  }
  rt_log("XApuConnect -> S_OK shared=0x%llx size=0x%llx", (unsigned long long)shared_va, (unsigned long long)sz);
  g[CPU_RAX] = 0;
}

// XApuEnqueueCommand(conn, *cmd, *seq), XApuGetResultCount(conn, NULL), XApuDequeueResult(conn, *result), XApuDisconnect(conn)
static void dyn_xapu(XnRuntime *rt, cpu_ctx *ctx, uint64_t caller,
                     const char *dll, const char *name, uint32_t ord) {
  (void)caller; (void)dll; (void)ord;
  uint64_t *g = cpu_ctx_gpr(ctx);
  HostRt *hrt = m30GlueHostRt(rt->glue);
  XnXapu *x = atomic_load(&g_xapu);
  if (strcmp(name, "XApuDisconnect") == 0) {
    atomic_store(&g_xapu, NULL); // not freed: another thread can be in a call on it, and its worker just waits
    g[CPU_RAX] = 0;
  } else if (!x) {
    g[CPU_RAX] = strcmp(name, "XApuGetResultCount") == 0 ? 0 : (uint64_t)(uint32_t)E_FAIL;
  } else if (strcmp(name, "XApuGetResultCount") == 0) {
    g[CPU_RAX] = xnXapuResultCount(x);
  } else if (strcmp(name, "XApuDequeueResult") == 0) {
    uint8_t r[80];
    int have = xnXapuDequeue(x, r);
    if (have && g[CPU_RDX]) hostWrite(hrt, g[CPU_RDX], r, sizeof r);
    g[CPU_RAX] = have ? 0 : (uint64_t)(uint32_t)E_FAIL;
  } else if (strcmp(name, "XApuEnqueueCommand") == 0) {
    g[CPU_RAX] = xnXapuEnqueue(x, g[CPU_RDX]) ? (uint64_t)(uint32_t)E_FAIL : 0;
  } else {
    rt_log("xapu.dll!%s: not implemented", name);
    g[CPU_RAX] = (uint64_t)(uint32_t)E_NOTIMPL;
  }
}

// ---- chad.dll (XDsp* hardware audio convolution DSP) ----
#define CHAD_MAX_STREAMS 256u
typedef struct {
  int in_use;
  uint32_t frames;
  uint32_t channels;
  uint32_t submitted;
  uint64_t status_va;
} XnChadStream;

static struct {
  pthread_mutex_t mu;
  uint64_t status_pool_va;
  XnChadStream streams[CHAD_MAX_STREAMS];
} g_chad = { .mu = PTHREAD_MUTEX_INITIALIZER };

static void dyn_chad_dispatch(XnRuntime *rt, cpu_ctx *ctx, uint64_t caller,
                              const char *dll, const char *name, uint32_t ord) {
  (void)caller; (void)dll; (void)ord;
  uint64_t *g = cpu_ctx_gpr(ctx);
  HostRt *hrt = m30GlueHostRt(rt->glue);
  if (strcmp(name, "XDspConnectWithMaximumStreamLimit") == 0) {
    pthread_mutex_lock(&g_chad.mu);
    if (!g_chad.status_pool_va) {
      uint64_t va = 0;
      if (memReserve(rt->mem, 0, MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &va) == MEM_OK &&
          memCommit(rt->mem, va, MEM_PAGE, MEM_R | MEM_W, 0) == MEM_OK) {
        g_chad.status_pool_va = va;
      }
    }
    pthread_mutex_unlock(&g_chad.mu);
    uint64_t conn_va = 0;
    hostRead(hrt, g[CPU_RSP] + 0x30, &conn_va, 8);
    if (conn_va) {
      uint64_t tok = 0x4348414400000001ull;
      hostWrite(hrt, conn_va, &tok, 8);
    }
    rt_log("XDspConnectWithMaximumStreamLimit -> S_OK status_pool=0x%llx",
           (unsigned long long)g_chad.status_pool_va);
    g[CPU_RAX] = 0;
    return;
  }
  if (strcmp(name, "XDspActivate") == 0) {
    // XDspActivate(dsp=RCX, *desc=RDX, **out_status=R8, **out_stream=R9)
    uint64_t desc_va = g[CPU_RDX], out_st_va = g[CPU_R8], out_str_va = g[CPU_R9];
    uint32_t frames = 0x400u, channels = 1u;
    if (desc_va) {
      uint32_t dw[4] = {0};
      if (hostRead(hrt, desc_va, dw, sizeof dw) == 0) {
        if (dw[2] >= 64u && dw[2] <= 4096u) frames = dw[2];
        if (dw[3] >= 1u && dw[3] <= 2u) channels = dw[3];
      }
    }
    uint64_t st_va = 0, sh = 0;
    pthread_mutex_lock(&g_chad.mu);
    if (g_chad.status_pool_va) {
      for (uint32_t i = 0; i < CHAD_MAX_STREAMS; i++) {
        if (!g_chad.streams[i].in_use) {
          g_chad.streams[i].in_use = 1;
          g_chad.streams[i].frames = frames;
          g_chad.streams[i].channels = channels;
          g_chad.streams[i].submitted = 0;
          st_va = g_chad.streams[i].status_va = g_chad.status_pool_va + (uint64_t)i * 64ull;
          sh = 0x4348530000000000ull | (uint64_t)i;
          break;
        }
      }
    }
    pthread_mutex_unlock(&g_chad.mu);
    if (!sh) { g[CPU_RAX] = (uint64_t)(uint32_t)E_OUTOFMEMORY; return; }
    uint32_t z[4] = {0, 0, 0, 0};
    hostWrite(hrt, st_va, z, sizeof z);
    if (out_st_va)  hostWrite(hrt, out_st_va, &st_va, 8);
    if (out_str_va) hostWrite(hrt, out_str_va, &sh, 8);
    g[CPU_RAX] = 0;
    return;
  }
  if (strcmp(name, "XDspDeactivate") == 0) {
    uint64_t sh = g[CPU_RCX];
    if ((sh >> 32) == 0x43485300ull) {
      uint32_t idx = (uint32_t)(sh & 0xffffffffu);
      pthread_mutex_lock(&g_chad.mu);
      if (idx < CHAD_MAX_STREAMS) g_chad.streams[idx].in_use = 0;
      pthread_mutex_unlock(&g_chad.mu);
    }
    g[CPU_RAX] = 0;
    return;
  }
  if (strcmp(name, "XDspSubmitCommand") == 0) {
    // XDspSubmitCommand(stream=RCX, *cmd=RDX, *out_ticket=R8)
    uint64_t sh = g[CPU_RCX], cmd_va = g[CPU_RDX], tick_va = g[CPU_R8];
    uint32_t idx = (uint32_t)(sh & 0xffffffffu);
    if ((sh >> 32) != 0x43485300ull || idx >= CHAD_MAX_STREAMS) {
      g[CPU_RAX] = (uint64_t)(uint32_t)E_INVALIDARG;
      return;
    }
    uint32_t frames = 0, channels = 0, next = 0;
    uint64_t st_va = 0;
    pthread_mutex_lock(&g_chad.mu);
    if (g_chad.streams[idx].in_use) {
      frames = g_chad.streams[idx].frames;
      channels = g_chad.streams[idx].channels;
      st_va = g_chad.streams[idx].status_va;
      next = ++g_chad.streams[idx].submitted;
    }
    pthread_mutex_unlock(&g_chad.mu);
    if (!st_va) { g[CPU_RAX] = (uint64_t)(uint32_t)E_INVALIDARG; return; }
    // Zero cmd->output (+16) so reverb returns cleanly as dry silence
    if (cmd_va && frames && channels) {
      uint64_t out_va = 0;
      if (hostRead(hrt, cmd_va + 16, &out_va, 8) == 0 && out_va) {
        size_t bytes = (size_t)frames * (size_t)channels * 4u;
        if (bytes <= 32768u) {
          static const uint8_t kZero[4096] = {0};
          for (size_t off = 0; off < bytes; off += sizeof kZero) {
            size_t n = bytes - off < sizeof kZero ? bytes - off : sizeof kZero;
            hostWrite(hrt, out_va + off, kZero, n);
          }
        }
      }
    }
    uint32_t status[4] = {next, next, 0u, 0u};
    hostWrite(hrt, st_va, status, sizeof status);
    if (tick_va) hostWrite(hrt, tick_va, &next, 4);
    g[CPU_RAX] = 0;
    return;
  }
  g[CPU_RAX] = 0;
}

static void dyn_d3d12_config_vm(XnRuntime *rt, cpu_ctx *ctx, uint64_t caller,
                                const char *dll, const char *name, uint32_t ord) {
  (void)rt; (void)caller; (void)dll; (void)name; (void)ord;
  rt_log("D3D12ConfigureVirtualMemoryX -> S_OK");
  cpu_ctx_gpr(ctx)[CPU_RAX] = 0;
}

static void dyn_thunk_trampoline(cpu_ctx *ctx, void *user) {
  XnDynThunk *dt = (XnDynThunk *)user;
  XnRuntime *rt = g_rt;
  atomic_fetch_add(&dt->calls, 1);
  atomic_fetch_add_explicit(&rt_com_lane(rt)->thunks, 1, memory_order_relaxed);
  uint64_t caller = 0;
  uint64_t rsp = cpu_ctx_gpr(ctx)[CPU_RSP];
  hostRead(m30GlueHostRt(rt->glue), rsp, &caller, 8);
  if (rt->trace_all_calls) {
    rt_log("dyn %s!%s (#%u) caller=0x%llx", dt->dll, dt->name[0] ? dt->name : "(ord)", dt->ordinal, (unsigned long long)caller);
  }
  dt->fn(rt, ctx, caller, dt->dll, dt->name, dt->ordinal);
}

static uint64_t alloc_dyn_thunk(XnRuntime *rt, const char *dll, const char *name, uint32_t ord, XnDynFn fn) {
  pthread_mutex_lock(&rt->dyn_mu);
  for (uint32_t i = 0; i < rt->ndyn; i++) {
    if (strcasecmp(rt->dyn[i].dll, dll) == 0 &&
        ((name && rt->dyn[i].name[0] && strcmp(rt->dyn[i].name, name) == 0) ||
         (!name && !rt->dyn[i].name[0] && rt->dyn[i].ordinal == ord))) {
      uint64_t va = rt->dyn[i].va;
      pthread_mutex_unlock(&rt->dyn_mu);
      return va;
    }
  }
  if (rt->ndyn >= DYN_THUNK_MAX) { pthread_mutex_unlock(&rt->dyn_mu); return 0; }
  uint32_t idx = rt->ndyn++;
  XnDynThunk *dt = &rt->dyn[idx];
  memset(dt, 0, sizeof *dt);
  snprintf(dt->dll, sizeof dt->dll, "%s", dll ? dll : "?");
  if (name) snprintf(dt->name, sizeof dt->name, "%s", name);
  dt->ordinal = ord;
  dt->va = DYN_THUNK_BASE + (uint64_t)idx * HOST_STRIDE;
  dt->fn = fn ? fn : dyn_trap_unimpl;
  cpu_aot_add_thunk2(rt->aot, dt->va, dyn_thunk_trampoline, dt);
  pthread_mutex_unlock(&rt->dyn_mu);
  return dt->va;
}

// ---- Universal M30Glue Thunk Trampoline ----
typedef struct {
  XnRuntime *rt;
  uint64_t va;
  uint32_t entry_idx;
  uint8_t is_wait;  // WaitFor* / SleepConditionVariable* thunk, precomputed at bind time
  uint8_t full_xmm; // 1 only for EH/setjmp/longjmp/Rtl/msvcp thunks that inspect/modify XMM6..15
  _Atomic uint64_t calls;
} GlueThunkBinding;

static GlueThunkBinding g_glue_bindings[4096];

// Safe native ARM64 -> C fast-path for VCRUNTIME140 memcpy/memmove/memset/memcmp.
// Bypasses glue_thunk_trampoline, memset(&regs), 48x YMM copies, osGetLastError, hostAt, and cross-core atomics,
// while preserving 100% thread-safety & GPU coherence safety via memTryMove / memTryFill / memTryCmp + memHost* fallback.
static void __attribute__((noinline)) rt_fast_mem_fault(GlueThunkBinding *b, uint64_t dst, uint64_t src, uint64_t n,
                                                        uint64_t bad, int is_write) {
  XnRuntime *rt = b->rt;
  const HostThunkEntry *e = hostEntry(hostRegistry(m30GlueHostRt(rt->glue)), b->entry_idx);
  rt_log("FAST_MEM HOST_FAULT: %s!%s %s bad=0x%llx dst=0x%llx src=0x%llx n=%llu",
         e ? e->dll : "?", e && e->name ? e->name : "?",
         is_write ? "write" : "read",
         (unsigned long long)bad, (unsigned long long)dst, (unsigned long long)src, (unsigned long long)n);
  atomic_store(&rt->stopping, 1);
  gfxFramePacerShutdown(&rt->pacer);
}

static inline uint64_t fast_mem_fpcr_enter_host(void) {
  uint64_t saved = 0;
  __asm__ volatile("mrs %0, fpcr\nmsr fpcr, xzr" : "=r"(saved));
  return saved;
}
static inline void fast_mem_fpcr_restore(uint64_t saved) {
  __asm__ volatile("msr fpcr, %0" :: "r"(saved));
}

static uint64_t locked_v_memcpy(uint64_t dst, uint64_t src, uint64_t n, void *user, cpu_ctx *ctx) {
  (void)ctx;
  if (__builtin_expect(!n, 0)) return dst;
  GlueThunkBinding *b = (GlueThunkBinding *)user;
  Mem *mem = b->rt->mem;
  if (__builtin_expect(n <= MEM_UNIT && memTryMove(mem, dst, src, n), 1)) return dst;
  uint64_t fpcr_saved = fast_mem_fpcr_enter_host();
  char buf[16384];
  const int back = dst > src && dst - src < n;
  uint64_t bad = 0;
  for (uint64_t at = 0, k; at < n; at += k) {
    k = n - at > sizeof buf ? sizeof buf : n - at;
    uint64_t o = back ? n - at - k : at;
    if (__builtin_expect(!memHostRead(mem, src + o, buf, k, &bad), 0)) {
      rt_fast_mem_fault(b, dst, src, n, bad, 0);
      fast_mem_fpcr_restore(fpcr_saved);
      return dst;
    }
    if (__builtin_expect(!memHostWrite(mem, dst + o, buf, k, &bad), 0)) {
      rt_fast_mem_fault(b, dst, src, n, bad, 1);
      fast_mem_fpcr_restore(fpcr_saved);
      return dst;
    }
  }
  fast_mem_fpcr_restore(fpcr_saved);
  return dst;
}

static uint64_t locked_v_memset(uint64_t dst, uint64_t val_u64, uint64_t n, void *user, cpu_ctx *ctx) {
  (void)ctx;
  if (__builtin_expect(!n, 0)) return dst;
  GlueThunkBinding *b = (GlueThunkBinding *)user;
  Mem *mem = b->rt->mem;
  uint8_t v = (uint8_t)val_u64;
  if (__builtin_expect(n <= MEM_UNIT && memTryFill(mem, dst, v, n), 1)) return dst;
  uint64_t fpcr_saved = fast_mem_fpcr_enter_host();
  uint64_t bad = 0;
  for (uint64_t at = 0, k; at < n; at += k) {
    uint64_t va = dst + at;
    if (__builtin_expect(va < dst, 0)) {
      rt_fast_mem_fault(b, dst, val_u64, n, dst, 1);
      fast_mem_fpcr_restore(fpcr_saved);
      return dst;
    }
    uint64_t page_rem = MEM_PAGE - (va & (MEM_PAGE - 1));
    k = n - at;
    if (k > page_rem) k = page_rem;
    if (k > MEM_UNIT) k = MEM_UNIT;
    if (memTryFill(mem, va, v, k)) continue;
    uint64_t part_rem = 16384ull - (va & 16383ull); // HP (16 KiB): never straddle 2 coherence parts
    uint64_t big = n - at;
    if (big > part_rem) big = part_rem;
    void *p = memHostBegin(mem, va, big, MEM_W, &bad);
    if (__builtin_expect(!p, 0)) {
      rt_fast_mem_fault(b, dst, val_u64, n, bad, 1);
      fast_mem_fpcr_restore(fpcr_saved);
      return dst;
    }
    memset(p, v, (size_t)big);
    memHostEnd(mem, va, big);
    k = big;
  }
  fast_mem_fpcr_restore(fpcr_saved);
  return dst;
}

static uint64_t locked_v_memcmp(uint64_t a, uint64_t b_va, uint64_t n, void *user, cpu_ctx *ctx) {
  (void)ctx;
  if (__builtin_expect(!n, 0)) return 0;
  GlueThunkBinding *gb = (GlueThunkBinding *)user;
  Mem *mem = gb->rt->mem;
  int r = 0;
  if (__builtin_expect(n <= MEM_UNIT && memTryCmp(mem, a, b_va, n, &r), 1))
    return r ? (uint32_t)(r < 0 ? -1 : 1) : 0u;
  uint64_t fpcr_saved = fast_mem_fpcr_enter_host();
  uint64_t bad = 0;
  for (uint64_t at = 0, k; at < n; at += k) {
    uint64_t va = a + at, vb = b_va + at;
    if (__builtin_expect(va < a || vb < b_va, 0)) {
      rt_fast_mem_fault(gb, a, b_va, n, va < a ? a : b_va, 0);
      fast_mem_fpcr_restore(fpcr_saved);
      return (uint32_t)-1;
    }
    uint64_t rem_a = MEM_PAGE - (va & (MEM_PAGE - 1));
    uint64_t rem_b = MEM_PAGE - (vb & (MEM_PAGE - 1));
    k = n - at;
    if (k > rem_a) k = rem_a;
    if (k > rem_b) k = rem_b;
    if (k > MEM_UNIT) k = MEM_UNIT;
    if (memTryCmp(mem, va, vb, k, &r)) {
      if (r) { fast_mem_fpcr_restore(fpcr_saved); return (uint32_t)(r < 0 ? -1 : 1); }
      continue;
    }
    char xa[MEM_UNIT], xb[MEM_UNIT];
    if (__builtin_expect(!memHostRead(mem, va, xa, k, &bad), 0)) {
      rt_fast_mem_fault(gb, a, b_va, n, bad, 0);
      fast_mem_fpcr_restore(fpcr_saved);
      return (uint32_t)-1;
    }
    if (__builtin_expect(!memHostRead(mem, vb, xb, k, &bad), 0)) {
      rt_fast_mem_fault(gb, a, b_va, n, bad, 0);
      fast_mem_fpcr_restore(fpcr_saved);
      return (uint32_t)-1;
    }
    r = memcmp(xa, xb, (size_t)k);
    if (r) { fast_mem_fpcr_restore(fpcr_saved); return (uint32_t)(r < 0 ? -1 : 1); }
  }
  fast_mem_fpcr_restore(fpcr_saved);
  return 0;
}

// The same calls on the title's own addresses, no lock and no table walk (xn_direct_copy.h). A piece that the host page protection does not let through, or that faults because the page
// changed meanwhile, goes the locked way.
static _Atomic uint64_t g_direct_shut, g_direct_faulted;   // pieces that went the locked way: refused before, faulted within
static inline void direct_note(int faulted) {
  atomic_fetch_add_explicit(faulted ? &g_direct_faulted : &g_direct_shut, 1, memory_order_relaxed);
}
static inline uint64_t direct_piece(uint64_t va, uint64_t left) {   // up to the end of the 16 KiB host page
  const uint64_t r = 16384u - (va & 16383u);
  return left < r ? left : r;
}
static uint64_t fast_v_memcpy(uint64_t dst, uint64_t src, uint64_t n, void *user, cpu_ctx *ctx) {
  if (dst - src < n || src - dst < n) return locked_v_memcpy(dst, src, n, user, ctx);   // overlap: never twice
  Mem *mem = ((GlueThunkBinding *)user)->rt->mem;
  for (uint64_t at = 0, k; at < n; at += k) {
    k = direct_piece(src + at, direct_piece(dst + at, n - at));
    const int open = memDirect(mem, src + at, k, MEM_R) && memDirect(mem, dst + at, k, MEM_W);
    if (__builtin_expect(open && xnDirectMove(dst + at, src + at, k), 1)) continue;
    direct_note(open);
    (void)locked_v_memcpy(dst + at, src + at, k, user, ctx);
  }
  return dst;
}
static uint64_t fast_v_memset(uint64_t dst, uint64_t val, uint64_t n, void *user, cpu_ctx *ctx) {
  Mem *mem = ((GlueThunkBinding *)user)->rt->mem;
  for (uint64_t at = 0, k; at < n; at += k) {
    k = direct_piece(dst + at, n - at);
    const int open = memDirect(mem, dst + at, k, MEM_W);
    if (__builtin_expect(open && xnDirectFill(dst + at, (uint8_t)val, k), 1)) continue;
    direct_note(open);
    (void)locked_v_memset(dst + at, val, k, user, ctx);
  }
  return dst;
}
static uint64_t fast_v_memcmp(uint64_t a, uint64_t b, uint64_t n, void *user, cpu_ctx *ctx) {
  Mem *mem = ((GlueThunkBinding *)user)->rt->mem;
  for (uint64_t at = 0, k; at < n; at += k) {
    k = direct_piece(a + at, direct_piece(b + at, n - at));
    const int open = memDirect(mem, a + at, k, MEM_R) && memDirect(mem, b + at, k, MEM_R);
    const int r = open ? xnDirectCmp(a + at, b + at, k) : 2;
    if (__builtin_expect(r == 0, 1)) continue;
    if (r != 2) return (uint32_t)r;
    direct_note(open);
    const uint64_t q = locked_v_memcmp(a + at, b + at, k, user, ctx);
    if (q) return q;
  }
  return 0;
}

static int rt_try_register_fast_math(cpu_aot *aot, const HostThunkEntry *e) {
  if (!e || !e->name || !e->dll) return 0;
  if (strncasecmp(e->dll, "api-ms-win-crt-", 15) != 0 && strcasecmp(e->dll, "ucrtbase.dll") != 0) return 0;
  static const struct { const char *name; cpu_f1_fn fn; } kF1[] = {
    {"acosf", acosf}, {"asinf", asinf}, {"atanf", atanf}, {"cbrtf", cbrtf}, {"ceilf", ceilf},
    {"cosf", cosf}, {"coshf", coshf}, {"erff", erff}, {"exp2f", exp2f}, {"expf", expf},
    {"expm1f", expm1f}, {"floorf", floorf}, {"log10f", log10f}, {"log1pf", log1pf},
    {"log2f", log2f}, {"logf", logf}, {"roundf", roundf}, {"sinf", sinf}, {"sinhf", sinhf},
    {"sqrtf", sqrtf}, {"tanf", tanf}, {"tanhf", tanhf}, {"truncf", truncf},
  };
  for (size_t i = 0; i < sizeof kF1 / sizeof *kF1; i++)
    if (strcmp(e->name, kF1[i].name) == 0) return cpu_aot_add_thunk_f1(aot, e->va, kF1[i].fn) == CPU_OK;
  static const struct { const char *name; cpu_f2_fn fn; } kF2[] = {
    {"atan2f", atan2f}, {"copysignf", copysignf}, {"fmodf", fmodf}, {"hypotf", hypotf},
    {"nextafterf", nextafterf}, {"powf", powf}, {"remainderf", remainderf},
  };
  for (size_t i = 0; i < sizeof kF2 / sizeof *kF2; i++)
    if (strcmp(e->name, kF2[i].name) == 0) return cpu_aot_add_thunk_f2(aot, e->va, kF2[i].fn) == CPU_OK;
  static const struct { const char *name; cpu_d1_fn fn; } kD1[] = {
    {"acos", acos}, {"asin", asin}, {"atan", atan}, {"cbrt", cbrt}, {"ceil", ceil},
    {"cos", cos}, {"cosh", cosh}, {"erf", erf}, {"exp", exp}, {"exp2", exp2},
    {"expm1", expm1}, {"floor", floor}, {"log", log}, {"log10", log10}, {"log1p", log1p},
    {"log2", log2}, {"round", round}, {"sin", sin}, {"sinh", sinh}, {"sqrt", sqrt},
    {"tan", tan}, {"tanh", tanh}, {"trunc", trunc},
  };
  for (size_t i = 0; i < sizeof kD1 / sizeof *kD1; i++)
    if (strcmp(e->name, kD1[i].name) == 0) return cpu_aot_add_thunk_d1(aot, e->va, kD1[i].fn) == CPU_OK;
  static const struct { const char *name; cpu_d2_fn fn; } kD2[] = {
    {"atan2", atan2}, {"copysign", copysign}, {"fmod", fmod}, {"hypot", hypot},
    {"nextafter", nextafter}, {"pow", pow}, {"remainder", remainder},
  };
  for (size_t i = 0; i < sizeof kD2 / sizeof *kD2; i++)
    if (strcmp(e->name, kD2[i].name) == 0) return cpu_aot_add_thunk_d2(aot, e->va, kD2[i].fn) == CPU_OK;
  return 0;
}

static void glue_thunk_trampoline(cpu_ctx *ctx, void *user) {
  GlueThunkBinding *b = (GlueThunkBinding *)user;
  XnRuntime *rt = b->rt;
  if (__builtin_expect(rt->trace_all_calls, 0))
    atomic_fetch_add_explicit(&b->calls, 1, memory_order_relaxed);
  {
    unsigned slot = (unsigned)tls_thr_slot;
    if (__builtin_expect(slot < XN_COM_THREADS, 1)) {
      XnComLane *lane = &rt->com_lanes[slot];
      atomic_store_explicit(&lane->thunks,
                            atomic_load_explicit(&lane->thunks, memory_order_relaxed) + 1,
                            memory_order_relaxed);
    } else {
      atomic_fetch_add_explicit(&rt->com_lanes[XN_COM_THREADS].thunks, 1, memory_order_relaxed);
    }
  }
  // wait thunks are always recorded (not only under --trace-all) so the stall dump can name the blocked
  // handle and guest call site of every thread. Same single branch as before for non-wait thunks.
  if (__builtin_expect(b->is_wait || rt->trace_all_calls, 0) && tls_thr_slot >= 0) {
    const HostThunkEntry *e = hostEntry(hostRegistry(m30GlueHostRt(rt->glue)), b->entry_idx);
    uint64_t *gg = cpu_ctx_gpr(ctx);
    uint64_t caller = 0;
    if (b->is_wait) memcpy(&caller, (const void *)(uintptr_t)gg[CPU_RSP], 8);   // the thread has just pushed it
    else hostRead(m30GlueHostRt(rt->glue), gg[CPU_RSP], &caller, 8);
    rt->live_thrs[tls_thr_slot].last_fn = (e && e->name) ? e->name : "?";
    rt->live_thrs[tls_thr_slot].last_caller = caller;
    rt->live_thrs[tls_thr_slot].last_rcx = gg[CPU_RCX];
    rt->live_thrs[tls_thr_slot].last_rdx = gg[CPU_RDX];
    if (b->is_wait) {
      rt->live_thrs[tls_thr_slot].wait_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
      rt->live_thrs[tls_thr_slot].in_wait = 1;
    }
  }

  HostRegs regs;
  uint64_t *gpr = cpu_ctx_gpr(ctx);
  void *ctx_xmm = cpu_ctx_xmm(ctx);
  const size_t xmm_bytes = __builtin_expect(b->full_xmm, 0) ? (16u * 16u) : (6u * 16u);
  memcpy(regs.gpr, gpr, sizeof regs.gpr);
  regs.rip = b->va;
  memcpy(regs.xmm, ctx_xmm, xmm_bytes);

  if (__builtin_expect(rt->trace_all_calls, 0)) {
    const HostThunkEntry *e = hostEntry(hostRegistry(m30GlueHostRt(rt->glue)), b->entry_idx);
    uint64_t caller = 0;
    hostRead(m30GlueHostRt(rt->glue), gpr[CPU_RSP], &caller, 8);
    rt_log("call %s!%s (caller=0x%llx rcx=0x%llx rdx=0x%llx)",
           e ? e->dll : "?", e && e->name ? e->name : "(ord)",
           (unsigned long long)caller, (unsigned long long)gpr[CPU_RCX], (unsigned long long)gpr[CPU_RDX]);
  }

  HostOutcome out = m30GlueInvokeIdx(rt->glue, b->entry_idx, &regs);
  if (__builtin_expect(b->is_wait, 0) && tls_thr_slot >= 0) rt->live_thrs[tls_thr_slot].in_wait = 0;

  memcpy(gpr, regs.gpr, sizeof regs.gpr);
  memcpy(ctx_xmm, regs.xmm, xmm_bytes);
  if (out == HOST_JUMP && regs.rip != 0) {
    // Redirect thunk epilogue pop-and-ret directly to regs.rip (longjmp / SEH / FH4 transfer)!
    gpr[CPU_RSP] -= 8;
    hostWrite(m30GlueHostRt(rt->glue), gpr[CPU_RSP], &regs.rip, 8);
  } else if (out == HOST_TRAPPED || out == HOST_FAULT || out == HOST_EXITED) {
    if (out == HOST_FAULT) {
      uint64_t caller = 0, stk[32] = {0};
      hostRead(m30GlueHostRt(rt->glue), gpr[CPU_RSP], &caller, 8);
      OsModule *cm = osModuleAt(&rt->space, caller);
      rt_log("HOST_FAULT caller=%s+0x%llx rcx=0x%llx rdx=0x%llx r8=0x%llx r9=0x%llx",
             cm ? cm->name : "?", cm ? (unsigned long long)(caller - cm->base) : 0ull,
             (unsigned long long)gpr[CPU_RCX], (unsigned long long)gpr[CPU_RDX],
             (unsigned long long)gpr[CPU_R8], (unsigned long long)gpr[CPU_R9]);
      if (hostRead(m30GlueHostRt(rt->glue), gpr[CPU_RSP], stk, sizeof stk) == 0) {
        char gbt[256] = ""; size_t bo = 0; int nf = 0;
        for (int k = 0; k < 32 && nf < 8; k++) {
          OsModule *mm = osModuleAt(&rt->space, stk[k]);
          if (mm && stk[k] >= mm->base + 0x1000 && stk[k] < mm->base + mm->img.image_size) {
            bo += (size_t)snprintf(gbt + bo, sizeof gbt - bo, " %s+0x%llx", mm->name, (unsigned long long)(stk[k] - mm->base));
            nf++;
          }
        }
        if (nf) rt_log("  HOST_FAULT stack:%s", gbt);
      }
    }
    atomic_store(&rt->stopping, 1);
    gfxFramePacerShutdown(&rt->pacer);
  }
}

// ---- Combined Resolver (M30Glue + console Dynamic Overrides + Optional Catch-All) ----
static int rt_resolve_ex(XnRuntime *rt, const char *dll, const char *name, uint32_t ordinal, uint64_t *va, int allow_catchall) {
  // 1) Explicit console overrides that need live runtime handles
  if (strcasecmp(dll, "d3d12_xs.dll") == 0 && name) {
    if (strcmp(name, "D3D12ConfigureVirtualMemoryX") == 0) { *va = alloc_dyn_thunk(rt, dll, name, ordinal, dyn_d3d12_config_vm); return *va != 0; }
    if (strcmp(name, "D3D12XboxCreateDevice") == 0) { *va = alloc_dyn_thunk(rt, dll, name, ordinal, dyn_d3d12_create_device_live); return *va != 0; }
    if (strcmp(name, "D3D12SerializeVersionedRootSignature") == 0) { *va = alloc_dyn_thunk(rt, dll, name, ordinal, dyn_d3d12_serialize_versioned_rs); return *va != 0; }
    if (strcmp(name, "D3D12SerializeRootSignature") == 0) { *va = alloc_dyn_thunk(rt, dll, name, ordinal, dyn_d3d12_serialize_rs); return *va != 0; }
  }
  if (strcasecmp(dll, "xapu.dll") == 0 && name) {
    if (strcmp(name, "XApuConnect") == 0) { *va = alloc_dyn_thunk(rt, dll, name, ordinal, dyn_xapu_connect); return *va != 0; }
    *va = alloc_dyn_thunk(rt, dll, name, ordinal, dyn_xapu);
    return *va != 0;
  }
  if (strcasecmp(dll, "chad.dll") == 0 && name) {
    *va = alloc_dyn_thunk(rt, dll, name, ordinal, dyn_chad_dispatch);
    return *va != 0;
  }
  // XAudio2_9.dll (#1 / XAudio2Create) -> Guest COM proxy!
  if (strcasecmp(dll, "XAudio2_9.dll") == 0 && ((!name && ordinal == 1) || (name && strcmp(name, "XAudio2Create") == 0))) {
    *va = alloc_dyn_thunk(rt, dll, "XAudio2Create", ordinal, dyn_xaudio2_create);
    return *va != 0;
  }
  // AcpHal.dll -> Guest memory ApuAlloc + ShapeContexts + IAcpHal guest proxy
  if (strcasecmp(dll, "AcpHal.dll") == 0 && name) {
    if (strcmp(name, "ApuAlloc") == 0) { *va = alloc_dyn_thunk(rt, dll, name, ordinal, dyn_apu_alloc); return *va != 0; }
    if (strcmp(name, "ApuMapVirtualAddress") == 0) { *va = alloc_dyn_thunk(rt, dll, name, ordinal, dyn_apu_map_va); return *va != 0; }
    if (strcmp(name, "ApuMapApuAddress") == 0) { *va = alloc_dyn_thunk(rt, dll, name, ordinal, dyn_apu_map_apu); return *va != 0; }
    if (strcmp(name, "ApuIsVirtualAddressValid") == 0) { *va = alloc_dyn_thunk(rt, dll, name, ordinal, dyn_apu_is_va_valid); return *va != 0; }
    if (strcmp(name, "AcpHalAllocateShapeContexts") == 0) { *va = alloc_dyn_thunk(rt, dll, name, ordinal, dyn_acphal_alloc_shape_contexts); return *va != 0; }
    if (strcmp(name, "AcpHalCreate") == 0) { *va = alloc_dyn_thunk(rt, dll, name, ordinal, dyn_acphal_create); return *va != 0; }
    if (strcmp(name, "ApuFree") == 0) { *va = alloc_dyn_thunk(rt, dll, name, ordinal, dyn_apu_free); return *va != 0; }
    if (strcmp(name, "ApuCreateHeap") == 0 ||
        strcmp(name, "AcpHalReleaseShapeContexts") == 0) {
      *va = alloc_dyn_thunk(rt, dll, name, ordinal, dyn_ret_s_ok); return *va != 0;
    }
  }
  // Virtual host DLL loader (LoadLibrary*, GetModuleHandle*, GetProcAddress, FreeLibrary)
  if (name && (strcasecmp(dll, "KERNEL32.dll") == 0 || strcasecmp(dll, "kernelbase.dll") == 0 ||
               strncasecmp(dll, "api-ms-win-core-libraryloader-", 30) == 0)) {
    if (strcmp(name, "LoadLibraryA") == 0 || strcmp(name, "LoadLibraryW") == 0 ||
        strcmp(name, "LoadLibraryExA") == 0 || strcmp(name, "LoadLibraryExW") == 0 ||
        strcmp(name, "GetModuleHandleA") == 0 || strcmp(name, "GetModuleHandleW") == 0) {
      *va = alloc_dyn_thunk(rt, dll, name, ordinal, dyn_load_library); return 1;
    }
    if (strcmp(name, "GetProcAddress") == 0) {
      *va = alloc_dyn_thunk(rt, dll, name, ordinal, dyn_get_proc_address); return 1;
    }
    if (strcmp(name, "FreeLibrary") == 0) {
      *va = alloc_dyn_thunk(rt, dll, name, ordinal, dyn_free_library); return 1;
    }
  }
  // xgameruntime.dll core lifecycle & dynamic API dispatcher
  if (strcasecmp(dll, "xgameruntime.dll") == 0 && name) {
    if (strcmp(name, "QueryApiImpl") == 0) {
      *va = alloc_dyn_thunk(rt, dll, name, ordinal, dyn_xgr_query_api_impl); return 1;
    }
    if (strcmp(name, "XGameRuntimeInitialize") == 0 || strcmp(name, "XGameRuntimeUninitialize") == 0 ||
        strcmp(name, "InitializeApiImpl") == 0 || strcmp(name, "InitializeApiImplEx") == 0 ||
        strcmp(name, "InitializeApiImplEx2") == 0 || strcmp(name, "UninitializeApiImpl") == 0 ||
        strcmp(name, "XErrorReport") == 0) {
      *va = alloc_dyn_thunk(rt, dll, name, ordinal, dyn_ret_s_ok); return 1;
    }
  }
  // GetLogicalProcessorInformation & AppState/AppConstrained notifications
  if (name && strcmp(name, "GetLogicalProcessorInformation") == 0) {
    *va = alloc_dyn_thunk(rt, dll, name, ordinal, dyn_get_logical_proc_info); return 1;
  }
  if (name && (strcmp(name, "RegisterAppStateChangeNotification") == 0 ||
               strcmp(name, "UnregisterAppStateChangeNotification") == 0 ||
               strcmp(name, "RegisterAppConstrainedChangeNotification") == 0 ||
               strcmp(name, "UnregisterAppConstrainedChangeNotification") == 0)) {
    *va = alloc_dyn_thunk(rt, dll, name, ordinal, dyn_register_app_notify); return 1;
  }
  // WS2_32.dll offline Winsock2 (all ordinals + getaddrinfo/freeaddrinfo)
  if (strcasecmp(dll, "WS2_32.dll") == 0) {
    if ((name && strcmp(name, "WSAStartup") == 0) || (!name && ordinal == 115)) {
      *va = alloc_dyn_thunk(rt, dll, name ? name : "WSAStartup", ordinal, dyn_ws2_startup); return 1;
    }
    *va = alloc_dyn_thunk(rt, dll, name, ordinal, dyn_ws2_call); return 1;
  }
  // Core COM (api-ms-win-core-com-l1-1-0.dll / ole32.dll)
  if (name && (strncasecmp(dll, "api-ms-win-core-com-", 20) == 0 || strcasecmp(dll, "ole32.dll") == 0)) {
    if (strcmp(name, "CoCreateInstance") == 0 || strcmp(name, "CoCreateGuid") == 0 ||
        strcmp(name, "CoInitializeEx") == 0 || strcmp(name, "CoUninitialize") == 0 ||
        strcmp(name, "CoTaskMemFree") == 0 || strcmp(name, "PropVariantClear") == 0 ||
        strcmp(name, "StringFromGUID2") == 0) {
      *va = alloc_dyn_thunk(rt, dll, name, ordinal, dyn_com_core); return 1;
    }
  }
  // Environment / FormatMessage / wcstombs_s (used by FidelityFX upscaler DLL)
  if (name && (strcmp(name, "_putenv_s") == 0 || strcmp(name, "GetEnvironmentVariableA") == 0 ||
               strcmp(name, "GetEnvironmentVariableW") == 0 || strcmp(name, "SetEnvironmentVariableA") == 0 ||
               strcmp(name, "SetEnvironmentVariableW") == 0 || strcmp(name, "FormatMessageW") == 0 ||
               strcmp(name, "wcstombs_s") == 0)) {
    *va = alloc_dyn_thunk(rt, dll, name, ordinal, dyn_env_and_fmt); return 1;
  }
  // Win32 Window (ext-ms-win-rtcore-ntuser-window-* / USER32.dll)
  if (name && (strncasecmp(dll, "ext-ms-win-rtcore-ntuser-", 25) == 0 || strcasecmp(dll, "USER32.dll") == 0)) {
    *va = alloc_dyn_thunk(rt, dll, name, ordinal, dyn_win32_window); return 1;
  }
  // Registry (ADVAPI32.dll!RegOpenKeyW/ExW, RegQueryValueExW, RegCloseKey)
  if (name && strcasecmp(dll, "ADVAPI32.dll") == 0) {
    if (strcmp(name, "RegOpenKeyW") == 0 || strcmp(name, "RegOpenKeyExW") == 0) {
      *va = alloc_dyn_thunk(rt, dll, name, ordinal, dyn_reg_open); return 1;
    }
    if (strcmp(name, "RegQueryValueExW") == 0) {
      *va = alloc_dyn_thunk(rt, dll, name, ordinal, dyn_reg_query); return 1;
    }
    if (strcmp(name, "RegCloseKey") == 0) {
      *va = alloc_dyn_thunk(rt, dll, name, ordinal, dyn_ret_s_ok); return 1;
    }
  }
  // ETW tracing no-ops (api-ms-win-eventing-* and advapi32 Event*/Trace*)
  if (name && (strncasecmp(dll, "api-ms-win-eventing-", 20) == 0 ||
               (strcasecmp(dll, "ADVAPI32.dll") == 0 &&
                (strncmp(name, "Event", 5) == 0 || strncmp(name, "RegisterTraceGuids", 18) == 0 ||
                 strncmp(name, "UnregisterTraceGuids", 20) == 0 || strncmp(name, "Trace", 5) == 0 ||
                 strncmp(name, "GetTrace", 8) == 0)))) {
    if (strcmp(name, "EventRegister") == 0 || strncmp(name, "RegisterTraceGuids", 18) == 0) {
      *va = alloc_dyn_thunk(rt, dll, name, ordinal, dyn_etw_register);
    } else {
      *va = alloc_dyn_thunk(rt, dll, name, ordinal, dyn_ret_s_ok);
    }
    return 1;
  }
  // DirectStorage (XCRDAPI.dll!DStorageGetFactory / DStorageSetConfiguration) -> Guest COM proxy!
  if (strcasecmp(dll, "XCRDAPI.dll") == 0 && name) {
    if (strcmp(name, "DStorageGetFactory") == 0) {
      *va = alloc_dyn_thunk(rt, dll, name, ordinal, dyn_dstorage_get_factory); return 1;
    }
    if (strcmp(name, "DStorageSetConfiguration") == 0) {
      *va = alloc_dyn_thunk(rt, dll, name, ordinal, dyn_ret_s_ok); return 1;
    }
  }
  // AMD FidelityFX API -> Native Metal 4 Upscale!
  if ((strcasecmp(dll, "amd_fidelityfx_loader_xbox.dll") == 0 ||
       strcasecmp(dll, "amd_fidelityfx_upscaler_xbox.dll") == 0) && name &&
      (strcmp(name, "ffxCreateContext") == 0 || strcmp(name, "ffxDestroyContext") == 0 ||
       strcmp(name, "ffxConfigure") == 0 || strcmp(name, "ffxQuery") == 0 ||
       strcmp(name, "ffxDispatch") == 0)) {
    *va = alloc_dyn_thunk(rt, dll, name, ordinal, dyn_ffx_api);
    return 1;
  }
  // GameInput.dll ordinal #1 / GameInputCreate -> Guest COM proxy!
  if (strcasecmp(dll, "GameInput.dll") == 0 && ((!name && ordinal == 1) || (name && strcmp(name, "GameInputCreate") == 0))) {
    *va = alloc_dyn_thunk(rt, dll, "GameInputCreate", ordinal, dyn_gameinput_create);
    return 1;
  }

  OsResolver mr = m30GlueResolver(rt->glue);
  if (mr.resolve(mr.ctx, dll, name, ordinal, va)) return 1;

  // 3) Catch-all dynamic trap thunk ONLY for static osBind (GetProcAddress returns NULL + 127!)
  if (!allow_catchall) return 0;
  *va = alloc_dyn_thunk(rt, dll, name, ordinal, dyn_trap_unimpl);
  return *va != 0;
}

static int rt_resolve(void *ctx, const char *dll, const char *name, uint32_t ordinal, uint64_t *va) {
  return rt_resolve_ex((XnRuntime *)ctx, dll, name, ordinal, va, 1);
}

static cpu_status rt_cpu_call_resuming(XnRuntime *rt, cpu_ctx *c, uint64_t rip, cpu_error *cerr) {
  cpu_status st = cpu_call(c, rip, cerr);
  while (st == CPU_ERR_TRAP && !atomic_load(&rt->stopping)) {
    uint8_t op = 0;
    if (hostRead(m30GlueHostRt(rt->glue), cerr->rip, &op, 1) != 0 || op != 0xCCu) break;
    static _Atomic uint32_t int3_n = 0;
    uint32_t k = atomic_fetch_add(&int3_n, 1);
    if (k < 25) {
      OsModule *m = osModuleAt(&rt->space, cerr->rip);
      rt_log("GUEST INT3 #%u @ 0x%llx (%s+0x%llx) — continuing at rip+1",
             k + 1, (unsigned long long)cerr->rip, m ? m->name : "?",
             m ? (unsigned long long)(cerr->rip - m->base) : 0ull);
    }
    uint64_t next_rip = cerr->rip + 1ull;
    memset(cerr, 0, sizeof *cerr);
    st = cpu_resume(c, next_rip, cerr);
  }
  return st;
}

// ---- HostCpuOps bridge so M30Glue / Win32 CreateThread / Threadpool / qsort / EH can call guest x86-64 ----
static int rt_cpu_call_body(XnRuntime *rt, cpu_ctx *c, uint64_t rip, const uint64_t *args, int nargs, uint64_t *ret) {
  memDirectThread();
  int created = 0;
  uint64_t temp_stack = 0;
  uint64_t temp_stack_bytes = 1024ull * 1024ull;
  OsThread tp_thr = {0};
  OsTlsThreadState *tp_ts = NULL;
  if (!c) {
    c = cpu_ctx_create(rt->aot);
    if (!c) return -1;
    tls_cpu_ctx = c;
    created = 1;
    OsTlsThreadState *ts = osWin32CurrentThreadTls();
    if (ts) {
      cpu_ctx_set_gs(c, ts->base.teb);
      uint64_t sb = 0;
      if (hostRead(m30GlueHostRt(rt->glue), ts->base.teb + OS_TEB_STACK_BASE, &sb, 8) == 0 && sb)
        cpu_ctx_gpr(c)[CPU_RSP] = sb - 0x80;
      else {
        tls_cpu_ctx = NULL; cpu_ctx_destroy(c); return -1;
      }
    } else {
      // Threadpool or host worker: provision a real guest 1 MiB stack + TEB + TLS!
      if (memReserve(rt->mem, 0, temp_stack_bytes, MEM_PAGE, MEM_LO, MEM_HI, &temp_stack) != MEM_OK ||
          memCommit(rt->mem, temp_stack, temp_stack_bytes, MEM_R | MEM_W, 0) != MEM_OK) {
        if (temp_stack) memRelease(rt->mem, temp_stack, temp_stack_bytes);
        tls_cpu_ctx = NULL; cpu_ctx_destroy(c); return -1;
      }
      uint64_t tid = osGetCurrentThreadId();   // the TEB holds the number that GetCurrentThreadId gives
      OsThreadParams tp = {.stack_base = temp_stack + temp_stack_bytes, .stack_limit = temp_stack,
                           .pid = (uint64_t)getpid(), .tid = tid};
      OsDiag diag = {0};
      if (osThreadCreate(&rt->space, &tp, &tp_thr, &diag) != OS_OK ||
          osTlsThreadRegister(m30GlueTls(rt->glue), &rt->space, &tp_thr, tid, &tp_ts, &diag) != OS_OK) {
        memDecommit(rt->mem, temp_stack, temp_stack_bytes);
        memRelease(rt->mem, temp_stack, temp_stack_bytes);
        tls_cpu_ctx = NULL; cpu_ctx_destroy(c); return -1;
      }
      cpu_ctx_set_gs(c, tp_thr.teb);
      cpu_ctx_gpr(c)[CPU_RSP] = temp_stack + temp_stack_bytes - 0x80;
      hostThreadSetStack(m30GlueHostRt(rt->glue), temp_stack, temp_stack + temp_stack_bytes);
    }
  }
  uint64_t *g = cpu_ctx_gpr(c);
  uint64_t saved_gpr[16];
  cpu_ymm saved_ymm[16];
  uint32_t saved_flags = cpu_ctx_flags(c);
  memcpy(saved_gpr, g, sizeof saved_gpr);
  for (unsigned i = 0; i < 16; i++) cpu_ctx_get_ymm(c, i, &saved_ymm[i]);

  // Reserve Win64 32-byte home space + stack args (>4), keeping RSP 16-byte aligned before cpu_call pushes MAGIC_RET
  uint64_t extra_args = (nargs > 4) ? (uint64_t)(nargs - 4) * 8ull : 0ull;
  uint64_t sp = (g[CPU_RSP] - 0x20ull - extra_args) & ~15ull;
  for (int i = 4; i < nargs; i++) {
    hostWrite(m30GlueHostRt(rt->glue), sp + 0x20ull + (uint64_t)(i - 4) * 8ull, &args[i], 8);
  }
  g[CPU_RSP] = sp;
  if (nargs >= 1) g[CPU_RCX] = args[0];
  if (nargs >= 2) g[CPU_RDX] = args[1];
  if (nargs >= 3) g[CPU_R8]  = args[2];
  if (nargs >= 4) g[CPU_R9]  = args[3];

  int thr_slot = -1;
  if (created) {
    pthread_mutex_lock(&rt->thr_mu);
    for (int i = 0; i < 128; i++) {
      if (!rt->live_thrs[i].active && !rt->live_thrs[i].dead) {
        rt->live_thrs[i].active = 1;
        rt->live_thrs[i].mach_thr = mach_thread_self();
        rt->live_thrs[i].cpu0 = gfxFrontMachThreadCpuNs((uint32_t)rt->live_thrs[i].mach_thr);
        rt->live_thrs[i].entry_va = rip;
        rt->live_thrs[i].start_arg = nargs >= 1 ? args[0] : 0;
        rt->live_thrs[i].ctx = c;
        rt->live_thrs[i].last_fn = NULL;
        rt->live_thrs[i].last_caller = 0;
        rt->live_thrs[i].last_rcx = 0;
        rt->live_thrs[i].last_rdx = 0;
        rt->live_thrs[i].wait_ns = 0;
        rt->live_thrs[i].in_wait = 0;
        thr_slot = i;
        tls_thr_slot = i;
        break;
      }
    }
    pthread_mutex_unlock(&rt->thr_mu);
  }

  cpu_error cerr = {0};
  cpu_status st = rt_cpu_call_resuming(rt, c, rip, &cerr);
  // where a faulting guest call died (module-relative), for the slot and the loud log line below.
  OsModule *fault_mod = st != CPU_OK ? osModuleAt(&rt->space, cerr.rip) : NULL;
  if (thr_slot >= 0) {
    tls_thr_slot = -1;
    pthread_mutex_lock(&rt->thr_mu);
    mach_port_t mp = rt->live_thrs[thr_slot].mach_thr;
    if (mp != MACH_PORT_NULL) {
      const uint64_t now = gfxFrontMachThreadCpuNs((uint32_t)mp), was = rt->live_thrs[thr_slot].cpu0;
      if (now > was) atomic_fetch_add_explicit(&rt->retired_guest_cpu_ns, now - was, memory_order_relaxed);
    }
    rt->live_thrs[thr_slot].active = 0;
    rt->live_thrs[thr_slot].ctx = NULL;
    rt->live_thrs[thr_slot].mach_thr = MACH_PORT_NULL;
    if (st != CPU_OK) {   // keep the slot: any lock this thread held is still held
      rt->live_thrs[thr_slot].dead = 1;
      rt->live_thrs[thr_slot].dead_entry_rip = rip;
      rt->live_thrs[thr_slot].dead_fault_rip = cerr.rip;
      snprintf(rt->live_thrs[thr_slot].dead_mod, sizeof rt->live_thrs[thr_slot].dead_mod, "%s",
               fault_mod ? fault_mod->name : "?");
      rt->live_thrs[thr_slot].dead_mod_off = fault_mod ? cerr.rip - fault_mod->base : cerr.rip;
    }
    pthread_mutex_unlock(&rt->thr_mu);
    if (mp != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), mp);
  }
  if (ret) *ret = g[CPU_RAX];
  if (st != CPU_OK) {
    const uint32_t dead_total = atomic_fetch_add_explicit(&rt->dead_guest_threads, 1u, memory_order_relaxed) + 1u;
    rt_log("[GUEST_THREAD_DIED] slot=%d entry=0x%llx fault_rip=%s+0x%llx (%s: %s) dead_total=%u", thr_slot,
           (unsigned long long)rip, fault_mod ? fault_mod->name : "?",
           (unsigned long long)(fault_mod ? cerr.rip - fault_mod->base : cerr.rip), cpu_status_name(st), cerr.msg,
           dead_total);
    if (st == CPU_ERR_ORDER && !atomic_load(&rt->stopping)) {
      rt_set_exit_code_if_zero(rt, 96);
      rt_log("[GUEST_THREAD_DIED] a thread without the processor's x86 order: stopping the run; exit 96");
      atomic_store(&rt->stopping, 1);
      gfxFramePacerShutdown(&rt->pacer);
    }
    rt_log("guest callback rip=0x%llx stopped: %s (%s) err_rip=0x%llx",
           (unsigned long long)rip, cpu_status_name(st), cerr.msg, (unsigned long long)cerr.rip);
    rt_log("  RAX=%016llx RBX=%016llx RCX=%016llx RDX=%016llx RSI=%016llx RDI=%016llx RBP=%016llx RSP=%016llx",
           (unsigned long long)g[CPU_RAX], (unsigned long long)g[CPU_RBX],
           (unsigned long long)g[CPU_RCX], (unsigned long long)g[CPU_RDX],
           (unsigned long long)g[CPU_RSI], (unsigned long long)g[CPU_RDI],
           (unsigned long long)g[CPU_RBP], (unsigned long long)g[CPU_RSP]);
    rt_log("  R8 =%016llx R9 =%016llx R10=%016llx R11=%016llx R12=%016llx R13=%016llx R14=%016llx R15=%016llx",
           (unsigned long long)g[CPU_R8], (unsigned long long)g[CPU_R9],
           (unsigned long long)g[CPU_R10], (unsigned long long)g[CPU_R11],
           (unsigned long long)g[CPU_R12], (unsigned long long)g[CPU_R13],
           (unsigned long long)g[CPU_R14], (unsigned long long)g[CPU_R15]);
    uint64_t stk[64] = {0};
    if (hostRead(m30GlueHostRt(rt->glue), g[CPU_RSP], stk, sizeof stk) == 0) {
      char gbt[256] = "";
      size_t bo = 0; int nf = 0;
      for (int k = 0; k < 64 && nf < 8; k++) {
        OsModule *mm = osModuleAt(&rt->space, stk[k]);
        if (mm && stk[k] >= mm->base + 0x1000 && stk[k] < mm->base + mm->img.image_size) {
          bo += (size_t)snprintf(gbt + bo, sizeof gbt - bo, " %s+0x%llx", mm->name, (unsigned long long)(stk[k] - mm->base));
          nf++;
        }
      }
      if (nf) rt_log("  guest stack:%s", gbt);
      uint64_t rcx_w[6] = {0};
      if (g[CPU_RCX] >= 0x10000 && hostRead(m30GlueHostRt(rt->glue), g[CPU_RCX], rcx_w, sizeof rcx_w) == 0) {
        rt_log("  [RCX]=%016llx %016llx %016llx %016llx | [RSP+0x98]=0x%llx",
               (unsigned long long)rcx_w[0], (unsigned long long)rcx_w[1],
               (unsigned long long)rcx_w[2], (unsigned long long)rcx_w[3],
               (unsigned long long)stk[19]);
      }
    }
  }
  memcpy(g, saved_gpr, sizeof saved_gpr);
  for (unsigned i = 0; i < 16; i++) cpu_ctx_set_ymm(c, i, &saved_ymm[i]);
  cpu_ctx_set_flags(c, saved_flags);
  if (created) {
    tls_cpu_ctx = NULL;
    cpu_ctx_destroy(c);
    if (tp_ts) osTlsThreadUnregister(m30GlueTls(rt->glue), &rt->space, tp_ts, 1, NULL);
    if (temp_stack) hostThreadSetStack(m30GlueHostRt(rt->glue), 0, 0);   // before the stack is given back
    if (temp_stack) { memDecommit(rt->mem, temp_stack, temp_stack_bytes); memRelease(rt->mem, temp_stack, temp_stack_bytes); }
  }
  if (st != CPU_OK) return -1;
  return 0;
}

static int rt_cpu_call(void *ctx, HostRt *hrt, uint64_t rip, const uint64_t *args, int nargs, uint64_t *ret) {
  (void)hrt;
  XnRuntime *rt = (XnRuntime *)ctx;
  cpu_ctx *c = tls_cpu_ctx;
  if (c) {
    return rt_cpu_call_body(rt, c, rip, args, nargs, ret);
  }
  // Gate non-main guest workers (CreateThread / Threadpool / XTaskQueue) under the same
  // teardown admission lock so headless teardown never frees rt/com_entries while a worker is
  // executing guest code (e.g., dyn_xaudio2_create -> com_alloc_proxy_locked). pthread_cleanup
  // guarantees decrement even if guest calls ExitThread() -> pthread_exit().
  if (!rt_guest_cpu_enter(rt)) return -1;
  int call_rc = -1;
  pthread_cleanup_push(rt_guest_cpu_cleanup, rt);
  call_rc = rt_cpu_call_body(rt, NULL, rip, args, nargs, ret);
  pthread_cleanup_pop(1);
  return call_rc;
}

// ---- Live Guest SEH / FH4 Funclet Callbacks ----
static int32_t rt_eh_filter(void *ctx, uint64_t filter_va, const OsExceptionPointers *ptrs, uint64_t establisher_frame) {
  (void)ptrs;
  XnRuntime *rt = (XnRuntime *)ctx;
  uint64_t args[2] = {0, establisher_frame};
  uint64_t ret = 0;
  if (rt_cpu_call(rt, m30GlueHostRt(rt->glue), filter_va, args, 2, &ret) != 0) return 0;
  return (int32_t)(uint32_t)ret;
}
static void rt_eh_finally(void *ctx, uint64_t finally_va, int abnormal_termination, uint64_t establisher_frame) {
  XnRuntime *rt = (XnRuntime *)ctx;
  uint64_t args[2] = {(uint64_t)(abnormal_termination ? 1 : 0), establisher_frame};
  (void)rt_cpu_call(rt, m30GlueHostRt(rt->glue), finally_va, args, 2, NULL);
}
static void rt_eh_dtor(void *ctx, uint64_t action_va, uint64_t obj_va, uint64_t establisher_frame, int has_obj) {
  XnRuntime *rt = (XnRuntime *)ctx;
  uint64_t args[2] = {has_obj ? obj_va : 0ull, establisher_frame};
  (void)rt_cpu_call(rt, m30GlueHostRt(rt->glue), action_va, args, 2, NULL);
}
static uint64_t rt_eh_catch(void *ctx, uint64_t handler_va, uint64_t establisher_frame, uint64_t exc_obj_va) {
  XnRuntime *rt = (XnRuntime *)ctx;
  uint64_t args[2] = {exc_obj_va, establisher_frame};
  uint64_t ret = 0;
  if (rt_cpu_call(rt, m30GlueHostRt(rt->glue), handler_va, args, 2, &ret) != 0) return 0;
  return ret;
}

static OsModule *load_pe_file(XnRuntime *rt, const char *path, const char *name) {
  if (rt->nloaded_files >= OS_MAX_MODULES) return NULL;
  NSData *data = [NSData dataWithContentsOfFile:@(path) options:NSDataReadingMappedIfSafe error:nil];
  if (!data || data.length == 0) return NULL;
  rt->loaded_files[rt->nloaded_files++] = data;
  OsModule *mod = NULL;
  OsDiag diag = {0};
  OsLoadOpts lopts = {.name = name, .parse_flags = OS_PARSE_ALLOW_WX};
  OsErr oe = osLoad(&rt->space, data.bytes, data.length, &lopts, &mod, &diag);
  if (oe != OS_OK || !mod) {
    rt_log("osLoad(%s) failed (%s): %s", name, osErrName(oe), diag.text);
    return NULL;
  }
  // Register executable sections & .pdata in cpu_aot
  const uint32_t *pdata = NULL;
  size_t npdata = 0;
  if (mod->img.dir[OS_DIR_EXCEPTION].rva && mod->img.dir[OS_DIR_EXCEPTION].size >= 12) {
    pdata = (const uint32_t *)(uintptr_t)(mod->base + mod->img.dir[OS_DIR_EXCEPTION].rva);
    npdata = mod->img.dir[OS_DIR_EXCEPTION].size / 12u;
  }
  for (uint32_t s = 0; s < mod->img.nsections; s++) {
    const OsSection *sec = &mod->img.section[s];
    if (!sec->map_size) continue;
    if (sec->rights & OS_X) {
      cpu_aot_add_code(rt->aot, mod->base + sec->va, sec->map_size, mod->base, pdata, npdata);
    } else if ((sec->rights & OS_R) && !(sec->rights & OS_W)) {
      cpu_aot_add_rodata(rt->aot, mod->base + sec->va, sec->map_size);
    }
  }
  rt_log("loaded %-36s base=0x%012llx size=%7.2f MiB entry=0x%x pdata=%zu tls=%u",
         mod->name, (unsigned long long)mod->base, (double)mod->img.image_size / (1024.0 * 1024.0),
         mod->img.entry_rva, npdata, mod->tls.present ? mod->tls.ncallbacks : 0u);
  return mod;
}

static _Atomic uint64_t g_gpu_map_calls = 0;
static _Atomic uint64_t g_gpu_map_ns = 0;

// Metal memory behind live texture twins by coherence class (first match wins)
// and reach (L live, D every descriptor row missed >= 2 exact censuses, R rowless), as GB. Coherence classifies at most 4,096 storages per
// call and drops its locks before exec is asked for their bytes, so on a live game the walk is not one snapshot.
//   tex_other: ledger texture bytes behind no live twin (alias heaps, dummies, exec-only textures; signed).
static void rt_log_twin_phys(XnRuntime *rt, const char *reason) {
  XnRa *ra = rt->inner_gfx_dev ? gfxDeviceRa(rt->inner_gfx_dev) : NULL;
  if (!ra || !rt->exec) return;
  enum { N = XN_COH_TWIN_PHYS_CHUNK_MAX };
  typedef struct { XnCohTwinPhys rec[N]; ExecHandle h[N]; uint64_t dense[N]; } TwinPhysBuf;
  TwinPhysBuf *b = malloc(sizeof *b);
  if (!b) return;
  uint64_t dn[XN_COH_TWIN_CLS_COUNT][XN_COH_TWIN_REACH_COUNT] = {{0}};
  uint64_t cnt[XN_COH_TWIN_CLS_COUNT] = {0}, dn_all = 0;
  uint32_t cursor = 0u, n;
  while ((n = xn_coh_twin_phys_chunk(ra, &cursor, b->rec, N)) != 0u) {   // no coherence lock is held past the call
    for (uint32_t i = 0u; i < n; i++) b->h[i] = (ExecHandle)b->rec[i].handle;
    execTexturePhysBytes(rt->exec, b->h, n, b->dense);
    for (uint32_t i = 0u; i < n; i++) {
      const uint32_t c = b->rec[i].cls, r = b->rec[i].reach;
      if (c >= XN_COH_TWIN_CLS_COUNT || r >= XN_COH_TWIN_REACH_COUNT) continue;
      dn[c][r] += b->dense[i]; dn_all += b->dense[i];
      cnt[c]++;
    }
  }
  free(b);
  // Taken after the walk, so the remainders are as close to it as a live game allows.
  XnLedgerStats ls = {0};
  if (rt->mem) xnLedgerSnapshot(memLedger(rt->mem), &ls);
  const double gb = 1024.0 * 1024.0 * 1024.0;
  static const struct { uint8_t cls; const char *name; } k_cls[] = {
      {XN_COH_TWIN_CLS_ZCONV, "zconv"},   {XN_COH_TWIN_CLS_SAMEVA_OLD, "sameva"}, {XN_COH_TWIN_CLS_OV_PHYS, "ovph"},
      {XN_COH_TWIN_CLS_ACTIVE, "active"}, {XN_COH_TWIN_CLS_FUNMAP, "funmap"},     {XN_COH_TWIN_CLS_WR, "wr"},
      {XN_COH_TWIN_CLS_GPU_LOST, "lost"}};
  _Static_assert(sizeof k_cls / sizeof k_cls[0] == XN_COH_TWIN_CLS_COUNT, "a [MEM_TWIN_PHYS] class is not printed");
  char line[1536];
  size_t at = 0u;
  line[0] = 0;
  for (uint32_t k = 0u; k < XN_COH_TWIN_CLS_COUNT; k++) {
    const uint32_t c = k_cls[k].cls;
    const uint64_t *d = dn[c];
    enum { L = XN_COH_TWIN_REACH_L, D = XN_COH_TWIN_REACH_D, R = XN_COH_TWIN_REACH_R };
    const int w = snprintf(line + at, sizeof line - at,
                           " %s=%.2f/%llu[L=%.2f,D=%.2f,R=%.2f]", k_cls[k].name, (double)(d[L] + d[D] + d[R]) / gb,
                           (unsigned long long)cnt[c], (double)d[L] / gb, (double)d[D] / gb, (double)d[R] / gb);
    if (w < 0 || (size_t)w >= sizeof line - at) break;
    at += (size_t)w;
  }
  const uint64_t now_pres = atomic_load_explicit(&rt->present_count, memory_order_relaxed);
  const uint64_t census = atomic_load_explicit(&g_exact_census_pres, memory_order_relaxed);
  char cage[32] = "none";
  if (census) snprintf(cage, sizeof cage, "%lluf", (unsigned long long)(now_pres > census ? now_pres - census : 0ull));
  rt_log("[MEM_TWIN_PHYS %s] cage=%s%s | tex_other=%.2f", reason ? reason : "hb", cage, line,
         ((double)ls.cls_bytes[XN_LEDGER_TEX_STORAGE] - (double)dn_all) / gb);
}
// the periodic heartbeat ("hb") logs the cheap counters only: Metal currentAllocatedSize, RSS, the mem extents,
// the ledger, the exec/pool/PSO counters. The texture X-ray (texMemStats: ra.coh held across every
// live storage, 15-23 ms at ~30k textures, which stalled the next texSync) and xn_ra_stats (ra.gfx over every surface,
// for pl=) run only when xn_mem_xray_full says so: every exit.
static void rt_log_mem_breakdown(XnRuntime *rt, const char *reason) {
  const int xray = xn_mem_xray_full(reason);
  ExecBreakdown eb = {0};
  MemBreakdown mb = {0};
  TexBreakdown tb = {0};
  XnLedgerStats ls = {0};
  if (rt->exec) {
    execMemStats(rt->exec, &eb);
  }
  if (rt->mem) {
    memMemStats(rt->mem, &mb);
    xnLedgerSnapshot(memLedger(rt->mem), &ls);
  }
  if (rt->tex && xray) texMemStats(rt->tex, &tb);
  uint64_t rss = xnProfProcessFootprintBytes();
  double gb = 1024.0 * 1024.0 * 1024.0;
  double mb_div = 1024.0 * 1024.0;
  char twin[512] = "tex_twin=off";   // no ra.coh scan on a live heartbeat
  if (xray) {
    static _Atomic uint32_t g_ra_rows_hwm = 0u;
    XnRa *ra_ = rt->inner_gfx_dev ? gfxDeviceRa(rt->inner_gfx_dev) : NULL;
    XnRaStats rs_ = {0};
    if (ra_) xn_ra_stats(ra_, &rs_);
    uint32_t rows_hwm = atomic_load_explicit(&g_ra_rows_hwm, memory_order_relaxed);
    while (rs_.live_rows > rows_hwm &&
           !atomic_compare_exchange_weak_explicit(&g_ra_rows_hwm, &rows_hwm, rs_.live_rows,
                                                  memory_order_relaxed, memory_order_relaxed)) {}
    if (rs_.live_rows > rows_hwm) rows_hwm = rs_.live_rows;
    snprintf(twin, sizeof twin,
             "tex_twin=%.2fGB(live=%llu,ro=%.2fGB,wr=%llu/%.2fGB,unmap=%.2fGB,funmap=%llu/%.2fGB,zconv=%llu/%.2fGB,ov_va=%.2fGB,ov_ph=%.2fGB,pl=%u,rows=%u/%u,rem=%llu/%.2fGB)",
             (double)tb.est_gpu_bytes / gb, (unsigned long long)tb.live_textures, (double)tb.ro_bytes / gb,
             (unsigned long long)tb.writable_textures, (double)tb.wr_bytes / gb,
             (double)tb.unmapped_slot_bytes / gb,
             (unsigned long long)tb.full_unmap_ro_textures, (double)tb.full_unmap_ro_bytes / gb,
             (unsigned long long)tb.zero_conv_ro_textures, (double)tb.zero_conv_ro_bytes / gb,
             (double)tb.overlap_va_slot_bytes / gb, (double)tb.overlap_phys_slot_bytes / gb,
             rs_.placed_entries, rs_.live_rows, rows_hwm,
             (unsigned long long)tb.removed_textures, (double)tb.removed_gpu_bytes / gb);
  }
  // exec handles ever created, open pipeline archives, guest PSO shader blobs.
  uint64_t arch[2] = {0};
  if (rt->exec) (void)execCacheArchiveCounters(rt->exec, arch);
  GfxPsoMemStats gps = {0};
  gfxPsoMemStats(&gps);
  ExecPoolStats eps = {0};   // slots stay flat while handles grow
  execPoolStats(&eps);
  // when any handle got stuck, which reclaim predicates held it (EXEC_RW bits at its last fast look).
  char pool_why[256] = "";
  if (eps.stuck) {
    size_t at = 0;
    at += (size_t)snprintf(pool_why, sizeof pool_why, ",why=");
    int any = 0;
    for (uint32_t b = 0; b < EXEC_RW_N && at < sizeof pool_why; b++) {
      if (!eps.why[b]) continue;
      at += (size_t)snprintf(pool_why + at, sizeof pool_why - at, "%s%s:%llu", any ? "/" : "", execReclaimWhyName(b), (unsigned long long)eps.why[b]);
      any = 1;
    }
  }
  rt_log("[MEM_BREAKDOWN %s] mtl=%.2fGB/%.2fGB rss=%.2fGB phys_fp=%.2fGB | mem_ext=%.2fGB(%llu/%llu res, host=%llu, pages=%llu) %s ring_pool=%.1fMB(sh=%.1f,pr=%.1f) ring_flt=%.1fMB(sh=%.1f,pr=%.1f) chunks(a=%llu,r=%llu,e=%llu) exec_obj(tex=%llu/%.2fGB,lazy=%llu,demat=%llu/%.2fGB,remat=%llu/%.2fGB,vw=%llu,pso=%llu,swiz=%llu,kept=%llu,pd=%.1fMB) tickets=%llu/%llu ledger(live=%.2fGB/%llu,ext=%.2fGB,sp_heap=%.2fGB,tex=%.2fGB,ring=%.2fGB,pso=%.2fGB,rt=%.2fGB,fx=%.2fGB,drw=%.2fGB,misc=%.2fGB,budget=%.2fGB,commits=%llu,scom=%llu,dcom=%llu,r=%llu/%llu/%llu,err=%llu)"
         " handles=%u pool(slots=%llu,live=%llu,free=%llu,q=%llu,reclaimed=%llu,stuck=%llu,parked=%llu,late=%llu%s) arch_open=%llu/%.2fGB gpso=%llu/%.1fMB(log=%.1fMB,uniq=%llu)",
         reason ? reason : "hb",
         (double)eb.mtl_allocated_bytes / gb, (double)eb.mtl_recommended_max_bytes / gb,
         (double)rss / gb, (double)rss / gb,
         (double)mb.extents_bytes / gb, (unsigned long long)mb.extents_resident, (unsigned long long)mb.extents_alloc,
         (unsigned long long)mb.host_extents_alloc, (unsigned long long)mb.committed_pages,
         twin,
         (double)(eb.ring_shared_pool_bytes + eb.ring_private_pool_bytes) / mb_div,
         (double)eb.ring_shared_pool_bytes / mb_div, (double)eb.ring_private_pool_bytes / mb_div,
         (double)(eb.ring_shared_flight_bytes + eb.ring_private_flight_bytes) / mb_div,
         (double)eb.ring_shared_flight_bytes / mb_div, (double)eb.ring_private_flight_bytes / mb_div,
         (unsigned long long)eb.chunks_alloc, (unsigned long long)eb.chunks_reused, (unsigned long long)eb.chunks_evicted,
         (unsigned long long)eb.live_textures, (double)eb.live_tex_bytes / gb,
         (unsigned long long)eb.lazy_textures,
         (unsigned long long)eb.demat_count, (double)eb.demat_bytes / gb,
         (unsigned long long)eb.remat_count, (double)eb.remat_bytes / gb,
         (unsigned long long)eb.live_views, (unsigned long long)eb.live_pipelines,
         (unsigned long long)eb.row_swiz_count, (unsigned long long)eb.kept_count, (double)eb.pd_bytes / mb_div,
         (unsigned long long)eb.ended_ticket, (unsigned long long)eb.committed_ticket,
         (double)ls.live_bytes / gb, (unsigned long long)ls.live_count,
         (double)ls.cls_bytes[XN_LEDGER_GUEST_EXTENT] / gb,
         (double)ls.cls_bytes[XN_LEDGER_TEX_SPARSE_HEAP] / gb,
         (double)ls.cls_bytes[XN_LEDGER_TEX_STORAGE] / gb,
         (double)ls.cls_bytes[XN_LEDGER_UPLOAD_RING] / gb,
         (double)ls.cls_bytes[XN_LEDGER_PIPELINE] / gb,
         (double)ls.cls_bytes[XN_LEDGER_RAY_TRACING] / gb,
         (double)ls.cls_bytes[XN_LEDGER_METALFX] / gb,
         (double)ls.cls_bytes[XN_LEDGER_DRAWABLE] / gb,
         (double)ls.cls_bytes[XN_LEDGER_EXEC_MISC] / gb,
         (double)ls.budget_bytes / gb,
         (unsigned long long)ls.total_commits,
         (unsigned long long)ls.commits_by_bucket[XN_LEDGER_BUCKET_STATIC],
         (unsigned long long)ls.commits_by_bucket[XN_LEDGER_BUCKET_DYNAMIC],
         (unsigned long long)ls.commits_by_reason[XN_LEDGER_COMMIT_TICKET],
         (unsigned long long)ls.commits_by_reason[XN_LEDGER_COMMIT_BEFORE_PUBLISH],
         (unsigned long long)ls.commits_by_reason[XN_LEDGER_COMMIT_BEFORE_MAP],
         (unsigned long long)(ls.double_adds + ls.unknown_removes),
         execHandles(), (unsigned long long)eps.slots, (unsigned long long)eps.live, (unsigned long long)eps.free,
         (unsigned long long)eps.quarantined, (unsigned long long)eps.reclaimed, (unsigned long long)eps.stuck,
         (unsigned long long)eps.parked, (unsigned long long)eps.late, pool_why,
         (unsigned long long)arch[0], (double)arch[1] / gb,
         (unsigned long long)gps.live_psos, (double)gps.unique_blob_bytes / mb_div,
         (double)gps.logical_blob_bytes / mb_div, (unsigned long long)gps.unique_blobs);
  char tex_xr[512] = "off(no ra.coh scan)";
  if (xray)
    snprintf(tex_xr, sizeof tex_xr,
             "part_unmap_ro=%llu/%.2fGB(unmap=%.2fGB) exact_ov(va_ro=%.2fGB,ph_ro=%.2fGB,ph_wr=%.2fGB,same_va_ro_old=%.2fGB) stale(wr=%.2fGB,part_wr=%.2fGB,ro=%.2fGB) gpu_lost=%llu/%.2fGB",
             (unsigned long long)tb.part_unmap_ro_textures, (double)tb.part_unmap_ro_bytes / gb,
             (double)tb.part_unmap_ro_unmap_bytes / gb,
             (double)tb.exact_ov_va_ro_bytes / gb, (double)tb.exact_ov_phys_ro_bytes / gb,
             (double)tb.exact_ov_phys_wr_bytes / gb, (double)tb.same_va_ro_older_bytes / gb,
             (double)tb.stale_wr_bytes / gb, (double)tb.part_stale_wr_bytes / gb,
             (double)tb.stale_ro_bytes / gb,
             (unsigned long long)tb.gpu_lost_textures, (double)tb.gpu_lost_bytes / gb);
  rt_log("[MEM_TEX_XRAY %s] %s", reason ? reason : "hb", tex_xr);
  if (xray) rt_log_twin_phys(rt, reason);
  // the PLACED_SWEEP bubble pacing counters (cumulative): execFinish Gone batches, paced ledger
  // removal flushes + async Metal releases, render-thread defer_res offloads.
  {
    uint64_t gs[4] = {0}, dr[4] = {0};
    XnReleaseStats rel;
    if (rt->exec) execFinishGoneStats(rt->exec, gs);
    const int rel_async = memLedgerReleaseStats(&rel);
    gfxDeferResStats(dr);
    rt_log("[BUBBLE_PACE %s] gone(cap=%llu,capped=%llu,deferred=%llu,max=%llu) ledger(paced=%llu,busy=%llu,not_due=%llu,"
           "async=%llu,rel=%llu/%llu) defer_res(async=%llu/%llu,"
           "inline=%llu,max=%llu)",
           reason ? reason : "hb", (unsigned long long)gs[3], (unsigned long long)gs[0], (unsigned long long)gs[1],
           (unsigned long long)gs[2], (unsigned long long)ls.paced_flushes, (unsigned long long)ls.paced_busy,
           (unsigned long long)ls.paced_not_due, (unsigned long long)rel_async, (unsigned long long)rel.batches,
           (unsigned long long)rel.objects, (unsigned long long)dr[0], (unsigned long long)dr[1],
           (unsigned long long)dr[2], (unsigned long long)dr[3]);
  }
  // non-Metal footprint attribution. host_fp = phys_footprint - graphics ledger; the delta is
  // against the previous call (heartbeat cadence), so a steady post-load positive slope is the leak.
  {
    static _Atomic uint64_t prev_host_fp = 0;
    XnFootprintSplit fs;
    xnProfFootprintSplit(&fs);
    uint64_t host_fp = (fs.phys_footprint > fs.gfx) ? fs.phys_footprint - fs.gfx : 0;
    uint64_t prev = atomic_exchange_explicit(&prev_host_fp, host_fp, memory_order_relaxed);
    double d_host = prev ? ((double)host_fp - (double)prev) / gb : 0.0;
    rt_log("[MEM_HOST_FP %s] phys=%.2fGB gfx=%.2fGB gfx_comp=%.2fGB%s host_fp=%.2fGB delta_host_fp=%+.3fGB internal=%.2fGB "
           "compressed=%.2fGB malloc_use=%.2fGB malloc_alloc=%.2fGB host_free=%.2fGB",
           reason ? reason : "hb", (double)fs.phys_footprint / gb, (double)fs.gfx / gb,
           (double)fs.gfx_compressed / gb, fs.has_gfx ? "" : "(n/a)", (double)host_fp / gb, d_host,
           (double)fs.internal / gb, (double)fs.compressed / gb, (double)fs.malloc_in_use / gb,
           (double)fs.malloc_alloc / gb, (double)xnMemGuardHostFreeBytes() / gb);
  }
  rt_mem_commit_osgpu_log(reason ? reason : "hb");
  if (rt->mem) {
    rt_pool_report(rt, reason ? reason : "hb");
    MemPageCensus pc = {0};
    memPageCensus(rt->mem, &pc);
    if (atomic_load(&g_direct_shut)) rt_log("[DIRECT_COPY] pieces that took the locked way: %llu closed before, %llu closed meanwhile",
                             (unsigned long long)atomic_load(&g_direct_shut), (unsigned long long)atomic_load(&g_direct_faulted));
    rt_log("[MEM_PAGE_CENSUS %s] taken=%llu(%.2fGB) unmapped_pool=%llu(%.2fGB) gpu_mapped=%llu(%.2fGB) "
           "cpu_only=%llu(%.2fGB) lin_pinned=%llu ext=%llu/%llu(%.2fGB) host_ext=%llu",
           reason ? reason : "hb",
           (unsigned long long)pc.total_taken, (double)(pc.total_taken * MEM_PAGE) / gb,
           (unsigned long long)pc.unmapped_pool, (double)(pc.unmapped_pool * MEM_PAGE) / gb,
           (unsigned long long)pc.gpu_mapped, (double)(pc.gpu_mapped * MEM_PAGE) / gb,
           (unsigned long long)pc.cpu_only_mapped, (double)(pc.cpu_only_mapped * MEM_PAGE) / gb,
           (unsigned long long)pc.lin_pinned,
           (unsigned long long)pc.ext_res, (unsigned long long)pc.ext_alloc, (double)pc.ext_bytes / gb,
           (unsigned long long)pc.host_ext_alloc);
    if (pc.decouple_on) {
      rt_log("[MEM_DECOUPLE %s] slabs_live=%llu/peak=%llu slab_mib=%.1f(def=%uMiB,cmax=%uMiB) host_only_pages=%llu(%.2fGB) "
             "gpu_pages=%llu(%.2fGB) demoted_ro=%llu demoted_unmap=%llu pending=%llu promoted=%llu "
             "ring_staged_conv=%llu slabs_reclaimed=%llu",
             reason ? reason : "hb",
             (unsigned long long)pc.gpu_slabs_live, (unsigned long long)pc.gpu_slabs_peak,
             (double)pc.gpu_slab_bytes / mb_div, pc.slab_default_mib, pc.slab_contig_max_mib,
             (unsigned long long)pc.host_only_pages, (double)(pc.host_only_pages * MEM_PAGE) / gb,
             (unsigned long long)pc.gpu_backed_pages, (double)(pc.gpu_backed_pages * MEM_PAGE) / gb,
             (unsigned long long)pc.demoted_ro, (unsigned long long)pc.demoted_unmap,
             (unsigned long long)pc.demote_pending, (unsigned long long)pc.promoted,
             (unsigned long long)pc.ring_staged_conv, (unsigned long long)pc.slabs_reclaimed);
      rt_log("[MEM_DECOUPLE_REJ %s] mem(map=%llu[nopg=%llu gpu=%llu cpu=%llu host=%llu dem=%llu] refs=%llu lacks=%llu busy=%llu)",
             reason ? reason : "hb",
             (unsigned long long)pc.ro_rej_map,
             (unsigned long long)pc.ro_rej_no_page, (unsigned long long)pc.ro_rej_gpu_mismatch,
             (unsigned long long)pc.ro_rej_cpu_mismatch, (unsigned long long)pc.ro_rej_already_host,
             (unsigned long long)pc.ro_rej_already_demoted,
             (unsigned long long)pc.ro_rej_refs,
             (unsigned long long)pc.ro_rej_lacks, (unsigned long long)pc.ro_rej_busy);
    }
  }
}

static _Noreturn void rt_stop_file_exit(XnRuntime *rt) {
  atomic_store(&g_clean_exit, 1);
  atomic_store(&rt->stopping, 1);
  gfxFramePacerShutdown(&rt->pacer);
  rt_capture_v2_unblock_on_abort(rt);
  rt_capture_v2_wait_not_recording(rt, 3000u);
  int cap_incomp = rt_capture_v2_fence_publish_on_teardown(rt, "stopped");
  g_wasapi.started = 0;
  (void)rt_pso_refusal_flush_drain(rt, 2000u, 0);
  rt_drain_and_detach_present(rt);
  rt_flush_front_counters(rt, "stop", 1);
  rt_destroy_thumb(rt);
  rt_log_mem_breakdown(rt, "stop");
  rt_texmem_report(rt);
  if (rt->exec) execCacheFlush(rt->exec);
  int stop_rc = atomic_load_explicit(&rt->exit_code, memory_order_acquire);
  if (!stop_rc && cap_incomp) stop_rc = 1;
  rt_exit_drain("stop file", XN_EXIT_DRAIN_MS);
  fflush(stderr); fflush(stdout);
  rt_saves_finish(5000u);   // one the game began since the drain
  _exit(stop_rc);
}

static void *rt_heartbeat_thread(void *arg) {
  XnRuntime *rt = (XnRuntime *)arg;
  int dumped = 0;
  uint64_t prev_ds_req = 0, prev_ds_pres = 0;
  int ds_stall_ticks = 0;
  uint32_t hb_ticks = 0;
  GfxCommitGapTracker commit_gap = {0};
  const char *stop_file = getenv("XNATIVE_STOP_FILE");
  while (!atomic_load_explicit(&rt->stopping, memory_order_relaxed)) {
    for (int sub = 0; sub < 6; sub++) {
      for (int sl = 0; sl < 10; sl++) {
        usleep(50000);
        if (atomic_load_explicit(&rt->stopping, memory_order_relaxed)) goto hb_done;
      }
      rt_hunt(0);
      const int ctl_quit = atomic_load(&g_ctl_quit);
      if (ctl_quit || (stop_file && *stop_file && access(stop_file, F_OK) == 0)) {
        if (ctl_quit) rt_log("[CONTROL] quit: exiting cleanly...");
        else rt_log("XNATIVE_STOP_FILE detected (%s) — flushing pipeline cache and exiting cleanly...", stop_file);
        // Fast exit deliberately leaves guest COM admissions open. Shutting
        // down the pacer between token issue and PresentX can strand a live
        // queue and race new submissions against the exit gate. Offer the
        // drain to the submitter at the same boundary as --stop-frame.
        // A stalled or absent producer must never prevent cooperative stop.
        // windowed runs too. Without the handoff the guest kept submitting unthrottled (the pacer is shut
        // down first) while this thread waited 2 s for an exec idle that never came: 12 of 27 windowed stop-file
        // runs in r78_async_present_and_pacer timed out, 0 of 9 headless ones. The window's own teardown (its run
        // loop sees `stopping`) already races this one either way, and the exit drain runs once.
        if (!rt->capture_v2_frame &&
            !rt->stop_frame && atomic_load(&rt->present_count)) {
          uint64_t deadline = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + 250000000ull;
          atomic_store(&rt->stop_file_pending, 1);
          while (atomic_load(&rt->stop_file_pending) && clock_gettime_nsec_np(CLOCK_UPTIME_RAW) < deadline)
            usleep(1000);
          if (!atomic_exchange(&rt->stop_file_pending, 0)) goto hb_done;
          rt_log("Stop file: no PresentX boundary in 250 ms, draining on heartbeat");
        }
        rt_stop_file_exit(rt);
      }
      if (rt->capture_v2_frame > 0ull &&
          atomic_load_explicit(&rt->capture_v2_phase, memory_order_acquire) == CAP_V2_PHASE_GATED) {
        uint64_t gsince = atomic_load_explicit(&rt->capture_v2_gated_since_ns, memory_order_acquire);
        uint64_t now_w = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (gsince != 0ull && now_w >= gsince &&
            (now_w - gsince) >= (uint64_t)CAP_V2_GATE_WATCHDOG_SEC * 1000000000ull) {
          int expected = CAP_V2_PHASE_GATED;
          if (atomic_compare_exchange_strong_explicit(&rt->capture_v2_phase, &expected, CAP_V2_PHASE_FAILED,
                                                      memory_order_acq_rel, memory_order_acquire)) {
            atomic_store_explicit(&rt->capture_v2_gated_since_ns, 0ull, memory_order_release);
            atomic_store_explicit(&rt->capture_v2_failed, 1, memory_order_release);
            if (rt->exec) execGate(rt->exec, 0);
            rt_log("[CAPTURE_V2_FAIL] gate watchdog timed out after %us waiting for frame #%llu PresentX (reopened exec gate)",
                   (unsigned)CAP_V2_GATE_WATCHDOG_SEC, (unsigned long long)rt->capture_v2_frame);
            rt_set_exit_code_if_zero(rt, 1);
            int we_stop = !atomic_exchange_explicit(&rt->stopping, 1, memory_order_acq_rel);
            gfxFramePacerShutdown(&rt->pacer);
            if (!atomic_load_explicit(&rt->has_window_flag, memory_order_acquire) && we_stop) {
              g_wasapi.started = 0;
              (void)rt_pso_refusal_flush_drain(rt, 2000u, 0);
              rt_drain_and_detach_present(rt);
              rt_flush_front_counters(rt, "capture-v2-watchdog", 1);
              rt_destroy_thumb(rt);
              if (rt->exec) execCacheFlush(rt->exec);
              int wrc = atomic_load_explicit(&rt->exit_code, memory_order_acquire);
              rt_exit_drain("capture-v2 watchdog", XN_EXIT_DRAIN_MS);
              fflush(stderr); fflush(stdout);
              _exit(wrc ? wrc : 1);
            }
          }
        }
      }
      if (rt->xcap && (xcapExtractDone(rt->xcap) || xcapExtractFailed(rt->xcap))) {
        int failed = xcapExtractFailed(rt->xcap);
        int done = xcapExtractDone(rt->xcap);
        rt_log("[XCAP] capture %s (done=%d failed=%d%s%s) — flushing pipeline cache and exiting cleanly...",
               failed ? "failed" : "complete", done, failed,
               failed ? ": " : "", failed ? xcapExtractError(rt->xcap) : "");
        atomic_store(&rt->stopping, 1);
        gfxFramePacerShutdown(&rt->pacer);
        g_wasapi.started = 0;
        (void)rt_pso_refusal_flush_drain(rt, 2000u, 0);
        if (rt->exec) {
          execWaitIdleNoFault(rt->exec, 2000000000ull);
          execCacheFlush(rt->exec);
        }
        rt_input_tape_close(rt);
        rt_exit_drain("xcap", XN_EXIT_DRAIN_MS);
        fflush(stderr); fflush(stdout);
        _exit(failed ? 1 : 0);
      }
      if (rt->exec) {
        ExecBreakdown eb_hb = {0};
        execMemStats(rt->exec, &eb_hb);
        rt_atomic_max_u64(&rt->peak_metal_bytes, eb_hb.mtl_allocated_bytes);
        rt_atomic_max_u64(&rt->peak_rss_bytes, xnProfProcessFootprintBytes());
        if (rt_capture_v2_is_paused(rt)) {
          (void)gfxFrontCommitGapSampleMs(&commit_gap, eb_hb.committed_ticket, 0ull, xnProfNowNs());
        } else {
          uint64_t q_depth = execQueuedCount(rt->exec);
          uint64_t run_arr = execRunningArrival(rt->exec);
          uint64_t cur_lag = gfxFrontExecLag(q_depth, eb_hb.committed_ticket, eb_hb.ended_ticket);
          rt_atomic_max_u64(&rt->max_exec_lag, cur_lag);
          static uint64_t s_last_lag_log = 500ull;
          if (cur_lag >= s_last_lag_log + 200ull) {
            s_last_lag_log = cur_lag;
            RtDumpQ lq[EXEC_MAINT_QUEUE + 1];
            memset(lq, 0, sizeof lq);
            execQueued(rt->exec, rt_statedump_q, lq);
            uint64_t n_title = 0, n_maps = lq[EXEC_MAINT_QUEUE - 1].n, n_maint = lq[EXEC_MAINT_QUEUE].n;
            for (uint32_t qq = 0; qq < EXEC_MAINT_QUEUE - 1; qq++) n_title += lq[qq].n;
            rt_log("[EXEC_LAG_PEAK] lag=%llu q_depth=%llu t_lag=%llu (title=%llu maps=%llu maint=%llu head_maint=%d) f=%llu",
                   (unsigned long long)cur_lag, (unsigned long long)q_depth,
                   (unsigned long long)(eb_hb.committed_ticket >= eb_hb.ended_ticket ? eb_hb.committed_ticket - eb_hb.ended_ticket : 0ull),
                   (unsigned long long)n_title, (unsigned long long)n_maps, (unsigned long long)n_maint,
                   lq[EXEC_MAINT_QUEUE].any ? lq[EXEC_MAINT_QUEUE].head_kind : -1,
                   (unsigned long long)atomic_load_explicit(&rt->present_count, memory_order_relaxed));
          }
          uint64_t active_q = gfxFrontExecActiveQueued(q_depth, run_arr);
          uint64_t gap_ms = gfxFrontCommitGapSampleMs(&commit_gap, eb_hb.committed_ticket, active_q, xnProfNowNs());
          if (gap_ms > 0ull) rt_atomic_max_u64(&rt->longest_commit_gap_ms, gap_ms);
        }
      }
    }
    hb_ticks++;
    if (atomic_load_explicit(&rt->stopping, memory_order_relaxed)) break;
    if ((hb_ticks % 3) == 1) rt_log_mem_breakdown(rt, "hb");
    uint64_t ds_sub = atomic_load(&rt->stat_ds_subs);
    uint64_t ds_req = atomic_load(&rt->stat_ds_reqs);
    // Quiet loading is no stall while pictures still come; the dump is there once, for a game that stands.
    const uint64_t ds_pres = atomic_load_explicit(&rt->present_count, memory_order_relaxed);
    if (ds_req >= 24000 && ds_req == prev_ds_req && ds_pres == prev_ds_pres) ds_stall_ticks++;
    else ds_stall_ticks = 0;
    prev_ds_req = ds_req; prev_ds_pres = ds_pres;
    ExecCounts ec = execCount(rt->exec);
    cpu_stats cs = {0};
    cpu_aot_stats(rt->aot, &cs);
    if (hb_ticks % 32 == 0) rt_log("[X86_ORDER] threads on which the processor keeps the order %u; loads and stores translated %llu, written plain %llu; places on protected pages moved out of line %llu",
                                   cpu_order_threads(), (unsigned long long)cs.mem_total, (unsigned long long)cs.mem_elided, (unsigned long long)cs.scalar_promoted);
    const MemCounts mc_nh = rt->mem ? memCount(rt->mem) : (MemCounts){0};
    uint64_t acb = 0, aund_cb = 0;
    uint32_t aout_pk = 0;
    int aprimed = 0;
    wasapi_out_stats(&acb, &aund_cb, &aout_pk, &aprimed);
    uint32_t ain_pk = atomic_exchange_explicit(&g_wasapi.recent_peak_milli, 0u, memory_order_relaxed);
    uint32_t aring = g_wasapi.ring_inited ? xnAudioRingAvailableRead(&g_wasapi.ring) : 0u;
    uint64_t aovr = g_wasapi.ring_inited ? atomic_load_explicit(&g_wasapi.ring.overruns, memory_order_relaxed) : 0ull;
    GfxDropCounts dc = rt->inner_gfx_dev ? gfxDropCounts(rt->inner_gfx_dev) : (GfxDropCounts){0};
    TexCounts tc = rt->tex ? texCount(rt->tex) : (TexCounts){0};
    XnXma *hb_xma = atomic_load(&g_acp.xma);
    XnXapu *hb_xapu = atomic_load(&g_xapu);
    if (hb_xma || hb_xapu) {
      XnXmaStats xs = hb_xma ? xnXmaStats(hb_xma) : (XnXmaStats){0};
      XnXapuStats os = hb_xapu ? xnXapuStats(hb_xapu) : (XnXapuStats){0};
      uint64_t apu_n[3] = {0}, apu_b = 0;   // blocks by state (live, leaving, idle), all their memory
      pthread_mutex_lock(&g_acp.mu);
      for (uint32_t i = 0; i < g_acp.blocks.n; i++) { apu_n[g_acp.blocks.b[i].state]++; apu_b += g_acp.blocks.b[i].bytes; }
      const uint64_t apu_c[4] = {g_acp.allocs, g_acp.frees, g_acp.reused, g_acp.unknown};
      pthread_mutex_unlock(&g_acp.mu);
      rt_log("[hb-dec] xma(on=%u,enables=%llu,frames=%llu,blocks=%llu,ends=%llu,carried=%llu,loops=%llu,err=%llu,late=%llu,peak=%u) "
             "opus(open=%llu,close=%llu,packets=%llu,frames=%llu,err=%llu,overflow=%llu,skip=%llu,peak=%u) "
             "apu(alloc=%llu,free=%llu,reused=%llu,unknown=%llu,live=%llu,leaving=%llu,idle=%llu,MB=%.1f)",
             xs.enabled, (unsigned long long)xs.enables, (unsigned long long)xs.frames, (unsigned long long)xs.blocks,
             (unsigned long long)xs.ends, (unsigned long long)xs.adopted, (unsigned long long)xs.loops, (unsigned long long)xs.errors, (unsigned long long)xs.late, xs.peak,
             (unsigned long long)os.opens, (unsigned long long)os.closes, (unsigned long long)os.packets, (unsigned long long)os.frames,
             (unsigned long long)os.errors, (unsigned long long)os.overflow, (unsigned long long)os.short_skip, os.peak,
             (unsigned long long)apu_c[0], (unsigned long long)apu_c[1], (unsigned long long)apu_c[2], (unsigned long long)apu_c[3],
             (unsigned long long)apu_n[XN_APU_LIVE], (unsigned long long)apu_n[XN_APU_LEAVING], (unsigned long long)apu_n[XN_APU_IDLE], (double)apu_b / 1048576.0);
    }
    char hb_dead[32] = "";   // only when a guest thread died (keeps the normal line unchanged)
    {
      const uint32_t nd = atomic_load_explicit(&rt->dead_guest_threads, memory_order_relaxed);
      if (nd) snprintf(hb_dead, sizeof hb_dead, " dead_thr=%u", nd);
    }
    rt_log("[hb] ds_req=%llu ds_sub=%llu pso=%llu/%llu exec=%llu draw=%llu(gpu=%llu) disp=%llu pres=%llu thunks=%llu map=%llu/%llums conv=%llu(twin=%llu,title=%llu,lf=%llu,sf=%llu) drops(ld=%llu,fd=%llu,fm=%llu,as=%llu,ri=%llu,lc=%llu,fc=%llu,lbs=%llu) honly=%llu ovcopy=%llu aud(in=%u.%03u,out=%u.%03u,r=%u,u=%llu,o=%llu,cb=%llu,p=%d) cpu(reg=%llu,disp=%llu,ap=%llu/%llu,ak=%llu.%llu.%llu:%llu.%llu.%llu:%llu,bpp=%llu,sp=%llu/%llu,rp=%llu,ud=%llu,nh=%llu/%llu,c_ms=%llu) free=%.2fGB%s",
           (unsigned long long)ds_req,
           (unsigned long long)ds_sub,
           (unsigned long long)atomic_load(&rt->stat_pso_ok),
           (unsigned long long)atomic_load(&rt->stat_pso_fail),
           (unsigned long long)atomic_load(&rt->stat_exec_lists),
           (unsigned long long)atomic_load(&rt->stat_draws),
           (unsigned long long)ec.draws,
           (unsigned long long)atomic_load(&rt->stat_dispatches),
           (unsigned long long)atomic_load(&rt->present_count),
           (unsigned long long)rt_total_thunks(rt),
           (unsigned long long)atomic_load_explicit(&g_gpu_map_calls, memory_order_relaxed),
           (unsigned long long)(atomic_load_explicit(&g_gpu_map_ns, memory_order_relaxed) / 1000000ull),
           (unsigned long long)ec.converts,
           (unsigned long long)tc.jobs_to_twin, (unsigned long long)tc.jobs_to_title,
           (unsigned long long)tc.load_faults, (unsigned long long)tc.store_faults,
           (unsigned long long)dc.late_draw, (unsigned long long)dc.failed_draw,
           (unsigned long long)dc.fmt_draw, (unsigned long long)dc.as_draw,
           (unsigned long long)dc.rect_indexed_draw,
           (unsigned long long)dc.late_disp, (unsigned long long)dc.failed_disp,
           (unsigned long long)dc.live_budget_skipped,
           (unsigned long long)atomic_load_explicit(&rt->stat_host_only_commits, memory_order_relaxed),
           (unsigned long long)atomic_load_explicit(&rt->stat_copy_desc_oversize, memory_order_relaxed),
           ain_pk / 1000u, ain_pk % 1000u,
           aout_pk / 1000u, aout_pk % 1000u,
           aring, (unsigned long long)aund_cb, (unsigned long long)aovr, (unsigned long long)acb, aprimed,
           (unsigned long long)cs.regions,
           (unsigned long long)cs.dispatches,
           (unsigned long long)cs.align_patches,
           (unsigned long long)cs.align_emulated,   // ak: places repaired, loads of 2.4.8 bytes : stores of 2.4.8 : halves of vector stores
           (unsigned long long)cs.align_kind[0][1], (unsigned long long)cs.align_kind[0][2], (unsigned long long)cs.align_kind[0][3],
           (unsigned long long)cs.align_kind[1][1], (unsigned long long)cs.align_kind[1][2], (unsigned long long)cs.align_kind[1][3],
           (unsigned long long)cs.align_kind[2][3],
           (unsigned long long)cs.bp_promoted,
           (unsigned long long)cs.scalar_promoted,
           (unsigned long long)cs.scalar_stub_failed,
           (unsigned long long)cs.fault_repatched,
           (unsigned long long)cs.fault_undecoded,
           (unsigned long long)mc_nh.no_hand,
           (unsigned long long)mc_nh.no_hand_refused,
           (unsigned long long)(cs.compile_ns / 1000000ull),
           (double)xnMemGuardHostFreeBytes() / 1073741824.0, hb_dead);
    {  // the title's threadpool (os_win32_io.h), on the ticks it changes
      static OsTpCounts prev;
      const OsTpCounts n = osThreadpoolCounts();
      if (memcmp(&n, &prev, sizeof n)) {
        prev = n;
        rt_log("[TP] made=%llu run=%llu self_close=%llu grown=%llu all_busy_ms=%llu", (unsigned long long)n.made, (unsigned long long)n.run, (unsigned long long)n.self_close,
               (unsigned long long)n.grown, (unsigned long long)n.all_busy_ms);
      }
    }
    {  // events in waits for several handles (os_win32_io.h), on the ticks they change
      static OsEventLockCounts prev;
      const OsEventLockCounts n = osEventLockCounts();
      if (memcmp(&n, &prev, sizeof n)) {
        prev = n;
        rt_log("[EV_LOCK] multi=%llu events=%llu merged=%llu cut=%llu", (unsigned long long)n.multi, (unsigned long long)n.events, (unsigned long long)n.merged,
               (unsigned long long)n.cut);
      }
    }
    {  // C++ exceptions of the title (os_eh.h), on the ticks they change
      static OsEhCounts prev;
      const OsEhCounts n = osEhCounts();
      if (memcmp(&n, &prev, sizeof n)) {
        prev = n;
        rt_log("[EH] thrown=%llu caught=%llu fh4=%llu", (unsigned long long)n.thrown, (unsigned long long)n.caught, (unsigned long long)n.fh4);
      }
    }
    if (atomic_load_explicit(&rt->kid, memory_order_relaxed)) {  // Kid Mode running totals, every tick
      atomic_fetch_add(&rt->kid_users, 1);  // the same ref as the text thunks: rt_kid_stop cannot free it under us
      KidMode *k = atomic_load(&rt->kid);
      if (k) {
        KidStats ks;
        kid_mode_stats(k, &ks);
        rt_log("[KID hb] lines=%llu masked=%llu words=%llu a2_ev=%u a2_voices=%u a2_skip=%u a1_hits=%u "
               "mix_delay_ms=%u mix_windows=%u mix_ducked_ms=%llu a2_fresh=%u a2_unclaimed=%u",
               (unsigned long long)ks.lines, (unsigned long long)ks.masked_lines, (unsigned long long)ks.masked_words,
               ks.a2_events, ks.a2, ks.a2_skipped, ks.a1_hits, ks.mix_delay_ms, ks.mix_windows,
               (unsigned long long)ks.mix_ducked_ms, ks.a2_fresh, ks.a2_unclaimed);
      }
      atomic_fetch_sub(&rt->kid_users, 1);
    }
    {
      static uint64_t prev_pm_2mb = 0, prev_pm_unk = 0;
      uint64_t pm_2mb = atomic_load_explicit(&rt->page_map_counters.refused_2mb, memory_order_relaxed);
      uint64_t pm_unk = atomic_load_explicit(&rt->page_map_counters.unknown_flags, memory_order_relaxed);
      if ((pm_2mb || pm_unk) && (pm_2mb != prev_pm_2mb || pm_unk != prev_pm_unk)) {
        prev_pm_2mb = pm_2mb;
        prev_pm_unk = pm_unk;
        rt_log_page_map_counters(rt, "hb");
      }
      if ((hb_ticks % 10u) == 0u && rt->counters_file_path) {
        rt_flush_front_counters(rt, "hb", 0);
      }
    }
    if (rt->exec) {   // readback / in-stream write-back totals so far, whenever they moved
      static char prev_rb_hb[1024];
      char rb_hb[640], split[256];
      (void)execRbHbLine(rt->exec, rb_hb, sizeof rb_hb);
      (void)xnProfReadbackSplitLine(split, sizeof split);
      uint64_t nbr_wr_skip = 0;
      if (rt->tex) {
        uint64_t tx_sl[TEX_SL_NSTATS], co_sl[TEX_SL_COH_NSTATS];
        texSharedLinStats(rt->tex, tx_sl, co_sl);
        nbr_wr_skip = co_sl[XN_COH_SL_NBR_PT_WRITE_SKIPPED];
      }
      char cur[1024];
      snprintf(cur, sizeof cur, "%s split(%s) nbr_wr_skip=%llu", rb_hb, split, (unsigned long long)nbr_wr_skip);
      // frames= moves every tick: key on everything after the split's leading frame count.
      const char *split_cnt = strchr(split, ' ');
      char key[1024];
      snprintf(key, sizeof key, "%s %s %llu", rb_hb, split_cnt ? split_cnt : "",
               (unsigned long long)nbr_wr_skip);
      if (strcmp(key, prev_rb_hb) != 0) {
        snprintf(prev_rb_hb, sizeof prev_rb_hb, "%s", key);
        rt_log("[RB hb] %s", cur);
      }
    }
    if (rt->tex) {
      static char prev_conv_hb[768];
      TexConvStats cv;
      texConvStats(rt->tex, &cv);
      char cur[768];
      // widen_extra = Both bytes re-uploaded by widening (exact -> widened range bytes of the widened batches);
      // gap_refused = WIDEN_BOTH merges the gap cap refused; readd = fresh storages re-adding a recently removed exact
      // layout (converted in full again).
      snprintf(cur, sizeof cur, "sync=%llu/%.1fMiB ds_fence=%llu/%.1fMiB map=%llu/%.1fMiB revive=%llu/%.1fMiB "
               "both_widened_jobs=%llu (merges=%llu levels=%llu level_cap_refused=%llu widen_extra=%.1fMiB of %.1fMiB gap_refused=%llu) "
               "readd=%llu/%.1fMiB(ro=%llu) pt: cpu_mark_merged=%llu cpu_mark_nosnap=%llu cpu_mark_synced=%llu "
               "remap_exports=%llu remap_lost=%llu",
               (unsigned long long)cv.jobs[TEX_CONV_SYNC], (double)cv.bytes[TEX_CONV_SYNC] / 1048576.0,
               (unsigned long long)cv.jobs[TEX_CONV_DS_FENCE], (double)cv.bytes[TEX_CONV_DS_FENCE] / 1048576.0,
               (unsigned long long)cv.jobs[TEX_CONV_MAP], (double)cv.bytes[TEX_CONV_MAP] / 1048576.0,
               (unsigned long long)cv.jobs[TEX_CONV_REVIVE], (double)cv.bytes[TEX_CONV_REVIVE] / 1048576.0,
               (unsigned long long)cv.widen_jobs, (unsigned long long)cv.widen_merges, (unsigned long long)cv.widen_levels,
               (unsigned long long)cv.bcx[XN_BCX_LEVEL_CAP_REFUSED],
               (double)(cv.widen_bytes > cv.widen_exact_bytes ? cv.widen_bytes - cv.widen_exact_bytes : 0) / 1048576.0,
               (double)cv.widen_bytes / 1048576.0, (unsigned long long)cv.widen_gap_refused,
               (unsigned long long)cv.readd, (double)cv.readd_bytes / 1048576.0, (unsigned long long)cv.readd_ro,
               (unsigned long long)cv.pt[XN_COH_PT_CPU_MARK_MERGED], (unsigned long long)cv.pt[XN_COH_PT_CPU_MARK_NOSNAP],
               (unsigned long long)cv.pt[XN_COH_PT_CPU_MARK_SYNCED], (unsigned long long)cv.pt[XN_COH_PT_REMAP_EXPORTS],
               (unsigned long long)cv.pt[XN_COH_PT_REMAP_LOST]);
      if (strcmp(cur, prev_conv_hb) != 0) {
        snprintf(prev_conv_hb, sizeof prev_conv_hb, "%s", cur);
        rt_log("[CONV hb] %s", cur);
      }
      static char prev_conv_reason_hb[512];
      char rcur[512];
      snprintf(rcur, sizeof rcur,
               "first=%llu/%.1fMiB readd_evict=%llu/%.1fMiB view_expand=%llu/%.1fMiB "
               "cpu_dirty=%llu/%.1fMiB map=%llu/%.1fMiB widen_extra=%llu/%.1fMiB",
               (unsigned long long)cv.reason_jobs[TEX_CONV_REASON_FIRST_USE],
               (double)cv.reason_bytes[TEX_CONV_REASON_FIRST_USE] / 1048576.0,
               (unsigned long long)cv.reason_jobs[TEX_CONV_REASON_READD_AFTER_EVICT],
               (double)cv.reason_bytes[TEX_CONV_REASON_READD_AFTER_EVICT] / 1048576.0,
               (unsigned long long)cv.reason_jobs[TEX_CONV_REASON_VIEW_EXPAND],
               (double)cv.reason_bytes[TEX_CONV_REASON_VIEW_EXPAND] / 1048576.0,
               (unsigned long long)cv.reason_jobs[TEX_CONV_REASON_CPU_DIRTY],
               (double)cv.reason_bytes[TEX_CONV_REASON_CPU_DIRTY] / 1048576.0,
               (unsigned long long)cv.reason_jobs[TEX_CONV_REASON_MAP_UPDATE],
               (double)cv.reason_bytes[TEX_CONV_REASON_MAP_UPDATE] / 1048576.0,
               (unsigned long long)cv.reason_jobs[TEX_CONV_REASON_WIDEN_EXTRA],
               (double)cv.reason_bytes[TEX_CONV_REASON_WIDEN_EXTRA] / 1048576.0);
      if (strcmp(rcur, prev_conv_reason_hb) != 0) {
        snprintf(prev_conv_reason_hb, sizeof prev_conv_reason_hb, "%s", rcur);
        rt_log("[CONV_REASON hb] %s", rcur);
      }
      // exact BC import pieces and the partial upload jobs left (amp = (preserve + final blit) / guest bytes).
      static char prev_bcx[768];
      const uint64_t *bx = cv.bcx;
      const double kib = 1.0 / 1024.0, pg = (double)bx[XN_BCX_PARTIAL_GUEST_BYTES];
      char bcur[768];
      snprintf(bcur, sizeof bcur, "exact_16k=%llu exact_32k=%llu exact_64k=%llu exact_128k=%llu exact_256k=%llu "
               "pieces=%llu refused=%llu block_widened=%llu "
               "block_widen_kib=%.0f preserve_saved_jobs=%llu preserve_saved_kib=%.0f scratch_saved_kib=%.0f "
               "partial_still=%llu partial_guest_kib=%.0f partial_rect_kib=%.0f amp=%.2f mode27_partial=%llu "
               "mrow_split_jobs=%llu mrow_pieces=%llu mrow_preserve_saved_kib=%.0f mrow_refused=%llu mrow_small_skip=%llu",
               (unsigned long long)bx[XN_BCX_EXACT_16K], (unsigned long long)bx[XN_BCX_EXACT_32K],
               (unsigned long long)bx[XN_BCX_EXACT_64K], (unsigned long long)bx[XN_BCX_EXACT_128K],
               (unsigned long long)bx[XN_BCX_EXACT_256K],
               (unsigned long long)bx[XN_BCX_EXACT_PIECES], (unsigned long long)bx[XN_BCX_REFUSED],
               (unsigned long long)bx[XN_BCX_BLOCK_WIDENED], (double)bx[XN_BCX_BLOCK_WIDEN_BYTES] * kib,
               (unsigned long long)bx[XN_BCX_PRESERVE_SAVED_JOBS], (double)bx[XN_BCX_PRESERVE_SAVED_BYTES] * kib,
               (double)bx[XN_BCX_SCRATCH_SAVED_BYTES] * kib, (unsigned long long)bx[XN_BCX_PARTIAL_STILL], pg * kib,
               (double)bx[XN_BCX_PARTIAL_RECT_BYTES] * kib, pg > 0 ? 2.0 * (double)bx[XN_BCX_PARTIAL_RECT_BYTES] / pg : 0.0,
               (unsigned long long)bx[XN_BCX_MODE27_PARTIAL],
               (unsigned long long)bx[XN_BCX_MROW_JOBS], (unsigned long long)bx[XN_BCX_MROW_PIECES],
               (double)bx[XN_BCX_MROW_SAVED_BYTES] * kib, (unsigned long long)bx[XN_BCX_MROW_REFUSED],
               (unsigned long long)bx[XN_BCX_MROW_SMALL_SKIP]);
      if (strcmp(bcur, prev_bcx) != 0) {
        snprintf(prev_bcx, sizeof prev_bcx, "%s", bcur);
        rt_log("[BC_EXACT] %s", bcur);
      }
      // every partial_still job by primary reason (count/rect KiB; sums to partial_still), the top 4 swizzle
      // modes of mode_other, the CONV_WIDEN_BLOCK per-range outcomes (sum to bw_ranges) and the partial jobs' sources.
      static char prev_bcm[1536];
      char mcur[1536];
      static const char *const why_name[XN_BCM_N] = {"tail", "non_bc", "d3", "linear", "log2_unproven", "mode_other",
                                                    "tx_ty", "unaligned", "multi_row", "other"};
      int mo = 0;
      for (int r = 0; r < XN_BCM_N && mo < (int)sizeof mcur; r++)
        mo += snprintf(mcur + mo, sizeof mcur - (size_t)mo, "%s%s=%llu/%.0fK", r ? " " : "", why_name[r],
                       (unsigned long long)bx[XN_BCX_MISS + r], (double)bx[XN_BCX_MISS_RECT + r] * kib);
      int top[4] = {-1, -1, -1, -1};
      for (int m = 0; m < XN_BCX_MODE_BUCKETS; m++) {
        if (!bx[XN_BCX_MODE_CNT + m]) continue;
        for (int t = 0; t < 4; t++) {
          if (top[t] < 0 || bx[XN_BCX_MODE_CNT + m] > bx[XN_BCX_MODE_CNT + top[t]]) {
            for (int u = 3; u > t; u--) top[u] = top[u - 1];
            top[t] = m;
            break;
          }
        }
      }
      // every partial_still job (any reason) by layout block size: count/rect KiB (of them spanning block rows).
      static const char *const lc_name[XN_BCX_L_CLASSES] = {"l8", "l12", "l16", "l19", "lx"};
      if (mo < (int)sizeof mcur) mo += snprintf(mcur + mo, sizeof mcur - (size_t)mo, " | by_log2");
      for (int c = 0; c < XN_BCX_L_CLASSES && mo < (int)sizeof mcur; c++)
        mo += snprintf(mcur + mo, sizeof mcur - (size_t)mo, " %s=%llu/%.0fK(mrow=%llu)", lc_name[c],
                       (unsigned long long)bx[XN_BCX_L_CNT + c], (double)bx[XN_BCX_L_RECT + c] * kib,
                       (unsigned long long)bx[XN_BCX_L_MROW + c]);
      if (mo < (int)sizeof mcur) mo += snprintf(mcur + mo, sizeof mcur - (size_t)mo, " | modes=");
      for (int t = 0; t < 4 && top[t] >= 0 && mo < (int)sizeof mcur; t++)
        mo += snprintf(mcur + mo, sizeof mcur - (size_t)mo, "%sm%d:%llu/%.0fK", t ? "," : "", top[t],
                       (unsigned long long)bx[XN_BCX_MODE_CNT + top[t]], (double)bx[XN_BCX_MODE_RECT + top[t]] * kib);
      if (mo < (int)sizeof mcur)
        snprintf(mcur + mo, sizeof mcur - (size_t)mo,
                 " | bw_ranges=%llu widened=%llu (via exact=%llu block=%llu rows=%llu) bw_not_ok=%llu bw_tail=%llu "
                 "bw_already_whole=%llu bw_no_shape=%llu "
                 "bw_not_both=%llu bw_over_budget=%llu bw_overlap=%llu | src_block_widen=%llu src_merge=%llu",
                 (unsigned long long)bx[XN_BCX_BW_RANGES], (unsigned long long)bx[XN_BCX_BLOCK_WIDENED],
                 (unsigned long long)bx[XN_BCX_BW_VIA_EXACT], (unsigned long long)bx[XN_BCX_BW_VIA_BLOCK],
                 (unsigned long long)bx[XN_BCX_BW_VIA_ROWS],
                 (unsigned long long)bx[XN_BCX_BW_NOT_OK], (unsigned long long)bx[XN_BCX_BW_TAIL],
                 (unsigned long long)bx[XN_BCX_BW_ALREADY_WHOLE], (unsigned long long)bx[XN_BCX_BW_NO_SHAPE],
                 (unsigned long long)bx[XN_BCX_BW_NOT_BOTH], (unsigned long long)bx[XN_BCX_BW_OVER_BUDGET],
                 (unsigned long long)bx[XN_BCX_BW_OVERLAP], (unsigned long long)bx[XN_BCX_PARTIAL_VIA_BLOCK_WIDEN],
                 (unsigned long long)bx[XN_BCX_PARTIAL_VIA_MERGE]);
      if (strcmp(mcur, prev_bcm) != 0) {
        snprintf(prev_bcm, sizeof prev_bcm, "%s", mcur);
        rt_log("[BC_EXACT_MISS] %s", mcur);
      }
    }
    {
      uint64_t cc[7];
      if (rt->exec && execCacheCounters(rt->exec, cc)) {
        uint64_t sc_cnt[2] = {0};
        uint64_t ml_cnt[4] = {0};
        gfxStageCacheCounters(sc_cnt);
        shaderMetallibCounters(ml_cnt);
        rt_log("[CACHE hb] req=%llu mem_hit=%llu archive_hit=%llu compiled=%llu failed=%llu sealed=%llu unsaved=%llu st_miss=%llu mtl_comp=%llu spec_compiled=%llu spec_st_miss=%llu",
               (unsigned long long)cc[0], (unsigned long long)cc[1], (unsigned long long)cc[2], (unsigned long long)cc[3],
               (unsigned long long)cc[4], (unsigned long long)cc[5], (unsigned long long)cc[6],
               (unsigned long long)sc_cnt[1], (unsigned long long)ml_cnt[2],
               (unsigned long long)execCacheSpecCompiled(rt->exec), (unsigned long long)gfxStageCacheSpecMisses());
      }
    }
    static uint64_t prev_hb_thunks = 0;
    static uint64_t prev_b_calls[4096];
    uint64_t cur_th = rt_total_thunks(rt);
    uint64_t dth = cur_th - prev_hb_thunks;
    prev_hb_thunks = cur_th;
    if (dth > 5000000ull && rt->glue) {
      uint32_t top_i[3] = {0, 0, 0};
      uint64_t top_d[3] = {0, 0, 0};
      const HostRegistry *reg = hostRegistry(m30GlueHostRt(rt->glue));
      for (uint32_t bi = 0; bi < 4096; bi++) {
        if (!g_glue_bindings[bi].rt) continue;
        uint64_t cv = atomic_load_explicit(&g_glue_bindings[bi].calls, memory_order_relaxed);
        uint64_t dv = cv - prev_b_calls[bi];
        prev_b_calls[bi] = cv;
        if (dv > top_d[2]) {
          if (dv > top_d[0]) { top_d[2] = top_d[1]; top_i[2] = top_i[1]; top_d[1] = top_d[0]; top_i[1] = top_i[0]; top_d[0] = dv; top_i[0] = bi; }
          else if (dv > top_d[1]) { top_d[2] = top_d[1]; top_i[2] = top_i[1]; top_d[1] = dv; top_i[1] = bi; }
          else { top_d[2] = dv; top_i[2] = bi; }
        }
      }
      const HostThunkEntry *e0 = top_d[0] ? hostEntry(reg, g_glue_bindings[top_i[0]].entry_idx) : NULL;
      const HostThunkEntry *e1 = top_d[1] ? hostEntry(reg, g_glue_bindings[top_i[1]].entry_idx) : NULL;
      const HostThunkEntry *e2 = top_d[2] ? hostEntry(reg, g_glue_bindings[top_i[2]].entry_idx) : NULL;
      rt_log("[hot] +%llu thunks: %s=%llu %s=%llu %s=%llu", (unsigned long long)dth,
             e0 && e0->name ? e0->name : "-", (unsigned long long)top_d[0],
             e1 && e1->name ? e1->name : "-", (unsigned long long)top_d[1],
             e2 && e2->name ? e2->name : "-", (unsigned long long)top_d[2]);
    } else if (rt->glue) {
      for (uint32_t bi = 0; bi < 4096; bi++)
        if (g_glue_bindings[bi].rt) prev_b_calls[bi] = atomic_load_explicit(&g_glue_bindings[bi].calls, memory_order_relaxed);
    }
    if (ds_stall_ticks == 2 && dumped == 0) {
      dumped++;
      // 64 KiB so pending fence notes are never truncated (heap: this is the heartbeat thread's stack).
      enum { ED_CAP = 64 * 1024 };
      char *ed = calloc(1, ED_CAP);
      if (ed) {
        execDescribe(rt->exec, ed, ED_CAP);
        rt_log("[execDescribe]\n%s", ed);
        free(ed);
      }
      struct {
        int idx;
        mach_port_t mach_thr;
        uint64_t entry_va, last_caller, last_rcx, last_rdx, rsp, wait_ns, rcx;
        const char *last_fn;
        int in_wait;
      } snap[128];
      int nsnap = 0;
      struct { int idx; uint64_t entry, off; char mod[40]; } dsnap[128];   // fault-retired guest threads
      int ndsnap = 0;
      pthread_mutex_lock(&rt->thr_mu);
      for (int i = 0; i < 128; i++) {
        if (rt->live_thrs[i].dead) {   // a fault-retired guest thread may still own a lock
          dsnap[ndsnap].idx = i;
          dsnap[ndsnap].entry = rt->live_thrs[i].dead_entry_rip;
          dsnap[ndsnap].off = rt->live_thrs[i].dead_mod_off;
          memcpy(dsnap[ndsnap].mod, rt->live_thrs[i].dead_mod, sizeof dsnap[ndsnap].mod);
          ndsnap++;
          continue;
        }
        if (!rt->live_thrs[i].active) continue;
        snap[nsnap].idx = i;
        snap[nsnap].mach_thr = rt->live_thrs[i].mach_thr;
        snap[nsnap].entry_va = rt->live_thrs[i].entry_va;
        snap[nsnap].last_fn = rt->live_thrs[i].last_fn;
        snap[nsnap].last_caller = rt->live_thrs[i].last_caller;
        snap[nsnap].last_rcx = rt->live_thrs[i].last_rcx;
        snap[nsnap].last_rdx = rt->live_thrs[i].last_rdx;
        snap[nsnap].wait_ns = rt->live_thrs[i].wait_ns;
        snap[nsnap].in_wait = rt->live_thrs[i].in_wait;
        snap[nsnap].rsp = rt->live_thrs[i].ctx ? cpu_ctx_gpr(rt->live_thrs[i].ctx)[CPU_RSP] : 0;
        snap[nsnap].rcx = rt->live_thrs[i].ctx ? cpu_ctx_gpr(rt->live_thrs[i].ctx)[CPU_RCX] : 0;
        nsnap++;
      }
      pthread_mutex_unlock(&rt->thr_mu);
      for (int k = 0; k < ndsnap; k++)
        rt_log("  thr #%d DEAD entry=0x%llx fault=%s+0x%llx", dsnap[k].idx, (unsigned long long)dsnap[k].entry,
               dsnap[k].mod, (unsigned long long)dsnap[k].off);
      for (int s = 0; s < nsnap; s++) {
        int i = snap[s].idx;
        arm_thread_state64_t st;
        mach_msg_type_number_t cnt = ARM_THREAD_STATE64_COUNT;
        if (thread_get_state(snap[s].mach_thr, ARM_THREAD_STATE64, (thread_state_t)&st, &cnt) == KERN_SUCCESS) {
          uint64_t pc = (uint64_t)arm_thread_state64_get_pc(st);
          uint64_t lr = (uint64_t)arm_thread_state64_get_lr(st);
          uint64_t grip = 0;
          OsModule *em = osModuleAt(&rt->space, snap[s].entry_va);
          OsModule *cm = snap[s].last_caller ? osModuleAt(&rt->space, snap[s].last_caller) : NULL;
          char gbt[256] = "";
          // what the thread is (or was last) blocked on, and who last set that handle.
          char wdesc[320] = "";
          if (snap[s].last_fn && snap[s].in_wait) {
            uint64_t now_w = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            size_t wo = (size_t)snprintf(wdesc, sizeof wdesc, " in_wait=%.0fms",
                                         now_w > snap[s].wait_ns ? (double)(now_w - snap[s].wait_ns) / 1e6 : 0.0);
            if (strncmp(snap[s].last_fn, "WaitForSingleObject", 19) == 0 && rt->glue && wo < sizeof wdesc) {
              char hd[256];
              osDescribeHandle(m30GlueWin32(rt->glue), (OS_HANDLE)snap[s].last_rcx, hd, sizeof hd);
              snprintf(wdesc + wo, sizeof wdesc - wo, " [%s]", hd);
            }
          }
          if (snap[s].rsp >= MEM_LO && rt->mem) {
            uint64_t stk[48] = {0};
            uint64_t base_va = snap[s].rsp & ~7ull;
            for (int k = 0; k < 48; k++) {
              uint64_t a = base_va + (uint64_t)k * 8ull;
              uint32_t pg = memPageAt(rt->mem, a);
              const uint8_t *pb = (pg != MEM_NONE) ? (const uint8_t *)memPagePin(rt->mem, pg) : NULL;
              if (pb) { memcpy(&stk[k], pb + (a & (MEM_PAGE - 1)), 8); memPageUnpin(rt->mem, pg); }
            }
            size_t bo = 0; int nf = 0;
            for (int k = 0; k < 48 && nf < 6; k++) {
              OsModule *mm = osModuleAt(&rt->space, stk[k]);
              if (mm && stk[k] >= mm->base + 0x1000 && stk[k] < mm->base + 0x6000000ull) {
                bo += (size_t)snprintf(gbt + bo, sizeof gbt - bo, " +%llx", (unsigned long long)(stk[k] - mm->base));
                nf++;
              }
            }
          }
          if (cpu_aot_host_to_guest_rip(rt->aot, (const void *)(uintptr_t)pc, &grip)) {
            OsModule *pm = osModuleAt(&rt->space, grip);
            rt_log("[thr #%d entry=+0x%llx] GUEST rip=%s+0x%llx last=%s@+0x%llx(0x%llx,0x%llx)%s%s",
                   i, em ? (unsigned long long)(snap[s].entry_va - em->base) : 0ull,
                   pm ? pm->name : "?", pm ? (unsigned long long)(grip - pm->base) : 0ull,
                   snap[s].last_fn ? snap[s].last_fn : "-",
                   cm ? (unsigned long long)(snap[s].last_caller - cm->base) : 0ull,
                   (unsigned long long)snap[s].last_rcx,
                   (unsigned long long)snap[s].last_rdx, gbt, wdesc);
          } else {
            Dl_info di = {0}, ldi = {0};
            dladdr((void *)(uintptr_t)pc, &di);
            dladdr((void *)(uintptr_t)lr, &ldi);
            char bt[256] = "";
            // Skip the host backtrace only when last_fn is known to be current: with --trace-all it is the latest thunk,
            // otherwise it is the latest wait thunk and only current while in_wait.
            if (!snap[s].last_fn || (!rt->trace_all_calls && !snap[s].in_wait) ||
                (strcmp(snap[s].last_fn, "WaitForSingleObject") != 0 &&
                 strcmp(snap[s].last_fn, "Sleep") != 0)) {
              uint64_t ret_lr[6];   // the thread runs on, its stack may go meanwhile
              const int nf = xnHostWalk((uint64_t)arm_thread_state64_get_fp(st), ret_lr, 6);
              size_t off = 0;
              for (int f = 0; f < nf && off + 48 < sizeof bt; f++) {
                Dl_info fdi = {0};
                dladdr((void *)(uintptr_t)ret_lr[f], &fdi);
                off += (size_t)snprintf(bt + off, sizeof bt - off, " <- %s", fdi.dli_sname ? fdi.dli_sname : "?");
              }
            }
            // a thread blocked in a host thunk: its saved guest stack as module-relative return
            // addresses (64 qwords, 8 frames), and the guest rcx with its first two qwords (a RAGE lock's owner TID).
            char hgbt[384] = "", rcxd[96] = "";
            if (snap[s].rsp >= MEM_LO && rt->mem) {
              // Read guest stack & rcx via non-coherent memPageAt/memPagePin (same as gbt above):
              // coherent hostRead/memHostRead triggers tex_store abort ("tex: abort metadata-read") if
              // a thread's rsp/rcx points into a GPU texture's CMASK/DCC/HTILE range.
              uint64_t hstk[64] = {0};
              uint64_t base_va = snap[s].rsp & ~7ull;
              for (int k = 0; k < 64; k++) {
                uint64_t a = base_va + (uint64_t)k * 8ull;
                uint32_t pg = memPageAt(rt->mem, a);
                const uint8_t *pb = (pg != MEM_NONE) ? (const uint8_t *)memPagePin(rt->mem, pg) : NULL;
                if (pb) { memcpy(&hstk[k], pb + (a & (MEM_PAGE - 1)), 8); memPageUnpin(rt->mem, pg); }
              }
              size_t bo = 0; int nf = 0;
              for (int k = 0; k < 64 && nf < 8 && bo < sizeof hgbt; k++) {
                OsModule *mm = osModuleAt(&rt->space, hstk[k]);
                if (mm && hstk[k] >= mm->base + 0x1000 && hstk[k] < mm->base + mm->img.image_size) {
                  bo += (size_t)snprintf(hgbt + bo, sizeof hgbt - bo, " %s+0x%llx", mm->name,
                                         (unsigned long long)(hstk[k] - mm->base));
                  nf++;
                }
              }
              size_t ro = (size_t)snprintf(rcxd, sizeof rcxd, " rcx=0x%llx", (unsigned long long)snap[s].rcx);
              if (snap[s].rcx >= MEM_LO && (snap[s].rcx & 7ull) == 0ull && ro < sizeof rcxd) {
                uint64_t rq[2] = {0};
                int ok_r = 1;
                for (int k = 0; k < 2; k++) {
                  uint64_t a = snap[s].rcx + (uint64_t)k * 8ull;
                  uint32_t pg = memPageAt(rt->mem, a);
                  const uint8_t *pb = (pg != MEM_NONE) ? (const uint8_t *)memPagePin(rt->mem, pg) : NULL;
                  if (pb) { memcpy(&rq[k], pb + (a & (MEM_PAGE - 1)), 8); memPageUnpin(rt->mem, pg); }
                  else ok_r = 0;
                }
                if (ok_r)
                  snprintf(rcxd + ro, sizeof rcxd - ro, " [rcx]=%016llx,%016llx", (unsigned long long)rq[0],
                           (unsigned long long)rq[1]);
              }
            }
            rt_log("[thr #%d entry=+0x%llx] HOST pc=%s lr=%s gstk=[%s]%s last=%s@+0x%llx(h=0x%llx,ms=0x%llx)%s%s",
                   i, em ? (unsigned long long)(snap[s].entry_va - em->base) : 0ull,
                   di.dli_sname ? di.dli_sname : "?",
                   ldi.dli_sname ? ldi.dli_sname : "?", hgbt[0] ? hgbt : gbt, bt,
                   snap[s].last_fn ? snap[s].last_fn : "-",
                   cm ? (unsigned long long)(snap[s].last_caller - cm->base) : 0ull,
                   (unsigned long long)snap[s].last_rcx, (unsigned long long)snap[s].last_rdx, wdesc, rcxd);
          }
        }
      }
    }
  }
hb_done:
  rt_bg_worker_leave(rt);
  return NULL;
}

static void mkdir_p(const char *path) {
  if (!path || !*path) return;
  char tmp[1024];
  size_t n = snprintf(tmp, sizeof tmp, "%s", path);
  if (n == 0 || n >= sizeof tmp) return;
  if (tmp[n - 1] == '/') tmp[n - 1] = '\0';
  for (char *p = tmp + 1; *p; p++) {
    if (*p == '/') {
      *p = '\0';
      mkdir(tmp, 0755);
      *p = '/';
    }
  }
  mkdir(tmp, 0755);
}

// classify each run of a MAPS edit against the current GPU page table (the callers already waited out
// overlapping pending CPMs, so memGpuPageAt is exact here) under the thread's origin; pure live unmaps enter the ring,
// any run that maps pages checks it for a live unmap of an overlapping range within 1 present.
static void rt_maps_origin_note(XnRuntime *rt, const ExecMap *maps, uint32_t nmaps, const uint32_t *pages) {
  if (!rt || !rt->mem || !maps) return;
  const uint8_t o = t_maps_origin < MO_N ? t_maps_origin : (uint8_t)MO_OTHER;
  const uint64_t pres = atomic_load_explicit(&rt->present_count, memory_order_relaxed);
  for (uint32_t i = 0; i < nmaps; i++) {
    const uint64_t s = maps[i].va, e = s + (uint64_t)maps[i].pages * MEM_PAGE;
    uint32_t un = 0, re = 0, nmap = 0;
    for (uint32_t p = 0; p < maps[i].pages; p++) {
      const uint32_t np = pages ? pages[maps[i].first_page + p] : MEM_NONE;
      const uint32_t cur = memGpuPageAt(rt->mem, s + (uint64_t)p * MEM_PAGE);
      if (np == MEM_NONE) { if (cur != MEM_NONE) un++; }
      else { nmap++; if (cur != MEM_NONE && cur != np) re++; }
    }
    const int kind = (!un && !re) ? MOK_FRESH : (un && !nmap) ? MOK_UNMAP : (re && !un) ? MOK_REMAP : MOK_MIXED;
    atomic_fetch_add_explicit(&g_maps_origin[o][kind], 1, memory_order_relaxed);
    if ((un || nmap) && rt_refill_on()) {   // [MAPS_REFILL]
      pthread_mutex_lock(&g_maps_ring_mu);
      if (nmap) xnRefillIn(&g_refill, s, e, nmap, re, pres);
      if (un) xnRefillOut(&g_refill, s, e, un, pres);
      pthread_mutex_unlock(&g_maps_ring_mu);
    }
    if (kind != MOK_UNMAP && (!nmap || !atomic_load_explicit(&g_maps_ring_live, memory_order_relaxed))) continue;
    pthread_mutex_lock(&g_maps_ring_mu);
    if (nmap) {
      for (uint32_t k = 0; k < MO_RING; k++) {
        XnMapsRingEnt *r = &g_maps_ring[k];
        if (!r->live || r->hi <= s || r->lo >= e) continue;
        if (pres - r->pres <= 1u) atomic_fetch_add_explicit(&g_maps_unmap_remap_1f[r->origin], 1, memory_order_relaxed);
        r->live = 0;
        atomic_fetch_sub_explicit(&g_maps_ring_live, 1, memory_order_relaxed);
      }
    }
    if (kind == MOK_UNMAP) {
      XnMapsRingEnt *r = &g_maps_ring[g_maps_ring_next++ % MO_RING];
      if (!r->live) atomic_fetch_add_explicit(&g_maps_ring_live, 1, memory_order_relaxed);
      *r = (XnMapsRingEnt){s, e, pres, o, 1};
    }
    pthread_mutex_unlock(&g_maps_ring_mu);
  }
}

static int rt_gpu_map_range(XnRuntime *rt, uint64_t va, const uint32_t *pages, uint32_t n) {
  if (!rt || !rt->exec || !n) return 0;
  uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  ExecMap mp = {.va = va, .first_page = 0, .pages = n};
  rt_maps_origin_note(rt, &mp, 1, pages);
  int ok = execMapSync(rt->exec, &mp, 1, pages, n);
  uint64_t dt = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0;
  atomic_fetch_add_explicit(&g_gpu_map_calls, 1, memory_order_relaxed);
  atomic_fetch_add_explicit(&g_gpu_map_ns, dt, memory_order_relaxed);
  if (dt >= 15000000ull && atomic_load_explicit(&rt->present_count, memory_order_relaxed) >= 1000) {
    static _Atomic uint32_t slog = 0;
    if (atomic_fetch_add(&slog, 1) < 20)
      rt_log("[MAP_SLOW] range n=%u unmap=%d ms=%.1f va=0x%llx", n, pages == NULL, (double)dt / 1e6, (unsigned long long)va);
  }
  return ok ? 0 : -1;
}

static uint64_t rt_alloc_upload_ring(XnRuntime *rt, uint64_t size, uint64_t align) {
  if (!rt || !size) return 0;
  if (align < 256ull) align = 256ull;
  if ((align & (align - 1ull)) != 0) align = 256ull;
  pthread_mutex_lock(&rt->upload_ring_mu);
  if (!rt->upload_ring_va) {
    uint64_t ring_sz = 512ull << 20; // 512 MiB GPU-mapped upload scratch ring (avoids wrapping over live GPU data)
    uint64_t va = 0;
    if (memReserve(rt->mem, 0, ring_sz, MEM_PAGE, MEM_LO, MEM_HI, &va) == MEM_OK &&
        memCommit(rt->mem, va, ring_sz, MEM_R | MEM_W | MEM_GPU_RW, 1) == MEM_OK) {
      uint32_t np = (uint32_t)(ring_sz / MEM_PAGE);
      uint32_t *pgs = malloc((size_t)np * sizeof(uint32_t));
      if (pgs) {
        for (uint32_t i = 0; i < np; i++) pgs[i] = memPageAt(rt->mem, va + (uint64_t)i * MEM_PAGE);
        (void)rt_gpu_map_range(rt, va, pgs, np);
        free(pgs);
      }
      rt->upload_ring_va = va;
      rt->upload_ring_size = ring_sz;
      rt->upload_ring_off = 0;
    }
  }
  uint64_t out = 0;
  if (rt->upload_ring_va && size <= rt->upload_ring_size) {
    uint64_t off = (rt->upload_ring_off + align - 1ull) & ~(align - 1ull);
    if (off + size > rt->upload_ring_size) {
      rt_log("[UPLOAD_RING] wrapped at off=0x%llx size=0x%llx cap=0x%llx",
             (unsigned long long)off, (unsigned long long)size, (unsigned long long)rt->upload_ring_size);
      off = 0;
    }
    out = rt->upload_ring_va + off;
    rt->upload_ring_off = off + size;
  }
  pthread_mutex_unlock(&rt->upload_ring_mu);
  return out;
}

static void rt_gpu_unmap_if_mapped(XnRuntime *rt, uint64_t va, uint64_t bytes) {
  if (!rt || !rt->exec || !bytes) return;
  uint64_t lo = va & ~(uint64_t)(MEM_PAGE - 1);
  uint64_t hi = (va + bytes + MEM_PAGE - 1) & ~(uint64_t)(MEM_PAGE - 1);
  uint32_t total = (uint32_t)((hi - lo) / MEM_PAGE);
  uint32_t i = 0;
  while (i < total) {
    while (i < total && memGpuPageAt(rt->mem, lo + (uint64_t)i * MEM_PAGE) == MEM_NONE) i++;
    uint32_t start = i;
    while (i < total && memGpuPageAt(rt->mem, lo + (uint64_t)i * MEM_PAGE) != MEM_NONE) i++;
    if (i > start) (void)rt_gpu_map_range(rt, lo + (uint64_t)start * MEM_PAGE, NULL, i - start);
  }
}

typedef struct XnPendingCpm {
  XnRuntime *rt;
  struct XnPendingCpm *next;
  uint64_t va_min, va_max;
  uint32_t pg_min, pg_max;
  uint8_t has_pg;
  uint8_t is_async_map; // 1 for MAPS-queue execMapAsync only; 0 for title-queue CopyPageMappingsBatchX
  uint32_t nruns;
  uint64_t run_va[4], run_end[4];
  uint64_t *ext_va, *ext_end;
  // a held guest pure unmap (hold.held: still on maps_hold; it stays on cpm_pending throughout, so every
  // wait / the budget sees it). holding: `hold` was initialised (it owns a copy of the runs).
  uint8_t holding;
  XnMapsHoldItem hold;
} XnPendingCpm;

static inline int rt_cpm_is_held(const XnPendingCpm *c) {
  return c->holding && atomic_load_explicit(&c->hold.held, memory_order_acquire);
}
static void rt_cpm_done_cb(void *ctx) {
  XnPendingCpm *c = (XnPendingCpm *)ctx;
  if (!c) return;
  XnRuntime *rt = c->rt;
  pthread_mutex_lock(&rt->cpm_mu);
  XnPendingCpm **at = &rt->cpm_pending;
  while (*at && *at != c) at = &(*at)->next;
  if (*at == c) {
    *at = c->next;
    if (c->is_async_map) {
      rt->cpm_async_pending = gfxFrontAsyncMapDec(rt->cpm_async_pending);
    }
  }
  if (xnWtOn() && rt->cpm_waiters) xnWtSignal(XN_WT_PAGE_MAP, 0, &rt->cpm_wk);
  pthread_cond_broadcast(&rt->cpm_cv);
  pthread_mutex_unlock(&rt->cpm_mu);
  if (c->holding) xnMapsHoldItemFini(&c->hold);
  free(c->ext_va);
  free(c->ext_end);
  free(c);
  // a MAPS edit finished, so a held epoch may be met. Never blocks (exec's threads call this; our own
  // failed sends call it with maps_hold.mu held).
  // present_count under the lock: read before it, an item put in meanwhile would have the newer number and go at once, unproven.
  if (pthread_mutex_trylock(&rt->maps_hold.mu) != 0) return;
  (void)xnMapsHoldPumpLocked(&rt->maps_hold, atomic_load_explicit(&rt->present_count, memory_order_relaxed), -1);
  pthread_mutex_unlock(&rt->maps_hold.mu);
}
static void rt_cpm_done_ex(void *ctx, int ok, uint64_t ticket) { (void)ok; (void)ticket; rt_cpm_done_cb(ctx); }

// Hold guest unmaps only with multiple hardware queues and capture disarmed so sending one never needs cap_v2_rwlock.
static int rt_maps_hold_send(void *host, XnMapsHoldItem *it, int proven) {
  XnRuntime *rt = (XnRuntime *)host;
  XnPendingCpm *pend = (XnPendingCpm *)it->ctx;
  if (!execMapAsyncEpoch(rt->exec, it->maps, it->nmaps, it->npages, proven, rt_cpm_done_ex, pend)) {
    rt_cpm_done_cb(pend);
    return 0;
  }
  return 1;
}
static uint32_t rt_maps_hold_page_at(void *self, uint64_t va) { return memGpuPageAt(((XnRuntime *)self)->mem, va); }
static void rt_maps_hold_init(XnRuntime *rt) {
  xnMapsHoldInit(&rt->maps_hold, NULL, rt_maps_hold_send, rt);
  if (rt_refill_on()) { rt->maps_hold.page_at = rt_maps_hold_page_at; rt->maps_hold.page_self = rt; }   // [MAPS_EARLY]
}
// force: 1 sends every held item (unproven unless met: EXEC_MEP_WHY_EXIT); stopping does the same.
static void rt_maps_hold_pump(XnRuntime *rt, int force) {
  if (!rt) return;
  const int stop = force || atomic_load_explicit(&rt->stopping, memory_order_relaxed);
  xnMapsHoldLock(&rt->maps_hold);   // present_count is read under it, as in rt_cpm_done_cb
  (void)xnMapsHoldPumpLocked(&rt->maps_hold, atomic_load_explicit(&rt->present_count, memory_order_relaxed),
                             stop ? EXEC_MEP_WHY_EXIT : -1);
  xnMapsHoldUnlock(&rt->maps_hold);
}
// The exit drain (also the crash path's drain thread): never block on maps_hold.mu for long.
static void rt_maps_hold_exit(XnRuntime *rt) {
  if (!rt) return;
  for (int k = 0; k < 50; k++) {
    if (pthread_mutex_trylock(&rt->maps_hold.mu) == 0) {
      (void)xnMapsHoldPumpLocked(&rt->maps_hold, atomic_load_explicit(&rt->present_count, memory_order_relaxed), EXEC_MEP_WHY_EXIT);
      pthread_mutex_unlock(&rt->maps_hold.mu);
      return;
    }
    struct timespec ts = {0, 1000000};
    nanosleep(&ts, NULL);
  }
  rt_log("[MAPS_EPOCH] exit: hold busy, %u held unmap(s) not flushed", rt->maps_hold.n);
}
// [MAPS_EPOCH], once, next to [MAPS_ORIGIN] (the exec side is the [P2_BUBBLE] maps_epoch_* line).
static void rt_maps_epoch_report(XnRuntime *rt, const char *why) {
  static _Atomic int reported;
  if (!rt || atomic_exchange(&reported, 1)) return;
  if (rt->mem) {   // lists of GPU page edits; the ones in which an address came more than once are handed over as their last words (mem.m lastWords)
    const MemCounts c = memCount(rt->mem);
    rt_log("[MAP_LISTS] %s: lists=%llu calls=%llu most_calls=%llu lists_with_an_address_twice=%llu words_too_many=%llu beside=%llu held=%llu", why ? why : "exit",
           (unsigned long long)c.page_lists, (unsigned long long)c.page_calls, (unsigned long long)c.page_calls_most, (unsigned long long)c.page_lists_twice, (unsigned long long)c.page_twice,
           (unsigned long long)c.page_lists_beside, (unsigned long long)c.page_lists_held);
  }
  XnMapsHold *h = &rt->maps_hold;
  ExecP2Stats ps;
  execP2Stats(rt->exec, &ps);
#define HL(f) (unsigned long long)atomic_load_explicit(&h->f, memory_order_relaxed)
  rt_log("[MAPS_EPOCH] %s: on=1 narrow_on=%d held=%llu proven=%llu unproven=(patience=%llu conflict=%llu exit=%llu full=%llu) "
         "bypass=(off=%llu narrow=%llu cap=%llu shape=%llu mixed=%llu) still_held=%u exec: maps_epoch_narrow=%llu "
         "maps_epoch_proven=%llu hold_ms_max=%.2f", why ? why : "exit", execMapsLiveNarrowOn(rt->exec),
         HL(held_total), HL(sent_proven), HL(sent_unproven[EXEC_MEP_WHY_PATIENCE]), HL(sent_unproven[EXEC_MEP_WHY_CONFLICT]),
         HL(sent_unproven[EXEC_MEP_WHY_EXIT]), HL(sent_unproven[EXEC_MEP_WHY_FULL]), HL(bypass[XN_HOLD_BYPASS_OFF]),
         HL(bypass[XN_HOLD_BYPASS_NARROW]), HL(bypass[XN_HOLD_BYPASS_CAP]), HL(bypass[XN_HOLD_BYPASS_SHAPE]),
         HL(bypass[XN_HOLD_BYPASS_MIXED]), h->n, (unsigned long long)ps.maps_epoch_narrow,
         (unsigned long long)ps.maps_epoch_proven, (double)ps.maps_epoch_hold_ns_max / 1e6);
#undef HL
  static const char *const name[XN_EARLY_N] = {"range_wanted", "page_freed", "only_between"};
  for (int k = 0; h->page_at && k < XN_EARLY_N; k++) {
    const XnMapsHoldEarly s = h->early[k];
#define U(f) (unsigned long long)s.f
    rt_log("[MAPS_EARLY] %s: reqs=%llu hit=%llu hit_pages=%llu along=%llu along_pages=%llu | of along: kept=%llu wanted_later=%llu old=%llu "
           "unfollowed=%llu | saved_reqs=%llu", name[k], U(reqs), U(hit), U(hit_pages), U(along), U(along_pages), U(fate[XN_FATE_KEPT]),
           U(fate[XN_FATE_LATER]), U(fate[XN_FATE_OLD]), U(unfollowed), U(saved));
#undef U
  }
}

// time blocked in one rt_cpm_wait_* call, whatever way it returns.
static inline void rt_stall_cpm_end(uint64_t *t0) { xnStallEnd(XN_ST_CPM, *t0); }
#define RT_STALL_CPM() __attribute__((cleanup(rt_stall_cpm_end), unused)) uint64_t stall_t0 = xnStallT0()

// Under cpm_mu, which it lets go: until a pending page map is done, 20 ms at most.
static void rt_cpm_block(XnRuntime *rt) {
  struct timespec ts = {0, 20000000};
  const uint64_t wt = xnWtOn() ? xnWtBegin(XN_WT_PAGE_MAP, 0) : 0;
  rt->cpm_waiters++;
  const int rc = pthread_cond_timedwait_relative_np(&rt->cpm_cv, &rt->cpm_mu, &ts);
  rt->cpm_waiters--;
  xnWtEnd(wt, XN_WT_PAGE_MAP, 0, &rt->cpm_wk, rc != 0);
}

static void rt_cpm_wait_budget(XnRuntime *rt, uint32_t max_pending) {
  RT_STALL_CPM();
  if (!rt || !max_pending) return;
  if (rt_capture_v2_is_paused(rt)) return;
  pthread_mutex_lock(&rt->cpm_mu);
  uint64_t next_warn = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + 2000000000ull;
  int flushed = 0;
  for (;;) {
    if (rt->cpm_async_pending < max_pending) break;
    if (!flushed) {   // never block on unmaps we hold ourselves
      flushed = 1;
      pthread_mutex_unlock(&rt->cpm_mu);
      (void)xnMapsHoldFlushAll(&rt->maps_hold, EXEC_MEP_WHY_FULL);
      pthread_mutex_lock(&rt->cpm_mu);
      continue;
    }
    int stopping = atomic_load_explicit(&rt->stopping, memory_order_relaxed) ? 1 : 0;
    int dead = (rt->exec && execIsDead(rt->exec)) ? 1 : 0;
    int cap_paused = rt_capture_v2_is_paused(rt) ? 1 : 0;
    if (!gfxFrontAsyncMapShouldWait(rt->cpm_async_pending, max_pending, stopping, dead, cap_paused)) {
      if (!cap_paused) {
        rt_log("[CPM_WAIT_BUDGET ABORT_DEAD] pending=%u limit=%u", rt->cpm_async_pending, max_pending);
      }
      break;
    }
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (now >= next_warn) {
      rt_log("[CPM_WAIT_BUDGET TIMEOUT] pending=%u limit=%u (waiting for MAPS async drain)",
             rt->cpm_async_pending, max_pending);
      next_warn = now + 2000000000ull;
    }
    rt_cpm_block(rt);
  }
  pthread_mutex_unlock(&rt->cpm_mu);
}

// EDIT_RUNS: a page edit on one of the game's own queues holds up only who wants the addresses it edits. 0: everybody between its lowest
// and its highest address, as before. Our own edits (is_async_map) always had the exact rule.
uint32_t g_xn_edit_runs = 1;

// Does [va, hi) have to wait for c? *seen: the strongest XN_EDIT_* so far; a gap in an edit of our own is no concern of either rule.
static int rt_cpm_holds(const XnPendingCpm *c, uint64_t va, uint64_t hi, int exact, int *seen) {
  const int m = xnEditMeets(c->va_min, c->va_max, c->ext_va ? c->ext_va : c->run_va, c->ext_end ? c->ext_end : c->run_end, c->nruns, va, hi);
  if (m > *seen && !(m == XN_EDIT_GAP && c->is_async_map)) *seen = m;
  return xnEditHolds(m, exact || c->is_async_map);
}

static void rt_cpm_wait_va(XnRuntime *rt, uint64_t va, uint64_t bytes) {
  RT_STALL_CPM();
  if (!rt || !bytes) return;
  uint64_t hi = va + bytes;
  xnMapsHoldSeen(&rt->maps_hold, va, hi, 0, 0);
  pthread_mutex_lock(&rt->cpm_mu);
  uint64_t next_warn = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + 2000000000ull;
  int flushed = 0, seen = XN_EDIT_CLEAR;
  uint64_t blocked = 0;   // when the wait began
  const int exact = __atomic_load_n(&g_xn_edit_runs, __ATOMIC_RELAXED) != 0;
  for (;;) {
    int hit = 0, hit_held = 0;
    for (XnPendingCpm *c = rt->cpm_pending; c; c = c->next) {
      if (rt_cpm_holds(c, va, hi, exact, &seen)) { hit = 1; hit_held |= rt_cpm_is_held(c); if (hit_held) break; }
    }
    if (!hit) break;
    if (hit_held && !flushed) {   // the conflict flush (this edit goes behind the held unmap)
      flushed = 1;
      pthread_mutex_unlock(&rt->cpm_mu);
      (void)xnMapsHoldFlushVa(&rt->maps_hold, &va, &hi, 1);
      pthread_mutex_lock(&rt->cpm_mu);
      continue;
    }
    flushed = 0;
    if (atomic_load(&rt->stopping) || (rt->exec && execIsDead(rt->exec))) {
      rt_log("[CPM_WAIT_VA ABORT_DEAD] va=0x%llx bytes=0x%llx", (unsigned long long)va, (unsigned long long)bytes);
      break;
    }
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (now >= next_warn) {
      rt_log("[CPM_WAIT_VA TIMEOUT] va=0x%llx bytes=0x%llx (still waiting for async CPM)", (unsigned long long)va, (unsigned long long)bytes);
      next_warn = now + 2000000000ull;
    }
    if (!blocked) blocked = now;
    rt_cpm_block(rt);
  }
  xnEditDone(&rt->cpm_waited[0], seen, blocked, blocked ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0);
  pthread_mutex_unlock(&rt->cpm_mu);
}

// Wait only for maps that overlap a requested run because maps in the gaps can depend on unrelated work.
static void rt_cpm_wait_runs(XnRuntime *rt, const uint64_t *run_vas, const uint64_t *run_bytes, uint32_t n_runs) {
  RT_STALL_CPM();
  if (!rt || !run_vas || !run_bytes || !n_runs) return;
  for (uint32_t r = 0; r < n_runs; r++) if (run_bytes[r]) xnMapsHoldSeen(&rt->maps_hold, run_vas[r], run_vas[r] + run_bytes[r], 0, 0);
  pthread_mutex_lock(&rt->cpm_mu);
  uint64_t next_warn = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + 2000000000ull;
  int flushed = 0, seen = XN_EDIT_CLEAR;
  uint64_t blocked = 0;   // when the wait began
  const int exact = __atomic_load_n(&g_xn_edit_runs, __ATOMIC_RELAXED) != 0;
  for (;;) {
    uint32_t hit_run = UINT32_MAX;
    int hit_held = 0;
    for (XnPendingCpm *c = rt->cpm_pending; c && !hit_held; c = c->next) {
      for (uint32_t r = 0; r < n_runs; r++) {
        if (run_bytes[r] && rt_cpm_holds(c, run_vas[r], run_vas[r] + run_bytes[r], exact, &seen)) {
          if (hit_run == UINT32_MAX) hit_run = r;
          hit_held = rt_cpm_is_held(c);
          if (seen == XN_EDIT_MEETS) break;   // after a gap (EDIT_RUNS 0) the other runs still say whether the exact rule waits too
        }
      }
    }
    if (hit_run == UINT32_MAX) break;
    if (hit_held && !flushed) {   // the conflict flush (every held unmap overlapping a run)
      flushed = 1;
      pthread_mutex_unlock(&rt->cpm_mu);
      uint64_t lo_stk[64], hi_stk[64];
      uint64_t *lo = n_runs <= 64u ? lo_stk : malloc((size_t)n_runs * sizeof *lo);
      uint64_t *hi = n_runs <= 64u ? hi_stk : malloc((size_t)n_runs * sizeof *hi);
      if (lo && hi) {
        for (uint32_t r = 0; r < n_runs; r++) { lo[r] = run_vas[r]; hi[r] = run_vas[r] + run_bytes[r]; }
        (void)xnMapsHoldFlushVa(&rt->maps_hold, lo, hi, n_runs);
      } else {
        for (uint32_t r = 0; r < n_runs; r++) {
          const uint64_t l = run_vas[r], h_ = run_vas[r] + run_bytes[r];
          (void)xnMapsHoldFlushVa(&rt->maps_hold, &l, &h_, 1);
        }
      }
      if (lo != lo_stk) free(lo);
      if (hi != hi_stk) free(hi);
      pthread_mutex_lock(&rt->cpm_mu);
      continue;
    }
    flushed = 0;
    if (atomic_load(&rt->stopping) || (rt->exec && execIsDead(rt->exec))) {
      rt_log("[CPM_WAIT_VA ABORT_DEAD] runs=%u hit=%u va=0x%llx bytes=0x%llx", n_runs, hit_run,
             (unsigned long long)run_vas[hit_run], (unsigned long long)run_bytes[hit_run]);
      break;
    }
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (now >= next_warn) {
      rt_log("[CPM_WAIT_VA TIMEOUT] runs=%u hit=%u va=0x%llx bytes=0x%llx (still waiting for async CPM)", n_runs,
             hit_run, (unsigned long long)run_vas[hit_run], (unsigned long long)run_bytes[hit_run]);
      next_warn = now + 2000000000ull;
    }
    if (!blocked) blocked = now;
    rt_cpm_block(rt);
  }
  xnEditDone(&rt->cpm_waited[1], seen, blocked, blocked ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0);
  pthread_mutex_unlock(&rt->cpm_mu);
}

// Once a second, from the pool's worker; totals since the start. Not in [STAY 1S], which is left out while the pager waits here.
static void rt_edit_wait_line(XnRuntime *rt) {
  pthread_mutex_lock(&rt->cpm_mu);
  const XnEditWaits va = rt->cpm_waited[0], runs = rt->cpm_waited[1];
  pthread_mutex_unlock(&rt->cpm_mu);
#define W(w) (unsigned long long)w.waits, (double)w.ns / 1e6, (double)w.longest_ns / 1e6, (unsigned long long)w.gap_waits, (double)w.gap_ns / 1e6, (unsigned long long)w.gap_passed
  rt_log("[EDIT_WAIT 1S] f3d=%llu edit_runs=%u va: waits=%llu ms=%.1f longest_ms=%.1f gap_only=%llu gap_ms=%.1f gap_passed=%llu "
         "runs: waits=%llu ms=%.1f longest_ms=%.1f gap_only=%llu gap_ms=%.1f gap_passed=%llu",
         (unsigned long long)xnProf3dFrame(), g_xn_edit_runs, W(va), W(runs));
#undef W
}

static void rt_cpm_wait_pages(XnRuntime *rt, uint32_t first, uint32_t n) {
  RT_STALL_CPM();
  if (!rt || !n) return;
  uint32_t last = first + n - 1u;
  xnMapsHoldSeen(&rt->maps_hold, 0, 0, first, n);
  pthread_mutex_lock(&rt->cpm_mu);
  uint64_t next_warn = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + 2000000000ull;
  int flushed = 0;
  for (;;) {
    int hit = 0, hit_held = 0;
    for (XnPendingCpm *c = rt->cpm_pending; c; c = c->next) {
      if (c->has_pg && first <= c->pg_max && c->pg_min <= last) { hit = 1; hit_held |= rt_cpm_is_held(c); if (hit_held) break; }
    }
    if (!hit) break;
    if (hit_held && !flushed) {   // a free of a page a held unmap still shows: send it, then reclaim
      flushed = 1;
      pthread_mutex_unlock(&rt->cpm_mu);
      (void)xnMapsHoldFlushPages(&rt->maps_hold, first, n);
      pthread_mutex_lock(&rt->cpm_mu);
      continue;
    }
    flushed = 0;
    if (atomic_load(&rt->stopping) || (rt->exec && execIsDead(rt->exec))) {
      rt_log("[CPM_WAIT_PG ABORT_DEAD] first=%u n=%u", first, n);
      break;
    }
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (now >= next_warn) {
      rt_log("[CPM_WAIT_PG TIMEOUT] first=%u n=%u (still waiting for async CPM)", first, n);
      next_warn = now + 2000000000ull;
    }
    rt_cpm_block(rt);
  }
  pthread_mutex_unlock(&rt->cpm_mu);
}

// note counts the original request and hold_ok allows a pure unmap to wait.
static int rt_gpu_map_async_maps_ex(XnRuntime *rt, const ExecMap *maps, uint32_t nmaps, const uint32_t *pages,
                                    uint32_t npages, int note, int hold_ok) {
  if (!rt || !rt->exec || !nmaps || !npages) return 0;
  if (note) rt_maps_origin_note(rt, maps, nmaps, pages);
  rt_maps_hold_pump(rt, 0);   // a pump point
  XnPendingCpm *pend = calloc(1, sizeof *pend);
  if (!pend) return -1;
  uint64_t vmin = UINT64_MAX, vmax = 0;
  uint32_t pmin = UINT32_MAX, pmax = 0;
  uint8_t has_pg = 0;
  if (nmaps > 4u) {
    pend->ext_va = malloc((size_t)nmaps * sizeof(uint64_t));
    pend->ext_end = malloc((size_t)nmaps * sizeof(uint64_t));
    if (!pend->ext_va || !pend->ext_end) { free(pend->ext_va); free(pend->ext_end); free(pend); return -1; }
  }
  uint64_t *rva = pend->ext_va ? pend->ext_va : pend->run_va;
  uint64_t *rend = pend->ext_end ? pend->ext_end : pend->run_end;
  for (uint32_t i = 0; i < nmaps; i++) {
    uint64_t s = maps[i].va, e = s + (uint64_t)maps[i].pages * MEM_PAGE;
    rva[i] = s; rend[i] = e;
    if (s < vmin) vmin = s;
    if (e > vmax) vmax = e;
    for (uint32_t p = 0; p < maps[i].pages; p++) {
      uint32_t cur = memGpuPageAt(rt->mem, s + (uint64_t)p * MEM_PAGE);
      if (cur != MEM_NONE) {
        if (cur < pmin) pmin = cur;
        if (cur > pmax) pmax = cur;
        has_pg = 1;
      }
    }
  }
  if (pages) {
    for (uint32_t i = 0; i < npages; i++) {
      if (pages[i] != MEM_NONE) {
        if (pages[i] < pmin) pmin = pages[i];
        if (pages[i] > pmax) pmax = pages[i];
        has_pg = 1;
      }
    }
  }
  pend->rt = rt; pend->va_min = vmin; pend->va_max = vmax;
  pend->pg_min = pmin; pend->pg_max = pmax; pend->has_pg = has_pg;
  pend->is_async_map = 1u; pend->nruns = nmaps;
  // hold a pure unmap until its causal epoch is met (rt_maps_hold_*). pend stays on cpm_pending meanwhile.
  int hold = 0;
  if (hold_ok) {
    if (!xnMapsHoldPureUnmap(pages, npages)) xnMapsHoldBypass(&rt->maps_hold, XN_HOLD_BYPASS_SHAPE);
    else if (xnMapsHoldGate(&rt->maps_hold, 1, rt->capture_v2_frame != 0ull) < 0) hold = 1;
  }
  if (hold && xnMapsHoldItemInit(&pend->hold, maps, nmaps, npages, pend)) {
    pend->holding = 1;
    pend->hold.pg_min = pmin; pend->hold.pg_max = pmax; pend->hold.has_pg = has_pg;
    xnMapsHoldLock(&rt->maps_hold);
    pthread_mutex_lock(&rt->cpm_mu);
    pend->next = rt->cpm_pending;
    rt->cpm_pending = pend;
    rt->cpm_async_pending++;
    pthread_mutex_unlock(&rt->cpm_mu);
    const int held = xnMapsHoldAppendLocked(&rt->maps_hold, &pend->hold, atomic_load_explicit(&rt->present_count, memory_order_relaxed));
    xnMapsHoldUnlock(&rt->maps_hold);
    if (held) {
      rt_maps_hold_pump(rt, 0);   // an idle exec: met at once (sent proven now)
      return 0;
    }
    xnMapsHoldNoteFull(&rt->maps_hold);   // 64 held: sent now, unproven (the all-HW drain)
    if (!execMapAsyncEpoch(rt->exec, maps, nmaps, npages, 0, rt_cpm_done_ex, pend)) {
      rt_cpm_done_cb(pend);
      return -1;
    }
    return 0;
  }
  pthread_mutex_lock(&rt->cpm_mu);
  pend->next = rt->cpm_pending;
  rt->cpm_pending = pend;
  rt->cpm_async_pending++;
  pthread_mutex_unlock(&rt->cpm_mu);
  if (!execMapAsync(rt->exec, maps, nmaps, pages, npages, rt_cpm_done_cb, pend)) {
    rt_cpm_done_cb(pend);
    return -1;
  }
  return 0;
}
static int rt_gpu_map_async_maps(XnRuntime *rt, const ExecMap *maps, uint32_t nmaps, const uint32_t *pages, uint32_t npages) {
  return rt_gpu_map_async_maps_ex(rt, maps, nmaps, pages, npages, 1, 1);
}
// Coalesce a scatter's adjacent VAs into runs (first_page: the index into the scatter's page list).
static ExecMap *rt_scatter_runs(const uint64_t *vas, uint32_t n, uint32_t *nruns_out) {
  uint32_t nruns = 0;
  for (uint32_t i = 0; i < n; i = xnEditRunEnd(vas, n, MEM_PAGE, i)) nruns++;
  ExecMap *maps = malloc((size_t)(nruns ? nruns : 1u) * sizeof(ExecMap));
  if (!maps) return NULL;
  uint32_t r = 0;
  for (uint32_t i = 0; i < n;) {
    uint32_t j = xnEditRunEnd(vas, n, MEM_PAGE, i);
    maps[r++] = (ExecMap){.va = vas[i], .first_page = i, .pages = j - i};
    i = j;
  }
  *nruns_out = nruns;
  return maps;
}
static int rt_u64_cmp(const void *a, const void *b) {
  const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
  return x < y ? -1 : x > y;
}
// a mixed scatter (nun unmap entries, n - nun map entries). Its unmap entries go to their own (holdable)
// request only when no unmap VA is also a map VA of the same scatter; else nothing is split (0) and nothing is held, so
// no VA's edits are ever reordered. 1: split and submitted (*rc: the result); -1: out of memory (not split).
static int rt_gpu_map_scatter_split(XnRuntime *rt, const uint64_t *vas, const uint32_t *pages, uint32_t n, uint32_t nun, int *rc) {
  const uint32_t nm = n - nun;
  uint64_t *vm = malloc((size_t)nm * sizeof *vm), *vu = malloc((size_t)nun * sizeof *vu), *sorted = malloc((size_t)nm * sizeof *sorted);
  uint32_t *pm = malloc((size_t)nm * sizeof *pm);
  int out = -1;
  if (vm && vu && sorted && pm) {
    uint32_t a = 0, b = 0;
    for (uint32_t i = 0; i < n; i++) {
      if (pages[i] == MEM_NONE) vu[b++] = vas[i];
      else { vm[a] = vas[i]; pm[a] = pages[i]; sorted[a] = vas[i]; a++; }
    }
    qsort(sorted, nm, sizeof *sorted, rt_u64_cmp);
    out = 1;
    for (uint32_t i = 0; i < nun && out; i++)
      if (bsearch(&vu[i], sorted, nm, sizeof *sorted, rt_u64_cmp)) out = 0;
    if (out) {
      uint32_t nrm = 0, nru = 0;
      ExecMap *mm = rt_scatter_runs(vm, nm, &nrm), *mu = rt_scatter_runs(vu, nun, &nru);
      if (mm && mu) {
        const int r1 = rt_gpu_map_async_maps_ex(rt, mm, nrm, pm, nm, 0, 0);
        const int r2 = rt_gpu_map_async_maps_ex(rt, mu, nru, NULL, nun, 0, 1);
        *rc = (r1 != 0 || r2 != 0) ? -1 : 0;
      } else {
        out = -1;
      }
      free(mm); free(mu);
    }
  }
  free(vm); free(vu); free(sorted); free(pm);
  return out;
}

static int rt_gpu_map_range_async(XnRuntime *rt, uint64_t va, const uint32_t *pages, uint32_t n) {
  if (!rt || !rt->exec || !n) return 0;
  uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  ExecMap m = {.va = va, .first_page = 0, .pages = n};
  int rc = rt_gpu_map_async_maps(rt, &m, 1, pages, n);
  uint64_t dt = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0;
  atomic_fetch_add_explicit(&g_gpu_map_calls, 1, memory_order_relaxed);
  atomic_fetch_add_explicit(&g_gpu_map_ns, dt, memory_order_relaxed);
  return rc;
}

static int rt_gpu_map_scatter_async(XnRuntime *rt, const uint64_t *vas, const uint32_t *pages, uint32_t n) {
  if (!rt || !rt->exec || !n) return 0;
  uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  uint32_t nruns = 0;
  ExecMap *maps = rt_scatter_runs(vas, n, &nruns);
  if (!maps) return -1;
  int rc = 0, split = 0;
  if (pages) {   // a mixed scatter
    uint32_t nun = 0;
    for (uint32_t i = 0; i < n; i++) nun += pages[i] == MEM_NONE;
    if (nun && nun < n) {
      rt_maps_origin_note(rt, maps, nruns, pages);   // the request as the guest made it
      split = rt_gpu_map_scatter_split(rt, vas, pages, n, nun, &rc);
      if (split == 0) xnMapsHoldBypass(&rt->maps_hold, XN_HOLD_BYPASS_MIXED);
      if (split <= 0) rc = rt_gpu_map_async_maps_ex(rt, maps, nruns, pages, n, 0, 1);
      split = 1;
    }
  }
  if (!split) rc = rt_gpu_map_async_maps(rt, maps, nruns, pages, n);
  free(maps);
  uint64_t dt = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0;
  atomic_fetch_add_explicit(&g_gpu_map_calls, 1, memory_order_relaxed);
  atomic_fetch_add_explicit(&g_gpu_map_ns, dt, memory_order_relaxed);
  return rc;
}

static int rt_phys_pages(void *ctx, uint32_t n, uint32_t align, uint32_t *first) {
  XnRuntime *rt = (XnRuntime *)ctx;
  return (int)memPages(rt->mem, n, align, first);
}
static int rt_phys_free(void *ctx, uint32_t first, uint32_t n) {
  XnRuntime *rt = (XnRuntime *)ctx;
  rt_cpm_wait_pages(rt, first, n);
  int cap_h = rt_cap_v2_submit_enter(rt);
  int rc = (int)memFree(rt->mem, first, n);
  rt_cap_v2_submit_leave(rt, cap_h);
  return rc;
}
extern void     xn_ra_desc_census_begin(const XnRa *ra);
extern void     xn_ra_desc_census_end(const XnRa *ra);
extern uint32_t gfxDeviceReclaimStaleViewRows(void *device, uint64_t now_frame,
                                              uint32_t min_stale_frames, uint32_t min_missed_censuses,
                                              uint32_t max_drop, int allow_general,
                                              uint32_t *out_superseded, uint32_t *out_general);

// Evict a read-only placed texture outside cap_v2_rwlock only after its last backing page is unmapped.
static void rt_placed_evict_unmapped_range(XnRuntime *rt, uint64_t va, uint64_t bytes) {
  XnRa *ra = (rt && rt->inner_gfx_dev && bytes) ? gfxDeviceRa(rt->inner_gfx_dev) : NULL;
  if (!ra) return;
  uint64_t ptr_stk[64];
  XnRaPtrList list = {0};
  if (xn_ra_placed_evict_unmapped_range(ra, va, bytes, ptr_stk, 64u, &list) != XN_RA_OK) return;
  for (uint32_t i = 0; i < list.count; i++) {
    GfxXsResource *r = (GfxXsResource *)(uintptr_t)list.ptrs[i];
    if (r) r->v->Release(r);
  }
  xn_ra_ptr_list_free(&list);
}

static int rt_phys_map(void *ctx, uint64_t va, const uint32_t *pages, uint32_t n, uint32_t rights) {
  XnRuntime *rt = (XnRuntime *)ctx;
  RT_MAPS_ORIGIN_SCOPE(MO_MAP);
  if (n) {
    rt_cpm_wait_budget(rt, GFX_FRONT_ASYNC_MAP_MAX_PENDING);
    rt_cpm_wait_va(rt, va, (uint64_t)n * MEM_PAGE);
  }
  int cap_h = rt_cap_v2_submit_enter(rt);
  int rc = (int)memMap(rt->mem, va, pages, n, rights | MEM_GPU_RW);
  if (rc == 0 && !rt_pool_view_mapped(rt, va, pages, n) && rt_gpu_map_range_async(rt, va, pages, n) != 0) rc = -1;
  rt_cap_v2_submit_leave(rt, cap_h);
  if (rc == 0 && n > 0) {
    if (!pages) {
      rt_placed_evict_unmapped_range(rt, va, (uint64_t)n * MEM_PAGE);
    } else {
      for (uint32_t i = 0; i < n;) {
        if (pages[i] != MEM_NONE) { i++; continue; }
        uint32_t j = i + 1;
        while (j < n && pages[j] == MEM_NONE) j++;
        rt_placed_evict_unmapped_range(rt, va + (uint64_t)i * MEM_PAGE, (uint64_t)(j - i) * MEM_PAGE);
        i = j;
      }
    }
  }
  return rc;
}
// a title-queue (or synchronous) page-mapping edit has no rt_cpm_wait_*: send the held unmaps of its VAs
// first, so exec orders it behind them as it did without the hold.
static void rt_maps_hold_flush_scatter(XnRuntime *rt, const uint64_t *vas, uint32_t n) {
  if (!xnMapsHoldCount(&rt->maps_hold) && !rt->maps_hold.nrest) return;
  for (uint32_t i = 0; i < n;) {
    uint32_t j = xnEditRunEnd(vas, n, MEM_PAGE, i);
    const uint64_t lo = vas[i], hi = vas[j - 1] + MEM_PAGE;
    xnMapsHoldSeen(&rt->maps_hold, lo, hi, 0, 0);
    (void)xnMapsHoldFlushVa(&rt->maps_hold, &lo, &hi, 1);
    i = j;
  }
}
static int rt_gpu_map_queue_scatter(XnRuntime *rt, void *inner_queue, const uint64_t *vas, const uint32_t *pages, uint32_t n) {
  if (!rt || !rt->exec || !n) return 0;
  rt_maps_hold_flush_scatter(rt, vas, n);
  if (!inner_queue) {
    RT_MAPS_ORIGIN_SCOPE(MO_CPMSYNC);   // the NULL-queue (synchronous) branch
    return rt_gpu_map_scatter(rt, vas, pages, n);
  }
  if (rt_refill_on()) atomic_fetch_add_explicit(&g_refill_title_queue, n, memory_order_relaxed);
  uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  uint32_t nruns = 0;
  for (uint32_t i = 0; i < n; i = xnEditRunEnd(vas, n, MEM_PAGE, i)) nruns++;
  ExecMap *maps = malloc((size_t)nruns * sizeof(ExecMap));
  XnPendingCpm *pend = calloc(1, sizeof *pend);
  if (!maps || !pend) { free(maps); free(pend); return -1; }
  // The exact runs, or everything between the lowest and the highest address counts as being edited (rt_cpm_holds).
  if (nruns > 4u) {
    pend->ext_va = malloc((size_t)nruns * sizeof(uint64_t));
    pend->ext_end = malloc((size_t)nruns * sizeof(uint64_t));
  }
  if (nruns <= 4u || (pend->ext_va && pend->ext_end))
    pend->nruns = xnEditRuns(vas, n, MEM_PAGE, pend->ext_va ? pend->ext_va : pend->run_va, pend->ext_end ? pend->ext_end : pend->run_end);
  uint64_t vmin = UINT64_MAX, vmax = 0;
  uint32_t pmin = UINT32_MAX, pmax = 0;
  uint8_t has_pg = 0;
  uint32_t r = 0;
  for (uint32_t i = 0; i < n;) {
    uint32_t j = xnEditRunEnd(vas, n, MEM_PAGE, i);
    maps[r++] = (ExecMap){.va = vas[i], .first_page = i, .pages = j - i};
    if (vas[i] < vmin) vmin = vas[i];
    uint64_t vend = vas[i] + (uint64_t)(j - i) * MEM_PAGE;
    if (vend > vmax) vmax = vend;
    i = j;
  }
  for (uint32_t i = 0; i < n; i++) {
    uint32_t cur = memGpuPageAt(rt->mem, vas[i]);
    if (cur != MEM_NONE) {
      if (cur < pmin) pmin = cur;
      if (cur > pmax) pmax = cur;
      has_pg = 1;
    }
  }
  if (pages) {
    for (uint32_t i = 0; i < n; i++) {
      if (pages[i] != MEM_NONE) {
        if (pages[i] < pmin) pmin = pages[i];
        if (pages[i] > pmax) pmax = pages[i];
        has_pg = 1;
      }
    }
  }
  pend->rt = rt; pend->va_min = vmin; pend->va_max = vmax;
  pend->pg_min = pmin; pend->pg_max = pmax; pend->has_pg = has_pg;
  pthread_mutex_lock(&rt->cpm_mu);
  pend->next = rt->cpm_pending;
  rt->cpm_pending = pend;
  pthread_mutex_unlock(&rt->cpm_mu);
  HRESULT hr = gfxQueueMapPages(inner_queue, maps, nruns, pages, n, rt_cpm_done_cb, pend);
  free(maps);
  uint64_t dt = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0;
  atomic_fetch_add_explicit(&g_gpu_map_calls, 1, memory_order_relaxed);
  atomic_fetch_add_explicit(&g_gpu_map_ns, dt, memory_order_relaxed);
  return XN_SUCCEEDED(hr) ? 0 : -1;
}
static int rt_gpu_map_scatter(XnRuntime *rt, const uint64_t *vas, const uint32_t *pages, uint32_t n) {
  if (!rt || !rt->exec || !n) return 0;
  uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  uint32_t nruns = 0;
  ExecMap *maps = rt_scatter_runs(vas, n, &nruns);
  if (!maps) return -1;
  rt_maps_origin_note(rt, maps, nruns, pages);
  int ok = execMapSync(rt->exec, maps, nruns, pages, n);
  free(maps);
  uint64_t dt = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0;
  atomic_fetch_add_explicit(&g_gpu_map_calls, 1, memory_order_relaxed);
  atomic_fetch_add_explicit(&g_gpu_map_ns, dt, memory_order_relaxed);
  if (dt >= 15000000ull && atomic_load_explicit(&rt->present_count, memory_order_relaxed) >= 1000) {
    static _Atomic uint32_t slog = 0;
    if (atomic_fetch_add(&slog, 1) < 20)
      rt_log("[MAP_SLOW] scatter n=%u runs=%u unmap=%d ms=%.1f va0=0x%llx", n, nruns, (!pages || pages[0] == MEM_NONE), (double)dt / 1e6, (unsigned long long)vas[0]);
  }
  return ok ? 0 : -1;
}

static int rt_phys_scatter(void *ctx, const uint64_t *vas, const uint32_t *pages, uint32_t n, uint32_t rights) {
  XnRuntime *rt = (XnRuntime *)ctx;
  if (!n) return 0;
  RT_MAPS_ORIGIN_SCOPE(MO_SCATTER);
  // coalesce adjacent pages into exact runs (as rt_gpu_map_scatter does) and wait only on
  // those, not on the [min, max) hull. Stack buffer for typical scatters, heap for large ones; if the
  // heap allocation fails, fall back to one run per page (still exact, just slower to test).
  enum { SCATTER_RUNS_STACK = 64 };
  uint64_t rva_stack[SCATTER_RUNS_STACK], rlen_stack[SCATTER_RUNS_STACK];
  uint64_t *rva = rva_stack, *rlen = rlen_stack;
  uint32_t nruns = 0;
  for (uint32_t i = 0; i < n; i = xnEditRunEnd(vas, n, MEM_PAGE, i)) nruns++;
  if (nruns > SCATTER_RUNS_STACK) {
    rva = malloc((size_t)nruns * sizeof *rva);
    rlen = malloc((size_t)nruns * sizeof *rlen);
    if (!rva || !rlen) {
      free(rva);
      free(rlen);
      rva = rlen = NULL;
    }
  }
  rt_cpm_wait_budget(rt, GFX_FRONT_ASYNC_MAP_MAX_PENDING);
  if (rva) {
    uint32_t r = 0;
    for (uint32_t i = 0; i < n;) {
      uint32_t j = xnEditRunEnd(vas, n, MEM_PAGE, i);
      rva[r] = vas[i];
      rlen[r] = (uint64_t)(j - i) * MEM_PAGE;
      r++;
      i = j;
    }
    rt_cpm_wait_runs(rt, rva, rlen, nruns);
    if (rva != rva_stack) {
      free(rva);
      free(rlen);
    }
  } else {
    for (uint32_t i = 0; i < n; i++) rt_cpm_wait_va(rt, vas[i], MEM_PAGE);
  }
  int cap_h = rt_cap_v2_submit_enter(rt);
  int rc = (int)memScatter(rt->mem, vas, pages, n, rights | MEM_GPU_RW);
  if (rc == 0 && rt_gpu_map_scatter_async(rt, vas, pages, n) != 0) rc = -1;
  rt_cap_v2_submit_leave(rt, cap_h);
  if (rc == 0 && n > 0) {
    if (!pages) {
      for (uint32_t i = 0; i < n;) {
        uint32_t j = xnEditRunEnd(vas, n, MEM_PAGE, i);
        rt_placed_evict_unmapped_range(rt, vas[i], (uint64_t)(j - i) * MEM_PAGE);
        i = j;
      }
    } else {
      for (uint32_t i = 0; i < n;) {
        if (pages[i] != MEM_NONE || memPageAt(rt->mem, vas[i]) != MEM_NONE) { i++; continue; }
        uint32_t j = i + 1;
        while (j < n && pages[j] == MEM_NONE && vas[j] == vas[j - 1] + MEM_PAGE &&
               memPageAt(rt->mem, vas[j]) == MEM_NONE) j++;
        rt_placed_evict_unmapped_range(rt, vas[i], (uint64_t)(j - i) * MEM_PAGE);
        i = j;
      }
    }
  }
  return rc;
}
static uint32_t rt_phys_page_at(void *ctx, uint64_t va) {
  return memPageAt(((XnRuntime *)ctx)->mem, va);
}

// Demote idle pages periodically while Metal memory use is high.
enum { DECOUPLE_BATCH = 1024, DECOUPLE_CADENCE = 30 };   // pages a step, presents between two steps
static void rt_mem_decouple_step(XnRuntime *rt, uint64_t cur_pres) {
  if (!rt || !rt->mem || !memDecoupleEnabled(rt->mem)) return;
  static int inited = 0;
  static uint64_t gate_start_bytes = 0ull;
  static uint64_t gate_stop_bytes = 0ull;
  static int gate_armed = 0;
  static int has_stepped = 0;
  static uint64_t last_step_pres = 0ull;
  if (!inited) {
    inited = 1;
    const uint64_t rec_ws = rt->mtl_dev ? (uint64_t)[rt->mtl_dev recommendedMaxWorkingSetSize] : 0ull;
    const double gib = 1073741824.0;
    double start_gb = 0.0, stop_gb = 0.0;
    if (rec_ws >= (32ull << 30)) {
      start_gb = 21.5;
      stop_gb = 19.5;
    } else if (rec_ws > 0ull) {
      start_gb = ((double)rec_ws / gib) * 0.625;
      stop_gb = start_gb > 1.5 ? (start_gb - 1.5) : 0.0;
    }
    if (start_gb <= 0.0) {
      gate_start_bytes = 0ull;
      gate_stop_bytes = 0ull;
    } else {
      if (stop_gb > start_gb) stop_gb = start_gb;
      gate_start_bytes = (uint64_t)(start_gb * gib);
      gate_stop_bytes = (uint64_t)(stop_gb * gib);
    }
  }
  const uint64_t mtl_alloc = rt->mtl_dev ? (uint64_t)[rt->mtl_dev currentAllocatedSize] : 0ull;
  const int vm_p = atomic_load_explicit(&g_last_vm_pressure, memory_order_relaxed);
  if (gate_start_bytes == 0ull) {
    if (!gate_armed) {
      gate_armed = 1;
      rt_log("[MEM_DECOUPLE] pressure gate ARMED mtl=%.2fGB (start=0.00GB forced)",
             (double)mtl_alloc / 1073741824.0);
    }
  } else {
    if (!gate_armed && (mtl_alloc >= gate_start_bytes || vm_p >= RT_VM_PRESSURE_CRITICAL)) {
      gate_armed = 1;
      rt_log("[MEM_DECOUPLE] pressure gate ARMED mtl=%.2fGB (start=%.2fGB stop=%.2fGB vm_p=%d)",
             (double)mtl_alloc / 1073741824.0, (double)gate_start_bytes / 1073741824.0,
             (double)gate_stop_bytes / 1073741824.0, vm_p);
    } else if (gate_armed && mtl_alloc < gate_stop_bytes && vm_p < RT_VM_PRESSURE_CRITICAL) {
      gate_armed = 0;
      rt_log("[MEM_DECOUPLE] pressure gate DISARMED mtl=%.2fGB (start=%.2fGB stop=%.2fGB vm_p=%d)",
             (double)mtl_alloc / 1073741824.0, (double)gate_start_bytes / 1073741824.0,
             (double)gate_stop_bytes / 1073741824.0, vm_p);
    }
  }
  if (!gate_armed) return;
  if (has_stepped && cur_pres >= last_step_pres && (cur_pres - last_step_pres) < DECOUPLE_CADENCE) return;
  has_stepped = 1;
  last_step_pres = cur_pres;
  // Double the batch under pressure to keep up with streaming while driving.
  const uint32_t eff_batch = mtl_alloc >= (24ull << 30) ? 2 * DECOUPLE_BATCH : DECOUPLE_BATCH;
  (void)memDemoteIdlePages(rt->mem, eff_batch);
}

// Keeps the descriptor table (262,144 view rows) from filling up. From 180,000 live rows on, an exact census of every
// descriptor heap marks the rows still in use, and rows that several censuses missed are dropped: first the superseded
// ones of textures with more than one row; from 220,000 on any untouched row that is not a UAV.
static void rt_view_rows_step(XnRuntime *rt, uint64_t cur_pres) {
  rt_mem_decouple_step(rt, cur_pres);
  XnRa *ra = rt->inner_gfx_dev ? gfxDeviceRa(rt->inner_gfx_dev) : NULL;
  if (!ra) return;
  xn_ra_note_frame(ra, cur_pres);
  // Slots' own rows (XN_TEXMEM_OWN_ROWS) have an eighth of the table: from half of that on, a census every 30 frames. Also later on, once some were
  // taken back: it finds the slots into which the game wrote such a row again.
  static uint64_t own_at;
  static int own_taken;
  const int own = (own_taken || xn_ra_own_row_count(ra) > GFX_OWN_ROWS_KEPT) && (cur_pres < own_at || cur_pres - own_at >= 30u);
  if (!own && xn_ra_live_row_count(ra) < 180000u) return;
  if (own) own_at = cur_pres;
  uint32_t scanned = 0;
  int exact = 0;
  xn_ra_desc_census_begin(ra);
  (void)gfxDeviceTouchLiveDescRows(rt->inner_gfx_dev, &scanned, &exact);
  xn_ra_desc_census_end(ra);
  if (!exact) return;
  (void)xn_ra_note_exact_census(ra, cur_pres);
  atomic_store_explicit(&g_exact_census_pres, cur_pres, memory_order_relaxed);
  if (own && gfxOwnRowReclaim(rt->inner_gfx_dev, cur_pres, GFX_OWN_ROWS_KEPT)) own_taken = 1;
  if (xn_ra_live_row_count(ra) < 180000u) return;
  uint32_t sup = 0, gen = 0;
  // Superseded views: 120 frames, 4 missed exact censuses, at most 2048.
  (void)gfxDeviceReclaimStaleViewRows(rt->inner_gfx_dev, cur_pres, 120u, 4u, 2048u, 0, &sup, &gen);
  if (xn_ra_live_row_count(ra) >= 220000u && sup < 2048u) {
    // Any untouched row but UAVs: 300 frames, 8 missed exact censuses, at most 2048 in all.
    uint32_t sup2 = 0, gen2 = 0;
    (void)gfxDeviceReclaimStaleViewRows(rt->inner_gfx_dev, cur_pres, 300u, 8u, 2048u - sup, 1, &sup2, &gen2);
    sup += sup2;
    gen += gen2;
  }
  if (sup + gen > 0u)
    rt_log("[VIEW_ROW_RECLAIM f=%llu] sup=%u gen=%u live=%u/262144", (unsigned long long)cur_pres, sup, gen,
           xn_ra_live_row_count(ra));
}
// The step runs on a serial background queue, at most one in flight; a present that finds one running skips its turn.
// Priority: below the guest and
// present threads but able to run on a P core, because the census and the reclaim hold the lock guest binding threads take.
static dispatch_queue_t g_view_rows_q;
static _Atomic int g_view_rows_busy;
static void rt_view_rows_kick(XnRuntime *rt, uint64_t cur_pres) {
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    g_view_rows_q = dispatch_queue_create("xnative.view_rows",
        dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, -8));
  });
  if (atomic_exchange_explicit(&g_view_rows_busy, 1, memory_order_acq_rel)) return;
  dispatch_async(g_view_rows_q, ^{
    rt_view_rows_step(rt, cur_pres);
    atomic_store_explicit(&g_view_rows_busy, 0, memory_order_release);
  });
}
// Waits for a step in flight (guest-exit teardown, before the placed map is drained). Never on the queue.
static void rt_view_rows_quiesce(void) {
  if (g_view_rows_q) dispatch_sync(g_view_rows_q, ^{});
}
static void rt_placed_evict_range(XnRuntime *rt, uint64_t va, uint64_t bytes) {
  XnRa *ra = (rt && rt->inner_gfx_dev && bytes) ? gfxDeviceRa(rt->inner_gfx_dev) : NULL;
  if (!ra) return;
  uint64_t ptr_stk[64];
  XnRaPtrList list = {0};
  if (xn_ra_placed_evict_range(ra, va, bytes, ptr_stk, 64u, &list) != XN_RA_OK) return;
  for (uint32_t i = 0; i < list.count; i++) {
    GfxXsResource *r = (GfxXsResource *)(uintptr_t)list.ptrs[i];
    if (r) r->v->Release(r);
  }
  xn_ra_ptr_list_free(&list);
}

static int rt_phys_decommit(void *ctx, uint64_t va, uint64_t n) {
  XnRuntime *rt = (XnRuntime *)ctx;
  RT_MAPS_ORIGIN_SCOPE(MO_DECOMMIT);
  rt_cpm_wait_va(rt, va, n);
  int cap_h = rt_cap_v2_submit_enter(rt);
  rt_placed_evict_range(rt, va, n);
  rt_gpu_unmap_if_mapped(rt, va, n);
  int rc = (int)memDecommit(rt->mem, va, n);
  rt_cap_v2_submit_leave(rt, cap_h);
  return rc;
}

static int rt_mem_reserve(void *ctx, uint64_t va, uint64_t n, uint64_t align, uint64_t lo, uint64_t hi, uint64_t *out) {
  return (int)memReserve(((XnRuntime *)ctx)->mem, va, n, align, lo, hi, out);
}
static int rt_mem_release(void *ctx, uint64_t va, uint64_t n) {
  XnRuntime *rt = (XnRuntime *)ctx;
  RT_MAPS_ORIGIN_SCOPE(MO_RELEASE);
  rt_cpm_wait_va(rt, va, n);
  int cap_h = rt_cap_v2_submit_enter(rt);
  if (rt->exec) execInvalidateRt(rt->exec, va, n);
  rt_placed_evict_range(rt, va, n);
  rt_gpu_unmap_if_mapped(rt, va, n);
  int rc = (int)memRelease(rt->mem, va, n);
  rt_cap_v2_submit_leave(rt, cap_h);
  return rc;
}
static int rt_mem_commit(void *ctx, uint64_t va, uint64_t n, uint32_t rights) {
  XnRuntime *rt = (XnRuntime *)ctx;
  RT_MAPS_ORIGIN_SCOPE(MO_COMMIT);
  uint32_t r = rights & 15u;
  const int os_gpu = (rights & OS_GPU) != 0;
  int want_gpu = ((va % MEM_PAGE) == 0 && (n % MEM_PAGE) == 0 && !(rights & OS_GUARD) && !(rights & OS_X));
  if (want_gpu) {
    rt_cpm_wait_budget(rt, GFX_FRONT_ASYNC_MAP_MAX_PENDING);
    rt_cpm_wait_va(rt, va, n);
    int cap_h = rt_cap_v2_submit_enter(rt);
    int rc = (int)memCommit(rt->mem, va, n, r | MEM_GPU_RW, 1);
    if (rc == 0) {
      uint32_t np = (uint32_t)(n / MEM_PAGE);
      uint32_t *pgs = malloc((size_t)np * sizeof(uint32_t));
      if (pgs) {
        int need_map = 0;
        for (uint32_t i = 0; i < np; i++) {
          uint64_t pva = va + (uint64_t)i * MEM_PAGE;
          pgs[i] = memPageAt(rt->mem, pva);
          if (memGpuPageAt(rt->mem, pva) != pgs[i]) need_map = 1;
        }
        if (need_map) (void)rt_gpu_map_range_async(rt, va, pgs, np);
        free(pgs);
      }
      rt_cap_v2_submit_leave(rt, cap_h);
      atomic_fetch_add_explicit(&g_commit_osgpu_bytes[os_gpu], n, memory_order_relaxed);
      atomic_fetch_add_explicit(&g_commit_osgpu_calls[os_gpu], 1, memory_order_relaxed);
      if (!os_gpu) atomic_fetch_add_explicit(&g_commit_non_gpu_mapped, n, memory_order_relaxed);
      return 0;
    }
    rt_cap_v2_submit_leave(rt, cap_h);
    // Fall back to host-only if granule was already committed host-only.
  }
  uint64_t hon = atomic_fetch_add_explicit(&rt->stat_host_only_commits, 1, memory_order_relaxed);
  int cap_h = rt_cap_v2_submit_enter(rt);
  int rc = (int)memCommit(rt->mem, va, n, r, 0);
  rt_cap_v2_submit_leave(rt, cap_h);
  if (rc == 0) {
    atomic_fetch_add_explicit(&g_commit_osgpu_bytes[os_gpu], n, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_commit_osgpu_calls[os_gpu], 1, memory_order_relaxed);
    if (os_gpu) atomic_fetch_add_explicit(&g_commit_gpu_host_only, n, memory_order_relaxed);
  }
  if (hon < 32 && !(rights & OS_GUARD) && !(rights & OS_X)) {
    rt_log("[HOST_ONLY_COMMIT #%llu] va=0x%llx n=0x%llx rights=0x%x want_gpu=%d rc=%d",
           (unsigned long long)hon, (unsigned long long)va, (unsigned long long)n, rights, want_gpu, rc);
  }
  return rc;
}
static int rt_mem_protect(void *ctx, uint64_t va, uint64_t n, uint32_t rights, uint32_t *old) {
  return (int)memProtect(((XnRuntime *)ctx)->mem, va, n, rights, old);
}
static void *rt_mem_begin(void *ctx, uint64_t va, uint64_t n, uint32_t access, uint64_t *bad) {
  return memHostBegin(((XnRuntime *)ctx)->mem, va, n, access, bad);
}
static void rt_mem_end(void *ctx, uint64_t va, uint64_t n) {
  memHostEnd(((XnRuntime *)ctx)->mem, va, n);
}
static void rt_mem_query(void *ctx, uint64_t va, OsMemInfo *i) {
  MemInfo x; memQuery(((XnRuntime *)ctx)->mem, va, &x);
  *i = (OsMemInfo){x.base, x.bytes, x.rights, x.state};
}
static int rt_mem_read(void *ctx, uint64_t va, void *dst, uint64_t n, uint64_t *bad) {
  return memHostRead(((XnRuntime *)ctx)->mem, va, dst, n, bad);
}
static int rt_mem_try_move(void *ctx, uint64_t dst, uint64_t src, uint64_t n) {
  return memTryMove(((XnRuntime *)ctx)->mem, dst, src, n);
}
static int rt_mem_try_fill(void *ctx, uint64_t dst, uint8_t val, uint64_t n) {
  return memTryFill(((XnRuntime *)ctx)->mem, dst, val, n);
}
static int rt_mem_write(void *ctx, uint64_t va, const void *src, uint64_t n, uint64_t *bad) {
  return memHostWrite(((XnRuntime *)ctx)->mem, va, src, n, bad);
}

typedef struct {
  XnRuntime *rt;
  OsModule *title;
  uint64_t stack_va;
  uint64_t stack_bytes;
  int defer_exit_logs;
  char entry_log[512];
  char stop_stack_log[1024];
} XnGuestMainArgs;

static void *rt_guest_main(void *arg) {
  pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
  @autoreleasepool {
    XnGuestMainArgs *gm = (XnGuestMainArgs *)arg;
    XnRuntime *rt = gm->rt;
    OsModule *title = gm->title;
    uint64_t stack_va = gm->stack_va;
    uint64_t stack_bytes = gm->stack_bytes;
    OsDiag diag = {0};
    cpu_error cerr = {0};

    const uint32_t main_tid = osGetCurrentThreadId();   // the TEB holds the number that GetCurrentThreadId gives
    OsThreadParams tp = {.stack_base = stack_va + stack_bytes, .stack_limit = stack_va, .pid = (uint64_t)getpid(), .tid = main_tid};
    OsThread main_thr = {0};
    if (osThreadCreate(&rt->space, &tp, &main_thr, &diag) != OS_OK) {
      rt_log("FATAL: osThreadCreate: %s", diag.text);
      atomic_store(&rt->stopping, 1);
      return NULL;
    }
    OsTlsThreadState *main_ts = NULL;
    if (osTlsThreadRegister(m30GlueTls(rt->glue), &rt->space, &main_thr, main_tid, &main_ts, &diag) != OS_OK) {
      rt_log("FATAL: osTlsThreadRegister: %s", diag.text);
      atomic_store(&rt->stopping, 1);
      return NULL;
    }
    hostThreadSetStack(m30GlueHostRt(rt->glue), stack_va, stack_va + stack_bytes);

    cpu_ctx *ctx = cpu_ctx_create(rt->aot);
    tls_cpu_ctx = ctx;
    cpu_ctx_set_gs(ctx, main_thr.teb);
    memDirectThread();
    uint64_t *gpr = cpu_ctx_gpr(ctx);
    gpr[CPU_RSP] = stack_va + stack_bytes - 0x80;

    // 1) Run DllMain(DLL_PROCESS_ATTACH) for sidecar DLLs in load order
    for (uint32_t mi = 1; mi < rt->space.nmodules && !atomic_load(&rt->stopping); mi++) {
      OsModule *m = rt->space.module[mi];
      if (!m || !m->img.entry_rva) continue;
      uint64_t dll_entry = m->base + m->img.entry_rva;
      rt_log("running DllMain(%s) @ 0x%llx ...", m->name, (unsigned long long)dll_entry);
      gpr[CPU_RCX] = m->base;
      gpr[CPU_RDX] = 1; // DLL_PROCESS_ATTACH
      gpr[CPU_R8]  = 0;
      cpu_status st = cpu_call(ctx, dll_entry, &cerr);
      rt_log("DllMain(%s) -> %s rax=0x%llx (%s)", m->name, cpu_status_name(st), (unsigned long long)gpr[CPU_RAX], cerr.msg);
      if (st != CPU_OK) { atomic_store(&rt->stopping, 1); break; }
    }

    // 2) Run main executable TLS callbacks (DLL_PROCESS_ATTACH)
    if (!atomic_load(&rt->stopping) && title->tls.present && title->tls.ncallbacks > 0) {
      for (uint32_t ci = 0; ci < title->tls.ncallbacks && !atomic_load(&rt->stopping); ci++) {
        uint64_t cb_va = title->base + title->tls.callback_rva[ci];
        rt_log("running TLS callback #%u @ 0x%llx (rva=0x%x) ...", ci, (unsigned long long)cb_va, title->tls.callback_rva[ci]);
        gpr[CPU_RCX] = title->base;
        gpr[CPU_RDX] = 1; // DLL_PROCESS_ATTACH
        gpr[CPU_R8]  = 0;
        cpu_status st = cpu_call(ctx, cb_va, &cerr);
        rt_log("TLS callback #%u -> %s (%s)", ci, cpu_status_name(st), cerr.msg);
        if (st != CPU_OK) { atomic_store(&rt->stopping, 1); break; }
      }
    }

    // 3) Enter main executable EntryPoint (CRT startup -> WinMain)!
    if (!atomic_load(&rt->stopping) && title->img.entry_rva) {
      uint64_t entry_va = title->base + title->img.entry_rva;
      int main_slot = -1;
      pthread_mutex_lock(&rt->thr_mu);
      for (int i = 0; i < 128; i++) {
        if (!rt->live_thrs[i].active && !rt->live_thrs[i].dead) {
          rt->live_thrs[i].active = 1;
          rt->live_thrs[i].mach_thr = mach_thread_self();
          rt->live_thrs[i].entry_va = entry_va;
          rt->live_thrs[i].ctx = ctx;
          rt->live_thrs[i].last_fn = NULL;
          rt->live_thrs[i].last_caller = 0;
          rt->live_thrs[i].last_rcx = 0;
          rt->live_thrs[i].last_rdx = 0;
          rt->live_thrs[i].wait_ns = 0;
          rt->live_thrs[i].in_wait = 0;
          main_slot = i;
          tls_thr_slot = i;
          break;
        }
      }
      pthread_mutex_unlock(&rt->thr_mu);
      rt_log("=== ENTERING %s EntryPoint @ 0x%llx (rva=0x%x) ===", title->name, (unsigned long long)entry_va, title->img.entry_rva);
      gpr[CPU_RCX] = title->base;
      cpu_status st = rt_cpu_call_resuming(rt, ctx, entry_va, &cerr);
      if (main_slot >= 0) {
        pthread_mutex_lock(&rt->thr_mu);
        mach_port_t mp = rt->live_thrs[main_slot].mach_thr;
        if (mp != MACH_PORT_NULL) {
          atomic_fetch_add_explicit(&rt->retired_guest_cpu_ns, gfxFrontMachThreadCpuNs((uint32_t)mp),
                                    memory_order_relaxed);
        }
        rt->live_thrs[main_slot].active = 0;
        rt->live_thrs[main_slot].mach_thr = MACH_PORT_NULL;
        rt->live_thrs[main_slot].ctx = NULL;
        pthread_mutex_unlock(&rt->thr_mu);
        if (mp != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), mp);
        tls_thr_slot = -1;
      }
      if (gm->defer_exit_logs) {
        snprintf(gm->entry_log, sizeof gm->entry_log,
                 "=== EntryPoint returned: status=%s rax=0x%llx rip=0x%llx (%s) ===",
                 cpu_status_name(st), (unsigned long long)gpr[CPU_RAX], (unsigned long long)cerr.rip, cerr.msg);
      } else {
        rt_log("=== EntryPoint returned: status=%s rax=0x%llx rip=0x%llx (%s) ===",
               cpu_status_name(st), (unsigned long long)gpr[CPU_RAX], (unsigned long long)cerr.rip, cerr.msg);
      }
      if (st != CPU_OK) {
        HostRt *hrt = m30GlueHostRt(rt->glue);
        uint64_t stk[48] = {0};
        if (hostRead(hrt, gpr[CPU_RSP], stk, sizeof stk) == 0) {
          char sbuf[512] = ""; size_t pos = 0; int found = 0;
          for (int i = 0; i < 48 && found < 8; i++) {
            OsModule *m = osModuleAt(&rt->space, stk[i]);
            if (m) { pos += (size_t)snprintf(sbuf + pos, sizeof sbuf - pos, " %s+0x%llx", m->name, (unsigned long long)(stk[i] - m->base)); found++; }
          }
          if (gm->defer_exit_logs) {
            snprintf(gm->stop_stack_log, sizeof gm->stop_stack_log,
                     "  EntryPoint stop stack (rcx=0x%llx rdx=0x%llx r8=0x%llx r9=0x%llx):%s",
                     (unsigned long long)gpr[CPU_RCX], (unsigned long long)gpr[CPU_RDX],
                     (unsigned long long)gpr[CPU_R8], (unsigned long long)gpr[CPU_R9], sbuf);
          } else {
            rt_log("  EntryPoint stop stack (rcx=0x%llx rdx=0x%llx r8=0x%llx r9=0x%llx):%s",
                   (unsigned long long)gpr[CPU_RCX], (unsigned long long)gpr[CPU_RDX],
                   (unsigned long long)gpr[CPU_R8], (unsigned long long)gpr[CPU_R9], sbuf);
          }
        }
      }
    }

    tls_cpu_ctx = NULL;
    cpu_ctx_destroy(ctx);
    atomic_store(&rt->stopping, 1);
    gfxFramePacerShutdown(&rt->pacer);
    return NULL;
  }
}

static int find_dir_with_manifests(const char *root, int depth, char *out, size_t cap) {
  if (depth > 4) return 0;
  DIR *d = opendir(root);
  if (!d) return 0;
  struct dirent *ent;
  while ((ent = readdir(d)) != NULL) {
    if (ent->d_name[0] == '.') continue;
    char sub[1024];
    snprintf(sub, sizeof sub, "%s/%s", root, ent->d_name);
    struct stat st;
    if (stat(sub, &st) != 0 || !S_ISDIR(st.st_mode)) continue;
    // Check if `sub` is a container dir (contains v*/manifest)
    DIR *cd = opendir(sub);
    if (cd) {
      struct dirent *ce;
      while ((ce = readdir(cd)) != NULL) {
        if (ce->d_name[0] == 'v') {
          char mp[1024];
          snprintf(mp, sizeof mp, "%s/%s/manifest", sub, ce->d_name);
          if (access(mp, R_OK) == 0) {
            closedir(cd);
            closedir(d);
            snprintf(out, cap, "%s", root);
            return 1;
          }
        }
      }
      closedir(cd);
    }
  }
  closedir(d);
  // Recurse into subdirectories
  d = opendir(root);
  if (!d) return 0;
  while ((ent = readdir(d)) != NULL) {
    if (ent->d_name[0] == '.') continue;
    char sub[1024];
    snprintf(sub, sizeof sub, "%s/%s", root, ent->d_name);
    struct stat st;
    if (stat(sub, &st) == 0 && S_ISDIR(st.st_mode)) {
      if (find_dir_with_manifests(sub, depth + 1, out, cap)) { closedir(d); return 1; }
    }
  }
  closedir(d);
  return 0;
}

// 0, or an errno: then the start save is not whole.
static int seed_save_snapshot(const char *save_dir, const char *temp_dir) {
  if (!save_dir || !*save_dir || !temp_dir || !*temp_dir) return 0;
  int bad = 0;
  char base[1024];
  snprintf(base, sizeof base, "%s", save_dir);
  // If save_dir contains a single title-id subdir (e.g. 7952987A/{saves,storage}), descend into it.
  char chk_saves[1024], chk_stor[1024];
  snprintf(chk_saves, sizeof chk_saves, "%s/saves", base);
  snprintf(chk_stor, sizeof chk_stor, "%s/storage", base);
  if (access(chk_saves, R_OK) != 0 && access(chk_stor, R_OK) != 0) {
    DIR *d = opendir(base);
    if (d) {
      struct dirent *ent;
      while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        char cand[1024], cs[1024], ct[1024];
        snprintf(cand, sizeof cand, "%s/%s", base, ent->d_name);
        snprintf(cs, sizeof cs, "%s/saves", cand);
        snprintf(ct, sizeof ct, "%s/storage", cand);
        if (access(cs, R_OK) == 0 || access(ct, R_OK) == 0) {
          snprintf(base, sizeof base, "%s", cand);
          break;
        }
      }
      closedir(d);
    }
  }
  snprintf(chk_stor, sizeof chk_stor, "%s/storage", base);
  if (access(chk_stor, R_OK) == 0) {
    char dst_pls[1024];
    snprintf(dst_pls, sizeof dst_pls, "%s/pls", temp_dir);
    if ((bad = xnCopyTree(chk_stor, dst_pls))) return bad;
    rt_log("seeded PLS storage from '%s' -> '%s'", chk_stor, dst_pls);
  }
  char src_containers[1024] = {0};
  snprintf(chk_saves, sizeof chk_saves, "%s/saves", base);
  if ((access(chk_saves, R_OK) == 0 && find_dir_with_manifests(chk_saves, 0, src_containers, sizeof src_containers)) ||
      find_dir_with_manifests(base, 0, src_containers, sizeof src_containers)) {
    char dst_saves[1024];
    snprintf(dst_saves, sizeof dst_saves, "%s/saves", temp_dir);
    if ((bad = xnCopyTree(src_containers, dst_saves))) return bad;
    rt_log("seeded XGameSave containers from '%s' -> '%s'", src_containers, dst_saves);
  }
  return 0;
}

static void on_host_crash(int sig, siginfo_t *si, void *uc_) {
  (void)uc_;
  char hdr[160];
  int n = snprintf(hdr, sizeof hdr, "\n[xnative] FATAL HOST SIGNAL %d addr=%p\n", sig, si ? si->si_addr : NULL);
  if (n > 0) (void)write(STDERR_FILENO, hdr, (size_t)n);
  void *frames[32];
  int nf = backtrace(frames, 32);
  backtrace_symbols_fd(frames, nf, STDERR_FILENO);
  // EXIT-DRAIN: no ObjC here. Wake the exit-drain thread (semaphore_signal) and poll its done flag (nanosleep).
  int kick = xnExitDrainKick(&g_exit_drain_thr, XN_EXIT_DRAIN_CRASH_WAIT_MS);
  static const char k_done[] = "[xnative] exit drain after the crash: done\n";
  static const char k_late[] = "[xnative] exit drain after the crash: not done in 3 s, exiting anyway\n";
  if (kick == 1) (void)write(STDERR_FILENO, k_done, sizeof k_done - 1);
  else if (kick == 0) (void)write(STDERR_FILENO, k_late, sizeof k_late - 1);
  signal(sig, SIG_DFL);
  raise(sig);
}

typedef struct {
  XnThumbCtx *thumb;
  _Atomic uint32_t sink_calls;
} LiveThumbSelfTestCtx;

static void rt_live_self_test_sink(void *ctx, void *mtl_tex, uint64_t frame_no,
                                   void (*release_fn)(void *), void *release_ctx) {
  LiveThumbSelfTestCtx *lc = (LiveThumbSelfTestCtx *)ctx;
  if (!lc || !lc->thumb || !mtl_tex) {
    if (release_fn) release_fn(release_ctx);
    return;
  }
  atomic_fetch_add_explicit(&lc->sink_calls, 1u, memory_order_relaxed);
  GfxThumbFrameMeta m;
  memset(&m, 0, sizeof m);
  m.frame_id = frame_no;
  m.displayed_frame_id = 0u;
  m.ticket = frame_no;
  m.draws = 100u;
  m.flags = GFX_THUMB_FLAG_HDR;
  m.summary.frames_submitted = frame_no;
  xnThumbSubmitAsync(lc->thumb, mtl_tex, &m, release_fn, release_ctx);
}

// The thumbnail self-test drives real Mem + Exec + execSetPresentSink +
// execPresentPlanes -> t_present2 -> t_show2 -> presentSink -> xnThumbSubmitAsync
// on an RGBA16Float plane containing 16 NaN/Inf texels.
static int rt_self_test_live_present_sink(id<MTLDevice> dev, const char *out_dir) {
  if (!dev || !out_dir || !*out_dir) return 2;
  char tpath[512], edir[512];
  int tn = snprintf(tpath, sizeof tpath, "%s/live_thumbs.bin", out_dir);
  int en = snprintf(edir, sizeof edir, "%s/live_events", out_dir);
  if (tn < 0 || (size_t)tn >= sizeof tpath || en < 0 || (size_t)en >= sizeof edir) return 2;
  mkdir_p(edir);

  MemErr me = MEM_OK;
  Mem *mem = memCreate((__bridge void *)dev, &me);
  if (!mem || me != MEM_OK) { fprintf(stderr, "[thumb-live-test] FAIL: memCreate (%d)\n", me); return 1; }
  // Use named constant so xn doctor's `.sampler_rows = <N>` scan reads main()'s runtime config.
  const uint32_t test_sampler_rows = 16u;
  ExecConfig ec = {.queues = 1, .view_rows = 64, .sampler_rows = test_sampler_rows, .clock_hz = 1000000000ull};
  ExecErr ee = EXEC_OK;
  Exec *ex = execCreate((__bridge void *)dev, mem, &ec, &ee);
  if (!ex || ee != EXEC_OK) {
    fprintf(stderr, "[thumb-live-test] FAIL: execCreate (%d)\n", ee);
    memDestroy(mem);
    return 1;
  }
  XnThumbCtx *th = xnThumbCreate((__bridge void *)dev, tpath, edir);
  if (!th) {
    fprintf(stderr, "[thumb-live-test] FAIL: xnThumbCreate\n");
    execDestroy(ex);
    memDestroy(mem);
    return 1;
  }
  LiveThumbSelfTestCtx lc = {.thumb = th, .sink_calls = 0};
  execSetPresentSink(ex, rt_live_self_test_sink, NULL, &lc);

  const uint32_t W = 320u, H = 180u;
  ExecTextureDesc td = {
    .format = MTLPixelFormatRGBA16Float,
    .type = MTLTextureType2D,
    .width = W, .height = H, .depth = 1, .levels = 1, .slices = 1, .samples = 1,
    .usage = MTLTextureUsageShaderRead,
  };
  ExecHandle h_nan = execTexture(ex, &td);
  id<MTLTexture> dst_tex = h_nan ? (__bridge id<MTLTexture>)execTextureNative(h_nan) : nil;
  int fail = 0;
  if (!h_nan || !dst_tex) {
    fprintf(stderr, "[thumb-live-test] FAIL: execTexture RGBA16Float\n");
    fail++;
  } else {
    MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                                                                                  width:W height:H mipmapped:NO];
    sd.storageMode = MTLStorageModeShared;
    sd.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> stage = [dev newTextureWithDescriptor:sd];
    uint16_t *fp16 = (uint16_t *)malloc((size_t)W * H * 8u);
    id<MTLCommandQueue> upq = [dev newCommandQueue];
    id<MTLCommandBuffer> upcb = upq ? [upq commandBuffer] : nil;
    id<MTLBlitCommandEncoder> blit = upcb ? [upcb blitCommandEncoder] : nil;
    if (!stage || !fp16 || !blit) {
      fprintf(stderr, "[thumb-live-test] FAIL: staging blit setup\n");
      if (blit) [blit endEncoding];
      free(fp16);
      fail++;
    } else {
      for (size_t i = 0; i < (size_t)W * H; i++) {
        fp16[i * 4 + 0] = 0x3800u; fp16[i * 4 + 1] = 0x3800u;
        fp16[i * 4 + 2] = 0x3800u; fp16[i * 4 + 3] = 0x3C00u;
      }
      for (uint32_t i = 0; i < 8u; i++) {
        fp16[((40u * W) + 40u + i) * 4u] = 0x7E00u; // qNaN
        fp16[((41u * W) + 40u + i) * 4u] = 0x7C00u; // +Inf
      }
      [stage replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:fp16 bytesPerRow:W * 8u];
      free(fp16);
      [blit copyFromTexture:stage sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                 sourceSize:MTLSizeMake(W, H, 1) toTexture:dst_tex destinationSlice:0 destinationLevel:0
          destinationOrigin:MTLOriginMake(0, 0, 0)];
      [blit endEncoding];
      [upcb commit];
      [upcb waitUntilCompleted];

      execPresentPlanes(ex, 0u, h_nan, 0u, 1u);
      execDrain(ex);
    }
  }

  execSetPresentSink(ex, NULL, NULL, NULL);
  xnThumbFlush(th, 1);
  uint64_t dn = 0, ev = 0, pngs = 0, drops = 0, werr = 0, cskip = 0;
  xnThumbStats(th, &dn, &ev, &pngs, &drops, &werr, &cskip);
  xnThumbDestroy(th);
  if (h_nan) { execReleaseAfterQueued(ex, h_nan); execDrain(ex); }
  execDestroy(ex);
  memDestroy(mem);

  uint32_t sc = atomic_load_explicit(&lc.sink_calls, memory_order_relaxed);
  if (sc != 1u || dn != 1u || ev != 1u || drops != 0u || werr != 0u) {
    fprintf(stderr, "[thumb-live-test] FAIL stats: sink_calls=%u frames=%llu events=%llu drops=%llu werr=%llu\n",
            sc, (unsigned long long)dn, (unsigned long long)ev, (unsigned long long)drops, (unsigned long long)werr);
    fail++;
  }
  FILE *fp = fopen(tpath, "rb");
  GfxThumbFileHeader fh;
  GfxThumbFrameHeader rh;
  uint8_t *ycbcr = (uint8_t *)malloc(GFX_THUMB_PIXELS_BYTES);
  if (!fp || !ycbcr || gfxThumbReadFileHeader(fp, &fh) != 0 || gfxThumbReadRecord(fp, &rh, ycbcr) != 0) {
    fprintf(stderr, "[thumb-live-test] FAIL: cannot read %s\n", tpath);
    fail++;
  } else if (rh.frame_id != 1u || rh.nan_inf_count != 16u) {
    fprintf(stderr, "[thumb-live-test] FAIL: live execPresentPlanes RGBA16Float nan_inf expected 16, got %u (f=%llu)\n",
            rh.nan_inf_count, (unsigned long long)rh.frame_id);
    fail++;
  }
  free(ycbcr);
  if (fp) fclose(fp);

  char evj[576];
  snprintf(evj, sizeof evj, "%s/event_f1_nan_inf.json", edir);
  if (access(evj, R_OK) != 0) {
    fprintf(stderr, "[thumb-live-test] FAIL: missing %s\n", evj);
    fail++;
  }
  printf("[thumb-live-test] %s (sink_calls=%u frames=%llu events=%llu)\n",
         fail ? "FAIL" : "PASS", sc, (unsigned long long)dn, (unsigned long long)ev);
  return fail ? 1 : 0;
}

// Resolves the scale flags for the console mode; returns the Series X backbuffer slab in MiB (0: no display hooks).
// Series S runs the same title code but takes its own path: it already picks FSR, renders at 2/3 (1280x720) and upscales to
// 1920x1080, so FSR 4 needs no plane or display hook there. It only needs that display named: unset, it reads as 3840x2160.
// Without a --perf-mode, --fsr4 keeps the native 1280x720 (on Series X it implies balanced).
static uint32_t rt_scale_configure(XnScaleConfig *cfg, uint32_t console_mode) {
  if (console_mode != 0x64u && cfg->fsr4 && !cfg->display_res_set) xnScaleParseDisplayRes(cfg, "1080p");
  uint32_t slab_mib = xnScaleConfigurePlanes(cfg, console_mode);
  xnScaleFinalize(cfg);
  return slab_mib;
}

// The upscale the title will ask for first, so that the FSR 4 kernels of that tier are built before it does.
static void rt_fsr4_prewarm_dims(const XnScaleConfig *cfg, uint32_t console_mode, uint32_t *rw, uint32_t *rh,
                                 uint32_t *uw, uint32_t *uh) {
  *uw = 3840u; *uh = 2160u;
  xnScaleDisplayDims(cfg, uw, uh);
  xnScaleRenderDims(cfg, *uw, *uh, rw, rh);
  if (console_mode != 0x64u && !cfg->render_scale_set) {   // no render-size hook: the title's own 2/3
    *rw = xnScaleRoundDim(*uw, 2.0f / 3.0f, XN_SCALE_ALIGN);
    *rh = xnScaleRoundDim(*uh, 2.0f / 3.0f, XN_SCALE_ALIGN);
  }
}

static int rt_take_path_arg(int argc, char **argv, int *i, const char *flag, const char **out) {
  if (*i + 1 >= argc || !argv[*i + 1][0] || strncmp(argv[*i + 1], "--", 2) == 0) {
    fprintf(stderr, "FATAL: %s requires a non-empty path argument\n", flag);
    return -1;
  }
  *out = argv[++(*i)];
  return 0;
}

static int rt_parse_capture_frame(const char *s, uint64_t *out) {
  if (!s || !s[0] || !out) return -1;
  for (const char *p = s; *p; p++) {
    if (*p < '0' || *p > '9') return -1;
  }
  errno = 0;
  char *end = NULL;
  unsigned long long v = strtoull(s, &end, 10);
  if (errno != 0 || !end || *end != '\0' || v == 0ull) return -1;
  *out = (uint64_t)v;
  return 0;
}

static int rt_path_is_same_or_under_ci(const char *path, const char *root) {
  if (!path || !root || !*root) return 0;
  size_t rlen = strlen(root);
  while (rlen > 1u && root[rlen - 1u] == '/') rlen--;
  if (strncasecmp(path, root, rlen) != 0) return 0;
  return path[rlen] == '\0' || path[rlen] == '/';
}

static int rt_canonicalize_existing_prefix(const char *abs_path, char *out, size_t out_cap) {
  if (!abs_path || abs_path[0] != '/' || !out || out_cap < 2u) return -1;
  char probe[PATH_MAX];
  int pn = snprintf(probe, sizeof probe, "%s", abs_path);
  if (pn <= 0 || (size_t)pn >= sizeof probe) return -1;
  size_t len = (size_t)pn;
  while (len > 1u && probe[len - 1u] == '/') probe[--len] = '\0';

  const char *tail = "";
  char resolved[PATH_MAX];
  for (;;) {
    if (realpath(probe, resolved) != NULL) {
      if (tail[0] == '\0') {
        int w = snprintf(out, out_cap, "%s", resolved);
        return (w > 0 && (size_t)w < out_cap) ? 0 : -1;
      }
      int w = (strcmp(resolved, "/") == 0)
                  ? snprintf(out, out_cap, "/%s", tail)
                  : snprintf(out, out_cap, "%s/%s", resolved, tail);
      return (w > 0 && (size_t)w < out_cap) ? 0 : -1;
    }
    if (strcmp(probe, "/") == 0) {
      int w = snprintf(out, out_cap, "%s", abs_path);
      return (w > 0 && (size_t)w < out_cap) ? 0 : -1;
    }
    char *sl = strrchr(probe, '/');
    if (!sl) return -1;
    if (sl == probe) {
      tail = abs_path + 1;
      probe[1] = '\0';
    } else {
      *sl = '\0';
      tail = abs_path + (size_t)(sl - probe) + 1u;
    }
  }
}

// Seed the new cache from the first available cache in the same order as the launcher.
static const char *rt_fixed_cache_dir(const char *cache_dir) {
  const char *on = getenv("XNATIVE_FIXED_SHADERS");
  if (on && !strcmp(on, "0")) return cache_dir;
  NSString *old = [@(cache_dir) stringByStandardizingPath], *dir = [old stringByAppendingString:@"-own"];
  NSFileManager *fm = NSFileManager.defaultManager;
  for (NSString *end in @[@"-fixed", @"-number", @"-own"]) if ([old hasSuffix:end]) return cache_dir;
  for (NSString *end in @[@"-number", @"-fixed"])
    if ([fm fileExistsAtPath:[old stringByAppendingString:end]]) { old = [old stringByAppendingString:end]; break; }
  if (![fm fileExistsAtPath:dir] && [fm fileExistsAtPath:old]) {
    NSString *part = [dir stringByAppendingString:@".making"];   // left by a start that was cut off
    NSError *err = nil;
    [fm removeItemAtPath:part error:nil];
    if (![fm copyItemAtPath:old toPath:part error:&err] || ![fm moveItemAtPath:part toPath:dir error:&err]) {
      fprintf(stderr, "[xnative] no cache for the faster shader versions (%s): the old shaders are used\n", err.localizedDescription.UTF8String);
      setenv("XNATIVE_FIXED_SHADERS", "0", 1);
      return cache_dir;
    }
    fprintf(stderr, "[xnative] cache for the faster shader versions cloned from %s\n", old.fileSystemRepresentation);
  }
  return strdup(dir.fileSystemRepresentation);
}

static int rt_validate_capture_dir(const char *raw_dir, const char *cache_dir,
                                   char *out_norm, size_t out_cap) {
  if (!raw_dir || !raw_dir[0] || raw_dir[0] == '-') {
    fprintf(stderr, "FATAL: --capture-dir requires a non-empty non-flag path\n");
    return -1;
  }
  // Reserve headroom for ".staging.<pid>" suffix so staging_dir stays strictly < PATH_MAX - 96 (fcap.c).
  if (strlen(raw_dir) >= (size_t)(PATH_MAX - 128)) {
    fprintf(stderr, "FATAL: --capture-dir path too long (max %d bytes)\n", PATH_MAX - 129);
    return -1;
  }
  // Reject '.' or '..' path components in raw input.
  for (const char *p = raw_dir; *p; ) {
    while (*p == '/') p++;
    if (!*p) break;
    const char *seg = p;
    while (*p && *p != '/') p++;
    size_t slen = (size_t)(p - seg);
    if ((slen == 1u && seg[0] == '.') || (slen == 2u && seg[0] == '.' && seg[1] == '.')) {
      fprintf(stderr, "FATAL: --capture-dir must not contain '.' or '..' components: %s\n", raw_dir);
      return -1;
    }
  }
  char abs_dir[PATH_MAX];
  if (raw_dir[0] == '/') {
    int n = snprintf(abs_dir, sizeof abs_dir, "%s", raw_dir);
    if (n <= 0 || (size_t)n >= (size_t)(PATH_MAX - 128)) {
      fprintf(stderr, "FATAL: --capture-dir path too long\n");
      return -1;
    }
  } else {
    char cwd[PATH_MAX];
    if (!getcwd(cwd, sizeof cwd)) {
      fprintf(stderr, "FATAL: --capture-dir: getcwd failed: %s\n", strerror(errno));
      return -1;
    }
    int n = snprintf(abs_dir, sizeof abs_dir, "%s/%s", cwd, raw_dir);
    if (n <= 0 || (size_t)n >= (size_t)(PATH_MAX - 128)) {
      fprintf(stderr, "FATAL: --capture-dir resolved path too long\n");
      return -1;
    }
  }
  // Collapse consecutive '/' so macOS alias checks ("/tmp", "/var", "/etc") and prefix walks are canonical.
  {
    size_t wi = 0u;
    for (size_t ri = 0u; abs_dir[ri] != '\0'; ri++) {
      if (abs_dir[ri] == '/' && wi > 0u && abs_dir[wi - 1u] == '/') continue;
      abs_dir[wi++] = abs_dir[ri];
    }
    abs_dir[wi] = '\0';
  }
  size_t alen = strlen(abs_dir);
  while (alen > 1u && abs_dir[alen - 1u] == '/') abs_dir[--alen] = '\0';
  if (strcmp(abs_dir, "/") == 0) {
    fprintf(stderr, "FATAL: --capture-dir cannot be '/'\n");
    return -1;
  }

  // Canonicalize macOS root symlink aliases (/tmp, /var, /etc -> /private/{tmp,var,etc})
  // BEFORE walking components and returning out_norm so rt_mkdir_p_checked() never rejects /tmp/...
  // as a symlink ancestor at capture time.
  {
    static const char *const kAliases[3] = {"/tmp", "/var", "/etc"};
    for (int ai = 0; ai < 3; ai++) {
      const char *a = kAliases[ai];
      size_t al = strlen(a);
      if (strncmp(abs_dir, a, al) == 0 && (abs_dir[al] == '\0' || abs_dir[al] == '/')) {
        struct stat ast;
        char ares[PATH_MAX];
        if (lstat(a, &ast) == 0 && S_ISLNK(ast.st_mode) && realpath(a, ares) != NULL) {
          char rew[PATH_MAX];
          int rn = snprintf(rew, sizeof rew, "%s%s", ares, abs_dir + al);
          if (rn <= 0 || (size_t)rn >= (size_t)(PATH_MAX - 128)) {
            fprintf(stderr, "FATAL: --capture-dir resolved path too long\n");
            return -1;
          }
          memcpy(abs_dir, rew, (size_t)rn + 1u);
        }
        break;
      }
    }
  }

  // Walk every existing prefix component via lstat(), rejecting symlinks and non-directory ancestors.
  char walk[PATH_MAX];
  snprintf(walk, sizeof walk, "%s", abs_dir);
  for (char *p = walk + 1; ; p++) {
    int is_end = (*p == '\0');
    if (*p != '/' && !is_end) continue;
    char saved = *p;
    *p = '\0';
    struct stat st;
    if (lstat(walk, &st) != 0) {
      if (errno == ENOENT) {
        *p = saved;
        break;
      }
      fprintf(stderr, "FATAL: --capture-dir cannot stat %s: %s\n", walk, strerror(errno));
      return -1;
    }
    if (S_ISLNK(st.st_mode)) {
      fprintf(stderr, "FATAL: --capture-dir refuses symlink component: %s\n", walk);
      return -1;
    }
    if (!S_ISDIR(st.st_mode)) {
      fprintf(stderr, "FATAL: --capture-dir component is not a directory: %s\n", walk);
      return -1;
    }
    *p = saved;
    if (is_end) break;
  }

  // If target already exists, it must be an existing EMPTY non-symlink directory.
  struct stat dst_st;
  if (lstat(abs_dir, &dst_st) == 0) {
    if (S_ISLNK(dst_st.st_mode) || !S_ISDIR(dst_st.st_mode)) {
      fprintf(stderr, "FATAL: --capture-dir exists and is not a directory: %s\n", abs_dir);
      return -1;
    }
    DIR *d = opendir(abs_dir);
    if (!d) {
      fprintf(stderr, "FATAL: --capture-dir cannot open existing directory %s: %s\n", abs_dir, strerror(errno));
      return -1;
    }
    struct dirent *ent;
    int non_empty = 0;
    while ((ent = readdir(d)) != NULL) {
      if (strcmp(ent->d_name, ".") != 0 && strcmp(ent->d_name, "..") != 0) {
        non_empty = 1;
        break;
      }
    }
    closedir(d);
    if (non_empty) {
      fprintf(stderr, "FATAL: --capture-dir already exists and is not empty: %s\n", abs_dir);
      return -1;
    }
  } else if (errno != ENOENT) {
    fprintf(stderr, "FATAL: --capture-dir stat failed for %s: %s\n", abs_dir, strerror(errno));
    return -1;
  }

  // Reject the production and active pipeline caches even when the APFS path differs only in case.
  char canon_dir[PATH_MAX];
  if (rt_canonicalize_existing_prefix(abs_dir, canon_dir, sizeof canon_dir) != 0) {
    fprintf(stderr, "FATAL: --capture-dir canonicalization failed: %s\n", abs_dir);
    return -1;
  }
  if (strcasestr(abs_dir, "/library/caches/xnative") != NULL ||
      strcasestr(canon_dir, "/library/caches/xnative") != NULL) {
    fprintf(stderr, "FATAL: --capture-dir refuses production cache path: %s\n", raw_dir);
    return -1;
  }
  if (cache_dir && *cache_dir) {
    char abs_cache[PATH_MAX], canon_cache[PATH_MAX];
    if (cache_dir[0] == '/') {
      snprintf(abs_cache, sizeof abs_cache, "%s", cache_dir);
    } else {
      char cwd[PATH_MAX];
      if (getcwd(cwd, sizeof cwd)) snprintf(abs_cache, sizeof abs_cache, "%s/%s", cwd, cache_dir);
      else abs_cache[0] = '\0';
    }
    if (abs_cache[0] == '/' &&
        rt_canonicalize_existing_prefix(abs_cache, canon_cache, sizeof canon_cache) == 0) {
      if (rt_path_is_same_or_under_ci(canon_dir, canon_cache)) {
        fprintf(stderr, "FATAL: --capture-dir refuses cache/pipelines directory: %s\n", raw_dir);
        return -1;
      }
    }
  }
  int w = snprintf(out_norm, out_cap, "%s", abs_dir);
  if (w <= 0 || (size_t)w >= out_cap) {
    fprintf(stderr, "FATAL: --capture-dir normalized path too long\n");
    return -1;
  }
  return 0;
}

#include "xn_runtime_metal.h"
extern int (*shaderSystemCompiler)(const char *, size_t, int, int, uint8_t **, size_t *, char[160]);   // compile/metal.c
// XNATIVE_X86_ORDER=auto, hw or ask: the program starts again behind a loader macOS grants the processor's own x86 memory order (include/xn_order_loader.h).
// The loader loads behind/ntdll.so, this same file compiled with -DXN_BEHIND_LIB, and calls __wine_main below. Same process id, arguments and environment.
// auto goes on without it, with one line in the log, when something is missing. hw and ask then end the start.
#include <dlfcn.h>
#ifdef XN_BEHIND_LIB
int xnative_main(int argc, char **argv);
__attribute__((visibility("default"))) void __wine_main(int argc, char **argv);
void __wine_main(int argc, char **argv) {
  unsetenv("WINEDLLPATH");
  int (*compat)(int) = (int (*)(int))dlsym(RTLD_DEFAULT, "thread_set_x86_64_compat");
  const int rc = compat ? compat(1) : -1;
  if (compat && rc == 0) compat(0);
  const bool check = argc == 2 && !strcmp(argv[1], "--order-check");
  fprintf(stderr, "[X86_ORDER] behind the signed loader: the processor's x86 memory order is %s (answer %d)\n", rc == 0 ? "granted" : "REFUSED", rc);
  if (check) exit(rc == 0 ? 0 : 1);
  const char *want = getenv("XNATIVE_X86_ORDER");
  if (want && !strcmp(want, "auto")) {
    if (rc == 0) setenv("XNATIVE_X86_ORDER", "hw", 1);
    else unsetenv("XNATIVE_X86_ORDER");
  }
  @autoreleasepool { NSProcessInfo.processInfo.processName = @"xnative_run"; }
  exit(xnative_main(argc, argv));
}
#else
#include "xn_order_loader.h"
static void xn_behind_restart(int argc, char **argv) {
  const bool check = argc == 2 && !strcmp(argv[1], "--order-check");
  const char *want = getenv("XNATIVE_X86_ORDER");
  if (!check && (!want || !*want)) return;
  const bool must = check || strcmp(want, "auto") != 0;
  // helpers that only compile or look something up run no game code
  if (!check && argc > 1 && (!strcmp(argv[1], "--stage-keys") || !strcmp(argv[1], "--compile-stage") || !strcmp(argv[1], "--second-form"))) return;
  const char *why = NULL;
  char root[PATH_MAX], raw[PATH_MAX], program[PATH_MAX], loader[PATH_MAX], libs[PATH_MAX];
  uint32_t n = sizeof raw;
  if (getenv("XN_PROGRAM")) why = "the loader did not start our library";
  else if (_NSGetExecutablePath(raw, &n) || !realpath(raw, program)) why = "the program does not find its own path";
  else if (!xnRepoRoot(root, sizeof root)) why = "the program does not find its folder";
  else why = xnOrderLoader(root, program, loader, libs);
  if (!why) {
    setenv("XNATIVE_ROOT", root, 0);   // the loader's own place says nothing about ours
    setenv("XN_PROGRAM", program, 1);
    setenv("WINEDLLPATH", libs, 1);
    fflush(stderr);
    if (!check) why = xnOrderProbe(loader, program, 10);
    if (!why) {
      execv(loader, argv);
      why = strerror(errno);
    }
    unsetenv("XN_PROGRAM");
    unsetenv("WINEDLLPATH");
  }
  fprintf(stderr, "[X86_ORDER] %s the processor's x86 memory order: %s\n", must ? "no start with" : "the game runs without", why);
  if (must) exit(2);
  unsetenv("XNATIVE_X86_ORDER");
}
#endif

int main(int argc, char **argv) {
  shaderSystemCompiler = xnRuntimeMetal;
#ifndef XN_BEHIND_LIB
  xn_behind_restart(argc, argv);
#endif
  @autoreleasepool {
    // zero env == the proven production stack (include/xn_prod_defaults.h). Must run first, single-threaded,
    // before anything reads these names (src/gpuc included). Explicit values, including "0", are never overwritten.
    {
      if (g_xn_pass_trace_on && g_xn_stall_on) g_xn_span = xnPassTraceNote;
      unsigned n = xnApplyProdDefaults();
      if (n) fprintf(stderr, "[xn] production defaults: filled %u unset XNATIVE_* flag(s) (include/xn_prod_defaults.h)\n", n);
    }
    if (argc == 2 && !strcmp(argv[1], "--stage-keys")) return gfxStageKeysFromStdin();   // gfx_pso_live.inc
    if (argc == 4 && !strcmp(argv[1], "--compile-stage")) return gfxCompileStageFile(argv[2], argv[3]);   // gfx_pso_live.inc
    if (argc == 3 && !strcmp(argv[1], "--second-form")) return gfxSecondFormFile((__bridge void *)MTLCreateSystemDefaultDevice(), argv[2], &g_second_try);   // gfx_pso_live.inc
    // Metal maps shader archives only from an internal disk; from an external one it keeps about 3 GB of them in memory.
    // So the cache copies them here (src/exec/cache.m, "mmap mirror"). Another folder: XNATIVE_ARCHIVE_MMAP_DIR.
    setenv("XNATIVE_ARCHIVE_MMAP_DIR", [NSHomeDirectory() stringByAppendingPathComponent:@"xnative-caches/archive-mirror"].fileSystemRepresentation, 0);
    {
      char cm_err[160];
      int cm = rt_console_mode_from_env(cm_err, sizeof cm_err);
      if (cm < 0) { fprintf(stderr, "xnative: %s\n", cm_err); return 2; }
      if (cm) fprintf(stderr, "[xn] console mode 0x%x (%s) [XNATIVE_CONSOLE_MODE]\n", g_console_mode,
                      g_console_mode == 0x64u ? "Anaconda/Series X" : "Lockhart/Series S");
    }
    const char *exe_path = NULL;
    const char *root_dir = NULL;
    const char *temp_dir = NULL;
    const char *save_dir = NULL;
    const char *cache_dir = getenv("XNATIVE_CACHE_DIR");
    const char *dump_frames_dir = NULL;
    const char *dump_frames_at_spec = NULL;
    const char *worklist_out = NULL;
    const char *prewarm_path = NULL;
    int async_pso = 0, detach_residency = 0;
    const char *precompile_path = NULL;
    uint32_t precompile_jobs = 0;
    int auto_precompile = -1;   // Default to on with --window.
    const char *auto_pc_wl = NULL;
    const char *keys_spec = NULL;
    const char *record_input_path = NULL, *replay_input_path = NULL;
    const char *capture_spec = NULL;
    const char *capture_dir = NULL;
    uint64_t capture_v2_frame = 0ull;
    int saw_capture_frame = 0;
    int saw_capture_dir = 0;
    const char *counters_file = NULL;
    const char *frames_tsv_file = NULL;
    const char *thumbs_file = NULL;
    const char *events_dir = NULL;
    const char *self_test_thumb_dir = NULL;
    uint64_t stop_frame = 0;
    int no_pace = 0, rt_stop_after_load = 0;
    int trace = 1, trace_all = 0, tso_none = 0;
    int enable_window = -1, enable_audio = -1;
    XnScaleConfig scale_cfg = xnScaleDefault();
    xnScaleLoadEnv(&scale_cfg);

    for (int i = 1; i < argc; i++) {
      if (xnScaleApplyArg(&scale_cfg, argc, argv, &i)) continue;
      if (!strcmp(argv[i], "--fsr4-mode") || !strcmp(argv[i], "--fsr4-root")) {
        rt_log("expected --fsr4-mode lite-rg|lite|full-rg|full or --fsr4-root <directory>");
        return 2;
      }
      if (strcmp(argv[i], "--root") == 0 && i + 1 < argc) root_dir = argv[++i];
      else if (strcmp(argv[i], "--temp") == 0 && i + 1 < argc) temp_dir = argv[++i];
      else if (strcmp(argv[i], "--save-dir") == 0 && i + 1 < argc) save_dir = argv[++i];
      else if (strcmp(argv[i], "--cache") == 0 && i + 1 < argc) cache_dir = argv[++i];
      else if (strcmp(argv[i], "--dump-frames") == 0 && i + 1 < argc) dump_frames_dir = argv[++i];
      else if (strcmp(argv[i], "--dump-frames-at") == 0 && i + 1 < argc) dump_frames_at_spec = argv[++i];
      else if (strcmp(argv[i], "--dump-pso-worklist") == 0 && i + 1 < argc) worklist_out = argv[++i];
      else if (strcmp(argv[i], "--detach-residency") == 0) detach_residency = 1;
      else if (strcmp(argv[i], "--no-detach-residency") == 0) detach_residency = 0;
      else if (strcmp(argv[i], "--async-pso") == 0) async_pso = 1;
      else if (strcmp(argv[i], "--sync-pso") == 0) setenv("XNATIVE_SYNC_PSO", "1", 1);
      else if (strcmp(argv[i], "--audit") == 0) xnAuditEnable();   // + XNATIVE_FLT_HIST + XNATIVE_RB_DIAG
      else if (strcmp(argv[i], "--live-pso-budget") == 0) setenv("XNATIVE_LIVE_PSO_BUDGET", "1", 1);
      else if (strcmp(argv[i], "--no-live-pso-budget") == 0) setenv("XNATIVE_LIVE_PSO_BUDGET", "0", 1);
      else if (strcmp(argv[i], "--hw-rt") == 0) {
        if (++i >= argc || (strcmp(argv[i], "beside") && strcmp(argv[i], "only") && strcmp(argv[i], "off"))) {
          fprintf(stderr, "--hw-rt requires off, beside or only\n");
          return 2;
        }
        xnSetHwRtMode(xnParseHwRt(argv[i]));
      }
      else if (strcmp(argv[i], "--prewarm-pso") == 0) {
        if (rt_take_path_arg(argc, argv, &i, "--prewarm-pso", &prewarm_path) != 0) return 2;
      }
      else if (strcmp(argv[i], "--precompile") == 0) {
        if (rt_take_path_arg(argc, argv, &i, "--precompile", &precompile_path) != 0) return 2;
      }
      else if (strcmp(argv[i], "--auto-precompile") == 0) auto_precompile = 1;
      else if (strcmp(argv[i], "--no-auto-precompile") == 0) auto_precompile = 0;
      else if (strcmp(argv[i], "--precompile-worklist") == 0) {
        if (rt_take_path_arg(argc, argv, &i, "--precompile-worklist", &auto_pc_wl) != 0) return 2;
      }
      else if (strcmp(argv[i], "--jobs") == 0 && i + 1 < argc) precompile_jobs = (uint32_t)strtoul(argv[++i], NULL, 0);
      else if (strcmp(argv[i], "--stop-frame") == 0) {
        if (i + 1 >= argc || argv[i + 1][0] == '-') {
          fprintf(stderr, "FATAL: --stop-frame requires a frame number argument\n");
          return 2;
        }
        stop_frame = strtoull(argv[++i], NULL, 0);
      }
      else if (strcmp(argv[i], "--stop-after-load") == 0) rt_stop_after_load = 1;
      else if (strcmp(argv[i], "--no-pace") == 0) no_pace = 1;
      else if (strcmp(argv[i], "--keys") == 0 && i + 1 < argc) keys_spec = argv[++i];
      else if (strcmp(argv[i], "--record-input") == 0) {
        if (rt_take_path_arg(argc, argv, &i, "--record-input", &record_input_path) != 0) return 2;
      }
      else if (strcmp(argv[i], "--replay-input") == 0) {
        if (rt_take_path_arg(argc, argv, &i, "--replay-input", &replay_input_path) != 0) return 2;
      }
      else if (strcmp(argv[i], "--capture") == 0) {
        if (i + 1 >= argc || !argv[i + 1][0] || argv[i + 1][0] == '-') {
          fprintf(stderr, "FATAL: --capture requires a non-empty spec argument\n");
          return 2;
        }
        capture_spec = argv[++i];
      }
      else if (strcmp(argv[i], "--capture-frame") == 0) {
        if (saw_capture_frame) {
          fprintf(stderr, "FATAL: duplicate --capture-frame argument\n");
          return 2;
        }
        if (i + 1 >= argc || rt_parse_capture_frame(argv[i + 1], &capture_v2_frame) != 0) {
          fprintf(stderr, "FATAL: --capture-frame requires a positive base-10 integer frame number (>= 1)\n");
          return 2;
        }
        saw_capture_frame = 1;
        i++;
      }
      else if (strcmp(argv[i], "--capture-dir") == 0) {
        if (saw_capture_dir) {
          fprintf(stderr, "FATAL: duplicate --capture-dir argument\n");
          return 2;
        }
        if (i + 1 >= argc || !argv[i + 1][0] || argv[i + 1][0] == '-') {
          fprintf(stderr, "FATAL: --capture-dir requires a non-empty non-flag path argument\n");
          return 2;
        }
        capture_dir = argv[++i];
        saw_capture_dir = 1;
      }
      else if (strcmp(argv[i], "--counters-file") == 0 && i + 1 < argc) counters_file = argv[++i];
      else if (strcmp(argv[i], "--frames-tsv") == 0 && i + 1 < argc) frames_tsv_file = argv[++i];
      else if (strcmp(argv[i], "--thumbs") == 0) {
        if (rt_take_path_arg(argc, argv, &i, "--thumbs", &thumbs_file) != 0) return 2;
      }
      else if (strcmp(argv[i], "--events-dir") == 0) {
        if (rt_take_path_arg(argc, argv, &i, "--events-dir", &events_dir) != 0) return 2;
      }
      else if (strcmp(argv[i], "--self-test-thumb") == 0) {
        if (rt_take_path_arg(argc, argv, &i, "--self-test-thumb", &self_test_thumb_dir) != 0) return 2;
      }
      else if (strcmp(argv[i], "--hud") == 0) {
        const char *m = i + 1 < argc ? argv[++i] : "";
        if (!strcmp(m, "off")) g_xn_config.hud_mode = XN_HUD_OFF;
        else if (!strcmp(m, "compact")) g_xn_config.hud_mode = XN_HUD_COMPACT;
        else if (!strcmp(m, "detailed")) g_xn_config.hud_mode = XN_HUD_DETAILED;
        else if (!strcmp(m, "minimal")) g_xn_config.hud_mode = XN_HUD_MINIMAL;
        else {
          fprintf(stderr, "xnative: --hud '%s' invalid (off|minimal|compact|detailed)\n", m);
          return 2;
        }
      }
      else if (strcmp(argv[i], "--debug-title") == 0) g_xn_config.debug_title = 1;
      else if (strcmp(argv[i], "--kid-mode") == 0) g_xn_config.kid_mode = 1;  // audio: bleep unless named
      else if (strcmp(argv[i], "--kid-audio") == 0 || strncmp(argv[i], "--kid-audio=", 12) == 0) {
        const char *m = argv[i][11] == '=' ? argv[i] + 12 : i + 1 < argc ? argv[++i] : "";
        if (!strcmp(m, "off")) g_xn_config.kid_audio = KID_AUDIO_OFF;
        else if (!strcmp(m, "bleep")) g_xn_config.kid_audio = KID_AUDIO_BLEEP;
        else if (!strcmp(m, "mute")) g_xn_config.kid_audio = KID_AUDIO_MUTE;
        else {
          fprintf(stderr, "xnative: --kid-audio '%s' invalid (bleep|mute|off)\n", m);
          return 2;
        }
        g_xn_config.kid_audio_explicit = 1;
      }
      else if (strcmp(argv[i], "--kid-capture") == 0) {
        const char *d = NULL;
        if (rt_take_path_arg(argc, argv, &i, "--kid-capture", &d) != 0) return 2;
        if (strlen(d) >= sizeof g_xn_config.kid_capture) {
          fprintf(stderr, "xnative: --kid-capture path too long\n");
          return 2;
        }
        snprintf(g_xn_config.kid_capture, sizeof g_xn_config.kid_capture, "%s", d);
      }
      else if (strcmp(argv[i], "--kid-find-text") == 0) g_xn_config.kid_find_text = 1;
      else if (strcmp(argv[i], "--window") == 0) enable_window = 1;
      else if (strcmp(argv[i], "--headless") == 0) enable_window = 0;
      else if (strcmp(argv[i], "--audio") == 0) enable_audio = 1;
      else if (strcmp(argv[i], "--no-audio") == 0) enable_audio = 0;
      else if (strcmp(argv[i], "--tso-none") == 0) tso_none = 1;
      else if (strcmp(argv[i], "--trace-all") == 0) trace_all = 1;
      else if (strcmp(argv[i], "--quiet") == 0) trace = 0;
      else if (!exe_path) exe_path = argv[i];
    }
    uint32_t slab_mib = rt_scale_configure(&scale_cfg, g_console_mode);
    // A bad tape stops the launch here, not after minutes of boot.
    XnInputTape replay_tape = {0};
    if (record_input_path && replay_input_path) {
      fprintf(stderr, "FATAL: --record-input and --replay-input are mutually exclusive\n");
      return 2;
    }
    if (replay_input_path) {
      char tape_err[256];
      if (!xnInputTapeLoad(&replay_tape, replay_input_path, tape_err, sizeof tape_err)) {
        fprintf(stderr, "FATAL: --replay-input %s: %s\n", replay_input_path, tape_err);
        return 2;
      }
    }
    char derived_cache[PATH_MAX] = {0};
    if (!cache_dir || !*cache_dir) {
      if (!xnRepoPath(derived_cache, sizeof derived_cache, "caches/xnative"))
        snprintf(derived_cache, sizeof derived_cache, "caches/xnative");
      cache_dir = derived_cache;
    }
    // Check capture arguments before touching Metal or disk.
    char capture_v2_dir_norm[PATH_MAX] = {0};
    if (capture_v2_frame > 0ull && capture_spec != NULL) {
      fprintf(stderr, "FATAL: --capture-frame and --capture are mutually exclusive\n");
      return 2;
    }
    if (capture_v2_frame > 0ull && (!capture_dir || !*capture_dir)) {
      fprintf(stderr, "FATAL: --capture-frame requires --capture-dir <dir>\n");
      return 2;
    }
    if (capture_dir && *capture_dir && capture_v2_frame == 0ull && !capture_spec) {
      fprintf(stderr, "FATAL: --capture-dir requires --capture-frame <N> or --capture <spec>\n");
      return 2;
    }
    if (capture_v2_frame > 0ull && (self_test_thumb_dir || precompile_path)) {
      fprintf(stderr, "FATAL: --capture-frame cannot be combined with --self-test-thumb or --precompile\n");
      return 2;
    }
    if (capture_v2_frame > 0ull && stop_frame > 0ull && stop_frame < capture_v2_frame) {
      fprintf(stderr, "FATAL: --stop-frame (%llu) cannot be less than --capture-frame (%llu)\n",
              (unsigned long long)stop_frame, (unsigned long long)capture_v2_frame);
      return 2;
    }
    if (capture_v2_frame > 0ull) {
      if (rt_validate_capture_dir(capture_dir, cache_dir, capture_v2_dir_norm, sizeof capture_v2_dir_norm) != 0) {
        return 2;
      }
    }
    if (async_pso && (self_test_thumb_dir || precompile_path)) {
      fprintf(stderr, "FATAL: --async-pso requires a play session\n");
      return 2;
    }
    if (prewarm_path && (self_test_thumb_dir || precompile_path || !gfxWorklistSetPrewarm(prewarm_path))) {
      fprintf(stderr, "FATAL: --prewarm-pso requires a play session and a readable file of 1-8192 PSO_HINT hashes, one per line\n");
      return 2;
    }
    if (self_test_thumb_dir || precompile_path) {
      id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
      if (self_test_thumb_dir) {
        if (!dev) { fprintf(stderr, "FATAL: Metal GPU required for --self-test-thumb\n"); return 1; }
        mkdir_p(self_test_thumb_dir);
        int rc1 = xnThumbRunSelfTest((__bridge void *)dev, self_test_thumb_dir);
        int rc2 = rt_self_test_live_present_sink(dev, self_test_thumb_dir);
        return (rc1 == 0 && rc2 == 0) ? 0 : 1;
      }
      if (precompile_path) cache_dir = rt_fixed_cache_dir(cache_dir);
      mkdir_p(cache_dir);
      setenv("XNATIVE_CACHE_DIR", cache_dir, 1);
      if (!dev || ![dev supportsFamily:MTLGPUFamilyMetal4]) {
        fprintf(stderr, "FATAL: Metal 4 GPU required for --precompile\n");
        return 1;
      }
      return gfxWorklistPrecompileEx((__bridge void *)dev, precompile_path, cache_dir, precompile_jobs, NULL, NULL, NULL);
    }
    {  // Kid Mode: the CLI flags override the env; bleep is the default audio with --kid-mode
      char kid_err[1200];
      if (xn_config_kid_finish(&g_xn_config, kid_err, sizeof kid_err) < 0) {
        fprintf(stderr, "xnative: %s\n", kid_err);
        return 2;
      }
    }
    if (!exe_path) {
      fprintf(stderr, "usage: xnative_run <exe_path> [--window|--headless] [--hud off|minimal|compact|detailed] [--debug-title] [--kid-mode] [--kid-audio bleep|mute|off] [--kid-capture <dir>] [--kid-find-text] [--audio|--no-audio] [--root <G:\\ dir>] [--temp <T:\\ dir>] [--save-dir <dir>] [--cache <dir>] [--dump-frames <dir>] [--dump-frames-at [3d:]<f1,f2-f3,...>] [--dump-pso-worklist <path>] [--prewarm-pso <path>] [--async-pso|--sync-pso] [--live-pso-budget|--no-live-pso-budget] [--detach-residency|--no-detach-residency] [--hw-rt off|beside|only] [--precompile <path> [--jobs N]] [--auto-precompile|--no-auto-precompile] [--precompile-worklist <path>] [--stop-frame <N>] [--no-pace] [--keys <spec>] [--record-input <path>|--replay-input <path>] [--capture-frame <N> --capture-dir <dir>] [--counters-file <path>] [--frames-tsv <path>] [--thumbs <path>] [--events-dir <dir>] [--self-test-thumb <dir>] [--render-scale <f>] [--perf-mode <mode>] [--display-res <WxH>] [--frame-gen] [--fsr4] [--fsr4-mode lite-rg|lite|full-rg|full] [--fsr4-root <dir>] [--metalfx-present|--no-metalfx-present] [--metalfx-spatial] [--tso-none] [--trace-all] [--audit]\n");
      return 2;
    }
    if (memResidAttachWanted() && !detach_residency) {
      fprintf(stderr, "xnative: XNATIVE_RESID_ATTACH=1 needs --detach-residency, but this run has --no-detach-residency (or neither). "
                      "That mode already puts the lists on the queues and also stops the requests. Give one of the two, not both.\n");
      return 2;
    }
    if (enable_window < 0) enable_window = (dump_frames_dir == NULL && capture_v2_frame == 0ull) ? 1 : 0;
    if (enable_audio < 0)  enable_audio  = enable_window ? 1 : 0;
    if (enable_window) {
      id token = [[NSProcessInfo processInfo]
          beginActivityWithOptions:NSActivityUserInitiatedAllowingIdleSystemSleep | NSActivityLatencyCritical
                            reason:@"xnative runtime"];
      atomic_store(&g_runtime_activity, (void *)CFBridgingRetain(token));
      atexit(rt_end_activity);
    }
    char derived_root[512] = {0};
    if (!root_dir) {
      snprintf(derived_root, sizeof derived_root, "%s", exe_path);
      char *slash = strrchr(derived_root, '/');
      if (slash) *slash = '\0';
      root_dir = derived_root;
    }
    char derived_temp[PATH_MAX] = {0};
    if (!temp_dir || !*temp_dir) {
      if (!xnRepoPath(derived_temp, sizeof derived_temp, "data/t_drive"))
        snprintf(derived_temp, sizeof derived_temp, "data/t_drive");
      temp_dir = derived_temp;
    }
    if (save_dir && *save_dir) {
      // A folder that is new gets its name only with the whole start save in it: once it is there, no later start copies again.
      char fresh[PATH_MAX];
      const bool made = access(temp_dir, F_OK) != 0 && snprintf(fresh, sizeof fresh, "%s.seed-%d", temp_dir, (int)getpid()) < (int)sizeof fresh;
      const char *to = made ? fresh : temp_dir;
      mkdir_p(to);
      int bad = seed_save_snapshot(save_dir, to);
      if (!bad && made && rename(fresh, temp_dir)) bad = errno;
      if (bad) { rt_log("The start save could not be copied to %s, so the game does not start: %s", to, strerror(bad)); return 1; }
    }
    mkdir_p(temp_dir);
    cache_dir = rt_fixed_cache_dir(cache_dir);
    mkdir_p(cache_dir);
    setenv("XNATIVE_CACHE_DIR", cache_dir, 1);
    // a cache built by a different shader compiler is precompiled (window: progress UI) before anything boots.
    if (auto_precompile < 0) auto_precompile = enable_window ? 1 : 0;
    if (auto_precompile) {
      XnPrecompileCheck chk;
      if (gfxPrecompileCheck(cache_dir, auto_pc_wl, &chk) != 0) {
        fprintf(stderr, "[xnative] auto-precompile skipped: bad cache dir %s\n", cache_dir);
      } else if (chk.need == XN_PC_FRESH) {
        fprintf(stderr, "[xnative] shader cache up to date (gpuc=%.8s msc=%.8s v%u pack=%.8s)\n",
                chk.cur_gpuc_id, chk.cur_msc_id, chk.cur_stage_ver, "none");
      } else if (chk.need == XN_PC_NO_WORKLIST) {
        fprintf(stderr, "[xnative] auto-precompile skipped: no worklist in %s yet\n", cache_dir);
      } else {
        fprintf(stderr, "[xnative] shader cache %s: %s (gpuc %.8s -> %.8s, msc %.8s -> %.8s, v%u -> v%u, pack %.8s -> %.8s): "
                        "precompiling %s\n",
                chk.need == XN_PC_NO_STAMP ? "not stamped" : "stale", chk.reason,
                chk.prev_gpuc_id[0] ? chk.prev_gpuc_id : "none", chk.cur_gpuc_id,
                chk.prev_msc_id[0] ? chk.prev_msc_id : "none", chk.cur_msc_id,
                chk.prev_stage_ver, chk.cur_stage_ver, chk.prev_pack_sha, "none",
                chk.worklist_path);
        int pc_rc;
        @autoreleasepool {
          id<MTLDevice> pc_dev = MTLCreateSystemDefaultDevice();
          if (!pc_dev || ![pc_dev supportsFamily:MTLGPUFamilyMetal4]) {
            fprintf(stderr, "FATAL: Metal 4 GPU required for auto-precompile\n");
            return 1;
          }
          pc_rc = xnPrecompileRunUI((__bridge void *)pc_dev, &chk, cache_dir, precompile_jobs, !enable_window);
        }
        if (pc_rc == 130) {
          fprintf(stderr, "[xnative] auto-precompile cancelled; not launching (cache left unstamped)\n");
          return pc_rc;
        }
        if (pc_rc != 0) {
          fprintf(stderr, "[xnative] auto-precompile FAILED (rc=%d); not launching with a stale shader cache\n", pc_rc);
          return pc_rc;
        }
        fprintf(stderr, "[xnative] shader cache precompiled and stamped; launching\n");
      }
    }
    char default_wl[640];
    if (!worklist_out || !*worklist_out) {
      snprintf(default_wl, sizeof default_wl, "%s/worklist.xnw", cache_dir);
      worklist_out = default_wl;
    }
    gfxWorklistSetOutput(worklist_out);
    char archive_path[640];
    snprintf(archive_path, sizeof archive_path, "%s/pipelines", cache_dir);
    mkdir_p(archive_path);
    char crash_dir[512];
    snprintf(crash_dir, sizeof crash_dir, "%s/crash", temp_dir);
    mkdir_p(crash_dir);

    XnRuntime *rt = calloc(1, sizeof *rt);
    g_rt = rt;
    rt->trace = trace;
    rt->trace_all_calls = trace_all;
    rt->root_dir = root_dir;
    rt->temp_dir = temp_dir;
    rt->dump_frames_dir = dump_frames_dir;
    rt->stop_frame = stop_frame;
    rt->stop_after_load = rt_stop_after_load;
    rt->no_pace = no_pace;
    rt->async_pso = async_pso;
    rt->counters_file_path = counters_file;
    rt->frames_tsv_path = frames_tsv_file;
    rt->thumbs_path = thumbs_file;
    rt->events_dir = events_dir;
    if (capture_v2_frame > 0ull) {
      rt->capture_v2_frame = capture_v2_frame;
      snprintf(rt->capture_v2_dir_buf, sizeof rt->capture_v2_dir_buf, "%s", capture_v2_dir_norm);
      rt->capture_v2_dir = rt->capture_v2_dir_buf;
      atomic_store_explicit(&rt->capture_v2_phase, CAP_V2_PHASE_ARMED, memory_order_release);
    }
    pthread_rwlock_init(&rt->cap_v2_rwlock, NULL);
    pthread_mutex_init(&rt->cap_v2_pub_mu, NULL);
    pthread_mutex_init(&rt->cap_v2_gate_mu, NULL);
    pthread_cond_init(&rt->cap_v2_gate_cv, NULL);
    rt->cap_v2_gate_busy = 0;
    pthread_mutex_init(&rt->pso_refusal_flush_mu, NULL);
    pthread_cond_init(&rt->pso_refusal_flush_cv, NULL);
    rt->pso_refusal_flushes_closed = 0;
    rt->teardown_closed = 0;
    rt->pso_refusal_flushes_pending = 0u;
    xnComInitLanes(rt->com_lanes);
    if (thumbs_file && *thumbs_file) {
      const char *sl = strrchr(thumbs_file, '/');
      if (sl && sl > thumbs_file) {
        char tdir[512];
        size_t dl = (size_t)(sl - thumbs_file);
        if (dl < sizeof tdir) { memcpy(tdir, thumbs_file, dl); tdir[dl] = '\0'; mkdir_p(tdir); }
      }
    }
    if (events_dir && *events_dir) mkdir_p(events_dir);
    pthread_mutex_init(&rt->frames_tsv_mu, NULL);
    pthread_mutex_init(&rt->counters_io_mu, NULL);
    pthread_mutex_init(&rt->thumb_life_mu, NULL);
    pthread_mutex_init(&rt->tw_snap_mu, NULL);
    pthread_mutex_init(&rt->present_submit_mu, NULL);
    pthread_mutex_init(&rt->win_mu, NULL);
    pthread_mutex_init(&rt->mem_guard_mu, NULL);
    if (frames_tsv_file && *frames_tsv_file) {
      rt->frames_tsv_fp = fopen(frames_tsv_file, "wb");
      if (rt->frames_tsv_fp) {
        gfxFrontWriteFramesTsvHeader(rt->frames_tsv_fp);
        fflush(rt->frames_tsv_fp);
      } else {
        rt_log("WARN: could not open --frames-tsv %s", frames_tsv_file);
      }
    }
    if (dump_frames_at_spec && *dump_frames_at_spec) {
      // "3d:" first: the numbers are 3D frames, so two runs of one input tape dump the same moment.
      if (!strncmp(dump_frames_at_spec, "3d:", 3)) { rt->dump_frames_3d = 1; dump_frames_at_spec += 3; }
      char buf[512]; snprintf(buf, sizeof buf, "%s", dump_frames_at_spec);
      char *save = NULL;
      // Frames or ranges: 5440,5600-5700 (a flash lasts a frame or two, so a range is the only way to catch one).
      for (char *tok = strtok_r(buf, ",", &save); tok && rt->ndump_frames_at < 32; tok = strtok_r(NULL, ",", &save)) {
        char *end = NULL;
        uint64_t f = strtoull(tok, &end, 0), to = f;
        if (end && *end == '-') to = strtoull(end + 1, NULL, 0);
        if (f && to >= f) { rt->dump_frames_at[rt->ndump_frames_at] = f; rt->dump_frames_to[rt->ndump_frames_at++] = to; }
      }
    }
    rt->enable_window = enable_window;
    rt->enable_audio = enable_audio;
    rt->scale = scale_cfg;
    rt->sx_slab_mib = slab_mib;
    if (rt->scale.active) {
      char scale_banner[256];
      if (xnScaleFormatBanner(&rt->scale, scale_banner, sizeof scale_banner) > 0) {
        fprintf(stderr, "%s\n", scale_banner);
      }
    }
    g_wasapi.audio_enabled = enable_audio;
    if (dump_frames_dir) mkdir_p(dump_frames_dir);
    if (keys_spec) rt_parse_keys(rt, keys_spec);
    rt->input_tape = replay_tape;
    if (replay_tape.n)
      rt_log("[INPUT_TAPE] replaying %s (%zu events, last_f3d=%llu)", replay_input_path, replay_tape.n,
             (unsigned long long)replay_tape.ev[replay_tape.n - 1u].f3d);
    if (record_input_path) {
      int tape_errno = xnInputTapeRecOpen(&rt->input_rec, record_input_path);
      if (tape_errno) {
        fprintf(stderr, "FATAL: --record-input %s: %s\n", record_input_path, strerror(tape_errno));
        return 2;
      }
      rt_log("[INPUT_TAPE] recording -> %s", record_input_path);
    }
    pthread_mutex_init(&rt->dyn_mu, NULL);
    rt->com_mu = (os_unfair_lock)OS_UNFAIR_LOCK_INIT;
    pthread_mutex_init(&rt->thr_mu, NULL);
    pthread_mutex_init(&rt->cpm_mu, NULL);
    pthread_cond_init(&rt->cpm_cv, NULL);
    rt_maps_hold_init(rt);
    pthread_mutex_init(&rt->upload_ring_mu, NULL);

    rt->mtl_dev = MTLCreateSystemDefaultDevice();
    if (!rt->mtl_dev || ![rt->mtl_dev supportsFamily:MTLGPUFamilyMetal4]) {
      rt_log("FATAL: Metal 4 GPU required");
      return 1;
    }

    MemErr me = MEM_OK;
    rt->mem = memCreateWithResidency((__bridge void *)rt->mtl_dev, &me, detach_residency);
    if (rt->mem) memSetGpuFallback(rt->mem, 1);
    if (!rt->mem || me != MEM_OK) { rt_log("FATAL: memCreate (%d)", me); return 1; }
    // Scale the memory budget to the device's recommended working set.
    xnLedgerConfigurePressureBudget(memLedger(rt->mem), (uint64_t)[rt->mtl_dev recommendedMaxWorkingSetSize]);
    rt->tex = texCreate(rt->mem);
    // Shared linear textures always need the device's alignment, even when diagnostics are off.
    if (rt->tex)
      rt_lin_elig_setup(rt->mtl_dev, rt->mem);
    ExecConfig ec = {.queues = 8, .view_rows = 262144, .sampler_rows = 4096,
                     .fault = on_exec_fault, .ended = on_exec_ended, .mapped = on_mem_mapped, .premap = on_mem_premap,
                     .mapped_run = xnTexmemParts() & XN_TEXMEM_MAPS ? on_mem_mapped_run : NULL,
                     .map_acquire = on_mem_map_acquire, .map_release = on_mem_map_release, .ctx = rt,
                     .edit_queued = on_edit_queued,
                     .clock_hz = 1000000000ull, .archive = archive_path,
                     .scene_lod_bias = g_console_mode == 0x64u ? xnScaleSceneBias(&rt->scale) : 0.0f};
    if (gfxFramePacerInit(&rt->pacer, 0) != 0) { rt_log("FATAL: gfxFramePacerInit failed"); return 1; }
    ExecErr ee = EXEC_OK;
    { const char *gate = getenv("XNATIVE_MEMGATE"); g_xn_levels_check = xnTmGateEvery(gate, NULL) != 0; }   // before the first texture
    rt->exec = execCreate((__bridge void *)rt->mtl_dev, rt->mem, &ec, &ee);
    rt->maps_hold.exec = rt->exec;   // No request can be held until the executor is attached.
    if (!rt->exec || ee != EXEC_OK) { gfxFramePacerDestroy(&rt->pacer); rt_log("FATAL: execCreate (%d)", ee); return 1; }
    for (uint32_t pi = 0u; pi < GFX_PACER_RING_CAP; pi++) {
      rt->pace_fences[pi].rt = rt;
      rt->pace_fences[pi].cell = 0ull;
      rt->pace_fences[pi].fence = execFence(rt->exec, &rt->pace_fences[pi].cell);
      if (!rt->pace_fences[pi].fence) {
        execDestroy(rt->exec);
        gfxFramePacerDestroy(&rt->pacer);
        rt_log("FATAL: execFence(pacer[%u]) failed", pi);
        return 1;
      }
    }
    atomic_store_explicit(&g_exit_drain_exec, rt->exec, memory_order_release);
    if (xnExitDrainThreadStart(&g_exit_drain_thr, rt_exit_drain_crash, NULL) != 0)
      rt_log("WARN: [EXIT_DRAIN] no exit-drain thread: a crash exits without the drain");
    atexit(rt_exit_drain_atexit);
    if ((thumbs_file && *thumbs_file) || (events_dir && *events_dir)) {
      XnThumbCtx *th = xnThumbCreate((__bridge void *)rt->mtl_dev, thumbs_file, events_dir);
      if (th) {
        atomic_store_explicit(&rt->thumb, th, memory_order_release);
        execSetPresentSink(rt->exec, rt_present_sink, rt_present_size, rt);
        execSetPresentPairSink(rt->exec, rt_present_pair_sink, rt);
      } else {
        rt_log("WARN: xnThumbCreate failed; thumbnail/flash ring disabled");
      }
    }
    if (capture_spec) {
      XcapExtractSpec xspec; char xwhy[160] = {0};
      if (!xcapParseSpec(capture_spec, capture_dir, &xspec, xwhy)) {
        rt_log("FATAL: --capture: %s", xwhy);
        return 2;
      }
      rt->xcap = xcapExtractStart(rt->exec, rt->mem, &xspec, &rt->present_count);
      if (!rt->xcap) { rt_log("FATAL: xcapExtractStart failed"); return 1; }
    }
    if (rt->capture_v2_frame > 0ull) {
      execCaptureRetain(rt->exec, 1);
      rt_log("[CAPTURE_V2] armed for frame #%llu -> %s",
             (unsigned long long)rt->capture_v2_frame, rt->capture_v2_dir);
    }
    uint32_t scale_flags = xnScaleExecFlags(&rt->scale);
    if (slab_mib && (scale_flags & EXEC_SCALE_FRAME_GEN)) scale_flags |= EXEC_SCALE_FG_TITLES;
    if (scale_flags & EXEC_SCALE_FSR4) {
      execConfigureFsr4(rt->exec, rt->scale.fsr4_root, xnScaleFsr4ExecMode(&rt->scale));
      uint32_t rw, rh, uw, uh;
      rt_fsr4_prewarm_dims(&rt->scale, g_console_mode, &rw, &rh, &uw, &uh);
      execPrewarmFsr4(rt->exec, rw, rh, uw, uh);
    }
    execSetScaleFlags(rt->exec, scale_flags);
    // Both can be switched in the running game (xn_picture.h) where the game hands its picture to our upscaler: with a render size of ours, or with frame
    // generation from the start. Not without the menu: then nothing is made that a start without frame generation did not make before.
    {
      const char *menu = getenv("XNATIVE_GFX_MENU");
      const int started = (scale_flags & EXEC_SCALE_FRAME_GEN) != 0, live = rt->enable_window && rt->scale.render_scale_set && g_console_mode == 0x64u && !(menu && *menu == '0');
      g_xn_frame_gen = (uint32_t)started;
      if (started || live) (void)execSetFrameGenLive(rt->exec, EXEC_SCALE_FRAME_GEN | (slab_mib ? EXEC_SCALE_FG_TITLES : 0u));
      g_xn_upscaler_can = (scale_flags & EXEC_SCALE_FSR4) != 0;
      g_xn_upscaler = g_xn_upscaler_can ? XN_UP_FSR4 : XN_UP_APPLE;
    }
    texSetRun(rt->tex, on_tex_run, rt);
    texSetExecuted(rt->tex, on_tex_executed, rt);
    texSetRbEpoch(rt->tex, on_tex_rb_epoch, rt);         // stamp GPU writes with exec arrival epochs
    texSetRunScoped(rt->tex, on_tex_run_scoped, rt);     // producer-scoped fault readbacks 
    if (!rt_texmem_start(rt)) return 1;   // before any gfx device
    texSetWaitTicket(rt->tex, (void (*)(void *, uint64_t))execWaitTicket, rt->exec);
    texSetMapWake(rt->tex, (void (*)(void *))execPoke, rt->exec);   // wake exec on slot.busy release
    {   // before any gfx device (it reads them)
      // boot-initialized multi-page readback surfaces stay SharedLinear (direct reads, no demand
      // readbacks) until the 8th distinct GPU-use -> CPU-write ping-pong episode.
      enum { SL_KEEP_ON_WRITE = 8 };
      const uint32_t kw = texSetSlKeepOnWrite(rt->tex, SL_KEEP_ON_WRITE);
      rt_log("[SHARED_LIN] sl_keep_on_write=%u", kw);
      texSetSharedLinear(rt->tex, on_sl_wait, on_sl_detach, rt);
      execSetSharedLinHooks(rt->exec, on_sl_flip, on_sl_done, rt);
    }
    execKernels(rt->exec, texKernelSource());

    OsMemOps mops = osMemXn(rt->mem);
    osSpaceInit(&rt->space, &mops);

    // XNATIVE_X86_ORDER: who keeps x86's memory order. Unset: the translated code (ordered loads and stores). "hw": the processor, and the
    // code is plain. "ask": the code, on threads that ask for the processor's order as well (prices the switch itself). "auto" has become
    // "hw" or unset by now (xn_behind_restart, __wine_main). A thread that is refused ends the run, never a silent change back.
    const char *xord = getenv("XNATIVE_X86_ORDER");
    const bool order_hw = xord && strcmp(xord, "hw") == 0, order_ask = xord && strcmp(xord, "ask") == 0;
    if (xord && *xord && !order_hw && !order_ask) { rt_log("FATAL: XNATIVE_X86_ORDER=%s: hw or ask", xord); return 2; }
    if (order_hw && tso_none) { rt_log("FATAL: --tso-none and XNATIVE_X86_ORDER=hw exclude each other"); return 2; }
    cpu_config ccfg = {
      .cache_size = 384u * 1024u * 1024u,
      .slab_size = 96u * 1024u * 1024u,
      .tso = tso_none ? CPU_TSO_NONE : order_hw ? CPU_TSO_HW : CPU_TSO_ELIDED,
      .ask_order = order_ask,
      .tso_rcpc = !tso_none,
      .tso_split_vec = !tso_none,
      .fault_mode = CPU_FAULT_MACH,
      .try_store8 = rt_try_store8,
      .try_store64 = rt_try_store64,
      .try_scalar = rt_try_scalar,
      .store_ctx = rt,
      .lazy_unknown = true,
    };
    cpu_error cerr = {0};
    rt->aot = cpu_aot_create(&ccfg, &cerr);
    if (!rt->aot) { rt_log("FATAL: cpu_aot_create: %s", cerr.msg); return 1; }
    rt_log("[X86_ORDER] %s", order_hw ? "kept by the processor, plain code" : order_ask ? "kept by the code, processor's order asked for as well" : tso_none ? "NOT KEPT (--tso-none)" : "kept by the code");
    { const char *e = getenv("XNATIVE_MEMGATE"); g_hand_on = e && (e[0] == '1' || e[0] == '3'); }
    cpu_aot_set_fault_cb(rt->aot, rt_fault_cb, rt);
    // Create M30Glue (HostRt + Win32 + EH + TLS + DirectStorage + GameInput + Audio)
    // Use unified CPU+GPU memory ops so all XMemMapUserPhysicalPages / VirtualAlloc / heap pages
    // are mirrored into Metal's sparse GPU buffer at the exact same guest VA!
    OsMemOps unified_mops = {rt, rt_mem_reserve, rt_mem_release, rt_mem_commit, rt_mem_protect,
                             rt_mem_begin, rt_mem_end, rt_mem_query, rt_mem_read, rt_mem_write};
    HostPhysOps unified_phys = {rt, rt_phys_pages, rt_phys_free, rt_phys_map, rt_phys_scatter,
                                rt_phys_page_at, rt_phys_decommit};
    M30GlueConfig gcfg;
    memset(&gcfg, 0, sizeof gcfg);
    gcfg.mem = unified_mops;
    gcfg.try_move = rt_mem_try_move;
    gcfg.try_fill = rt_mem_try_fill;
    gcfg.space = &rt->space;
    gcfg.phys = unified_phys;
    gcfg.cpu = (HostCpuOps){.ctx = rt, .call = rt_cpu_call};
    gcfg.eh_cbs = (OsEhCallbacks){
      .user_ctx = rt,
      .call_filter = rt_eh_filter,
      .call_finally = rt_eh_finally,
      .call_dtor = rt_eh_dtor,
      .call_catch = rt_eh_catch,
    };
    gcfg.trap = on_host_trap; gcfg.trap_ctx = rt;
    gcfg.exit = on_host_exit; gcfg.exit_ctx = rt;
    gcfg.log = on_host_log; gcfg.log_ctx = rt;
    gcfg.drive_g_root = root_dir;
    gcfg.drive_t_root = temp_dir;
    gcfg.drive_d_root = root_dir;
    gcfg.drive_c_root = temp_dir;
    // The title compares its first argument with -skipToIIS and then leaves out its opening movie (title+0x2216265).
    // XNATIVE_SKIP_INTRO=1 passes it, for test flights; off by default.
    const char *skip_intro = getenv("XNATIVE_SKIP_INTRO");
    const bool skip = skip_intro && !strcmp(skip_intro, "1");
    gcfg.command_line = skip ? "game_scarlett_master.exe -skipToIIS" : "game_scarlett_master.exe";
    if (skip) rt_log("[SKIP_INTRO] on: %s", gcfg.command_line);
    gcfg.assume_abi = 1;

    OsErr oe = OS_OK;
    rt->glue = m30GlueCreate(&gcfg, &oe);
    if (!rt->glue || oe != OS_OK) { rt_log("FATAL: m30GlueCreate (%s)", osErrName(oe)); return 1; }

    // Register ALL HostRegistry thunks in cpu_aot (with direct arm64 fast math & safe fast mem* thunks!)
    int fast_math_on = !rt->trace_all_calls;
    memSetTitleCopy(xnDirectRead, xnDirectMove);
    g_xn_host_direct = 1u;   // mem.h: our functions read and write the title's memory as its own code does
    int fast_mem_on = !rt->trace_all_calls;
    HostRegistry *reg = hostRegistry(m30GlueHostRt(rt->glue));
    uint32_t nentries = hostCount(reg);
    uint32_t fast_math = 0, fast_mem = 0, registered = 0;
    for (uint32_t i = 0; i < nentries && i < 4096; i++) {
      const HostThunkEntry *e = hostEntry(reg, i);
      if (!e || !e->va || (e->flags & HOST_F_DATA)) continue;
      M30Provider prov = M30_PROV_TASK_L;
      (void)m30GlueEntryStatus(rt->glue, i, &prov);
      uint8_t full_xmm = (uint8_t)(
          prov == M30_PROV_TASK_M_EH ||
          (e->flags & HOST_F_HOOK) != 0 ||
          (e->dll && strcasecmp(e->dll, "msvcp140.dll") == 0) ||
          (e->name && (strcmp(e->name, "__intrinsic_setjmp") == 0 ||
                       strcmp(e->name, "longjmp") == 0 ||
                       strcmp(e->name, "__RTDynamicCast") == 0 ||
                       strncmp(e->name, "Rtl", 3) == 0 ||
                       strstr(e->name, "Exception") != NULL ||
                       strstr(e->name, "Context") != NULL)));
      g_glue_bindings[i] = (GlueThunkBinding){
          .rt = rt, .va = e->va, .entry_idx = i,
          .is_wait = (uint8_t)(e->name && (strncmp(e->name, "WaitFor", 7) == 0 ||
                                           strncmp(e->name, "SleepConditionVariable", 22) == 0)),
          .full_xmm = full_xmm};
      if (fast_math_on && rt_try_register_fast_math(rt->aot, e)) {
        fast_math++;
      } else if (fast_mem_on && e->name && e->dll &&
                 (strcasecmp(e->dll, "vcruntime140.dll") == 0 || strcasecmp(e->dll, "vcruntime140_1.dll") == 0) &&
                 (strcmp(e->name, "memcpy") == 0 || strcmp(e->name, "memmove") == 0 ||
                  strcmp(e->name, "memset") == 0 || strcmp(e->name, "memcmp") == 0)) {
        cpu_fast3_fn f3 = (strcmp(e->name, "memset") == 0) ? fast_v_memset
                        : (strcmp(e->name, "memcmp") == 0) ? fast_v_memcmp
                                                           : fast_v_memcpy;
        cpu_aot_add_thunk_fast3(rt->aot, e->va, f3, &g_glue_bindings[i]);
        fast_mem++;
      } else {
        cpu_aot_add_thunk2(rt->aot, e->va, glue_thunk_trampoline, &g_glue_bindings[i]);
      }
      registered++;
    }
    rt_log("registered %u host thunks in cpu_aot (%u fast math, %u fast mem)", registered, fast_math, fast_mem);

    // Load main executable + shipped middleware DLLs from package root
    const char *exe_name = strrchr(exe_path, '/');
    exe_name = exe_name ? exe_name + 1 : exe_path;
    if (rt_kid_start(rt) < 0) return 1;
    OsModule *title = load_pe_file(rt, exe_path, exe_name);
    if (!title) return 1;
    rt->title_base = title->base;
    OsExport xhooks = {0};
    if (osExportByName(&title->img, "__XMemAllocationHooks__", &xhooks, NULL) == OS_OK && xhooks.rva) {
      rt->xmem_hooks_va = title->base + xhooks.rva;
      rt_log("found __XMemAllocationHooks__ @ 0x%llx (rva=0x%x)",
             (unsigned long long)rt->xmem_hooks_va, xhooks.rva);
    }
    if (!rt_title_install(rt)) return 1;   // before any title code is translated
    stream_keep_install(rt);
    rt_pool_install(rt);
    rt_freed_install(rt);
    if (!rt_waketrace_install() || !rt_skip_install() || !rt_looks_install(rt) || !rt_control_install(rt)) return 1;
    rt_gm_install(rt);
    if (getenv("XNATIVE_FIXED_STEP") && atoi(getenv("XNATIVE_FIXED_STEP"))) {
      g_fixed_step = 1;
      hostFixedStep(rt->title_base, 0);   // the seeds from the start, the step from the first 3D frame
      rt_log("[FIXED_STEP] armed: comparisons only, the game runs slow below 30 FPS");
    }
    int sx_scale_fg = (g_console_mode == 0x64u) &&
                      (rt->scale.render_scale_set || rt->scale.frame_gen > 0);
    if (rt->scale.render_scale_set || sx_scale_fg) {
      // Series X defaults to TAA2. The picker and render size must agree
      // with the native display descriptor before the first frame.
      // Series S needs only the render size: its picker returns FSR already.
      static const char pick[] = "\x48\x83\xec\x28\x80\x3d\x6d\xf0\x3a\x07\x00";
      static const char render[] = "\x41\x56\x56\x57\x53\x48\x83\xec\x28\x44\x89\xcb"
                                   "\x4c\x89\xc6\x48\x89\xd7\x49\x89\xce";
      if (!scale_signature(rt, 0x28ef680, render, sizeof render - 1) ||
          (sx_scale_fg && !scale_signature(rt, 0x7e93f0, pick, sizeof pick - 1))) {
        rt_log("[SCALE] upscaler signature mismatch, skipping scale hooks");
        if (slab_mib) return 1;
      } else {
        if ((slab_mib && !sx_install_display(rt)) ||
            (sx_scale_fg && cpu_aot_add_thunk2(rt->aot, title->base + 0x7e93f0, dyn_upscaler_picker_fsr, rt) != CPU_OK) ||
            cpu_aot_add_thunk2(rt->aot, title->base + 0x28ef680, dyn_fsr_render_size_override, rt) != CPU_OK) {
          rt_log("FATAL: scale hook signature or registration failed");
          return 1;
        }
        rt_log("[SCALE] opt-in hooks armed: render-size%s%s", sx_scale_fg ? ", Series X FSR picker" : "",
               slab_mib ? ", display and backbuffer budget" : "");
        if (sx_scale_fg && rt->scale.frame_gen > 0 && !slab_mib)
          rt_log("[SCALE] one-plane FG can warp UI. Use --display-res 1080p or 1440p for a separate HUD");
      }
    }

    kid_install_text_hooks(rt, title);

    if (xnStreamGovEnabled(getenv("XNATIVE_STREAM_GOVERNOR"))) {
      static const char sg_sig[] = "\x45\x85\xc0\x74\x2c";
      if (!scale_signature(rt, XN_STREAM_GOV_RVA, sg_sig, sizeof sg_sig - 1)) {
        rt_log("[STREAM_GOV] signature mismatch at +0x%x, skipping", XN_STREAM_GOV_RVA);
      } else if (cpu_aot_add_thunk2(rt->aot, title->base + XN_STREAM_GOV_RVA, dyn_tex_stream_band_gov, rt) != CPU_OK) {
        rt_log("[STREAM_GOV] thunk registration failed at +0x%x, skipping", XN_STREAM_GOV_RVA);
      } else {
        g_stream_gov_armed = 1;
        rt_log("[STREAM_GOV] armed at +0x%x (tex_stream_band_from_thresholds)", XN_STREAM_GOV_RVA);
      }
    }

    static const char *const kSidecars[] = {
      "XboxBvhBuilder.dll",
      "Bink2Scarlett.dll",
      "libHttpClient.GDK.dll",
      "XCurl.dll",
    };
    for (size_t i = 0; i < sizeof kSidecars / sizeof *kSidecars; i++) {
      char p[512];
      snprintf(p, sizeof p, "%s/%s", root_dir, kSidecars[i]);
      if (access(p, R_OK) != 0) continue;
      OsModule *side = load_pe_file(rt, p, kSidecars[i]);
      if (side && strcmp(kSidecars[i], "Bink2Scarlett.dll") == 0) bink_install_null_fb_guard(rt, side);
    }

    // Bind ALL imports across all loaded modules!
    OsBindOpts bopts = {
      .import_flags = 0,
      .host = {.ctx = rt, .resolve = rt_resolve},
      .bind_delay = 0,
    };
    OsImportTable itab = {0};
    OsDiag diag = {0};
    oe = osBind(&rt->space, &bopts, &itab, &diag);
    if (oe != OS_OK) {
      rt_log("FATAL: osBind failed (%s): %s (unresolved=%u)", osErrName(oe), diag.text, itab.unresolved);
      return 1;
    }
    rt_log("osBind OK: %u total import slots bound (0 unresolved, %u dynamic/console thunks created)",
           itab.n, rt->ndyn);
    install_xbox_bvh_hooks(rt, &itab);
    osImportFree(&itab);

    // Initialize PEB, TLS indices, main thread 4 MiB guest stack + TEB/GS!
    if (osTlsAssign(&rt->space, &diag) != OS_OK) { rt_log("FATAL: osTlsAssign: %s", diag.text); return 1; }
    if (osProcessInit(&rt->space, title, &diag) != OS_OK) { rt_log("FATAL: osProcessInit: %s", diag.text); return 1; }

    uint64_t stack_bytes = 4ull * 1024ull * 1024ull;
    uint64_t stack_va = 0;
    if (memReserve(rt->mem, 0, stack_bytes, MEM_PAGE, MEM_LO, MEM_HI, &stack_va) != MEM_OK ||
        memCommit(rt->mem, stack_va, stack_bytes, MEM_R | MEM_W, 0) != MEM_OK) {
      rt_log("FATAL: allocate main stack"); return 1;
    }

    pthread_t hb_thr;
    if (!rt_bg_worker_try_enter(rt)) {
      rt_log("FATAL: teardown closed before heartbeat start");
      return 1;
    }
    int hb_rc = pthread_create(&hb_thr, NULL, rt_heartbeat_thread, rt);
    if (hb_rc != 0) {
      rt_bg_worker_leave(rt);
      rt_log("FATAL: pthread_create(rt_heartbeat_thread) failed: %s", strerror(hb_rc));
      return 1;
    }
    pthread_detach(hb_thr);

    // Host crash backtrace logger (fires only after Mach EXC_BAD_ACCESS rejects a real host fault).
    {
      struct sigaction csa;
      memset(&csa, 0, sizeof csa);
      csa.sa_flags = SA_SIGINFO | SA_RESETHAND;
      csa.sa_sigaction = on_host_crash;
      sigaction(SIGSEGV, &csa, NULL);
      sigaction(SIGBUS, &csa, NULL);
      sigaction(SIGABRT, &csa, NULL);
    }

    // Clean SIGINT/SIGTERM cache flush via GCD signal sources (never flush inside raw signal handler).
    signal(SIGINT, SIG_IGN);
    signal(SIGTERM, SIG_IGN);
    dispatch_queue_t sig_q = dispatch_queue_create("xnative.signals", DISPATCH_QUEUE_SERIAL);
    dispatch_source_t sig_int = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGINT, 0, sig_q);
    dispatch_source_t sig_term = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, sig_q);
    static _Atomic int sig_flushing = 0;
    void (^on_sig)(void) = ^{
      if (atomic_exchange(&sig_flushing, 1)) return;
      atomic_store(&rt->stopping, 1);
      gfxFramePacerShutdown(&rt->pacer);
      rt_capture_v2_unblock_on_abort(rt);
      rt_capture_v2_wait_not_recording(rt, 3000u);
      int cap_incomp = rt_capture_v2_fence_publish_on_teardown(rt, "signal received");
      rt_log("signal received — flushing pipeline cache and exiting cleanly...");
      (void)rt_pso_refusal_flush_drain(rt, 2000u, 0);
      rt_drain_and_detach_present(rt);
      rt_flush_front_counters(rt, "signal", 1);
      rt_destroy_thumb(rt);
      g_wasapi.started = 0;
      if (rt->exec) execCacheFlush(rt->exec);
      rt_log("pipeline cache flushed.");
      int sig_rc = atomic_load_explicit(&rt->exit_code, memory_order_acquire);
      if (!sig_rc && cap_incomp) sig_rc = 1;
      rt_exit_drain("signal", XN_EXIT_DRAIN_MS);
      rt_log_mem_breakdown(rt, "signal");   // the exit X-ray (after the drain: a wedged ra.coh cannot skip it)
      fflush(stderr); fflush(stdout);
      rt_saves_finish(5000u);   // one the game began since the drain
      _exit(sig_rc);
    };
    dispatch_source_set_event_handler(sig_int, on_sig);
    dispatch_source_set_event_handler(sig_term, on_sig);
    dispatch_resume(sig_int);
    dispatch_resume(sig_term);

    // Start the memory guard only after the startup checks succeed.
    rt_start_mem_guard(rt);

    if (rt->capture_v2_frame == 1ull) {
      // Frame 1 has no prior frame 0 PresentX; shut execGate(1) before publishing GATED
      // (bounded by CAP_V2_GATE_WATCHDOG_SEC in rt_heartbeat_thread).
      if (rt_capture_v2_enter_gated(rt)) {
        rt_log("[CAPTURE_V2] gated executor before frame #1 (watchdog=%us)", (unsigned)CAP_V2_GATE_WATCHDOG_SEC);
      }
    }

    XnGuestMainArgs gm = {.rt = rt, .title = title, .stack_va = stack_va, .stack_bytes = stack_bytes};
    if (rt->enable_window) {
      XnWindow *w_new = xnWindowCreate((__bridge void *)rt->mtl_dev, 1920, 1080,
                                       "xnative",
                                       &rt->live_input, &rt->stopping, xnFrameGenOn());
      if (w_new) {
        rt_gm_window(w_new);
        rt_hud_window(rt, w_new);
        xnWindowSetHudMode(w_new, g_xn_config.hud_mode);
        xnWindowSetDebugTitle(w_new, g_xn_config.debug_title);
        const double headroom = xnWindowHdrHeadroom(w_new);
        if (headroom > 1.0) {
          const uint32_t paper = xnHdrPaperStart(getenv("XNATIVE_HDR_PAPER_WHITE"));
          rt->hdr_nits = xnHdrPeak(headroom, paper);
          rt_log("[HDR] on: the screen can go to %.1f times white, white is %u nits of the game, the game is told %.0f", headroom, paper, (double)rt->hdr_nits);
        } else if (xnHdrAsked(getenv("XNATIVE_HDR"))) rt_log("[HDR] asked for, but this screen has no headroom above white: SDR");
        if (rt->scale.display_res_set && !rt->scale.metalfx_present) {
          xnWindowSetMaxDrawableSize(w_new, rt->scale.display_w, rt->scale.display_h);
          rt_log("[WINDOW] drawable capped to %ux%u (DCP Retina scale; --metalfx-present for native backing)",
                 rt->scale.display_w, rt->scale.display_h);
        }
        pthread_mutex_lock(&rt->win_mu);
        rt->win = w_new;
        atomic_store_explicit(&rt->has_window_flag, 1, memory_order_release);
        pthread_mutex_unlock(&rt->win_mu);
        gfxFramePacerSetHasWindow(&rt->pacer, 1);
        if (xnFrameGenOn()) {
          gfxFramePacerSetDecoupleHandoff(&rt->pacer, 1);
        }
        execSetPresentSink(rt->exec, rt_present_sink, rt_present_size, rt);
        execSetPresentPairSink(rt->exec, rt_present_pair_sink, rt);
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 8u * 1024u * 1024u);
        pthread_attr_set_qos_class_np(&attr, QOS_CLASS_USER_INTERACTIVE, 0);
        pthread_t guest_thr;
        pthread_create(&guest_thr, &attr, rt_guest_main, &gm);
        pthread_attr_destroy(&attr);
        pthread_detach(guest_thr);
        xnWindowRunLoop(w_new, rt_overlay_stats, rt);
        atomic_store(&rt->stopping, 1);
        gfxFramePacerShutdown(&rt->pacer);
        // Reopen capture gate BEFORE fencing present_submit_mu so guest_thr never deadlocks on a gated fence (B3).
        rt_capture_v2_unblock_on_abort(rt);
        rt_capture_v2_wait_not_recording(rt, 3000u);
        atomic_store(&g_clean_exit, 1);
        int cap_incomp = rt_capture_v2_fence_publish_on_teardown(rt, "window exited");
        rt_stop_mem_guard(rt);
        g_wasapi.started = 0;
        wasapi_out_stop();
        // Fence off any concurrent in-flight PresentX submission section before draining & detaching
        // (capture-v2 recording phase is already drained above via rt_capture_v2_wait_not_recording).
        pthread_mutex_lock(&rt->present_submit_mu);
        pthread_mutex_unlock(&rt->present_submit_mu);
        (void)rt_pso_refusal_flush_drain(rt, 2000u, 0);
        rt_drain_and_detach_present(rt);
        rt_flush_front_counters(rt, "window-exit", 1);
        rt_destroy_thumb(rt);
        if (rt->exec) execCacheFlush(rt->exec);
        rt_exit_drain("window closed", XN_EXIT_DRAIN_MS); // before the window goes: the show queue may wait on it
        rt_log_mem_breakdown(rt, "window-exit");   // the exit X-ray (after the drain, as at a signal)
        pthread_mutex_lock(&rt->win_mu);
        XnWindow *w_dead = rt->win;
        XnMacGameControllerBridge *pads = rt->pads;
        rt->pads = NULL;
        rt->win = NULL;
        atomic_store_explicit(&rt->has_window_flag, 0, memory_order_release);
        pthread_mutex_unlock(&rt->win_mu);
        xnativeGameInputMacBridgeStop(pads);
        if (w_dead) xnWindowDestroy(w_dead);
        int w_rc = atomic_load_explicit(&rt->exit_code, memory_order_acquire);
        if (!w_rc && cap_incomp) w_rc = 1;
        rt_kid_stop(rt);  // the codecs and text thunks let go first; flushes a capture
        rt_saves_finish(5000u);   // one the game began since the drain
        _exit(w_rc);
      }
    }
    gm.defer_exit_logs = 1;
    rt_guest_main(&gm);
    atomic_store_explicit(&rt->stopping, 1, memory_order_release);
    gfxFramePacerShutdown(&rt->pacer);
    // Cancel & drain GCD signal sources BEFORE tearing down runtime state, exec, or mutexes.
    dispatch_source_cancel(sig_int);
    dispatch_source_cancel(sig_term);
    dispatch_sync(sig_q, ^{});

    // Close Win32 thread creation and COM/refusal/guest-worker/bg-worker
    // admission FIRST, and drain ALL workers & pending refusal flushes under one bounded 2s window.
    // If ANY worker or refusal logger remains live past 2s, exit IMMEDIATELY with _exit(rc_wd)
    // using only atomic loads (zero blocking I/O, zero execCacheFlush, zero destructive teardown).
    int pso_exec_drained = rt_pso_refusal_flush_drain(rt, 2000u, 1);
    if (!pso_exec_drained) {
      int rc_wd = atomic_load_explicit(&rt->exit_code, memory_order_acquire);
      if (!rc_wd && rt->capture_v2_frame != 0ull &&
          (!atomic_load_explicit(&rt->capture_v2_done, memory_order_acquire) ||
           atomic_load_explicit(&rt->capture_v2_failed, memory_order_acquire))) {
        rc_wd = 1;
      }
      if (!rc_wd && rt->xcap && (!xcapExtractDone(rt->xcap) || xcapExtractFailed(rt->xcap))) {
        rc_wd = 1;
      }
      rt_input_tape_close(rt);
      rt_exit_drain("worker drain watchdog", XN_EXIT_DRAIN_MS); // bounded; only exec/mem locks, each tried for 0.5 s at most
      _exit(rc_wd);
    }
    if (gm.entry_log[0]) rt_log("%s", gm.entry_log);
    if (gm.stop_stack_log[0]) rt_log("%s", gm.stop_stack_log);

    cpu_stats cs = {0};
    cpu_aot_stats(rt->aot, &cs);
    rt_log("SUMMARY: thunks=%llu traps=%llu faults=%llu regions=%llu blocks=%llu guest_insns=%llu slabs=%llu audio_f=%llu apeak=%u.%03u anz=%llu",
           (unsigned long long)rt_total_thunks(rt),
           (unsigned long long)atomic_load(&rt->total_traps),
           (unsigned long long)atomic_load(&rt->total_faults),
           (unsigned long long)cs.regions, (unsigned long long)cs.blocks,
           (unsigned long long)cs.guest_insns, (unsigned long long)cs.slabs,
           (unsigned long long)atomic_load_explicit(&g_wasapi.frames_written, memory_order_relaxed),
           atomic_load_explicit(&g_wasapi.peak_milli, memory_order_relaxed) / 1000u,
           atomic_load_explicit(&g_wasapi.peak_milli, memory_order_relaxed) % 1000u,
           (unsigned long long)atomic_load_explicit(&g_wasapi.nonzero_blocks, memory_order_relaxed));
    rt_drain_and_detach_present_ex(rt, 0); // teardown goes on to execDestroy, which drains itself
    rt_flush_front_counters(rt, "exit", 1);
    rt_destroy_thumb(rt);
    rt_log_mem_breakdown(rt, "exit");   // the exit X-ray (workers are joined; before the teardown frees anything)
    rt_texmem_report(rt);

    // Clean shutdown (release COM factories & workers BEFORE m30GlueDestroy / memDestroy!)
    rt_kid_stop(rt);
    xnXmaDestroy(atomic_exchange(&g_acp.xma, NULL));
    xnXapuDestroy(atomic_exchange(&g_xapu, NULL));
    g_wasapi.started = 0;
    wasapi_out_stop();
    rt_maps_hold_pump(rt, 1);    // every held unmap goes to MAPS before the drain below
    rt_maps_epoch_report(rt, "teardown");
    xnTmGameStop(rt->tm);        // its worker releases cached textures too; it never waits for the GPU
    rt_view_rows_quiesce();   // no async step may run into the drain below
    if (rt->inner_gfx_dev) {
      XnRa *ra = gfxDeviceRa(rt->inner_gfx_dev);
      if (ra) {
        uint64_t ptr_stk[256];
        XnRaPtrList list = {0};
        if (xn_ra_placed_drain_all(ra, ptr_stk, 256u, &list) == XN_RA_OK) {
          for (uint32_t i = 0; i < list.count; i++) {
            GfxXsResource *r = (GfxXsResource *)(uintptr_t)list.ptrs[i];
            if (r) r->v->Release(r);
          }
          xn_ra_ptr_list_free(&list);
        }
      }
    }
    if (rt->host_ds_factory) { rt->host_ds_factory->v->Release(rt->host_ds_factory); rt->host_ds_factory = NULL; }
    if (rt->host_gameinput)  { rt->host_gameinput->v->Release(rt->host_gameinput); rt->host_gameinput = NULL; }
    if (rt->host_xaudio2)    { rt->host_xaudio2->v->Release(rt->host_xaudio2); rt->host_xaudio2 = NULL; }
    free(rt->com_entries);
    m30GlueDestroy(rt->glue);
    osSpaceDestroy(&rt->space);
    cpu_aot_destroy(rt->aot);
    memDecommit(rt->mem, stack_va, stack_bytes); memRelease(rt->mem, stack_va, stack_bytes);
    execDrain(rt->exec);
    int cap_rc = 0;
    if (rt->xcap) {
      int failed = xcapExtractFailed(rt->xcap);
      int done = xcapExtractDone(rt->xcap);
      xcapExtractStop(rt->xcap);
      rt->xcap = NULL;
      if (failed || !done) {
        rt_log("FATAL: --capture did not complete cleanly (done=%d failed=%d)", done, failed);
        cap_rc = 1;
      }
    }
    if (rt_capture_v2_fence_publish_on_teardown(rt, "exited")) cap_rc = 1;
    rt_stop_mem_guard(rt);
    void *inner_gfx = atomic_load_explicit(&rt->inner_gfx_dev, memory_order_acquire);
    if (inner_gfx) gfxDeviceQuiescePsoWorkers(inner_gfx);
    atomic_store_explicit(&g_exit_drain_exec, NULL, memory_order_release); // EXIT-DRAIN: exec is going away
    execRbReport(rt->exec, "guest exit");
    rt_maps_origin_report("guest exit");
    rt_alarms_report();
    rt_com_places_report(rt, "guest exit");   // before rt goes: the exit drain finds it done
    texLinEligReport("guest exit");
    rt_shared_lin_report("guest exit");
    xnProfReadbackSplitReport("guest exit");
    xnFltHistReport("guest exit");
    xnRbDiagReport("guest exit");
    xnAuditReport("guest exit");
    gfxDiscardReport("guest exit");
    gfxDeferResQuiesce();                      // drain background defer_res before exec/tex/mem destroy
    xnTmGameDestroy(rt->tm);   // drained; the title's threads and the gfx workers are gone
    rt->tm = NULL;
    execDestroy(rt->exec);
    rt->exec = NULL;
    gfxFramePacerDestroy(&rt->pacer);
    pthread_mutex_destroy(&rt->present_submit_mu);
    pthread_mutex_destroy(&rt->win_mu);
    pthread_mutex_destroy(&rt->mem_guard_mu);
    pthread_cond_destroy(&rt->pso_refusal_flush_cv);
    pthread_mutex_destroy(&rt->pso_refusal_flush_mu);
    pthread_cond_destroy(&rt->cap_v2_gate_cv);
    pthread_mutex_destroy(&rt->cap_v2_gate_mu);
    pthread_mutex_destroy(&rt->cap_v2_pub_mu);
    pthread_rwlock_destroy(&rt->cap_v2_rwlock);
    rt_pool_stop();
    texDestroy(rt->tex);
    memDestroy(rt->mem);
    int rc = atomic_load(&rt->exit_code);
    if (cap_rc && !rc) rc = cap_rc;
    free(rt);
    return rc;
  }
}
