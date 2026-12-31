// xn_road_form.inc: the menu's row "Smooth road near cars" (SMOOTH_ROAD) without a shader pack. Our translator makes the program (road2.c, SHADER_FORM_ROAD) beside the game's own, roadLater in gfx_pso.c.
// With a pack it is a copy from a folder instead (xn_shader_alt.inc). The form reads the same table of arguments as the general form, so it runs with that one's bindings, never with those of the version with fixed formats.
// Nothing is made before the row is 1; then the first dispatch starts the job on a thread nobody waits for, and the usual program runs until it is done. Included once by exec_metal.m, after xn_shader_alt.inc.
typedef struct { void (*run)(void *); void *arg; } RoadJob;
static _Atomic uint64_t g_road_ran, g_road_late;
// For a pipeline that exists: what makes its form. 0: it has one already, or the pipeline is gone, and `arg` stays the caller's.
int execRoadLater(ExecHandle h, void (*run)(void *), void *arg) {
  ExecObject *const o = execObject(h);
  if (!o || !o->object || atomic_load(&o->road_form)) return 0;
  RoadJob *const j = malloc(sizeof *j), *none = NULL;
  if (!j) return 0;
  *j = (RoadJob){run, arg};
  if (atomic_compare_exchange_strong(&o->road_job, (void **)&none, j)) return 1;
  free(j);
  return 0;
}
int execRoadForm(Exec *e, ExecHandle h, const void *lib, size_t bytes, const uint32_t group[3], uint32_t simd, char why[160]) { @autoreleasepool {
  ExecMetal *const d = of(e);
  CacheDesc c = {0}; CacheOutcome co = CACHE_OUTCOME_FAIL;
  c.kind = CACHE_COMPUTE; c.compute = (CacheStage){lib, bytes, NULL};
  for (int k = 0; k < 3; k++) c.group[k] = group[k];
  why[0] = 0;
  xnProfSetSpecCompile(1);   // nobody waits for it: neither does the flush at the end of the game
  void *const p = cachePipelineEx(d->cache, &c, &co, why);
  xnProfSetSpecCompile(0);
  id<MTLComputePipelineState> const s = (__bridge id<MTLComputePipelineState>)p;
  if (!p) return 0;
  if ((uint64_t)group[0] * group[1] * group[2] > s.maxTotalThreadsPerThreadgroup || (simd && s.threadExecutionWidth != simd)) { snprintf(why, 160, "group or SIMD width does not fit"); return 0; }
  ExecObject *const o = execObject(h);   // handles are never given twice
  if (!o || memcmp(o->group, group, sizeof o->group)) { snprintf(why, 160, "the pipeline is gone, or has other groups"); return 0; }
  resident_ensure(d, (id<MTLAllocation>)s, XN_LEDGER_PIPELINE);
  void *none = NULL, *const kept = (void *)CFRetain(p);
  if (!atomic_compare_exchange_strong_explicit(&o->road_form, &none, kept, memory_order_release, memory_order_relaxed)) CFRelease(kept);
  return 1;
} }
// Only while the row is 1: the form of `o`, or NULL while there is none.
static __attribute__((noinline)) void *road_form(const ExecObject *o) {
  void *const p = atomic_load_explicit(&((ExecObject *)o)->road_form, memory_order_acquire);
  if (p || !atomic_load_explicit(&((ExecObject *)o)->road_job, memory_order_relaxed)) return p;
  static dispatch_queue_t q; static dispatch_once_t once;
  dispatch_once(&once, ^{ q = dispatch_queue_create("xnative.road-form", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0)); });
  RoadJob *const j = atomic_exchange(&((ExecObject *)o)->road_job, NULL);
  if (j) { dispatch_async_f(q, j->arg, j->run); free(j); }
  return NULL;
}
static void road_summary(void) {
  const unsigned long long ran = atomic_load(&g_road_ran), late = atomic_load(&g_road_late);
  if (ran || late) fprintf(stderr, "[SMOOTH_ROAD] our own program: dispatches %llu, with other arguments and so with the usual one %llu\n", ran, late);
}
