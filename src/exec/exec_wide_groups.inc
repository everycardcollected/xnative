// The selected handle already passed all format and binding checks. Its two
// slots follow the usual pipeline and its optional form with facts.
typedef struct WideForms { WideSlot slot[2]; XnWideRow *row; } WideForms;
static _Atomic uint64_t g_wide_builds[XN_WIDE_REASONS];
static XnWideStats g_wide_stats;

// Whether this pipeline was given room for large forms (the list, or everything with XNATIVE_WIDE_GROUPS=2).
int execWideWants(ExecHandle h) {
  const ExecObject *o = execObject(h);
  return o && o->wide_forms != NULL;
}

// Called on the background queue. Never require a full final group.
void execWideBuild(Exec *e, ExecHandle h, unsigned second, unsigned g,
                   XnWideReason reason, const void *lib, size_t size) { @autoreleasepool {
  ExecMetal *const d = of(e);
  void *pipe = NULL;
  if (!reason) {
    CacheDesc desc = {.kind = CACHE_COMPUTE, .compute = {lib, size, NULL},
                      .group = {XN_WIDE_THREADS, 1, 1}, .non_uniform = 1};
    char why[160] = "";
    pipe = cachePipelineEx(d->cache, &desc, NULL, why);
    id<MTLComputePipelineState> const state = (__bridge id<MTLComputePipelineState>)pipe;
    if (!pipe || state.threadExecutionWidth != 32 || state.maxTotalThreadsPerThreadgroup < XN_WIDE_THREADS ||
        state.staticThreadgroupMemoryLength) reason = XN_WIDE_PIPELINE;
    else resident_ensure(d, (id<MTLAllocation>)state, XN_LEDGER_PIPELINE);
  }
  // A specialized handle can have been retired while the compiler ran.
  // The same lock protects detachment in t_drop_body.
  [d->lock lock];
  ExecObject *const o = execObject(h);
  if (o && o->kind == EXEC_PIPE_COMPUTE && o->wide_forms) {
    WideSlot *const slot = &o->wide_forms->slot[second];
    if (!reason && (o->group[0] != g || o->group[1] != 1 || o->group[2] != 1 ||
                    o->wave_split > 1 || !g || g % 32 || g >= XN_WIDE_THREADS)) reason = XN_WIDE_SHAPE;
    if (!atomic_load(&slot->result)) {
      if (!reason) slot->pipe = (void *)CFRetain(pipe);
      slot->picture = atomic_load_explicit(&g_wide_picture, memory_order_acquire);
      atomic_store_explicit(&slot->result, 1 + reason, memory_order_release);
      atomic_fetch_add_explicit(&g_wide_builds[reason], 1, memory_order_relaxed);
    }
  }
  [d->lock unlock];
} }

static void wide_free(WideForms *forms) {
  if (!forms) return;
  for (int i = 0; i < 2; i++) if (forms->slot[i].pipe) CFRelease(forms->slot[i].pipe);
  free(forms);
}

static XnWideDispatch wide_pick(const ExecObject *o, void *selected, uint32_t nx,
                                uint32_t *threads, void **wide) {
  if (!o->wide_forms) return XN_WIDE_UNAVAILABLE;
  const int second = xnWideSlot(selected, o->object, atomic_load_explicit(&o->second_form, memory_order_acquire));
  if (second < 0) return XN_WIDE_ALTERNATE;
  return xnWideTry(&o->wide_forms->slot[second], g_ready_pic,
                   __atomic_load_n(&g_xn_ready_at_frame, __ATOMIC_RELAXED),
                   nx, o->group[0], threads, wide);
}

static void wide_summary(void) {
  // Both draining and destroying the executor can ask for the exit report.
  static _Atomic int reported;
  if (!g_xn_wide_start || atomic_exchange(&reported, 1)) return;
  const XnWideStats *s = &g_wide_stats;
  const uint64_t pictures = xnWidePictures(s);
  const double per = pictures ? 1.0 / pictures : 0;
  char line[2048];
  int n = snprintf(line, sizeof line, "[WIDE_GROUPS] pipelines made %llu, refused by reason",
                   (unsigned long long)atomic_load(&g_wide_builds[XN_WIDE_OK]));
  for (unsigned i = 1; i < XN_WIDE_REASONS && n < (int)sizeof line - 80; i++)
    n += snprintf(line + n, sizeof line - n, ", %s %llu", xnWideName(i), (unsigned long long)atomic_load(&g_wide_builds[i]));
  fprintf(stderr, "%s | dispatches wide %llu, indirect %llu, too small %llu, late %llu, overflow %llu, partial %llu, lists %llu"
                  " | pictures %llu, choose and set %.3f ms total, %.3f us/picture, unrecorded jobs %llu\n", line,
          (unsigned long long)s->jobs[XN_WIDE_RUN], (unsigned long long)s->jobs[XN_WIDE_INDIRECT],
          (unsigned long long)s->jobs[XN_WIDE_SMALL], (unsigned long long)s->jobs[XN_WIDE_LATE],
          (unsigned long long)s->jobs[XN_WIDE_OVERFLOW], (unsigned long long)s->jobs[XN_WIDE_PARTIAL],
          (unsigned long long)s->jobs[XN_WIDE_LIST], (unsigned long long)pictures, s->ns * 1e-6,
          s->ns * 1e-3 * per, (unsigned long long)s->missed);
  const XnWideRow *top[XN_WIDE_TOP];
  const unsigned count = xnWideTop(s, top);
  if (count) fprintf(stderr, "[WIDE_SHADER] per picture, direct groups/jobs and indirect jobs, sorted by direct console groups\n");
  for (unsigned i = 0; i < count; i++) {
    const XnWideRow *r = top[i];
    const XnWideCount run = r->by[XN_WIDE_RUN], normal = xnWideNormal(r);
    n = snprintf(line, sizeof line, "[WIDE_SHADER] %016llx groups %.3f wide %.3f/%.3f normal %.3f/%.3f indirect %.3f",
                 (unsigned long long)r->shader, r->groups * per, run.groups * per, run.jobs * per,
                 normal.groups * per, normal.jobs * per, r->by[XN_WIDE_INDIRECT].jobs * per);
    for (unsigned k = 0; k < XN_WIDE_DISPATCHES && n < (int)sizeof line - 96; k++) {
      if (k == XN_WIDE_RUN || k == XN_WIDE_INDIRECT || !r->by[k].jobs) continue;
      n += snprintf(line + n, sizeof line - n, " | %s %.3f/%.3f", xnWideDispatchName((XnWideDispatch)k),
                    r->by[k].groups * per, r->by[k].jobs * per);
    }
    fprintf(stderr, "%s\n", line);
  }
}
