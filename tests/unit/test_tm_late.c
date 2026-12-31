// Shader stores behind a conversion that nobody reported (src/gfx/xn_tm_late.c with the real xn_tm_game.c and the real owner; the stand-ins are those
// of test_tm_safe.c). tests/unit/tm_late_mutants.py plants the faults.
#define main safe_main
#include "test_tm_safe.c"
#undef main
#include <time.h>
#include "xn_tm_late.h"

static char line[2048], printed[8192];
static FILE *err; static int real_err;
static void open_log(void) { fflush(stderr); err = tmpfile(); real_err = dup(2); dup2(fileno(err), 2); }
static int close_log(void) {   // how many cases were named
  fflush(stderr); dup2(real_err, 2); close(real_err); rewind(err); printed[fread(printed, 1, sizeof printed - 1, err)] = 0; fclose(err);
  int n = 0;
  for (const char *p = printed; (p = strstr(p, "store_not_reported MEM-20")); p++) n++;
  return n;
}
static uint64_t of(const char *name) {
  char key[64]; snprintf(key, sizeof key, " %s=", name);
  if (!xnTmGameLate(g, xnProf3dFrame(), line, sizeof line)) return UINT64_MAX;
  const char *p = strstr(line, key);
  return p ? strtoull(p + strlen(key), NULL, 10) : UINT64_MAX;
}
#define IS(name, want) CHECK(of(name) == (uint64_t)(want), "%s is not %llu: %s", name, (unsigned long long)(want), line)
static void frames(int n) { while (n--) { xnProfNoteFrame(0, 1000); xnTmGamePresent(g); } }
// A shader may write [at, at + bytes) of the memory behind VA. Its pages: first and on.
static void store(uint64_t at, uint64_t bytes, uint32_t shader) { const uint64_t r[1][2] = {{FIRST * (uint64_t)PAGE + at, FIRST * (uint64_t)PAGE + at + bytes}}; g_exec_store_note(r, 1, 0, shader); }
// Four pages from VA; a descriptor names it and it is converted.
static void ready(const char *name) {
  begin(name);
  make();
  o->row(g, 7, 3, tex_id);
  const uint32_t w[8] = {XN_DESC_IMAGE_W0, 0, 0, 9u << 28, 7, 3, ~7u, 0};
  o->name(g, w, 1);
  o->sync(g);
}
static void report(uint64_t at, uint64_t bytes) { o->wrote(g, 0, VA + at, bytes, XN_TM_W_RAW, ++arrivals); }

static void quiet(void) {
  ready("quiet");
  frames(30);
  IS("MEM-20", 0); IS("candidates", 0); IS("not_followed", 0);
  CHECK(of("conversions") > 0 && of("looked") > 0 && of("rounds") > 0, "nothing was followed: %s", line);
  end();
}
static void late(void) {
  ready("late"); open_log();
  store(PAGE + PART, PART, 0xabcd1234);   // the second part of the second page
  frames(3); IS("candidates", 1); IS("MEM-20", 0);   // a report may still come
  frames(20);
  IS("MEM-20", 1); IS("named", 1); IS("reported", 0); IS("ranged", 1);
  CHECK(strstr(line, "up to 16K=1/1 64K=0/0") && strstr(line, "cases by shader abcd1234=1"), "%s", line);
  // Converted again, and written again: that is another one.
  report(PAGE + PART, PART); o->sync(g); frames(20); IS("MEM-20", 1);
  store(PAGE, PAGE, 0x77); frames(20); IS("MEM-20", 5);   // the whole page: four parts
  CHECK(close_log() == 5, "not five lines:\n%s", printed);
  CHECK(strstr(printed, "size=256x256 format=28 level=0 at=1080014000 part=5 named=1 shader=abcd1234 range_kib_up_to=16 "), "%s", printed);
  end();
}
static void before(void) {
  ready("before");
  store(0, 4 * PAGE, 1);
  report(0, 4 * PAGE); o->sync(g);   // encoded behind the store
  frames(30);
  IS("candidates", 0); IS("MEM-20", 0);
  end();
}
static void reported(void) {
  ready("reported");
  store(0, PART, 1); report(0, PART);
  frames(20); IS("candidates", 0);
  o->sync(g);
  store(PART, PART, 1);
  frames(3); IS("candidates", 1);
  report(PART, PART);   // it comes when the part was seen already
  frames(20); IS("reported", 1); IS("MEM-20", 0);
  o->sync(g); frames(20); IS("MEM-20", 0);
  end();
}
// The store was reported and the conversion is planned, but the executor has not come to it.
static void on_its_way(void) {
  ready("on_its_way");
  encoded_to = arrivals; hold_encode = 1;
  store(0, PART, 1); report(0, PART); o->sync(g);
  frames(30); IS("candidates", 1); IS("waiting", 1); IS("MEM-20", 0);
  encode_held();
  frames(20); IS("converted_again", 1); IS("waiting", 0); IS("MEM-20", 0);
  end();
}
static void beside(void) {
  ready("beside");
  store(4 * PAGE, 8 * PAGE, 1);   // the pages behind it
  store(0, 256, 2);               // a small range in its first part, the others of that page stay as they are
  g_exec_store_note(NULL, 0, XN_STORE_BLIND, 3); g_exec_store_note(NULL, 0, XN_STORE_BLIND | XN_STORE_DRAW, 4);
  const GpuConvertJob unknown = {.texture = 4711, .va = VA, .bytes = PART}, home_ = {.texture = tex_handle, .va = VA, .bytes = 4 * PAGE, .to_title = 1};
  g_exec_convert_note(&unknown, 1); g_exec_convert_note(&home_, 1);   // an export converts nothing into the texture
  open_log(); frames(20); (void)close_log();
  IS("MEM-20", 1); IS("stores", 4); IS("blind", 1); IS("draws", 1); IS("not_followed", 1);
  end();
}
// Ranges of many MiB. The texture lies on the physical pages 62 to 65.
static void wide(void) {
  begin("wide");
  const TexDesc d = {.format = 28, .dimension = 2, .width = 256, .height = 256, .depth = 1, .levels = 1, .slices = 1, .samples = 1, .mode = 9};
  const ExecTextureDesc t = {70, 2, 256, 256, 1, 1, 1, 1, 1};
  uint32_t st = 0;
  CHECK(o->take(g, &d, VA + (62 - FIRST) * PAGE, &t, 0, &tex_id, &tex_handle, &st), "no texture");
  submit(); open_log();
  store((128 - FIRST) * (uint64_t)PAGE, 640 * (uint64_t)PAGE, 5); frames(20); IS("candidates", 0);   // behind it
  store((64 - FIRST) * PAGE, 640 * (uint64_t)PAGE, 6); frames(20); IS("MEM-20", 8);   // its last two pages
  store((63 - FIRST) * PAGE, 640 * (uint64_t)PAGE, 7); frames(20); IS("MEM-20", 12);
  (void)close_log();
  end();
}
// Two textures on the same bytes: only the one converted before the store is behind.
static void two(void) {
  ready("two");
  const uint32_t first = tex_id;
  store(0, 4 * PAGE, 9);
  const TexDesc d = {.format = 87, .dimension = 2, .width = 256, .height = 256, .depth = 1, .levels = 1, .slices = 1, .samples = 1, .mode = 9};
  const ExecTextureDesc t = {80, 2, 256, 256, 1, 1, 1, 1, 1};
  uint32_t st = 0;
  CHECK(o->take(g, &d, VA, &t, 0, &tex_id, &tex_handle, &st) && tex_id != first, "no second texture");
  submit();
  open_log(); frames(20);
  IS("MEM-20", 16);
  CHECK(close_log() == 10, "the first ten only:\n%s", printed);
  char other[32]; snprintf(other, sizeof other, " texture=%u ", tex_id);
  CHECK(!strstr(printed, other), "the second texture was converted behind the store:\n%s", printed);
  o->give(g, tex_id); tex_id = first;
  end();
}
static void gone_too(void) {
  ready("ended");
  store(0, PART, 1);
  frames(3); IS("candidates", 1);
  o->give(g, tex_id);
  frames(20); IS("ended", 1); IS("waiting", 0); IS("MEM-20", 0);
  end();
}
static void off(void) {
  setenv("XNATIVE_MEMGATE", "1", 1);
  begin("off");
  CHECK(!g_exec_store_note && !g_exec_convert_note && of("MEM-20") == UINT64_MAX, "on with XNATIVE_MEMGATE=1");
  end();
  setenv("XNATIVE_MEMGATE", "2", 1);
}
static _Atomic int stop;
static void *executor(void *x) {
  (void)x;
  uint32_t k = 0;
  while (!atomic_load(&stop)) {
    const GpuConvertJob j = {.texture = tex_handle, .va = VA + k % 16 * PART, .bytes = PART};
    g_exec_convert_note(&j, 1);
    store(k * 7 % 16 * PART, PART * (k % 5 + 1), k);
    if (!(++k % 64)) usleep(50);
  }
  return NULL;
}
static void threads(void) {
  ready("threads"); open_log();
  pthread_t t;
  pthread_create(&t, NULL, executor, NULL);
  for (int i = 0; i < 300; i++) {
    const TexDesc d = {.format = 28, .dimension = 2, .width = 64, .height = 64, .depth = 1, .levels = 1, .slices = 1, .samples = 1, .mode = 9};
    const ExecTextureDesc e = {70, 2, 64, 64, 1, 1, 1, 1, 1};
    uint32_t id = 0, h = 0, st = 0;
    o->take(g, &d, VA + (uint64_t)(8 + i % 40) * PAGE, &e, 0, &id, &h, &st);
    frames(1);
    if (id) o->give(g, id);
  }
  atomic_store(&stop, 1);
  pthread_join(t, NULL);
  (void)close_log();
  CHECK(of("looked") > 1000, "too little was looked at: %s", line);
  end();
}
static uint64_t ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static uint32_t c_page(void *c, uint64_t va) { (void)c; return (uint32_t)((va - VA) / PAGE); }
static uint64_t c_zero(void *c) { (void)c; return 0; }
static void c_about(void *c, uint32_t id, uint64_t at, char *out, uint32_t cap) { (void)c; (void)id; (void)at; snprintf(out, cap, "?"); }
static void cost(void) {
  ready("cost");
  XnTmLate *l = xnTmLateCreate(xnTmGameOwner(g), &(XnTmLateHost){NULL, c_page, c_zero, c_zero, c_about});
  static const uint32_t T[][2] = {{2, 1}, {8, 16}, {32, 16}, {8, 1024}, {32, 1024}};
  enum { N = 1100, F = 50, ALL = 1 << 18 };
  static uint64_t r[N][32][2];
  uint64_t x = 88172645463325252ull;
  for (uint32_t i = 0; i < 5; i++) {
    for (uint32_t d = 0; d < N; d++) for (uint32_t k = 0; k < 32; k++) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; r[d][k][0] = (x >> 20) % (ALL - 1024) * PAGE; r[d][k][1] = r[d][k][0] + T[i][1] * (uint64_t)PAGE; }
    const uint64_t t0 = ns();
    for (uint32_t f = 0; f < F; f++) for (uint32_t d = 0; d < N; d++) xnTmLateStore(l, (const uint64_t (*)[2])r[d], T[i][0], 0, d);
    printf("cost: %2u ranges of %4u pages: %.3f ms for %d dispatches\n", T[i][0], T[i][1], (double)(ns() - t0) / F / 1e6, N);
  }
  xnTmLateMade(l, 5, 1u << 20, VA, ALL * (uint64_t)PAGE);   // 16 GiB of parts, unknown to the owner
  for (uint32_t k = 0; k < 64; k++) { const GpuConvertJob j = {.texture = 5, .va = VA + k * (256ull << 20), .bytes = 256u << 20}; xnTmLateConverted(l, &j, 1); }
  const uint64_t t0 = ns();
  for (uint32_t f = 1; f <= 16; f++) xnTmLateFrame(l, f);
  printf("cost: looking at 65536 parts %.3f ms\n", (double)(ns() - t0) / 16 / 1e6);
  xnTmLateDestroy(l);
  end();
}

int main(int argc, char **argv) {
  alarm(100);
  setvbuf(stdout, NULL, _IOLBF, 0);
  setenv("XNATIVE_MEMGATE", "2", 1);
  static const struct { const char *name; void (*run)(void); } C[] = {{"quiet", quiet}, {"late", late}, {"before", before}, {"reported", reported}, {"on_its_way", on_its_way}, {"beside", beside}, {"wide", wide}, {"two", two}, {"ended", gone_too}, {"off", off}, {"threads", threads}, {"cost", cost}};
  for (uint32_t i = 0; i < sizeof C / sizeof *C; i++) if (argc < 2 ? C[i].run != cost : !strcmp(argv[1], C[i].name)) C[i].run();
  printf("test_tm_late: %d failed\n", fails);
  return fails != 0;
}
