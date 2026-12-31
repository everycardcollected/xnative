// XNATIVE_CONTROL=<file>: one running game driven by a command file (xn_control.h), with scenes (xn_scene.h).
// Included once by xnative_run.m. Off, it costs one branch per present and no guest hook is installed.
//
// Threads: rt_control_tick runs on the present thread. Script natives may only run on a script thread, so the scene is
// ticked from a hook at the entry of PLAYER_PED_ID, which scripts call all the time. g_scene_mu covers g_scene; the
// present thread never waits for it for longer than 100 ms, in case a native ever waits for a present.
#include "xn_control.h"
#include "xn_scene.h"
#include "xn_title_patch.h"

static bool rt_tp_read(void *ctx, uint32_t rva, void *dst, uint32_t n);   // xnative_title.inc
static int rt_gm_control(const char *name, double v);   // xnative_gfxmenu.inc
static int rt_hud_control(XnRuntime *rt, const char *name, double v);   // xnative_hud.inc
static void rt_hud_place(const float player[3], const float camera[3]);
static XnControl g_ctl;
static int g_ctl_on;
static _Atomic int g_ctl_quit, g_ctl_dump;
static uint32_t g_blast_force = 1;      // dyn_blast_hook
static uint32_t g_ctl_dump_left;          // set DUMP_NEXT N: save each of the next N frames, also while a scene plays
static XnScene g_scene;
static pthread_mutex_t g_scene_mu = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_scene_smooth = 0;       // 3: as 2, also in rides with "carry". 2: also before the scripts, in every game frame. 1: only in calls of script functions. 0: the camera moves only in calls of PLAYER_PED_ID, by the clock on the wall
static _Atomic int g_scene_live;          // a scene job was given: the hook does nothing before that
static _Thread_local int tls_scene_in;    // natives called by the scene pass through the hook
static uint64_t g_settle_until, g_settle_seen, g_settle_quiet;   // present thread: the running "settle"
static XnCtlReady g_ready;                                       // present thread: the running "ready"

static bool g_scene_free;   // present thread: "scene roll" plays while the script goes on; "scene join" waits for its end

static uint32_t g_pd_ask, g_pd_bad;   // PASS_DUMP: pass_dump_live, xnative_d3d12_bridge.inc; COLOUR_DUMP: that many of them by themselves, each after a picture with broken pixels
static uint32_t g_tw_req;   // TWICE: pass_twice_live, xnative_d3d12_bridge.inc

// Switches a script may set. The place that reads one must take each frame's value once, or the arms mix.
typedef struct { const char *name; uint32_t *v; double lo, hi; } XnCtlSwitch;
extern uint32_t g_xn_fixed_check, g_xn_fixed_wrong, g_xn_bind_check, g_xn_quick_bind, g_xn_form_facts, g_xn_rt_fix, g_xn_ray_own, g_xn_fixed_shaders, g_xn_text_facts, g_xn_fixed_lo, g_xn_fixed_hi, g_xn_write_view;       // exec_metal.m
extern uint32_t g_xn_hang_names, g_xn_waves, g_xn_rt_split, g_xn_boom_jobs, g_xn_boom_skip, g_xn_boom_list, g_xn_boom_dice, g_xn_boom_thin, g_xn_lamp_turns, g_xn_lamp_min;                                                                          // exec_waves.inc
extern uint32_t g_xn_edit_runs;   // xnative_run.m
extern uint32_t g_xn_as_check;   // gfx_queue.c
extern const uint32_t *_Atomic g_xn_rt_off_words; extern uint64_t g_xn_rt_off_slim, g_xn_rt_counted[4];   // exec_rt.m
extern uint32_t g_xn_rt_health, g_xn_rt_places, g_xn_rt_off, g_xn_rt_off_min, g_xn_rt_evict_less, g_xn_rt_limit_mb, g_xn_rt_full_pct;                             // exec_rt.m
extern uint32_t g_xn_screen_gamma;   // xnative_window.m
extern uint32_t g_xn_free_waits, g_xn_shader_alt, g_xn_wires, g_xn_smooth_road, g_xn_wires_dark, g_xn_wires_left, g_xn_wires_price, g_xn_wires_guide, g_xn_skin_look, g_xn_mark_look, g_xn_mark_save;   // exec_metal.m
extern int execShaderAltLoad(uint32_t set);
extern uint32_t execShaderAltWaiting(void), execShaderAltMade(void);   // xn_shader_alt.inc
extern uint32_t g_xn_rows_sleep;   // exec_metal.m
extern uint32_t g_xn_gap_hold;   // exec_metal.m
extern uint32_t g_xn_full_masks, g_xn_mask_first;   // gfx_cmdlist.c
extern uint32_t g_xn_twice_arm, g_xn_twice_kind, g_xn_twice_every, g_xn_twice_auto, g_xn_twice_turns;   // xn_pass_twice.inc
extern uint32_t g_xn_draw_list;    // gfx_cmdlist.c
extern uint32_t g_xn_masks_last;   // xn_masks_last.inc
extern uint32_t g_xn_pass_rec;     // xn_pass_trace.c
extern uint32_t g_xn_rt_late, g_xn_rt_late_log;   // exec_rt_late.h
extern uint32_t g_xn_grid_layers, g_xn_grid_check;   // xn_grid_layers.inc, xn_grid_check.inc
extern uint32_t g_xn_copy_again;   // exec_waves.inc
extern uint32_t g_xn_tiles, g_xn_twice_tiles;     // exec_metal.m
extern uint32_t g_xn_ready_at_frame;              // exec_metal.m
extern uint32_t g_xn_plain_targets;               // xn_plain_targets.inc
extern uint32_t g_xn_wait_check;     // xn_wait_check.inc
extern uint32_t g_xn_flash_watch, g_xn_dark_watch;     // exec_dark_watch.inc
extern uint32_t g_xn_fg_keep_anchor;              // exec_metal.m
extern uint32_t g_xn_apple_lamps, g_xn_colour_log, g_xn_colour_bad;   // exec_fsr4.h, exec_metal.m
static uint32_t g_alt_turns;
static const XnCtlSwitch g_ctl_switches[] = {
    {"FLASH_WATCH", &g_xn_flash_watch, 0, 4800},              // exec_dark_watch.inc: cells (4 by 4 pixels of 320x180) that show something of their own for one to three pictures, of any kind, to be saved; 0 off
    {"DARK_WATCH", &g_xn_dark_watch, 0, 4800},                // exec_dark_watch.inc: cells (16x16 pixels of 1080p) that must go black together for one to three pictures to be saved; 0 off
    {"PLAIN_TARGETS", &g_xn_plain_targets, 0, 1},             // xn_plain_targets.inc: the targets of the passes that small tiles shorten, 1 without the GPU's own compression
    {"TILES", &g_xn_tiles, 0, 9},                             // exec_metal.m tile_size: tiles of the drawing passes, 0 the GPU's choice, 1 32x32, 2 32x16, 3 16x16, 4 16x16 where it helps, 5 decals only, 6 16x16 only for passes without any target (the light and fog grids); 7 = 6 and 4 together, 8 the same with 32x16, 9 only on targets without the GPU's compression; NOT the same bits with 2 to 5 and 7
    {"FRAME_GEN", &g_xn_frame_gen, 0, 4}, {"ANR_FAST", &g_xn_anr_fast, 0, 1}, {"NSS_TEST", &g_xn_nss_test, 0, 63}, {"APPLE_LAMPS", &g_xn_apple_lamps, 0, 7000}, {"COLOUR_LOG", &g_xn_colour_log, 0, 1}, {"COLOUR_DUMP", &g_pd_bad, 0, 20}, {"UPSCALER", &g_xn_upscaler, 0, 4},   // xn_picture.h, both in the graphics menu: frame generation, 0 off, 1 Apple's, 2 ANR; 0 FSR 4, 1 Apple's, 2 and 3 FSR 4 with the full network, 4 Arm's
    {"GRID_LAYERS", &g_xn_grid_layers, 0, 16},   // xn_grid_layers.inc: the light and fog grid passes drawn in so many layers (2 to 16; 0 and 1 as always), same memory
    {"GRID_CHECK", &g_xn_grid_check, 0, 3},                   // xn_grid_check.inc: measuring only: a grid pass runs both ways in one frame and what it wrote is compared; 2 with a planted fault, 3 twice as always
    {"READY_AT_FRAME", &g_xn_ready_at_frame, 0, 1},          // exec_ready_at_frame.h: 1 a further version of a pipeline counts from the start of a picture, 0 from the moment it is ready
    {"WAIT_CHECK", &g_xn_wait_check, 0, 4},                   // xn_wait_check.inc: measuring only: one pass at a time is drawn as in play and again behind full waits, and the pictures are compared; 4 and 5 planted faults
    {"MASKS_LAST", &g_xn_masks_last, 0, 2},                   // xn_masks_last.inc: in each pass, draws with a fade mask after the plain ones
    {"TWICE", &g_tw_req, 0, 1000000}, {"TWICE_ARM", &g_xn_twice_arm, 0, 7}, {"TWICE_TILES", &g_xn_twice_tiles, 1, 5}, {"TWICE_KIND", &g_xn_twice_kind, 0, 2}, {"TWICE_EVERY", &g_xn_twice_every, 1, 64}, {"TWICE_AUTO", &g_xn_twice_auto, 0, 1000}, {"TWICE_TURNS", &g_xn_twice_turns, 0, 2},   // xn_pass_twice.inc: passes drawn again with changed shaders, compared bit for bit
    {"MASK_FIRST", &g_xn_mask_first, 0, 2},                   // gfx_pso.c buildMaskFirst, needs XNATIVE_MASK_FIRST=1 at the start: masked draws that write memory in two steps
    {"FULL_MASKS", &g_xn_full_masks, 0, 2},                   // 1 draws faded objects whole, as WinMac does, 2 only the ground: WRONG picture, only to price the fade masks
    {"SHADER_ALT", &g_xn_shader_alt, 0, 3},                    // xn_shader_alt.inc: changed copies of shaders instead of the shaders
    {"WIRES", &g_xn_wires, 0, 3},                              // xn_shader_alt.inc, the menu's row "Power lines": NOT the exact picture above 0. 3: xn_wires_after.inc, drawn after the upscaler
    {"SMOOTH_ROAD", &g_xn_smooth_road, 0, 1},                  // xn_shader_alt.inc, the menu's row "Smooth road near cars": NOT the exact picture at 1
    {"WIRES_DARK", &g_xn_wires_dark, 0, 400}, {"WIRES_LEFT", &g_xn_wires_left, 1, 100}, {"WIRES_GUIDE", &g_xn_wires_guide, 0, 1}, {"WIRES_PRICE", &g_xn_wires_price, 0, 3},   // xn_wires_after.inc, percent: how much of a wire shows, and the light left behind it
    {"SHADER_ALT_TURNS", &g_alt_turns, 0, 100000},             // N: sets 1 and 2 by turns, N frames each, so that one drive times both; frames where 3D frame / N is even have set 1. 0: stays where it is
    {"LOOK_DETAIL", &g_look_detail, 30, 100},                 // xnative_looks.inc, a look switch: NOT the exact picture below 100. Percent of the game's own detail scale of the world
    {"BLAST_FORCE", &g_blast_force, 0, 1},                    // dyn_blast_hook
    {"WAVES", &g_xn_waves, 0, 3},                             // exec_waves.inc: each frame gives one group of compute jobs an encoder of its own
    {"RT_SPLIT", &g_xn_rt_split, 0, 3},                       // exec_metal.m: every ray structure step timed by itself
    {"BOOM_SKIP", &g_xn_boom_skip, 0, 3},                     // exec_boom_skip.inc: 1 leaves out particle jobs whose mesh is out of reach of every sphere, 2 runs them all and checks, 3 checks with a planted fault
    {"LAMP_TURNS", &g_xn_lamp_turns, 0, 2}, {"LAMP_TURNS_MIN", &g_xn_lamp_min, 1, 100000},   // exec_lamp_turns.inc, a look switch: NOT the exact picture. 1: shadow maps of standing lamps with many draws are made anew in every second frame; 2 only counts
    {"BOOM_LIST", &g_xn_boom_list, 0, 7},                     // exec_boom_list.inc: 1 joins a row of those jobs into one dispatch of the thread groups in reach, 2 checks, 3 with a planted fault, 4 and 5 the same for BOOM_SKIP alone
    {"BOOM_DICE", &g_xn_boom_dice, 0, 1},                     // exec_boom_skip.inc: BOOM_LIST also leaves out the thread groups whose triangles win no particle by the shaders' own random rule
    {"BOOM_THIN", &g_xn_boom_thin, 0, 7},                     // exec_boom_skip.inc: a look, NOT the exact picture: so many of 8 thread groups make no particles
    {"HANG_NAMES", &g_xn_hang_names, 0, 100},                 // exec_hang_names.inc: the sizes, live counts and emitter records of so many particle tickets
    {"BOOM_JOBS", &g_xn_boom_jobs, 0, 99},                    // exec_boom_jobs.inc, measuring only: writes down what the particle jobs over mesh triangles read
    {"PASS_DUMP", &g_pd_ask, 0, 1000000},                     // xnative_d3d12_bridge.inc: one frame, pass by pass, on disk
    {"RT_FIX", &g_xn_rt_fix, 0, 4294967295.0},                // exec_metal.m: which of kXnRtNative (xn_rt_shaders.h) see the scene, one bit each
    {"RAY_OWN", &g_xn_ray_own, 0, 1023},                       // exec_metal.m: which of kXnRtOwn (xn_rt_shaders.h) run our own version instead of the pack's, one bit each
    {"BIND_CHECK", &g_xn_bind_check, 0, 2},                   // exec_metal.m: 1 compares every reused bind with a fresh one, 2 counts what differs in the others
    {"QUICK_BIND", &g_xn_quick_bind, 0, 3},                   // exec_quick_bind.inc: 1 tables straight from the descriptors, 2 and each compared with the old way, 3 with planted faults
    {"FIXED_LO", &g_xn_fixed_lo, 0, 4294967295.0}, {"FIXED_HI", &g_xn_fixed_hi, 0, 4294967295.0},
    {"FIXED_CHECK", &g_xn_fixed_check, 0, 2}, {"FIXED_WRONG", &g_xn_fixed_wrong, 0, 1},   // exec_fixed_check.inc
    {"FIXED_SHADERS", &g_xn_fixed_shaders, 0, 5},            // exec_metal.m: shaders with their formats fixed, where the cache has them
    {"TEXT_FACTS", &g_xn_text_facts, 0, 2},                  // exec_metal.m: our own Metal text made with facts; 2 = every bind fails the check
    {"FORM_FACTS", &g_xn_form_facts, 0, 3},                  // exec_form_facts.h: fast forms of compute shaders only where their facts hold; 2 = no check holds, 3 = only count
    {"RT_OFF", &g_xn_rt_off, 0, 2},                           // exec_rt.m: empty triangles are left out of the ray objects built from now on; 2 = with a reserve of 8, a test
    {"RT_OFF_MIN", &g_xn_rt_off_min, 1, 1000000},             // exec_rt.m: from how many triangles on an object can be built without its empty ones
    {"LOOK_NO_MARKS", &g_xn_look_marks.mode, 0, 3},           // xn_look_marks.h, a look switch: NOT the exact picture. 1 the second drawing of damaged cars and marked bodies is left out, 2 only the cars', 3 only the bodies'
    {"MARK_SAVE", &g_xn_mark_save, 0, 2},                     // exec_mark_save.inc: measuring only, writes two frames of the second drawing and of the two steps that read it into a file
    {"MARK_LOOK", &g_xn_mark_look, 0, 3},                     // exec_mark_look.inc: the second drawing of people and damaged cars: 1 counts the draws without marks and fire, 2 leaves them out, 3 also those with an empty set
    {"SKIN_LOOK", &g_xn_skin_look, 0, 1},                     // exec_skin_look.inc: measuring only, which skinning jobs would write what they wrote in the frame before
    {"FREE_WAITS", &g_xn_free_waits, 0, 2},   // exec_metal.m: waits between compute jobs asked for by an aliasing barrier although the jobs share no memory: 0 kept, 1 kept and counted, 2 left out
    {"RT_HEALTH", &g_xn_rt_health, 0, 1},                     // exec_rt_health.h: measuring only, counts ray objects built while their points lie on one spot and updated in place afterwards
    {"RT_PLACES", &g_xn_rt_places, 0, 1},                     // exec_rt_places.h: the big ray scenes are updated in place
    {"RT_EVICT_LESS", &g_xn_rt_evict_less, 0, 2}, {"RT_FULL_PCT", &g_xn_rt_full_pct, 1, 100},   // exec_rt_prebuild.h, execRtPlanEvictionLess, execRtKeepLimit
    {"AS_CHECK", &g_xn_as_check, 0, 1},                       // exec_as_check.inc: measuring only, what AS_HOME 1 changes in the vertices of the builds
    {"RT_LIMIT_MB", &g_xn_rt_limit_mb, 0, 8192},              // exec_rt.m: 0 = the usual limit for ray geometry
    {"TM_MOVE", &g_xn_places_move, 0, 1},                     // exec.h: textures move to empty shared heaps
    {"HDR_PAPER", &g_xn_hdr_paper, 80, 500},                  // xn_hdr.h: nits of the game that are as bright as white; only with XNATIVE_HDR=1
    {"SHOW_EVEN", &g_xn_show_even, 0, 8},                     // gfx_show_even.h: pictures stay 33.3 ms, finished ones wait; 7 and 8 with no more reserve than needed
    {"SCREEN_GAMMA", &g_xn_screen_gamma, 0, 24},              // xnative_window.m: 0 the sRGB curve, 22 or 24 gamma 2.2 or 2.4
    {"ROWS_SLEEP", &g_xn_rows_sleep, 0, 2},                   // exec_metal.m: a row change that only waits for a level with gaps does not count as pending
    {"GAP_HOLD", &g_xn_gap_hold, 0, 600},                     // exec_metal.m: a texture level with unfilled parts stays hidden for so many 3D frames at most
    {"STAGE_KEPT", &g_xn_stage_kept, 0, 1},                   // gfx.h: another texture goes into a slot whose old one is changing its levels, without a wait
    {"LATE_BLACK", &g_xn_late_black, 0, 2},                   // exec.h: a row that shows nothing yet does not go over a texture that older work reads; 0 as before
    {"STAGED_WHOLE", &g_xn_staged_whole, 0, 1},               // exec.h: no staged row changes to a texture whose rows show nothing yet; 0 as before
    {"STAGE_BUSY_ROW", &g_xn_stage_busy_row, 0, 1},           // exec.h: a row whose own change still runs is not staged; 0 as before
    {"EDIT_RUNS", &g_xn_edit_runs, 0, 1},                     // xnative_run.m: only the addresses a pending page edit of the game touches wait for it, not the gaps between them
    {"PASS_REC", &g_xn_pass_rec, 0, 1},                       // xn_pass_trace.c: 0 stops the pass recorder of XNATIVE_PASS_TRACE until it is 1 again
    {"RT_LATE", &g_xn_rt_late, 0, 1}, {"RT_LATE_LOG", &g_xn_rt_late_log, 0, 1},   // exec_rt_late.h: the ray structure builds start with the sun shadow map; LOG 1: the line [RT_LATE] at the next present
    {"CHOOSE_FAST", &g_xn_choose_fast, 0, 3},                 // exec.h: a burst of uploads finds the next one without going over all of them
    {"TM_DIRECT", &g_xn_tm_direct_ask, 0, 1},                 // xn_tm_direct.h
    {"WRITE_VIEW", &g_xn_write_view, 0, 1},                   // exec_metal.m: msc_typeview_id for written images
    {"FG_KEEP_ANCHOR", &g_xn_fg_keep_anchor, 0, 1},           // exec_metal.m scale_guides: Redstone keeps its history when the camera's anchor moves (every 512 m); 0 leaves one in-between picture out there
    {"DRAW_LIST", &g_xn_draw_list, 0, 2},                     // gfx_cmdlist.c: a line for every draw recorded now
    {"COPY_AGAIN", &g_xn_copy_again, 0, 2047},                 // exec_waves.inc: measuring only, steps of the lighting run twice (same picture): what do they cost
    {"SCENE_SMOOTH", &g_scene_smooth, 0, 3},                  // above
    {"DUMP_NEXT", &g_ctl_dump_left, 0, 2000},                // above
    {"LOCK_SPIN", &g_xn_lock_spin, 0, 1000}, {"LOCK_METER", &g_xn_lock_meter, 0, 1},   // xn_lockmeter.h
    {"TM_COUNT_EVERY", &g_xn_tm_count_every, 0, 100000},     // xn_tm_game.c: the storage count for reports, after every n-th scan
    {"WAKE_TRACE", &g_wt_ask, 0, 100000},                     // xn_waketrace.h: record this many presents from now
    {"NO_GPU", &g_no_gpu.script, 0, XN_NO_GPU_MAX}};          // xn_skip.h: this many presents without draws

static void rt_scene_log(void *user, const char *line) {
  (void)user;
  rt_log("[SCENE] f3d=%llu %s", (unsigned long long)xnProf3dFrame(), line);
}

// A script native takes one pointer to {args, results, nargs, nresults}. All of it goes on the guest stack.
static bool rt_scene_call(void *user, uint32_t rva, const uint64_t *args, int n, uint64_t out[4]) {
  XnRuntime *rt = user;
  uint64_t *g = cpu_ctx_gpr(tls_cpu_ctx);
  HostRt *hrt = m30GlueHostRt(rt->glue);
  struct { uint64_t args, ret; int32_t nargs, nret; uint64_t pad, in[16], res[16]; } f = {0};
  if (n > 16) return false;
  const uint64_t rsp = g[CPU_RSP], at = (rsp - sizeof f - 64) & ~63ull;
  f.args = at + offsetof(__typeof__(f), in);
  f.ret = at + offsetof(__typeof__(f), res);
  f.nargs = n;
  f.nret = 4;
  if (n) memcpy(f.in, args, (size_t)n * 8);
  if (hostWrite(hrt, at, &f, sizeof f)) return false;
  g[CPU_RSP] = at;
  const int bad = rt_cpu_call(rt, hrt, rt->title_base + rva, &at, 1, NULL);
  g[CPU_RSP] = rsp;
  return !bad && !hostRead(hrt, f.ret, out, 32);
}

// Script functions make explosions with the title's "force" flag, which its weapons and vehicles leave off: without it an explosion near
// a live one of its size is not drawn, and one where four overlap is refused. BLAST_FORCE 0 takes the flag off for the scene's own calls.
enum { XN_BLAST_RVA = 0x1c581a0, XN_BLAST_SLOTS = 0x7645500, XN_BLAST_N = 32 };
static void dyn_blast_hook(cpu_ctx *ctx, void *user) {
  XnRuntime *rt = user;
  uint64_t *g = cpu_ctx_gpr(ctx);
  if (tls_scene_in) {
    static uint32_t calls, live, most;   // script thread, under g_scene_mu
    uint64_t slot[XN_BLAST_N] = {0};
    uint32_t n = 0;
    if (!hostRead(m30GlueHostRt(rt->glue), rt->title_base + XN_BLAST_SLOTS, slot, sizeof slot))
      for (int i = 0; i < XN_BLAST_N; i++) n += slot[i] != 0;
    live += n;
    if (n > most) most = n;
    if (++calls % 25 == 0) {
      rt_log("[SCENE] f3d=%llu blasts: %u calls, force %u, live before a call %.2f mean %u most", (unsigned long long)xnProf3dFrame(), calls,
             g_blast_force, live / 25.0, most);
      live = most = 0;
    }
    if (!g_blast_force) g[CPU_RDX] &= ~0xffull;
  }
  sx_resume_push(rt, g, XN_BLAST_RVA + 2, g[CPU_R15]);   // push r15
}

// XNATIVE_PLACE=1: once a second the place of the player and of the camera, so that a session can be read afterwards (driving,
// walking, a cut, a jump to another place). On a script thread, inside its call of PLAYER_PED_ID, and only while the picture is
// faded in, as the scene commands are. The clock is read at every call; the game's functions once a second.
static int g_place_on;
static _Atomic uint64_t g_place_next;
static _Atomic uint32_t g_place_cms;    // the player's speed over the ground between the last two readings, cm/s
static _Atomic uint64_t g_place_at;
static uint32_t rt_place_speed(void) {   // 0: standing, a jump, or not known (no XNATIVE_PLACE, no reading for 3 seconds)
  const uint64_t at = atomic_load_explicit(&g_place_at, memory_order_acquire);
  return at && clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - at < 3000000000ull ? atomic_load_explicit(&g_place_cms, memory_order_relaxed) : 0u;
}
// Does the game's own frame count stand still while pictures go on? Then the game has paused itself (its menu does that too): a line when
// it begins and one when it ends.
static void rt_world_stands(XnRuntime *rt) {
  static uint32_t was, from;   // one reader at a time, as below
  static uint64_t was_f3d, since;
  uint64_t o[4] = {0};
  if (!rt_scene_call(rt, XN_NAT_FRAME_COUNT, NULL, 0, o)) return;
  const uint32_t now = (uint32_t)o[0];
  const uint64_t f3d = xnProf3dFrame();
  if (now == was && f3d >= was_f3d + 10) {
    if (!since) {
      since = was_f3d; from = now;
      o[0] = 0;
      (void)rt_scene_call(rt, XN_NAT_THREAD_ID, NULL, 0, o);
      rt_log("[WORLD] f3d=%llu the game's own frame count stands at %u: it has paused (script now running: %u)", (unsigned long long)f3d, now, (uint32_t)o[0]);
    }
  } else if (now != was && since) {
    rt_log("[WORLD] f3d=%llu the game's own frame count goes on from %u after %llu pictures", (unsigned long long)f3d, from, (unsigned long long)(f3d - since));
    since = 0;
  }
  was = now; was_f3d = f3d;
}
static void rt_place_tick(XnRuntime *rt) {
  const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  uint64_t next = atomic_load_explicit(&g_place_next, memory_order_relaxed);
  if (now < next || !atomic_compare_exchange_strong(&g_place_next, &next, now + 1000000000ull)) return;
  uint64_t o[4] = {0};
  float p[3] = {0}, c[3] = {0};
  tls_scene_in = 1;
  rt_world_stands(rt);
  if (rt_scene_call(rt, XN_NAT_FADED_IN, NULL, 0, o) && (o[0] & 0xff) && rt_scene_call(rt, XN_NAT_PLAYER_PED_ID, NULL, 0, o) &&
      (o[0] | o[1]) && rt_scene_call(rt, XN_NAT_GET_ENTITY_COORDS, (uint64_t[]){o[0], o[1], 0}, 3, o)) {
    xnFromCells(o, p);
    if (rt_scene_call(rt, XN_NAT_RENDERED_COORD, NULL, 0, o)) {
      xnFromCells(o, c);
      rt_hud_place(p, c);
      static float was[2];   // one reader at a time: the exchange above lets one in every second
      const uint64_t before = atomic_load_explicit(&g_place_at, memory_order_relaxed);
      const double s = before ? (double)(now - before) / 1e9 : 0, way = hypot(p[0] - was[0], p[1] - was[1]);
      atomic_store_explicit(&g_place_cms, s > .2 && s < 3 && way / s < 90 ? (uint32_t)(way / s * 100) : 0u, memory_order_relaxed);
      atomic_store_explicit(&g_place_at, now, memory_order_release);
      was[0] = p[0]; was[1] = p[1];
      rt_log("[PLACE] f3d=%llu player=%.1f,%.1f,%.1f camera=%.1f,%.1f,%.1f", (unsigned long long)xnProf3dFrame(), p[0], p[1], p[2], c[0], c[1], c[2]);
    }
  }
  tls_scene_in = 0;
}

// The clock scenes run by. The game steps its world once a frame, some time before the scripts run. A camera moved by the clock on the wall
// steps by another amount than the cars, and a car in front of it seems to jump back and forth. This timer of the game goes on in a pause.
static double rt_scene_now(XnRuntime *rt) {
  if (g_fixed_step) return (double)xnProf3dFrame() / 30.0;
  uint32_t ms;
  if (g_scene_smooth && rt_tp_read(rt, XN_TP_CLOCK_ALWAYS, &ms, 4)) {
    static uint32_t last; static uint64_t sum;   // under g_scene_mu; the timer's 32 bits may wrap
    sum += (uint32_t)(ms - last); last = ms;
    return (double)sum / 1e3;
  }
  return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9;
}
static _Atomic uint32_t g_scene_moved;   // the game's clock when the camera was last moved: most calls in dyn_scene_more end at this look
static bool rt_scene_tick(XnRuntime *rt) {   // on a script thread, inside one of the script functions we hook; true: this call moved the camera
  if (tls_scene_in || !atomic_load_explicit(&g_scene_live, memory_order_acquire) || pthread_mutex_trylock(&g_scene_mu)) return false;
  tls_scene_in = 1;
  const uint32_t before = g_scene.last_frame;
  xnSceneTick(&g_scene, rt_scene_now(rt), rt_scene_call, rt_scene_log, rt);
  const bool moved = g_scene.last_frame != before && g_scene.bound;
  uint32_t ms;
  if (moved && rt_tp_read(rt, XN_TP_CLOCK_ALWAYS, &ms, 4)) atomic_store_explicit(&g_scene_moved, ms, memory_order_relaxed);
  tls_scene_in = 0;
  pthread_mutex_unlock(&g_scene_mu);
  return moved;
}
// The controller is read once in every game frame, after the game's clock has moved on and about 10 ms before the scripts run, on another
// thread than theirs. In up to 4% of game frames no script calls us at all; the camera then stood still for a picture
// and took a double step in the next, and the cars in front of it seemed to jump back and forth. The script functions that set a camera's
// place and direction take the game's own lock (+aad44e0) and look at no script, so they may be called here. The one that moves an entity
// takes it too, but nothing says that the rest of the game leaves entities alone at this time: a ride with "carry" is
// left to the scripts unless SCENE_SMOOTH is 3.
static void rt_scene_step(XnRuntime *rt, cpu_ctx *ctx) {
  if (g_scene_smooth < 2 || g_fixed_step || ctx != tls_cpu_ctx || tls_scene_in || !atomic_load_explicit(&g_scene_live, memory_order_acquire) ||
      pthread_mutex_trylock(&g_scene_mu)) return;
  static bool told;
  if (g_scene.flying && (g_scene_smooth > 2 || !(g_scene.ahead > 0))) {
    tls_scene_in = 1;
    (void)xnSceneStep(&g_scene, rt_scene_now(rt), g_scene_smooth > 2, rt_scene_call, rt);
    tls_scene_in = 0;
  } else if (g_scene.flying && !told) {
    told = true;
    rt_log("[SCENE] with \"carry\" the camera moves only when a script calls, unless SCENE_SMOOTH is 3");
  }
  pthread_mutex_unlock(&g_scene_mu);
}
// More script functions that are asked all the time: in some places no script calls PLAYER_PED_ID in every frame, and the camera then stood
// still for one picture and took a double step in the next. Each begins with push rsi.
static struct { XnRuntime *rt; uint32_t rva; _Atomic uint32_t used; } g_scene_more[] = {
    {0, XN_NAT_THREAD_ID, 0}, {0, XN_NAT_FRAME_COUNT, 0}, {0, XN_NAT_FADED_IN, 0}, {0, 0x3e85030, 0}, {0, 0x3e850d0, 0},
    {0, 0x3e85d40, 0}, {0, 0x3e85e60, 0}};
static void dyn_scene_more(cpu_ctx *ctx, void *user) {
  __typeof__(&g_scene_more[0]) h = user;
  uint64_t *g = cpu_ctx_gpr(ctx);
  uint32_t ms;
  if (g_scene_smooth && ctx == tls_cpu_ctx && !tls_scene_in && atomic_load_explicit(&g_scene_live, memory_order_acquire) &&
      rt_tp_read(h->rt, XN_TP_CLOCK_ALWAYS, &ms, 4) && ms != atomic_load_explicit(&g_scene_moved, memory_order_relaxed) && rt_scene_tick(h->rt))
    atomic_fetch_add_explicit(&h->used, 1u, memory_order_relaxed);
  sx_resume_push(h->rt, g, h->rva + 1, g[CPU_RSI]);
}

static void dyn_scene_hook(cpu_ctx *ctx, void *user) {
  XnRuntime *rt = user;
  uint64_t *g = cpu_ctx_gpr(ctx);
  if (g_place_on && !tls_scene_in && ctx == tls_cpu_ctx) rt_place_tick(rt);
  if (ctx == tls_cpu_ctx) rt_scene_tick(rt);
  sx_resume_push(rt, g, XN_NAT_PLAYER_PED_ID + 1, g[CPU_RSI]);
}

static int rt_scene_lock(void) {
  for (int i = 0; i < 1000; i++) {
    if (!pthread_mutex_trylock(&g_scene_mu)) return 1;
    usleep(100);
  }
  return 0;
}

// What nobody should time beside: pipelines being prepared (the number beside the FPS), real compiles, changed copies. What the
// idle prewarm loads without anybody waiting is not in it.
typedef struct { uint64_t pipelines, compiles, copies, begun; } RtWaiting;
static RtWaiting rt_waiting(XnRuntime *rt) {
  const XnOverlayStats s = rt_overlay_stats(rt);
  return (RtWaiting){s.inflight, s.compiling, execShaderAltWaiting() + gfxShaderLiveBusy(), s.compiles_begun + execShaderAltMade()};
}

static bool rt_control_cmd(void *user, const XnCtlCmd *c, uint32_t line, uint64_t f3d) {
  XnRuntime *rt = user;
  if (c->kind == XN_CTL_HOLD) {
    if (g_ready.until) {
      const RtWaiting w = rt_waiting(rt);
      const int r = xnCtlReadyLook(&g_ready, f3d, w.pipelines + w.compiles + w.copies, w.begun);
      if (r) rt_log("[CONTROL] f3d=%llu %s after %llu frames: %llu pipelines, %llu compiles, %llu shader copies left", (unsigned long long)f3d,
                    r > 0 ? "ready" : "NOT ready", (unsigned long long)(f3d - g_ready.from), (unsigned long long)w.pipelines,
                    (unsigned long long)w.compiles, (unsigned long long)w.copies);
      return !r;
    }
    if (g_settle_until) {
      // Quiet: under 8 streaming requests in each of the last 60 3D frames.
      const uint64_t n = atomic_load_explicit(&rt->stat_ds_reqs, memory_order_relaxed);
      if (n - g_settle_seen >= 8) g_settle_quiet = f3d;
      g_settle_seen = n;
      if (f3d - g_settle_quiet < 60 && f3d < g_settle_until) return true;
      rt_log("[CONTROL] f3d=%llu %s", (unsigned long long)f3d, f3d - g_settle_quiet >= 60 ? "settled" : "NOT settled in time");
      g_settle_until = 0;
      return false;
    }
    if (pthread_mutex_trylock(&g_scene_mu)) return !g_scene_free;
    const bool failed = !xnSceneBusy(&g_scene) && g_scene.failed, busy = !failed && !g_scene_free && xnSceneBusy(&g_scene);
    pthread_mutex_unlock(&g_scene_mu);
    if (failed) {
      rt_log("[CONTROL] line %u: the scene failed, the script stops", line);
      g_ctl.stopped = true;
      g_ctl.pad = (XnCtlPad){0};
    }
    return busy;
  }
  rt_log("[CONTROL] f3d=%llu line=%u %s%s", (unsigned long long)f3d, line, c->kind == XN_CTL_BAD ? "BAD LINE, the script stops: " : "",
         c->text);
  if (c->kind == XN_CTL_LABEL && g_scene_smooth) {
    char b[160]; int n = 0;
    for (size_t i = 0; i < sizeof g_scene_more / sizeof *g_scene_more; i++)
      n += snprintf(b + n, sizeof b - (size_t)n, " +%x %u", g_scene_more[i].rva, atomic_load_explicit(&g_scene_more[i].used, memory_order_relaxed));
    rt_log("[SCENE_CALLS] camera moved in other calls than PLAYER_PED_ID so far:%s", b);
  }
  if (c->kind == XN_CTL_LABEL)
    rt_log("[RT_COUNT] ray objects updated=%llu tris=%llu built=%llu tris=%llu", (unsigned long long)__atomic_load_n(&g_xn_rt_counted[0], __ATOMIC_RELAXED), (unsigned long long)__atomic_load_n(&g_xn_rt_counted[1], __ATOMIC_RELAXED),
           (unsigned long long)__atomic_load_n(&g_xn_rt_counted[2], __ATOMIC_RELAXED), (unsigned long long)__atomic_load_n(&g_xn_rt_counted[3], __ATOMIC_RELAXED));
  const uint32_t *off = c->kind == XN_CTL_LABEL ? atomic_load(&g_xn_rt_off_words) : NULL;
  if (off) rt_log("[RT_OFF_COUNT] lent=%u without=%u anew=%llu", off[0], off[1], (unsigned long long)__atomic_load_n(&g_xn_rt_off_slim, __ATOMIC_RELAXED));
  if (c->kind == XN_CTL_LABEL && g_rt && g_rt->maps_hold.page_at)   // so the stretch between two labels can be told apart
    rt_log("[MAPS_EARLY] at f3d=%llu: none_hit_reqs=%llu saved_reqs=%llu", (unsigned long long)f3d,
           (unsigned long long)g_rt->maps_hold.early[XN_EARLY_BETWEEN].reqs, (unsigned long long)g_rt->maps_hold.early[XN_EARLY_BETWEEN].saved);
  switch (c->kind) {
    case XN_CTL_SET:
      if (!strcmp(c->name, "SHADER_LIVE"))   // gfx_pso_live.inc; the log says when it is ready
        return c->value >= 0 && c->value <= 1e6 && c->value == floor(c->value) &&
               gfxShaderLive(atomic_load_explicit(&rt->inner_gfx_dev, memory_order_acquire), (uint32_t)c->value);
      if (!strcmp(c->name, "SHADER_ALT_LOAD")) return c->value >= 1 && c->value <= 3 && c->value == floor(c->value) && execShaderAltLoad((uint32_t)c->value);   // xn_shader_alt.inc; the log says when it is ready
      { const int gm = rt_gm_control(c->name, c->value); if (gm >= 0) return gm != 0; }   // xnative_gfxmenu.inc: GFX_...
      { const int hud = rt_hud_control(rt, c->name, c->value); if (hud >= 0) return hud != 0; }   // xnative_hud.inc: HUD_MODE, HUD_REPORT
      for (size_t i = 0; i < sizeof g_ctl_switches / sizeof *g_ctl_switches; i++) {
        const XnCtlSwitch *s = &g_ctl_switches[i];
        if (strcmp(c->name, s->name)) continue;
        if (c->value < s->lo || c->value > s->hi || c->value != floor(c->value)) return false;
        __atomic_store_n(s->v, (uint32_t)c->value, __ATOMIC_RELAXED);
        return true;
      }
      return false;
    case XN_CTL_SCENE: {
      unsigned max;
      int end = 0;
      if (sscanf(c->text, "settle %u%n", &max, &end) == 1 && !c->text[end]) {
        g_settle_until = f3d + max + 1;
        g_settle_quiet = f3d;
        g_settle_seen = atomic_load_explicit(&rt->stat_ds_reqs, memory_order_relaxed);
        return true;
      }
      g_scene_free = !strcmp(c->text, "roll");
      if (!strcmp(c->text, "join")) return true;   // HOLD waits, and stops the script if the ride failed
      const char *text = g_scene_free ? "play" : c->text;
      if (!rt_scene_lock()) return false;
      const bool ok = xnSceneCommand(&g_scene, text), job = xnSceneBusy(&g_scene);
      pthread_mutex_unlock(&g_scene_mu);
      if (job || !strncmp(text, "every ", 6)) atomic_store_explicit(&g_scene_live, 1, memory_order_release);
      return ok;
    }
    case XN_CTL_READY: xnCtlReadyStart(&g_ready, f3d, (uint64_t)c->value, rt_waiting(rt).begun); return true;
    case XN_CTL_DUMP: atomic_store(&g_ctl_dump, 1); return true;
    case XN_CTL_QUIT: atomic_store(&g_ctl_quit, 1); return true;
    default: return true;
  }
}

// True while the script owns the pad.
static int rt_control_tick(XnRuntime *rt, uint64_t f3d, GameInputGamepadState *gs) {
  if (g_alt_turns) {   // before the commands, so that "set SHADER_ALT" after "set SHADER_ALT_TURNS 0" has the last word
    const uint32_t set = 1u + (uint32_t)(f3d / g_alt_turns & 1u);
    if (__atomic_load_n(&g_xn_shader_alt, __ATOMIC_RELAXED) != set) {
      __atomic_store_n(&g_xn_shader_alt, set, __ATOMIC_RELAXED);
      rt_log("[ALT_TURNS] f=%llu f3d=%llu set %u", (unsigned long long)rt_overlay_stats(rt).real_frames, (unsigned long long)f3d, set);
    }
  }
  if (!xnCtlTick(&g_ctl, f3d, rt_control_cmd, rt)) return 0;
  const XnCtlPad *p = &g_ctl.pad;
  *gs = (GameInputGamepadState){.buttons = p->buttons, .leftTrigger = p->lt, .rightTrigger = p->rt, .leftThumbstickX = p->lx,
                                .leftThumbstickY = p->ly, .rightThumbstickX = p->rx, .rightThumbstickY = p->ry};
  return 1;
}

static int rt_control_install(XnRuntime *rt) {
  const char *path = getenv("XNATIVE_CONTROL"), *place = getenv("XNATIVE_PLACE");
  // PLAYER_PED_ID, and the shape every handler used here starts with: compare the argument count with 0.
  static const char ped[] = "\x56\x57\x53\x48\x83\xec\x30\x83\x79\x10\x00\x48\x89\xce";
  static const char count[] = "\x83\x79\x10\x00";
  if (place && !strcmp(place, "1")) {
    g_place_on = scale_signature(rt, XN_NAT_PLAYER_PED_ID, ped, sizeof ped - 1) && scale_signature(rt, XN_NAT_FADED_IN + 6, count, 4) &&
                 scale_signature(rt, XN_NAT_GET_ENTITY_COORDS + 7, count, 4) && scale_signature(rt, XN_NAT_RENDERED_COORD + 7, count, 4);
    if (g_place_on && (!path || !*path) &&
        cpu_aot_add_thunk2(rt->aot, rt->title_base + XN_NAT_PLAYER_PED_ID, dyn_scene_hook, rt) != CPU_OK) g_place_on = 0;
    rt_log("[PLACE] %s", g_place_on ? "on: once a second" : "off: not the expected game build, or its place is taken");
  }
  if (!path || !*path) return 1;
  static const uint32_t far_[] = {XN_NAT_GET_ENTITY_COORDS, XN_NAT_RENDERED_COORD};
  static const uint32_t near_[] = {
      XN_NAT_SET_COORDS_NO_OFFSET, XN_NAT_SET_ENTITY_COLLISION, XN_NAT_SET_ENTITY_VISIBLE, XN_NAT_FREEZE_ENTITY, XN_NAT_CREATE_CAM,
      XN_NAT_CAM_ACTIVE, XN_NAT_CAM_COORD, XN_NAT_CAM_ROT, XN_NAT_RENDER_CAMS, XN_NAT_DESTROY_CAM, XN_NAT_SET_FOCUS, XN_NAT_CLOCK,
      XN_NAT_WEATHER, XN_NAT_TIMESCALE, XN_NAT_FADED_IN, XN_NAT_THREAD_ID};
  int ok = scale_signature(rt, XN_NAT_PLAYER_PED_ID, ped, sizeof ped - 1);
  for (size_t i = 0; i < sizeof far_ / sizeof *far_; i++) ok &= scale_signature(rt, far_[i] + 7, count, 4);
  for (size_t i = 0; i < sizeof near_ / sizeof *near_; i++) ok &= scale_signature(rt, near_[i] + 6, count, 4);
  ok &= scale_signature(rt, XN_NAT_CLEAR_FOCUS + 5, count, 4) && scale_signature(rt, XN_NAT_FRAME_COUNT + 5, count, 4);
  if (!ok) { rt_log("FATAL: XNATIVE_CONTROL: this is not the expected game build"); return 0; }
  if (!xnCtlOpen(&g_ctl, path)) { rt_log("FATAL: XNATIVE_CONTROL: cannot read %s", path); return 0; }
  if (cpu_aot_add_thunk2(rt->aot, rt->title_base + XN_NAT_PLAYER_PED_ID, dyn_scene_hook, rt) != CPU_OK) return 0;
  for (size_t i = 0; i < sizeof g_scene_more / sizeof *g_scene_more; i++) {
    uint8_t first = 0;
    g_scene_more[i].rt = rt;
    if (!rt_tp_read(rt, g_scene_more[i].rva, &first, 1) || first != 0x56 ||
        cpu_aot_add_thunk2(rt->aot, rt->title_base + g_scene_more[i].rva, dyn_scene_more, &g_scene_more[i]) != CPU_OK)
      rt_log("[CONTROL] the camera has no call from +%x", g_scene_more[i].rva);
  }
  if (scale_signature(rt, XN_BLAST_RVA, "\x41\x57\x41\x56\x56\x57\x53\x48\x83\xec\x60", 11) &&
      cpu_aot_add_thunk2(rt->aot, rt->title_base + XN_BLAST_RVA, dyn_blast_hook, rt) != CPU_OK) return 0;
  g_ctl_on = 1;
  rt_log("[CONTROL] armed: %s", path);
  return 1;
}
