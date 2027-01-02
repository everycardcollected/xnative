// What the FPS overlay reads from a running game (include/xn_hud.h has the sums and the lines, xnative_window.m draws). Included once by xnative_run.m, after
// xnative_gfxmenu.inc. The present thread leaves one record a picture here; everything else is asked for by the window's thread, and only while it is needed.
// Key B, in every mode of the overlay: a folder report-<time> beside the log (or <repository>/reports without a log file) with report.txt, frames.tsv (the last
// 1,200 presents), log-end.txt and the picture. Scripts: set HUD_MODE 0|3|4|2 (off, pill, pill with details, panel), set HUD_REPORT 1,
// set HUD_COST 1 (logs what the overlay cost the processor since the last HUD_COST).
#include "xn_hud.h"
#include "xn_repo_paths.h"
#include <libgen.h>

static struct {
  pthread_mutex_t mu;
  XnHudRing ring;
  struct { uint64_t frame, at_ns; double ms; } stop;
  _Atomic uint64_t render_wh, display_wh;   // of the last question for the render size
  _Atomic uint64_t place_ns;
  _Atomic float place[6];                   // player, camera (XNATIVE_PLACE=1)
  char version[96];
} g_hud = {.mu = PTHREAD_MUTEX_INITIALIZER};

static _Atomic uint64_t g_hud_push_ns, g_hud_pushes;
static void rt_hud_push(XnHudFrame *f) {
  const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  if (g_gm.on) {
    pthread_mutex_lock(&g_gm.mu);
    f->lowered = (uint32_t)xnGmLowered(&g_gm.m, NULL, 0);
    pthread_mutex_unlock(&g_gm.mu);
  }
  pthread_mutex_lock(&g_hud.mu);
  xnHudPush(&g_hud.ring, f);
  if (f->wall_us >= XN_HUD_STOP_US && f->draws >= XN_HUD_DRAWS) {
    g_hud.stop.frame = f->frame;
    g_hud.stop.ms = f->wall_us / 1e3;
    g_hud.stop.at_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  }
  pthread_mutex_unlock(&g_hud.mu);
  atomic_fetch_add_explicit(&g_hud_push_ns, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0, memory_order_relaxed);
  atomic_fetch_add_explicit(&g_hud_pushes, 1, memory_order_relaxed);
}
static void rt_hud_place(const float player[3], const float camera[3]) {
  for (int i = 0; i < 3; i++) { atomic_store_explicit(&g_hud.place[i], player[i], memory_order_relaxed); atomic_store_explicit(&g_hud.place[3 + i], camera[i], memory_order_relaxed); }
  atomic_store_explicit(&g_hud.place_ns, clock_gettime_nsec_np(CLOCK_UPTIME_RAW), memory_order_release);
}
static uint32_t rt_hud_frames(void *ctx, XnHudFrame *out, uint32_t cap) {
  (void)ctx;
  pthread_mutex_lock(&g_hud.mu);
  const uint32_t n = xnHudLast(&g_hud.ring, out, cap);
  pthread_mutex_unlock(&g_hud.mu);
  return n;
}

static bool rt_hud_log_path(char out[PATH_MAX]) {   // where our log goes, when that is a file
  struct stat st;
  return !fstat(STDERR_FILENO, &st) && S_ISREG(st.st_mode) && fcntl(STDERR_FILENO, F_GETPATH, out) == 0;
}
static void rt_hud_version(void) {   // a play version has its commit in the file COMMIT beside its build folder
  char exe[PATH_MAX], real[PATH_MAX], path[PATH_MAX + 16];
  uint32_t n = sizeof exe;
  const char *own = getenv("XN_PROGRAM");   // set behind the signed loader (xn_order_loader.h), whose path the system gives there
  if ((!own && _NSGetExecutablePath(exe, &n)) || !realpath(own ? own : exe, real)) return;
  struct stat st = {0};
  (void)stat(real, &st);
  char when[32] = "";
  struct tm tm;
  if (localtime_r(&st.st_mtime, &tm)) strftime(when, sizeof when, "%d %b %H:%M", &tm);
  char *dir = dirname(real), up[PATH_MAX];
  snprintf(up, sizeof up, "%s", dir);
  const char *over = dirname(up);
  char name[64], commit[64] = "";
  snprintf(name, sizeof name, "%s", basename((char *)over));
  snprintf(path, sizeof path, "%s/COMMIT", over);
  FILE *f = fopen(path, "r");
  if (f) { if (!fgets(commit, 13, f)) commit[0] = 0; fclose(f); commit[strcspn(commit, " \r\n")] = 0; }
  snprintf(g_hud.version, sizeof g_hud.version, "%s%s%s, built %s", name, commit[0] ? " " : "", commit, when);
}

static void rt_hud_facts(void *ctx, XnHudFacts *x) {
  XnRuntime *rt = ctx;
  const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  snprintf(x->version, sizeof x->version, "%s", g_hud.version);
  const uint64_t r = atomic_load_explicit(&g_hud.render_wh, memory_order_relaxed), d = atomic_load_explicit(&g_hud.display_wh, memory_order_relaxed);
  const uint32_t ran = __atomic_load_n(&g_xn_upscaler_ran, __ATOMIC_RELAXED);   // what really made the last picture (xn_picture.h)
  const char *up = ran == XN_RAN_NONE ? "no 3D picture yet" : ran == XN_RAN_APPLE ? "Apple's upscaler" : xnUpscalerName(ran);
  if (r) snprintf(x->picture, sizeof x->picture, "%ux%u to %ux%u, %s%s%s", (unsigned)(r >> 32), (unsigned)r, (unsigned)(d >> 32), (unsigned)d, up,
                  xnFrameGenOn() ? ", frame generation" : "", rt->hdr_nits > 0 ? ", HDR" : "");
  (void)xnPassTraceKinds(x->kind_ms);
  XnVmStats vm;
  if (xnMemGuardVmStats(&vm)) x->free_mb = (vm.free_bytes + vm.inactive_bytes) >> 20;
  x->phys_mb = NSProcessInfo.processInfo.physicalMemory >> 20;
  x->pressure = atomic_load_explicit(&g_last_vm_pressure, memory_order_relaxed);
  x->streaming = (int)atomic_load_explicit(&g_stream_pressure_level, memory_order_relaxed);
  x->heat = (int)NSProcessInfo.processInfo.thermalState;
  x->low_power = NSProcessInfo.processInfo.lowPowerModeEnabled;
  ID3D12Device2 *dev = atomic_load_explicit(&rt->inner_gfx_dev, memory_order_acquire);
  if (dev) {
    const GfxDropCounts c = gfxDropCounts(dev);
    x->left_out = c.late_draw + c.failed_draw + c.fmt_draw + c.as_draw + c.rect_indexed_draw + c.late_disp + c.failed_disp;
  }
  if (rt->exec) {
    const ExecFaultCounts f = execFaultCounts(rt->exec);
    const struct { const char *name; uint64_t n; } k[] = {{"GPU lost", f.device_lost}, {"dead handle", f.dead_handle}, {"refused work", f.refused_stream}, {"job order", f.ticket_order},
      {"missing signal", f.missing_signal}, {"shader failed", f.pso_failed}, {"changed while read", f.stream_touched}, {"too many records", f.records_over_limit},
      {"write to nowhere", f.gpu_store_unmapped}, {"bad descriptor", f.descriptor}, {"dead texture job", f.dead_conv_job}, {"other", f.other}};
    x->faults = f.total;
    x->failed_ticket = execFirstFailedTicket(rt->exec);
    for (size_t i = 0; i < sizeof k / sizeof *k; i++) {
      const size_t at = strlen(x->fault_names);
      if (k[i].n) snprintf(x->fault_names + at, sizeof x->fault_names - at, "%s%s %llu", at ? ", " : "", k[i].name, (unsigned long long)k[i].n);
    }
  }
  pthread_mutex_lock(&g_hud.mu);
  if (g_hud.stop.frame) { x->stop.frame = g_hud.stop.frame; x->stop.ms = g_hud.stop.ms; x->stop.ago_s = xnHudAge(now, g_hud.stop.at_ns); }
  pthread_mutex_unlock(&g_hud.mu);
  const uint64_t at = atomic_load_explicit(&g_hud.place_ns, memory_order_acquire);
  if ((x->has_place = at != 0)) {
    for (int i = 0; i < 3; i++) { x->player[i] = atomic_load_explicit(&g_hud.place[i], memory_order_relaxed); x->camera[i] = atomic_load_explicit(&g_hud.place[3 + i], memory_order_relaxed); }
    x->place_age_s = xnHudAge(now, at);
  }
}

static void rt_hud_log_end(const char *from, const char *to) {   // the last 1 MB of the log
  FILE *in = fopen(from, "r"), *out = in ? fopen(to, "w") : NULL;
  if (out) {
    static const off_t MOST = 1 << 20;
    char b[65536];
    size_t n;
    off_t left = MOST;
    if (fseeko(in, -MOST, SEEK_END)) rewind(in);
    while (left > 0 && (n = fread(b, 1, sizeof b, in)) > 0) { (void)fwrite(b, 1, n, out); left -= (off_t)n; }
    fclose(out);
  }
  if (in) fclose(in);
}
static int rt_hud_report(void *ctx, char *dir, size_t cap) {
  XnRuntime *rt = ctx;
  char log[PATH_MAX] = "", base[PATH_MAX] = "", path[PATH_MAX + 32], when[32];
  const bool has_log = rt_hud_log_path(log);
  if (has_log) { char c[PATH_MAX]; snprintf(c, sizeof c, "%s", log); snprintf(base, sizeof base, "%s", dirname(c)); }
  else { char root[PATH_MAX - 16]; if (!xnRepoRoot(root, sizeof root)) return 0; snprintf(base, sizeof base, "%s/reports", root); (void)mkdir(base, 0755); }
  const time_t t = time(NULL);
  struct tm tm;
  if (!localtime_r(&t, &tm)) return 0;
  strftime(when, sizeof when, "%m%d-%H%M%S", &tm);
  int n = snprintf(dir, cap, "%s/report-%s", base, when);
  if (n <= 0 || (size_t)n >= cap || (mkdir(dir, 0755) && errno != EEXIST)) { rt_log("[REPORT] %s could not be made: %s", dir, strerror(errno)); return 0; }

  XnHudFrame *f = malloc(XN_HUD_RING * sizeof *f);
  XnHudFacts x = {0};
  XnHudText *text = malloc(sizeof *text);
  if (!f || !text) { free(f); free(text); return 0; }
  const uint32_t have = rt_hud_frames(rt, f, XN_HUD_RING);
  const XnHudStats one = xnHudStats(f, have, 1000000u), ten = xnHudStats(f, have, 10000000u);
  const XnOverlayStats st = rt_overlay_stats(rt);
  XnGm gm;
  rt_hud_facts(rt, &x);
  x.loading = st.inflight; x.compiling = st.compiling; x.compiled = st.compiles_begun;
  if (g_gm.on) { pthread_mutex_lock(&g_gm.mu); gm = g_gm.m; pthread_mutex_unlock(&g_gm.mu); }
  xnHudLines(text, &one, &ten, &x, g_gm.on ? &gm : NULL);
  snprintf(path, sizeof path, "%s/report.txt", dir);
  FILE *out = fopen(path, "w");
  bool ok = out != NULL;
  if (out) {
    fprintf(out, "xnative report %s, frame %llu, 3D frame %llu\n%.0f FPS, slowest 1%% of the last 10 s: %.0f FPS\n\n", when, (unsigned long long)st.real_frames, (unsigned long long)xnProf3dFrame(),
            one.ms > 0 ? 1000.0 / one.ms : 0.0, ten.low_fps);
    xnHudWriteText(out, text);
    if (x.has_place) fprintf(out, "   Camera           %.1f, %.1f, %.1f (%.1f s before)\n", (double)x.camera[0], (double)x.camera[1], (double)x.camera[2], x.place_age_s);
    if (rt->exec) { char q[1024]; (void)execQueueProgress(rt->exec, q, sizeof q); fprintf(out, "   GPU queues       %s\n", q); }
    if (has_log) fprintf(out, "   Whole log        %s\n", log);
    ok = !fclose(out);
  }
  snprintf(path, sizeof path, "%s/frames.tsv", dir);
  if ((out = fopen(path, "w"))) { xnHudWriteFrames(out, f, have); fclose(out); }
  free(f);
  free(text);
  rt_log("[REPORT] f=%llu f3d=%llu %s: %s", (unsigned long long)st.real_frames, (unsigned long long)xnProf3dFrame(), ok ? "saved" : "NOT complete", dir);
  if (has_log) {
    char *from = strdup(log), *to = NULL;
    if (from && asprintf(&to, "%s/log-end.txt", dir) > 0) dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ rt_hud_log_end(from, to); free(from); free(to); });
    else free(from);
  }
  return ok;
}

static void rt_hud_window(XnRuntime *rt, XnWindow *w) {
  static const XnHudSource src = {rt_hud_frames, rt_hud_facts, rt_hud_report};
  rt_hud_version();
  xnWindowSetHudSource(w, &src, rt);
}
static int rt_hud_control(XnRuntime *rt, const char *name, double v) {   // -1: not ours
  if (strcmp(name, "HUD_MODE") && strcmp(name, "HUD_REPORT") && strcmp(name, "HUD_COST")) return -1;
  const bool mode = !strcmp(name, "HUD_MODE"), cost = !strcmp(name, "HUD_COST");
  if (!atomic_load_explicit(&rt->has_window_flag, memory_order_acquire) || !(v >= 0 && v <= 4)) return 0;
  dispatch_async(dispatch_get_main_queue(), ^{
    XnWindow *w = rt->win;   // set and cleared on this thread
    if (!w) return;
    if (mode) { xnWindowSetHudMode(w, (int)v); return; }
    if (cost) {
      const XnHudCost c = xnWindowHudCost();
      const uint64_t n = atomic_exchange(&g_hud_pushes, 0), ns = atomic_exchange(&g_hud_push_ns, 0);
      const double per = n ? 1e6 * (double)n : 1e6;
      rt_log("[HUD_COST] over %llu pictures, processor ms a picture: record %.4f (present thread), numbers %.4f (%llu times) and drawing %.4f (%llu times) on the window's thread", (unsigned long long)n,
             (double)ns / per, (double)c.ask_ns / per, (unsigned long long)c.asks, (double)c.draw_ns / per, (unsigned long long)c.draws);
      return;
    }
    xnWindowReport(w);
  });
  return 1;
}
