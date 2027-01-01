// The title patch against the title's own bytes, run by our translator. CPU only; needs data/game.
//
// Every patch has a case that is run twice, each time in its own process: the stock code must show the fault (hang,
// crash or wrong result) and the patched code must not. A stock run that behaves is a failure: the case proves nothing.
// Then single bytes of the patched code are spoiled on purpose (g_plants): each must be noticed by its case.
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <fcntl.h>
#include <unistd.h>

#include "cpu_aot.h"
#include "xn_title_patch.h"

#define EXE "data/game/game_scarlett_master.exe"
#define IMG ((uint8_t *)0x9100000000ull)
#define DATA ((uint8_t *)0x9200000000ull)   // 16 MiB of test memory, stacks at its end
enum { IMG_SIZE = 0xb06d000, DATA_SIZE = 16 << 20 };
#define AT(type, rva) (*(type *)(IMG + (rva)))
#define G(rva) ((uint64_t)(uintptr_t)(IMG + (rva)))

static const uint8_t *g_file;
static cpu_aot *g_aot;
enum { OK = 0, WRONG = 1, SETUP = 2 };
#define NEED(c, ...) do { if (!(c)) { printf("    " __VA_ARGS__); printf("\n"); fflush(stdout); _exit(WRONG); } } while (0)

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

static bool io_read(void *ctx, uint32_t rva, void *dst, uint32_t n) { (void)ctx; memcpy(dst, IMG + rva, n); return true; }
static bool io_write(void *ctx, uint32_t rva, const void *src, uint32_t n) { (void)ctx; memcpy(IMG + rva, src, n); return true; }
static void io_log(void *ctx, const char *line) { (void)ctx; (void)line; }
static const XnTpIo g_io = {NULL, io_read, io_write, io_log};

static void map_image(void) {
  if (mmap(IMG, IMG_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) != IMG ||
      mmap(DATA, DATA_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) != DATA) _exit(SETUP);
  const uint8_t *pe = g_file + rd32(g_file + 0x3c), *sec = pe + 24 + (pe[20] | pe[21] << 8);
  for (int i = 0; i < (pe[6] | pe[7] << 8); i++, sec += 40) memcpy(IMG + rd32(sec + 12), g_file + rd32(sec + 20), rd32(sec + 16));
}
static uint8_t *g_teb;
static void start(const char *patch) {
  map_image();
  if (patch && xnTitlePatchApply(&g_io, patch) != 1) _exit(SETUP);
  g_aot = cpu_aot_create(&(cpu_config){.tso = CPU_TSO_ELIDED, .tso_rcpc = true, .tso_split_vec = true}, NULL);
  if (!g_aot) _exit(SETUP);
  cpu_aot_add_code(g_aot, G(0x1000), 0x5f40000, G(0), (const uint32_t *)(IMG + 0xabcf000), 0x36cbac / 12);
  g_teb = DATA + 0x8000;
}
// One guest thread: its number is what the title's lock stores as the owner (TLS +0x1454).
static cpu_ctx *guest(uint32_t id) {
  cpu_ctx *c = cpu_ctx_create(g_aot);
  uint8_t *teb = g_teb + id * 0x4000, *block = teb + 0x1000;
  *(uint64_t *)(teb + 0x58) = (uint64_t)(teb + 0x100);
  *(uint64_t *)(teb + 0x100) = (uint64_t)block;
  *(uint32_t *)(block + 0x1454) = id;
  cpu_ctx_set_gs(c, (uint64_t)teb);
  return c;
}
static uint64_t call(cpu_ctx *c, uint32_t id, uint32_t rva, uint64_t a, uint64_t b, uint64_t d, uint64_t e, const uint64_t *stack, int n) {
  uint64_t *g = cpu_ctx_gpr(c);
  const uint64_t rsp = ((uint64_t)DATA + DATA_SIZE - id * 0x40000) & ~63ull;   // 16-byte aligned before the call
  g[CPU_RSP] = rsp;
  for (int i = 0; i < n; i++) ((uint64_t *)rsp)[4 + i] = stack[i];
  g[CPU_RCX] = a; g[CPU_RDX] = b; g[CPU_R8] = d; g[CPU_R9] = e;
  cpu_error err;
  NEED(cpu_call(c, G(rva), &err) == CPU_OK, "+0x%x: %s", rva, err.msg);
  return g[CPU_RAX];
}

// real-step: the title's timer update, and the copy of it in its caller
static bool near(float a, float b) { return a > b * 0.99999f && a < b * 1.00001f; }
static void step_setup(void) {   // as +0x2226130 leaves them on the console: 30 FPS to keep
  AT(uint8_t, 0x7453cc0) = 1;
  AT(float, 0x6849844) = 1.0f / 30.0f;
  AT(float, 0x6847660) = 1.0f / 3000.0f;
}
static void case_real_step(void) {
  step_setup();
  cpu_ctx *c = guest(1);
  uint8_t *m = DATA + 0x100000;
  static const struct { float real, scale; uint8_t clamp; float want; } k[] = {
      {0.040f, 1, 1, 0.040f}, {0.200f, 1, 1, 1.0f / 15.0f}, {0.050f, 0.5f, 1, 0.025f}, {0.040f, 0, 1, 1.0f / 3000.0f}, {0.010f, 1, 0, 0.010f},   // the same in both
      {0.024f, 1, 1, 0.024f}, {0.008f, 1, 1, 0.008f}, {0.020f, 0.5f, 1, 0.010f}, {0.0001f, 1, 1, 1.0f / 3000.0f}};
  for (unsigned i = 0; i < sizeof k / sizeof *k; i++) {
    cpu_ctx_set_ymm(c, 1, &(cpu_ymm){.f = {k[i].real}});
    cpu_ctx_set_ymm(c, 2, &(cpu_ymm){.f = {k[i].scale}});
    call(c, 1, 0x2226040, (uint64_t)m, 0, 0, k[i].clamp, NULL, 0);
    NEED(near(*(float *)(m + 0xc), k[i].want), "a frame of %g s at scale %g moved the clock by %g s, not %g", k[i].real, k[i].scale, *(float *)(m + 0xc), k[i].want);
  }
  memset(m, 0, 0x20);
  for (int i = 0; i < 420; i++) {   // ten seconds at 42 FPS, in whole ms with the rest carried over
    cpu_ctx_set_ymm(c, 1, &(cpu_ymm){.f = {1.0f / 42.0f}});
    cpu_ctx_set_ymm(c, 2, &(cpu_ymm){.f = {1}});
    call(c, 1, 0x2226040, (uint64_t)m, 0, 0, 1, NULL, 0);
  }
  NEED(*(uint32_t *)m >= 9995 && *(uint32_t *)m <= 10005, "10 s at 42 FPS were %u ms for the game", *(uint32_t *)m);
}
static void on_step_done(cpu_ctx *c, void *user) {   // the caller's next timer
  (void)c; (void)user;
  const float got = AT(float, 0xa958364);
  if (!near(got, 0.024f)) { printf("    the caller's copy gave %g s\n", got); fflush(stdout); }
  _exit(near(got, 0.024f) ? OK : WRONG);
}
static void case_real_step_copy(void) {
  step_setup();
  cpu_aot_add_thunk2(g_aot, G(0x2226040), on_step_done, NULL);
  cpu_ctx *c = guest(1);
  cpu_ctx_set_ymm(c, 6, &(cpu_ymm){.f = {1}});
  cpu_ctx_set_ymm(c, 7, &(cpu_ymm){.f = {0.024f}});
  call(c, 1, 0x2226833, 0, 0, 0, 0, NULL, 0);
}

// end-search
typedef struct { uint8_t tag[16]; struct { uint32_t key; uint16_t value, pad; } e[16]; } Group;   // tag: 0x80 never used, 0xfe given back, else 7 bits of the hash
static uint32_t mix(uint32_t k) { k = (k ^ k >> 16) * 0x85ebca6bu; k = (k ^ k >> 13) * 0xc2b2ae35u; return k ^ k >> 16; }
static uint32_t g_drawn, g_value;
static void on_draw(cpu_ctx *c, void *user) { (void)user; g_drawn++; g_value = (uint32_t)cpu_ctx_gpr(c)[CPU_RDX]; }
static uint8_t *insert(Group *t, uint32_t n, uint32_t key, uint16_t value) {
  const uint32_t h = mix(key);
  for (uint32_t i = 0;; i++) {
    Group *g = &t[(h / 128 + i) & (n - 1)];
    for (int s = 0; s < 16; s++) if (g->tag[s] == 0x80) { g->tag[s] = h & 127; g->e[s].key = key; g->e[s].value = value; return &g->tag[s]; }
  }
}
static bool lookup(cpu_ctx *c, uint32_t idx) {   // the object in place idx of the title's pool 0: its key is idx. True: it was drawn once
  uint8_t *pool = DATA + 0x100000, *ents = DATA + 0x200000, *list = DATA + 0x110000;
  AT(uint64_t, 0xabbe7c0) = (uint64_t)pool;
  *(uint64_t *)pool = (uint64_t)ents;
  *(uint32_t *)(pool + 8) = 0x100;
  *(uint64_t *)(pool + 0x28) = (uint64_t)(DATA + 0x180000);
  uint8_t *ent = ents + idx * 0x100;
  ent[0x30] = 0;
  ent[0x90] = 0xff;
  for (int i = 0; i < 16; i++) *(uint64_t *)(list + 0x28 + i * 8) = 1;
  uint64_t *g = cpu_ctx_gpr(c);
  static const int keep[] = {CPU_RBX, CPU_RBP, CPU_RSI, CPU_RDI, CPU_R12, CPU_R13, CPU_R14, CPU_R15};
  for (int i = 0; i < 8; i++) g[keep[i]] = 0x1111u * (uint64_t)(i + 1);
  g_drawn = 0;
  call(c, 1, 0x50eb750, 3, (uint64_t)ent, (uint64_t)list, 0x8000, (uint64_t[]){0xffff, 0, 0}, 3);
  for (int i = 0; i < 8; i++) NEED(g[keep[i]] == 0x1111u * (uint64_t)(i + 1), "a saved register changed");
  return g_drawn == 1;
}
static Group *table(uint32_t n) {
  Group *t = (Group *)(DATA + 0x700000);
  memset(t, 0, n * sizeof *t);
  for (uint32_t i = 0; i < n; i++) memset(t[i].tag, 0x80, 16);
  AT(uint64_t, 0x876fc50) = (uint64_t)t;
  AT(uint32_t, 0x876fc48) = n;
  return t;
}
static void case_end_search(void) {
  cpu_aot_add_thunk2(g_aot, G(0x50ebad0), on_draw, NULL);
  cpu_ctx *c = guest(1);
  static uint8_t *at[2048];
  uint32_t misses = 0;
  // Filled as far as the title does (87%), or wholly. First nothing is given back, then a third of the places.
  for (int pass = 0; pass < 3; pass++) {   // 0: keys that are there (the title's code can do that), 1: some given back, 2: keys that are not there
    for (uint32_t round = 0; round < 60; round++) {
      const uint32_t n = 1u << (round % 6), fill = round % 5 == 4 ? n * 16 : n * 1392 / 100;
      Group *t = table(n);
      for (uint32_t k = 0; k < fill; k++) at[k] = insert(t, n, k * 3, (uint16_t)(k + 1));
      if (pass) for (uint32_t k = round % 3; k < fill; k += 3) *at[k] = 0xfe;
      for (uint32_t k = 0; k < fill; k++) {
        if (pass && k % 3 == round % 3) continue;
        NEED(lookup(c, k * 3), "pass %d round %u: key %u of %u was not found", pass, round, k, fill);
        NEED((g_value & 0xffff) == k + 1, "pass %d round %u: key %u gave value %u", pass, round, k, g_value & 0xffff);
      }
      if (pass == 2) for (uint32_t k = 0; k < fill; k++) {
        NEED(!lookup(c, k * 3 + 1), "round %u: a key that is not there was drawn", round);
        misses++;
        if (k % 3 == round % 3) { NEED(!lookup(c, k * 3), "round %u: a key given back was drawn", round); misses++; }
      }
    }
    if (pass < 2) { NEED(!AT(XnTpStat, XN_TP_STAT_RVA).search_ended, "a key that is there was counted as missing"); printf("    pass %d ok\n", pass); fflush(stdout); }
  }
  table(4);   // emptied between two frames
  NEED(!lookup(c, 5), "drawn from an empty table");
  AT(uint64_t, 0x876fc50) = 0;   // given back
  AT(uint32_t, 0x876fc48) = 0;
  NEED(!lookup(c, 5), "drawn from no table");
  const uint32_t counted = AT(XnTpStat, XN_TP_STAT_RVA).search_ended;
  NEED(counted == misses + 2, "%u misses, %u counted", misses + 2, counted);
}

typedef struct { const char *patch; void (*run)(void); const char *stock; } Case;   // stock: how the unpatched code must fail
static const Case g_cases[] = {
    {"real-step", case_real_step, "wrong"},
    {"real-step", case_real_step_copy, "wrong"},
    {"end-search", case_end_search, "hang"},
};
enum { NCASES = sizeof g_cases / sizeof *g_cases };

// Faults put into the patched code: at `rva` stand `was`, which become `now`.
typedef struct { int k; const char *what, *want; uint32_t rva; uint8_t n; const char *was, *now; } Plant;
#define NOP6 "\x66\x0f\x1f\x44\x00\x00"
static const Plant g_plants[] = {
    {2, "a place given back ends the search", "wrong", 0x5f40aae, 5, "\xc4\xe2\x71\x08\xc9", "\x0f\x1f\x44\x00\x00"},
    {2, "a full table has no end", "hang", 0x5f40ac2, 2, "\x77\x1c", "\x66\x90"},
    {2, "one group too few", "wrong", 0x5f40ac2, 1, "\x77", "\x73"},
    {2, "no test for a table that is gone", "crash", 0x5f40a8c, 2, "\x74\x52", "\x66\x90"},
};
static const char *run_case(const Case *k, const Plant *bad, bool patched, int seconds) {
  fflush(stdout);
  const pid_t pid = fork();
  if (pid < 0) return "setup";
  if (!pid) {
    start(patched ? k->patch : NULL);
    if (bad) {
      if (memcmp(IMG + bad->rva, bad->was, bad->n)) _exit(SETUP);
      memcpy(IMG + bad->rva, bad->now, bad->n);
    }
    k->run();
    _exit(OK);
  }
  int st;
  for (int i = 0; i < seconds * 100; i++) {
    if (waitpid(pid, &st, WNOHANG) == pid) {
      if (WIFSIGNALED(st)) return "crash";
      return WEXITSTATUS(st) == OK ? "ok" : WEXITSTATUS(st) == WRONG ? "wrong" : "setup";
    }
    usleep(10000);
  }
  kill(pid, SIGKILL);
  waitpid(pid, &st, 0);
  return "hang";
}

// the apply step, on a copy of the image
typedef struct { uint32_t calls, fail_at, fail_from; char last[200]; } FakeIo;   // fail_from: this write and all after it
static bool fake_write(void *ctx, uint32_t rva, const void *src, uint32_t n) {
  FakeIo *f = ctx;
  if (++f->calls == f->fail_at || (f->fail_from && f->calls >= f->fail_from)) return false;
  return io_write(NULL, rva, src, n);
}
static void fake_log(void *ctx, const char *line) { snprintf(((FakeIo *)ctx)->last, 200, "%s", line); }
static int g_bad;
static void ck(bool ok, const char *what) { if (!ok) g_bad++; printf("  %s %s\n", ok ? "ok  " : "FAIL", what); }

static void test_apply(void) {
  FakeIo f = {0};
  const XnTpIo io = {&f, io_read, fake_write, fake_log};
  map_image();
  uint8_t *clean = malloc(IMG_SIZE);
  memcpy(clean, IMG, IMG_SIZE);
  ck(xnTitlePatchApply(&io, NULL) == 0 && xnTitlePatchApply(&io, "") == 0 && !f.calls, "unset: nothing written");
  ck(xnTitlePatchApply(&io, "real-step,no-such") == -1 && !f.calls, "an unknown name writes nothing");
  bool refused = true;
  for (uint32_t p = 0; p < xn_title_patch_count; p++)
    for (uint32_t e = 0; e < xn_title_patches[p].nedits; e++) {
      const XnTpEdit *ed = &xn_title_patches[p].edits[e];
      IMG[ed->rva + ed->n - 1] ^= 1;
      f.calls = 0;
      refused &= xnTitlePatchApply(&io, xn_title_patches[p].name) == -1 && !f.calls;
      IMG[ed->rva + ed->n - 1] ^= 1;
    }
  ck(refused, "one changed byte at any edit: that patch is refused and nothing is written");
  bool back = true;
  for (uint32_t p = 0; p < xn_title_patch_count; p++)
    for (uint32_t at = 1; at <= xn_title_patches[p].nedits; at++) {
      f.calls = 0; f.fail_at = at;
      back &= xnTitlePatchApply(&io, xn_title_patches[p].name) == -1 && !memcmp(clean, IMG, IMG_SIZE);
    }
  ck(back, "a failed write is rolled back");
  f.fail_at = 0;
  // From the first write on nothing was changed, but the apply cannot know that: it has to say so too.
  bool broken = true;
  for (uint32_t p = 0; p < xn_title_patch_count; p++)
    for (uint32_t at = 1; at <= xn_title_patches[p].nedits; at++) {
      f.calls = 0; f.fail_from = at;
      broken &= xnTitlePatchApply(&io, xn_title_patches[p].name) == XN_TP_BROKEN && strstr(f.last, "NOT undone");
      memcpy(IMG, clean, IMG_SIZE);
    }
  ck(broken, "a failed write that cannot be rolled back is told apart");
  f.calls = f.fail_from = 0;
  ck(xnTitlePatchApply(&io, "real-step") == 1, "it is applied when it is named");
  uint32_t outside = 0;
  for (uint32_t i = 0; i < IMG_SIZE; i++) outside += clean[i] != IMG[i];
  uint32_t inside = 0;
  for (uint32_t p = 0; p < xn_title_patch_count; p++)
    for (uint32_t e = 0; e < xn_title_patches[p].nedits; e++) inside += xn_title_patches[p].edits[e].n;
  ck(outside && outside <= inside, "no byte outside the edits changed");
  ck(xnTitlePatchApply(&io, "real-step") == -1, "a second apply is refused");
  free(clean);
}

int main(int argc, char **argv) {
  const int fd = open(EXE, O_RDONLY);
  struct stat st;
  if (fd < 0 || fstat(fd, &st)) { printf("test_title_patch: SKIPPED, no %s\n", EXE); return 77; }
  g_file = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
  const char *only = argc > 1 ? argv[1] : NULL;
  if (!only) test_apply();
  for (int i = 0; i < NCASES; i++) {
    if (only && strcmp(only, g_cases[i].patch)) continue;
    const char *a = run_case(&g_cases[i], NULL, false, 5), *b = run_case(&g_cases[i], NULL, true, 60);
    const bool ok = !strcmp(a, g_cases[i].stock) && !strcmp(b, "ok");
    if (!ok) g_bad++;
    printf("  %s %-15s stock: %s (want %s), patched: %s\n", ok ? "ok  " : "FAIL", g_cases[i].patch, a, g_cases[i].stock, b);
  }
  for (unsigned i = 0; i < sizeof g_plants / sizeof *g_plants; i++) {
    const Plant *p = &g_plants[i];
    if (only && strcmp(only, g_cases[p->k].patch)) continue;
    const char *a = run_case(&g_cases[p->k], p, true, 10);
    const bool ok = !strcmp(a, p->want);
    if (!ok) g_bad++;
    printf("  %s %-15s fault put in, %s: %s (want %s)\n", ok ? "ok  " : "FAIL", g_cases[p->k].patch, p->what, a, p->want);
  }
  printf("test_title_patch: %s\n", g_bad ? "FAILED" : "all passed");
  return g_bad != 0;
}
