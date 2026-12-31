// CPU test: a draw waits for an early DirectStorage upload whose bytes the game has already been told of.
//
// Real: dstorage.c, all of gfx (command queue, descriptors, resources), the texture memory owner with xn_tm_game.c and its write guard
// (xn_tm_guard.c), the old store and exec.c. Stand-ins: guest memory (its pages, write protection and brackets), the shader compiler, the
// Metal half of the executor (textures, rows, pipelines have no Metal object) and the device, which keeps the tickets and what each waits
// for. Nothing here touches the GPU.
//
// The game's calls, in its order, and where the app has them:
//   1  CreatePlacedResourceX, CreateShaderResourceView, CopyDescriptors: T is shown, one draw has filled it      gfx_resource.c, gfx_desc.c
//   2  EnqueueRequest(T), EnqueueStatus(S1), EnqueueRequest(U), EnqueueStatus(S2), Submit        xnative_run.m com_dispatch_dstorage 3, 4, 6
//   3  a worker writes T's bytes through ds_mem_begin; the guard reports the write                      xnative_run.m ds_mem_begin, mem.h
//   4  S1 is published without the hook, for U is still under way                                          dstorage.c ds_retire_fifo_locked
//   5  the game asks IsComplete(S1), gets 1; that brings back what was left out so far: nothing          xnative_run.m IDStorageStatus 3
//   6  the slot is written, in the cases where it is not T's already                                    gfx_desc.c, or the game's own copy
//   7  U is written; before S2 is published the hook uploads T early                 xnative_run.m ds_on_batch_complete, xnTmGameEarly
//   8  ExecuteCommandLists with a dispatch that reads the slot: the queue's own sync, then the work                     gfx_queue.c execute
// The game has asked about S1 only, so nothing brings T's ticket back between 7 and 8, unless the draw waits for it by itself.
//
//   slot      T's slot shows it all along
//   words     6 is the game's own copy of the words from a heap that no shader sees
//   gap       6 is CopyDescriptors, and 3 to 7 happen while it waits for another texture (placeOwnLocked) after it has looked at T
//   cpu       no request for T at all: the game writes its bytes itself, and another request's hook uploads them
//   polled    as slot, and the game asks about S2 too before it draws: right without the rule as well
//   bound     as slot, but the shader names the slot itself. Then exec_metal.m looks at its row while it binds (nb_on_view_row,
//             note_obj_hw2_upload) and has the commit wait for the ticket: right without the rule as well. The device here does the same.
// In the other cases the shader works out the slot, as the reflection rays do: nothing on the CPU knows which row it reads.
//
//   test_early_seen          every draw must be sure to find the new bytes
//   test_early_seen --neg    linked with an exec that leaves such tickets out: all but the last two must be wrong, or the test cannot tell
#include "mem.h"
// These of the harness know only its 64 pages.
#define memHostRead harness_host_read
#define memGpuMap harness_gpu_map
#define memPageAt harness_page_at
#define memGpuAddr harness_gpu_addr
#define memGpuEnded harness_gpu_ended
#define main map_busy_main
#include "test_map_busy_deadlock.c"
#undef main
#undef memHostRead
#undef memGpuMap
#undef memPageAt
#undef memGpuAddr
#undef memGpuEnded
#include <sys/mman.h>
#include <sys/wait.h>
#include "exec_upload.h"
#include "gfx_internal.h"
#include "gfx_mock.h"
#include "gpu_abi.h"
#include "xn_prof.h"
#include "xn_tm_game.h"
#include "xnative_dstorage.h"

#define C(o, m, ...) (o)->v->m((o), ##__VA_ARGS__)
enum { ROWS = 256, SLOTS = 16, VIEWS_T = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, LIMIT_MS = 5000 };
enum { OLD = 0x11, NEW = 0x22, OTHER = 0x33 };
enum { T_AT = 0, X_AT = 8, Y_AT = 16, U_AT = 24, T_SRC = 32, U_SRC = 40, ROOM = 8 };   // guest pages of the harness
#define VA_OF(page) (MOCK_VA_BASE + (uint64_t)(page) * MEM_PAGE)
static int until(int (*f)(void)) {
  for (const uint64_t t0 = now_ns(); now_ns() - t0 < LIMIT_MS * 1000000ull; usleep(100)) if (f()) return 1;
  return 0;
}

// guest memory: the harness's pages for textures and streamed bytes, and an arena at its real address for heaps and lists
enum { ARENA_PAGES = 4096 };
#define ARENA_BYTES ((uint64_t)ARENA_PAGES * MEM_PAGE)
static uint64_t arena;
static uint32_t arena_used;   // pages; nothing is handed out twice
static void arena_up(void) {
  for (int i = 1; !arena && i < 120; i++) {
    void *p = mmap((void *)(uintptr_t)(MEM_LO + ((uint64_t)i << 32)), ARENA_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) continue;
    const uint64_t at = (uint64_t)(uintptr_t)p;
    if (at >= MEM_LO + (1ull << 32) && at + ARENA_BYTES <= MEM_HI && !(at & (MEM_PAGE - 1))) arena = at;
    else munmap(p, ARENA_BYTES);
  }
  CHECK(arena, "no room for the arena in the title's range");
}
static int in_arena(uint64_t va, uint64_t n) { return arena && va >= arena && n <= ARENA_BYTES && va - arena <= ARENA_BYTES - n; }
Mem *memCreate(void *device, MemErr *why) { (void)device; if (why) *why = MEM_FULL; return NULL; }
void memDestroy(Mem *m) { (void)m; }
MemErr memReserve(Mem *m, uint64_t va, uint64_t n, uint64_t align, uint64_t lo, uint64_t hi, uint64_t *out) {
  (void)lo; (void)hi;
  CHECK(!va && n && !(n % MEM_PAGE) && align >= MEM_PAGE, "memReserve");
  pthread_mutex_lock(&m->mu);
  const uint32_t step = (uint32_t)(align / MEM_PAGE), first = (arena_used + step - 1) / step * step;
  const int ok = first + n / MEM_PAGE <= ARENA_PAGES;
  if (ok) { *out = arena + (uint64_t)first * MEM_PAGE; arena_used = first + (uint32_t)(n / MEM_PAGE); }
  pthread_mutex_unlock(&m->mu);
  return ok ? MEM_OK : MEM_FULL;
}
MemErr memRelease(Mem *m, uint64_t va, uint64_t n) { (void)m; (void)va; (void)n; return MEM_OK; }
MemErr memCommit(Mem *m, uint64_t va, uint64_t n, uint32_t r, int gpu) { (void)m; (void)va; (void)n; (void)r; (void)gpu; return MEM_OK; }   // zero from mmap
MemErr memDecommit(Mem *m, uint64_t va, uint64_t n) { (void)m; (void)va; (void)n; return MEM_OK; }
MemErr memProtect(Mem *m, uint64_t va, uint64_t n, uint32_t r, uint32_t *old) { (void)m; (void)va; (void)n; (void)r; if (old) *old = MEM_R | MEM_W; return MEM_OK; }
uint32_t memPageAt(Mem *m, uint64_t va) { return in_arena(va, 1) ? MOCK_NPAGES + (uint32_t)((va - arena) / MEM_PAGE) : harness_page_at(m, va); }
uint64_t memGpuAddr(Mem *m, uint64_t va, uint64_t n) { return in_arena(va, n) ? va : harness_gpu_addr(m, va, n); }
MemErr memGpuMap(Mem *m, uint64_t va, const uint32_t *pages, uint32_t n, uint64_t before) { return in_arena(va, 1) ? MEM_OK : harness_gpu_map(m, va, pages, n, before); }
static _Atomic uint64_t frontier;
uint64_t memGpuFrontier(Mem *m) { (void)m; return atomic_load(&frontier); }
void memGpuEnded(Mem *m, uint64_t ticket, int failed) { harness_gpu_ended(m, ticket, failed); if (ticket > atomic_load(&frontier)) atomic_store(&frontier, ticket); }
// The guard of mem.h: a part is protected until a write asks; whoever protects one waits for the writes under way in its page.
static struct { MemGuardTouch touch; void *ctx; uint8_t shut[MOCK_NPAGES]; uint32_t rev[MOCK_NPAGES], writes[MOCK_NPAGES]; uint64_t asked; } guard;
static pthread_mutex_t guard_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t guard_cv = PTHREAD_COND_INITIALIZER;
void memSetGuard(Mem *m, MemGuardTouch touch, MemGuardFresh fresh, void *ctx) {
  (void)m; (void)fresh;
  pthread_mutex_lock(&guard_mu);
  guard.touch = touch; guard.ctx = ctx; memset(guard.shut, 0, sizeof guard.shut);
  pthread_mutex_unlock(&guard_mu);
}
MemErr memGuardProtect(Mem *m, const uint32_t (*arm)[2], uint32_t n) {
  (void)m;
  pthread_mutex_lock(&guard_mu);
  for (uint32_t i = 0; i < n; i++) {
    const uint32_t p = arm[i][0];
    if (p >= MOCK_NPAGES) continue;
    guard.shut[p] |= (uint8_t)arm[i][1]; guard.rev[p]++;
    while (guard.writes[p]) pthread_cond_wait(&guard_cv, &guard_mu);
  }
  pthread_mutex_unlock(&guard_mu);
  return MEM_OK;
}
static void write_begin(uint32_t page, uint32_t parts) {
  pthread_mutex_lock(&guard_mu);
  for (uint32_t left; (left = guard.shut[page] & parts) && guard.touch;) {
    const uint32_t part = (uint32_t)__builtin_ctz(left), rev = guard.rev[page];
    pthread_mutex_unlock(&guard_mu);
    const uint32_t may = guard.touch(guard.ctx, page, part) | 1u << part;
    pthread_mutex_lock(&guard_mu);
    guard.asked++;
    if (guard.rev[page] == rev) guard.shut[page] &= (uint8_t)~may;
  }
  guard.writes[page]++;
  pthread_mutex_unlock(&guard_mu);
}
static __thread struct { uint64_t va, n; } writing[8];   // this thread's brackets for writing; memHostEnd is not told the kind
void *memHostBegin(Mem *m, uint64_t va, uint64_t n, uint32_t access, uint64_t *bad) {
  if (in_arena(va, n)) return (void *)(uintptr_t)va;
  if (!n || va < MOCK_VA_BASE || va + n > VA_OF(MOCK_SLOTS)) { if (bad) *bad = va; return NULL; }
  for (uint64_t p = va & ~0x3fffull; p < va + n; p += 0x4000)   // the old store first, as mem.m asks it
    if (!mock_mem_fault(m, memGpuPageAt(m, p), p >> 14 & 3, access, p > va ? p : va, 1, 0)) { if (bad) *bad = p; return NULL; }
  if (access & MEM_W) {
    int k = 0;
    while (k < 8 && writing[k].n) k++;
    CHECK(k < 8, "too many brackets");
    writing[k].va = va; writing[k].n = n;
    for (uint32_t page = va_slot(va); page <= va_slot(va + n - 1); page++) {
      uint32_t parts = 0;
      for (uint32_t q = 0; q < 4; q++) if (VA_OF(page) + q * 0x4000ull < va + n && VA_OF(page) + (q + 1) * 0x4000ull > va) parts |= 1u << q;
      write_begin(page, parts);
    }
  }
  return (uint8_t *)m->page_data + (va - MOCK_VA_BASE);
}
void memHostEnd(Mem *m, uint64_t va, uint64_t n) {
  (void)m;
  for (int k = 0; k < 8; k++) {
    if (!n || writing[k].va != va || writing[k].n != n) continue;
    writing[k].n = 0;
    pthread_mutex_lock(&guard_mu);
    for (uint32_t page = va_slot(va); page <= va_slot(va + n - 1); page++) guard.writes[page]--;
    pthread_cond_broadcast(&guard_cv);
    pthread_mutex_unlock(&guard_mu);
    return;
  }
}
int memHostRead(Mem *m, uint64_t va, void *out, uint64_t n, uint64_t *bad) {
  if (!n) return 1;
  const void *p = memHostBegin(m, va, n, MEM_R, bad);
  if (!p) return 0;
  memcpy(out, p, n);
  memHostEnd(m, va, n);
  return 1;
}
int memHostWrite(Mem *m, uint64_t va, const void *src, uint64_t n, uint64_t *bad) {
  if (!n) return 1;
  void *p = memHostBegin(m, va, n, MEM_W, bad);
  if (!p) return 0;
  memcpy(p, src, n);
  memHostEnd(m, va, n);
  return 1;
}

// the Metal half of the executor. A texture has its storage from the start: in the game T has it since its first upload
static int an_object;
static ExecHandle add(Exec *e, ExecObject o) {
  const ExecHandle h = execAdd(e, &o);
  if (h) execObject(h)->self_handle = h;
  return h;
}
ExecHandle execTexture(Exec *e, const ExecTextureDesc *d) {
  return add(e, (ExecObject){.kind = EXEC_TEXTURE, .format = d->format, .type = d->type, .width = d->width, .height = d->height, .depth = d->depth ? d->depth : 1, .levels = d->levels,
                             .slices = d->slices ? d->slices : 1, .samples = d->samples ? d->samples : 1, .usage = d->usage, .object = &an_object});
}
ExecHandle execTextureLazy(Exec *e, const ExecTextureDesc *d) { return execTexture(e, d); }
ExecHandle execTextureLazyByLevel(Exec *e, const ExecTextureDesc *d) { (void)e; (void)d; return 0; }
ExecHandle execTextureViewTyped(Exec *e, ExecHandle of, uint32_t format, uint32_t type, uint32_t level, uint32_t levels, uint32_t slice, uint32_t slices) {
  const ExecObject *p = execObject(of);
  if (!p) return 0;
  return add(e, (ExecObject){.kind = EXEC_TEXTURE, .format = format, .type = type == ~0u ? p->type : type, .width = p->width >> level ? p->width >> level : 1, .height = p->height >> level ? p->height >> level : 1,
                             .depth = 1, .levels = levels, .slices = slices, .samples = p->samples, .usage = p->usage, .view = 1, .parent = p->view ? p->parent : of, .base_level = level, .base_slice = slice, .object = &an_object});
}
int execViewRow(Exec *e, uint32_t row, uint32_t gen, ExecHandle r, ExecHandle w, uint32_t w1, uint32_t w3) {   // the order of exec_metal.m
  (void)gen; (void)w1; (void)w3;
  if (r) execMarkRowPublished(e, r);
  if (w) execMarkRowPublished(e, w);
  return execRowTake(e, row);
}
int execHasPackedShader(Exec *e, uint64_t guest_hash) { (void)e; (void)guest_hash; return 0; }
void execWireShader(Exec *e, const void *lib, size_t bytes, uint64_t plan) { (void)e; (void)lib; (void)bytes; (void)plan; }
int execPackHasMasked(Exec *e, uint64_t guest_hash) { (void)e; (void)guest_hash; return 0; }   // no shader pack here
#include "pso_engine_stubs.h"
ExecHandle execPipelineEx(Exec *e, const ExecPipelineDesc *d, ExecPipeOutcome *out, char why[160]) {
  (void)why;
  if (out) *out = EXEC_PIPE_OUTCOME_COMPILED;
  return add(e, (ExecObject){.kind = EXEC_PIPE_COMPUTE, .group = {d->group[0], d->group[1], d->group[2]}, .guest_group = {d->group[0], d->group[1], d->group[2]}});
}
ExecHandle execPipeline(Exec *e, const ExecPipelineDesc *d, char why[160]) { return execPipelineEx(e, d, NULL, why); }
Exec *execCreate(void *device, Mem *m, const ExecConfig *c, ExecErr *why) { (void)device; (void)m; (void)c; (void)why; return NULL; }
ExecErr execSamplerRow(Exec *e, uint32_t row, const uint32_t w[4], char why[96]) { (void)e; (void)row; (void)w; (void)why; return EXEC_OK; }
int execCacheCounters(Exec *e, uint64_t out[7]) { (void)e; memset(out, 0, 7 * sizeof *out); return 0; }
void execCacheFlush(Exec *e) { (void)e; }
void execInstallFallbackPipe(Exec *e, ExecHandle a, ExecHandle b) { (void)e; (void)a; (void)b; }
void execInstallSpecializedPipe(Exec *e, ExecHandle a, ExecHandle b, const void *p) { (void)e; (void)a; (void)b; (void)p; }
void execSetNativeBindHooks(Exec *e, ExecNbFallbackFn f, ExecNbSpecReqFn s, void *ud) { (void)e; (void)f; (void)s; (void)ud; }
unsigned execPackClassSpecKeepMask(Exec *e, ExecHandle h, int cs) { (void)e; (void)h; (void)cs; return 0; }
void execLeftBoundAdd(Exec *e, const ExecConvert *j, uint64_t va, uint64_t n) { (void)e; (void)j; (void)va; (void)n; }
void execLevelsDue(Exec *e, uint32_t (*fn)(void *, uint32_t), void *ctx) { (void)e; (void)fn; (void)ctx; }
void execLevelsStats(Exec *e, ExecLevelsStats *out) { (void)e; memset(out, 0, sizeof *out); }
void execPlacesLook(Exec *e) { (void)e; }
int execPlacesStart(Exec *e) { (void)e; return 0; }
void execTexturePlace(ExecHandle h) { (void)h; }
void execTextureTellPlace(Exec *e, ExecHandle h) { (void)e; (void)h; }
void execTextureFirst(Exec *e, ExecHandle h, uint32_t first, int raise) { (void)e; (void)h; (void)first; (void)raise; }
uint32_t execTextureHeld(ExecHandle h) { (void)h; return UINT32_MAX; }
void execTextureId(ExecHandle h, uint32_t id) { (void)h; (void)id; }
int execTextureIsLazy(ExecHandle h) { (void)h; return 0; }
int execTextureMaterialize(Exec *e, ExecHandle h) { (void)e; (void)h; return 1; }
int execTextureEnsureUsage(Exec *e, ExecHandle h, uint32_t u) { (void)e; (void)h; (void)u; return 1; }
void execTextureGameWrites(Exec *e, ExecHandle h) { (void)e; (void)h; }
void execStageOwnWrites(Exec *e, int on) { (void)e; (void)on; }
int execStorageRelease(Exec *e, ExecHandle h) { (void)e; (void)h; return 0; }
int execRowChanging(Exec *e, uint32_t row, uint32_t gen) { (void)e; (void)row; (void)gen; return 0; }
int execRowSettled(Exec *e, uint32_t row, uint32_t gen) { (void)e; (void)row; (void)gen; return 1; }
int execRowLate(Exec *e, uint32_t row, uint32_t gen) { (void)e; (void)row; (void)gen; return 0; }
int execRowLateBlack(Exec *e, uint32_t row, uint32_t gen, uint32_t old_row, uint32_t old_gen, int how) { (void)e; (void)row; (void)gen; (void)old_row; (void)old_gen; (void)how; return 0; }
void execRowLateNote(Exec *e, uint32_t row, uint32_t gen, uint32_t old_row, uint32_t old_gen, uint64_t slot) { (void)e; (void)row; (void)gen; (void)old_row; (void)old_gen; (void)slot; }
uint32_t g_xn_levels_check;
// The shader compiler of gfx_mock_backend.c, for its container.
ShaderErr shaderCompile(const uint8_t *g, size_t n, const ShaderCompileOpts *opt, ShaderOutput *o) {
  (void)opt;
  MockShader h;
  memset(o, 0, sizeof *o);
  if (n < sizeof h) return SHADER_BAD_INPUT;
  memcpy(&h, g, sizeof h);
  if (h.magic != MOCK_SHADER_MAGIC) return SHADER_BAD_INPUT;
  o->reflect.stage = (ShaderStage)h.stage; o->reflect.simd_width = 32; memcpy(o->reflect.group, h.group, 12);
  o->reflect.user_words = h.user_words;
  o->ir_len = 64; o->ir_bytes = calloc(1, 64);
  return SHADER_OK;
}
ShaderErr shaderCompileBound(const uint8_t *g, size_t n, const ShaderCompileOpts *opt, const void *proof, ShaderOutput *o) { (void)proof; return shaderCompile(g, n, opt, o); }
void shaderFree(ShaderOutput *o) { free(o->ir_bytes); o->ir_bytes = NULL; }
void gpuc2VariantProofDigest(const void *p, const void *vp, uint8_t out[32]);
void gpuc2VariantProofDigest(const void *p, const void *vp, uint8_t out[32]) { (void)p; (void)vp; if (out) memset(out, 0, 32); }

// the device: what each ticket does and waits for. While `hold` is set a ticket goes on running until release()
typedef struct { uint64_t t, wait[EXEC_HW_QUEUES]; uint32_t hw, draws; int fills_t, fills_x, committed, ended; uint8_t value; } Ticket;
static Ticket tk[256];
static uint32_t ntk;
static int hold, bound;
static pthread_mutex_t tk_mu = PTHREAD_MUTEX_INITIALIZER;
static Harness *H;
static ID3D12Device2 *dev;
static XnTmGame *owner;
static ID3D12Resource *T, *X, *Y;
static uint32_t handle_of(ID3D12Resource *r) { return r ? ((const GfxResource *)r)->tex : 0; }

static void d_begin(void *self, uint32_t hw, uint64_t ticket, int barrier, const uint64_t wait[EXEC_HW_QUEUES]) {
  m_begin(self, hw, ticket, barrier, wait);
  pthread_mutex_lock(&tk_mu);
  CHECK(ntk < 256, "too many tickets");
  Ticket *k = &tk[ntk++];
  *k = (Ticket){.t = ticket, .hw = hw};
  memcpy(k->wait, wait, sizeof k->wait);
  pthread_mutex_unlock(&tk_mu);
}
static int d_jobs(void *self, const ExecConvert *j, uint32_t n) {
  pthread_mutex_lock(&tk_mu);
  Ticket *k = &tk[ntk - 1];
  for (uint32_t i = 0; i < n; i++) {
    if (j[i].to_title) continue;
    if (j[i].texture == handle_of(T)) { k->fills_t = 1; k->value = ((const uint8_t *)H->mem.page_data)[j[i].va - MOCK_VA_BASE]; }
    if (j[i].texture == handle_of(X)) k->fills_x = 1;
  }
  pthread_mutex_unlock(&tk_mu);
  return m_jobs(self, j, n);
}
static int d_jobs_multi(void *self, const ExecConvert *j, uint32_t n, const uint32_t *ends, uint32_t nitems, uint8_t *failed) {
  (void)ends; (void)nitems; (void)failed;
  return d_jobs(self, j, n);
}
static void d_ops(void *self, const ExecStream *s, const ExecEncoder *enc, uint32_t nenc, uint32_t from, uint32_t to, uint32_t q, uint64_t num) {
  uint64_t ev = 0;   // exec_metal.m note_obj_hw2_upload, and its commit: need_ev[2] = needHw2Ev
  if (bound && q != EXEC_MAINT_QUEUE) ev = atomic_load(&execObject(handle_of(T))->last_upload_hw2_ev);
  if (ev <= execEnded(((MockDev *)self)->e)) ev = 0;
  pthread_mutex_lock(&tk_mu);
  Ticket *k = &tk[ntk - 1];
  for (uint32_t i = from; i < to; i++) if (s->ops[i].op == EXEC_OP_DISPATCH) { k->draws++; if (ev > k->wait[2]) k->wait[2] = ev; }
  pthread_mutex_unlock(&tk_mu);
  m_ops(self, s, enc, nenc, from, to, q, num);
}
static int d_commit_checked(void *self) {
  pthread_mutex_lock(&tk_mu);
  Ticket *k = &tk[ntk - 1];
  const uint64_t t = k->t;
  pthread_mutex_unlock(&tk_mu);
  if (!execCommitTryBegin(((MockDev *)self)->e, t)) { execTicketEnded(((MockDev *)self)->e, t, 1, "halted", 0, 0); return 0; }
  execCommitEnd(((MockDev *)self)->e);
  pthread_mutex_lock(&tk_mu);
  k->committed = 1;
  const int now = !hold;
  if (now) k->ended = 1;
  pthread_mutex_unlock(&tk_mu);
  if (now) execTicketEnded(((MockDev *)self)->e, t, 0, NULL, 0, 0);
  return 1;
}
static void d_commit(void *self) { (void)d_commit_checked(self); }
static uint32_t d_range_alias(void *self, uint64_t va, uint64_t n) { (void)self; (void)va; (void)n; return 0; }
static uint32_t d_gpu_page_at(void *self, uint64_t va) { return memGpuPageAt(((MockDev *)self)->mem, va); }
static void release(uint64_t upto) {   // what still runs ends, in order
  for (uint32_t i = 0;; i++) {
    pthread_mutex_lock(&tk_mu);
    const int more = i < ntk, due = more && tk[i].committed && !tk[i].ended && tk[i].t <= upto;
    const uint64_t t = more ? tk[i].t : 0;
    if (due) tk[i].ended = 1;
    pthread_mutex_unlock(&tk_mu);
    if (!more) return;
    if (due) execTicketEnded(H->exec, t, 0, NULL, 0, 0);
  }
}
static void set_hold(int on) { pthread_mutex_lock(&tk_mu); hold = on; pthread_mutex_unlock(&tk_mu); }
static int find(Ticket *out, int kind) {   // the newest committed one. 0: fills T with the new bytes, 1: fills X and still runs, 2: a draw
  int found = 0;
  pthread_mutex_lock(&tk_mu);
  for (uint32_t i = ntk; i-- && !found;)
    if (tk[i].committed && (kind == 0 ? tk[i].fills_t && tk[i].value == NEW : kind == 1 ? tk[i].fills_x && !tk[i].ended : tk[i].draws != 0)) { *out = tk[i]; found = 1; }
  pthread_mutex_unlock(&tk_mu);
  return found;
}
static uint32_t draws(void) {
  uint32_t n = 0;
  pthread_mutex_lock(&tk_mu);
  for (uint32_t i = 0; i < ntk; i++) if (tk[i].committed) n += tk[i].draws;
  pthread_mutex_unlock(&tk_mu);
  return n;
}
static int t_filled(void) { Ticket k; return find(&k, 0); }
static int x_filled(void) { Ticket k; return find(&k, 1); }

static void on_ended(void *ctx, uint64_t ticket, int failed) { (void)ctx; if (dev) gfxEnded(dev, ticket, failed); }   // xnative_run.m on_exec_ended
static void on_gfx_fault(void *ctx, const char *name, const char *detail) { (void)ctx; CHECK(0, "gfx fault %s: %s", name, detail); }
static void engine(void) {   // harness_init with three hardware queues, then the app's order: store, executor, owner, gfx
  H = calloc(1, sizeof *H);
  CHECK(H, "memory");
  arena_up();
  mock_mem_init(&H->mem);
  pthread_mutex_init(&H->dev.mu, NULL);
  pthread_cond_init(&H->dev.cv, NULL);
  H->dev.mem = &H->mem;
  H->tex = texCreate(&H->mem);
  CHECK(H->tex, "texCreate");
  const ExecDev d = {.self = &H->dev, .queue = (void *)0x1, .hw_queues = EXEC_HW_QUEUES, .begin = d_begin, .sync_hw = m_sync_hw, .jobs = d_jobs, .jobs_multi = d_jobs_multi, .ops = d_ops,
                     .present = m_present, .commit = d_commit, .commit_checked = d_commit_checked, .abort_ticket = m_abort_ticket, .post = m_post, .show = m_show, .present2 = m_present2, .show2 = m_show2,
                     .drop = m_drop, .row = m_row, .read = m_read, .read_out = m_read_out, .faults = m_faults, .cancel_maps = m_cancel_maps, .destroy = m_destroy,
                     .range_alias = d_range_alias, .gpu_page_at = d_gpu_page_at};
  const ExecConfig c = {.queues = 4, .view_rows = ROWS, .sampler_rows = 32, .fault = h_on_fault, .ended = on_ended, .mapped = h_on_mapped, .premap = h_on_premap, .ctx = H, .clock_hz = 1000000000ull};
  ExecErr err = EXEC_OK;
  H->exec = execMake(&d, &H->mem, &c, &err);
  CHECK(H->exec && err == EXEC_OK, "execMake %d", err);
  H->dev.e = H->exec;
  texSetRun(H->tex, h_on_tex_run, H);
  texSetRbEpoch(H->tex, h_on_rb_epoch, H);
  owner = xnTmGameCreate(&H->mem, H->tex, H->exec, ROWS);
  CHECK(owner, "no owner");
  const GfxConfig g = {.fault = on_gfx_fault, .queues = 4, .view_rows = ROWS, .sampler_rows = 32, .timestamp_hz = 1000000000ull};
  CHECK(gfxCreateDevice(&H->mem, H->tex, H->exec, &g, &IID_ID3D12Device2, (void **)&dev) == S_OK, "gfxCreateDevice");
  gfxOwnRows(dev, 1);   // the default mode, shared-all
}

// the game's calls to gfx
typedef struct { ID3D12DescriptorHeap *h; uint64_t at; } Heap;
static Heap V, W;   // the one the shaders read; one that only the CPU sees: slot 0 T, 1 X, 2 Y
static ID3D12CommandQueue *queue;
static ID3D12RootSignature *root;
static ID3D12PipelineState *pipe_;
static D3D12_CPU_DESCRIPTOR_HANDLE slot(const Heap *h, uint32_t i) { return (D3D12_CPU_DESCRIPTOR_HANDLE){h->at + 32ull * i}; }
static ID3D12Resource *texture(uint32_t page, uint8_t v) {
  const D3D12_RESOURCE_DESC d = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = 256, .Height = 256, .DepthOrArraySize = 1, .MipLevels = 1, .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc = {1, 0}};
  ID3D12Resource *r = NULL;
  memset(H->mem.page_data[page], v, ROOM * MEM_PAGE);
  CHECK(gfxCreatePlacedResourceAtVa(dev, VA_OF(page), &d, 0, NULL, &IID_ID3D12Resource, (void **)&r) == S_OK, "no texture");
  const GfxResource *g = (const GfxResource *)r;
  CHECK(g->tm_id && g->bytes >= 65536 && g->bytes <= ROOM * MEM_PAGE, "the owner has not taken the texture, or its %llu bytes do not fit the case", (unsigned long long)g->bytes);
  return r;
}
static void heap(Heap *h, int visible) {
  const D3D12_DESCRIPTOR_HEAP_DESC d = {VIEWS_T, SLOTS, visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : 0, 0};
  CHECK(C(dev, CreateDescriptorHeap, &d, &IID_ID3D12DescriptorHeap, (void **)&h->h) == S_OK, "no heap");
  D3D12_CPU_DESCRIPTOR_HANDLE at;
  h->at = C(h->h, GetCPUDescriptorHandleForHeapStart, &at)->ptr;
}
static void copy(uint32_t to, uint32_t from, uint32_t n) { C(dev, CopyDescriptorsSimple, n, slot(&V, to), slot(&W, from), VIEWS_T); }
static void pipeline(void) {
  D3D12_DESCRIPTOR_RANGE range = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0};
  D3D12_ROOT_PARAMETER par = {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, .DescriptorTable = {1, &range}};
  D3D12_ROOT_SIGNATURE_DESC rd = {.NumParameters = 1, .pParameters = &par};
  void *blob = NULL; size_t len = 0;
  CHECK(gfxSerializeRootSignature(&rd, &blob, &len) == S_OK && C(dev, CreateRootSignature, 0, blob, len, &IID_ID3D12RootSignature, (void **)&root) == S_OK, "no root signature");
  free(blob);
  const MockShader cs = {.magic = MOCK_SHADER_MAGIC, .stage = SHADER_STAGE_COMPUTE, .user_words = 1, .group = {8, 8, 1}};
  const D3D12_COMPUTE_PIPELINE_STATE_DESC cd = {root, {&cs, sizeof cs}, 0, {NULL, 0}, 0};
  CHECK(C(dev, CreateComputePipelineState, &cd, &IID_ID3D12PipelineState, (void **)&pipe_) == S_OK, "no pipeline");
}
static uint32_t drawn;
static int all_drawn(void) { return draws() >= drawn; }
static void draw(void) {   // a list whose shader reads slots 0 and 1 of V
  ID3D12CommandAllocator *a = NULL; ID3D12GraphicsCommandList6 *l = NULL;
  CHECK(C(dev, CreateCommandAllocator, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void **)&a) == S_OK &&
        C(dev, CreateCommandList, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, a, NULL, &IID_ID3D12GraphicsCommandList6, (void **)&l) == S_OK, "no list");
  void *heaps[1] = {V.h};
  D3D12_GPU_DESCRIPTOR_HANDLE table;
  C(V.h, GetGPUDescriptorHandleForHeapStart, &table);
  C(l, SetDescriptorHeaps, 1, heaps);
  C(l, SetComputeRootSignature, root);
  C(l, SetPipelineState, pipe_);
  C(l, SetComputeRootDescriptorTable, 0, table);
  C(l, Dispatch, 1, 1, 1);
  CHECK(C(l, Close) == S_OK, "Close");
  void *lists[1] = {l};
  drawn++;
  C(queue, ExecuteCommandLists, 1, lists);
  CHECK(until(all_drawn), "the draw was not handed to the device");
}
static void store(uint32_t page, uint8_t v) {   // the game's own store. In the game its fault asks the same guard
  for (uint32_t p = page; p < page + ROOM; p++) {
    void *b = memHostBegin(&H->mem, VA_OF(p), MEM_PAGE, MEM_W, NULL);
    CHECK(b, "the store");
    memset(b, v, MEM_PAGE);
    memHostEnd(&H->mem, VA_OF(p), MEM_PAGE);
  }
}

// DirectStorage as xnative_run.m wires it
static _Atomic int read_t, read_u;   // the read of its source may end: the file is as slow as the case wants it
static void *s_begin(void *ctx, uint64_t va, uint64_t n, uint32_t access, uint64_t *bad) {   // ds_mem_begin
  (void)ctx;
  _Atomic int *gate = va >= VA_OF(T_SRC) && va < VA_OF(T_SRC + ROOM) ? &read_t : va >= VA_OF(U_SRC) && va < VA_OF(U_SRC + ROOM) ? &read_u : NULL;
  while (gate && !atomic_load(gate)) usleep(100);
  return memHostBegin(&H->mem, va, n, access, bad);
}
static void s_end(void *ctx, uint64_t va, uint64_t n) { (void)ctx; memHostEnd(&H->mem, va, n); }   // ds_mem_end
static void s_event(void *ctx, HANDLE ev) { (void)ctx; (void)ev; execPromoteDsEarlyHw2(H->exec, 1); }   // ds_set_event
static _Atomic uint32_t hooks;
static void s_batch(void *ctx, uint32_t reqs) { (void)ctx; (void)reqs; atomic_fetch_add(&hooks, 1); xnTmGameEarly(owner); }   // ds_on_batch_complete
static IDStorageFactory *factory;
static IDStorageQueue *stream;
static IDStorageStatusArray *status;
static void storage(void) {
  const XnDStorageHostOps ops = {.mem_host_begin = s_begin, .mem_host_end = s_end, .set_event = s_event, .worker_threads = 6, .on_batch_complete = s_batch};
  const DSTORAGE_QUEUE_DESC qd = {.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY, .Capacity = DSTORAGE_MAX_QUEUE_CAPACITY, .Priority = DSTORAGE_PRIORITY_NORMAL, .Name = "early-seen"};
  CHECK(xnativeDStorageCreateFactory(&ops, &IID_IDStorageFactory, (void **)&factory) == S_OK && C(factory, CreateQueue, &qd, &IID_IDStorageQueue1, (void **)&stream) == S_OK &&
        C(factory, CreateStatusArray, 2, "early-seen", &IID_IDStorageStatusArray, (void **)&status) == S_OK, "DirectStorage");
  memset(H->mem.page_data[T_SRC], NEW, ROOM * MEM_PAGE);
  memset(H->mem.page_data[U_SRC], OTHER, ROOM * MEM_PAGE);
}
static void request(uint32_t from, uint32_t to, uint32_t bytes) {
  DSTORAGE_REQUEST r;
  memset(&r, 0, sizeof r);
  r.Options.CompressionFormat = DSTORAGE_COMPRESSION_FORMAT_NONE;
  r.Options.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
  r.Options.DestinationType = DSTORAGE_REQUEST_DESTINATION_MEMORY;
  r.Source.Memory.Source = (const void *)(uintptr_t)VA_OF(from); r.Source.Memory.Size = bytes;
  r.Destination.Memory.Buffer = (void *)(uintptr_t)VA_OF(to); r.Destination.Memory.Size = bytes;
  r.UncompressedSize = bytes;
  C(stream, EnqueueRequest, &r);
}
static int asked;   // the status is_complete asks about
static int is_complete(void) {   // com_dispatch_dstorage, IDStorageStatus 3
  const int c = C(status, IsComplete, (UINT32)asked) != 0;
  if (c) execPromoteDsEarlyHw2(H->exec, 1);
  return c;
}
static void wait_status(int i) { asked = i; CHECK(until(is_complete), "status %d is never published", i); }

// the cases
enum { SLOT, WORDS, GAP, CPU, POLLED, BOUND, CASES };
static const char *const name[CASES] = {"slot", "words", "gap", "cpu", "polled", "bound"};
static void both_requests(void) {   // step 2
  request(T_SRC, T_AT, (uint32_t)((const GfxResource *)T)->bytes);
  C(stream, EnqueueStatus, status, 0);
  request(U_SRC, U_AT, MEM_PAGE);
  C(stream, EnqueueStatus, status, 1);
  C(stream, Submit);
}
static void t_arrives(void) {   // steps 3 to 5
  atomic_store(&read_t, 1);
  wait_status(0);
  CHECK(!atomic_load(&hooks) && !t_filled(), "S1 was not published ahead of the hook, so the case tests nothing");
}
static void u_arrives(void) {   // step 7
  atomic_store(&read_u, 1);
  CHECK(until(t_filled), "the hook did not upload T early");
  CHECK(atomic_load(&hooks) == 1, "%u hooks", atomic_load(&hooks));
}
static _Atomic int in_copy, gap_ok;
static void *meanwhile(void *x) {   // other threads of the game and of DirectStorage, while CopyDescriptors waits for X
  (void)x;
  CHECK(until(x_filled), "X is not uploaded for its descriptor");
  sleep_ms(100);   // the copy goes on from there to its wait
  t_arrives();
  u_arrives();
  atomic_store(&gap_ok, atomic_load(&in_copy));
  Ticket k;
  CHECK(find(&k, 1), "X");
  release(k.t);
  return NULL;
}
static int one(int c) {   // 0: the draw is sure to find the new bytes
  engine();
  heap(&V, 1); heap(&W, 0);
  const D3D12_COMMAND_QUEUE_DESC qd = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(C(dev, CreateCommandQueue, &qd, &IID_ID3D12CommandQueue, (void **)&queue) == S_OK, "no queue");
  pipeline();
  storage();
  // Step 1. gap and words: T is in W only, but the owner knows its view, so the first draw fills it all the same.
  T = texture(T_AT, OLD); X = texture(X_AT, OLD); Y = texture(Y_AT, OLD);
  C(dev, CreateShaderResourceView, T, NULL, slot(&W, 0));
  C(dev, CreateShaderResourceView, X, NULL, slot(&W, 1));
  C(dev, CreateShaderResourceView, Y, NULL, slot(&W, 2));
  if (c != WORDS && c != GAP) copy(0, 0, 1);
  copy(1, 2, 1);
  draw(); draw();
  execDrain(H->exec);
  pthread_mutex_lock(&tk_mu);
  int filled = 0;
  for (uint32_t i = 0; i < ntk; i++) filled |= tk[i].fills_t;
  pthread_mutex_unlock(&tk_mu);
  CHECK(filled, "the first draw did not fill T");
  bound = c == BOUND;
  set_hold(1);
  const uint64_t asked_before = guard.asked;
  if (c == CPU) {
    store(T_AT, NEW);
    request(U_SRC, U_AT, MEM_PAGE);
    C(stream, EnqueueStatus, status, 0);
    C(stream, Submit);
    u_arrives();
  } else if (c == GAP) {
    both_requests();
    draw();                 // reads the slot of X, so that one cannot change under it
    store(X_AT, NEW);
    pthread_t t;
    CHECK(!pthread_create(&t, NULL, meanwhile, NULL), "pthread_create");
    atomic_store(&in_copy, 1);
    copy(0, 0, 2);          // step 6: T into an empty slot, X over Y
    atomic_store(&in_copy, 0);
    pthread_join(t, NULL);
    CHECK(atomic_load(&gap_ok), "the copy did not wait for X, so the case tests nothing");
  } else {
    both_requests();
    t_arrives();
    if (c == WORDS) memcpy((void *)(uintptr_t)V.at, (const void *)(uintptr_t)W.at, 32);   // step 6
    u_arrives();
    if (c == POLLED) wait_status(1);
  }
  CHECK(guard.asked > asked_before, "no write to T or X was reported by the guard");
  Ticket up, d;
  CHECK(find(&up, 0), "T's early upload");
  CHECK(up.hw == 2, "T's early upload ran on hardware queue %u and not on 2, so the case tests nothing", up.hw);
  const uint32_t before = ntk;
  draw();                   // step 8
  CHECK(find(&d, 2) && d.t > up.t && !up.ended, "the draw is not behind the upload that still runs");
  Ticket again;
  CHECK(find(&again, 0) && again.t == up.t, "the draw's own sync uploaded T once more, so the case tests nothing");
  const int waits = d.hw == up.hw || d.wait[up.hw] >= up.t;
  printf("%-7s T's new bytes: ticket %llu on queue %u, still running; the draw: ticket %llu on queue %u, waits on queue 2 up to %llu, %u tickets for it: %s\n", name[c], (unsigned long long)up.t, up.hw,
         (unsigned long long)d.t, d.hw, (unsigned long long)d.wait[2], ntk - before, waits ? "it finds the new bytes" : "IT MAY READ T BEFORE THEY ARE THERE");
  fflush(stdout);
  set_hold(0);
  release(UINT64_MAX);
  CHECK(!atomic_load(&H->dev.faults), "%u executor faults", atomic_load(&H->dev.faults));
  return !waits;
}
int main(int argc, char **argv) {
  const int neg = argc > 1 && !strcmp(argv[1], "--neg");
  int bad = 0;
  for (int c = 0; c < CASES; c++) {
    fflush(stdout);
    const pid_t p = fork();   // a case for itself: the engine's globals are fresh, and nothing has to be taken down
    if (!p) _exit(one(c));
    int st = 0;
    if (p < 0 || waitpid(p, &st, 0) != p) { printf("FAIL test_early_seen: fork\n"); return 2; }
    if (!WIFEXITED(st) || WEXITSTATUS(st) > 1) { printf("FAIL test_early_seen: %s could not be played\n", name[c]); return 2; }   // never counts as a fault found
    const int wrong = WEXITSTATUS(st), want = neg && c < POLLED;
    if (wrong != want) { printf("FAIL test_early_seen: %s is %s\n", name[c], wrong ? "wrong" : "right, although such tickets are left out"); bad++; }
  }
  printf("%s test_early_seen%s: %d of %d cases not as wanted\n", bad ? "FAIL" : "PASS", neg ? " --neg" : "", bad, CASES);
  return bad != 0;
}

// AS_CHECK (src/exec/exec_as_check.inc) is off here: gfx_queue.c only names these.
uint32_t g_xn_as_check;
void execAsHomeNote(const XnAsHomeJob *j, uint32_t n) { (void)j; (void)n; }
