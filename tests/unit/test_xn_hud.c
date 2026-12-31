// The FPS overlay's sums and lines (include/xn_hud.h).
#include "xn_hud.h"
#include <assert.h>
#include <stdlib.h>

static XnHudFrame pic(uint64_t n, uint32_t wall, uint32_t gpu) { return (XnHudFrame){.frame = n, .wall_us = wall, .gpu_us = gpu, .draws = 5000}; }
static int has(const XnHudText *t, const char *label, const char *part) {
  for (int i = 0; i < t->n; i++) if (!strcmp(t->l[i].label, label) && strstr(t->l[i].value, part)) return 1 + (int)t->l[i].tone;
  return 0;
}
static int row(const XnHudPanel *p, int block, const char *label, const char *part) {
  for (int i = 0; i < p->b[block].n; i++) if (!strcmp(p->b[block].r[i].label, label) && strstr(p->b[block].r[i].value, part)) return 1 + (int)p->b[block].r[i].tone;
  return 0;
}
int main(void) {
  static XnHudRing r;
  static XnHudFrame f[XN_HUD_RING];
  assert(xnHudLast(&r, f, 10) == 0 && xnHudStats(f, 0, 1000000).n == 0);
  for (uint64_t i = 0; i < XN_HUD_RING + 7; i++) { const XnHudFrame p = pic(i, 20000, 19000); xnHudPush(&r, &p); }
  assert(xnHudLast(&r, f, XN_HUD_RING) == XN_HUD_RING && f[0].frame == 7 && f[XN_HUD_RING - 1].frame == XN_HUD_RING + 6);
  assert(xnHudLast(&r, f, 3) == 3 && f[0].frame == XN_HUD_RING + 4 && f[2].frame == XN_HUD_RING + 6);

  // The span counts from the newest; the slowest 1% is a mean of the longest, wherever they stand.
  for (int i = 0; i < 400; i++) f[i] = pic(i, 20000, 19000);
  f[250].wall_us = 100000; f[399].wall_us = 60000;
  XnHudStats s = xnHudStats(f, 400, 1000000);
  assert(s.n == 48 && fabs(s.worst_ms - 60) < 1e-9 && s.low_fps == 0 && s.limit == XN_HUD_L_GPU);
  s = xnHudStats(f, 400, 60000000);
  assert(s.n == 400 && fabs(s.low_fps - 1e6 * 4 / (100000 + 60000 + 20000 + 20000)) < 1e-9 && fabs(s.over_pct - 0.5) < 1e-9);

  // Menus and loading screens are no pictures of a scene, but their time passes.
  for (int i = 0; i < 100; i++) f[i] = (XnHudFrame){.wall_us = 16000, .draws = 3};
  assert(xnHudStats(f, 100, 60000000).n == 0);
  f[0] = pic(0, 20000, 1000);
  assert(xnHudStats(f, 100, 1000000).n == 0 && xnHudStats(f, 100, 60000000).n == 1);

  // What sets the pace.
  for (int i = 0; i < 50; i++) f[i] = pic(i, 25000, 12000);
  assert(xnHudStats(f, 50, 1000000).limit == XN_HUD_L_CPU);
  for (int i = 0; i < 50; i++) f[i].tex_jobs = 2000;
  assert(xnHudStats(f, 50, 1000000).limit == XN_HUD_L_TEXTURES);
  for (int i = 0; i < 50; i++) f[i].gate_us = 9000;
  assert(xnHudStats(f, 50, 1000000).limit == XN_HUD_L_SHADERS);
  for (int i = 0; i < 50; i++) f[i] = pic(i, 33333, 20000);
  s = xnHudStats(f, 50, 1000000);
  assert(s.limit == XN_HUD_L_CAP && s.over_pct == 0);

  // The opened overlay's blocks: lowered settings by name, the most urgent problem alone, never more rows than there is room for.
  XnGm g;
  XnHudText t;
  XnHudPanel p;
  XnHudFacts x = {.pressure = 1, .phys_mb = 49152, .free_mb = 9000};
  xnGmInit(&g);
  xnGmTake(&g, XN_GM_P_AUTO);
  xnHudPanel(&p, &s, &x, &g);
  assert(row(&p, XN_HUD_CHIP, "Graphics chip", "20.0 ms") == 1 + XN_HUD_PLAIN && p.b[XN_HUD_CHIP].n == 1 && row(&p, XN_HUD_LOWERED, "No settings lowered", "") && row(&p, XN_HUD_PROBLEM, "No problems", "") &&
         row(&p, XN_HUD_LOADING, "Shaders building", "0"));
  g.level = 1;
  while (xnGmFollow(&g)) {}
  const int n = xnGmLowered(&g, NULL, 0);
  assert(n > 6);
  char more[32], many[32];
  snprintf(more, sizeof more, "%d more", n - 3);
  snprintf(many, sizeof many, "%d settings lowered", n);
  x.kind_ms[2] = 12; x.kind_ms[0] = 9; x.kind_ms[6] = 4; x.kind_ms[8] = 0.5f; x.faults = 2; snprintf(x.fault_names, sizeof x.fault_names, "GPU lost 2"); x.pressure = 4; x.has_place = true; x.player[0] = -668;
  x.streaming = 1; x.heat = 2; x.left_out = x.failed_ticket = x.stop.frame = 1; x.stop.ms = 400; snprintf(x.version, sizeof x.version, "v"); snprintf(x.picture, sizeof x.picture, "p");
  xnHudPanel(&p, &s, &x, &g);
  assert(p.b[XN_HUD_LOWERED].n == 5 && row(&p, XN_HUD_LOWERED, many, "") == 1 + XN_HUD_NOTE && row(&p, XN_HUD_LOWERED, "Object distance", "70%") && row(&p, XN_HUD_LOWERED, more, ""));
  assert(row(&p, XN_HUD_CHIP, "Compute", "12.0") && row(&p, XN_HUD_CHIP, "Other", "0.5") && row(&p, XN_HUD_LOADING, "Free memory", "9 GB") == 1 + XN_HUD_BAD);
  assert(p.b[XN_HUD_PROBLEM].n == 1 && row(&p, XN_HUD_PROBLEM, "Graphics error in job 1", "") == 1 + XN_HUD_BAD);
  XnHudFacts y = x;
  const char *next[] = {"Froze 0.4 s, 0 s ago", "Your Mac is hot and slows down", "Your Mac is low on memory", "2 graphics faults", "1 objects left out", "No problems"};
  for (int i = 0; i < 6; i++) {
    if (i == 0) y.failed_ticket = 0; else if (i == 1) y.stop.ago_s = 61; else if (i == 2) y.heat = 1; else if (i == 3) y.pressure = 2; else if (i == 4) y.faults = 0; else y.left_out = 0;
    xnHudPanel(&p, &s, &y, NULL);
    assert(row(&p, XN_HUD_PROBLEM, next[i], "") == 1 + (i == 0 || i == 5 ? XN_HUD_PLAIN : i == 4 ? XN_HUD_WARN : XN_HUD_BAD) && row(&p, XN_HUD_LOWERED, "No settings lowered", ""));
  }
  int room = 0;
  for (int i = 0; i < XN_HUD_BLOCKS; i++) { assert(kXnHudRoom[i] <= XN_HUD_ROWS); room += kXnHudRoom[i]; }
  assert(room == 14);   // what xn_hud_look.inc makes room for
  const XnHudStats none = {0};
  xnHudPanel(&p, &none, &x, NULL);
  assert(row(&p, XN_HUD_CHIP, "No 3D scene right now", "") && p.b[XN_HUD_CHIP].n == 1);

  assert(xnHudAge(3500000000u, 1000000000u) == 2.5 && xnHudAge(5, 5) == 0 && xnHudAge(5, 6) == 0);   // renewed while the report was being made

  // The report has everything, and it fits.
  xnHudLines(&t, &s, &s, &x, NULL);
  assert(has(&t, "GPU by work", "drawing 9.0, compute 12.0") && has(&t, "Faults", "GPU lost 2") == 1 + XN_HUD_BAD && has(&t, "Mac memory", "critical") == 1 + XN_HUD_BAD && has(&t, "Place", "-668.0") &&
         has(&t, "Automatic", "off"));
  xnHudLines(&t, &s, &s, &x, &g);
  assert(t.n < XN_HUD_LINES && has(&t, "Automatic", "lowered, ") == 1 + XN_HUD_NOTE && has(&t, "", " instead of ") && has(&t, "Version", "v") && has(&t, "Setting", "Light in fog"));
  puts("test_xn_hud: ring, spans, slowest 1%, limits, blocks and report passed");
  return 0;
}
