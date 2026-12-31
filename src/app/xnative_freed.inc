// The title's frees of ray structure memory, told to the engine (exec_rt_freed.h). Included once by xnative_pool.inc.
// Two places in the title's code:
// - +0xbfafb0, its free of structure memory: rcx is the address it got from its structure arena. Its garbage list calls it some frames after the last
// use. The structures it builds or compacts lie there, one an allocation.
// - the pager's batch (+0xf2c460, hooked by xnative_pool.inc): structures that come ready made with a streamed model lie in the pool, and end when
// the title unmaps their pages. An unmap that takes only the processor's side leaves the GPU's, so it does not count.
enum { FREED_FN = 0xbfafb0 };
static int g_freed_on;

// The block the structure arena lies in, 250 or 500 MiB by "Ray tracing detail". When its size changes, the title (+0x5b1a6e0) frees the old block
// while the arena still stands. The free above asks the arena first, the block's start lies inside it, so the arena takes the call and the heap never
// gets the block back; then the arena is destroyed. The heap has 2199 MiB: the third change finds no room and the game dies. So this one call, known
// by its return address, goes on to the heap's own free. The address alone would not do: the arena's first structure has the same one. The title has
// waited for all its pictures before (+0x2473560 calls +0x126880 first).
enum { RAY_BLOCK_CALL = 0x5b1a79d, RAY_BLOCK_BACK = 0x5b1a7a2, RAY_BLOCK_HEAP_FREE = 0x2472ef0, RAY_BLOCK_AT = 0x75a47e8, RAY_BLOCK_SIZE = 0xa943970 };
static bool g_ray_block_on;

static bool rt_ray_block(XnRuntime *rt, const uint64_t *g) {
  HostRt *h = m30GlueHostRt(rt->glue);
  uint64_t back = 0, at = 0, size = 0;
  if (!g_ray_block_on || hostRead(h, g[CPU_RSP], &back, 8) || back != rt->title_base + RAY_BLOCK_BACK) return false;
  if (hostRead(h, rt->title_base + RAY_BLOCK_AT, &at, 8) || at != g[CPU_RCX]) return false;
  (void)hostRead(h, rt->title_base + RAY_BLOCK_SIZE, &size, 8);
  rt_log("[RAY_BLOCK] f3d=%llu the old block for ray structures, %llu MiB at 0x%llx, goes back to the heap", (unsigned long long)xnProf3dFrame(),
         (unsigned long long)(size >> 20), (unsigned long long)at);
  return true;
}

static void dyn_bvh_free(cpu_ctx *ctx, void *user) {
  XnRuntime *rt = user;
  uint64_t *g = cpu_ctx_gpr(ctx);
  if (g[CPU_RCX] && rt->exec) execFreedRt(rt->exec, g[CPU_RCX], 0);
  // Either function starts with push rsi, which is done here.
  sx_resume_push(rt, g, (g[CPU_RCX] && rt_ray_block(rt, g) ? RAY_BLOCK_HEAP_FREE : FREED_FN) + 1, g[CPU_RSI]);
}

// Before the batch runs, so a page cannot be handed out again yet.
static void rt_freed_batch(XnRuntime *rt, HostRt *h, uint64_t begin, uint64_t end) {
  if (!g_freed_on || !rt->exec || end <= begin || end - begin > 4u << 20) return;
  const uint32_t n = (uint32_t)((end - begin) / 4);
  uint64_t a = 0, b = 0;
  uint32_t stack[256], *cmd = n <= 256 ? stack : malloc(4ull * n);
  if (cmd && !hostRead(h, begin, cmd, 4ull * n) && !hostRead(h, rt->title_base + STAY_VIEW_A, &a, 8) && !hostRead(h, rt->title_base + STAY_VIEW_B, &b, 8))
    for (uint32_t i = 0; i < n; i++) {
      const uint32_t kind = cmd[i] >> 29;
      if (kind < 3 || kind > 5 || !(xnStaySides(kind) & XN_STAY_B)) continue;
      const uint64_t at = (uint64_t)(cmd[i] >> 8 & 0x1fffff) * MEM_PAGE, bytes = (uint64_t)((cmd[i] & 0xff) + 1) * MEM_PAGE;
      if (a && xnStaySides(kind) & XN_STAY_A) execFreedRt(rt->exec, a + at, bytes);
      if (b && b != a) execFreedRt(rt->exec, b + at, bytes);
    }
  if (cmd != stack) free(cmd);
}

static void rt_freed_install(XnRuntime *rt) {
  if (xnHwRtMode() != XN_HW_RT_ONLY) return;
  static const struct { uint32_t rva; const char *b; uint32_t n; } sig[] = {
    {FREED_FN, "\x56\x48\x83\xec\x20\x48\x85\xc9\x74\x40\x48\x89\xce\x48\x8b\x0d\x44\x58\x82\x07\x48\x85\xc9\x74\x24\x48\x8b\x01\x48\x89\xf2\xff\x90\xc0\x00\x00\x00", 37},
  };
  for (size_t i = 0; i < sizeof sig / sizeof *sig; i++)
    if (!scale_signature(rt, sig[i].rva, sig[i].b, sig[i].n)) { rt_log("[FREED] signature mismatch at +0x%x, not installed", sig[i].rva); return; }
  if (cpu_aot_add_thunk2(rt->aot, rt->title_base + FREED_FN, dyn_bvh_free, rt) != CPU_OK) { rt_log("[FREED] the hook was refused, not installed"); return; }
  g_freed_on = 1;
  g_ray_block_on = scale_signature(rt, RAY_BLOCK_CALL, "\xe8\xfe\x07\x0e\xfb\xe9\x60\xff\xff\xff", 10) &&
                   scale_signature(rt, RAY_BLOCK_HEAP_FREE, "\x56\x48\x83\xec\x20\x48\x89\xce\x31\xc9\xb2\x02\xe8\xbf\x6a\xb5\x02\x48\x89\xc1\x48\x89\xf2\x48\x83\xc4\x20\x5e\xe9\x0f\x05\xc2\xfd", 33);
  rt_log("[RAY_BLOCK] %s", g_ray_block_on ? "on: the block for ray structures goes back to its heap when its size changes" : "signature mismatch, off");
  rt_log("[FREED] armed: the title's frees of ray structures%s, dropping on", g_pool.armed ? " and of streamed pages" : " (not of streamed pages: the pool is not hooked)");
}
