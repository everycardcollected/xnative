// The recorder reads title memory next to a texture's metadata whose newest bytes are on the GPU. hostRead aborts there ("tex: abort metadata-read").
// rt_wt_peek must not, and must not even ask the texture store. Real memory and texture code, the runtime's own xnative_waketrace.inc. CPU only: no
// Metal device.
#include "../../src/mem/mem.m"
#include "tex.h"
#include "xn_waketrace.h"
#include <assert.h>
#include <sys/wait.h>

typedef struct { int unused; } HostRt;
typedef struct { uint64_t title_base; void *glue; Mem *mem; struct { uint64_t entry_va, start_arg; } live_thrs[1]; } XnRuntime;
static _Thread_local void *tls_cpu_ctx;
static _Thread_local int tls_thr_slot = -1;
static Mem *m;
static HostRt *m30GlueHostRt(void *g) { return g; }
#define hostRead wt_host_read   // mem.m, included above, has one of its own
static int hostRead(HostRt *h, uint64_t va, void *to, uint64_t n) { (void)h; return !memHostRead(m, va, to, n, NULL); }
static uint32_t osGetCurrentThreadId(void) { return 7; }
static bool xnRepoPath(char *out, size_t n, const char *rel) { (void)out; (void)n; (void)rel; return false; }
static void rt_log(const char *f, ...) { (void)f; }
#include "../../src/app/xnative_waketrace.inc"

enum { NG = 768, AT = 700 };                       // pages of title memory; the texture's first
static uint64_t none(void *ctx, const GpuConvertJob *jobs, uint32_t n) { (void)ctx; (void)jobs; (void)n; return 1; }

// How a child that reads with hostRead ends: 0 read, 1 refused, 2 the abort.
static int old_way(uint64_t va, uint64_t n) {
  int fd[2];
  assert(!pipe(fd));
  fflush(NULL);
  const pid_t c = fork();
  assert(c >= 0);
  if (!c) {
    char b[1024];
    dup2(fd[1], 2);
    _exit(hostRead(NULL, va, b, n));
  }
  close(fd[1]);
  char said[256] = "";
  const ssize_t got = read(fd[0], said, sizeof said - 1);
  (void)got;
  close(fd[0]);
  int st;
  assert(waitpid(c, &st, 0) == c);
  if (WIFSIGNALED(st)) { assert(WTERMSIG(st) == SIGABRT && strstr(said, "tex: abort metadata-read")); return 2; }
  return WEXITSTATUS(st);
}

int main(void) {
  alarm(60);
  m = calloc(1, sizeof *m);
  m->lock = OS_UNFAIR_LOCK_INIT;
  static uint32_t cpu[NG], gpu[NG], head[NG], rev[NG * 4];
  static uint8_t taken[NG], flags[NG], lacks[NG * 4], units[NG * 16];
  for (uint32_t i = 0; i < NG; i++) { cpu[i] = gpu[i] = i + 1; taken[i] = 1; }
  memset(units, U_ON | MEM_R | MEM_W, sizeof units);
  Extent ext = {.base = mmap(NULL, (size_t)NG * MEM_PAGE, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0)};
  assert(ext.base != MAP_FAILED);
  m->ext = &ext; m->ext_pages = NG; m->unit = units; m->cpu = cpu; m->gpu = gpu; m->head = head;
  m->rev = rev; m->taken = taken; m->flags = flags; m->lacks = lacks;

  Tex *tex = texCreate(m);
  texSetRun(tex, none, NULL);
  uint64_t meta = 0;
  for (uint32_t mode = 0; mode < 64 && !meta; mode++) {   // a render target with colour metadata beside its texels
    TexDesc d = {.format = 28, .dimension = 2, .width = 256, .height = 256, .depth = 1, .levels = 1, .slices = 1, .samples = 1,
                 .mode = mode < 63 ? mode : TEX_MODE_NONE, .flags = 1};
    TexLayout l;
    char why[96];
    if (texLayout(&d, &l, why) != TEX_OK || l.bytes > (uint64_t)(NG - AT - 1) * MEM_PAGE) continue;
    TexId id = 0;
    const uint64_t va = MEM_LO + (uint64_t)AT * MEM_PAGE;
    if (texAdd(tex, &d, va, 1 + mode, 0, 1, &id) != TEX_OK) continue;
    texGpuWroteArea(tex, id, NULL, 1, 0);
    for (uint64_t a = va; a < va + l.bytes && !meta; a += HP)
      if ((lacks[(a - MEM_LO) / HP] & MEM_R) && old_way(a, 8) == 2) meta = a;
    if (meta) printf("mode %u: %llu bytes, metadata only from +%#llx\n", mode, (unsigned long long)l.bytes, (unsigned long long)(meta - va));
    else texRemove(tex, id, 0);
  }
  assert(meta);

  // A thread that waits near the end of its stack: 512 bytes that begin before the metadata and end in it.
  char *raw = ext.base + (meta - MEM_LO);
  for (int i = -512; i < 512; i++) raw[i] = (char)(i * 7 + 3);
  assert(old_way(meta - 64, 512) == 2);
  XnRuntime rt = {.mem = m, .title_base = MEM_LO};
  static uint8_t was[sizeof lacks];
  memcpy(was, lacks, sizeof was);
  const uint64_t asked = m->count.touches;
  char b[1024];
  assert(rt_wt_peek(&rt, meta, b, 512) && !memcmp(b, raw, 512));
  assert(rt_wt_peek(&rt, meta - 64, b, 512) && !memcmp(b, raw - 64, 512));
  // Across a page border whose pages do not lie side by side behind it.
  const uint64_t edge = MEM_LO + 11ull * MEM_PAGE;
  cpu[10] = 21; cpu[11] = 31;
  memset(ext.base + 21ull * MEM_PAGE - 8, 0xa1, 8);
  memset(ext.base + 30ull * MEM_PAGE, 0xb2, 8);
  assert(rt_wt_peek(&rt, edge - 8, b, 16) && !memcmp(b, "\xa1\xa1\xa1\xa1\xa1\xa1\xa1\xa1\xb2\xb2\xb2\xb2\xb2\xb2\xb2\xb2", 16));
  // Nothing there, a page taken away under the map, the border into nothing, no title address at all: refused, not a fault.
  cpu[12] = 0; cpu[13] = 14; taken[13] = 0;
  assert(!rt_wt_peek(&rt, MEM_LO + 12ull * MEM_PAGE, b, 8) && !rt_wt_peek(&rt, MEM_LO + 13ull * MEM_PAGE, b, 8));
  assert(!rt_wt_peek(&rt, MEM_LO + 12ull * MEM_PAGE - 8, b, 16) && !rt_wt_peek(&rt, 0, b, 8));

  // A thread's name: the record it starts from lies in the metadata, and still the function is found.
  const uint64_t fn = MEM_LO + 0x23cefb0;
  memcpy(ext.base + 0x2215ec4, "\x48\x8b\x4e\x08\xff\x16", 6);
  memcpy(raw, &fn, 8);
  assert(old_way(meta, 8) == 2);
  int here;
  g_wt_rt = &rt; tls_cpu_ctx = &here; tls_thr_slot = 0;
  rt.live_thrs[0].entry_va = MEM_LO + 0x2215ea0;
  rt.live_thrs[0].start_arg = meta;
  XnWtThreadInfo t = {0};
  rt_wt_describe(&t);
  assert(t.tid == 7 && t.entry == 0x23cefb0);
  rt.live_thrs[0].start_arg = 0;                   // unreadable: the wrapper's own address
  rt_wt_describe(&t);
  assert(t.entry == 0x2215ea0);

  assert(m->count.touches == asked && !memcmp(was, lacks, sizeof was));   // nobody asked the texture store
  assert(!ext.pins && !atomic_load(&m->copies) && !m->brackets && !m->askers);
  puts("test_wake_peek: hostRead aborts at a texture's metadata, the recorder's read does not: passed");
  return 0;
}
