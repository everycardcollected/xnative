// Decides from samples when the GPU has wedged on host memory (xnative_memguard.h).
#include "xnative_memguard.h"

#include <mach/mach.h>
#include <mach/vm_page_size.h>
#include <sys/sysctl.h>

XnMemGuardEvent xnMemGuardStep(XnMemGuard *g, uint64_t now_ns, uint64_t host_free_bytes, uint64_t gpu_alloc_bytes,
                               uint64_t phys_bytes, uint64_t committed, uint64_t ended, int gpu_faulted) {
  if (!g) return XN_MG_OK;
  if (g->tripped) return XN_MG_TRIP;
  if (!g->last_progress_ns || ended != g->last_ended || committed <= ended) {
    // Progress, or nothing in flight: restart the stall window.
    const int recovered = g->stalled_logged && ended != g->last_ended;
    g->stalled_logged = 0;
    g->bad_run = 0;
    g->fatal_run = 0;
    g->last_ended = ended;
    g->last_progress_ns = now_ns;
    if (recovered) {
      g->recoveries++;
      return XN_MG_RECOVERED;
    }
    return XN_MG_OK;
  }
  // committed > ended and nothing ended since last_progress_ns.
  const uint64_t stall_ns = now_ns > g->last_progress_ns ? now_ns - g->last_progress_ns : 0;
  const int big_gpu = phys_bytes && gpu_alloc_bytes >= phys_bytes / XN_MEMGUARD_GPU_SHARE_DIV;
  const int short_mem = host_free_bytes < XN_MEMGUARD_FREE_FLOOR && big_gpu;
  const uint64_t stall_lim = (uint64_t)XN_MEMGUARD_STALL_MS * 1000000ull;
  if (gpu_faulted && stall_ns >= stall_lim) {
    g->tripped = 1;
    return XN_MG_TRIP;
  }
  // Fatal: a long stall with a large Metal footprint, whatever free+spec does meanwhile (it fluctuates while wiring).
  g->fatal_run = (big_gpu && stall_ns >= (uint64_t)XN_MEMGUARD_FATAL_MS * 1000000ull) ? g->fatal_run + 1u : 0u;
  if (g->fatal_run >= XN_MEMGUARD_SAMPLES) {
    g->tripped = 1;
    return XN_MG_TRIP;
  }
  g->bad_run = (short_mem && stall_ns >= stall_lim) ? g->bad_run + 1u : 0u;
  if (!g->stalled_logged && g->bad_run >= XN_MEMGUARD_SAMPLES) {
    g->stalled_logged = 1;
    g->stall_start_ended = ended;
    return XN_MG_STALL;
  }
  return XN_MG_OK;
}

int xnMemGuardVmPressureLevel(void) {
  int level = 0;
  size_t len = sizeof level;
  if (sysctlbyname("kern.memorystatus_vm_pressure_level", &level, &len, NULL, 0) != 0 || len != sizeof level) return 0;
  return (level == 1 || level == 2 || level == 4) ? level : 0;
}

const char *xnMemGuardPressureName(int level) {
  switch (level) {
    case 1: return "normal";
    case 2: return "warn";
    case 4: return "critical";
    default: return "unknown";
  }
}

uint64_t xnMemGuardHostFreeBytes(void) {
  vm_statistics64_data_t v;
  mach_msg_type_number_t n = HOST_VM_INFO64_COUNT;
  if (host_statistics64(mach_host_self(), HOST_VM_INFO64, (host_info64_t)&v, &n) != KERN_SUCCESS) return 0;
  return ((uint64_t)v.free_count + (uint64_t)v.speculative_count) * (uint64_t)vm_page_size;
}

int xnMemGuardVmStats(XnVmStats *out) {
  if (!out) return 0;
  *out = (XnVmStats){0};
  vm_statistics64_data_t v;
  mach_msg_type_number_t n = HOST_VM_INFO64_COUNT;
  if (host_statistics64(mach_host_self(), HOST_VM_INFO64, (host_info64_t)&v, &n) != KERN_SUCCESS) return 0;
  const uint64_t pg = (uint64_t)vm_page_size;
  out->free_bytes = (uint64_t)v.free_count * pg;
  out->spec_bytes = (uint64_t)v.speculative_count * pg;
  out->inactive_bytes = (uint64_t)v.inactive_count * pg;
  out->purgeable_bytes = (uint64_t)v.purgeable_count * pg;
  out->external_bytes = (uint64_t)v.external_page_count * pg;
  out->compressor_bytes = (uint64_t)v.compressor_page_count * pg;
  out->wired_bytes = (uint64_t)v.wire_count * pg;
  out->pageins = (uint64_t)v.pageins;
  out->swapins = (uint64_t)v.swapins;
  out->swapouts = (uint64_t)v.swapouts;
  return 1;
}
