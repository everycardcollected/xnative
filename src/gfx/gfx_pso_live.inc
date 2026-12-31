// Swap single shaders in a running game (a test tool; without XNATIVE_SHADER_LIVE=<folder> nothing here runs). Part of gfx_pso.c.
//
// "set SHADER_LIVE n" in a control script reads <folder>/<n>.txt, one line per shader: <guest hash, 16 hex digits> <xnative_run of
// another build>. That program translates the shader (--compile-stage), so a change to the translator is seen without a restart.
// Every pipeline that is built and uses the shader is then built again beside the old one and takes its place; the old one is
// kept. "set SHADER_LIVE 0" puts the old ones back. A pipeline first used later keeps the running program's shader until the
// next "set". Ray shaders translated for the Metal scene are not in the list of native-bind pipelines, so they are noted when built. The log says when it is done: [SHADER_LIVE] n ready. Each "set" also writes <folder>/pipelines.tsv.
#include <spawn.h>
#include <sys/wait.h>
extern char **environ;

enum { LIVE_MAX = 512, LIVE_JOBS = 6, LIVE_REQ = 0x31514C58 };
typedef struct { uint64_t guest; char program[PATH_MAX]; } LiveShader;
typedef struct { uint32_t magic, want, opt_bytes, code_bytes; ShaderCompileOpts opt; } LiveReq;
static LiveShader g_live[LIVE_MAX];      // written by the one job that runs, read by the same thread
static uint32_t g_live_n, g_live_gen;
static pthread_mutex_t g_live_mu = PTHREAD_MUTEX_INITIALIZER;   // one job at a time
static _Atomic uint32_t g_live_busy;                            // jobs that run or wait for their turn

static const char *liveDir(void) { const char *s = getenv("XNATIVE_SHADER_LIVE"); return s && *s ? s : NULL; }

// The ray shaders of kXnRtNative are built outside the native binding, whose list the rest is read from. Pinned until the device stops.
static GfxPso *g_live_rt[32];
static uint32_t g_live_nrt;
static pthread_mutex_t g_live_rt_mu = PTHREAD_MUTEX_INITIALIZER;
static void liveNote(GfxPso *p) {
  if (!p->compute || !p->lazy || !liveDir() || !xnRtShadowFix(p->lazy->desc.guest_hash[2])) return;
  pthread_mutex_lock(&g_live_rt_mu);
  uint32_t i = 0;
  while (i < g_live_nrt && g_live_rt[i] != p) i++;
  if (i == g_live_nrt && i < sizeof g_live_rt / sizeof g_live_rt[0]) { gfxLifeAdd(&p->o); g_live_rt[g_live_nrt++] = p; }
  pthread_mutex_unlock(&g_live_rt_mu);
}
// Adds them to the pinned list of gfxNbPinPsos, each pinned once more.
static uint32_t liveAddRt(GfxDevice *d, GfxPso ***all, uint32_t n) {
  pthread_mutex_lock(&g_live_rt_mu);
  GfxPso **v = realloc(*all, (size_t)(n + g_live_nrt + 1u) * sizeof *v);
  if (v) {
    *all = v;
    const uint32_t m = n;
    for (uint32_t i = 0; i < g_live_nrt; i++) {
      uint32_t k = 0;
      while (k < m && v[k] != g_live_rt[i]) k++;
      if (k == m && g_live_rt[i]->o.dev == d) { gfxLifeAdd(&g_live_rt[i]->o); v[n++] = g_live_rt[i]; }
    }
  }
  pthread_mutex_unlock(&g_live_rt_mu);
  return n;
}

static int liveWriteReq(const char *path, ShaderStage want, const ShaderCompileOpts *opt, const void *code, size_t len) {
  LiveReq r = {LIVE_REQ, (uint32_t)want, (uint32_t)sizeof *opt, (uint32_t)len, *opt};
  FILE *f = fopen(path, "wb");
  if (!f) return 0;
  const int ok = fwrite(&r, sizeof r, 1, f) == 1 && fwrite(code, 1, len, f) == len;
  return fclose(f) == 0 && ok;
}

// The program must be built with the same layouts: scRead refuses its file otherwise.
static int liveRun(const char *program, const char *req, const char *out) {
  char log[720];
  snprintf(log, sizeof log, "%s.log", out);
  char *argv[] = {(char *)program, "--compile-stage", (char *)req, (char *)out, NULL};
  posix_spawnattr_t a;
  posix_spawn_file_actions_t fa;
  posix_spawnattr_init(&a);
  posix_spawnattr_setflags(&a, POSIX_SPAWN_CLOEXEC_DEFAULT);   // not the files and locks of the game
  posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
  posix_spawn_file_actions_addopen(&fa, 1, log, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  posix_spawn_file_actions_adddup2(&fa, 1, 2);
  pid_t pid = 0;
  int st = -1;
  const int bad = posix_spawn(&pid, program, &fa, &a, argv, environ);
  posix_spawn_file_actions_destroy(&fa);
  posix_spawnattr_destroy(&a);
  if (bad) { fprintf(stderr, "[SHADER_LIVE] cannot start %s: %s\n", program, strerror(bad)); return 0; }
  while (waitpid(pid, &st, 0) < 0) if (errno != EINTR) return 0;
  if (st) fprintf(stderr, "[SHADER_LIVE] the other build could not translate it (status %d), see %s\n", st, log);
  return st == 0;
}

// In a live build, sc_path becomes the file with the other build's version. 0: not one of the shaders; 1: read sc_path; -1: failed.
static int liveStage(ShaderStage want, const ShaderCompileOpts *opt, const D3D12_SHADER_BYTECODE *code, char sc_path[640]) {
  const uint64_t guest = gfxHash(code->pShaderBytecode, code->BytecodeLength);
  const LiveShader *s = NULL;
  for (uint32_t i = 0; i < g_live_n; i++) if (g_live[i].guest == guest) s = &g_live[i];
  if (!s) return 0;
  const char *key = strrchr(sc_path, '/');
  char out[640], req[700];
  if (!key || snprintf(out, sizeof out, "%s/%u_%s", liveDir(), g_live_gen, key + 1) >= (int)sizeof out) return -1;
  static pthread_mutex_t one[16] = {[0 ... 15] = PTHREAD_MUTEX_INITIALIZER};   // several pipelines may want the same file at once
  pthread_mutex_t *mu = &one[(unsigned char)key[1] % 16u];
  pthread_mutex_lock(mu);
  if (access(out, R_OK)) {
    snprintf(req, sizeof req, "%s.req", out);
    if (!liveWriteReq(req, want, opt, code->pShaderBytecode, code->BytecodeLength) || !liveRun(s->program, req, out)) { pthread_mutex_unlock(mu); return -1; }
    ShaderOutput was = {0}, now = {0};
    const int a = scRead(sc_path, &was), b = scRead(out, &now);
    if (!b) fprintf(stderr, "[SHADER_LIVE] %016llx: the file of the other build does not fit this program\n", (unsigned long long)guest);
    else fprintf(stderr, "[SHADER_LIVE] %016llx: %s\n", (unsigned long long)guest,
                 a && was.ir_len == now.ir_len && !memcmp(was.ir_bytes, now.ir_bytes, now.ir_len) ? "SAME code as in the running program" : "other code");
    if (a) shaderFree(&was);
    if (b) shaderFree(&now); else { unlink(out); pthread_mutex_unlock(mu); return -1; }
  }
  pthread_mutex_unlock(mu);
  snprintf(sc_path, 640, "%s", out);
  return 1;
}

// xnative_run --compile-stage <request> <file>: translates one shader with this build, and says which cache key the request has. The environment is the game's.
int gfxCompileStageFile(const char *req, const char *out) {
  FILE *f = fopen(req, "rb");
  LiveReq r;
  uint8_t *code = NULL;
  int ok = f && fread(&r, sizeof r, 1, f) == 1 && r.magic == LIVE_REQ && r.opt_bytes == sizeof r.opt && r.code_bytes &&
           r.code_bytes <= (64u << 20) && (code = malloc(r.code_bytes)) && fread(code, 1, r.code_bytes, f) == r.code_bytes;
  if (f) fclose(f);
  if (!ok) { fprintf(stderr, "bad request %s\n", req); free(code); return 2; }
  char key[65];
  gfxStageCacheKeyHex(key, (ShaderStage)r.want, &r.opt, NULL, code, r.code_bytes);
  printf("%s\n", key);   // the name of this stage's file in a cache
  ShaderOutput so = {0}, spec = {0};
  const int msc = mayUseMsc(mscMode((ShaderStage)r.want));
  ShaderErr e = compileStage(msc, code, r.code_bytes, &r.opt, NULL, &so);
  if (e != SHADER_OK && (r.opt.flags & SHADER_OPT_RECT)) {
    shaderFree(&so);
    memset(&so, 0, sizeof so);
    r.opt.flags &= ~SHADER_OPT_RECT;
    e = compileStage(msc, code, r.code_bytes, &r.opt, NULL, &so);
  }
  if (e != SHADER_OK) { fprintf(stderr, "not translated: %s\n", so.why); free(code); return 1; }
  // The faster version with fixed formats, as the precompile makes it. First, so that a reader of <file> finds both.
  FILE *facts = so.msc_abi && so.msc_abi_bytes == sizeof(DxilAbi) ? slotFactsOpen() : NULL;
  VariantProof vp = {0};
  const char *why = !facts ? "not our converter, or no list of facts" : !classFacts(facts, classKey(so.bind_plan_hash, so.nbind_slots, gfxHash(code, r.code_bytes)), so.nbind_slots, so.msc_abi, &vp) ? "no usable fact"
    : compileStage(1, code, r.code_bytes, &r.opt, &vp, &spec) != SHADER_OK ? spec.why
    : spec.reflect.stage != so.reflect.stage || !classCompatible(&spec, so.msc_abi, so.bind_plan_hash, so.bind_slots, so.nbind_slots) ? "nothing fixed, or another table" : NULL;
  if (!why) {
    char path[704];
    snprintf(path, sizeof path, "%s.classes", out);
    scWrite(path, &spec);
  } else fprintf(stderr, "no version with fixed formats: %s\n", why);
  if (facts) fclose(facts);
  scWrite(out, &so);
  shaderFree(&spec);
  shaderFree(&so);
  free(code);
  return access(out, R_OK) ? 1 : 0;
}

// xnative_run --second-form <file of a compute shader's code>: a shader whose row in xn_heavy.h has facts, on this Mac's GPU: its general pipeline as the game makes the one for our own text, then the
// second form behind it, on the game's own thread for that. 0: it stands beside the general one, and it was refused for a pipeline of another shader and for another size of group; and dispatches of the game's kind take the second form exactly when it is there and the facts hold, and are counted so (try: src/app/second_form_try.c, which only the program links). The environment is the game's.
int gfxSecondFormFile(void *mtl_device, const char *path, const GfxSecondTry *try) {
  FILE *f = fopen(path, "rb");
  uint8_t *code = malloc(1u << 20);
  const size_t len = f && code ? fread(code, 1, 1u << 20, f) : 0u;
  if (f) fclose(f);
  MemErr me = MEM_OK; ExecErr ee = EXEC_OK;
  Mem *const mem = len ? memCreate(mtl_device, &me) : NULL;
  const char *const cache = getenv("XNATIVE_CACHE_DIR");
  char arch[1024]; snprintf(arch, sizeof arch, "%s/pipelines", cache ? cache : "cache");
  const ExecConfig ec = {.queues = 2, .view_rows = 256, .sampler_rows = 64, .archive = arch};
  Exec *const exec = mem ? execCreate(mtl_device, mem, &ec, &ee) : NULL;
  GfxDevice *d = calloc(1, sizeof *d); GfxPso *p = calloc(1, sizeof *p); GfxPsoLazy *lz = calloc(1, sizeof *lz);
  if (!exec || !d || !p || !lz) { fprintf(stderr, "no code, no memory or no GPU\n"); return 2; }
  d->exec = exec; d->cfg.lazy_pso = 1; p->lazy = lz; p->compute = 1;
  const D3D12_SHADER_BYTECODE cs = {code, len};
  const uint64_t guest = gfxHash(code, len);
  Stage st = {0};
  char why[160] = "", no[2][160] = {"", ""};
  const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  const HRESULT hr = stageEx(d, p, 2, SHADER_STAGE_COMPUTE, &cs, NULL, NULL, 0, 0, 0, NULL, 1, 0, &st, "second form");
  ExecPipelineDesc e = {.compute_lib = st.lib, .compute_bytes = st.bytes, .simd = st.r.simd_width, .wave_split = st.r.wave64_cross_half >> 8};
  memcpy(e.group, st.r.group, 12); memcpy(e.guest_group, st.r.guest_group, 12); e.guest_hash[2] = guest;
  Stage all[3] = {{0}}; all[2] = st; e.atomic64 = stagesAtomic64(all, 1);
  const ExecHandle h = hr == S_OK ? execPipeline(exec, &e, why) : 0;
  const uint64_t t1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  const uint32_t other[3] = {st.r.group[0] + 1u, st.r.group[1], st.r.group[2]};
  const int bad = !h || execPipelineSecondForm(exec, h, guest ^ 1u, st.lib, st.bytes, st.r.group, st.r.simd_width, no[0]) || execPipelineSecondForm(exec, h, guest, st.lib, st.bytes, other, st.r.simd_width, no[1]) ||
                  atomic_load(&execObject(h)->second_form);
  // The converter's version, as the game makes it first, with ours to fall back to.
  Stage first = {0}; ExecHandle both = 0;
  if (h && stageEx(d, p, 2, SHADER_STAGE_COMPUTE, &cs, NULL, NULL, 0, 0, 0, NULL, 0, 0, &first, "second form") == S_OK) {
    ExecPipelineDesc c = {.compute_lib = first.lib, .compute_bytes = first.bytes, .simd = first.r.simd_width, .wave_split = first.r.wave64_cross_half >> 8, .fallback_pipeline = h};
    memcpy(c.group, first.r.group, 12); memcpy(c.guest_group, first.r.guest_group, 12); c.guest_hash[2] = guest; c.key[0] = 1;
    Stage a[3] = {{0}}; a[2] = first; attachStageBindSlots(&c, a, 1); c.atomic64 = stagesAtomic64(a, 1);
    both = execPipeline(exec, &c, why);
  }
  char before[400] = "not tried", after[400] = "not tried";
  void *const t = both ? try->open(exec, mem, guest) : NULL;
  int looked = t && try->look(t, h, both, 0, before);
  const uint64_t t1b = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  secondLater(d, h, guest, code, len, &st);
  const uint64_t t2 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  pthread_once(&g_second_once, secondQueue);
  dispatch_sync_f(g_second_queue, NULL, secondWait);
  const uint64_t t3 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  void *const second = h ? atomic_load(&execObject(h)->second_form) : NULL;
  fprintf(stderr, "[SECOND_FORM] %016llx: general pipeline %u (%zu bytes, %.0f ms)%s%s; second form asked for: %s, %.3f ms of the caller's time, %.0f ms later %s; refused: %s / %s%s\n", (unsigned long long)guest, h, st.bytes, (double)(t1 - t0) * 1e-6,
          why[0] ? ": " : "", why, st.second ? "yes" : "no", (double)(t2 - t1b) * 1e-6, (double)(t3 - t2) * 1e-6, second && second != execObject(h)->object ? "it is there" : "NOT THERE", no[0], no[1], bad ? " ONE WAS TAKEN" : "");
  if (looked) looked = try->look(t, h, both, second != NULL, after);
  fprintf(stderr, "[SECOND_FORM] dispatches of 0 groups, each: facts held/not/the second form ran. Before it was there: %s | after: %s | %s\n", before, after, looked ? "all right" : "WRONG");
  const int ok = second && !bad && second != execObject(h)->object && looked;
  if (t) try->unmap(t);
  execDestroy(exec);
  if (t) try->close(t);
  memDestroy(mem);
  return ok ? 0 : 1;
}

// For each shader path, print the compile options and cache key with and without native binding. KEYS_REQ=<folder> also writes a request for --compile-stage.
int gfxStageKeysFromStdin(void) {
  char p[1024];
  pthread_once(&g_sc_once, scInit);
  while (fgets(p, sizeof p, stdin)) {
    p[strcspn(p, "\n")] = 0;
    const char *slash = strrchr(p, '/'), *name = slash ? slash + 1 : p, *dot = strchr(name, '.');
    const char k = dot ? dot[1] : 0;
    const ShaderStage want = k == 'c' ? SHADER_STAGE_COMPUTE : k == 'g' ? SHADER_STAGE_MESH : k == 'v' ? SHADER_STAGE_VERTEX : SHADER_STAGE_PIXEL;
    FILE *f = fopen(p, "rb");
    if (!f) { printf("%s cannot be read\n", p); continue; }
    fseek(f, 0, SEEK_END);
    const size_t n = (size_t)ftell(f);
    rewind(f);
    uint8_t *code = malloc(n ? n : 1u);
    const int ok = code && fread(code, 1, n, f) == n;
    fclose(f);
    for (int form = 0; ok && form < 2; form++) {
      ShaderCompileOpts o = {.flags = SHADER_OPT_ENGINE_ABI | shaderEnvFlags() | SHADER_OPT_FAST_MATH | (form ? 0u : SHADER_OPT_NATIVE_BIND) | (want == SHADER_STAGE_COMPUTE ? 0u : SHADER_OPT_COMPACT_ATTRS)};
      (void)stageAsk(want, code, n, &o);
      char hex[65], req[1200];
      gfxStageCacheKeyHex(hex, want, &o, NULL, code, n);
      printf("%s %d %08x %x %s\n", name, form, o.flags, want == SHADER_STAGE_COMPUTE ? o.target_uint_mask : 0u, hex);
      const char *d = getenv("KEYS_REQ");
      if (d) { snprintf(req, sizeof req, "%s/%.16s%s.req", d, name, form ? ".1" : ""); liveWriteReq(req, want, &o, code, n); }
    }
    free(code);
  }
  return 0;
}

static int liveUses(const GfxPso *p) {
  if (!p->lazy) return 0;
  for (int k = 0; k < 3; k++)
    for (uint32_t i = 0; i < g_live_n; i++)
      if (p->lazy->blob[k] && p->lazy->desc.guest_hash[k] == g_live[i].guest) return 1;
  return 0;
}

static ExecHandle *liveSlot(GfxPso *p, int v) { return v ? &p->h_rect : &p->h; }

// Puts the original back and lets go of the replacement; the queues finish with it first.
static int liveBack(GfxDevice *d, GfxPso *p, int v) {
  if (!p->live_orig[v]) return 0;
  const ExecHandle mine = *liveSlot(p, v);
  __atomic_store_n(liveSlot(p, v), p->live_orig[v], __ATOMIC_RELEASE);
  p->live_orig[v] = 0;
  // A list recorded just now may still name it, so it goes with the next job, or with the PSO.
  if (p->live_old[v]) { gfxLock(d); execReleaseAfterQueued(d->exec, p->live_old[v]); gfxUnlock(d); }
  p->live_old[v] = mine;
  return 1;
}

// The pipelines are built on LIVE_JOBS threads: the first time every shader is translated by a program of its own, seconds each.
typedef struct { GfxDevice *d; GfxPso **all; uint32_t gen, n; _Atomic uint32_t next, back, built, failed; } LiveWork;
static void *liveWorker(void *arg) {
  LiveWork *w = arg;
  for (uint32_t i; (i = atomic_fetch_add(&w->next, 1u)) < w->n;) {
    GfxPso *p = w->all[i];
    if (!p->lazy || p->dropped || atomic_load_explicit(&w->d->pso_quiesced, memory_order_acquire)) { gfxLifeDrop(&p->o); continue; }
    const int uses = liveUses(p);
    if (uses || p->live_orig[0] || p->live_orig[1]) {
      pthread_mutex_lock(&p->lazy->mu);
      for (int v = 0; v < 2; v++) {
        atomic_fetch_add(&w->back, (uint32_t)liveBack(w->d, p, v));
        const int ready = v ? !p->rect && atomic_load_explicit(&p->rect_done, memory_order_acquire)
                            : !atomic_load_explicit(&p->lazy_pending, memory_order_acquire);
        if (!uses || !ready || !*liveSlot(p, v)) continue;
        ExecHandle h = 0;
        tls_live = 1;
        const HRESULT hr = buildVariantWithRetry(w->d, p, v ? 1 : p->rect, &h, NULL, NULL, "ShaderLive", NULL);
        tls_live = 0;
        if (hr != S_OK || !h) {
          atomic_fetch_add(&w->failed, 1u);
          fprintf(stderr, "[SHADER_LIVE] %u: a pipeline keeps the old shader: %s\n", w->gen, gfxLastRefusal(w->d).why);
          continue;
        }
        p->live_orig[v] = *liveSlot(p, v);
        __atomic_store_n(liveSlot(p, v), h, __ATOMIC_RELEASE);
        atomic_fetch_add(&w->built, 1u);
      }
      pthread_mutex_unlock(&p->lazy->mu);
    }
    gfxLifeDrop(&p->o);
  }
  return NULL;
}

typedef struct { GfxDevice *d; uint32_t gen; } LiveJob;
static void *liveMain(void *arg) {
  LiveJob j = *(LiveJob *)arg;
  free(arg);
  pthread_mutex_lock(&g_live_mu);
  const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  uint32_t back = 0, built = 0, failed = 0, n = 0, bad = 0;
  g_live_n = 0;
  g_live_gen = j.gen;
  if (j.gen) {
    char path[PATH_MAX], line[PATH_MAX + 32];
    snprintf(path, sizeof path, "%s/%u.txt", liveDir(), j.gen);
    FILE *f = fopen(path, "r");
    if (!f) bad = 1;
    while (f && fgets(line, sizeof line, f)) {
      LiveShader *s = &g_live[g_live_n];
      unsigned long long h;
      int at = 0;
      line[strcspn(line, "\r\n")] = 0;
      if (!line[0] || line[0] == '#') continue;
      if (g_live_n == LIVE_MAX || sscanf(line, "%16llx %n", &h, &at) != 1 || line[at] != '/') { bad = 1; break; }
      s->guest = h;
      snprintf(s->program, sizeof s->program, "%s", line + at);
      g_live_n++;
    }
    if (f) fclose(f);
    if (bad || !g_live_n) { fprintf(stderr, "[SHADER_LIVE] %u: bad or empty list %s\n", j.gen, path); g_live_n = 0; bad = 1; }
  }
  GfxPso **all = NULL;
  if (!bad) n = liveAddRt(j.d, &all, gfxNbPinPsos(j.d, &all));
  // The pipelines there are now: XNATIVE_SKIP_PIPELINES takes the key, this file's lists take the guest hashes.
  char tpath[PATH_MAX];
  snprintf(tpath, sizeof tpath, "%s/pipelines.tsv", liveDir());
  FILE *tf = n ? fopen(tpath, "w") : NULL;
  if (tf) fputs("key\tkind\tgeometry\tpixel\tcompute\n", tf);
  for (uint32_t i = 0; tf && i < n; i++)
    for (int v = 0; v < 2 && all[i]->lazy; v++) {
      const ExecObject *o = *liveSlot(all[i], v) ? execObject(*liveSlot(all[i], v)) : NULL;
      const uint64_t *g = all[i]->lazy->desc.guest_hash;
      if (o) fprintf(tf, "%08x\t%s\t%016llx\t%016llx\t%016llx\n", o->key32, all[i]->compute ? "cs" : all[i]->mesh ? "ms" : "vs",
                     (unsigned long long)g[0], (unsigned long long)g[1], (unsigned long long)g[2]);
    }
  if (tf) fclose(tf);
  LiveWork w = {.d = j.d, .all = all, .gen = j.gen, .n = n};
  pthread_t th[LIVE_JOBS];
  uint32_t nth = 0;
  while (nth < LIVE_JOBS - 1u && !pthread_create(&th[nth], NULL, liveWorker, &w)) nth++;
  liveWorker(&w);
  for (uint32_t i = 0; i < nth; i++) pthread_join(th[i], NULL);
  back = atomic_load(&w.back); built = atomic_load(&w.built); failed = atomic_load(&w.failed);
  free(all);
  fprintf(stderr, "[SHADER_LIVE] %u ready: %u pipelines have the new shader, %u failed, %u put back%s, %.2f s\n", j.gen, built, failed, back,
          j.gen && !built ? " (NOTHING CHANGED)" : "", (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) * 1e-9);
  pthread_mutex_unlock(&g_live_mu);
  atomic_fetch_sub(&g_live_busy, 1);
  return NULL;
}

int gfxShaderLive(void *device, uint32_t gen) {
  if (!device || !liveDir() || !gfxNativeBindEnabled()) return 0;
  LiveJob *j = malloc(sizeof *j);
  pthread_t t;
  if (!j) return 0;
  *j = (LiveJob){device, gen};
  atomic_fetch_add(&g_live_busy, 1);
  if (pthread_create(&t, NULL, liveMain, j)) { atomic_fetch_sub(&g_live_busy, 1); free(j); return 0; }
  pthread_detach(t);
  return 1;
}
uint32_t gfxShaderLiveBusy(void) { return atomic_load(&g_live_busy); }
// After pso_quiesced is set: returns once no job runs any more.
void gfxShaderLiveStop(void) {
  pthread_mutex_lock(&g_live_mu);
  pthread_mutex_unlock(&g_live_mu);
  GfxPso *v[sizeof g_live_rt / sizeof g_live_rt[0]];
  pthread_mutex_lock(&g_live_rt_mu);
  const uint32_t n = g_live_nrt;
  memcpy(v, g_live_rt, n * sizeof *v);
  g_live_nrt = 0;
  pthread_mutex_unlock(&g_live_rt_mu);
  for (uint32_t i = 0; i < n; i++) gfxLifeDrop(&v[i]->o);
}
