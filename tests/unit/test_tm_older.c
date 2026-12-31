// XNATIVE_TM_BEHIND=1 on the real owner, the real executor and the real old engine, on the CPU (the harness of
// test_tm_home.c). Planted: a surface is drawn over a named texture, and a draw binds the texture without its bytes having come home.
#define TM_HOME_MAIN tm_home_main
#include "test_tm_home.c"
#include "xn_tm_behind.h"
extern void (*g_exec_row_note)(uint32_t row, uint32_t gen, uint32_t levels, uint32_t shader, uint32_t stage, uint64_t work);
static char *said(XnTmGame *g) {   // the sums of [TM_BEHIND]
  static char s[8192];
  fflush(stderr);
  const int keep = dup(2);
  FILE *f = tmpfile();
  CHECK(keep >= 0 && f && dup2(fileno(f), 2) >= 0, "stderr");
  xnTmGameBehindSay(g, 8);
  fflush(stderr);
  dup2(keep, 2); close(keep);
  rewind(f);
  s[fread(s, 1, sizeof s - 1, f)] = 0;
  fclose(f);
  return s;
}
#define SAYS(what) do { const char *t_ = said(g); if (!strstr(t_, what)) { printf("FAIL line %d: not \"%s\" in:\n%s", __LINE__, what, t_); bad = 1; } } while (0)
int main(void) {
  g_xn_home_levels = 0;   // on by default; these cases describe the way without it
  signal(SIGALRM, on_alarm);
  alarm(60);
  int bad = 0;
  Harness *h = calloc(1, sizeof *h);
  CHECK(h, "memory");
  harness_init(h, 0);
  texSetRun(h->tex, run_and_count, h);
  XnTmGame *g = xnTmGameCreate(&h->mem, h->tex, h->exec, 64);
  CHECK(g && !g_exec_row_note, "on without the setting");
  xnTmGameDestroy(g);
  setenv("XNATIVE_TM_BEHIND", "1", 1);
  g = xnTmGameCreate(&h->mem, h->tex, h->exec, 64);
  CHECK(g && g_exec_row_note, "off with the setting");
  const XnTmOps *o = g_xn_tm_ops;
  uint32_t id = 0, tex = 0, stex = 0;
  TexId s = 0;
  make(g, &id, &tex);
  o->row(g, 7, 1, id);
  o->hold(g, &id, 1); o->sync(g); o->let_go(g, &id, 1);
  surface(h, &stex, &s);
  o->surface(g, s, VA, 3 * MEM_PAGE);
  sync_tex(h);
#define BIND(row, gen, levels, work) g_exec_row_note(row, gen, levels, 0xabc, 1, work)
  BIND(7, 1, 1, execArrivalEpoch(h->exec) + 1);          // nothing has been drawn into the surface
  SAYS("looked=1 same_bytes=0 textures=0 other_level=0 textures=0 neighbour=0");
  a_list(h->exec, 0);
  const uint64_t at = execArrivalEpoch(h->exec);
  texGpuWroteArea(h->tex, s, NULL, 1, at);
  o->surface_wrote(g, EXEC_MAINT_QUEUE, s, at);
  BIND(7, 1, 1, at);                                     // the list that draws the surface, or one before it
  SAYS("same_bytes=0");
  BIND(7, 1, 1, at + 1); BIND(7, 1, 1, at + 1);          // twice in one list
  SAYS("same_bytes=1 textures=1 other_level=0 textures=0 neighbour=0");
  SAYS("256x256"); SAYS("pixel shader 00000abc");
  BIND(7, 1, 2, at + 2);                                 // a view without the level that lies there
  SAYS("same_bytes=1 textures=1 other_level=1 textures=1");
  BIND(7, 2, 1, at + 3); BIND(8, 1, 1, at + 3);          // the row belongs to another view now; no texture of the owner
  SAYS("same_bytes=1 textures=1 other_level=1");
  xnTmGamePresent(g);
  SAYS("newer=1 not_newer=0");
  o->home(g, id, UINT32_MAX);
  BIND(7, 1, 1, execArrivalEpoch(h->exec) + 10);         // brought home
  SAYS("same_bytes=1 textures=1 other_level=1");
  o->give(g, id);
  texRemove(h->tex, s, 0);
  execDrain(h->exec);
  xnTmGameDestroy(g);
  if (g_exec_row_note) { printf("FAIL the hook stays\n"); bad = 1; }
  harness_destroy(h);
  free(h);
  printf("test_tm_older: %s\n", bad ? "FAILED" : "PASS");
  return bad;
}
