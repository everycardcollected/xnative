// What exec.c (queues, order, lifetime: pure C) asks of a device. exec_metal.m is one; a test may be another.
#ifndef FULL_EXEC_DEV_H
#define FULL_EXEC_DEV_H
#include "xn_ahead.h"
#include "xn_ticket_count.h"
#include "xn_fill_whole.h"
#include "exec.h"
// The lane copies this guest range into an image before importing it.
typedef struct { uint64_t va, bytes; } ExecLaneBlit;
enum { EXEC_QUERIES = 16384, EXEC_CLOCKS = 2048, EXEC_FLIGHT = 4096, EXEC_PRESENTS = 3, EXEC_PRESENTS2 = 4, EXEC_HW_QUEUES = 3 };
// One object behind a handle. Filled before the handle is given out, read only after, until `alive` falls.
typedef struct {
  _Atomic uint32_t alive; uint32_t kind;         // EXEC_PIPE..., 0 = never made
  uint32_t mesh, depth_write, stencil_write, depth_test, stencil_test, color_write_mask, targets, strip_cut, wave_split, group[3], guest_group[3], color[8], key32;            // pipelines
  uint32_t depth_func;        // pipelines: Metal's compare function, for exec_mark_look.inc
  uint32_t plain_state;       // pipelines: 0 = its draws may not change places with others; else a number for what it writes (xn_masks_last.inc)
  uint32_t format, type, width, height, depth, levels, slices, samples, usage, view;       // textures (as execTexture was told)
  uint8_t placed;              // its storage, when it gets some, lies in a shared heap if it fits (execTexturePlace)
  // by_level (execTextureLazyByLevel, xn_tex_levels.h): `object` has the levels from `held` on. first: the first level somebody
  // needs. held changes with `object`, under ExecMetal.lock, and on a live texture only on the executor's thread. zero_due: just
  // made for conversions, and not zeroed yet. fit_listed: waits to lose some levels. need: the finest level that
  // the conversions being encoded bring (levels_need), else XN_LEVELS_NONE.
  // zero_due also without by_level, for all that execTexturePlace was told: a place still has the bytes of the texture before.
  uint8_t tell_place;   // execTextureTellPlace waits for its storage
  uint8_t by_level, held, zero_due, fit_listed, need; _Atomic uint8_t first;
  // g_xn_levels_check, a bit for each level. unfilled: zeroed and not complete since; unfilled_left: the blocks each still lacks (the
  // executor's thread). unfilled_seen: the rows give it since work number seen_at.
  uint32_t shrunk_frame; uint64_t shrunk_bytes;   // made anew with fewer levels then, and what that gave back; 0: grown again or gone
  struct XnLeft *left;   // xn_left_bound.h; the executor's thread
  uint32_t *unfilled_left; uint32_t seen_at, seen_frame; uint16_t unfilled, unfilled_seen; uint8_t unfilled_how;
  // What the rows of a by_level texture may show (level_run, row_view_locked): the levels from sh_from up to before sh_to; none: the
  // stand-in. filled, a bit each: a conversion or a copy into the level has been encoded, and `object` has it. sh_ticket changed them last;
  // until it has ended, a row the CPU writes gets no more than sh_was_*. rows_due: a row got less than sh_*. All under ExecMetal.lock.
  // due: the levels that the texture's owner says will get more parts soon, as of due_key (level_due). due_held, due_shown, a bit each:
  // held back for that since the storage was made; shown all the same.
  _Atomic uint32_t tm_id; uint16_t due, due_held, due_shown; uint8_t due_told; uint64_t due_key;
  uint16_t filled; uint8_t sh_from, sh_to, sh_was_from, sh_was_to, rows_due; uint64_t sh_ticket;
  uint8_t sh_last;                     // sh_* is a last resort: any level that level_ok lets through replaces it (level_run)
  uint32_t gap_since;                  // the same for one that is hidden for a missing level behind it (gap_look_locked)
  uint32_t wait_since;                 // 3D frame + 1 since which a filled level waits for its queued conversions; 0: none does
  uint64_t again_at;                   // the last ticket that converted into a level which had been filled before (kept_view_locked)
  uint8_t leaving;                     // about to be dropped: its waiting changes stay where they are (up_ready). ExecMetal.lock.
  _Atomic uint16_t queued_level[16];   // queued_uploads of each level
  uint16_t ahead;                      // levels its rows show since shown_ahead (ExecLevelsStats). ExecMetal.lock.
  _Atomic uint64_t early_last;         // the same for early DirectStorage uploads alone (execConvertMaintEarlyRo)
  _Atomic uint64_t queued_last;        // where the newest conversion into it stands among all work (Item.arrival)
  struct LevelCover **covers;          // 16, or NULL: which blocks of a level have been filled, while no row shows it. ExecMetal.lock.
  uint8_t gone_named;   // a job or copy for a level it has not was named in the log (the executor's thread)
  uint16_t switch_levels; uint32_t switch_frame;   // levels its rows show since that 3D frame, until a conversion of one comes (ExecLevelsStats.late_parts)
  uint8_t lazy, ever_written, was_demat, ps_absent /* graphics pipeline without a pixel stage */; uint32_t parent, self_handle, base_level, base_slice; // lazy read-only PlacedSRV / placement-sparse BC1-BC7
  uint32_t head_row, head_view, prev_view, next_view; // intrusive O(1) parent<->row & parent<->view lists (guarded by ExecMetal.lock)
  void *object, *state, *owner, *msc_m2; // the device's (owner = owning Exec *; msc_m2 = height=1 2D mirror for 1D/1DArray)
  void *bind_slots;                                   // optional owned ExecBindSlot[nbind_slots] (compute)
  uint32_t nbind_slots;
  ExecHandle fallback_pipe;                           // optional legacy buffer(0) fallback pipeline handle
  uint64_t bind_plan_hash;
  void *geom_bind_slots;                              // optional owned ExecBindSlot[ngeom_bind_slots] (VS/MS)
  uint32_t ngeom_bind_slots;
  uint64_t geom_bind_plan_hash;
  void *pixel_bind_slots;                             // optional owned ExecBindSlot[npixel_bind_slots] (PS)
  uint32_t npixel_bind_slots;
  uint64_t pixel_bind_plan_hash;
  struct { uint32_t next; uint8_t n; } learn[3];      // XNATIVE_LEARN_FACTS, by stage: the ticket from which the next sample is taken, and how many were
  uint64_t facts_guest[2];                            // the game's code of the geometry stage, and of the pixel or compute stage: names the facts of a stage without plan slots
  void *nb_state;                                     // optional owned ExecNbPipeState* (live specialization state)
  _Atomic(void *) alt_drawn; // xn_pass_twice.inc: the copies of the last pipeline that stood in for this one (without checks, for one text, its fallback) in a draw; NULL: none with copies yet
  void *shader_alt[2]; // xn_shader_alt.inc: the changed copies of object and, compute, of state
  void *form;          // exec_form_facts.inc: the XnFormRow of a compute shader whose fast form takes something for granted, else NULL
  void *pack_stage[2]; // borrowed from the device pack, CS or geometry in [0], PS in [1]
  void *pack_row[2];   // the same rows, also when this pipeline could not take them: counts how often ours runs instead
  void *geom_msc_abi;
  uint32_t geom_msc_abi_bytes;
  uint64_t *geom_msc_const_samp_ids;
  uint32_t *geom_msc_const_samp_bias;
  void *msc_abi;                                      // optional owned DxilAbi* (MSC compute)
  uint32_t msc_abi_bytes;
  uint32_t cs_no_1d; // Nonzero only for a proven 1D-free compute program.
  uint32_t stage_stores; // XN_STAGE_STORES_* of the stages' compiled reflection (0 = unknown)
  uint32_t ps_stage_stores; // XN_STAGE_STORES_* of the pixel stage alone (graphics; 0 = unknown)
  uint32_t geom_stage_stores; // XN_STAGE_STORES_* of the geometry stage alone (graphics; 0 = unknown)
  uint32_t atomic64; // a stage uses 64-bit (ulong) texture atomics (legacy MSL only; Apple9-gated at creation)
  uint64_t *msc_const_samp_ids;                       // optional owned MTLResourceID._impl[n_samp_heap]
  uint32_t *msc_const_samp_bias;                      // optional owned lodBias float-bits[n_samp_heap]
  _Atomic uint64_t last_used_ticket;             // allocYoung guard: latest ticket that encoded this object
  // per-HW-queue explicit-touch ticket watermark (0 = untouched on queue k).
  _Atomic uint64_t last_hw_ev[EXEC_HW_QUEUES];
  // latest HW2 ticket from a ds_early RO upload that wrote this texture (or its root).
  // Checked by explicit consumers (touch_obj, msc_bind_stage, bd_coll_tex, execNbResolve, t_jobs)
  // to promote onto GPU-private d->hw[2]->event without merging ds_early HW2 tickets into global MAINT.sync.
  _Atomic uint64_t last_upload_hw2_ev;
  // Of a storage (execStageOwnWrites). writes_ours: it can be written because our own conversions asked for that, and nobody else had
  // before. game_writes: a resource that the game may write lies on it, or somebody else asked. let: staged although it can be written.
  uint8_t writes_ours, game_writes, let;
  XnAheadPlan ahead_plan;   // [AHEAD_F]
  uint32_t fill_at;         // 1 + its place in the call's XnFillCall.tex (exec_metal.m), else 0. The executor's thread.
  // count of uncompressed partial uploads on this texture before promoting ShaderWrite|PixelFormatView.
  _Atomic uint32_t partial_nonbc_up_count;
  uint64_t upload_version;                  // under the executor lock
  _Atomic uint32_t pending_exports;             // copies back to guest memory, queued on any lane .. their tickets' retire
  _Atomic uint32_t export_held;                 // execExportHoldsStorage has counted this texture
  _Atomic uint32_t pending_uploads;             // MAINT queue + in-flight conversions to this texture
  _Atomic uint32_t queued_uploads;              // MAINT queue conversions not yet encoded into a ticket
  // upload jobs to this texture that sit in queue[MAINT] right now, exactly what a walk of that
  // queue would count. Changed only under e->lock, where the jobs join and leave the queue. Not queued_uploads: that
  // one drops at encode, outside the lock.
  _Atomic uint32_t maint_uploads;
  uint32_t up_first, up_last;               // exec.c's UpNode list: the queued uploads a boost may move, oldest first. Under e->lock
  _Atomic uint32_t rt_live;                      // read-through entries holding a view of `object` (exec_metal rt_entry)
  _Atomic uint64_t p2_read_ev;                   // latest async PRESENT2 p2DoneEvent value reading this texture
  // 1 + the exec arrival counter read when the first view row naming this storage was made (0: never).
  // execMarkRowPublished sets it before the row is written; see up_scoped_req (exec.c) for why that bound suffices.
  _Atomic uint64_t row_pub_arrival;
  // the mip levels named by every view row published on this storage (bit k: level k; a row
  // on the storage itself, a lazy placed SRV, or a level >= 32 sets every bit). Read only for row_pub_level_disjoint.
  _Atomic uint32_t row_pub_levels;
  // `object` is a 2D texture made on mem's dense buffer over the
  // guest bytes themselves (cleared by the SharedLinear -> PrivateTwin swap; a view copies it). lin: the ExecLinLease
  // (refcounted by the parent and every view object made from it; the last drop gives the pages back to mem).
  uint8_t shared_lin;
  void *lin;
  // refcounted ExecRtAliasLease* shared by the parent texture and all views
  // derived from it when `object` lives inside a shared MTLHeapTypePlacement. NULL for standalone/SL textures.
  void *rt_alias;
  // per-stage MscBindPlan* (0 geometry, 1 pixel, 2 compute), built lazily by the exec
  // thread's first MSC bind of a pipeline (__atomic CAS) and freed by its drop. Owner-tagged (plan->owner == this
  // object), so a struct copy of an ExecObject never frees or uses another object's plan. NULL for textures.
  void *bind_plan[3];
  uint8_t plain;       // xn_plain_targets.inc: a texture's storage is made 1 without the GPU's own compression; 2: that was refused
  uint8_t watched;     // xnWatchedOf a graphics pipeline's vertex or mesh shader (xn_no_storage.h)
  uint8_t rt_shader;   // xnRtShaderIndex of a compute pipeline's guest hash; 0: not a ray shader
  uint8_t skin;        // exec_skin_look.inc: a skinning shader, 1 to 5; else 0
  uint8_t marks;       // exec_mark_look.inc: a graphics pipeline with one target, of four integers
  uint8_t parts;       // xn_live_parts.inc: such a pipeline whose vertex shader it can follow
  uint8_t wire;        // xn_wires_after.inc: the overhead wires, played with our translator's program
  uint64_t guest_geom; // pipelines: the game's own hash of the vertex or mesh shader (ExecPipelineDesc.guest_hash[0]), the same in every build of ours; 0: not given (xn_look_marks.h)
  uint8_t boom;        // exec_boom_skip.inc: a particle job over mesh triangles, 1 counts, 2 emits; else 0
  uint8_t lamp;        // exec_lamp_turns.inc: CS_DepthCopy
  uint8_t lists;       // exec_boom_list.inc: a compute pipeline that can take its work from a list
  uint8_t hang_mark;   // xn_hang_marks.h: which of the doubtful jobs of the lighting step; else 0
  uint8_t part;        // xn_hang_names.h: which particle shader of the game this is; else 0
  void *grid_layers;   // xn_grid_layers.inc: pipelines that sort lamps into the grid: the same pipeline once more, its triangles spread over the layers of the pass (a retained MTLRenderPipelineState); else NULL
  _Atomic(void *) road_form;     // xn_road_form.inc: the pipeline with SHADER_FORM_ROAD (SMOOTH_ROAD without a shader pack), a retained MTLComputePipelineState; NULL: none, or not ready
  _Atomic(void *) road_job;      // xn_road_form.inc: the job that makes it, until the row first asks
  _Atomic(void *) second_form;   // exec_form_facts.inc: a compute pipeline's form with facts, a retained MTLComputePipelineState; NULL: none, or not ready
} ExecObject;
enum { EXEC_PIPE_GRAPHICS = 1, EXEC_PIPE_COMPUTE, EXEC_TEXTURE };
extern void *g_exec_jobs_src; // see exec.c
ExecObject *execObject(ExecHandle);              // NULL: no such handle, or dead
ExecObject *execObjectRaw(ExecHandle);           // the slot even after alive==0 (lock-guarded intrusive unlink) until its
                                                 // storage is reclaimed (after dev.drop and the drop's retire), then NULL
// handle storage pool. Ids stay unique; a dropped id's slot is recycled after a quarantine.
// why a dropped handle's slot cannot be reclaimed yet (bitmask, 0 = reclaimable). EXEC_RW_ALIVE..UPLOAD_REF are
// exec.c's own checks; EXEC_RW_DEV_* come from dev.reclaim_why (the device still links or owns something of it).
enum {
  EXEC_RW_ALIVE = 1u << 0,        // alive != 0
  EXEC_RW_PENDING_UP = 1u << 1,   // pending_uploads != 0 (MAINT enqueue .. its ticket's retire)
  EXEC_RW_QUEUED_UP = 1u << 2,    // queued_uploads != 0 (MAINT enqueue .. encode)
  EXEC_RW_RT_LIVE = 1u << 3,      // rt_live != 0 (read-through entries)
  EXEC_RW_UPLOAD_REF = 1u << 4,   // a queued MAINT CONVERT or a live conv_vas entry names it
  EXEC_RW_DEV_ROW = 1u << 5,      // head_row: view rows still linked on it
  EXEC_RW_DEV_VIEWS = 1u << 6,    // head_view: views still linked on it
  EXEC_RW_DEV_VLINK = 1u << 7,    // prev_view / next_view: still on a parent's view list
  EXEC_RW_DEV_PARENT = 1u << 8,   // a view whose parent link was never cleared
  EXEC_RW_DEV_OBJECT = 1u << 9,   // object (Metal texture / buffer / pipeline) still set
  EXEC_RW_PENDING_EX = 1u << 10,  // pending_exports != 0 (exec.c's own check)
  EXEC_RW_DEV_M2 = 1u << 11,      // msc_m2 still set
  EXEC_RW_DEV_STATE = 1u << 12,   // state still set
  EXEC_RW_DEV_UPGRADE = 1u << 13, // a pending usage upgrade names it
  EXEC_RW_N = 14
};
// stuck: handles that failed every look of the fast schedule (24 looks, ~4.6k tickets) and were parked (cumulative);
// parked: still parked now (re-looked in bounded batches until reclaimable); late: parked ones reclaimed later;
// why[b]: of the stuck, how many had EXEC_RW bit b set at their 24th look.
typedef struct { uint64_t handles, slots, live, free, quarantined, reclaimed, reused, stuck, parked, late, why[EXEC_RW_N]; } ExecPoolStats;
const char *execReclaimWhyName(uint32_t bit);    // short name of EXEC_RW bit index `bit` ("alive", "row", ...)
int execReclaimHandle(ExecHandle);               // 1: the dead (alive == 0) handle's slot is quarantined, the id now NULL
void execPoolTick(void);                         // the quarantine clock (each ended ticket)
void execPoolStats(ExecPoolStats *);
uint32_t execCheckAll(const ExecStream *, ExecRefusal *, uint32_t max, int facts, int *dead);
uint32_t execPlanWithFlags(const ExecStream *, ExecEncoder *out, uint32_t max, int no_merge);
uint32_t execFormatBytes(uint32_t format, uint32_t plane, uint32_t *block);   // bytes of a texel or block; 0: not known

typedef struct {
  void *self;
  void *queue;                                   // primary id<MTL4CommandQueue> (hw=0) for memGpuSubmit; NULL: mem keeps the books alone
  uint32_t hw_queues;                            // number of hardware Metal queues (1..EXEC_HW_QUEUES; 0 => 1)
  // One ticket: begin, then jobs and ops in order, then commit. barrier: memGpuSubmit's answer. All on exec's thread.
  void (*begin)(void *self, uint32_t hw, uint64_t ticket, int barrier, const uint64_t wait_ev[EXEC_HW_QUEUES]);
  void (*sync_hw)(void *self, uint32_t dst_hw, const uint64_t wait_ev[EXEC_HW_QUEUES]); // optional: emit waitForEvent on dst_hw before memGpuSubmit
  int  (*serial_only)(void *self);               // optional: non-zero when device requires hw=0 serialization (e.g. pass dump / crumbs)
  int  (*pending_global_sync)(void *self);       // optional: non-zero when device has queued global work (e.g. PFV tex upgrades) requiring hw=0 + all-queue drain/publish
  int  (*take_global_sync)(void *self);          // optional: returns & clears flag if the open ticket performed global work mid-ticket requiring lane_sync publish
  int  (*jobs)(void *self, const ExecConvert *, uint32_t n); // returns 1=encoded ok, 0=refused/dead-job/error
  void (*ops)(void *self, const ExecStream *, const ExecEncoder *plan, uint32_t encoders, uint32_t from, uint32_t to, uint32_t queue, uint64_t submission);
  int  (*present)(void *self, ExecHandle image, const int32_t src[4], uint32_t interval_us, uint64_t token, uint32_t slot); // returns 1=encoded ok, 0=refused
  void (*commit)(void *self);                    // execTicketEnded is called once for it, on any thread, in any order
  void (*post)(void *self);                      // execFinish is to run on Metal's thread; must not call it here
  void (*show)(void *self, uint32_t slot);       // the present's ticket ended: to the display, then execShown. Metal's thread
  int  (*present2)(void *self, ExecHandle plane0, ExecHandle plane1, uint64_t frame_no, uint32_t flags); // returns slot 0..EXEC_PRESENTS2-1 or -1
  void (*show2)(void *self, uint32_t slot);      // present2 ticket ended on d->queue: hand slot to present sink
  void (*drop)(void *self, ExecObject *);        // no work uses it any more
  void (*row)(void *self, uint32_t row);         // no work uses this view row any more
  int (*read)(void *self, ExecHandle, uint32_t level, uint32_t slice, const uint32_t region[6], size_t bytes);  // into the ticket
  int (*read_plane)(void *self, ExecHandle, uint32_t level, uint32_t slice, uint32_t plane, const uint32_t region[6], size_t bytes); // optional: explicit plane (0=default, 1=depth, 2=stencil) without view creation
  void (*read_out)(void *self, void *out, size_t bytes);      // after it ended
  void (*faults)(void *self);                    // after a present's ticket: look at the fault block
  size_t (*diag)(void *self, uint64_t ticket, char *out, size_t max); // optional per-ticket diagnostic
  uint32_t (*drain_uav_dirty)(void *self, uint32_t *rows, uint32_t max); // optional GPU UAV-dirty row bitset drain
  void (*inv_rt)(void *self, uint64_t va, uint64_t bytes); // optional HW RT AS invalidation on guest VA free
  void (*destroy)(void *self);
  void (*set_max_barriers)(void *self, int enable); // optional lock-free callback (called under e->lock): force conservative barriers (replay --max-barriers)
  uint64_t (*present2_dropped)(void *self);         // optional: counted EXEC_PRESENT2_DO_NOT_WAIT / timeout / teardown drops (F12b)
  int (*wait_present2)(void *self, uint32_t flags); // optional: wait/check for a free presenter slot BEFORE open_batch (1=ready, 0=skip/dropped)
  void (*wake_shutdown)(void *self);                // optional: wake blocked waits on execFault / execDestroy
  void (*quiesce)(void *self);                      // optional: drain async completion/finish queues after exec thread exits, before gone drain & destroy
  void (*queue_barrier)(void *self);                // optional: cross-queue WAIT/WAIT_LABEL sync before next ops/present on this queue
  void (*set_pass_prof)(void *self, int mode, uint64_t gen); // optional fast callback (under e->lock): arm/disarm runtime PASS_PROF
  int  (*detach_pass_prof)(void *self, uint64_t disarm_gen, void **out_state); // optional fast O(1) callback (under e->lock): disarm & detach accumulator
  int  (*finish_pass_prof)(void *self, void *state, void *out); // optional (outside e->lock): emit summary & fill ExecPassProfSnapshot
  void (*set_timed_can_opt)(void *self, int enable);// optional lock-free callback (under e->lock): keep can_opt=1 under EXEC_TIMES
  void (*cancel_maps)(void *self, uint64_t before_ticket); // optional: rollback pending memGpuMap edits on failed map_run()
  void (*flush_retired)(void *self); // optional (called outside e->lock): flush remaining DYNAMIC retirements once per execFinish batch under pressure
  uint64_t (*plan_digest)(void *self, uint64_t *out_tickets); // optional: cumulative deterministic 64-bit plan hash & committed ticket count
  int (*encode_failed)(void *self); // optional: finalize pending ticket encoders & report 1 if mandatory encoder creation failed (t_commit will abort)
  void (*abort_ticket)(void *self, const char *why); // optional: abort an open ticket without committing to GPU (must end via execTicketEnded(e, t, 1, ...))
  int (*commit_checked)(void *self); // optional: serialize final GPU enqueue against submit_halted via execCommitTryBegin/End (1=submitted, 0=aborted)
  // Encode poison fills after imports and before the stream.
  int  (*lane_fills)(void *self, const ExecConvert *fills, uint32_t n);
  // Copy each guest range once for GPU_CONV_SRC_LANE_IMAGE imports and end the lane when n is zero.
  int  (*lane_blits)(void *self, uint64_t arrival, const ExecLaneBlit *blits, uint32_t n);
  // Select the images for comparison before conversion and retire them with the encoding ticket afterwards.
  int  (*lane_images)(void *self, uint64_t arrival, int retire, uint64_t *bytes);
  // Keep the host snapshots until the call with n equal to zero after conversion.
  int  (*export_befores)(void *self, const ExecBefore *b, uint32_t n);
  // the H ring (made once; returns its host address, NULL: refused), and an H probe's ring offsets
  // (selected around its jobs as the befores; n == 0 after them). NULL: H is refused.
  void *(*h_ring)(void *self, uint64_t bytes);
  int  (*h_dsts)(void *self, const ExecHDst *d, uint32_t n);
  void (*h_inspect)(void *self, ExecHandle h, char *buf, uint32_t cap);
  // async PRESENT2 off HW0 + host-owned VIEWS[] staged publication for pending RO uploads.
  int  (*present2_async)(void *self, ExecHandle plane0, ExecHandle plane1, uint64_t frame_no, uint32_t flags, const uint64_t wait_ev[EXEC_HW_QUEUES]);
  int  (*present2_inflight)(void *self);
  int  (*stage_view_row)(void *self, ExecHandle upload, uint32_t new_row, uint32_t new_gen, uint32_t old_row, uint32_t old_gen);
  int  (*has_ready_staged_views)(void *self);
  void (*flush_staged_views)(void *self);
  // memGpuRangeRbAlias for the guest range (MEM_RB_* bits). Optional: NULL makes every scoped upload fall
  // back to the all-HW wait (aliasing unknown).
  uint32_t (*range_alias)(void *self, uint64_t va, uint64_t bytes);
  // one t_jobs call for nitems coalesced upload items (item k is jobs [ends[k-1], ends[k]); ends[-1] = 0).
  // item_failed[k] = 1 when item k had a refused/dead job (its other jobs still encode, as t_jobs). Returns 0 only when
  // the encode itself failed: exec then fails every item of the call. Optional: NULL disables coalescing.
  int  (*jobs_multi)(void *self, const ExecConvert *jobs, uint32_t n, const uint32_t *ends, uint32_t nitems, uint8_t *item_failed);
  // the physical page (64 KiB) GPU-mapped at guest va by the committed mappings now, MEM_NONE when none
  // (memGpuPageAt). Lets a MEM_RB_MULTI_VA upload compare in-flight guest writers by physical page. Optional: NULL
  // makes every MULTI_VA upload fall back.
  uint32_t (*gpu_page_at)(void *self, uint64_t va);
  // a dropped object's storage may be recycled (dev.drop ran, its retire ticket ended) when the device holds no
  // link to it (intrusive lists, owned resources, pending work). Returns the EXEC_RW_DEV_* bits of what still
  // holds it (0 = reclaimable). Called outside e->lock. Optional: NULL = always 0.
  uint32_t (*reclaim_why)(void *self, const ExecObject *o);
  // drain ticket t's own UAV-dirty slot (exec_rb_slots.h): up to max rows, the slot freed on the final
  // chunk (fewer than max returned); *noslot = 1 when t has none (its rows are in the global drain_uav_dirty bitset).
  // max == 0: release t's slot, its bits OR'd into the global bitset. Called after t ended (gfxEnded). Optional: NULL
  // = every ticket NOSLOT.
  uint32_t (*drain_uav_dirty_ticket)(void *self, uint64_t t, uint32_t *rows, uint32_t max, int *noslot);
  // a one-line summary of every queue's event progress into buf (NUL-terminated); returns its length.
  // Lock-free (callable while a queue is wedged). Optional: NULL = execQueueProgress writes "".
  size_t (*queue_progress)(void *self, char *buf, size_t cap);
  // nonzero when HW RT runs in --hw-rt only mode (exec_metal: d->rt made before execMake and
  // never re-made; execRtOnly). Every BUILD_AS / COPY_AS then writes guest memory only inside [dst_va, dst_va + 64 KiB)
  // (the header / post-build query words; the BVH lives in Metal-private objects), exactly the span gfx invalidates
  // at put (gfx_queue.c). 0 (a zero-initialized test device): gate B keeps the conservative [0, UINT64_MAX) span.
  uint32_t rt_only;
  // called by exec's begin() on the exec thread before anything of the next ticket
  // touches a queue (memGpuSubmit included), with no exec lock held. The device performs any pending live
  // MTL4CommandQueue swap there and returns the new primary (hw=0) queue when hw0 was swapped (exec then hands it to
  // memGpuSubmit), else NULL. A failed swap publishes device-lost itself. Optional: NULL = no live recovery.
  void *(*recover_poll)(void *self);
  // nonzero when the device runs 64-bit (ulong) texture atomic_max/min on RG32Uint/Sint with ShaderAtomic
  // (MTLGPUFamilyApple9). Read by execSupportsAtomic64. 0 (a zero-initialized test device): no 64-bit atomics.
  uint32_t atomic64;
  // optional hw0 event (id<MTLSharedEvent>) + wait-max notifier for precise same-queue
  // waits in memGpuSubmitEx on narrowed live remaps. NULL = fall back to full m->turn self-drain.
  void *hw0_event;
  void (*note_hw0_wait)(void *self, uint64_t val);
  // Return the last consecutive successful HW0 ticket without locking, or use execEnded if absent.
  uint64_t (*hw0_done)(void *self);
  // lock-free count of in-flight GPU tickets on hardware queue `hw` (0 = GPU idle).
  // Optional: NULL falls back to (hw_committed[hw] > hw0_done / execEnded).
  uint32_t (*hw_outstanding)(void *self, uint32_t hw);
  // pre-materialize non-demat lazy upload targets outside e->lock before up_hw2_why so
  // brand-new streaming textures run on HW2 instead of falling back with EXEC_UP2_LAZY. Optional: NULL = legacy.
  int (*materialize_upload_targets)(void *self, const ExecConvert *jobs, uint32_t n);
  // called outside e->lock BEFORE queuing row retirement (execRowRelease /
  // execRowReleaseAfterQueuedGen). Marks the row generation retiring under the device lock and returns the
  // highest ticket already encoding a GPU patch for this row (0 if none) to include in the retirement fence.
  // Work queued before the release still reads the row, so waiting changes of it are made all the same, until row_leaving.
  uint64_t (*row_retiring)(void *self, uint32_t row, uint32_t generation);
  // Physical bytes behind each of `n` textures: the allocation's size. 0 for a dead handle, a view, and storage that is
  // lazy, SharedLinear or in a shared heap. Any thread, no e->lock held; takes the device lock. Optional: NULL.
  void (*tex_phys_bytes)(void *self, const ExecHandle *h, uint32_t n, uint64_t *bytes);
  // Before drop, outside e->lock. The ticket not ended yet that uses texture o: drop it after that. 0: none, and from now on no waiting
  // row change or clearing for o goes into a ticket. Optional: NULL = always 0.
  uint64_t (*leaving)(void *self, ExecObject *o);
  // The same as leaving for a row, before dev.row, when all work queued before its release has ended. The ticket not ended yet that changes
  // the row: drop it after that. 0: none, and from now on no waiting change of the row goes into a ticket. Optional: NULL = always 0.
  uint64_t (*row_leaving)(void *self, uint32_t row);
  // [PUB_TEX]: the last ticket that changes the row; UINT64_MAX: a change waits and has none yet. 0: the row is another's by now, or never changed.
  uint64_t (*row_changed)(void *self, uint32_t row, uint32_t gen);
  // [PUB_TEX]: sets t_exec_stage.pair, for a new row that is refused before stage_view_row is asked.
  void (*row_pair)(void *self, uint32_t old_row, uint32_t old_gen, uint32_t new_row, uint32_t new_gen);
  // XNATIVE_MEMGATE=1, no e->lock held: may a shader that still runs see a level that these uploads fill? 0: none of them, 1: one of them,
  // 2: a texture among them does not keep which levels its rows show. Optional: NULL = not counted.
  int (*levels_seen)(void *self, const ExecConvert *jobs, uint32_t n);
  void (*freed_rt)(void *self, uint64_t va, uint64_t bytes);   // optional, any thread: execFreedRt
} ExecDev;
void memGpuCancelMaps(Mem *, uint64_t before_ticket);
Exec *execMake(const ExecDev *, Mem *, const ExecConfig *, ExecErr *);        // what execCreate does behind the device
void *execDevOf(Exec *);
const ExecConfig *execConfigOf(Exec *);
uint64_t execEnded(Exec *);                      // lock-free contiguous completion frontier across all HW queues
uint64_t execBatchIdleFlushStats(Exec *, uint64_t *out_pre, uint64_t *out_post);
// lock-free fast-path wake when hw0 drains
// to idle (hwOutstanding[0]: 1 -> 0) while the exec thread is sleeping.
void execPokeHw0Idle(Exec *e);
void execPokeHw0Drop(Exec *e, uint32_t new_out);
uint64_t execHw0PokeWakes(Exec *e);
typedef struct {
  uint64_t hw0_flushes, hw0_dry, hw0_fence;
  uint64_t sig_coal, sig_flush_wait, sig_flush_cpu;
} ExecBatchSplitStats;
void execBatchSplitStats(Exec *e, ExecBatchSplitStats *out);
int execStreamNeedsPrimaryHw(const ExecStream *s, int *need_all_sync); // strict allow-list check (internal/tests)
// over: records beyond Metal's limits, at op `over_op`; failed: a Metal error, with its text.
// failed == EXEC_TICKET_END_RECOVERED: the GPU failed the ticket and the device recovered its queue live (it
// already reported a scoped "gpu-recovered" fault). The ticket still ends as failed for its own waiters and for
// ExecConfig.ended (EXEC_ENDED_FAILED), but it does not stop submission, set the first failed ticket, latch memory's
// failure state or publish device-lost.
enum { EXEC_TICKET_END_RECOVERED = 2 };
void execTicketEnded(Exec *, uint64_t ticket, int failed, const char *text, uint32_t over, uint32_t over_op);
// Pass the reserved ticket for a real commit, or zero for a gate probe.
int execCommitTryBegin(Exec *, uint64_t ticket);
// Executor thread only. End coalescing after the current complete submission.
int execSealBatch(Exec *, uint64_t ticket);
void execCommitEnd(Exec *);
int execDebugLabelInfo(Exec *, uint64_t va, uint64_t *out_ticket, uint64_t *out_value);
uint64_t execDebugDueCount(Exec *);
void execFinish(Exec *);
void execShown(Exec *, uint32_t slot, uint64_t token, uint64_t host_ns);
int execRowTake(Exec *, uint32_t row);           // 1: the row was free and is taken; else the abort was called
ExecHandle execAdd(Exec *, const ExecObject *);  // 0: full
ExecCounts *execCounts(Exec *);                  // atomic adds only
void execDeferAfterQueued(Exec *, void (*fn)(void *), void *ctx);
// Verify ExecBreakdown ring-pool invariants against a shared-pool byte cap (0 = the device's cap, ring_shared_pool_cap).
// Returns 1 if within cap (and zero flight bytes), 0 on violation with detail in why[160].
int execCheckRingPoolCap(const ExecBreakdown *b, uint64_t cap_bytes, char why[160]);

// Internal capture and replay hooks.
typedef enum {
  EXEC_Q_SUBMIT = 0, EXEC_Q_SIGNAL = 1, EXEC_Q_WAIT = 2,
  EXEC_Q_WAIT_LABEL = 3, EXEC_Q_PRESENT = 4, EXEC_Q_PRESENT2 = 5,
  EXEC_Q_CONVERT = 6,
} ExecQueuedKind;

typedef struct {
  ExecQueuedKind kind;
  uint32_t queue;
  uint64_t arrival, number;
  const ExecStream *stream;
  const ExecConvert *jobs; uint32_t njobs;
  const ExecFence *fence; uint64_t value, cell;
  uint64_t va, mask; uint32_t word; ExecCmp cmp;
  ExecHandle image; int32_t src[4]; uint32_t interval_us; uint64_t token;
  ExecHandle plane0, plane1; uint64_t frame_no; uint32_t p2_flags;
  int released;   // Set for internal queues in the state dump.
} ExecQueued;

enum {
  EXEC_FLAG_SHADER_VALIDATION = 1u << 16,
};
uint32_t execHandles(void);
ExecQueueType execQueueType(Exec *e, uint32_t queue);
// Shut (shut != 0) or open (shut == 0) the regular-item admission gate.
// While shut, only synchronous ahead items (execMapSync, execConvertSync, execReadTexture*) bypass
// the gate; execGate(e, 1) promotes already-queued ahead items to the head prefix of their queues
// (preserving relative order among ahead items). Those promoted ahead items keep their head-prefix
// position if the gate reopens before exec's thread drains them.
void execGate(Exec *e, int shut);
enum { XN_TEST_WRITTEN = 0x100 };   // in `type`: the image the row writes
int execTestTypeView(Exec *e, uint32_t row, uint32_t type, void **bound, void **view);   // exec_metal.m
typedef struct { uint64_t made, left, compared, differ, moved, planted, found; } ExecTestQuick;
void execTestQuickBind(uint32_t mode, ExecTestQuick *counts);   // exec_quick_bind.inc
void execTestOnItemRun(Exec *e, void (*fn)(void *ctx, uint32_t queue, uint64_t arrival), void *ctx, int old_order);
// Walk all queued non-READ items across queues 0..MAINT in ascending arrival order.
// Callback runs under e->lock (so stream/jobs/fence pointers stay valid); must ONLY call
// lock-free or handle_lock-only queries (execHandles, execObject, execQueueType,
// execCaptureKey32, execCaptureTex, execCaptureLimits, execCaptureFormatBytes).
// Must NOT call execCaptureSet, execCaptureRows/Samplers/Pipeline, or any locking/blocking exec* API.
void execQueued(Exec *e, void (*fn)(void *ctx, const ExecQueued *), void *ctx);
// Quiesce in-flight/queued work and toggle max-barriers mode atomically under e->lock.
// Must be called from an external thread outside open execBatchBegin batches, exec/capture
// callbacks, and paused execStopAt holds.
void execSetMaxBarriers(Exec *e, int enable);

// HDR10: plane 0 holds BT.2020 / PQ code values (XNATIVE_HDR, xn_hdr.h).
enum { EXEC_PRESENT2_DO_NOT_WAIT = 1u << 0, EXEC_PRESENT2_HDR10 = 1u << 1, EXEC_PRESENT2_KNOWN = 3u };
void execPresentPlanesEx(Exec *e, uint32_t queue, ExecHandle plane0, ExecHandle plane1, uint64_t frame_no, uint32_t flags);
uint64_t execPresent2Dropped(Exec *e);

// Capture map conversions without taking an extra lock when the hook is unset.
// Invoked on exec's worker thread (outside e->lock, right next to dev.jobs) whenever
// map_run() emits count > 0 conversion jobs for ops [op_from, op_to) of (queue, submission).
// Contract:
//   - Callers must serialize execSetMapConvertTap with execDestroy(e) (never call concurrently
//     with or after execDestroy).
//   - `jobs` is a borrowed stack buffer valid only for the duration of the callback; copy any
//     needed entries before returning.
//   - Runs on exec's worker thread; must NOT call worker-blocking exec* APIs (execDrain,
//     execMapSync, execReadTexture*, execSetMaxBarriers).
//   - `ctx` must remain valid until either execSetMapConvertTap(e, NULL, NULL) returns or
//     execDestroy(e) completes.
//   - When called outside exec's worker thread while a prior tap invocation is in flight,
//     execSetMapConvertTap waits strictly for that prior invocation generation to return
//     (never blocking on invocations of a newly installed replacement callback).
typedef void (*ExecMapConvertTapFn)(void *ctx, uint32_t queue, uint64_t submission,
                                    uint32_t op_from, uint32_t op_to,
                                    const ExecConvert *jobs, uint32_t count);
void execSetMapConvertTap(Exec *e, ExecMapConvertTapFn fn, void *ctx);
uint32_t execMapConvertTapWaiters(Exec *e);

// Exact count of queued non-READ items across queues 0..MAINT (O(1), allocation-free under e->lock).
uint64_t execQueuedCount(Exec *e);

// Optional timing hooks.
enum {
  EXEC_PASS_PROF_OFF     = 0,
  EXEC_PASS_PROF_ENC     = 1,
  EXEC_PASS_PROF_BARRIER = 2,
  EXEC_PASS_PROF_PIPE    = 3,
};

typedef struct {
  uint8_t kind, mesh, is_mixed; // is_mixed: 1 multi-pipeline segment (pipe/key32 0); 2 folded pipe-mode run, head's pipe/key32
  uint32_t pipe, key32, max_tg, tgm;
  uint16_t res_w, res_h;
  uint32_t calls, disps, ind, bars, mixed_segs;
  uint64_t total_tg;
  uint32_t max_g[3];
  double total_ms;
} ExecPassProfBucket;

typedef struct {
  uint64_t ticket;
  uint8_t hw, kind, mesh, npipes, npipes_sat, bar_pre, valid;
  uint16_t kmask, res_w, res_h;
  uint32_t seg_idx, first_op, ops, pipe, key32, alt_key32;
  uint32_t count, ind_count, barriers;
  uint64_t total_tg;
  uint32_t max_g[3];
  double ms, t0, t1;
  char rt[64];
} ExecPassProfSeg;

typedef struct {
  int mode; // EXEC_PASS_PROF_ENC..EXEC_PASS_PROF_PIPE
  uint32_t tickets, segs, drop_segs, drop_splits;
  uint32_t drop_buckets, drop_spans, drop_seg_records, alloc_failed;
  double ugpu_ms, span_ms, sum_ticket_ms, sum_seg_ms, seg_ugpu_ms;
  ExecPassProfBucket *buckets;
  uint32_t nbuckets;
  ExecPassProfSeg *seg_list;
  uint32_t nseg_list;
} ExecPassProfSnapshot;

// Quiesce in-flight/queued work and arm/disarm runtime pass profiling (0=off, 1=enc, 2=barrier, 3=pipe).
void execSetPassProf(Exec *e, int mode);
// Quiesce, disarm runtime pass profiling, emit stderr summary, and transfer full bucket/segment snapshot to `out`.
// Returns 1 if a non-empty snapshot was taken, 0 otherwise. Release via execFreePassProf().
int execTakePassProf(Exec *e, ExecPassProfSnapshot *out);
void execFreePassProf(ExecPassProfSnapshot *snap);
// Quiesce in-flight/queued work and toggle can_opt + TicketBatch coalescing under EXEC_TIMES (replay --perf --can-opt).
void execSetTimedCanOpt(Exec *e, int enable);
// Cumulative CPU time (user + system, nanoseconds) consumed by exec's worker thread (Mach THREAD_BASIC_INFO).
uint64_t execCpuNs(Exec *e);

// Named scoped-fault counters & error-aware fence notifications.
// `total` sums all root fault categories (device_lost + dead_handle + ... + other);
// `dep_invalidated` counts downstream dependent streams/presents dropped after a failed producer.
typedef struct {
  uint64_t total;
  uint64_t device_lost;
  uint64_t dead_handle;
  uint64_t refused_stream;
  uint64_t ticket_order;
  uint64_t missing_signal;
  uint64_t pso_failed;
  uint64_t stream_touched;
  uint64_t records_over_limit;
  uint64_t gpu_store_unmapped;
  uint64_t descriptor;
  uint64_t dead_conv_job;
  uint64_t other;
  uint64_t dep_invalidated;
} ExecFaultCounts;
ExecFaultCounts execFaultCounts(Exec *e);
// Split scoped fault accounting vs emission: CountOnly atomically records the fault
// counter before releasing per-queue order_turn (zero locks, zero stderr I/O, visible immediately
// to --stop-frame); EmitOnly delivers the fault callback / stderr strictly after order_turn release
// without double-counting. (Never use for fatal "device-lost" faults.)
void execFaultCountOnly(Exec *e, const char *name);
void execFaultEmitOnly(Exec *e, const char *name, const char *format, ...) __attribute__((format(printf, 3, 4)));

typedef void (*ExecFenceNotifyExFn)(void *ctx, int err);
// Error-aware fence notification (primary API used by gfx_fence.c & xnative_run.m):
//   Returns  1: already satisfied (fn invoked synchronously with err=0)
//   Returns  0: pending registration (fn invoked later with err=0 on completion or err=1 on failure/device-lost/destroy)
//   Returns -1: already in failed span or device-lost (fn invoked synchronously with err=1)
// Note: Legacy void-returning execFenceNotify() (zero production callers) has no error channel; it fires only
// when *cell >= value (including if a later healthy signal or execFenceSet reaches value) and is dropped on
// device-lost / execDestroy.
int  execFenceNotifyEx(ExecFence *f, uint64_t value, ExecFenceNotifyExFn fn, void *ctx);
int  execFenceFailed(const ExecFence *f, uint64_t value);
// Returns 1 if the fence has an active unsatisfied failure span (hi > *cell) or device-lost/quit.
int  execFenceHasFailure(const ExecFence *f);
// Enqueue an ordered failed-producer marker on title queue `queue` (e.g. after front-end PSO refusal)
// so any subsequent SIGNAL on that queue fails its fence and invalidates dependents without killing exec.
// `labels` (optional) records non-clock label writes from the refused stream(s) so dependent WAIT_LABELs fail accurately.
void execQueueFailProducer(Exec *e, uint32_t queue);
void execQueueFailProducerLabels(Exec *e, uint32_t queue, const ExecLabel *labels, uint32_t nlabels);
// Enqueue an ordered queue-state reset marker (called on queue destroy/create before reusing queue index).
void execQueueReset(Exec *e, uint32_t queue);
// process-wide probe of the pipeline cache's heavy (>= 64 KiB) compiles queued or running, for the
// [PSO_STRICT_WAIT] line. The backend installs it (cacheHeavyQueued); 0 when none is installed.
void execSetPsoHeavyProbe(uint32_t (*fn)(void));
uint32_t execPsoHeavyQueued(void);
// Internal exact per-request pipeline creation outcome (D7/X11, keeps frozen include/exec.h untouched).
typedef enum {
  EXEC_PIPE_OUTCOME_UNKNOWN     = 0,
  EXEC_PIPE_OUTCOME_MEM_HIT     = 1,
  EXEC_PIPE_OUTCOME_WAIT_HIT    = 2,
  EXEC_PIPE_OUTCOME_ARCHIVE_HIT = 3,
  EXEC_PIPE_OUTCOME_COMPILED    = 4,
  EXEC_PIPE_OUTCOME_FAIL        = 5,
} ExecPipeOutcome;
ExecHandle execPipelineEx(Exec *e, const ExecPipelineDesc *x, ExecPipeOutcome *out_outcome, char why[160]);
// Cumulative deterministic 64-bit plan digest across all committed tickets.
// Works identically with 0 observers or N observers; returns 0 if backend does not implement plan_digest.
uint64_t execPlanDigest(Exec *e, uint64_t *out_tickets);
// Arm env-driven single-frame encoder-level PASS_PROF (`enc`) target frame on `e`.
// Does NOT register an observer until cur_frame_3d reaches `target_frame` (and automatically
// unregisters once the target-frame summary finishes, with runtime execSetPassProf taking precedence).
void execRegisterEnvPassProfEnc(Exec *e, uint64_t target_frame);
// Called by backend at ticket begin (strictly OUTSIDE e->lock) to register/unregister the
// single-frame env ENC observer on cur_frame_3d transitions (fast-paths when unarmed).
void execEnvPassProfSync(Exec *e, uint64_t cur_frame_3d);
// Reserved internal executor queue slots:
// Title queues occupy [0, EXEC_MAPS_QUEUE). MAPS (15) owns page map/unmap traffic; MAINT (16) owns
// maintenance conversions, DirectStorage conversion->fence signals, and synchronous texture readbacks.
enum { EXEC_MAPS_QUEUE = 15u, EXEC_MAINT_QUEUE = 16u };
// Explicit conversion homes & VA lifetime hooks (keeps frozen include/exec.h untouched):
// - execConvertAsyncOnQueue: FIFO conversion on title queue `queue` (< EXEC_MAPS_QUEUE).
// - execConvertMaintUpload: signalless device-global CPU->GPU upload on MAINT (16). A failure invalidates
//   only the one title SUBMIT whose put-order window covers it; never fails any fence.
// - execConvertAsyncMaintBackground: signalless GPU->CPU writeback on MAINT; failures never fail any
//   fence nor title SUBMIT (fault counters only).
// - execConvertMaintOwned + execSignalMaintOwned: DirectStorage conversion->fence ownership. Returns the
//   conversion's MAINT seq (0 if refused); the owned signal fails iff one of its own [own_lo, own_hi]
//   conversions failed (own_lo == 0: owns nothing, never fails from conversions).
// - execSignalMaint: legacy unowned MAINT SIGNAL; consumes the oldest outstanding unowned failure
//   (execConvert/execConvertAsync) queued before it. Returns 1 if admitted, 0 if refused/dead/halted.
// - execMapAsyncEx: async MAPS (15) edit delivering exact per-request (ok, ticket) to `done`.
// - execVaInUse / execSetVaProgress: exact queued WAIT_LABEL + queued/in-flight CONVERT VA tracking.
// AS_CHECK (exec_as_check.inc), measuring only: a job that brings a texture's bytes home into vertices [vlo, vhi) a ray structure build of the same list reads.
typedef struct { uint64_t va, bytes, vlo, vhi; uint32_t texture, stride, format; } XnAsHomeJob;
extern uint32_t g_xn_as_check;
void execAsHomeNote(const XnAsHomeJob *j, uint32_t n);   // before the jobs are queued
void execConvertAsyncOnQueue(Exec *e, uint32_t queue, const ExecConvert *jobs, uint32_t n,
                             ExecConvertCommitFn on_commit, void *ctx);
void execConvertMaintUpload(Exec *e, const ExecConvert *jobs, uint32_t n);
// DirectStorage early RO upload (xn_tm_game.c U_EARLY): decoupled from global MAINT.sync.ev[2] on HW2
// until a guest-visibility boundary (execPromoteDsEarlyHw2) or explicit consumer promotes GPU-private hw[2]->event.
void execConvertMaintEarlyRo(Exec *e, const ExecConvert *jobs, uint32_t n);
void execPromoteDsEarlyHw2(Exec *e, int mark_vis);
void execNoteDsEarlyExplicitPromote(Exec *e);
// execConvertMaintUpload for parts a GPU raw write made Cpu (gfx emit_ended_cb: re-uploads after a ticket's
// raw writes ended), not CPU-authored ones: never passes gate A by the XNATIVE_UP_ROWPUB contract.
void execConvertMaintUploadGpuEnded(Exec *e, const ExecConvert *jobs, uint32_t n);
// Priority signalless RO revive upload on MAINT (16): runs ahead of older queued non-map title
// SUBMITs (and non-conflicting MAINT items) so lazy SRV materialization + upload + patchViewRows
// execute atomically in one GPU ticket before queued draws can sample an all-zero or dummy texture.
void execConvertMaintRevive(Exec *e, const ExecConvert *jobs, uint32_t n);
// Promote an already-queued RO CONV_SCOPE_UPLOAD on MAINT containing `h` to revive priority.
int execBoostMaintUploadForTex(Exec *e, ExecHandle h);
void execTestBoostWalk(Exec *e);   // unit tests: boosts walk the whole queue instead of the texture's list
uint32_t execTestMaintDump(Exec *e, ExecHandle first, uint64_t *out, uint32_t cap);   // unit tests: queue[MAINT] in numbers
// Wait for any queued/in-flight RO upload of texture handle `h` on MAINT to complete on GPU.
int execTexUploadPending(ExecHandle h);
int execTexExportPending(ExecHandle h);   // a copy back to guest memory is queued or in flight: its storage must stay
int execExportHoldsStorage(Exec *e, ExecHandle h);   // the same, asked last by a give-back: counted for [EXPORT_HOLD]
void execExportHoldStats(const Exec *e, uint64_t *asks, uint64_t *textures);
// Rows belong to textures, not to slots: a staged row shows the other texture to whoever reads it through another slot as well. So a row that
// unfinished work can have in use is not staged (MEM-64). shown: execArrivalEpoch + 1 when the row first went into a shader-visible slot,
// 0: it is in none yet, so no work can read it.
int execStageViewRowForUpload(Exec *e, ExecHandle upload, uint32_t new_row, uint32_t new_gen, uint32_t old_row, uint32_t old_gen, uint64_t shown);
// Why stage_view_row refused, for [PUB_WHY]: the device sets t_exec_stage.why before it returns 0. old: what the slot had, a row, nothing (an
// empty view) or words that could not be read. at: execArrivalEpoch when the row was
// found free to stage; work put later finds its own texture there. newest: the newest work by then that may read descriptors. again: the row had
// been staged before.
enum { EXEC_NS_NONE, EXEC_NS_ARGS, EXEC_NS_SAME_ROW, EXEC_NS_UPLOAD, EXEC_NS_NEW_GONE, EXEC_NS_NEW_WRITES, EXEC_NS_NEW_PARENT, EXEC_NS_NEW_PATCH, EXEC_NS_NEW_VIEW,
       EXEC_NS_OLD_GONE, EXEC_NS_OLD_STAGED, EXEC_NS_OLD_PATCH, EXEC_NS_OLD_WRITES, EXEC_NS_OLD_LAZY, EXEC_NS_TYPE, EXEC_NS_CLASS, EXEC_NS_OLD_STAND_IN,
       EXEC_NS_OLD_CHANGES, EXEC_NS_OTHER_OLD, EXEC_NS_OTHER_EMPTY, EXEC_NS_MEMORY, EXEC_NS_IN_USE, EXEC_NS_COUNT };
enum { EXEC_OLD_ROW, EXEC_OLD_EMPTY, EXEC_OLD_UNREAD, EXEC_OLD_COUNT };
// first_why: why the refusal just before, for the same upload and slot, was one of a shared row. old_row, old_gen, old_tex: the slot's row and its
// texture, old_at: the ticket that had changed that row last (both 0: not known), for [PUB_TEX].
// now: what the GPU finds in the old row at this moment; to_first: the first level that it shows of its own texture, or will when its change has
// ended; new_first: the first level that the new row would show; since: XnRowNow.since.
enum { XN_LEVEL_NONE = 255 };   // the stand-in, or no row
typedef struct { ExecHandle tex; uint8_t first; int8_t since; } XnRowNow;   // tex 0: nothing. since: work was handed over since the row was staged; -1: it was not staged, or long ago
// pair: the slot's old row and the new one; shared: and the shared row, which was refused before a row of the slot's own was tried. step: the new row's last change against the old one's; the others: what their views name.
enum { XN_STEP_NEVER, XN_STEP_OLDER, XN_STEP_EQUAL, XN_STEP_NEWER };   // NEVER: the new row has not been changed since it was made
typedef struct { uint8_t known, by_level, step, channels, old_staged, old_level, new_level, old_end, new_end; uint16_t old_slice, old_slices, new_slice, new_slices; } XnRowPair;   // channels: the same ones
typedef struct { uint8_t why, again, old, first_why, to_first, new_first; XnRowPair pair, shared; XnRowNow now; uint32_t old_row, old_gen; ExecHandle upload, old_tex, new_tex; uint64_t at, newest, old_at; } ExecStageSaid;
extern _Thread_local ExecStageSaid t_exec_stage;
// The last refusal on this thread was about the new row: a row that nobody has read yet could be staged in its place.
int execStageOwnHelps(void);
void execStageOwnWrites(Exec *e, int on);              // a texture that only our own conversions can write counts as read-only for staging
void execTextureGameWrites(Exec *e, ExecHandle h);     // a resource that the game may write lies on h's storage
// The row shows another texture for now, or the ticket that changes it has not ended.
int execRowChanging(Exec *e, uint32_t row, uint32_t gen);
// 1: the GPU's row shows what it is to show, and no change of it is on its way or running. Then another row can be staged over it. A row that is gone counts as settled.
int execRowSettled(Exec *e, uint32_t row, uint32_t gen);
// Counts only (ExecLevelsStats.row_late, [ROW_LATE]). Late: the row has a change of its own that has not run; without a lock. Note: such a row goes into the
// slot at guest address `slot` unstaged, over old_row, another live one. Counted if work that may read the slot has not ended (execReadersLeft, takes Exec.lock).
int execRowLate(Exec *e, uint32_t row, uint32_t gen);
int execRowLateBlack(Exec *e, uint32_t row, uint32_t gen, uint32_t old_row, uint32_t old_gen, int how);   // how 0: 2 if the slot shows nothing and the row another texture; does it show nothing, while old_row shows something and has readers? 1, 2: counts one that was staged, one that could not be
void execRowLateNote(Exec *e, uint32_t row, uint32_t gen, uint32_t old_row, uint32_t old_gen, uint64_t slot);
int execReadersLeft(Exec *e);
uint32_t execStageWhy(void);                           // EXEC_NS_*: why the last row of this thread was not staged
// Every submission with work of the game put up to this arrival has been taken from its queue: none is queued any more. Takes Exec.lock.
uint64_t execSubmitsTaken(Exec *e);
// h is about to go into a slot: an early DirectStorage upload into it comes into the order of later work, also one that is still queued.
void execPromoteDsEarlyForTex(Exec *e, ExecHandle h);
uint64_t execDsEarlyForTex(Exec *e);   // how often there was one
int execTexUploadNeedsWait(Exec *e, ExecHandle h);
int execWaitTexUpload(Exec *e, ExecHandle h);
int execWaitTexPublication(Exec *e, ExecHandle h);
void execConvertAsyncMaintBackground(Exec *e, const ExecConvert *jobs, uint32_t n,
                                     ExecConvertCommitFn on_commit, void *ctx);
uint64_t execConvertMaintOwned(Exec *e, const ExecConvert *jobs, uint32_t n);
int execSignalMaintOwned(Exec *e, ExecFence *f, uint64_t value, uint64_t own_lo, uint64_t own_hi);
int execSignalMaint(Exec *e, ExecFence *f, uint64_t value);
typedef void (*ExecMapAsyncExFn)(void *ctx, int ok, uint64_t ticket);
int execMapAsyncEx(Exec *e, const ExecMap *maps, uint32_t nmaps, const uint32_t *pages, uint32_t npages,
                   ExecMapAsyncExFn done, void *ctx);
// gfxVaFree's deferred unmap (every page MEM_NONE) as execMapAsyncEx. proven != 0 stamps EXEC_MAPS_VA_FREE: the
// caller proved every GfxSubmit in flight when the VA was freed has retired (retire ticket <= the contiguous ended
// frontier) and execVaInUse was 0. proven == 0: no flag (the all-HW drain); counted either way (maps_va_free_*).
int execMapAsyncVaFree(Exec *e, const ExecMap *maps, uint32_t nmaps, uint32_t npages, int proven,
                       ExecMapAsyncExFn done, void *ctx);
// The executor can narrow waits when it has more than one hardware queue.
int execMapsLiveNarrowOn(Exec *e);
// the causal epoch of a guest pure unmap issued at A = execArrivals(). execMapsEpochReady: 1 (and *E =
// e->committed) once no item with arrival <= A is queued on any exec queue (fence-held ones included: fail-closed), none
// is running (running_arrival) and none sits in an open, uncommitted ticket; else 0 (*E untouched). Every ticket that can
// hold such an item is then <= *E. execMapsEpochEnded: execEnded() >= E (the contiguous frontier on every HW queue).
int execMapsEpochReady(Exec *e, uint64_t A, uint64_t *E);
int execMapsEpochEnded(Exec *e, uint64_t E);
// a held guest pure unmap (every page MEM_NONE) as execMapAsyncEx. proven != 0 stamps EXEC_MAPS_EPOCH (the
// caller saw execMapsEpochReady + execMapsEpochEnded); 0: no flag (the all-HW drain). Counted (maps_epoch_proven).
int execMapAsyncEpoch(Exec *e, const ExecMap *maps, uint32_t nmaps, uint32_t npages, int proven,
                      ExecMapAsyncExFn done, void *ctx);
// counters of the host hold: why < 0 records only hold_ns (max); else EXEC_MEP_WHY_* (an unproven send).
void execMapsEpochNote(Exec *e, int why, uint64_t hold_ns);
typedef void (*ExecVaProgressFn)(void *ctx);
void execSetVaProgress(Exec *e, ExecVaProgressFn fn, void *ctx);
int execVaInUse(Exec *e, uint64_t va, uint64_t bytes);
// Highest contiguous ticket retired with failed == 0 (never advances past the first failed ticket).
uint64_t execEndedOk(Exec *e);
// Lock-free failure predicate (1 if device-lost, quit, submit-halted, or any failed GPU ticket seen).
int execHasFailure(Exec *e);
// Internal Tex helper: delivers ended conversion jobs via `emit` while pinning emit_inflight so concurrent
// texRemove()/touch() cannot invoke gone_fn (execReleaseAfterQueued) before emit finishes enqueuing into exec.
struct Tex;
uint32_t texEndedEmit(struct Tex *t, uint64_t ticket,
                      void (*emit)(void *ctx, const ExecConvert *jobs, uint32_t n), void *ctx);

// where the waits of the ticket being begun came from, per source HW queue (EXEC_WS_* bits). Valid
// only inside dev.begin of that ticket (exec thread). Recorded only with XNATIVE_PASS_PROF > 0 (else all zero).
// with EXEC_WS_RB, which rb_scoped_req branch admitted the binding (highest) waited ticket of that HW queue:
// RB_EPOCH (tk_lo <= rb_epoch), RB_UAV (an in-flight shader / texture-writing ticket), RB_CONV (an overlapping
// convert), RB_LAST (a job texture's last_used_ticket). PASS_PROF prints them as e / u / c / l after the 9 letters.
enum { EXEC_WS_QUEUE = 1u, EXEC_WS_PUB = 2u, EXEC_WS_MAINT = 4u, EXEC_WS_RT = 8u, EXEC_WS_EDIT = 16u,
       EXEC_WS_ALL = 32u, EXEC_WS_RB = 64u, EXEC_WS_STAGED = 128u, EXEC_WS_MAP = 256u,
       EXEC_WS_RB_EPOCH = 512u, EXEC_WS_RB_UAV = 1024u, EXEC_WS_RB_CONV = 2048u, EXEC_WS_RB_LAST = 4096u };
// Exec thread, for the ticket being handed over: want without what only uploads into levels asked for that no running shader sees
// (HwSync.less). for_readers: uploads so far that waited only for shaders that may read, by what levels_seen said.
void execOpenWaitLess(const Exec *e, const uint64_t want[EXEC_HW_QUEUES], uint64_t out[EXEC_HW_QUEUES], uint64_t for_readers[3]);
void execOpenWaitSrc(Exec *e, uint16_t out[EXEC_HW_QUEUES]);
// why the ticket being begun took an all-HW join (compute_all_hw_req): its site and sub-reason
// (EXEC_ALL_SITE_*; site 0: not an all-HW join). Same validity as execOpenWaitSrc (XNATIVE_PASS_PROF > 0 only).
// For MAP: sub = EXEC_ALL_MAP_* | EXEC_ALL_MAP_TQ (a title queue); MAINT_UP: the upload fallback sub-reason
// ([UPLOAD_SCOPE_DETAIL] names; 0 = a non-upload convert); OTHER: EXEC_ALL_OTHER_*.
enum { EXEC_ALL_SITE_NONE = 0, EXEC_ALL_SITE_STREAM, EXEC_ALL_SITE_MAP, EXEC_ALL_SITE_MAINT_UP, EXEC_ALL_SITE_STAGED,
       EXEC_ALL_SITE_PRESENT, EXEC_ALL_SITE_OTHER };
enum { EXEC_ALL_MAP_MODE_Q = 1, EXEC_ALL_MAP_MODE_OTHER, EXEC_ALL_MAP_LIVE_UNMAP, EXEC_ALL_MAP_LIVE_REMAP,
       EXEC_ALL_MAP_JOBS, EXEC_ALL_MAP_LIVE_FB, EXEC_ALL_MAP_TQ = 0x80 };
enum { EXEC_ALL_OTHER_ANY = 0, EXEC_ALL_OTHER_READ, EXEC_ALL_OTHER_SERIAL };
void execOpenAllSite(Exec *e, uint8_t *site, uint8_t *sub);
// Ticket t's (site, sub) as recorded at its begin; 0 when unknown (wsrc off, or its slot was reused).
int execTicketAllSite(Exec *e, uint64_t t, uint8_t *site, uint8_t *sub);
// "site:sub" (e.g. "map:live-unmap/tq", "maint_up:demat"), or "" for site 0. Returns the length written.
int execAllSiteFormat(uint8_t site, uint8_t sub, char *buf, size_t cap);
// a view row naming texture h (read or write handle) is about to be made: mark h and its storage root.
void execMarkRowPublished(Exec *e, ExecHandle h);
// execRbReport reports the relaxed counters once under [UPLOAD_SCOPE] and [UPLOAD_BATCH].
// isolated = guest SUBMITs kept out of a scoped upload's ticket (one flush each; only scoped uploads that
// bypass in-flight HW1/HW2 work mark their ticket: iso_tickets; scoped_nosave: scoped, nothing bypassed, unmarked).
// Sub-reasons (each fallback counts exactly one): vis_*; alias_* (alias_multi_va / alias_unmapped: the range's bits on
// every upload that got that far, scoped or not; alias_scoped: scoped with either bit; alias_wait_rw / alias_wait_wb:
// in-flight raw-writer tickets / writeback converts that hit the upload's physical pages through another VA, waited;
// alias_rw_disjoint: in-flight writers proven physically disjoint, not waited); other_*.
typedef struct {
  uint64_t uploads, scoped, isolated, fallback_vis, fallback_src_gpu, fallback_alias, fallback_other, waits_saved, waited_tickets;
  uint64_t iso_tickets, scoped_nosave;
  uint64_t vis_row_pub, vis_ever_written, vis_uav_rt;
  uint64_t alias_multi_va, alias_unmapped, alias_scoped, alias_wait_rw, alias_wait_wb, alias_rw_disjoint;
  uint64_t alias_outside, alias_host, alias_pages_cap, alias_no_fn;
  uint64_t other_shape, other_noobj, other_demat, other_rt_live, other_mc2, other_coh_gate,
           other_serial, other_pending_sync, other_first, other_unstamped, other_unassigned, other_conv_pending;
  // scoped uploads run on HW2 (hw2_ok items, hw2_jobs jobs, hw2_bytes source bytes);
  // hw2_fb_open: kept on HW0 because it depends on the open HW0 batch; hw2_fb_other: any other HW2 precondition failed.
  uint64_t hw2_ok, hw2_fb_open, hw2_fb_other, hw2_jobs, hw2_bytes;
  // PASS_PROF counts row publication fallbacks that write only levels absent from every published row.
  uint64_t row_pub_level_disjoint;
  // of alias_wait_rw (every MULTI_VA physical-page hit), those caused by an exhausted translation budget
  // (a span past UP_XLATE_CAP pages: counted as a hit without looking) rather than an exact physical-page match.
  uint64_t alias_wait_rw_budget;
  // scoped uploads that passed gate A's row_pub check only by the CPU-authored WAR
  // contract (vis_row_pub_contract), and the in-flight HW1/HW2 tickets their effective waits skipped.
  uint64_t vis_row_pub_contract, row_pub_contract_saved;
  // scoped uploads that bypassed in-flight HW1/HW2 work but did not isolate their ticket:
  // iso_skip_off (mode 0), iso_skip_superseded (mode 2: a later HW0 upload queued before every HW1/HW2 SUBMIT).
  uint64_t iso_skip_off, iso_skip_superseded;
  // why a scoped upload missed the HW2 lane (each hw2_fb_other counts exactly one EXEC_UP2_WHY_*), the source
  // bytes of the ones only the size floor kept on HW0 (hw2_small_bytes), split by size (hw2_small_lt64k: < 64 KiB),
  // and HW2 group members admitted below the floor (hw2_member_small: they join an open HW2 upload ticket).
  uint64_t hw2_why[8];
  uint64_t hw2_small_bytes, hw2_small_lt64k, hw2_member_small;
  // vis_scoped: uploads scoped by XNATIVE_UP_VIS_SCOPE=1 (bindless/UAV/ever_written waited via
  // off-tgt tk_shd instead of UP_FB_VIS); iso_skip_no_waiter: mode 3 skipped HW0 isolation (no queued HW1/HW2 SUBMIT).
  uint64_t vis_scoped, iso_skip_no_waiter;
} ExecUpStats;
// up_hw2_why reasons ([UPLOAD_SCOPE_HW2] names: k_up2_why_name in exec.c).
enum { EXEC_UP2_OK = 0, EXEC_UP2_OFF, EXEC_UP2_TITLE, EXEC_UP2_LAZY, EXEC_UP2_SMALL, EXEC_UP2_STAGED,
       EXEC_UP2_EVAL, EXEC_UP2_N };
typedef struct {
  uint64_t calls_in, calls_out, items_merged, max_jobs, jobs, split_cap, split_hazard, item_failures;
} ExecUpBatchStats;
void execUpStats(Exec *e, ExecUpStats *out);
// ticket t's memGpuSubmit (updateBufferMappings) host span in CLOCK_UPTIME_RAW ns, taken once
// by the device's begin for t. Returns 0 unless XNATIVE_PASS_PROF > 0 recorded one for t. Exec thread only.
int execTakeVmSubmit(Exec *e, uint64_t t, uint64_t *s_ns, uint64_t *e_ns, int *barrier);
// hw0 ticket earliest item submit_ns, ticket encode start enc_start_ns,
// and open-batch sleep time open_idle_ns in CLOCK_UPTIME_RAW ns (same mach_absolute_time / CACurrentMediaTime
// epoch as MTL4CommitFeedback.GPUStartTime/EndTime). Taken once on the exec thread at t_commit for hw0 tickets.
// Returns 1 if ticket t matched, 0 otherwise.
int execTakeTicketTimes(Exec *e, uint64_t t, uint64_t *out_submit_ns, uint64_t *out_enc_start_ns);
int execTakeTicketTimesEx(Exec *e, uint64_t t, uint64_t *out_submit_ns, uint64_t *out_enc_start_ns, uint64_t *out_open_idle_ns);
// Pure-C 5-way attribution of an hw0 GPU idle gap [prev_gpu_end_ns, gpu_start_ns] into exact non-overlapping buckets:
//   guest_late_ns  = [prev_gpu_end_ns, clamp(submit_ns,    prev_gpu_end_ns, t_enc)]
//   queue_wait_ns  = [t_sub,           clamp(enc_start_ns, prev_gpu_end_ns, t_com)]
//   open_idle_ns   = min(open_idle_ns_in, t_com - t_enc)  (exec-thread sleep holding open hw0 batch)
//   encode_late_ns = (t_com - t_enc) - open_idle_ns
//   metal_sched_ns = [t_com,           gpu_start_ns]
// Invariants:
//   1. guest_late_ns + queue_wait_ns + open_idle_ns + encode_late_ns == cpu_starve_ns == max(0, min(commit_ns, gpu_start_ns) - prev_gpu_end_ns)
//   2. cpu_starve_ns + metal_sched_ns == total_gap_ns == max(0, gpu_start_ns - prev_gpu_end_ns)
typedef struct {
  uint64_t total_gap_ns;
  uint64_t cpu_starve_ns;
  uint64_t guest_late_ns;
  uint64_t queue_wait_ns;
  uint64_t open_idle_ns;
  uint64_t encode_late_ns;
  uint64_t metal_sched_ns;
} ExecStarveAttr;
static inline uint64_t exec_starve_clamp_u64(uint64_t v, uint64_t lo, uint64_t hi) {
  return v < lo ? lo : (v > hi ? hi : v);
}
static inline ExecStarveAttr execStarveAttributeEx(uint64_t prev_gpu_end_ns,
                                                   uint64_t submit_ns,
                                                   uint64_t enc_start_ns,
                                                   uint64_t commit_ns,
                                                   uint64_t gpu_start_ns,
                                                   uint64_t open_idle_ns) {
  ExecStarveAttr out = {0ull, 0ull, 0ull, 0ull, 0ull, 0ull, 0ull};
  if (!prev_gpu_end_ns || !commit_ns || gpu_start_ns <= prev_gpu_end_ns) return out;
  const uint64_t t0 = prev_gpu_end_ns;
  const uint64_t t4 = gpu_start_ns;
  const uint64_t t_com = exec_starve_clamp_u64(commit_ns, t0, t4);
  const uint64_t eff_enc = enc_start_ns ? enc_start_ns : submit_ns;
  const uint64_t t_enc = exec_starve_clamp_u64(eff_enc, t0, t_com);
  const uint64_t t_sub = exec_starve_clamp_u64(submit_ns, t0, t_enc);
  const uint64_t raw_enc = t_com - t_enc;
  const uint64_t clamped_idle = open_idle_ns < raw_enc ? open_idle_ns : raw_enc;
  out.total_gap_ns   = t4 - t0;
  out.cpu_starve_ns  = t_com - t0;
  out.guest_late_ns  = t_sub - t0;
  out.queue_wait_ns  = t_enc - t_sub;
  out.open_idle_ns   = clamped_idle;
  out.encode_late_ns = raw_enc - clamped_idle;
  out.metal_sched_ns = t4 - t_com;
  return out;
}
// pure-C hw0 [EXEC_STARVE] chain tracker preserving last_end across in-order empty (ge == 0.0)
// tickets so empty/map/staged tickets do not drop the following real ticket from the starvation chain.
typedef struct {
  uint64_t last_seq;
  double last_end;
  uint64_t tickets, unordered, untimed;
} ExecStarveChain;
static inline int execStarveChainStep(ExecStarveChain *c, uint64_t seq, uint64_t commit_ns,
                                      double gs, double ge, uint64_t *out_prev_end_ns) {
  if (!c || !seq) return 0;
  int linked = 0;
  if (seq == c->last_seq + 1u && c->last_end > 0.0 && commit_ns > 0u && gs > 0.0) {
    if (out_prev_end_ns) *out_prev_end_ns = (uint64_t)(c->last_end * 1e9 + 0.5);
    c->tickets++;
    linked = 1;
  } else if (seq != c->last_seq + 1u) {
    c->unordered++;
  } else {
    c->untimed++;
  }
  if (seq > c->last_seq) {
    if (ge > 0.0) c->last_end = ge;
    else if (seq > c->last_seq + 1u) c->last_end = 0.0;
    c->last_seq = seq;
  }
  return linked;
}
// [START_SPLIT]: metal_sched_pure (hw0 work committed and its turn come, no awaited peer still running) cut by cause.
// Each start's time goes to exactly one part, so the parts add up to metal_sched_pure to the nanosecond:
//   TEX / BUF / BOTH: since the last ticket with GPU time, sparse texture tile edits only / buffer page edits only / both
//          were queued on hw0, with the event waits and signals around them. Edits win over EMPTY (edits_empty_ns: both held).
//   EMPTY: hw0 had run dry: this ticket was committed after the previous one's GPU end.
//   REST:  neither. Also (peer_ns) a peer wait that only an empty ticket before this one emitted: that ticket has no GPU
//          time, so hw_dep_wait misses it.
enum { EXEC_START_TEX = 0, EXEC_START_BUF, EXEC_START_BOTH, EXEC_START_EMPTY, EXEC_START_REST, EXEC_START_N };
enum { EXEC_EDIT_TEX = 1u, EXEC_EDIT_BUF = 2u };
enum { EXEC_EDIT_EARLY_HIT = 4u, EXEC_EDIT_EARLY_NONE = 8u };   // with BUF: [MAPS_EARLY]'s kind 1 / 2; they change no part
extern uint64_t g_exec_early_edit;   // exec's thread: ticket << 2 | kind of the newest counted conflict unmap
typedef struct {   // what the tickets since the last one with GPU time left for the next start
  uint64_t peer_done_ns;         // the last known completion of the peers they awaited
  uint8_t edits, peer_unknown;   // EXEC_EDIT_*; one of those peers has no completion time on record
} ExecStartCarry;
typedef struct {
  uint64_t ns[EXEC_START_N];
  uint64_t edits_empty_ns, edits_unknown_ns, peer_ns;   // inside the edit parts, the edit parts and REST
} ExecStartSplit;
// Every hw0 ticket, in feedback order. in_order 0: tickets are missing in between, so what was carried is void.
static inline void execStartCarryAdd(ExecStartCarry *c, int in_order, uint8_t edits, const uint64_t peer_done[EXEC_HW_QUEUES]) {
  if (!in_order) *c = (ExecStartCarry){0};
  c->edits |= edits;
  for (uint32_t k = 1u; k < EXEC_HW_QUEUES; k++) {
    if (peer_done[k] == UINT64_MAX) c->peer_unknown = 1u;
    else if (peer_done[k] > c->peer_done_ns) c->peer_done_ns = peer_done[k];
  }
}
// sched_ns: this start's metal_sched; blocked_ns: the part of it already booked as hw_dep_wait (<= sched_ns).
static inline ExecStartSplit execStartSplit(const ExecStartCarry *c, uint64_t commit_ns, uint64_t prev_end_ns,
                                            uint64_t sched_ns, uint64_t blocked_ns) {
  ExecStartSplit s = {0};
  const int empty = commit_ns > prev_end_ns;
  const uint64_t from = empty ? commit_ns : prev_end_ns;
  uint64_t peer = c->peer_done_ns > from ? c->peer_done_ns - from : 0ull;
  if (peer > sched_ns) peer = sched_ns;
  s.peer_ns = peer > blocked_ns ? peer - blocked_ns : 0ull;
  const uint64_t left = sched_ns - blocked_ns - s.peer_ns;
  if (c->edits) {
    const uint32_t ed = c->edits & (EXEC_EDIT_TEX | EXEC_EDIT_BUF);
    s.ns[ed == EXEC_EDIT_TEX ? EXEC_START_TEX : ed == EXEC_EDIT_BUF ? EXEC_START_BUF : EXEC_START_BOTH] = left;
    if (empty) s.edits_empty_ns = left;
    if (c->peer_unknown) s.edits_unknown_ns = left;
  } else s.ns[empty ? EXEC_START_EMPTY : EXEC_START_REST] = left;
  s.ns[EXEC_START_REST] += s.peer_ns;
  return s;
}
void execUpBatchStats(Exec *e, ExecUpBatchStats *out);
enum { EXEC_UPLOAD_BATCH_CAP = 2048u };   // jobs per coalesced t_jobs call and per pure-upload ticket
// unit-test negative controls only (never set in a real run): drop one safety check so --neg proves the
// tests catch it. VIS: gate A (published / GPU-written destination); SRC: gate B (in-flight writers of the source
// bytes); ALIAS: the guest-VA alias check; CAP: the 2048-job coalescing cap; HAZARD: the coalescing root-alias split.
// ALIAS_PHYS: the physical-page writer check of a MULTI_VA upload (its in-flight raw writers / writebacks
// through another guest VA are no longer waited on).
// TEXW_STAMP: tk_texw is stamped 0 for every ticket (an image-writing shader ticket is no longer
// waited on by a UAV readback); TEXW_CHECK: rb_scoped_req ignores tk_texw.
// 256 (EXEC_UP_NEG_PW_MAP_WAIT): execProducerWait Phase 1 fails to skip map_busy_wait heads (negative control).
enum { EXEC_UP_NEG_VIS = 1u, EXEC_UP_NEG_SRC = 2u, EXEC_UP_NEG_ALIAS = 4u, EXEC_UP_NEG_CAP = 8u, EXEC_UP_NEG_HAZARD = 16u,
       EXEC_UP_NEG_ALIAS_PHYS = 32u, EXEC_UP_NEG_TEXW_STAMP = 64u, EXEC_UP_NEG_TEXW_CHECK = 128u,
       EXEC_UP_NEG_PW_MAP_WAIT = 256u,
       EXEC_UP_NEG_HW2_OPEN = 512u,
       EXEC_UP_NEG_P2_TQ_OPEN = 1024u, EXEC_UP_NEG_P2_LIVE_CONV = 2048u, EXEC_UP_NEG_P2_LIVE_RW = 4096u,
       EXEC_UP_NEG_DIRTY_SLOT_SHARED = 131072u,
       // ROWPUB_KIND: with XNATIVE_UP_ROWPUB the row_pub contract ignores the item kind (cpu_authored /
       // revive_prio): GPU-ended re-uploads and revives pass gate A's row_pub check too.
       EXEC_UP_NEG_ROWPUB_KIND = 262144u,
       EXEC_UP_NEG_LBL = 524288u,   // gate B ignores label points (tk_lbl_va)
       // a narrowed map-jobs ticket drops the HW1+ waits its proof found (unit-test negative control only).
       EXEC_UP_NEG_MAP_JOIN_DROP = 1048576u,
       // the vis-scoped map-jobs wait skips in-flight HW1+ guest-shader tickets
       // (tk_shd: possible bindless readers / UAV writers of the twin).
       EXEC_UP_NEG_MAP_VIS_SHD = 2097152u,
       // MLN_NOPROV: a MAPS live unmap is narrowed without EXEC_MAPS_VA_FREE (a title
       // path's unmap with no GPU-user proof); MLN_NOREQ: a narrowed provenanced run waits on compute_submit_req alone
       // (map_live_req's overlapping converts / raw writers / labels are dropped).
       EXEC_UP_NEG_MLN_NOPROV = 4194304u, EXEC_UP_NEG_MLN_NOREQ = 8388608u,
       // EPOCH_EARLY: execMapsEpochEnded always 1 (a held unmap is stamped before
       // the tickets of its epoch ended); EPOCH_HELDX: execMapsEpochReady skips fence-held queue heads.
       EXEC_UP_NEG_EPOCH_EARLY = 16777216u, EXEC_UP_NEG_EPOCH_HELDX = 33554432u,
       // a HW2 upload group member (admitted below the size floor) joins without its own wait check.
       EXEC_UP_NEG_HW2_MEMBER = 67108864u,
       // PW_PRECOMMIT: queued (not yet committed) items <= epoch are ignored;
       // PW_UAV: a bindless-UAV-writable texture adds no shader ticket; PW_EPOCH: the epoch branch is dropped;
       // PW_FAILED: a failed / recovered waited ticket is reported ok; PW_SCALAR: only the highest ticket is waited.
       EXEC_UP_NEG_PW_PRECOMMIT = 134217728u, EXEC_UP_NEG_PW_UAV = 268435456u, EXEC_UP_NEG_PW_EPOCH = 536870912u,
       EXEC_UP_NEG_PW_FAILED = 1073741824u, EXEC_UP_NEG_PW_SCALAR = 2147483648u };
// DIRTY_SLOT_SHARED: the device (exec_rb_slots.h, shared) gives
// every ticket one UAV-dirty slot and still reports it as the ticket's own (stamped tk_max[T]).
// P2_TQ_OPEN: a narrowed title-queue map run leaves its edit ticket open (later ops of the stream join it and
// inherit the narrowed wait); P2_LIVE_CONV / P2_LIVE_RW: a live title-queue edit ignores overlapping in-flight
// converts (conv_vas) / raw-writer spans (tk_rw).

// HW2_OPEN: a scoped upload leaves an open HW0 batch for HW2 with the wait of its HW0 evaluation (the open
// ticket skipped as if FIFO), no open_dep check and no re-evaluation after the flush (I1 removed).
void execTestUploadNeg(Exec *e, uint32_t mask);

// [BURST_F], XNATIVE_MEMGATE=1: where the executor's thread spends a frame with many conversions (exec.c, xnBurstReport). lock: waiting for
// Exec.lock before it chooses, groups or asks; walk: looking for the conversions an upload must wait for; make: textures for uploads to come;
// levels: levels that got filled; loop: the job loop of a conversion call with its dispatches.
enum { XN_BURST_FRAMES = 65536 };
// [JOBS_F]: one conversion call (t_jobs_live) by its passes, in their order; the job loop is loop_ns above. SHRINK: coarser levels and moving
// heaps; LEVELS: levels_need; LAZY: storage for textures without; UPGRADES: queued changes of storage; ZERO: zero fills; CLEARS: the
// digest and queued clears; THERE: job_there; ROOTS: storage roots and doubled jobs; ALIAS: is the source resident, is it aliased; ENTRY: the
// barrier and the rest before the loop; AFTER: behind the loop, with levels_ns. made_*: textures made inside LEVELS (0) and LAZY (1);
// finer_*: textures made anew inside LEVELS for a finer level. One time stamp per pass and call and two per texture, none per job.
// [GROUP_F]: the parts of grouping (xn_prof.h, XN_EX_G_*), and per frame: members: uploads that were chosen; walked: places of the upload queue that
// choosing went over; pairs: older conversions in that queue a revive upload was compared with; subs: older items of the title queues likewise.
// [GROUP_W]: what was looked at in those older items: writes to memory by their commands, and pages of their page edits.
// [MADE_F]: storage for one texture (materialize_lazy_ex) by its steps. TEX: Metal's texture and its place; LOCK: waiting for ExecMetal.lock; CANCEL: queued
// changes of the same texture; BOOKS: the ledger and its size; VIEWS: its views; ROWS: who read it before, and its rows; QUEUE: the change is queued. mk_queue: how many were.
enum { XN_MK_TEX, XN_MK_LOCK, XN_MK_CANCEL, XN_MK_BOOKS, XN_MK_VIEWS, XN_MK_ROWS, XN_MK_QUEUE, XN_MK_N };
enum { XN_JP_SHRINK, XN_JP_LEVELS, XN_JP_LAZY, XN_JP_UPGRADES, XN_JP_ZERO, XN_JP_CLEARS, XN_JP_THERE, XN_JP_ROOTS, XN_JP_ALIAS, XN_JP_ENTRY, XN_JP_AFTER, XN_JP_N };
typedef struct {
  _Atomic uint32_t lock_ns, walk_ns, walks, entries, make_ns, levels_ns, loop_ns;
  _Atomic uint32_t calls, jobs, pass_ns[XN_JP_N], made_n[2], made_ns[2], finer_n, finer_ns;
  _Atomic uint32_t mk_ns[XN_MK_N], mk_n, mk_queue;   // [MADE_F]
  // [AHEAD_F]. ahead_*: textures made for conversions by what a helper would have had (XN_AHEAD_*), and what making them took. zero_bytes: all zero
  // fills. fill_*: levels zeroed at the start of a conversion call, by what the call's jobs then bring (XN_FILL_*).
  _Atomic uint32_t ahead_n[XN_AHEAD_N], ahead_ns[XN_AHEAD_N], zero_bytes, fill_n[XN_FILL_N], fill_bytes[XN_FILL_N];
  _Atomic uint32_t members, walked, pairs, subs, writes, pages;
  XnTicketFrame tk;   // [TICK_F]
} XnBurstFrame;
XnBurstFrame *xnBurstFrame(void);   // of this 3D frame; NULL: not counted
XnBurstFrame *xnJobsFrame(void);    // the same for [JOBS_F], XNATIVE_MEMGATE=3 only
void xnBurstReport(void);
#define XN_BURST_ADD(f, field, v) atomic_fetch_add_explicit(&(f)->field, (uint32_t)(v), memory_order_relaxed)
// Tests: random lists of unfinished conversions, the index's answer against the walk's. out: questions, of them answered by the index,
// that had to wait, that met a writer of their bytes, packings. Returns how many answers differed. The exec must be idle.
void execTestTitleAsk(Exec *e, int what, uint64_t out[5]);   // unit tests: the questions of queued uploads to the title queues, timed
uint32_t execTestConvIndex(Exec *e, uint64_t seed, uint32_t steps, const ExecHandle *tex, uint32_t ntex, uint64_t out[5]);
void execTestConvIndexMode(Exec *e, int mode);   // 0: the index, 1: with the walk beside it, 2: the walk
uint32_t execTestTkPages(Exec *e, uint64_t seed, uint32_t steps, uint64_t out[5]);
uint64_t execTestTkTable(Exec *e);               // how often the page table counted as changed
void execTestTkPagesMode(Exec *e, int mode);     // the pages a ticket writes. 0: kept, 1: with the translation beside it, 2: translated for every upload
uint64_t execTestEditFreed(Exec *);   // uploads whose page edit left with a group of edits
#endif
