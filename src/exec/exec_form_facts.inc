// exec_form_facts.inc: exec_form_facts.h in the program: the lines of src/gfx/form_facts.tsv, the switch and the counts. Included once by exec_metal.m, after xn_shader_alt.inc.
int execHeavyAnyFacts(void);   // exec.c: xnHeavyAnyFacts of xn_heavy.h, whose crypto header does not fit beside this file's macros
__asm__(".section __TEXT,__const\n.globl _xn_form_facts_beg\n_xn_form_facts_beg:\n.incbin \"src/gfx/form_facts.tsv\"\n.globl _xn_form_facts_end\n_xn_form_facts_end:\n.byte 0\n.text\n");
extern const char xn_form_facts_beg[], xn_form_facts_end[];
uint32_t g_xn_form_facts;   // 0 off, 1 the fast form where its facts hold, 2 plant: no check holds, 3 only count
static XnFormRow g_form_row[XN_FORM_ROWS];
static uint32_t g_nform;
static void form_load(void) {
  const char *const v = getenv("XNATIVE_FORM_FACTS");
  if (v && v[0] >= '0' && v[0] <= '3' && !v[1]) g_xn_form_facts = (uint32_t)(v[0] - '0');
  else if (execHeavyAnyFacts()) g_xn_form_facts = 1u;
  char line[4096];
  for (const char *s = xn_form_facts_beg; s < xn_form_facts_end && *s;) {
    const char *const nl = memchr(s, '\n', (size_t)(xn_form_facts_end - s));
    const size_t n = nl ? (size_t)(nl - s) : (size_t)(xn_form_facts_end - s);
    if (*s != '#' && n > 1u) {
      if (n < sizeof line) { memcpy(line, s, n); line[n] = 0; }
      if (n < sizeof line && g_nform < XN_FORM_ROWS && xnFormParse(line, &g_form_row[g_nform])) g_nform++;
      else fprintf(stderr, "[FORM_FACTS] a line that can't be read: %.40s\n", s);
    }
    if (!nl) break;
    s = nl + 1;
  }
}
static void *form_row(uint64_t guest) {   // when a compute pipeline is made
  static pthread_once_t once = PTHREAD_ONCE_INIT;
  pthread_once(&once, form_load);
  for (uint32_t i = 0; i < g_nform; i++) if (g_form_row[i].guest == guest) return &g_form_row[i];
  return NULL;
}
// May this dispatch run the fast form? Encoding thread.
static __attribute__((noinline)) BOOL form_may(__unsafe_unretained ExecMetal *d, XnFormRow *r, const ExecBind *b, const ExecStageData *sd, const ExecStream *s, uint32_t mode) {
  uint32_t w[XN_FORM_FACTS][8], at = 0;
  const uint32_t why = mode == 2u ? (uint32_t)XN_FF_PLANT : xnFormCheck(r, d->mem, &d->nbDirty, execEnded(d->e), b, sd, s, w, &at);
  if (!why) { atomic_fetch_add_explicit(&r->held, 1u, memory_order_relaxed); return mode == 1u; }
  if (atomic_fetch_add_explicit(&r->why[why], 1u, memory_order_relaxed) == 0u) {   // the first time for each reason, with what stood there
    char name[24]; xnFormName(&r->f[at], name);
    if (why == XN_FF_UNREAD || why == XN_FF_PLANT) fprintf(stderr, "[FORM_FACTS] %016llx: today's form, %s\n", (unsigned long long)r->guest, kXnFormWhy[why]);
    else fprintf(stderr, "[FORM_FACTS] %016llx: today's form, %s at %s [%08x %08x %08x %08x]\n", (unsigned long long)r->guest, kXnFormWhy[why], name, w[at][0], w[at][1], w[at][2], w[at][3]);
  }
  return NO;
}
static void form_summary(void) {
  for (uint32_t i = 0; i < g_nform; i++) {
    const XnFormRow *const r = &g_form_row[i];
    const unsigned long long held = atomic_load(&r->held);
    unsigned long long not = 0; char l[512]; int n = 0; l[0] = 0;
    for (uint32_t k = 1; k < XN_FF_WHYS; k++) { const unsigned long long c = atomic_load(&r->why[k]); not += c; if (c && n < (int)sizeof l - 64) n += snprintf(l + n, sizeof l - (size_t)n, ", %s %llu", kXnFormWhy[k], c); }
    const unsigned long long made = atomic_load(&r->made), ran = atomic_load(&r->ran), second = atomic_load(&r->second);
    if (held + not + made) fprintf(stderr, "[FORM_FACTS] %016llx: second form made %llu, ready %llu, ran %llu of %llu; a copy ran %llu; facts held %llu, not %llu%s%s\n", (unsigned long long)r->guest, made, (unsigned long long)atomic_load(&r->ready),
                                   second, held + not, ran - second, held, not, l, made || ran ? "" : " | nothing to run: no second form was asked for (XNATIVE_HEAVY, xn_heavy.h) or it failed, and no copy");
  }
}
// The second form of a pipeline h that exists already (`facts` of the shader's row in xn_heavy.h): the same bindings and groups, made from the game's code by gfx_pso.c on a thread nobody waits for.
// Until it is here the general form runs. 0: refused, and the general form stays the only one. The pipeline lives until the end of the program, as those of xn_shader_alt.inc.
int execPipelineSecondForm(Exec *e, ExecHandle h, uint64_t guest, const void *lib, size_t bytes, const uint32_t group[3], uint32_t simd, char why[160]) { @autoreleasepool {
  ExecMetal *const d = of(e);
  const ExecObject *const o = execObject(h);
  why[0] = 0;
  if (!o || o->facts_guest[1] != guest) { snprintf(why, 160, "the pipeline is gone"); return 0; }
  if (!o->form) { snprintf(why, 160, "no line in form_facts.tsv"); return 0; }
  XnFormRow *const row = o->form;
  if (o->msc_abi || memcmp(o->group, group, sizeof o->group)) { snprintf(why, 160, "other bindings or groups than the general form"); return 0; }
  CacheDesc c = {0}; CacheOutcome co = CACHE_OUTCOME_FAIL;
  c.kind = CACHE_COMPUTE; c.compute = (CacheStage){lib, bytes, NULL};
  for (int k = 0; k < 3; k++) c.group[k] = group[k];
  xnProfSetSpecCompile(1);   // nobody waits for it: neither does the flush at the end of the game
  void *const p = cachePipelineEx(d->cache, &c, &co, why);
  xnProfSetSpecCompile(0);
  id<MTLComputePipelineState> const s = (__bridge id<MTLComputePipelineState>)p;
  if (!p) return 0;
  if ((uint64_t)group[0] * group[1] * group[2] > s.maxTotalThreadsPerThreadgroup || (simd && s.threadExecutionWidth != simd)) { snprintf(why, 160, "group or SIMD width does not fit"); return 0; }
  atomic_fetch_add(&row->made, 1u);
  ExecObject *const now = execObject(h);   // handles are never given twice
  if (!now) { snprintf(why, 160, "the pipeline is gone"); return 0; }
  resident_ensure(d, (id<MTLAllocation>)s, XN_LEDGER_PIPELINE);
  void *none = NULL, *const kept = (void *)CFRetain(p);
  if (!atomic_compare_exchange_strong_explicit(&now->second_form, &none, kept, memory_order_release, memory_order_relaxed)) CFRelease(kept);   // it has one
  else atomic_fetch_add(&row->ready, 1u);
  fprintf(stderr, "[FORM_FACTS] %016llx: the second form is ready (%s)\n", (unsigned long long)guest, co == CACHE_OUTCOME_COMPILED ? "compiled now" : "from the cache");
  return 1;
} }
// held, not, ran (any fast form), made, ready, ran (the second form): for second_form_try.c.
void execFormCounts(uint64_t guest, uint64_t out[6]) {
  const XnFormRow *const r = form_row(guest); memset(out, 0, 6u * sizeof *out); if (!r) return;
  out[0] = atomic_load(&r->held); for (uint32_t k = 1; k < XN_FF_WHYS; k++) out[1] += atomic_load(&r->why[k]);
  out[2] = atomic_load(&r->ran); out[3] = atomic_load(&r->made); out[4] = atomic_load(&r->ready); out[5] = atomic_load(&r->second);
}
