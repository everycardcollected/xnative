#include "xn_control.h"
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

typedef struct { int n, bad, busy; double sw; char label[64], seq[64]; uint64_t at[64]; } Got;
static bool on_cmd(void *user, const XnCtlCmd *c, uint32_t line, uint64_t f3d) {
  Got *g = user;
  (void)line;
  if (c->kind == XN_CTL_HOLD) return g->busy-- > 0;
  CHECK(g->n < 63);
  g->at[g->n] = f3d;
  g->seq[g->n++] = " PWLSDQBCHR"[c->kind];
  if (c->kind == XN_CTL_BAD) g->bad++;
  if (c->kind == XN_CTL_LABEL) snprintf(g->label, sizeof g->label, "%s", c->name);
  if (c->kind == XN_CTL_SCENE) return !strcmp(c->text, "play 3 x");
  if (c->kind == XN_CTL_SET) {
    if (strcmp(c->name, "NARROW")) return false;
    g->sw = c->value;
  }
  return true;
}
static void add(const char *path, const char *text) {
  FILE *f = fopen(path, "a");
  CHECK(f);
  fputs(text, f);
  fclose(f);
}

int main(void) {
  char path[] = "tests/xn_control_XXXXXX";
  const int fd = mkstemp(path);
  CHECK(fd >= 0);
  close(fd);
  XnControl c;
  Got g = {0};
  CHECK(!xnCtlOpen(&c, "/nonexistent/x") && !xnCtlTick(&c, 5, on_cmd, &g));
  CHECK(xnCtlOpen(&c, path));
  add(path, "# a comment\n\nuntil 100\r\nlabel base one\nstick 0 0 1 -0.5\nwait 88\nset NARROW 1\ntrigger 0 0.25\nbuttons 0x4\n");
  CHECK(!xnCtlTick(&c, 0, on_cmd, &g) && g.n == 0);              // menus
  for (uint64_t f = 1; f < 100; f++) CHECK(xnCtlTick(&c, f, on_cmd, &g) && g.n == 1 && c.pad.rx == 0);
  xnCtlTick(&c, 100, on_cmd, &g);
  CHECK(g.n == 4 && !strcmp(g.label, "base one") && c.pad.rx == 1 && c.pad.ry == -0.5f);
  xnCtlTick(&c, 187, on_cmd, &g);
  CHECK(g.n == 4 && g.sw == 0);
  xnCtlTick(&c, 190, on_cmd, &g);                                // a frame count that skips a value still resumes
  CHECK(g.n == 7 && g.sw == 1 && g.at[4] == 190 && c.pad.rt == 0.25f && c.pad.buttons == 4 && c.pad.rx == 1);
  add(path, "sti");                                              // a half-written line waits for its end
  xnCtlTick(&c, 191, on_cmd, &g);
  CHECK(g.n == 7 && !c.stopped);
  add(path, "ck 0 0 0 0\ndump\n");
  xnCtlTick(&c, 192, on_cmd, &g);
  CHECK(g.n == 9 && c.pad.rx == 0 && !strcmp(g.seq, "WLPWSPPPD"));
  add(path, "stick 0 0 1 0\nquit\nset NARROW 0\n");
  CHECK(xnCtlTick(&c, 193, on_cmd, &g) && c.stopped && c.pad.rx == 0 && c.pad.buttons == 0 && g.sw == 1);
  CHECK(xnCtlTick(&c, 999, on_cmd, &g) && g.seq[g.n - 1] == 'Q');
  fclose(c.fp);

  static const char *const bad[] = {"stick 0 0 1", "stick 0 0 1 0 0", "stick 0 0 2 0", "stick 0 0 nan 0", "wait -1", "wait 1.5", "wait",
                                    "trigger -1 0", "buttons 1.5", "label", "set NARROW", "set OTHER 1", "set  ", "dump 3", "quit now",
                                    "waits 3", "Stick 0 0 0 0", "scene", "scene nope", "ready", "ready 0", "ready 1.5", "ready 9 9", "ready 2000000"};
  for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
    CHECK(truncate(path, 0) == 0 && xnCtlOpen(&c, path));
    g = (Got){0};
    add(path, "stick 1 1 1 1\n"); add(path, bad[i]); add(path, "\nset NARROW 7\n");
    xnCtlTick(&c, 10, on_cmd, &g);
    if (!(c.stopped && g.bad == 1 && g.sw == 0 && c.pad.lx == 0)) { fprintf(stderr, "accepted: %s\n", bad[i]); return 1; }
    fclose(c.fp);
  }
  CHECK(truncate(path, 0) == 0 && xnCtlOpen(&c, path));          // a scene holds the script, not the pad
  g = (Got){.busy = 2};
  add(path, "stick 0 0 1 0\n scene  play 3 x\nlabel after\n");
  xnCtlTick(&c, 1, on_cmd, &g);
  CHECK(!strcmp(g.seq, "PC"));
  xnCtlTick(&c, 2, on_cmd, &g); xnCtlTick(&c, 3, on_cmd, &g);
  CHECK(!strcmp(g.seq, "PC") && c.pad.rx == 1);
  xnCtlTick(&c, 4, on_cmd, &g);
  CHECK(!strcmp(g.seq, "PCL") && g.at[2] == 4);
  fclose(c.fp);

  CHECK(truncate(path, 0) == 0 && xnCtlOpen(&c, path));          // "ready" holds like a scene, and asks from the next tick on
  g = (Got){.busy = 1};
  add(path, "stick 0 0 1 0\nready 6000\nlabel timed\n");
  xnCtlTick(&c, 7, on_cmd, &g);
  CHECK(!strcmp(g.seq, "PR") && c.holding);
  xnCtlTick(&c, 8, on_cmd, &g);
  CHECK(!strcmp(g.seq, "PR") && c.pad.rx == 1);
  xnCtlTick(&c, 9, on_cmd, &g);
  CHECK(!strcmp(g.seq, "PRL") && g.at[2] == 9 && !c.stopped);
  fclose(c.fp);

  XnCtlReady r;                                                  // quiet from the start: 30 frames, not fewer
  xnCtlReadyStart(&r, 100, 6000, 5);
  for (uint64_t f = 101; f < 130; f++) CHECK(!xnCtlReadyLook(&r, f, 0, 5) && r.until);
  CHECK(xnCtlReadyLook(&r, 130, 0, 5) == 1 && !r.until && r.from == 100);
  xnCtlReadyStart(&r, 100, 6000, 5);                             // something waits, and a compile that came and went between two looks
  CHECK(!xnCtlReadyLook(&r, 101, 3, 5) && !xnCtlReadyLook(&r, 129, 1, 5) && !xnCtlReadyLook(&r, 158, 0, 5));
  CHECK(!xnCtlReadyLook(&r, 159, 0, 6) && !xnCtlReadyLook(&r, 188, 0, 6) && xnCtlReadyLook(&r, 189, 0, 6) == 1);
  xnCtlReadyStart(&r, 100, 50, 5);                               // never quiet: gives up at its last frame, also when that one is skipped
  CHECK(!xnCtlReadyLook(&r, 149, 1, 5) && xnCtlReadyLook(&r, 150, 1, 5) == -1 && !r.until);
  xnCtlReadyStart(&r, 100, 50, 5);
  CHECK(!xnCtlReadyLook(&r, 140, 1, 5) && xnCtlReadyLook(&r, 153, 0, 5) == -1);

  CHECK(truncate(path, 0) == 0 && xnCtlOpen(&c, path));          // an over-long line
  g = (Got){0};
  add(path, "label ");
  for (int i = 0; i < 400; i++) add(path, "x");
  add(path, "\n");
  xnCtlTick(&c, 10, on_cmd, &g);
  CHECK(c.stopped && g.bad == 1);
  fclose(c.fp);
  unlink(path);
  puts("test_xn_control: ok");
  return 0;
}
