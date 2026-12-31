// A lazy texture gets its storage without the lock (materialize_lazy_ex), so the game can add a usage flag meanwhile,
// and one more while the storage is made anew for the first. The Metal texture must have them all: ensure_usage answers from
// ExecObject.usage and never looks at it again. Real Mem + Exec; nothing is drawn. The flags come from inside Metal's own call that makes
// the texture, on the same thread: the lock is open there, as it is for the game's threads.
// test_usage_loop_gpu_neg (usage_loop_mutant.py) looks only once and must fail. Needs XN_GPU_LEASE_HELD=1 (xn_lock.py gpu).
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <objc/runtime.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "mem.h"
#include "mem_limit.h"
#include "exec.h"
#include "exec_dev.h"

enum { WIDE = 236, HIGH = 148, READ = MTLTextureUsageShaderRead, WRITE = MTLTextureUsageShaderWrite, VIEWS = MTLTextureUsagePixelFormatView };
static Mem *M;
static Exec *E;
static _Atomic uint32_t faults;
static int bad;
static ExecHandle asked;                               // the texture of the case that runs, 0: none
static uint32_t add_at[2], calls;                      // the flag that comes while Metal makes it for the first and the second time
static void on_fault(void *c, const char *name, const char *detail) {
  (void)c;
  fprintf(stderr, "[exec-fault] %s: %s\n", name ? name : "?", detail ? detail : "");
  atomic_fetch_add(&faults, 1u);
}
static int limit_idle(uint64_t ns) { return execWaitIdleNoFault(E, ns) || execIsDead(E); }
#define DIE(...) do { fprintf(stderr, "setup: " __VA_ARGS__); fputc('\n', stderr); _exit(MEM_LIMIT_BROKEN); } while (0)
#define SAY(...) do { fprintf(stderr, "FAIL " __VA_ARGS__); fputc('\n', stderr); bad++; } while (0)

// Plain pointers: the one reference the caller gets passes through as it is.
static void watch_textures(id<MTLDevice> dev) {
  const SEL sel = @selector(newTextureWithDescriptor:);
  Method m = class_getInstanceMethod(object_getClass(dev), sel);
  if (!m) DIE("no method to watch");
  const IMP was = method_getImplementation(m);
  id with = ^void *(void *d, void *desc) {
    void *made = ((void *(*)(void *, SEL, void *))was)(d, sel, desc);
    MTLTextureDescriptor *t = (__bridge MTLTextureDescriptor *)desc;
    if (asked && t.width == WIDE && t.height == HIGH) {
      const uint32_t n = calls++;
      if (n < 2 && add_at[n] && !execTextureEnsureUsage(E, asked, add_at[n])) DIE("flag %u was refused", add_at[n]);
    }
    return made;
  };
  method_setImplementation(m, imp_implementationWithBlock(with));
}
static void one(const char *what, uint32_t first, uint32_t second, uint32_t want_calls) { @autoreleasepool {
  const ExecTextureDesc x = {.format = MTLPixelFormatRGBA8Unorm, .type = MTLTextureType2D, .usage = READ, .width = WIDE, .height = HIGH, .depth = 1, .levels = 1, .slices = 1, .samples = 1};
  const ExecHandle h = execTextureLazy(E, &x);
  if (!h || !execTextureIsLazy(h)) DIE("no lazy texture");
  add_at[0] = first; add_at[1] = second; calls = 0;
  asked = h;
  const int made = execTextureMaterialize(E, h);
  asked = 0;
  const ExecObject *o = execObject(h);
  if (!made || !o || !o->object || execTextureIsLazy(h)) DIE("%s: the texture got no storage", what);
  const uint32_t want = READ | first | second, has = (uint32_t)((__bridge id<MTLTexture>)o->object).usage;
  if (o->usage != want) SAY("%s: the engine notes usage %u, wanted %u", what, o->usage, want);
  if ((has & want) != want) SAY("%s: the Metal texture has usage %u, and flag %u is lost", what, has, want & ~has);
  if (calls != want_calls) SAY("%s: made %u times, wanted %u", what, calls, want_calls);
  execReleaseAfterQueued(E, h);
  execDrain(E);
} }
static int test_main(void) { @autoreleasepool {
  const char *lease = getenv("XN_GPU_LEASE_HELD");
  if (!lease || strcmp(lease, "1")) { fprintf(stderr, "needs XN_GPU_LEASE_HELD=1, through xn_lock.py gpu\n"); return 2; }
  alarm(60);
  id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
  if (!dev || ![dev supportsFamily:MTLGPUFamilyMetal4]) return 77;
  memLimitStart(dev, 1024);
  MemErr me = MEM_OK;
  ExecErr ee = EXEC_OK;
  if (!(M = memCreate((__bridge void *)dev, &me))) DIE("memCreate: %s", memText(me));
  memSetGpuFallback(M, 1);
  const ExecConfig c = {.queues = 2, .view_rows = 256, .sampler_rows = 8, .fault = on_fault};
  if (!(E = execCreate((__bridge void *)dev, M, &c, &ee))) DIE("execCreate: %d", ee);
  mem_limit_idle = limit_idle;
  watch_textures(dev);
  one("no flag comes", 0, 0, 1);
  one("one comes", WRITE, 0, 2);
  one("a second one comes while it is made anew", WRITE, VIEWS, 3);
  one("the same two, the other way round", VIEWS, WRITE, 3);
  mem_limit_idle = NULL;
  execDestroy(E);
  memDestroy(M);
  memLimitReport();
  const uint32_t f = atomic_load(&faults);
  printf("usage_loop_gpu: %d wrong, %u faults\n", bad, f);
  return bad || f;
} }
int main(void) { return memLimitRc(test_main()); }
