// WIDE_CHECK is a live diagnostic. Only a job already selected for wide
// execution comes here. Use a separate argument table for the comparison
// so the original table is still valid for every replay.
static NSString *const wide_check_source =
  @"#include <metal_stdlib>\n"
  "using namespace metal;\n"
  "kernel void wc_compare(device const uint *before [[buffer(0)]],\n"
  "                       device const uint *normal [[buffer(1)]],\n"
  "                       device const uint *actual [[buffer(2)]],\n"
  "                       device atomic_uint *out [[buffer(3)]],\n"
  "                       uint i [[thread_position_in_grid]], uint lane [[thread_index_in_simdgroup]]) {\n"
  "  uint v = normal[i];\n"
  "  bool diff = v != actual[i];\n"
  "  uint words = simd_sum(1u);\n"
  "  uint changed = simd_sum(uint(v != before[i]));\n"
  "  uint different = simd_sum(uint(diff));\n"
  "  uint first = simd_min(diff ? i : 0xffffffffu);\n"
  "  if (lane == 0u) {\n"
  "    atomic_fetch_add_explicit(out, words, memory_order_relaxed);\n"
  "    atomic_fetch_add_explicit(out + 1, changed, memory_order_relaxed);\n"
  "    if (different) {\n"
  "      atomic_fetch_add_explicit(out + 2, different, memory_order_relaxed);\n"
  "      atomic_fetch_min_explicit(out + 3, first, memory_order_relaxed);\n"
  "    }\n"
  "  }\n"
  "}\n"
  // The minimum must be final before fetching either value.
  "kernel void wc_first(device const uint *normal [[buffer(1)]],\n"
  "                     device const uint *actual [[buffer(2)]], device uint *out [[buffer(3)]]) {\n"
  "  uint i = out[3];\n"
  "  if (i < out[0]) { out[4] = normal[i]; out[5] = actual[i]; }\n"
  "  out[6] = 1u;\n"
  "}\n";
_Static_assert(sizeof(XnWcResult) == 7 * sizeof(uint32_t), "comparison result layout");

static WideCheck *wide_check_start(id<MTLDevice> device) {
  WideCheck *w = [WideCheck new];
  // The worker owns only the checker and the Metal device. A request can
  // be cancelled or the executor destroyed before the compiler finishes.
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ @autoreleasepool {
    NSError *error = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:wide_check_source options:nil error:&error];
    id<MTLFunction> compare = [lib newFunctionWithName:@"wc_compare"];
    id<MTLFunction> first = [lib newFunctionWithName:@"wc_first"];
    if (compare) w->compare = [device newComputePipelineStateWithFunction:compare error:&error];
    if (first) w->first = [device newComputePipelineStateWithFunction:first error:&error];
    MTL4ArgumentTableDescriptor *desc = [MTL4ArgumentTableDescriptor new];
    desc.maxBufferBindCount = 4;
    w->table = [device newArgumentTableWithDescriptor:desc error:&error];
    // One private allocation. The three regions hold the original state,
    // the normal result and the result currently being compared.
    w->copies = [device newBufferWithLength:3ull * WC_LIMIT
                                  options:MTLResourceStorageModePrivate | MTLResourceHazardTrackingModeUntracked];
    const int ok = w->compare && w->first && w->table && w->copies;
    if (!ok) fprintf(stderr, "[WIDE_CHECK] setup failed, %s\n", error.localizedDescription.UTF8String ?: "missing resource");
    atomic_store_explicit(&w->ready, ok ? 1 : -1, memory_order_release);
  } });
  return w;
}

static XnWcSkip wide_check_page(void *ctx, uint32_t page, void **buffer, uint64_t *offset) {
  uint32_t flags = memGpuCopyPage(ctx, page, buffer, offset);
  if (flags & (MEM_BAR_MULTI_VA | MEM_BAR_SL)) return WC_ALIAS;
  return flags ? WC_UNMAPPED : WC_OK;
}
static void wide_check_wait(id<MTL4ComputeCommandEncoder> e) {
  [e barrierAfterEncoderStages:kWork beforeEncoderStages:kWork visibilityOptions:VIS];
}
static void wide_check_copy(id<MTL4ComputeCommandEncoder> e, const XnWcPlan *plan,
                            id<MTLBuffer> copies, unsigned region, BOOL restore) {
  // Pieces have no common bytes. Wait after all pieces of this copy.
  for (unsigned i = 0; i < plan->count; i++) {
    const XnWcPiece *p = &plan->pieces[i];
    id<MTLBuffer> guest = (__bridge id<MTLBuffer>)p->buffer;
    const NSUInteger at = region * WC_LIMIT + p->packed;
    if (restore) [e copyFromBuffer:copies sourceOffset:at toBuffer:guest destinationOffset:p->offset size:p->bytes];
    else [e copyFromBuffer:guest sourceOffset:p->offset toBuffer:copies destinationOffset:at size:p->bytes];
  }
  wide_check_wait(e);
}
static void wide_check_compare(ExecMetal *d, id<MTL4ComputeCommandEncoder> e, WideCheck *w,
                               uint32_t words, uint64_t output) {
  [w->table setAddress:output atIndex:3];
  [e setArgumentTable:w->table];
  set_compute_pipe(d, e, w->compare);
  [e dispatchThreads:MTLSizeMake(words, 1, 1)
      threadsPerThreadgroup:MTLSizeMake(MIN(256u, w->compare.maxTotalThreadsPerThreadgroup), 1, 1)];
  wide_check_wait(e);
  set_compute_pipe(d, e, w->first);
  [e dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
  wide_check_wait(e);
  [e setArgumentTable:d->f->tables[2]];
}

// Only the encoding thread and the exit report touch the selection list.
// Feedback writes the separate completed counts in an existing row.
static uint64_t wide_check_select(ExecMetal *d, uint64_t shader, XnWcSkip why, uint32_t bytes, uint32_t left, XnWcRow **row) {
  if (!d->wideCheck) d->wideCheck = wide_check_start(d->device);
  WideCheck *w = d->wideCheck;
  if (!w || w->reported) return 0;
  XnWcBook *book = &w->book;
  *row = xnWcRow(book, shader);
  if (!*row) { book->skipped[WC_UNAVAILABLE]++; return 0; }
  if (bytes > (*row)->largest) (*row)->largest = bytes;
  if (why) { book->skipped[why]++; (*row)->refused[why]++; return 0; }
  const int ready = atomic_load_explicit(&w->ready, memory_order_acquire);
  if (ready <= 0) { book->skipped[ready ? WC_UNAVAILABLE : WC_BUILDING]++; return 0; }
  if (!xnWcChoose(book, *row, d->hbPresentCount) || !xnWcClaim(&g_xn_wide_check, left)) return 0;
  return xnWcPick(book, *row, bytes);
}

// Finish all checks that can refuse a job before changing any GPU state.
static __attribute__((noinline)) BOOL wide_check_dispatch(ExecMetal *d, id<MTL4ComputeCommandEncoder> e,
    uint64_t shader, const XnBdAcc *access, int image, id<MTLComputePipelineState> normal,
    id<MTLComputePipelineState> wide, MTLSize groups, MTLSize size, uint32_t threads) {
  const uint32_t left = __atomic_load_n(&g_xn_wide_check, __ATOMIC_RELAXED);
  if (!left) return NO;
  static XnWcPlan plan;   // encoding thread only
  XnWcRow *row = NULL;
  XnWcSkip why = xnWcPlan(access, image, wide_check_page, d->mem, &plan);
  if (!os_unfair_lock_trylock(&d->wideCheckLock)) return NO;
  const uint64_t index = wide_check_select(d, shader, why, plan.bytes, left, &row);
  os_unfair_lock_unlock(&d->wideCheckLock);
  if (!index) return NO;
  WideCheck *w = d->wideCheck;
  if (!w->registered) {
    resident(d, w->copies, XN_LEDGER_EXEC_MISC);
    xnLedgerTrackMtl(d->ledger, (id<MTLAllocation>)w->compare, XN_LEDGER_PIPELINE, XN_LEDGER_AUTO_BYTES, (uintptr_t)d);
    xnLedgerTrackMtl(d->ledger, (id<MTLAllocation>)w->first, XN_LEDGER_PIPELINE, XN_LEDGER_AUTO_BYTES, (uintptr_t)d);
    for (unsigned i = 0; i < 3; i++) [w->table setAddress:w->copies.gpuAddress + i * WC_LIMIT atIndex:i];
    w->registered = YES;
  }
  const UpPiece up = take_up(d, sizeof(WideSample), 256);
  if (!up.cpu || !up.gpu) return NO;  // A missing result fails the report.
  WideSample *sample = up.cpu;
  memset(sample, 0, sizeof *sample);
  sample->next = d->f->wideSamples;
  d->f->wideSamples = sample;
  sample->row = row;
  sample->words = plan.bytes / 4;
  XnWcRun runs[WC_MODES];
  const unsigned count = xnWcRuns(index, threads, runs);

  // These are GPU event waits at commit. Other queues wait for this
  // ticket's signal in t_commit_impl, including when the count hits zero.
  ExecHwQueue *hq = d->hw[d->curHw];
  for (unsigned q = 0; q < d->nHw; q++) if (q != d->curHw)
    hq->need_ev[q] = MAX(hq->need_ev[q], d->hw[q]->signaled_ev);
  [e barrierAfterQueueStages:MTLStageAll beforeStages:kWork visibilityOptions:VIS];
  wide_check_wait(e);
  wide_check_copy(e, &plan, w->copies, 0, NO);
  set_compute_pipe(d, e, normal);
  [e dispatchThreadgroups:groups threadsPerThreadgroup:size];
  wide_check_wait(e);
  wide_check_copy(e, &plan, w->copies, 1, NO);
  for (unsigned i = 0; i < count; i++) {
    const unsigned mode = runs[i].mode;
    sample->modes |= 1u << mode;
    sample->result[mode].value.first = UINT32_MAX;
    wide_check_copy(e, &plan, w->copies, 0, YES);
    if (mode == WC_REPEAT) {
      set_compute_pipe(d, e, normal);
      [e dispatchThreadgroups:groups threadsPerThreadgroup:size];
    } else {
      set_compute_pipe(d, e, wide);
      [e dispatchThreads:MTLSizeMake(runs[i].threads, groups.height, groups.depth)
          threadsPerThreadgroup:MTLSizeMake(XN_WIDE_THREADS, 1, 1)];
    }
    wide_check_wait(e);
    wide_check_copy(e, &plan, w->copies, 2, NO);
    wide_check_compare(d, e, w, sample->words, up.gpu + mode * sizeof sample->result[0]);
  }
  set_compute_pipe(d, e, wide);
  [e barrierAfterStages:kWork beforeQueueStages:MTLStageAll visibilityOptions:VIS];
  return YES;
}

// Only feedback reads results. An abandoned command buffer has fewer
// completed checks than selections and cannot give a passing verdict.
static void wide_check_done(ExecMetal *d, ExecFrame *f, BOOL ok) {
  WideCheck *w = d->wideCheck;
  @synchronized (w) {
    for (WideSample *s = f->wideSamples; s; s = s->next) {
      if (!ok) { s->row->completed.errors++; continue; }
      for (unsigned mode = 0; mode < WC_MODES; mode++) if (s->modes & (1u << mode))
        xnWcRecord(&s->row->completed, f->ticket, mode, s->words, &s->result[mode].value);
    }
  }
  f->wideSamples = NULL;
}
static void wide_check_summary(ExecMetal *d) {
  os_unfair_lock_lock(&d->wideCheckLock);
  WideCheck *w = d->wideCheck;
  if (!w && __atomic_load_n(&g_xn_wide_check, __ATOMIC_RELAXED)) w = d->wideCheck = [WideCheck new];
  BOOL print = w && !w->reported;
  if (print) w->reported = YES;
  os_unfair_lock_unlock(&d->wideCheckLock);
  if (!print) return;
  @synchronized (w) {
    xnWcReport(&w->book, stderr);
  }
}
