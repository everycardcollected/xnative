// Compute pipelines only. Each job owns its inputs. The normal pipeline can
// be bound, replaced or retired while the job is still on the queue.
extern uint32_t g_xn_wide_start __attribute__((weak_import));
extern uint32_t g_xn_wide_groups __attribute__((weak_import));
extern void execWideBuild(Exec *, ExecHandle, unsigned, unsigned, XnWideReason,
                          const void *, size_t) __attribute__((weak_import));

extern int execWideWants(ExecHandle) __attribute__((weak_import));

static int wideStarted(void) {
  // The processor-only backends have no Metal pipeline builder.
  return &g_xn_wide_start && g_xn_wide_start && &g_xn_wide_groups && execWideBuild && execWideWants;
}

typedef struct {
  GfxDevice *device;
  ExecHandle handle;
  unsigned second, has_proof;
  ShaderCompileOpts options;
  VariantProof proof;
  ShaderReflect reflect;
  uint64_t plan;
  uint32_t slots, abi;
  size_t length;
  uint8_t data[];   // binding slots, converter table, console code
} WideJob;

static dispatch_queue_t g_wide_queue;
static pthread_once_t g_wide_once = PTHREAD_ONCE_INIT;
static void wideQueue(void) {
  g_wide_queue = dispatch_queue_create("xnative.wide-groups",
    dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0));
}
static void wideDrained(void *unused) { (void)unused; }
void gfxWideStop(void) {
  if (!wideStarted()) return;
  pthread_once(&g_wide_once, wideQueue);
  dispatch_sync_f(g_wide_queue, NULL, wideDrained);
}

static int wideCanWork(GfxDevice *d) {
  while (!atomic_load_explicit(&d->pso_quiesced, memory_order_acquire)) {
    // Leave queued work for a later switch back on. Only this worker
    // sleeps. Shutdown sets pso_quiesced before draining the queue.
    if (!__atomic_load_n(&g_xn_wide_groups, __ATOMIC_RELAXED)) {
      usleep(10000);
      continue;
    }
    if (!atomic_load_explicit(&d->pso_waiters, memory_order_acquire)) return 1;
    usleep(1000);
  }
  return 0;
}

static XnWideReason wideTranslate(WideJob *j, ShaderOutput *out) {
  const size_t slots_bytes = (size_t)j->slots * sizeof(ExecBindSlot);
  const uint8_t *abi = j->data + slots_bytes, *code = abi + j->abi;
  if (xnBoomKind(gfxHash(code, j->length))) return XN_WIDE_PARTICLE;
  if (!laneOrderOk()) return XN_WIDE_SHAPE;
  char path[704] = "";
  if (g_sc_ok) {
    char hex[65];
    gfxStageCacheKeyHex(hex, SHADER_STAGE_COMPUTE, &j->options, NULL, code, j->length);
    if (j->has_proof) {
      // Include all fixed formats and sizes, even for a cached .classes file.
      Sha s;
      uint8_t digest[32];
      shaInit(&s);
      shaAdd(&s, hex, 64);
      shaAdd(&s, &j->proof, sizeof j->proof);
      shaAdd(&s, abi, j->abi);
      shaEnd(&s, digest);
      for (unsigned i = 0; i < 32; i++) snprintf(hex + 2*i, 3, "%02x", digest[i]);
    }
    snprintf(path, sizeof path, "%s/%s.st", g_sc_dir, hex);
  }
  const int hit = path[0] && scRead(path, out);
  if (!hit && compileStage(j->abi != 0, code, j->length, &j->options,
                           j->has_proof ? &j->proof : NULL, out) != SHADER_OK)
    return xnWideFailure(out->why);

  // A different layout would need a new bind. Never borrow the bindings
  // of a different form, even on a cache hit.
  if (!out->ir_len || memcmp(&out->reflect, &j->reflect, sizeof j->reflect) ||
      out->nbind_slots != j->slots || out->msc_abi_bytes != j->abi ||
      (j->slots && (j->plan != out->bind_plan_hash || !out->bind_slots || memcmp(out->bind_slots, j->data, slots_bytes))) ||
      (j->abi && (!out->msc_abi || memcmp(out->msc_abi, abi, j->abi)))) return XN_WIDE_BINDINGS;
  if (!hit && path[0]) scWrite(path, out);
  return XN_WIDE_OK;
}

static void wideRun(void *arg) {
  WideJob *j = arg;
  GfxDevice *d = j->device;
  if (wideCanWork(d)) {
    ShaderOutput out = {0};
    gfxPsoCompileScope(GFX_PRIO_SPEC, NULL);
    xnProfSetSpecCompile(1);
    const XnWideReason reason = wideTranslate(j, &out);
    if (wideCanWork(d))
      execWideBuild(d->exec, j->handle, j->second, j->reflect.group[0], reason, out.ir_bytes, out.ir_len);
    xnProfSetSpecCompile(0);
    gfxPsoCompileScope(GFX_PRIO_URGENT, NULL);
    shaderFree(&out);
  }
  free(j);
}

static void wideLater(GfxDevice *d, ExecHandle h, const void *code, size_t length, const Stage *st,
                      const VariantProof *vp, const ShaderOutput *fixed, unsigned second) {
  if (!wideStarted() || !h || !code || !length || !st->wide_flags || d->pso_quiesced || !execWideWants(h)) return;
  const size_t slots = (size_t)st->nbind_slots * sizeof(ExecBindSlot);
  const size_t abi = fixed ? fixed->msc_abi_bytes : st->msc_abi_bytes;
  WideJob *j = calloc(1, sizeof *j + slots + abi + length);
  if (!j) return;
  j->device = d;
  j->handle = h;
  j->second = second;
  j->options.flags = st->wide_flags;
  j->options.target_uint_mask = st->wide_mask | (second ? st->second : 0) |
                                (abi ? SHADER_FORM_WIDE : SHADER_FORM_WIDE_TEXT);
  j->has_proof = vp || fixed;
  if (vp) j->proof = *vp;
  if (fixed) wideClassProof(st->msc_abi, fixed->msc_abi, &j->proof);
  j->reflect = fixed ? fixed->reflect : st->r;
  j->plan = st->bind_plan_hash;
  j->slots = st->nbind_slots;
  j->abi = (uint32_t)abi;
  j->length = length;
  if (slots) memcpy(j->data, st->bind_slots, slots);
  if (abi) memcpy(j->data + slots, fixed ? fixed->msc_abi : st->msc_abi, abi);
  memcpy(j->data + slots + abi, code, length);
  pthread_once(&g_wide_once, wideQueue);
  dispatch_async_f(g_wide_queue, j, wideRun);
}
