// xn_hud.h: what the FPS overlay shows, worked out from the last pictures. Pure C: no window, no game, no threads (the ring has the caller's lock).
// Two parts, neither of which knows how it looks: xnHudPanel (the opened overlay's four blocks), xnHudLines (the saved report).
#ifndef XN_HUD_H
#define XN_HUD_H
#include "xn_gfx_menu.h"
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

// One present. gpu_us is the GPU time reported finished since the present before: right on average, in a single slow picture it may belong to a neighbour.
typedef struct {
  uint64_t frame;
  uint32_t f3d, wall_us, gpu_us, draws, dispatches, passes;
  uint32_t tex_jobs, tex_kb;               // conversions of textures from the game's memory
  uint32_t shader_us, gate_us;             // shaders compiled on threads that wait for them; the game's threads waiting for shaders
  uint32_t gpu_wait_us, readback_us;       // waits for the GPU; bytes brought back from it
  uint32_t game_cpu_us;                    // all threads of the game together
  uint32_t metal_mb, process_mb, lowered;  // lowered: settings Automatic had lowered
} XnHudFrame;
enum { XN_HUD_RING = 1200, XN_HUD_DRAWS = 50 /* fewer: a menu or a loading screen */, XN_HUD_STOP_US = 250000 };
typedef struct { XnHudFrame f[XN_HUD_RING]; uint64_t n; } XnHudRing;
// Seconds since `at`. Another thread may have set it after `now` was read: that is no time at all, not 584 years.
static inline double xnHudAge(uint64_t now, uint64_t at) { return now > at ? (double)(now - at) / 1e9 : 0; }
static inline void xnHudPush(XnHudRing *r, const XnHudFrame *f) { r->f[r->n++ % XN_HUD_RING] = *f; }
static inline uint32_t xnHudLast(const XnHudRing *r, XnHudFrame *out, uint32_t cap) {   // the newest `cap`, oldest first
  const uint32_t have = r->n < XN_HUD_RING ? (uint32_t)r->n : XN_HUD_RING, n = have < cap ? have : cap;
  for (uint32_t i = 0; i < n; i++) out[i] = r->f[(r->n - n + i) % XN_HUD_RING];
  return n;
}

typedef enum { XN_HUD_L_NONE, XN_HUD_L_GPU, XN_HUD_L_SHADERS, XN_HUD_L_TEXTURES, XN_HUD_L_CAP, XN_HUD_L_CPU } XnHudLimit;
typedef struct {
  uint32_t n;                                            // pictures with a scene in the span; 0: nothing to say
  double ms, worst_ms, gpu_ms, over_pct;                 // over_pct: share of pictures over 33.3 ms
  double low_fps;                                        // the slowest 1% as FPS; 0 with fewer than 100 pictures
  double draws, dispatches, passes, tex_jobs, tex_mb, shader_ms, gpu_wait_ms, readback_ms, cores;   // a picture; cores: of the game's threads
  XnHudLimit limit;
} XnHudStats;
// The newest `span_us` of f (oldest first).
static inline XnHudStats xnHudStats(const XnHudFrame *f, uint32_t n, uint64_t span_us) {
  XnHudStats s = {0};
  uint64_t t = 0, scene = 0, gpu = 0, cpu = 0, over = 0, draws = 0, disp = 0, passes = 0, jobs = 0, kb = 0, sh = 0, gw = 0, rb = 0;
  uint32_t at = n, slow[12] = {0};   // slow: the longest, longest first; 1% of XN_HUD_RING pictures
  while (at && t < span_us) {
    const XnHudFrame *p = &f[--at];
    t += p->wall_us;
    if (p->draws < XN_HUD_DRAWS || !p->wall_us) continue;
    s.n++;
    scene += p->wall_us; gpu += p->gpu_us; cpu += p->game_cpu_us; over += p->wall_us > 33400; draws += p->draws; disp += p->dispatches; passes += p->passes;
    jobs += p->tex_jobs; kb += p->tex_kb; sh += p->shader_us > p->gate_us ? p->shader_us : p->gate_us; gw += p->gpu_wait_us; rb += p->readback_us;
    uint32_t v = p->wall_us;
    for (int i = 0; i < 12; i++) if (v > slow[i]) { const uint32_t o = slow[i]; slow[i] = v; v = o; }
  }
  if (!s.n) return s;
  const double k = 1.0 / s.n;
  s.ms = scene * k / 1e3; s.gpu_ms = gpu * k / 1e3; s.worst_ms = slow[0] / 1e3; s.over_pct = 100.0 * over * k;
  s.draws = draws * k; s.dispatches = disp * k; s.passes = passes * k; s.tex_jobs = jobs * k; s.tex_mb = kb * k / 1024.0; s.shader_ms = sh * k / 1e3;
  s.gpu_wait_ms = gw * k / 1e3; s.readback_ms = rb * k / 1e3; s.cores = (double)cpu / (double)scene;
  if (s.n >= 100) {
    uint32_t m = s.n / 100 < 12 ? s.n / 100 : 12;
    double sum = 0;
    for (uint32_t i = 0; i < m; i++) sum += slow[i];
    s.low_fps = 1e6 * m / sum;
  }
  // What sets the pace. A guess from averages, in this order: a full GPU explains a slow picture by itself.
  const bool cap = (s.ms > 32.9 && s.ms < 33.8) || (s.ms > 16.4 && s.ms < 17.0);
  s.limit = s.gpu_ms >= 0.9 * s.ms ? XN_HUD_L_GPU : s.shader_ms >= 0.15 * s.ms ? XN_HUD_L_SHADERS : s.tex_jobs >= 1000 ? XN_HUD_L_TEXTURES : cap ? XN_HUD_L_CAP : XN_HUD_L_CPU;
  return s;
}
static inline const char *xnHudLimitName(XnHudLimit l) {
  return l == XN_HUD_L_GPU ? "the graphics chip (GPU)" : l == XN_HUD_L_SHADERS ? "shaders being built" : l == XN_HUD_L_TEXTURES ? "loading of textures"
       : l == XN_HUD_L_CAP ? "a frame rate limit" : l == XN_HUD_L_CPU ? "the processor (CPU)" : "-";
}

enum { XN_HUD_KINDS = 10 };   // of xn_observer.h, in its order
static const char *const kXnHudKind[XN_HUD_KINDS] = {"drawing", "clears", "compute", "jobs", "copies", "clamps", "ray structures", "upscaler", "present", "other"};
// Everything beside the pictures. Zero or empty: not known, and then the line is left out.
typedef struct {
  char version[96], picture[96], log[1024];
  float kind_ms[XN_HUD_KINDS];             // GPU time by kind of pass, a picture, from the last timed ones; all 0: not timed
  uint64_t free_mb, phys_mb;
  int pressure, streaming, heat;           // kern.memorystatus_vm_pressure_level: 1, 2, 4; 0 to 3; NSProcessInfoThermalState: 0 to 3
  bool low_power, fg;
  uint64_t loading, compiling, compiled;   // shaders
  uint64_t left_out;                       // draws and jobs left out since the start
  uint64_t faults, failed_ticket;
  char fault_names[128];
  struct { uint64_t frame; double ms, ago_s; } stop;   // the last picture over XN_HUD_STOP_US
  bool has_place;
  float player[3], camera[3];
  double place_age_s;
} XnHudFacts;

typedef enum { XN_HUD_PLAIN, XN_HUD_HEAD, XN_HUD_NOTE, XN_HUD_WARN, XN_HUD_BAD } XnHudTone;
typedef struct { char label[24], value[136]; XnHudTone tone; } XnHudLine;
enum { XN_HUD_LINES = 96 };   // a report names every setting, and the lowered ones twice
typedef struct { XnHudLine l[XN_HUD_LINES]; int n; } XnHudText;
__attribute__((format(printf, 4, 5))) static inline void xnHudAdd(XnHudText *t, XnHudTone tone, const char *label, const char *fmt, ...) {
  if (t->n >= XN_HUD_LINES) return;
  XnHudLine *l = &t->l[t->n++];
  va_list ap;
  va_start(ap, fmt);
  snprintf(l->label, sizeof l->label, "%s", label);
  vsnprintf(l->value, sizeof l->value, fmt, ap);
  va_end(ap);
  l->tone = tone;
}
static inline const char *xnHudAutoName(XnGmAutoState s) {
  return s == XN_GM_AUTO_FULL ? "full quality" : s == XN_GM_AUTO_GOING_DOWN ? "lowering" : s == XN_GM_AUTO_LOWERED ? "lowered" : s == XN_GM_AUTO_GOING_UP ? "going back up" : "off";
}
// The report's lines: every number, every setting. s: the last second, l: the last ten. g: the menu's state or NULL.
static inline void xnHudLines(XnHudText *t, const XnHudStats *s, const XnHudStats *l, const XnHudFacts *x, const XnGm *g) {
  t->n = 0;
  if (s->n) xnHudAdd(t, XN_HUD_PLAIN, "Held back by", "%s", xnHudLimitName(s->limit));
  else xnHudAdd(t, XN_HUD_NOTE, "Held back by", "no 3D scene right now");
  xnHudAdd(t, s->ms > 33.4 ? XN_HUD_WARN : XN_HUD_PLAIN, "Picture", "%5.1f ms, slowest %5.1f", s->ms, s->worst_ms);
  xnHudAdd(t, XN_HUD_PLAIN, "Last 10 seconds", "%3.0f%% over 33.3 ms, slowest %4.0f ms", l->over_pct, l->worst_ms);
  xnHudAdd(t, XN_HUD_PLAIN, "GPU", "%5.1f ms, busy %3.0f%%", s->gpu_ms, s->ms > 0 ? (s->gpu_ms > s->ms ? 100.0 : 100.0 * s->gpu_ms / s->ms) : 0.0);
  char by[136] = "";
  for (int k = 0; k < XN_HUD_KINDS; k++) {
    const size_t at = strlen(by);
    if (x->kind_ms[k] >= 0.05f) snprintf(by + at, sizeof by - at, "%s%s %.1f", at ? ", " : "", kXnHudKind[k], (double)x->kind_ms[k]);
  }
  xnHudAdd(t, XN_HUD_PLAIN, "GPU by work", "%s", by[0] ? by : "not measured");
  xnHudAdd(t, XN_HUD_PLAIN, "CPU", "the game uses %4.1f cores", s->cores);
  xnHudAdd(t, XN_HUD_PLAIN, "Waits", "GPU %4.1f ms, bytes back %4.1f, shaders %4.1f", s->gpu_wait_ms, s->readback_ms, s->shader_ms);
  xnHudAdd(t, XN_HUD_PLAIN, "Work", "%5.0f draws, %4.0f compute, %3.0f passes", s->draws, s->dispatches, s->passes);
  xnHudAdd(t, s->tex_jobs >= 1000 ? XN_HUD_WARN : XN_HUD_PLAIN, "Textures", "%4.0f a picture, %5.1f MB", s->tex_jobs, s->tex_mb);
  xnHudAdd(t, x->streaming ? XN_HUD_WARN : XN_HUD_PLAIN, "Texture budget", x->streaming ? "cut, step %d of 3" : "normal", x->streaming);
  xnHudAdd(t, x->compiling ? XN_HUD_WARN : XN_HUD_PLAIN, "Shaders", "%4llu loading, %4llu compiled since start", (unsigned long long)x->loading, (unsigned long long)x->compiled);
  xnHudAdd(t, x->pressure >= 4 ? XN_HUD_BAD : x->pressure == 2 ? XN_HUD_WARN : XN_HUD_PLAIN, "Mac memory", "%4.1f of %.0f GB free, pressure %s", x->free_mb / 1024.0, x->phys_mb / 1024.0,
           x->pressure >= 4 ? "critical" : x->pressure == 2 ? "high" : x->pressure == 1 ? "normal" : "unknown");
  xnHudAdd(t, x->heat >= 2 || x->low_power ? XN_HUD_BAD : x->heat ? XN_HUD_WARN : XN_HUD_PLAIN, "Mac heat", "%s%s",
           x->heat >= 3 ? "far too hot, slowed down" : x->heat == 2 ? "hot, slowed down" : x->heat ? "warm" : "normal", x->low_power ? ", low power mode" : "");

  xnHudAdd(t, XN_HUD_HEAD, "Quality", "%s", "");
  xnHudAdd(t, XN_HUD_PLAIN, "Size", "%s", x->picture[0] ? x->picture : "not known yet");
  xnHudAdd(t, XN_HUD_PLAIN, "Profile", "%s", g ? xnGmProfileName(xnGmProfile(g)) : "the menu is off");
  int which[XN_GM_N], n = g ? xnGmLowered(g, which, XN_GM_N) : 0;
  if (n) xnHudAdd(t, XN_HUD_NOTE, "Automatic", "%s, %2d setting%s", xnHudAutoName(xnGmAutoState(g)), n, n == 1 ? "" : "s");
  else xnHudAdd(t, XN_HUD_PLAIN, "Automatic", "%s", g ? xnHudAutoName(xnGmAutoState(g)) : "off");
  for (int i = 0; i < n; i++) {
    const XnGmOption *o = &kXnGm[which[i]];
    xnHudAdd(t, XN_HUD_NOTE, "", "%s: %s instead of %s", o->label, o->c[xnGmUse(g, which[i])].text, o->c[xnGmBase(g, which[i])].text);
  }
  if (g) for (int i = 0; i < XN_GM_N; i++) {
    const int use = xnGmUse(g, i) >= 0 ? xnGmUse(g, i) : xnGmShown(g, i);
    xnHudAdd(t, XN_HUD_PLAIN, "Setting", "%s = %s%s", kXnGm[i].label, kXnGm[i].c[use].text, use == kXnGm[i].x ? "" : " (not Series X)");
  }

  xnHudAdd(t, XN_HUD_HEAD, "Trouble", "%s", "");
  if (x->failed_ticket) xnHudAdd(t, XN_HUD_BAD, "GPU error", "first in job %llu", (unsigned long long)x->failed_ticket);
  else xnHudAdd(t, XN_HUD_PLAIN, "GPU error", "none");
  if (x->faults) xnHudAdd(t, XN_HUD_BAD, "Faults", "%llu: %s", (unsigned long long)x->faults, x->fault_names);
  else xnHudAdd(t, XN_HUD_PLAIN, "Faults", "none");
  if (x->left_out) xnHudAdd(t, XN_HUD_WARN, "Left out", "%llu draws and jobs since start", (unsigned long long)x->left_out);
  else xnHudAdd(t, XN_HUD_PLAIN, "Left out", "nothing");
  if (x->stop.frame) xnHudAdd(t, x->stop.ago_s < 30 ? XN_HUD_WARN : XN_HUD_PLAIN, "Last stop", "%4.1f s, %4.0f s ago, frame %llu", x->stop.ms / 1e3, x->stop.ago_s, (unsigned long long)x->stop.frame);
  else xnHudAdd(t, XN_HUD_PLAIN, "Last stop", "none");
  if (x->has_place) xnHudAdd(t, XN_HUD_PLAIN, "Place", "%7.1f, %7.1f, %6.1f", (double)x->player[0], (double)x->player[1], (double)x->player[2]);
  else xnHudAdd(t, XN_HUD_PLAIN, "Place", "not recorded");
  xnHudAdd(t, XN_HUD_PLAIN, "Version", "%s", x->version[0] ? x->version : "not known");
}

// The opened overlay: four blocks, each with room for a fixed number of rows. A block with less to say leaves rows empty, so nothing ever moves.
enum { XN_HUD_CHIP, XN_HUD_LOADING, XN_HUD_LOWERED, XN_HUD_PROBLEM, XN_HUD_BLOCKS, XN_HUD_ROWS = 5 };
static const int kXnHudRoom[XN_HUD_BLOCKS] = {5, 3, 5, 1};
typedef struct { char label[48], value[24]; XnHudTone tone; } XnHudRow;
typedef struct { XnHudRow r[XN_HUD_ROWS]; int n; } XnHudBlock;
typedef struct { XnHudBlock b[XN_HUD_BLOCKS]; } XnHudPanel;
__attribute__((format(printf, 5, 6))) static inline void xnHudRow(XnHudPanel *p, int block, XnHudTone tone, const char *label, const char *fmt, ...) {
  XnHudBlock *b = &p->b[block];
  if (b->n >= kXnHudRoom[block]) return;
  XnHudRow *r = &b->r[b->n++];
  va_list ap;
  va_start(ap, fmt);
  snprintf(r->label, sizeof r->label, "%s", label);
  vsnprintf(r->value, sizeof r->value, fmt, ap);
  va_end(ap);
  r->tone = tone;
}
// s: the last second. g: the menu's state or NULL.
static inline void xnHudPanel(XnHudPanel *p, const XnHudStats *s, const XnHudFacts *x, const XnGm *g) {
  memset(p, 0, sizeof *p);
  if (s->n) xnHudRow(p, XN_HUD_CHIP, s->gpu_ms > 33.4 ? XN_HUD_WARN : XN_HUD_PLAIN, "Graphics chip", "%.1f ms", s->gpu_ms);
  else xnHudRow(p, XN_HUD_CHIP, XN_HUD_PLAIN, "No 3D scene right now", "%s", "");
  float all = 0;
  for (int k = 0; k < XN_HUD_KINDS; k++) all += x->kind_ms[k];
  if (s->n && all > 0) {
    xnHudRow(p, XN_HUD_CHIP, XN_HUD_PLAIN, "Drawing", "%.1f", (double)x->kind_ms[0]);
    xnHudRow(p, XN_HUD_CHIP, XN_HUD_PLAIN, "Compute", "%.1f", (double)x->kind_ms[2]);
    xnHudRow(p, XN_HUD_CHIP, XN_HUD_PLAIN, "Ray tracing", "%.1f", (double)x->kind_ms[6]);
    xnHudRow(p, XN_HUD_CHIP, XN_HUD_PLAIN, "Other", "%.1f", fabs((double)(all - x->kind_ms[0] - x->kind_ms[2] - x->kind_ms[6])));   // no "-0.0"
  }

  xnHudRow(p, XN_HUD_LOADING, x->compiling ? XN_HUD_WARN : XN_HUD_PLAIN, "Shaders building", "%llu", (unsigned long long)x->compiling);
  xnHudRow(p, XN_HUD_LOADING, s->tex_jobs >= 1000 ? XN_HUD_WARN : XN_HUD_PLAIN, "New textures", "%.1f MB a frame", s->tex_mb);
  xnHudRow(p, XN_HUD_LOADING, x->pressure >= 4 ? XN_HUD_BAD : x->pressure == 2 ? XN_HUD_WARN : XN_HUD_PLAIN, "Free memory", "%.0f GB", x->free_mb / 1024.0);

  int which[XN_GM_N], n = g ? xnGmLowered(g, which, XN_GM_N) : 0;
  const int room = kXnHudRoom[XN_HUD_LOWERED] - 1, show = n <= room ? n : room - 1;
  char text[48];
  if (n) {
    snprintf(text, sizeof text, "%d setting%s lowered", n, n == 1 ? "" : "s");
    xnHudRow(p, XN_HUD_LOWERED, XN_HUD_NOTE, text, "%s", "");
  } else xnHudRow(p, XN_HUD_LOWERED, XN_HUD_PLAIN, "No settings lowered", "%s", "");
  for (int i = 0; i < show; i++) xnHudRow(p, XN_HUD_LOWERED, XN_HUD_PLAIN, kXnGm[which[i]].label, "%s", kXnGm[which[i]].c[xnGmUse(g, which[i])].text);
  if (show < n) { snprintf(text, sizeof text, "%d more", n - show); xnHudRow(p, XN_HUD_LOWERED, XN_HUD_PLAIN, text, "%s", ""); }

  // One problem, the most urgent; the report has them all.
  XnHudTone tone = XN_HUD_BAD;
  if (x->failed_ticket) snprintf(text, sizeof text, "Graphics error in job %llu", (unsigned long long)x->failed_ticket);
  else if (x->stop.frame && x->stop.ago_s < 60) { tone = XN_HUD_PLAIN; snprintf(text, sizeof text, "Froze %.1f s, %.0f s ago", x->stop.ms / 1e3, x->stop.ago_s); }   // over already: no alarm
  else if (x->heat >= 2) snprintf(text, sizeof text, "Your Mac is hot and slows down");
  else if (x->pressure >= 4) snprintf(text, sizeof text, "Your Mac is low on memory");
  else if (x->faults) snprintf(text, sizeof text, "%llu graphics fault%s", (unsigned long long)x->faults, x->faults == 1 ? "" : "s");
  else {
    tone = XN_HUD_WARN;
    if (x->low_power) snprintf(text, sizeof text, "Low power mode is on");
    else if (x->left_out) snprintf(text, sizeof text, "%llu objects left out", (unsigned long long)x->left_out);
    else { tone = XN_HUD_PLAIN; snprintf(text, sizeof text, "No problems"); }
  }
  xnHudRow(p, XN_HUD_PROBLEM, tone, text, "%s", "");
}

static inline void xnHudWriteText(FILE *f, const XnHudText *t) {
  for (int i = 0; i < t->n; i++) {
    if (t->l[i].tone == XN_HUD_HEAD) fprintf(f, "\n%s\n", t->l[i].label);
    else fprintf(f, "%s %-16s %s\n", t->l[i].tone == XN_HUD_BAD ? "!!" : t->l[i].tone == XN_HUD_WARN ? " !" : "  ", t->l[i].label, t->l[i].value);
  }
}
static inline void xnHudWriteFrames(FILE *f, const XnHudFrame *p, uint32_t n) {
  fprintf(f, "frame\tf3d\twall_ms\tgpu_ms\tdraws\tdispatches\tpasses\ttex_jobs\ttex_kb\tshader_ms\tgate_ms\tgpu_wait_ms\treadback_ms\tgame_cpu_ms\tmetal_mb\tprocess_mb\tlowered\n");
  for (uint32_t i = 0; i < n; i++, p++)
    fprintf(f, "%llu\t%u\t%.2f\t%.2f\t%u\t%u\t%u\t%u\t%u\t%.2f\t%.2f\t%.2f\t%.2f\t%.2f\t%u\t%u\t%u\n", (unsigned long long)p->frame, p->f3d, p->wall_us / 1e3, p->gpu_us / 1e3, p->draws, p->dispatches,
            p->passes, p->tex_jobs, p->tex_kb, p->shader_us / 1e3, p->gate_us / 1e3, p->gpu_wait_us / 1e3, p->readback_us / 1e3, p->game_cpu_us / 1e3, p->metal_mb, p->process_mb, p->lowered);
}
#endif
