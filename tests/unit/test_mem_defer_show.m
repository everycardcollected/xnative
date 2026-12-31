// Mappings that mem.m makes or takes away later (F_DEFER_SHOW, F_DEFER_HIDE), references that go while blocked(), EDIT_NOOP over more than 256 edits,
// and everything else in mem.m that meets them, also with 8 threads. CPU only: memGpuSubmit(mem, NULL, ...) sends nothing to Metal.
#import <Metal/Metal.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "mem.h"

#define CHECK(cond, msg, ...) do { \
  if (!(cond)) { \
    fprintf(stderr, "FAIL [%s:%d]: " msg "\n", __FILE__, __LINE__, ##__VA_ARGS__); \
    abort(); \
  } \
} while (0)

static void load_word(void *arg, void *alias) {
  *(uint32_t *)arg = __atomic_load_n((uint32_t *)alias, __ATOMIC_ACQUIRE);
}

// Plain (non-atomic) accesses for memTryScalarUnaligned: no alignment needed.
static void load_u32_any(void *arg, void *alias) { memcpy(arg, alias, 4); }
static void store_u64_any(void *arg, void *alias) { memcpy(alias, arg, 8); }

static uint64_t xorshift64(uint64_t *s) {
  uint64_t x = *s; x ^= x << 13; x ^= x >> 7; x ^= x << 17; return *s = x;
}

static _Atomic uint32_t g_touch_calls = 0;
static _Atomic uint32_t g_touch_last_page = MEM_NONE;
static _Atomic uint32_t g_touch_last_part = 0;

static _Atomic uint32_t g_touch_last_access = 0;
static int touch_result = 1;
typedef struct { Mem *m; uint32_t page; MemErr err; _Atomic int done; } FreeOne;
static void *free_one(void *arg) { FreeOne *o = arg; o->err = memFree(o->m, o->page, 1); atomic_store(&o->done, 1); return NULL; }
// Gives page `page` its rights back as soon as `round` moves on.
typedef struct { Mem *m; uint32_t page; _Atomic uint32_t round, did; _Atomic int stop; } Giver;
static void *giver_thread(void *arg) {
  Giver *g = arg;
  for (uint32_t r = 1;; r++) {
    while (atomic_load(&g->round) < r) if (atomic_load(&g->stop)) return NULL;
    memMark(g->m, &g->page, 1, 0xF, MEM_R | MEM_W);
    atomic_store(&g->did, r);
  }
}
static int host_writable(uint64_t at) {   // as macOS has it
  mach_vm_address_t a = at; mach_vm_size_t n = 0; natural_t depth = 8;
  vm_region_submap_info_data_64_t i; mach_msg_type_number_t c = VM_REGION_SUBMAP_INFO_COUNT_64;
  return !mach_vm_region_recurse(mach_task_self(), &a, &n, &depth, (vm_region_recurse_info_t)&i, &c) && a <= at && (i.protection & VM_PROT_WRITE);
}
static int test_touch_cb(void *ctx, uint32_t page, uint32_t part, uint32_t access) {
  (void)ctx;
  atomic_fetch_add(&g_touch_calls, 1);
  atomic_store(&g_touch_last_access, access);
  atomic_store(&g_touch_last_page, page);
  atomic_store(&g_touch_last_part, part);
  return touch_result;
}

typedef struct {
  Mem *mem;
  uint64_t ticket;
  uint32_t delay_us;
} DelayedEnd;

static void *delayed_end_thread(void *arg) {
  DelayedEnd *de = (DelayedEnd *)arg;
  usleep(de->delay_us);
  memGpuEnded(de->mem, de->ticket, 0);
  return NULL;
}

typedef struct {
  Mem *mem;
  uint64_t va;
  uint32_t len;
  _Atomic int entered;
  _Atomic int done;
} PinWaiter;

static void *pin_waiter_thread(void *arg) {
  PinWaiter *pw = (PinWaiter *)arg;
  atomic_store(&pw->entered, 1);
  void *ptr = NULL;
  MemErr why = MEM_OK;
  MemPin *pin = memPinCreate(pw->mem, pw->va, pw->len, MEM_R | MEM_W, &ptr, &why);
  CHECK(pin != NULL && why == MEM_OK && ptr != NULL, "memPinCreate failed why=%d", (int)why);
  atomic_store(&pw->done, 1);
  memPinRelease(pw->mem, pin);
  return NULL;
}

typedef struct {
  Mem *mem;
  uint64_t ticket;
  _Atomic int done;
} SubmitWaiter;

static void *submit_waiter_thread(void *arg) {
  SubmitWaiter *sw = (SubmitWaiter *)arg;
  int barrier = 0;
  MemErr e = memGpuSubmit(sw->mem, NULL, sw->ticket, &barrier);
  CHECK(e == MEM_OK, "memGpuSubmit %llu failed e=%d", (unsigned long long)sw->ticket, (int)e);
  atomic_store(&sw->done, 1);
  return NULL;
}

// Deterministic tests 1..7
static void run_deterministic_tests(id<MTLDevice> dev) {
  MemErr merr = MEM_OK;
  Mem *m = memCreate((__bridge void *)dev, &merr);
  CHECK(m && merr == MEM_OK, "memCreate err=%d", (int)merr);
  memSetTouch(m, test_touch_cb, NULL);

  const uint32_t NVA = 320;
  uint64_t base_va = 0;
  CHECK(memReserve(m, 0, (uint64_t)NVA * MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &base_va) == MEM_OK, "memReserve");

  uint32_t p0 = 0;
  CHECK(memPages(m, 16, 1, &p0) == MEM_OK, "memPages");
  uint32_t p_old = p0 + 0, p_new = p0 + 1, p_1 = p0 + 2, p_2 = p0 + 3, p_x = p0 + 4;

  // Seed distinct patterns into each physical page via memPageBytes (actually via initial map).
  uint32_t init_pgs[5] = {p_old, p_new, p_1, p_2, p_x};
  CHECK(memMap(m, base_va, init_pgs, 5, MEM_R | MEM_W | MEM_GPU_RW) == MEM_OK, "init memMap");
  for (uint32_t i = 0; i < 5; i++) {
    uint32_t pat = 0xA0000000u + i * 0x1111u;
    *(volatile uint32_t *)(base_va + (uint64_t)i * MEM_PAGE) = pat;
  }
  uint32_t none5[5] = {MEM_NONE, MEM_NONE, MEM_NONE, MEM_NONE, MEM_NONE};
  CHECK(memMap(m, base_va, none5, 5, 0) == MEM_OK, "init unmap");

  uint64_t tk = 0;
  int barrier = 0;

  // Exercise committed (not merely queued) aliases across unaligned edges.
  {
    uint32_t pages[] = {p_old, p_new, p_new};
    CHECK(memGpuRangeAliased(m, base_va, MEM_PAGE), "unmapped range is unknown");
    CHECK(memGpuRangeAliased(m, MEM_HI - 1, UINT64_MAX), "overflowing range");
    CHECK(memGpuMap(m, base_va, pages, 3, ++tk) == MEM_OK, "map alias pair");
    CHECK(memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "commit alias pair");
    memGpuEnded(m, tk, 0);
    uint64_t step = 2ull << 30, stride = (dev.maxBufferLength / step - 1) * step;
    int overlap = base_va % stride < step;
    CHECK(memGpuRangeAliased(m, base_va, MEM_PAGE) == overlap, "exclusive end before alias");
    CHECK(memGpuRangeAliased(m, base_va + MEM_PAGE - 1, 2), "straddling alias");
    CHECK(memGpuMap(m, base_va + 2 * MEM_PAGE, NULL, 1, ++tk) == MEM_OK, "queue unmap");
    CHECK(memGpuRangeAliased(m, base_va + MEM_PAGE, 1), "old alias still committed");
    CHECK(memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "commit unmap");
    memGpuEnded(m, tk, 0);
    CHECK(memGpuRangeAliased(m, base_va, 2 * MEM_PAGE) == overlap, "last alias gone");
    CHECK(memGpuMap(m, base_va, NULL, 2, ++tk) == MEM_OK, "clear mappings");
    CHECK(memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "commit clear");
    memGpuEnded(m, tk, 0);
  }

  // An access over the border of two pages that do not lie side by side, while the GPU still has both: nobody waits
  {
    const uint32_t two[2] = {p_old, p_x};
    CHECK(memMap(m, base_va, two, 2, MEM_R | MEM_W | MEM_GPU_RW) == MEM_OK, "border map");
    CHECK(memGpuMap(m, base_va, two, 2, ++tk) == MEM_OK && memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "border gpu map");
    const uint64_t at = base_va + MEM_PAGE - 3, value = 0x1122334455667788ull, waits = memCount(m).waits;
    memset((void *)(uintptr_t)(base_va + MEM_PAGE - 16), 0x5a, 32);
    CHECK(memMark(m, &two[0], 1, 0xF, MEM_R) == MEM_OK && memMark(m, &two[1], 1, 0xF, MEM_R) == MEM_OK, "border mark");
    MemVerdict mv = memFault(m, at, 8, MEM_W);
    CHECK(mv.what == MEM_FAULT_BY_HAND && mv.hand, "border verdict=%d", (int)mv.what);
    memcpy(mv.hand, &value, 8);
    CHECK(memGpuSubmit(m, NULL, ++tk, &barrier) == MEM_OK, "a new ticket starts while the access is under way");
    memFaultDone(m, at, 8);
    CHECK(memCount(m).waits == waits, "border access: %llu waits", (unsigned long long)(memCount(m).waits - waits));
    uint8_t got[32], want[32]; uint64_t bad = 0;
    memset(want, 0x5a, 32); memcpy(want + 13, &value, 8);
    CHECK(memHostRead(m, base_va + MEM_PAGE - 16, got, 32, &bad) && !memcmp(got, want, 32), "border access: wrong bytes");
    CHECK(!memcmp((const char *)memPageBytes(m, p_old) + MEM_PAGE - 16, want, 16) && !memcmp(memPageBytes(m, p_x), want + 16, 16), "border access: the pages have other bytes");
    memGpuEnded(m, tk - 1, 0); memGpuEnded(m, tk, 0);
    CHECK(memMark(m, &two[0], 1, 0xF, MEM_R | MEM_W) == MEM_OK && memMark(m, &two[1], 1, 0xF, MEM_R | MEM_W) == MEM_OK, "border unmark");
    CHECK(memGpuMap(m, base_va, NULL, 2, ++tk) == MEM_OK && memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "border gpu unmap");
    memGpuEnded(m, tk, 0);
    CHECK(memMap(m, base_va, none5, 2, 0) == MEM_OK, "border unmap");
    const uint32_t first = 0xA0000000u;
    memcpy((void *)(uintptr_t)memPageBytes(m, p_old), &first, 4);   // as the tests below expect them
    memset((char *)(uintptr_t)memPageBytes(m, p_x), 0, 16);
    const uint32_t fifth = 0xA0004444u;
    memcpy((void *)(uintptr_t)memPageBytes(m, p_x), &fifth, 4);
  }
  printf("  PASS Border: an access over two pages waits for nobody\n");

  // The host reaches pages that only the GPU's side has. That side goes: whoever frees such a page waits until the host has let go
  {
    const uint64_t va = base_va + 40 * MEM_PAGE; const uint32_t none2[2] = {MEM_NONE, MEM_NONE};
    memSetGpuFallback(m, 1);
    for (int far = 0; far < 2; far++) for (int how = 0; how < 2; how++) for (int k = 1; k >= 0; k--) {   // far: not side by side. how 0: one access over the border, 1: a bracket. k: which page is freed
      uint32_t f = 0; CHECK(memPages(m, 3, 1, &f) == MEM_OK, "held pages");
      const uint32_t two[2] = {f, far ? f + 2 : f + 1};
      CHECK(memGpuMap(m, va, two, 2, ++tk) == MEM_OK && memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "held gpu map");
      memGpuEnded(m, tk, 0);
      if (how) CHECK(memHostBegin(m, va + MEM_PAGE - 64, 128, MEM_W, NULL), "held bracket");
      else CHECK(memFault(m, va + MEM_PAGE - 4, 8, MEM_W).what == MEM_FAULT_BY_HAND, "held access");
      CHECK(memGpuMap(m, va, none2, 2, ++tk) == MEM_OK && memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "held gpu unmap");
      memGpuEnded(m, tk, 0);
      FreeOne o = {.m = m, .page = two[k]}; pthread_t th;
      pthread_create(&th, NULL, free_one, &o); usleep(30000);
      const int early = atomic_load(&o.done);
      CHECK(!early, "Held: page %d is freed (%d) while the host %s, far %d", k, (int)o.err, how ? "has a bracket on it" : "still writes it", far);
      if (how) memHostEnd(m, va + MEM_PAGE - 64, 128); else memFaultDone(m, va + MEM_PAGE - 4, 8);
      pthread_join(th, NULL);
      CHECK(o.err == MEM_OK, "Held: free after the host let go: %d", (int)o.err);
      for (uint32_t i = 0; i < 3; i++) if (f + i != two[k]) CHECK(memFree(m, f + i, 1) == MEM_OK, "Held: free the rest");
    }
    memSetGpuFallback(m, 0);
  }
  printf("  PASS Held: pages the host still reaches are not freed\n");

  // A fault that is sent back to try again finds the page open, also while another thread is just opening it
  {
    const uint64_t va = base_va + 44 * MEM_PAGE; uint32_t pg = 0, back = 0, closed = 0;
    CHECK(memPages(m, 1, 1, &pg) == MEM_OK && memMap(m, va, &pg, 1, MEM_R | MEM_W | MEM_GPU_RW) == MEM_OK, "sent back: map");
    Giver g = {.m = m, .page = pg}; pthread_t th; pthread_create(&th, NULL, giver_thread, &g);
    for (uint32_t r = 1; r <= 100000; r++) {
      CHECK(memMark(m, &pg, 1, 0xF, MEM_R) == MEM_OK, "sent back: mark");
      atomic_store(&g.round, r);
      for (volatile uint32_t spin = 0; spin < r % 1024; spin++) {}
      if (memFaultNoHand(m, va, 8).what == MEM_FAULT_RETRY) { back++; closed += !host_writable(va); }
      while (atomic_load(&g.did) < r) {}
    }
    atomic_store(&g.stop, 1); pthread_join(th, NULL);
    CHECK(back > 1000, "sent back: only %u", back);
    CHECK(!closed, "Sent back: %u of %u faults to a page that is still closed", closed, back);
    CHECK(memMap(m, va, none5, 1, 0) == MEM_OK && memFree(m, pg, 1) == MEM_OK, "sent back: free");
    printf("  PASS Sent back: %u faults, the page was open each time\n", back);
  }

  // TEST 1: Zero-wait Deferred Show on Replace
  {
    CHECK(memMap(m, base_va, &p_old, 1, MEM_R | MEM_W | MEM_GPU_RW) == MEM_OK, "T1 map p_old");
    CHECK(memGpuMap(m, base_va, &p_old, 1, ++tk) == MEM_OK, "T1 gpu map p_old");
    CHECK(memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "T1 submit 1");
    uint64_t tk1 = tk;

    // Replace on GPU (ticket 2 in flight too, so both p_old and p_new are reached)
    CHECK(memGpuMap(m, base_va, &p_new, 1, ++tk) == MEM_OK, "T1 gpu map p_new");
    CHECK(memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "T1 submit 2");
    uint64_t tk2 = tk;

    uint64_t waits_before = memCount(m).waits;
    CHECK(memMap(m, base_va, &p_new, 1, MEM_R | MEM_W | MEM_GPU_RW) == MEM_OK, "T1 cpu replace");
    CHECK(memCount(m).waits == waits_before, "T1 replace must NOT settle (waits=%llu -> %llu)",
          (unsigned long long)waits_before, (unsigned long long)memCount(m).waits);
    CHECK(memPageAt(m, base_va) == p_new, "T1 memPageAt");

    MemInfo mi = {0};
    memQuery(m, base_va, &mi);
    CHECK(mi.state == MEM_MAPPED_ && mi.page == p_new && (mi.rights & (MEM_R | MEM_W)) == (MEM_R | MEM_W),
          "T1 memQuery state=%d page=%u rights=0x%x", mi.state, mi.page, mi.rights);

    // Host read/write through copyTry must hit p_new with zero waits.
    uint32_t val = 0; uint64_t bad = 0;
    CHECK(memHostRead(m, base_va, &val, 4, &bad) && val == 0xA0001111u, "T1 hostRead got 0x%x", val);
    uint32_t wr = 0xCAFEBABEu;
    CHECK(memHostWrite(m, base_va, &wr, 4, &bad), "T1 hostWrite");
    CHECK(memHostRead(m, base_va, &val, 4, &bad) && val == 0xCAFEBABEu, "T1 hostRead after write got 0x%x", val);

    // memFault on F_DEFER_SHOW must return BY_HAND pointing to p_new with zero waits.
    MemVerdict mv = memFault(m, base_va, 4, MEM_R);
    CHECK(mv.what == MEM_FAULT_BY_HAND && mv.hand != NULL, "T1 fault verdict=%d", (int)mv.what);
    CHECK(*(uint32_t *)mv.hand == 0xCAFEBABEu, "T1 fault hand val=0x%x", *(uint32_t *)mv.hand);
    memFaultDone(m, base_va, 4);
    CHECK(memCount(m).waits == waits_before, "T1 still zero waits");

    // End tickets -> drainDeferReady materializes native PTE to p_new.
    memGpuEnded(m, tk1, 0);
    memGpuEnded(m, tk2, 0);
    CHECK(*(volatile uint32_t *)base_va == 0xCAFEBABEu, "T1 direct read after drain");
    // Verify p_old was untouched.
    CHECK(*(const uint32_t *)memPageBytes(m, p_old) == 0xA0000000u, "T1 p_old untouched");

    // Clean up GPU map at base_va
    CHECK(memGpuMap(m, base_va, NULL, 1, ++tk) == MEM_OK, "T1 gpu unmap");
    CHECK(memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "T1 submit unmap");
    memGpuEnded(m, tk, 0);
    CHECK(memMap(m, base_va, NULL, 1, 0) == MEM_OK, "T1 cpu unmap");
  }
  printf("  PASS Test 1: Zero-wait Deferred Show replace + hostRead/Write + BY_HAND + drain\n");

  // TEST 2: F_DEFER_HIDE -> F_DEFER_SHOW -> F_DEFER_SHOW(p_2) -> O(1) Reclaim(p_old)
  {
    CHECK(memMap(m, base_va, &p_old, 1, MEM_R | MEM_W | MEM_GPU_RW) == MEM_OK, "T2 map p_old");
    CHECK(memGpuMap(m, base_va, &p_old, 1, ++tk) == MEM_OK, "T2 gpu map p_old");
    CHECK(memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "T2 submit 1");
    uint64_t tk_hold = tk;

    // Unmap on GPU (ticket + 1) while tk_hold is still in flight
    CHECK(memGpuMap(m, base_va, NULL, 1, ++tk) == MEM_OK, "T2 gpu unmap");
    CHECK(memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "T2 submit 2");
    uint64_t tk_unmap = tk;

    uint64_t wb = memCount(m).waits;
    CHECK(memMap(m, base_va, NULL, 1, 0) == MEM_OK, "T2 cpu defer hide");
    CHECK(memMap(m, base_va, &p_1, 1, MEM_R | MEM_W | MEM_GPU_RW) == MEM_OK, "T2 defer show p_1");
    CHECK(memMap(m, base_va, &p_2, 1, MEM_R | MEM_W | MEM_GPU_RW) == MEM_OK, "T2 defer show p_2");
    CHECK(memCount(m).waits == wb, "T2 zero waits through hide->show->show");

    // p_1 was never Mach-aliased or pinned, so memFree(p_1) must succeed immediately.
    CHECK(memFree(m, p_1, 1) == MEM_OK, "T2 memFree p_1");
    CHECK(memPages(m, 1, 1, &p_1) == MEM_OK, "T2 realloc p_1");

    // Reclaim back to p_old -> instant O(1) reclaim.
    CHECK(memMap(m, base_va, &p_old, 1, MEM_R | MEM_W | MEM_GPU_RW) == MEM_OK, "T2 reclaim p_old");
    CHECK(memCount(m).waits == wb, "T2 zero waits on reclaim");
    CHECK(*(volatile uint32_t *)base_va == 0xA0000000u, "T2 direct read after reclaim");

    memGpuEnded(m, tk_hold, 0);
    memGpuEnded(m, tk_unmap, 0);
    CHECK(memMap(m, base_va, NULL, 1, 0) == MEM_OK, "T2 cleanup unmap");
  }
  printf("  PASS Test 2: DEFER_HIDE -> DEFER_SHOW(p1) -> DEFER_SHOW(p2) -> memFree(p1) -> O(1) Reclaim\n");

  // TEST 3: memFree(p_old) when p_old settles before p_new.
  {
    uint32_t p_temp = 0;
    CHECK(memPages(m, 1, 1, &p_temp) == MEM_OK, "T3 alloc p_temp");
    CHECK(memMap(m, base_va, &p_temp, 1, MEM_R | MEM_W | MEM_GPU_RW) == MEM_OK, "T3 map p_temp");
    CHECK(memGpuMap(m, base_va, &p_temp, 1, ++tk) == MEM_OK, "T3 gpu map p_temp");
    CHECK(memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "T3 submit p_temp");
    uint64_t tk_old = tk;

    // Replace with p_new on ticket tk_new
    CHECK(memGpuMap(m, base_va, &p_new, 1, ++tk) == MEM_OK, "T3 gpu map p_new");
    CHECK(memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "T3 submit p_new");
    uint64_t tk_new = tk;

    CHECK(memMap(m, base_va, &p_new, 1, MEM_R | MEM_W | MEM_GPU_RW) == MEM_OK, "T3 cpu defer show p_new");

    // End only tk_old (p_temp is settled, p_new is still reached by tk_new)
    memGpuEnded(m, tk_old, 0);
    uint64_t wb = memCount(m).waits;
    CHECK(memFree(m, p_temp, 1) == MEM_OK, "T3 memFree(p_temp) must detach via hide without waiting for p_new");
    CHECK(memCount(m).waits == wb, "T3 memFree(p_temp) zero waits");

    // p_new must still be readable via memHostRead while F_DEFER_SHOW(old=none, new=p_new)
    uint32_t val = 0; uint64_t bad = 0;
    CHECK(memHostRead(m, base_va, &val, 4, &bad) && val == 0xCAFEBABEu, "T3 hostRead p_new val=0x%x", val);

    // Now end tk_new -> drainDeferReady materializes p_new.
    memGpuEnded(m, tk_new, 0);
    CHECK(*(volatile uint32_t *)base_va == 0xCAFEBABEu, "T3 direct read p_new after drain");

    CHECK(memGpuMap(m, base_va, NULL, 1, ++tk) == MEM_OK, "T3 gpu unmap");
    CHECK(memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "T3 submit unmap");
    memGpuEnded(m, tk, 0);
    CHECK(memMap(m, base_va, NULL, 1, 0) == MEM_OK, "T3 cpu unmap");
  }
  printf("  PASS Test 3: memFree(p_old) detaches cleanly while p_new is still in flight\n");

  // TEST 4: memMark + memProtect + memFault interaction while F_DEFER_SHOW
  {
    CHECK(memMap(m, base_va, &p_old, 1, MEM_R | MEM_W | MEM_GPU_RW) == MEM_OK, "T4 map p_old");
    CHECK(memGpuMap(m, base_va, &p_old, 1, ++tk) == MEM_OK, "T4 gpu map p_old");
    CHECK(memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "T4 submit p_old");
    uint64_t tk_old = tk;

    CHECK(memGpuMap(m, base_va, &p_new, 1, ++tk) == MEM_OK, "T4 gpu map p_new");
    CHECK(memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "T4 submit p_new");
    uint64_t tk_new = tk;

    CHECK(memMap(m, base_va, &p_new, 1, MEM_R | MEM_GPU_RW) == MEM_OK, "T4 cpu replace R-only");
    CHECK(memMark(m, &p_new, 1, 0xF, MEM_R) == MEM_OK, "T4 mark p_new R-only");
    uint32_t old_r = 0;
    CHECK(memProtect(m, base_va, MEM_PAGE, MEM_R | MEM_W, &old_r) == MEM_OK, "T4 protect RW");
    CHECK((old_r & MEM_R) && !(old_r & MEM_W), "T4 old_r=0x%x", old_r);

    // Write fault on part 0 must invoke touch for p_new part 0 and return BY_HAND.
    atomic_store(&g_touch_calls, 0);
    MemVerdict mv = memFault(m, base_va, 4, MEM_W);
    CHECK(mv.what == MEM_FAULT_BY_HAND && mv.hand != NULL, "T4 fault verdict=%d", (int)mv.what);
    CHECK(atomic_load(&g_touch_calls) == 1 && atomic_load(&g_touch_last_page) == p_new && atomic_load(&g_touch_last_part) == 0,
          "T4 touch calls=%u page=%u part=%u", atomic_load(&g_touch_calls), atomic_load(&g_touch_last_page), atomic_load(&g_touch_last_part));
    *(uint32_t *)mv.hand = 0x12345678u;
    memFaultDone(m, base_va, 4);

    // Drain -> part 0 is RW (can write directly!), part 1 is still R-only (marked).
    memGpuEnded(m, tk_old, 0);
    memGpuEnded(m, tk_new, 0);
    CHECK(*(volatile uint32_t *)base_va == 0x12345678u, "T4 direct read part 0");
    *(volatile uint32_t *)(base_va + 4) = 0x87654321u;
    CHECK(*(volatile uint32_t *)(base_va + 4) == 0x87654321u, "T4 direct write part 0");

    // Part 1 should still invoke touch on MEM_W
    atomic_store(&g_touch_calls, 0);
    mv = memFault(m, base_va + 16384, 4, MEM_W);
    CHECK(mv.what == MEM_FAULT_BY_HAND && atomic_load(&g_touch_calls) == 1 && atomic_load(&g_touch_last_part) == 1,
          "T4 part 1 touch");
    memFaultDone(m, base_va + 16384, 4);
    CHECK(memMark(m, &p_new, 1, 0xF, MEM_R | MEM_W) == MEM_OK, "T4 clear mark");

    CHECK(memGpuMap(m, base_va, NULL, 1, ++tk) == MEM_OK, "T4 gpu unmap");
    CHECK(memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "T4 submit unmap");
    memGpuEnded(m, tk, 0);
    CHECK(memMap(m, base_va, NULL, 1, 0) == MEM_OK, "T4 cpu unmap");
  }
  printf("  PASS Test 4: memMark + memProtect + memFault coherence through F_DEFER_SHOW\n");

  // TEST 5: blocked() admits ref-dropping ticket while blocking ref-adding ticket
  {
    // Map two non-contiguous pages (p_2 then p_old) at base_va..base_va+2*MEM_PAGE so memPinCreate must settle().
    uint32_t pair[2] = {p_2, p_old};
    CHECK(memMap(m, base_va, pair, 2, MEM_R | MEM_W | MEM_GPU_RW) == MEM_OK, "T5 map pair");
    CHECK(memGpuMap(m, base_va, pair, 2, ++tk) == MEM_OK, "T5 gpu map pair");
    CHECK(memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "T5 submit pair");
    uint64_t tk_pair = tk;

    // Launch thread calling memPinCreate across both pages -> enters Change c={p_2, p_old} and blocks in settle().
    PinWaiter pw = {.mem = m, .va = base_va, .len = 2 * MEM_PAGE};
    pthread_t pth;
    pthread_create(&pth, NULL, pin_waiter_thread, &pw);
    while (!atomic_load(&pw.entered)) usleep(100);
    usleep(5000); // give pin_waiter time to enter settle()
    CHECK(!atomic_load(&pw.done), "T5 pin_waiter should still be waiting for tk_pair");

    // A ticket that drops a reference (unmaps both pages) is queued while tk_pair is in flight and pw is in settle().
    CHECK(memGpuMap(m, base_va, NULL, 2, ++tk) == MEM_OK, "T5 gpu unmap pair");
    uint64_t tk_drop = tk;
    SubmitWaiter sw_drop = {.mem = m, .ticket = tk_drop};
    pthread_t sth1;
    pthread_create(&sth1, NULL, submit_waiter_thread, &sw_drop);
    // Must complete immediately (not blocked by pw's Change c)
    for (int i = 0; i < 200 && !atomic_load(&sw_drop.done); i++) usleep(1000);
    CHECK(atomic_load(&sw_drop.done) == 1, "T5 ref-dropping ticket MUST be admitted by blocked()!");
    pthread_join(sth1, NULL);

    // A ticket that adds a reference to p_old must be blocked while pw holds change c.
    CHECK(memGpuMap(m, base_va, &p_old, 1, ++tk) == MEM_OK, "T5 gpu remap p_old");
    uint64_t tk_add = tk;
    SubmitWaiter sw_add = {.mem = m, .ticket = tk_add};
    pthread_t sth2;
    pthread_create(&sth2, NULL, submit_waiter_thread, &sw_add);
    usleep(10000);
    CHECK(atomic_load(&sw_add.done) == 0, "T5 ref-adding ticket MUST stay blocked while page is moving!");

    // The new ticket may submit between memPinCreate and memPinRelease.
    // Retire it before joining the pin owner, since release must settle
    // any newly submitted use of the same page.
    memGpuEnded(m, tk_pair, 0);
    memGpuEnded(m, tk_drop, 0);
    pthread_join(sth2, NULL);
    memGpuEnded(m, tk_add, 0);
    pthread_join(pth, NULL);
    CHECK(atomic_load(&pw.done) == 1 && atomic_load(&sw_add.done) == 1, "T5 both completed");

    CHECK(memGpuMap(m, base_va, NULL, 1, ++tk) == MEM_OK, "T5 cleanup gpu unmap");
    CHECK(memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "T5 cleanup submit");
    memGpuEnded(m, tk, 0);
    CHECK(memMap(m, base_va, NULL, 2, 0) == MEM_OK, "T5 cleanup cpu unmap");
  }
  printf("  PASS Test 5: blocked() admits ref-dropping ticket & blocks ref-adding ticket\n");

  // TEST 6: Dense memFault (>=8 faults) & MEM_X fault flush single F_DEFER_SHOW granule
  {
    uint64_t va_a = base_va, va_b = base_va + MEM_PAGE;
    CHECK(memMap(m, va_a, &p_old, 1, MEM_R | MEM_W | MEM_X | MEM_GPU_RW) == MEM_OK, "T6 map a");
    CHECK(memMap(m, va_b, &p_2, 1, MEM_R | MEM_W | MEM_X | MEM_GPU_RW) == MEM_OK, "T6 map b");
    uint32_t ab[2] = {p_old, p_2};
    CHECK(memGpuMap(m, va_a, ab, 2, ++tk) == MEM_OK, "T6 gpu map ab");
    CHECK(memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "T6 submit ab");
    uint64_t tk_ab = tk;

    CHECK(memGpuMap(m, va_a, NULL, 2, ++tk) == MEM_OK, "T6 gpu unmap ab");
    CHECK(memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "T6 submit unmap");
    uint64_t tk_u = tk;

    CHECK(memMap(m, va_a, &p_new, 1, MEM_R | MEM_W | MEM_X | MEM_GPU_RW) == MEM_OK, "T6 defer show a");
    CHECK(memMap(m, va_b, &p_x, 1, MEM_R | MEM_W | MEM_X | MEM_GPU_RW) == MEM_OK, "T6 defer show b");

    // First 255 faults on va_a return BY_HAND with zero settle
    uint64_t wb = memCount(m).waits;
    for (int i = 0; i < 255; i++) {
      MemVerdict mv = memFault(m, va_a, 4, MEM_R);
      CHECK(mv.what == MEM_FAULT_BY_HAND, "T6 fault %d verdict=%d", i, (int)mv.what);
      memFaultDone(m, va_a, 4);
    }
    CHECK(memCount(m).waits == wb, "T6 first 255 faults zero waits");

    // End tk_ab + tk_u on background thread after 15ms; 256th fault on va_a must settle & return RETRY.
    DelayedEnd de1 = {.mem = m, .ticket = tk_ab, .delay_us = 15000};
    DelayedEnd de2 = {.mem = m, .ticket = tk_u, .delay_us = 20000};
    pthread_t dt1, dt2;
    pthread_create(&dt1, NULL, delayed_end_thread, &de1);
    pthread_create(&dt2, NULL, delayed_end_thread, &de2);

    MemVerdict mv8 = memFault(m, va_a, 4, MEM_R);
    CHECK(mv8.what == MEM_FAULT_RETRY, "T6 256th fault must flush and return RETRY (got %d)", (int)mv8.what);
    CHECK(*(volatile uint32_t *)va_a == 0x12345678u, "T6 direct read after flush");

    // MEM_X on va_b (settled by now, or flushed) must return RETRY with a readable page.
    MemVerdict mvx = memFault(m, va_b, 4, MEM_X);
    CHECK(mvx.what == MEM_FAULT_RETRY, "T6 MEM_X must return RETRY (got %d)", (int)mvx.what);
    CHECK(*(volatile uint32_t *)va_b == 0xA0004444u, "T6 direct read va_b after MEM_X");

    pthread_join(dt1, NULL);
    pthread_join(dt2, NULL);
    CHECK(memMap(m, va_a, NULL, 2, 0) == MEM_OK, "T6 cleanup");
  }
  printf("  PASS Test 6: Dense memFault (>=256) and MEM_X single-granule flush\n");

  // TEST 7: Live-only memGpuSubmit drain & >256 non-overlapping EDIT_NOOP
  {
    // Queue 300 (>256!) non-overlapping 1-page unmaps onto already-unmapped VAs in one ticket.
    ++tk;
    for (uint32_t i = 0; i < 300; i++) {
      CHECK(memGpuMap(m, base_va + (uint64_t)i * MEM_PAGE, NULL, 1, tk) == MEM_OK, "T7 gpu map noop %u", i);
    }
    barrier = 1;
    CHECK(memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "T7 submit 300 noops");
    CHECK(barrier == 0, "T7 300 already-unmapped edits must all be EDIT_NOOP (barrier=%d)", barrier);
    memGpuEnded(m, tk, 0);
  }
  printf("  PASS Test 7: >256 non-overlapping EDIT_NOOP skips redundant edits & barrier\n");

  // TEST 8: gpu_live F_DEFER_SHOW zero-stall/zero-blk across 1000 faults + early old_p detach
  {
    uint32_t p_det = 0, p_live = 0;
    CHECK(memPages(m, 2, 1, &p_det) == MEM_OK, "T8 alloc");
    p_live = p_det + 1;
    uint32_t init2[2] = {p_det, p_live};
    CHECK(memMap(m, base_va, init2, 2, MEM_R | MEM_W | MEM_GPU_RW) == MEM_OK, "T8 init map");
    *(volatile uint32_t *)base_va = 0x11112222u;
    *(volatile uint32_t *)(base_va + MEM_PAGE) = 0x33334444u;
    CHECK(memMap(m, base_va, NULL, 2, 0) == MEM_OK, "T8 init unmap");

    // Map p_det on CPU + GPU (tk1)
    CHECK(memMap(m, base_va, &p_det, 1, MEM_R | MEM_W | MEM_GPU_RW) == MEM_OK, "T8 map p_det");
    CHECK(memGpuMap(m, base_va, &p_det, 1, ++tk) == MEM_OK, "T8 gpu map p_det");
    CHECK(memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "T8 submit tk1");
    uint64_t tk1 = tk;

    // Replace with p_live on CPU (F_DEFER_SHOW(p_det -> p_live)) and GPU (tk2: refs[p_live]==1)
    CHECK(memMap(m, base_va, &p_live, 1, MEM_R | MEM_W | MEM_GPU_RW) == MEM_OK, "T8 cpu replace p_live");
    CHECK(memGpuMap(m, base_va, &p_live, 1, ++tk) == MEM_OK, "T8 gpu replace p_live");
    CHECK(memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "T8 submit tk2");
    uint64_t tk2 = tk;

    // Submit a pipelined unrelated ticket tk3 so GPU stays busy (low <= committed)
    CHECK(memGpuSubmit(m, NULL, ++tk, &barrier) == MEM_OK, "T8 submit tk3");
    uint64_t tk3 = tk;

    // End tk1 -> p_det settles while p_live is still reached by tk2/tk3.
    // drainDeferReady must detach p_det early via hide, so memFree(p_det) succeeds with no wait.
    uint64_t wb = memCount(m).waits;
    memGpuEnded(m, tk1, 0);
    CHECK(memFree(m, p_det, 1) == MEM_OK, "T8 memFree(p_det) after early detach");
    CHECK(memCount(m).waits == wb, "T8 memFree(p_det) zero waits");

    // 200 faults (< 256 threshold) on gpu_live F_DEFER_SHOW must all return BY_HAND with zero waits & zero blocked().
    for (uint32_t i = 0; i < 200; i++) {
      MemVerdict mv = memFault(m, base_va, 4, (i & 1) ? MEM_W : MEM_R);
      CHECK(mv.what == MEM_FAULT_BY_HAND && mv.hand != NULL, "T8 fault %u verdict=%d", i, (int)mv.what);
      if (i & 1) *(uint32_t *)mv.hand = 0x55000000u + i;
      memFaultDone(m, base_va, 4);
    }
    CHECK(memCount(m).waits == wb, "T8 200 gpu_live faults must NOT trigger df_f settle!");

    // Concurrent GPU submit must not be blocked.
    CHECK(memGpuSubmit(m, NULL, ++tk, &barrier) == MEM_OK, "T8 submit tk4 unblocked");
    uint64_t tk4 = tk;

    // End remaining tickets -> GPU momentarily idle -> drainDeferReady materializes p_live natively.
    memGpuEnded(m, tk2, 0);
    memGpuEnded(m, tk3, 0);
    memGpuEnded(m, tk4, 0);
    CHECK(*(volatile uint32_t *)base_va == 0x55000000u + 199u, "T8 direct read after idle drain");
    CHECK(memCount(m).waits == wb, "T8 total zero waits");

    CHECK(memGpuMap(m, base_va, NULL, 1, ++tk) == MEM_OK, "T8 cleanup gpu unmap");
    CHECK(memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "T8 cleanup submit");
    memGpuEnded(m, tk, 0);
    CHECK(memMap(m, base_va, NULL, 1, 0) == MEM_OK, "T8 cleanup cpu unmap");
    CHECK(memFree(m, p_live, 1) == MEM_OK, "T8 free p_live");
  }
  printf("  PASS Test 8: gpu_live F_DEFER_SHOW 1000 faults zero-stall/zero-blk + early old_p detach\n");

  // TEST 9: Global coalesced sweep in flushDeferGranules (1 MEM_X drain clears all 4 gpu_live VAs)
  {
    uint32_t q0 = 0;
    CHECK(memPages(m, 8, 1, &q0) == MEM_OK, "T9 alloc 8");
    uint32_t olds[4] = {q0 + 0, q0 + 1, q0 + 2, q0 + 3};
    uint32_t news[4] = {q0 + 4, q0 + 5, q0 + 6, q0 + 7};
    CHECK(memMap(m, base_va, news, 4, MEM_R | MEM_W | MEM_GPU_RW) == MEM_OK, "T9 seed news");
    for (uint32_t i = 0; i < 4; i++) *(volatile uint32_t *)(base_va + (uint64_t)i * MEM_PAGE) = 0x7700u + i;
    CHECK(memMap(m, base_va, olds, 4, MEM_R | MEM_W | MEM_X | MEM_GPU_RW) == MEM_OK, "T9 map olds");
    CHECK(memGpuMap(m, base_va, olds, 4, ++tk) == MEM_OK, "T9 gpu map olds");
    CHECK(memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "T9 submit olds");
    uint64_t tk_o = tk;

    CHECK(memMap(m, base_va, news, 4, MEM_R | MEM_W | MEM_X | MEM_GPU_RW) == MEM_OK, "T9 cpu defer show 4");
    CHECK(memGpuMap(m, base_va, news, 4, ++tk) == MEM_OK, "T9 gpu map news");
    CHECK(memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "T9 submit news");
    uint64_t tk_n = tk;

    // End tk_o & tk_n on background thread while MEM_X flushes only va[0]
    DelayedEnd de1 = {.mem = m, .ticket = tk_o, .delay_us = 10000};
    DelayedEnd de2 = {.mem = m, .ticket = tk_n, .delay_us = 15000};
    pthread_t dt1, dt2;
    pthread_create(&dt1, NULL, delayed_end_thread, &de1);
    pthread_create(&dt2, NULL, delayed_end_thread, &de2);

    MemVerdict mv = memFault(m, base_va, 4, MEM_X);
    CHECK(mv.what == MEM_FAULT_RETRY, "T9 MEM_X must flush & retry");
    pthread_join(dt1, NULL);
    pthread_join(dt2, NULL);

    // All 4 VAs must be natively materialized by that single coalesced drain.
    for (uint32_t i = 0; i < 4; i++) {
      CHECK(*(volatile uint32_t *)(base_va + (uint64_t)i * MEM_PAGE) == 0x7700u + i,
            "T9 direct read va[%u] after coalesced sweep", i);
    }

    CHECK(memGpuMap(m, base_va, NULL, 4, ++tk) == MEM_OK, "T9 gpu unmap");
    CHECK(memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "T9 submit unmap");
    memGpuEnded(m, tk, 0);
    CHECK(memMap(m, base_va, NULL, 4, 0) == MEM_OK, "T9 cpu unmap");
    CHECK(memFree(m, q0, 8) == MEM_OK, "T9 free");
  }
  printf("  PASS Test 9: flushDeferGranules global sweep materializes all 4 gpu_live VAs in 1 drain\n");

  // TEST 10: DEFER_FAULT_FLUSH_LIVE (16384) & DEFER_LIVE_FLUSH_BUDGET (32768) coalesced drain
  {
    uint32_t q0 = 0;
    CHECK(memPages(m, 8, 1, &q0) == MEM_OK, "T10 alloc 8");
    uint32_t olds[4] = {q0 + 0, q0 + 1, q0 + 2, q0 + 3};
    uint32_t news[4] = {q0 + 4, q0 + 5, q0 + 6, q0 + 7};
    CHECK(memMap(m, base_va, news, 4, MEM_R | MEM_W | MEM_GPU_RW) == MEM_OK, "T10 seed news");
    for (uint32_t i = 0; i < 4; i++) *(volatile uint32_t *)(base_va + (uint64_t)i * MEM_PAGE) = 0x8800u + i;

    // Part A: per-granule DEFER_FAULT_FLUSH_LIVE = 256
    CHECK(memMap(m, base_va, olds, 2, MEM_R | MEM_W | MEM_GPU_RW) == MEM_OK, "T10a map olds");
    CHECK(memGpuMap(m, base_va, olds, 2, ++tk) == MEM_OK, "T10a gpu map olds");
    CHECK(memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "T10a submit olds");
    uint64_t tk_o = tk;

    CHECK(memMap(m, base_va, news, 2, MEM_R | MEM_W | MEM_GPU_RW) == MEM_OK, "T10a defer show 2");
    CHECK(memGpuMap(m, base_va, news, 2, ++tk) == MEM_OK, "T10a gpu map news");
    CHECK(memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "T10a submit news");
    uint64_t tk_n = tk;

    uint64_t wb = memCount(m).waits;
    for (uint32_t i = 0; i < 255u; i++) {
      MemVerdict mv = memFault(m, base_va, 4, MEM_R);
      CHECK(mv.what == MEM_FAULT_BY_HAND, "T10a fault %u verdict=%d", i, (int)mv.what);
      memFaultDone(m, base_va, 4);
    }
    CHECK(memCount(m).waits == wb, "T10a 255 gpu_live faults zero waits");

    DelayedEnd de1 = {.mem = m, .ticket = tk_o, .delay_us = 10000};
    DelayedEnd de2 = {.mem = m, .ticket = tk_n, .delay_us = 15000};
    pthread_t dt1, dt2;
    pthread_create(&dt1, NULL, delayed_end_thread, &de1);
    pthread_create(&dt2, NULL, delayed_end_thread, &de2);
    MemVerdict mv_trig = memFault(m, base_va, 4, MEM_R);
    CHECK(mv_trig.what == MEM_FAULT_RETRY, "T10a 256th fault triggers coalesced flush & RETRY");
    pthread_join(dt1, NULL);
    pthread_join(dt2, NULL);
    CHECK(*(volatile uint32_t *)base_va == 0x8800u, "T10a direct read va0");
    CHECK(*(volatile uint32_t *)(base_va + MEM_PAGE) == 0x8801u, "T10a direct read va1 (coalesced)");

    CHECK(memGpuMap(m, base_va, NULL, 2, ++tk) == MEM_OK, "T10a gpu unmap");
    CHECK(memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "T10a submit unmap");
    memGpuEnded(m, tk, 0);
    CHECK(memMap(m, base_va, NULL, 2, 0) == MEM_OK, "T10a cpu unmap");

    // Part B: global DEFER_LIVE_FLUSH_BUDGET = 512 across 4 VAs (each only 128 < 256)
    CHECK(memMap(m, base_va, olds, 4, MEM_R | MEM_W | MEM_GPU_RW) == MEM_OK, "T10b map olds");
    CHECK(memGpuMap(m, base_va, olds, 4, ++tk) == MEM_OK, "T10b gpu map olds");
    CHECK(memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "T10b submit olds");
    tk_o = tk;

    CHECK(memMap(m, base_va, news, 4, MEM_R | MEM_W | MEM_GPU_RW) == MEM_OK, "T10b defer show 4");
    CHECK(memGpuMap(m, base_va, news, 4, ++tk) == MEM_OK, "T10b gpu map news");
    CHECK(memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "T10b submit news");
    tk_n = tk;

    wb = memCount(m).waits;
    // 511 faults spread across 4 VAs (~128 each, none hits 256) -> zero waits.
    for (uint32_t i = 0; i < 511u; i++) {
      uint64_t va = base_va + (uint64_t)(i & 3u) * MEM_PAGE;
      MemVerdict mv = memFault(m, va, 4, MEM_R);
      CHECK(mv.what == MEM_FAULT_BY_HAND, "T10b fault %u verdict=%d", i, (int)mv.what);
      memFaultDone(m, va, 4);
    }
    CHECK(memCount(m).waits == wb, "T10b 511 spread gpu_live faults zero waits");

    de1 = (DelayedEnd){.mem = m, .ticket = tk_o, .delay_us = 10000};
    de2 = (DelayedEnd){.mem = m, .ticket = tk_n, .delay_us = 15000};
    pthread_create(&dt1, NULL, delayed_end_thread, &de1);
    pthread_create(&dt2, NULL, delayed_end_thread, &de2);
    mv_trig = memFault(m, base_va + 3 * MEM_PAGE, 4, MEM_R);
    CHECK(mv_trig.what == MEM_FAULT_RETRY, "T10b 512th global fault triggers coalesced flush & RETRY");
    pthread_join(dt1, NULL);
    pthread_join(dt2, NULL);
    for (uint32_t i = 0; i < 4; i++) {
      CHECK(*(volatile uint32_t *)(base_va + (uint64_t)i * MEM_PAGE) == 0x8800u + i,
            "T10b direct read va[%u] after global budget sweep", i);
    }

    CHECK(memGpuMap(m, base_va, NULL, 4, ++tk) == MEM_OK, "T10b gpu unmap");
    CHECK(memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "T10b submit unmap");
    memGpuEnded(m, tk, 0);
    CHECK(memMap(m, base_va, NULL, 4, 0) == MEM_OK, "T10b cpu unmap");
    CHECK(memFree(m, q0, 8) == MEM_OK, "T10 free");
  }
  printf("  PASS Test 10: DEFER_FAULT_FLUSH_LIVE (16384) & DEFER_LIVE_FLUSH_BUDGET (32768) coalesced drain\n");

  // TEST 11: memGpuSubmit idle-GPU pre-edit drainDeferReady materializes before refs[new_p] becomes 1
  {
    CHECK(memMap(m, base_va, &p_old, 1, MEM_R | MEM_W | MEM_GPU_RW) == MEM_OK, "T11 map p_old");
    CHECK(memGpuMap(m, base_va, &p_old, 1, ++tk) == MEM_OK, "T11 gpu map p_old");
    CHECK(memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "T11 submit tk1");
    uint64_t tk1 = tk;
    CHECK(memGpuMap(m, base_va, NULL, 1, ++tk) == MEM_OK, "T11 gpu unmap p_old");
    CHECK(memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "T11 submit tk2");
    uint64_t tk2 = tk;

    // CPU maps p_new while tk1/tk2 are still in flight -> F_DEFER_SHOW(p_old -> p_new)
    uint64_t wb = memCount(m).waits;
    CHECK(memMap(m, base_va, &p_new, 1, MEM_R | MEM_W | MEM_GPU_RW) == MEM_OK, "T11 cpu defer show");

    // End tk1 & tk2 so GPU is idle (m->low > m->committed), then submit a new GPU map of p_new:
    // drainDeferReady runs at memGpuEnded and again pre-edit in memGpuSubmit -> p_new is mapped.
    memGpuEnded(m, tk1, 0);
    memGpuEnded(m, tk2, 0);
    CHECK(memGpuMap(m, base_va, &p_new, 1, ++tk) == MEM_OK, "T11 gpu map p_new");
    CHECK(memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "T11 submit p_new");
    uint64_t tk3 = tk;
    CHECK(*(volatile uint32_t *)base_va == 0x12345678u, "T11 direct read p_new while tk3 in flight");
    CHECK(memCount(m).waits == wb, "T11 zero waits");

    CHECK(memGpuMap(m, base_va, NULL, 1, ++tk) == MEM_OK, "T11 cleanup gpu unmap");
    CHECK(memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "T11 cleanup submit");
    memGpuEnded(m, tk3, 0);
    memGpuEnded(m, tk, 0);
    CHECK(memMap(m, base_va, NULL, 1, 0) == MEM_OK, "T11 cleanup cpu unmap");
  }
  printf("  PASS Test 11: memGpuSubmit idle-GPU pre-edit drain materializes F_DEFER_SHOW cleanly\n");

  {
    uint64_t va = base_va + MEM_UNIT, got = 0;
    uint32_t old = 0;
    CHECK(memCommit(m, va, 3 * MEM_UNIT, MEM_R | MEM_W, 0) == MEM_OK, "mixed commit");
    CHECK(memTryStore64(m, va, 1234), "store to writable unit");
    CHECK(!memTryStore64(m, base_va, 1) && !memTryStore64(m, va + 1, 2), "reject holes and misalignment");
    CHECK(memTryMove(m, va + 1, va, 8), "overlap");
    CHECK(memHostRead(m, va + 1, &got, 8, NULL) && got == 1234, "memmove result");
    CHECK(memTryMove(m, va, va + 1, 8), "reverse overlap");
    CHECK(!memTryMove(m, va, va - 1, 8), "uncommitted source");
    CHECK(memProtect(m, va, MEM_UNIT, MEM_R, &old) == MEM_OK, "mixed protect");
    CHECK(!memTryMove(m, va, va + 8, 8), "read-only destination");
    uint32_t word = 0;
    CHECK(memTryScalar(m, va, 4, MEM_R, load_word, &word) && word == 1234, "read on mixed page");
    CHECK(!memTryScalar(m, va, 4, MEM_W, load_word, &word), "read-only refuses RMW");
    CHECK(!memTryScalar(m, va + 1, 4, MEM_R, load_word, &word) &&
          !memTryScalar(m, va, 3, MEM_R, load_word, &word) &&
          !memTryScalar(m, va, 4, MEM_X, load_word, &word) &&
          !memTryScalar(m, base_va, 4, MEM_R, load_word, &word), "invalid scalar accesses");
    CHECK(!memTryStore64(m, va, 3), "reject read-only unit");
    CHECK(memHostRead(m, va, &got, sizeof got, NULL) && got == 1234, "unchanged after refusal");
    CHECK(memDecommit(m, va, 3 * MEM_UNIT) == MEM_OK && !memTryStore64(m, va, 4), "reject decommit");
  }

  // 13: memFaultNoHand, for faults that could not be decoded: the touch hook is asked for a write (a read on a guest read-only unit), the rights are
  // really given, and the answer is RETRY, never BY_HAND
  {
    CHECK(memMap(m, base_va, &p_x, 1, MEM_R | MEM_W) == MEM_OK, "T13 map p_x");
    CHECK(memMark(m, &p_x, 1, 0x3, MEM_R) == MEM_OK, "T13 mark parts 0,1 R-only");
    CHECK(!memTryMove(m, base_va, base_va + 16, 4), "marked destination");
    uint32_t direct = 1234;
    CHECK(!memTryScalar(m, base_va, 4, MEM_R, load_word, &direct) && direct == 1234,
          "direct read bypasses the alias on a write-protected page");
    touch_result = 0;
    uint8_t saved = *(volatile uint8_t *)base_va;
    atomic_store(&g_touch_calls, 0);
    CHECK(memTrySameStore8(m, base_va, saved) && !memTrySameStore8(m, base_va, saved ^ 1) &&
          *(volatile uint8_t *)base_va == saved && !atomic_load(&g_touch_calls), "same byte, no grant");
    memCaptureQuiesce(m, 1);
    CHECK(!memTrySameStore8(m, base_va, saved), "capture must observe writes");
    memCaptureQuiesce(m, 0);
    uint32_t prior = 0;
    CHECK(memProtect(m, base_va, MEM_UNIT, MEM_R, &prior) == MEM_OK, "protect tracked unit");
    CHECK(!memTrySameStore8(m, base_va, saved), "reject guest read-only byte under mark");
    CHECK(memProtect(m, base_va, MEM_UNIT, MEM_R | MEM_W, &prior) == MEM_OK, "restore tracked unit");
    CHECK(!memTryStore64(m, base_va, 1), "store must respect refused marks");
    touch_result = 2;
    atomic_store(&g_touch_calls, 0);
    CHECK(memTryStore64(m, base_va, 2) && memTryStore64(m, base_va + 8, 3) &&
          atomic_load(&g_touch_calls) == 2, "by-hand write needs a fresh grant each time");
    uint32_t word = 0;
    CHECK(memMark(m, &p_x, 1, 0x1, 0) == MEM_OK, "remove read access");
    atomic_store(&g_touch_calls, 0);
    CHECK(!memTrySameStore8(m, base_va, 2), "inaccessible alias cannot confirm contents");
    CHECK(memTryScalar(m, base_va, 4, MEM_R, load_word, &word) && word == 2 &&
          memTryScalar(m, base_va + 8, 4, MEM_R, load_word, &word) && word == 3 &&
          atomic_load(&g_touch_calls) == 2 && atomic_load(&g_touch_last_access) == MEM_R,
          "one grant per read");
    // An unaligned plain access inside one unit takes one by-hand grant like an aligned one; one that would
    // span two units (two parts / verdicts) is refused before the touch hook is asked, and memTryScalar stays aligned.
    atomic_store(&g_touch_calls, 0);
    CHECK(memTryScalarUnaligned(m, base_va + 6, 4, MEM_R, load_u32_any, &word) && word == 0x00030000u &&
          atomic_load(&g_touch_calls) == 1, "unaligned by-hand read (word=%#x)", word);
    uint64_t v64 = 0x1122334455667788ull;
    CHECK(memTryScalarUnaligned(m, base_va + 0x5c, 8, MEM_W, store_u64_any, &v64) && atomic_load(&g_touch_calls) == 2 &&
          memTryScalarUnaligned(m, base_va + 0x5c, 4, MEM_R, load_u32_any, &word) && word == 0x55667788u,
          "unaligned by-hand write lands in the page");
    atomic_store(&g_touch_calls, 0);
    CHECK(!memTryScalarUnaligned(m, base_va + MEM_UNIT - 4, 8, MEM_W, store_u64_any, &v64) &&
          !memTryScalarUnaligned(m, base_va + 16384 - 2, 4, MEM_R, load_u32_any, &word) &&
          !memTryScalar(m, base_va + 6, 4, MEM_R, load_word, &word) &&
          atomic_load(&g_touch_calls) == 0, "unit-crossing / aligned-only refusals ask nothing");
    touch_result = 1;
    const MemCounts c0 = memCount(m);
    atomic_store(&g_touch_calls, 0);
    MemVerdict mv = memFaultNoHand(m, base_va + 8, 4);
    CHECK(mv.what == MEM_FAULT_RETRY && mv.hand == NULL, "T13 no-hand verdict=%d", (int)mv.what);
    CHECK(atomic_load(&g_touch_calls) == 1 && atomic_load(&g_touch_last_page) == p_x && atomic_load(&g_touch_last_part) == 0 &&
          atomic_load(&g_touch_last_access) == MEM_W, "T13 touch calls=%u part=%u access=%u (want one write ask of part 0)",
          atomic_load(&g_touch_calls), atomic_load(&g_touch_last_part), atomic_load(&g_touch_last_access));
    *(volatile uint32_t *)(base_va + 8) = 0x600DF00Du; // the retry: a direct store, no fault
    CHECK(*(volatile uint32_t *)(base_va + 8) == 0x600DF00Du, "T13 direct store after the grant");
    CHECK(!memTrySameStore8(m, base_va + 8, 0x0d), "unmarked byte uses original path");
    // control: the same ask through memFault answers BY_HAND (what an undecoded instruction cannot use)
    mv = memFault(m, base_va + 16384, 4, MEM_W);
    CHECK(mv.what == MEM_FAULT_BY_HAND && mv.hand != NULL, "T13 control: memFault verdict=%d", (int)mv.what);
    memFaultDone(m, base_va + 16384, 4);
    // a guest read-only unit (part 2, marked no-access): asked for a read, granted, RETRY, no title
    uint32_t old_r = 0;
    CHECK(memProtect(m, base_va + 2 * 16384, 16384, MEM_R, &old_r) == MEM_OK, "T13 protect part 2 R");
    CHECK(memMark(m, &p_x, 1, 0x4, 0) == MEM_OK, "T13 mark part 2 none");
    atomic_store(&g_touch_calls, 0);
    mv = memFaultNoHand(m, base_va + 2 * 16384, 4);
    CHECK(mv.what == MEM_FAULT_RETRY && atomic_load(&g_touch_calls) == 1 && atomic_load(&g_touch_last_part) == 2 &&
          atomic_load(&g_touch_last_access) == MEM_R, "T13 read-only unit: verdict=%d calls=%u access=%u", (int)mv.what,
          atomic_load(&g_touch_calls), atomic_load(&g_touch_last_access));
    (void)*(volatile uint32_t *)(base_va + 2 * 16384); // the retry: a direct load, no fault
    const MemCounts c1 = memCount(m);
    CHECK(c1.no_hand == c0.no_hand + 2 && c1.no_hand_refused == c0.no_hand_refused, "T13 counted no_hand %llu -> %llu",
          (unsigned long long)c0.no_hand, (unsigned long long)c1.no_hand);
    CHECK(memMark(m, &p_x, 1, 0xF, MEM_R | MEM_W) == MEM_OK, "T13 clear marks");
    CHECK(memProtect(m, base_va + 2 * 16384, 16384, MEM_R | MEM_W, &old_r) == MEM_OK, "T13 protect back");
    CHECK(memMap(m, base_va, NULL, 1, 0) == MEM_OK, "T13 cpu unmap");
  }
  printf("  PASS Test 13: memFaultNoHand grants (write, or read on a read-only unit) and retries, never by hand\n");

  CHECK(memRelease(m, base_va, (uint64_t)NVA * MEM_PAGE) == MEM_OK, "release");
  CHECK(memFree(m, p0, 16) == MEM_OK, "free pages");
  memDestroy(m);
}

// Test 8: 8-thread concurrency stress test (safe under TSan)
enum { S_SLOTS = 24, S_PAGES = 48 };
typedef struct {
  Mem *mem;
  uint64_t base_va;
  uint32_t first_page;
  _Atomic int stop;
  _Atomic int submit_done;
  _Atomic uint64_t submitted_tk;
  _Atomic uint64_t ended_tk;
  _Atomic uint64_t ops_map, ops_gpu, ops_cpu, ops_host, ops_mark, ops_free;
  pthread_mutex_t pool_mu;
  uint32_t page_pool[S_PAGES];
} Stress;

static void *s_worker_map(void *arg) {
  Stress *s = (Stress *)arg;
  uint64_t rng = 0x1111ull ^ (uint64_t)(uintptr_t)pthread_self();
  while (!atomic_load_explicit(&s->stop, memory_order_acquire)) {
    uint32_t k = (uint32_t)(xorshift64(&rng) % 4) + 1;
    uint64_t vas[4];
    uint32_t pgs[4];
    pthread_mutex_lock(&s->pool_mu);
    for (uint32_t i = 0; i < k; i++) {
      uint32_t sl = (uint32_t)(xorshift64(&rng) % S_SLOTS);
      vas[i] = s->base_va + (uint64_t)sl * MEM_PAGE;
      uint32_t op = (uint32_t)(xorshift64(&rng) % 5);
      if (op == 0) {
        pgs[i] = MEM_NONE;
      } else {
        // Pick a live page from the first half (never freed by s_worker_free)
        uint32_t pi = (uint32_t)(xorshift64(&rng) % (S_PAGES / 2));
        pgs[i] = s->page_pool[pi];
      }
    }
    pthread_mutex_unlock(&s->pool_mu);
    if (k == 1 && (xorshift64(&rng) & 1)) {
      (void)memMap(s->mem, vas[0], pgs[0] == MEM_NONE ? NULL : &pgs[0], 1, MEM_R | MEM_W | MEM_GPU_RW);
    } else {
      (void)memScatter(s->mem, vas, pgs, k, MEM_R | MEM_W | MEM_GPU_RW);
    }
    atomic_fetch_add_explicit(&s->ops_map, 1, memory_order_relaxed);
  }
  return NULL;
}

static void *s_worker_gpu_submit(void *arg) {
  Stress *s = (Stress *)arg;
  uint64_t rng = 0x2222ull;
  uint64_t next_tk = 1;
  while (!atomic_load_explicit(&s->stop, memory_order_acquire)) {
    // At most 16 tickets in flight, as exec has
    while (!atomic_load_explicit(&s->stop, memory_order_acquire) &&
           next_tk - atomic_load_explicit(&s->ended_tk, memory_order_acquire) > 16) {
      usleep(50);
    }
    uint32_t sl = (uint32_t)(xorshift64(&rng) % S_SLOTS);
    uint64_t va = s->base_va + (uint64_t)sl * MEM_PAGE;
    uint32_t pg = (xorshift64(&rng) % 4 == 0) ? MEM_NONE : s->page_pool[xorshift64(&rng) % (S_PAGES / 2)];
    if (memGpuMap(s->mem, va, pg == MEM_NONE ? NULL : &pg, 1, next_tk) == MEM_OK) {
      int barrier = 0;
      if (memGpuSubmit(s->mem, NULL, next_tk, &barrier) == MEM_OK) {
        atomic_store_explicit(&s->submitted_tk, next_tk, memory_order_release);
        next_tk++;
      }
    }
    atomic_fetch_add_explicit(&s->ops_gpu, 1, memory_order_relaxed);
  }
  // Unmap all GPU slots before finishing
  uint32_t nones[S_SLOTS];
  for (uint32_t i = 0; i < S_SLOTS; i++) nones[i] = MEM_NONE;
  if (memGpuMap(s->mem, s->base_va, nones, S_SLOTS, next_tk) == MEM_OK) {
    int barrier = 0;
    if (memGpuSubmit(s->mem, NULL, next_tk, &barrier) == MEM_OK) {
      atomic_store_explicit(&s->submitted_tk, next_tk, memory_order_release);
      next_tk++;
    }
  }
  atomic_store_explicit(&s->submit_done, 1, memory_order_release);
  return NULL;
}

// Separate GPU completion thread (models Metal's async completion handler thread)
static void *s_worker_gpu_end(void *arg) {
  Stress *s = (Stress *)arg;
  uint64_t end_tk = 1;
  for (;;) {
    uint64_t sub = atomic_load_explicit(&s->submitted_tk, memory_order_acquire);
    if (end_tk <= sub) {
      if (!atomic_load_explicit(&s->stop, memory_order_acquire)) usleep(80); // keep tickets briefly in flight so reached() triggers.
      memGpuEnded(s->mem, end_tk, 0);
      atomic_store_explicit(&s->ended_tk, end_tk, memory_order_release);
      end_tk++;
    } else if (atomic_load_explicit(&s->submit_done, memory_order_acquire)) {
      break;
    } else {
      usleep(50);
    }
  }
  return NULL;
}

static void *s_worker_cpu(void *arg) {
  Stress *s = (Stress *)arg;
  uint64_t rng = 0x3333ull ^ (uint64_t)(uintptr_t)pthread_self();
  while (!atomic_load_explicit(&s->stop, memory_order_acquire)) {
    uint32_t sl = (uint32_t)(xorshift64(&rng) % S_SLOTS);
    // The host worker copies words in the first unit. A hand and an
    // open host bracket pin mappings, but neither owns the payload.
    // Keep exercising the same pages without racing non-atomic memcpy.
    uint32_t off = MEM_UNIT + (uint32_t)(xorshift64(&rng) % ((MEM_PAGE - MEM_UNIT) / 4)) * 4u;
    uint64_t va = s->base_va + (uint64_t)sl * MEM_PAGE + off;
    uint32_t acc = (xorshift64(&rng) & 1) ? MEM_W : MEM_R;
    MemVerdict mv = memFault(s->mem, va, 4, acc);
    if (mv.what == MEM_FAULT_BY_HAND) {
      if (acc == MEM_W) __atomic_store_n((uint32_t *)mv.hand, (uint32_t)rng, __ATOMIC_RELAXED);
      else (void)__atomic_load_n((uint32_t *)mv.hand, __ATOMIC_RELAXED);
      memFaultDone(s->mem, va, 4);
    }
    MemInfo mi;
    memQuery(s->mem, va, &mi);
    atomic_fetch_add_explicit(&s->ops_cpu, 1, memory_order_relaxed);
  }
  return NULL;
}

static void *s_worker_host(void *arg) {
  Stress *s = (Stress *)arg;
  uint64_t rng = 0x4444ull ^ (uint64_t)(uintptr_t)pthread_self();
  uint32_t tmp = 0; uint64_t bad = 0;
  while (!atomic_load_explicit(&s->stop, memory_order_acquire)) {
    uint32_t sl = (uint32_t)(xorshift64(&rng) % (S_SLOTS - 1));
    uint64_t va = s->base_va + (uint64_t)sl * MEM_PAGE + ((xorshift64(&rng) % 1024) * 4u);
    uint32_t op = (uint32_t)(xorshift64(&rng) % 5);
    if (op == 0) {
      (void)memHostRead(s->mem, va, &tmp, 4, &bad);
    } else if (op == 1) {
      tmp = (uint32_t)rng;
      (void)memHostWrite(s->mem, va, &tmp, 4, &bad);
    } else if (op == 2) {
      void *p = memHostBegin(s->mem, va, 64, MEM_R, &bad);
      if (p) { memcpy(&tmp, p, 4); memHostEnd(s->mem, va, 64); }
    } else if (op == 3) {
      void *p = NULL; MemErr why = MEM_OK;
      MemPin *pin = memPinCreate(s->mem, s->base_va + (uint64_t)sl * MEM_PAGE, 2 * MEM_PAGE, MEM_R, &p, &why);
      if (pin) memPinRelease(s->mem, pin);
    } else {
      (void)memProtect(s->mem, s->base_va + (uint64_t)sl * MEM_PAGE, MEM_PAGE,
                       (xorshift64(&rng) & 1) ? (MEM_R | MEM_W) : MEM_R, NULL);
    }
    atomic_fetch_add_explicit(&s->ops_host, 1, memory_order_relaxed);
  }
  return NULL;
}

static void *s_worker_mark(void *arg) {
  Stress *s = (Stress *)arg;
  uint64_t rng = 0x5555ull;
  while (!atomic_load_explicit(&s->stop, memory_order_acquire)) {
    uint32_t pg = s->page_pool[xorshift64(&rng) % (S_PAGES / 2)];
    uint32_t parts = (uint32_t)((xorshift64(&rng) % 15) + 1);
    uint32_t r = (xorshift64(&rng) % 3);
    uint32_t rights = r == 0 ? 0 : (r == 1 ? MEM_R : (MEM_R | MEM_W));
    (void)memMark(s->mem, &pg, 1, parts, rights);
    atomic_fetch_add_explicit(&s->ops_mark, 1, memory_order_relaxed);
  }
  return NULL;
}

static void *s_worker_free(void *arg) {
  Stress *s = (Stress *)arg;
  uint64_t rng = 0x6666ull;
  // Allocate ephemeral pages, map onto last 4 slots, replace, and immediately memFree.
  while (!atomic_load_explicit(&s->stop, memory_order_acquire)) {
    uint32_t p_ephem = 0;
    if (memPages(s->mem, 1, 1, &p_ephem) != MEM_OK) { usleep(50); continue; }
    uint32_t sl = S_SLOTS - 4 + (uint32_t)(xorshift64(&rng) % 4);
    uint64_t va = s->base_va + (uint64_t)sl * MEM_PAGE;
    (void)memMap(s->mem, va, &p_ephem, 1, MEM_R | MEM_W | MEM_GPU_RW);
    uint32_t rep = s->page_pool[xorshift64(&rng) % (S_PAGES / 2)];
    (void)memMap(s->mem, va, &rep, 1, MEM_R | MEM_W | MEM_GPU_RW);
    for (int tries = 0; tries < 50; tries++) {
      MemErr fe = memFree(s->mem, p_ephem, 1);
      if (fe == MEM_OK) break;
      (void)memMap(s->mem, va, NULL, 1, 0);
      usleep(100);
    }
    atomic_fetch_add_explicit(&s->ops_free, 1, memory_order_relaxed);
  }
  return NULL;
}

static void run_stress_test(id<MTLDevice> dev) {
  MemErr merr = MEM_OK;
  Mem *m = memCreate((__bridge void *)dev, &merr);
  CHECK(m && merr == MEM_OK, "stress memCreate");
  memSetTouch(m, test_touch_cb, NULL);

  Stress s;
  memset(&s, 0, sizeof s);
  s.mem = m;
  pthread_mutex_init(&s.pool_mu, NULL);
  CHECK(memReserve(m, 0, (uint64_t)S_SLOTS * MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &s.base_va) == MEM_OK, "stress reserve");
  CHECK(memPages(m, S_PAGES / 2, 1, &s.first_page) == MEM_OK, "stress pages");
  for (uint32_t i = 0; i < S_PAGES / 2; i++) s.page_pool[i] = s.first_page + i;

  pthread_t th[9];
  pthread_create(&th[0], NULL, s_worker_map, &s);
  pthread_create(&th[1], NULL, s_worker_map, &s);
  pthread_create(&th[2], NULL, s_worker_gpu_submit, &s);
  pthread_create(&th[3], NULL, s_worker_gpu_end, &s);
  pthread_create(&th[4], NULL, s_worker_cpu, &s);
  pthread_create(&th[5], NULL, s_worker_cpu, &s);
  pthread_create(&th[6], NULL, s_worker_host, &s);
  pthread_create(&th[7], NULL, s_worker_mark, &s);
  pthread_create(&th[8], NULL, s_worker_free, &s);

  usleep(1200000);
  atomic_store_explicit(&s.stop, 1, memory_order_release);
  for (int i = 0; i < 9; i++) pthread_join(th[i], NULL);

  printf("  PASS Test 12: 9-thread stress x 1.2s (map=%llu gpu=%llu cpu=%llu host=%llu mark=%llu free=%llu waits=%llu)\n",
         (unsigned long long)atomic_load(&s.ops_map),
         (unsigned long long)atomic_load(&s.ops_gpu),
         (unsigned long long)atomic_load(&s.ops_cpu),
         (unsigned long long)atomic_load(&s.ops_host),
         (unsigned long long)atomic_load(&s.ops_mark),
         (unsigned long long)atomic_load(&s.ops_free),
         (unsigned long long)memCount(m).waits);

  CHECK(memRelease(m, s.base_va, (uint64_t)S_SLOTS * MEM_PAGE) == MEM_OK, "stress release");
  CHECK(memFree(m, s.first_page, S_PAGES / 2) == MEM_OK, "stress free");
  pthread_mutex_destroy(&s.pool_mu);
  memDestroy(m);
}

static _Atomic uint32_t g_watch_calls = 0;
static _Atomic uint32_t g_watch_last_parts = 0;
static _Atomic uint64_t g_watch_last_va = 0;
static void test_watch_cb(void *ctx, uint64_t va, uint32_t bytes, uint32_t parts, uint32_t access, uint32_t src) {
  (void)ctx; (void)bytes; (void)access; (void)src;
  atomic_fetch_add(&g_watch_calls, 1);
  atomic_store(&g_watch_last_parts, parts);
  atomic_store(&g_watch_last_va, va);
}

// Deterministic tests for immediate CPU alias remap (XNATIVE_MEM_DEFER_REMAP=0 default)
static void run_immediate_remap_tests(id<MTLDevice> dev) {
  MemErr merr = MEM_OK;
  Mem *m = memCreate((__bridge void *)dev, &merr);
  CHECK(m && merr == MEM_OK, "imm memCreate err=%d", (int)merr);
  memSetTouch(m, test_touch_cb, NULL);
  memWatchEnable(m, test_watch_cb, NULL);

  const uint32_t NVA = 16;
  uint64_t base_va = 0;
  CHECK(memReserve(m, 0, (uint64_t)NVA * MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &base_va) == MEM_OK, "imm memReserve");

  uint32_t p0 = 0;
  CHECK(memPages(m, 8, 1, &p0) == MEM_OK, "imm memPages");
  uint32_t p_old = p0 + 0, p_new = p0 + 1, p_alt = p0 + 2;

  uint32_t init_pgs[3] = {p_old, p_new, p_alt};
  CHECK(memMap(m, base_va, init_pgs, 3, MEM_R | MEM_W | MEM_GPU_RW) == MEM_OK, "imm init map");
  for (uint32_t i = 0; i < 3; i++) {
    *(volatile uint32_t *)(base_va + (uint64_t)i * MEM_PAGE) = 0xB0000000u + i * 0x1111u;
  }
  CHECK(memMap(m, base_va, NULL, 3, 0) == MEM_OK, "imm init unmap");

  uint64_t tk = 0;
  int barrier = 0;

  // Replaced at once while a GPU ticket holds p_old and another p_new -> no wait, mapped directly.
  {
    CHECK(memMap(m, base_va, &p_old, 1, MEM_R | MEM_W | MEM_GPU_RW) == MEM_OK, "I1 map p_old");
    CHECK(memGpuMap(m, base_va, &p_old, 1, ++tk) == MEM_OK, "I1 gpu map p_old");
    CHECK(memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "I1 submit 1");
    uint64_t tk1 = tk;

    CHECK(memGpuMap(m, base_va, &p_new, 1, ++tk) == MEM_OK, "I1 gpu map p_new");
    CHECK(memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "I1 submit 2");
    uint64_t tk2 = tk;

    uint64_t wb = memCount(m).waits;
    CHECK(memMap(m, base_va, &p_new, 1, MEM_R | MEM_W | MEM_GPU_RW) == MEM_OK, "I1 immediate cpu replace");
    CHECK(memCount(m).waits == wb, "I1 replace must not settle");
    CHECK(memPageAt(m, base_va) == p_new, "I1 memPageAt");
    // Direct native load/store hits p_new immediately without waiting for tk1/tk2.
    CHECK(*(volatile uint32_t *)base_va == 0xB0001111u, "I1 direct read p_new");
    *(volatile uint32_t *)base_va = 0xDEADBEEFu;
    CHECK(*(const uint32_t *)memPageBytes(m, p_new) == 0xDEADBEEFu, "I1 p_new updated");
    CHECK(*(const uint32_t *)memPageBytes(m, p_old) == 0xB0000000u, "I1 p_old untouched");

    // Re-replace to p_alt and back to p_old while tk1/tk2 still live.
    CHECK(memMap(m, base_va, &p_alt, 1, MEM_R | MEM_W | MEM_GPU_RW) == MEM_OK, "I1 replace p_alt");
    CHECK(*(volatile uint32_t *)base_va == 0xB0002222u, "I1 direct read p_alt");
    CHECK(memMap(m, base_va, &p_old, 1, MEM_R | MEM_W | MEM_GPU_RW) == MEM_OK, "I1 rollback p_old");
    CHECK(*(volatile uint32_t *)base_va == 0xB0000000u, "I1 direct read rollback p_old");
    CHECK(memCount(m).waits == wb, "I1 still zero waits");

    memGpuEnded(m, tk1, 0);
    memGpuEnded(m, tk2, 0);
    CHECK(memGpuMap(m, base_va, NULL, 1, ++tk) == MEM_OK, "I1 gpu unmap");
    CHECK(memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "I1 submit unmap");
    memGpuEnded(m, tk, 0);
    CHECK(memMap(m, base_va, NULL, 1, 0) == MEM_OK, "I1 cpu unmap");
  }
  printf("  PASS Imm-1: Immediate remap with in-flight GPU tickets + zero waits + rollback\n");

  // 16 KiB parts that are marked (memMark) or watched (memWatchArm) survive a remap at once.
  {
    CHECK(memMap(m, base_va, &p_old, 1, MEM_R | MEM_W | MEM_GPU_RW) == MEM_OK, "I2 map p_old");
    CHECK(memGpuMap(m, base_va, &p_old, 1, ++tk) == MEM_OK, "I2 gpu map p_old");
    CHECK(memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "I2 submit p_old");
    uint64_t tk1 = tk;

    // Mark p_new subpages 0..3 as R-only before immediately remapping base_va -> p_new while tk1 is live
    CHECK(memMark(m, &p_new, 1, 0xF, MEM_R) == MEM_OK, "I2 mark p_new R-only");
    uint64_t wb = memCount(m).waits;
    CHECK(memMap(m, base_va, &p_new, 1, MEM_R | MEM_W | MEM_GPU_RW) == MEM_OK, "I2 imm replace marked p_new");
    CHECK(memCount(m).waits == wb, "I2 marked replace zero waits");

    // Read part 0 works directly; write fault on part 0 must invoke touch(p_new, part=0) and preserve part 1.
    CHECK(*(volatile uint32_t *)base_va == 0xDEADBEEFu, "I2 direct read marked part 0");
    CHECK(!memTrySameStore8(m, base_va, 0xef), "watch enabled, no byte-store shortcut");
    atomic_store(&g_touch_calls, 0);
    MemVerdict mv = memFault(m, base_va, 4, MEM_W);
    CHECK((mv.what == MEM_FAULT_RETRY || mv.what == MEM_FAULT_BY_HAND), "I2 fault part 0 verdict=%d", (int)mv.what);
    CHECK(atomic_load(&g_touch_calls) == 1 && atomic_load(&g_touch_last_page) == p_new && atomic_load(&g_touch_last_part) == 0,
          "I2 touch part 0 calls=%u page=%u part=%u", atomic_load(&g_touch_calls), atomic_load(&g_touch_last_page), atomic_load(&g_touch_last_part));
    if (mv.what == MEM_FAULT_BY_HAND) {
      *(uint32_t *)mv.hand = 0x55667788u;
      memFaultDone(m, base_va, 4);
    } else {
      *(volatile uint32_t *)base_va = 0x55667788u;
    }
    CHECK(*(volatile uint32_t *)base_va == 0x55667788u, "I2 verify write part 0");
    atomic_store(&g_touch_calls, 0);
    mv = memFault(m, base_va + 16384, 4, MEM_W);
    CHECK(atomic_load(&g_touch_calls) == 1 && atomic_load(&g_touch_last_part) == 1, "I2 part 1 still marked");
    if (mv.what == MEM_FAULT_BY_HAND) memFaultDone(m, base_va + 16384, 4);
    CHECK(memMark(m, &p_new, 1, 0xF, MEM_R | MEM_W) == MEM_OK, "I2 clear mark");

    // Watch subpage 2 of p_alt, then immediately remap base_va -> p_alt while tk1 still live -> watch must fire.
    CHECK(memMap(m, base_va, &p_alt, 1, MEM_R | MEM_W | MEM_GPU_RW) == MEM_OK, "I2 map p_alt");
    uint32_t armed = memWatchArm(m, base_va + 32768, 16384);
    CHECK(armed == 1u, "I2 arm watch part 2 got=%u", armed);
    // Remap base_va -> p_old -> p_alt while GPU ticket live; watch bit on physical page p_alt must stay armed.
    CHECK(memMap(m, base_va, &p_old, 1, MEM_R | MEM_W | MEM_GPU_RW) == MEM_OK, "I2 remap away from p_alt");
    CHECK(memMap(m, base_va, &p_alt, 1, MEM_R | MEM_W | MEM_GPU_RW) == MEM_OK, "I2 remap back to watched p_alt");
    atomic_store(&g_watch_calls, 0);
    mv = memFault(m, base_va + 32768, 4, MEM_R);
    CHECK(mv.what == MEM_FAULT_RETRY || mv.what == MEM_FAULT_BY_HAND, "I2 watch fault verdict=%d", (int)mv.what);
    CHECK(atomic_load(&g_watch_calls) == 1 && atomic_load(&g_watch_last_parts) == 1u &&
          atomic_load(&g_watch_last_va) == base_va + 32768,
          "I2 watch callback fired calls=%u parts=%u va=0x%llx",
          atomic_load(&g_watch_calls), atomic_load(&g_watch_last_parts),
          (unsigned long long)atomic_load(&g_watch_last_va));
    if (mv.what == MEM_FAULT_BY_HAND) memFaultDone(m, base_va + 32768, 4);

    memGpuEnded(m, tk1, 0);
    CHECK(memGpuMap(m, base_va, NULL, 1, ++tk) == MEM_OK, "I2 gpu unmap");
    CHECK(memGpuSubmit(m, NULL, tk, &barrier) == MEM_OK, "I2 submit unmap");
    memGpuEnded(m, tk, 0);
    CHECK(memMap(m, base_va, NULL, 1, 0) == MEM_OK, "I2 cpu unmap");
  }
  printf("  PASS Imm-2: Marked & Watched 16 KiB subpages preserved across immediate remap\n");

  CHECK(memRelease(m, base_va, (uint64_t)NVA * MEM_PAGE) == MEM_OK, "imm release");
  CHECK(memFree(m, p0, 8) == MEM_OK, "imm free");
  memDestroy(m);
}

int main(void) {
  @autoreleasepool {
    const char *env = getenv("XNATIVE_MEM_DEFER_REMAP");
    int imm_only = (env && env[0] && atoi(env) == 0);
    if (!env || !env[0]) setenv("XNATIVE_MEM_DEFER_REMAP", "1", 1);
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    CHECK(dev != nil, "no Metal device");
    if (imm_only) run_immediate_remap_tests(dev);
    else run_deterministic_tests(dev);
    run_stress_test(dev);
    printf("ALL test_mem_defer_show (%s) PASSED\n", imm_only ? "immediate-remap" : "defer");
  }
  return 0;
}
