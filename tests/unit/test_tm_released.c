// The game releases a texture while CopyDescriptors (sync_words) waits for a surface's bytes that lie over it. The wait reads the
// texture's record to its end, so the record must still be there. On the real owner, the real executor and the real old engine, on the CPU (the
// harness of test_tm_home.c), with the address sanitizer: make tm_released_neg, where bury does not look at `readers`, stops with heap-use-after-free
// in home.
#define TM_HOME_MAIN tm_home_main
#include "test_tm_home.c"
static XnTmGame *r_g; static uint32_t r_id; static int r_done;
static uint32_t other(XnTmGame *g, uint64_t va) {   // taking a texture is what clears the records away
  const TexDesc d = {.format = 28, .dimension = 2, .width = 256, .height = 256, .depth = 1, .levels = 1, .slices = 1, .samples = 1, .mode = 9};
  const ExecTextureDesc t = {70, 2, 256, 256, 1, 1, 1, 1, 1};
  uint32_t id = 0, tex = 0, st = 0;
  CHECK(g_xn_tm_ops->take(g, &d, va, &t, 0, &id, &tex, &st), "the owner did not take the texture");
  return id;
}
static uint64_t run_and_release(void *ctx, const GpuConvertJob *jobs, uint32_t n) {
  const uint64_t at = run_and_count(ctx, jobs, n);
  if (r_g && !r_done && jobs[0].to_title) {   // inside home(), on its thread
    r_done = 1;
    Exec *e = ((Harness *)ctx)->exec;
    g_xn_tm_ops->give(r_g, r_id);
    a_list(e, 0); execDrain(e);               // the executor passes the release
    (void)other(r_g, VA + 8 * MEM_PAGE);
    sleep_ms(8);                              // longer than 5 ms: home() says so, with the record's size
  }
  return at;
}
int main(void) {
  g_xn_home_levels = 0;
  signal(SIGALRM, on_alarm);
  alarm(60);
  int bad = 0;
  Harness *h = calloc(1, sizeof *h);
  CHECK(h, "memory");
  harness_init(h, 0);
  texSetRun(h->tex, run_and_release, h);
  XnTmGame *g = xnTmGameCreate(&h->mem, h->tex, h->exec, 64);
  CHECK(g, "no owner");
  const XnTmOps *o = g_xn_tm_ops;
  uint32_t tex = 0, stex = 0;
  TexId s = 0;
  make(g, &r_id, &tex);                       // never synced: something else than the surface's part is out of date
  surface(h, &stex, &s);
  o->surface(g, s, VA, 3 * MEM_PAGE);
  sync_tex(h);
  a_list(h->exec, 0);
  texGpuWroteArea(h->tex, s, NULL, 1, 0);
  o->surface_wrote(g, EXEC_MAINT_QUEUE, s, 0);
  const uint32_t d[8] = {XN_DESC_IMAGE_W0, 0, 0, 0, 7, 1, ~7u, 0};
  o->row(g, 7, 1, r_id);
  (void)o->name(g, d, 1);
  r_g = g;
  o->sync_words(g, d, 1);
  if (!r_done) { printf("FAIL the descriptor did not wait, so nothing was tested\n"); bad = 1; }
  texRemove(h->tex, s, 0);
  execDrain(h->exec);
  xnTmGameDestroy(g);
  harness_destroy(h);
  free(h);
  printf("test_tm_released: %s\n", bad ? "FAILED" : "PASS");
  return bad;
}
