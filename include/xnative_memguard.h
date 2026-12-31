// When macOS stalls while wiring Metal memory, every GPU client can freeze, including the window server.
// Low free memory alone is normal, so stop only if our allocations are large and outstanding tickets stop completing.
#ifndef XNATIVE_MEMGUARD_H
#define XNATIVE_MEMGUARD_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define XN_MEMGUARD_FREE_FLOOR (1ull << 30) // host free+speculative bytes below which memory counts as short
#define XN_MEMGUARD_GPU_SHARE_DIV 3u        // ...when this process's Metal allocations are >= physical / 3
#define XN_MEMGUARD_STALL_MS 3000u          // no ticket ended for this long with work in flight
#define XN_MEMGUARD_SAMPLES 2u              // consecutive samples meeting all of the above
#define XN_MEMGUARD_PERIOD_MS 250u          // sampling period used by the runtime
#define XN_MEMGUARD_DRAIN_MS 3000u          // how long the runtime waits for in-flight work after a trip
#define XN_MEMGUARD_EXIT_CODE 97            // process exit code after a trip
// Stalled is not yet dead: hitches of 3.5-4 s recover, the window server's freeze takes ~40 s. xnMemGuardStep only LOGS a 3 s low-memory stall and
// trips after this long with no ticket ending (with a large Metal footprint), or at 3 s when the GPU has already reported a fault.
#define XN_MEMGUARD_FATAL_MS 8000u

typedef struct {
  uint64_t last_ended;       // last ended ticket seen
  uint64_t last_progress_ns; // when it last changed (0 = no sample yet)
  uint32_t bad_run;          // consecutive samples meeting the trip condition
  int tripped;               // sticky
  // Zero-initialized:
  int stalled_logged;          // an XN_MG_STALL was reported for the current stall episode
  uint64_t stall_start_ended;  // `ended` when that stall was reported
  uint32_t fatal_run;          // consecutive samples past XN_MEMGUARD_FATAL_MS
  uint32_t recoveries;         // stalls that ended with tickets resuming
} XnMemGuard;

typedef enum {
  XN_MG_OK = 0,
  XN_MG_STALL = 1,     // >= XN_MEMGUARD_STALL_MS low-memory stall (reported once per stall episode; do NOT exit)
  XN_MG_RECOVERED = 2, // tickets resumed after a reported stall (re-armed)
  XN_MG_TRIP = 3,      // fatal (sticky): GPU fault while stalled, or >= XN_MEMGUARD_FATAL_MS with no ticket ending
} XnMemGuardEvent;

// The runtime's predicate. committed/ended: the last ticket handed to the GPU and the last one it finished. gpu_faulted: the device has reported a
// GPU error or loss.
XnMemGuardEvent xnMemGuardStep(XnMemGuard *g, uint64_t now_ns, uint64_t host_free_bytes, uint64_t gpu_alloc_bytes,
                               uint64_t phys_bytes, uint64_t committed, uint64_t ended, int gpu_faulted);

// kern.memorystatus_vm_pressure_level: 1 normal, 2 warn, 4 critical; 0 if unreadable.
int xnMemGuardVmPressureLevel(void);
// "normal" / "warn" / "critical" / "unknown" (never NULL).
const char *xnMemGuardPressureName(int level);

// Host free + speculative bytes (Mach VM statistics); 0 on failure.
uint64_t xnMemGuardHostFreeBytes(void);

// Full host VM breakdown for trip/diagnostic logs (HOST_VM_INFO64). Bytes are page counts x vm_page_size; pageins/swapins/swapouts are lifetime page
// counts. Returns 1 on success, 0 (and a zeroed *out) on failure. Diagnostic only: the trip predicate uses xnMemGuardHostFreeBytes.
typedef struct {
  uint64_t free_bytes, spec_bytes, inactive_bytes, purgeable_bytes, external_bytes, compressor_bytes, wired_bytes;
  uint64_t pageins, swapins, swapouts;
} XnVmStats;
int xnMemGuardVmStats(XnVmStats *out);

#ifdef __cplusplus
}
#endif

#endif
