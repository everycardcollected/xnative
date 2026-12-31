// exec_rt_late.h: RT_LATE, the ray structure builds start with the sun shadow map (exec.c "RT_LATE").
// The game's stream with the builds is `skinning jobs | builds, copies, scene lists | a few jobs`. With the switch on, its first part goes out as always and
// the rest stays at the head of its queue, as if the game had put a wait there: whatever the game orders behind the builds (their label, a fence, the rest of
// the queue) comes later by itself, because nothing of the rest is published before it is committed. What exec orders without a word of the game ends the hold.
#ifndef EXEC_RT_LATE_H
#define EXEC_RT_LATE_H
#include <stdint.h>
struct Exec;
enum { XN_RL_NONE, XN_RL_HELD, XN_RL_FREE };   // Item.rt_late: no cut; the rest waits; the hold has ended, it is next
// What ended a hold. SHADOW is the wanted one.
enum {
  XN_RL_SHADOW,   // (a) queue 0's stream with a large depth-only pass is next
  XN_RL_WAIT,     // (b) queue 0 waits for a label or fence that comes behind the builds
  XN_RL_RAYS,     // (b) a job that reads a ray structure is next and nothing of the game held it back: should be 0
  XN_RL_BUILDS,   // (b) another stream with builds is next
  XN_RL_BYTES,    // (b) an upload reads bytes that the rest writes
  XN_RL_HOME,     // (b) a conversion writes guest memory, or has not said yet what it does
  XN_RL_EDIT,     // (b) a page edit is next
  XN_RL_READ,     // (b) a read-back, or a queue is reset
  XN_RL_CPU,      // (b) a thread waits for queued work
  XN_RL_ALL,      // (b) the first part was published to all queues, so the rest is too, at once
  XN_RL_PRESENT,  // (c) a present is next
  XN_RL_DRY,      // (c) nothing else can run and the GPU's queue 0 is empty
  XN_RL_LIMIT,    // (c) held for 8 ms
  XN_RL_OFF,      // (c) the switch was turned off, or the gate was shut
  XN_RL_ENDS
};
// Why a stream with builds went out whole.
enum {
  XN_RL_NO_SHADOW,   // (d) no such shadow pass since the last builds (a guess from the picture before)
  XN_RL_NO_JOB,      // no job in front of the builds
  XN_RL_OP,          // something other than jobs and waits in front of them
  XN_RL_TEX,         // a job behind them may write a texture
  XN_RL_QUEUE,       // not on the compute queue, or ordered against all queues
  XN_RL_BATCH,       // the open ticket holds other work
  XN_RL_STATE,       // a recorder, a gate, times, lane jobs, a page edit in the ticket
  XN_RL_STOPPED,     // an orphan stopped the switch
  XN_RL_REFS
};
#define XN_RL_SHADOW_MIN 1024u   // pixels, both ways
// cuts = seconds + at_exit + orphans + open, at any moment on exec's thread.
typedef struct {
  uint64_t seen, cuts, seconds, at_exit, open, first_failed, uploads, early, max_ns, sum_ns, ends[XN_RL_ENDS], refs[XN_RL_REFS];   // uploads: calls that passed a held rest; early: streams whose own wait names what the held rest writes and was met before it (must be 0)
} XnRlStats;
extern uint32_t g_xn_rt_late, g_xn_rt_late_log;   // XNATIVE_RT_LATE; `set RT_LATE 0|1`, `set RT_LATE_LOG 1`: the line [RT_LATE] at the next present
extern uint64_t g_xn_rt_late_limit_ns;   // 8 ms; unit tests change it
void execRtLateStats(struct Exec *e, XnRlStats *out);
void execRtLateReport(struct Exec *e, const char *why);   // silent if the switch was never on
#endif
