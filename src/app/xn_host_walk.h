#ifndef XN_HOST_WALK_H
#define XN_HOST_WALK_H
// The return addresses of a thread of our own process that goes on running meanwhile (the stall dump). Its stack may be gone at any moment, so every
// frame is copied by the kernel, which refuses an address without memory; a read of our own would end the game there.
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <stdint.h>

static inline int xnHostFrame(uint64_t fp, uint64_t out[2]) {   // {the caller's frame, the return address}
  mach_vm_size_t got = 0;
  return mach_vm_read_overwrite(mach_task_self(), fp, 16, (mach_vm_address_t)(uintptr_t)out, &got) == KERN_SUCCESS && got == 16;
}
// Up to `max` return addresses, the innermost first. What it reads can be old or nonsense, so only the way up is bounded.
static inline int xnHostWalk(uint64_t fp, uint64_t *ret, int max) {
  int n = 0;
  while (n < max && fp > 0x100000000ull && !(fp & 7)) {
    uint64_t f[2];
    if (!xnHostFrame(fp, f)) break;
    ret[n++] = f[1] & 0x0000ffffffffffffull;
    if (f[0] <= fp || f[0] - fp > 0x100000) break;
    fp = f[0];
  }
  return n;
}
#endif
