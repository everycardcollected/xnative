// xn_pass_trace.h: every GPU pass of a run's 3D frames in one file, for tools/bench/xn_passes.py. Off unless
// XNATIVE_PASS_TRACE=<file> is set; then each hook below is one branch on a plain bool.
//
// XNATIVE_PASS_TRACE_FRAMES=<first>:<count>:<on>:<off> (default 1:0:32:32; count 0: to the end): from 3D frame <first>,
// passes are timed for <on> frames, then left alone for <off> frames, and so on. The untimed blocks are the control:
// they show in the same run, on the same view, what timing costs. <off> 0 times every frame.
// A fifth number, :<n>, also stamps where a drawing pass's geometry ends and its pixels start, for <n> frames, then not for <n> frames.
//
// XNATIVE_PASS_TRACE_SLOW=<ms>: every frame is timed, and besides the blocks above the frames around each present that took at least <ms>
// are written too (from three before it to one after it). The others are dropped unformatted. No untimed frames are left as a control then.
// XNATIVE_PASS_TRACE_PIPES=1: rows K, what the passes with several pipelines are made of.
//
// Timing uses the observer hub's Relaxed timestamps at the ends of encoders that exist anyway. It adds no encoder and no
// barrier. Two shortcuts of the backend are off in a timed ticket: the progressive render tail (prepare_render_tail)
// and the paired acceleration-structure build and compact (execRtBuildPairs).
//
// Lines are tab separated; times are seconds on CLOCK_UPTIME_RAW (Metal's GPUStartTime clock), except a pass's own
// start and end, which are on the GPU's counter clock:
//   F  present 3dframes draws time                         one per present
//   B  on|off  3dframe time                                a block of timed frames begins or ends
//   T  ticket 3dframe queue commit start end passes lost   a timed command buffer (lost: passes without a time)
//   P  ticket index kind start end width height formats calls indirect groups gx gy gz pipelines barriers geom ps cs altcs key
//   E  ticket index us                                     the encoding thread's time for the pass: since the pass before it ended or the ticket began
//   G  ticket index geometry_end pixel_start mesh_draws   the inside of a drawing pass, on the GPU's counter clock
//   K  ticket index shaders:calls ...                      every pipeline of the pass: guest hashes of VS/MS+PS or of the CS (0: ours), draws or jobs
//   S  what ticket start end                               GPU time of every command buffer, timed or not. what = ticket has six more:
//      ... commit queue 3dframe arrived encoding asleep    the hand-over to Metal (of the ticket's first command buffer; 0: unknown); then for queue 0, as in row U:
//                                                          its first item reached our queue, encoding began, seconds the encoding thread slept with it open (else 0)
// With XNATIVE_STALL_XRAY=1 too (g_xn_span, xn_prof.h):
//   U  ticket arrived encoding asleep                      main queue: its first item reached our queue; encoding began; seconds the encoding
//                                                          thread slept with the ticket open (its commit is in T)
//   N  thread name
//   X  thread what arg start end                           a stretch of at least 50 us (calls of the game's queues: every one)
//   C  thread start end inside calls cpu                   at most once a millisecond a thread: seconds inside our Direct3D calls, their
//                                                          number and the processor time of the thread since its last C row
//   M  start end pages: kind:first+count ...               what one batch of the game's mapping function still had to map or unmap
#ifndef XNATIVE_XN_PASS_TRACE_H
#define XNATIVE_XN_PASS_TRACE_H
#include "xn_observer.h"
#include <stdbool.h>

extern bool g_xn_pass_trace_on;   // read once, at load
extern bool g_xn_pass_trace_pipes;    // XNATIVE_PASS_TRACE_PIPES: call xnPassTraceUse for every draw and job of a timed ticket
extern bool g_xn_pass_trace_stages;   // this frame's drawing passes get the two inner stamps (encode thread)
typedef int (*XnPassTraceHashes)(uint32_t key32, uint64_t gh[3]);   // {VS/MS, PS, CS} guest hashes; 0: unknown

// Encode thread, before each ticket is admitted to the hub: starts or ends a block.
void xnPassTraceTick(XnObserverHub *hub, uint64_t f3d, XnPassTraceHashes hashes);
// Encode thread, before the pass ends: one more draw or job with this pipeline. Belongs to the next pass that ends on this thread.
void xnPassTraceUse(uint32_t key32, uint32_t calls);
void xnPassTraceFrame(uint64_t present, uint64_t f3d, uint64_t draws);
void xnPassTraceSpan(const char *what, uint64_t ticket, double start_s, double end_s);
typedef struct { uint64_t commit_ns, f3d, arrived_ns, encoding_ns, asleep_ns; uint32_t queue; } XnPassTraceHand;   // CLOCK_UPTIME_RAW; 0: unknown
void xnPassTraceTicket(uint64_t ticket, double start_s, double end_s, const XnPassTraceHand *hand);   // the row S of a command buffer

// The rows U to M. what: a string that stays.
void xnPassTraceNote(const char *what, uint32_t arg, uint64_t t0, uint64_t t1);
void xnPassTraceCall(const char *what, uint32_t slot, int always, uint64_t t0, uint64_t t1);
void xnPassTraceSupply(uint64_t ticket, uint64_t arrived, uint64_t encoding, uint64_t asleep);
void xnPassTraceMaps(uint64_t t0, uint64_t t1, uint32_t pages, const char *runs);
void xnPassTraceStages(uint64_t ticket, uint32_t pass_index, double geometry_end, double pixel_start, uint32_t mesh_draws);

// For the FPS overlay: GPU milliseconds a 3D frame by kind of pass (XN_OBS_PASS_KIND_*), of the last finished block of timed frames. false: none yet.
bool xnPassTraceKinds(float ms[10]);
// One pass of a ticket the GPU has not finished, in words. false: not traced.
bool xnPassTraceWhat(uint64_t ticket, uint32_t pass_index, char *out, size_t max);

// Tests: a trace into `path` ("" closes it) with the given frames string.
void xnPassTraceTestOpen(const char *path, const char *frames);
void xnPassTraceTestMore(double slow_ms, bool pipes);
#endif
