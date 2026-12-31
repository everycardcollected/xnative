// Automatic shader-cache precompile before boot. Window mode pumps AppKit manually on the main thread (like xnWindowCreate's loop later in the same
// process) while a worker thread runs gfxWorklistPrecompileEx; headless mode runs it inline with throttled stderr progress.
#import <AppKit/AppKit.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "xnative_precompile_ui.h"

// shared: cancel via SIGINT / SIGTERM
static _Atomic(_Atomic int *) g_pc_cancel_target = NULL;
static void pcOnSignal(int sig) {
  (void)sig;
  _Atomic int *t = atomic_load(&g_pc_cancel_target);
  if (t) atomic_store(t, 1);   // lock-free store: async-signal-safe
}
typedef struct { struct sigaction old_int, old_term; } PcSigSave;
static void pcSignalsInstall(_Atomic int *cancel, PcSigSave *save) {
  atomic_store(&g_pc_cancel_target, cancel);
  struct sigaction sa;
  memset(&sa, 0, sizeof sa);
  sa.sa_handler = pcOnSignal;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGINT, &sa, &save->old_int);
  sigaction(SIGTERM, &sa, &save->old_term);
}
static void pcSignalsRestore(PcSigSave *save) {
  sigaction(SIGINT, &save->old_int, NULL);
  sigaction(SIGTERM, &save->old_term, NULL);
  atomic_store(&g_pc_cancel_target, NULL);
}

static const char *pcBase(const char *p) {
  const char *s = p ? strrchr(p, '/') : NULL;
  return s ? s + 1 : (p ? p : "");
}

// 1840 -> "1,840"
static void pcGroup(char *out, size_t cap, uint32_t v) {
  char raw[16];
  int n = snprintf(raw, sizeof raw, "%u", v);
  size_t o = 0;
  for (int i = 0; i < n && o + 1 < cap; i++) {
    if (i && (n - i) % 3 == 0 && o + 2 < cap) out[o++] = ',';
    out[o++] = raw[i];
  }
  out[o] = '\0';
}

static void pcEta(char *out, size_t cap, const XnPrecompileProgress *p) {
  if (p->done == 0 || p->elapsed_sec < 0.25 || p->done > p->total) { snprintf(out, cap, "estimating..."); return; }
  const double rate = (double)p->done / p->elapsed_sec;
  const double left = rate > 0.0 ? (double)(p->total - p->done) / rate : 0.0;
  if (!isfinite(left) || left < 0.0) { snprintf(out, cap, "estimating..."); return; }
  const unsigned s = (unsigned)ceil(left);
  if (s < 60u) snprintf(out, cap, "~%us left", s);
  else snprintf(out, cap, "~%um %02us left", s / 60u, s % 60u);
}

static double pcRate(const XnPrecompileProgress *p) {
  return (p->done && p->elapsed_sec > 0.0) ? (double)p->done / p->elapsed_sec : 0.0;
}

// rc 1 with a DONE final phase = sealed + stamped with some refused/failed PSOs: launch (those PSOs would fail at
// runtime anyway; the manifest lists them). Anything else non-zero is a real failure.
static int pcEffectiveRc(int rc, XnPrecompilePhase final_phase, const XnPrecompileProgress *last) {
  if (rc == 1 && final_phase == XN_PC_PHASE_DONE) {
    fprintf(stderr, "[xnative] WARN: shader cache precompiled with %u refused / %u failed of %u PSOs; launching anyway\n",
            last->refused, last->failed, last->total);
    return 0;
  }
  return rc;
}

// headless
typedef struct { double last_t; uint32_t last_done; XnPrecompileProgress last; } PcCli;
static void pcCliCb(const XnPrecompileProgress *p, void *ud) {
  PcCli *c = ud;
  c->last = *p;
  if (p->phase == XN_PC_PHASE_COMPILING) {
    if (p->done != 0 && p->done != p->total && p->elapsed_sec - c->last_t < 1.0 && p->done - c->last_done < 10u) return;
    char eta[48]; pcEta(eta, sizeof eta, p);
    fprintf(stderr, "[xnative] precompile %u/%u (%u%%) ok=%u refused=%u fail=%u %.1f/s %s\n", p->done, p->total,
            p->total ? (unsigned)(100.0 * p->done / p->total) : 0u, p->ok, p->refused, p->failed, pcRate(p), eta);
    c->last_t = p->elapsed_sec;
    c->last_done = p->done;
    return;
  }
  static const char *const names[] = {"reading worklist", "compiling", "saving shader cache manifest", "done", "cancelled", "failed"};
  const unsigned ph = (unsigned)p->phase < 6u ? (unsigned)p->phase : 5u;
  fprintf(stderr, "[xnative] precompile: %s (%.1fs)\n", names[ph], p->elapsed_sec);
}

static int pcRunHeadless(void *dev, const XnPrecompileCheck *chk, const char *cache_dir, uint32_t jobs) {
  _Atomic int cancel = 0;
  PcSigSave save;
  pcSignalsInstall(&cancel, &save);
  PcCli cli = {0};
  int rc = gfxWorklistPrecompileEx(dev, chk->worklist_path, cache_dir, jobs, pcCliCb, &cli, &cancel,
                                   chk->shader_pack_dir[0] ? chk->shader_pack_dir : NULL);
  pcSignalsRestore(&save);
  return pcEffectiveRc(rc, cli.last.phase, &cli.last);
}

// window
typedef struct {
  void *dev;
  const char *worklist, *cache_dir;
  const char *shader_pack_dir;   // NULL = none
  uint32_t jobs;
  _Atomic int cancel;
  _Atomic int finished;
  int rc;
  pthread_mutex_t mu;
  XnPrecompileProgress snap;
  int have_snap;
} PcShared;

static void pcWinCb(const XnPrecompileProgress *p, void *ud) {
  PcShared *s = ud;
  pthread_mutex_lock(&s->mu);
  s->snap = *p;
  s->have_snap = 1;
  pthread_mutex_unlock(&s->mu);
}

static void *pcWorker(void *arg) {
  PcShared *s = arg;
  int rc = gfxWorklistPrecompileEx(s->dev, s->worklist, s->cache_dir, s->jobs, pcWinCb, s, &s->cancel, s->shader_pack_dir);
  pthread_mutex_lock(&s->mu);
  s->rc = rc;
  pthread_mutex_unlock(&s->mu);
  atomic_store(&s->finished, 1);
  return NULL;
}

@interface XnPcController : NSObject <NSWindowDelegate>
@property(nonatomic, assign) PcShared *shared;
@property(nonatomic, strong) NSButton *cancelButton;
@end

@implementation XnPcController
- (void)requestCancel {
  atomic_store(&self.shared->cancel, 1);
  if (self.cancelButton.enabled) {
    self.cancelButton.enabled = NO;
    self.cancelButton.title = @"Cancelling...";
  }
}
- (void)cancelPressed:(id)sender {
  (void)sender;
  [self requestCancel];
}
- (BOOL)windowShouldClose:(NSWindow *)sender {
  (void)sender;
  [self requestCancel];
  return NO;   // closed once the worker has exited
}
@end

static NSTextField *pcLabel(NSRect r, NSFont *font, NSColor *color, BOOL wraps) {
  NSTextField *t = wraps ? [NSTextField wrappingLabelWithString:@""] : [NSTextField labelWithString:@""];
  t.frame = r;
  t.font = font;
  t.textColor = color;
  t.selectable = NO;
  if (!wraps) t.lineBreakMode = NSLineBreakByTruncatingMiddle;
  return t;
}

static NSString *pcSubtitle(const XnPrecompileCheck *chk) {
  if (chk->need == XN_PC_STALE_PACK)   // only pipelines holding a packed stage compile; the rest are cache hits
    return [NSString stringWithFormat:@"Shader pack updated (%s). Precompiling its shaders before launch so gameplay "
                                      @"stays smooth.", chk->reason];
  if (chk->need == XN_PC_STALE_WORKLIST)   // pipelines the previous precompile already built are cache hits
    return [NSString stringWithFormat:@"More shaders recorded from earlier play (%s). Precompiling them before launch "
                                      @"so gameplay stays smooth.", chk->reason];
  if (chk->need == XN_PC_STALE_COMPILER) {
    if (chk->prev_stage_ver != 0 && chk->prev_stage_ver != chk->cur_stage_ver)
      return [NSString stringWithFormat:@"Shader cache format updated (v%u -> v%u). Precompiling shaders before launch so "
                                        @"gameplay stays smooth.", chk->prev_stage_ver, chk->cur_stage_ver];
    const int g = strcmp(chk->prev_gpuc_id, chk->cur_gpuc_id) != 0;
    const int m = strcmp(chk->prev_msc_id, chk->cur_msc_id) != 0;
    if (g || m) {
      const char *from = g ? chk->prev_gpuc_id : chk->prev_msc_id, *to = g ? chk->cur_gpuc_id : chk->cur_msc_id;
      return [NSString stringWithFormat:@"Shader compiler updated (%.8s -> %.8s). Precompiling shaders before launch so "
                                        @"gameplay stays smooth.", from, to];
    }
    return @"Shader compiler settings changed. Precompiling shaders before launch so gameplay stays smooth.";
  }
  return @"Precompiling shader cache for this build before launching so gameplay stays smooth.";
}

static void pcRefresh(PcShared *s, const XnPrecompileCheck *chk, NSProgressIndicator *bar, NSTextField *primary,
                      NSTextField *detail, double t_wall) {
  XnPrecompileProgress p;
  int have;
  pthread_mutex_lock(&s->mu);
  p = s->snap;
  have = s->have_snap;
  pthread_mutex_unlock(&s->mu);
  if (!have) { p = (XnPrecompileProgress){.phase = XN_PC_PHASE_READING}; p.elapsed_sec = t_wall; }
  char line[192];
  switch (p.phase) {
    case XN_PC_PHASE_READING:
      snprintf(line, sizeof line, "Reading worklist (%.1f MB)...", (double)chk->worklist_bytes / (1024.0 * 1024.0));
      if (!bar.indeterminate) bar.indeterminate = YES;
      break;
    case XN_PC_PHASE_COMPILING: {
      if (bar.indeterminate) {
        bar.indeterminate = NO;
        [bar stopAnimation:nil];
      }
      bar.minValue = 0;
      bar.maxValue = p.total ? (double)p.total : 1.0;
      bar.doubleValue = (double)p.done;
      char d[24], t[24], eta[48];
      pcGroup(d, sizeof d, p.done);
      pcGroup(t, sizeof t, p.total);
      pcEta(eta, sizeof eta, &p);
      snprintf(line, sizeof line, "%s / %s shaders  •  %u%%  •  %.1f/s  •  %s", d, t,
               p.total ? (unsigned)(100.0 * p.done / p.total) : 0u, pcRate(&p), eta);
      break;
    }
    case XN_PC_PHASE_FINISHING:
    case XN_PC_PHASE_DONE:
      bar.doubleValue = bar.maxValue;
      snprintf(line, sizeof line, "Saving shader cache manifest...");
      break;
    case XN_PC_PHASE_CANCELLED: snprintf(line, sizeof line, "Cancelled."); break;
    default: snprintf(line, sizeof line, "Precompilation failed."); break;
  }
  primary.stringValue = [NSString stringWithUTF8String:line];
  char det[256];
  int n = snprintf(det, sizeof det, "%s  •  elapsed %.1fs  •  ok %u", pcBase(chk->worklist_path),
                   have ? p.elapsed_sec : t_wall, p.ok);
  if (p.failed && n > 0 && (size_t)n < sizeof det) n += snprintf(det + n, sizeof det - (size_t)n, "  •  fail %u", p.failed);
  if (p.jobs && n > 0 && (size_t)n < sizeof det) snprintf(det + n, sizeof det - (size_t)n, "  •  %u workers", p.jobs);
  detail.stringValue = [NSString stringWithUTF8String:det];
}

static void pcDrainEvents(void) {
  for (;;) {
    NSEvent *ev = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:[NSDate distantPast]
                                        inMode:NSDefaultRunLoopMode dequeue:YES];
    if (!ev) break;
    [NSApp sendEvent:ev];
  }
}

static int pcRunWindow(void *dev, const XnPrecompileCheck *chk, const char *cache_dir, uint32_t jobs) {
  static int s_launched = 0;
  [NSApplication sharedApplication];
  [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
  if (!s_launched && ![NSApp isRunning]) {
    [NSApp finishLaunching];
    s_launched = 1;
  }

  PcShared *s = calloc(1, sizeof *s);
  if (!s) return 1;
  s->dev = dev;
  s->worklist = chk->worklist_path;
  s->cache_dir = cache_dir;
  s->shader_pack_dir = chk->shader_pack_dir[0] ? chk->shader_pack_dir : NULL;
  s->jobs = jobs;
  s->rc = 1;
  pthread_mutex_init(&s->mu, NULL);

  const CGFloat W = 480, H = 206, M = 20;
  NSWindow *win = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, W, H)
                                              styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
                                                backing:NSBackingStoreBuffered
                                                  defer:NO];
  win.releasedWhenClosed = NO;
  win.title = @"xnative — Updating Shader Cache";
  XnPcController *ctl = [XnPcController new];
  ctl.shared = s;
  win.delegate = ctl;
  NSView *cv = win.contentView;

  NSTextField *title = pcLabel(NSMakeRect(M, 164, W - 2 * M, 22), [NSFont boldSystemFontOfSize:15], NSColor.labelColor, NO);
  title.stringValue = @"Updating Shader Cache";
  NSTextField *sub = pcLabel(NSMakeRect(M, 118, W - 2 * M, 44), [NSFont systemFontOfSize:12], NSColor.secondaryLabelColor, YES);
  sub.stringValue = pcSubtitle(chk);
  NSProgressIndicator *bar = [[NSProgressIndicator alloc] initWithFrame:NSMakeRect(M, 92, W - 2 * M, 20)];
  bar.style = NSProgressIndicatorStyleBar;
  bar.indeterminate = YES;
  bar.minValue = 0;
  bar.maxValue = 1;
  [bar startAnimation:nil];
  NSTextField *primary = pcLabel(NSMakeRect(M, 68, W - 2 * M, 18),
                                 [NSFont monospacedDigitSystemFontOfSize:12 weight:NSFontWeightMedium], NSColor.labelColor, NO);
  NSTextField *detail = pcLabel(NSMakeRect(M, 50, W - 2 * M, 16),
                                [NSFont monospacedDigitSystemFontOfSize:11 weight:NSFontWeightRegular],
                                NSColor.tertiaryLabelColor, NO);
  NSButton *cancel = [NSButton buttonWithTitle:@"Cancel" target:ctl action:@selector(cancelPressed:)];
  cancel.keyEquivalent = @"\033";
  [cancel sizeToFit];
  NSRect cf = cancel.frame;
  cf.size.width = MAX(cf.size.width, 96);
  cf.origin = NSMakePoint(W - M - cf.size.width, 12);
  cancel.frame = cf;
  ctl.cancelButton = cancel;
  for (NSView *v in @[ title, sub, bar, primary, detail, cancel ]) [cv addSubview:v];

  [win center];
  [win makeKeyAndOrderFront:nil];
  [NSApp activateIgnoringOtherApps:YES];

  PcSigSave save;
  pcSignalsInstall(&s->cancel, &save);
  pthread_t th;
  const uint64_t start_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  if (pthread_create(&th, NULL, pcWorker, s) != 0) {
    pcSignalsRestore(&save);
    [win orderOut:nil];
    [win close];
    pthread_mutex_destroy(&s->mu);
    free(s);
    fprintf(stderr, "[xnative] precompile: cannot start worker thread\n");
    return 1;
  }
  while (!atomic_load(&s->finished)) {
    @autoreleasepool {
      NSEvent *ev = [NSApp nextEventMatchingMask:NSEventMaskAny
                                       untilDate:[NSDate dateWithTimeIntervalSinceNow:0.05]
                                          inMode:NSDefaultRunLoopMode
                                         dequeue:YES];
      if (ev) [NSApp sendEvent:ev];
      if (atomic_load(&s->cancel) && cancel.enabled) [ctl requestCancel];   // SIGINT / SIGTERM path
      pcRefresh(s, chk, bar, primary, detail, (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start_ns) / 1e9);
      [NSApp updateWindows];
    }
  }
  pthread_join(th, NULL);
  pcSignalsRestore(&save);
  [bar stopAnimation:nil];
  win.delegate = nil;
  [win orderOut:nil];
  [win close];
  pcDrainEvents();

  XnPrecompileProgress last = s->snap;
  int rc = pcEffectiveRc(s->rc, last.phase, &last);
  pthread_mutex_destroy(&s->mu);
  free(s);

  if (rc != 0 && rc != 130) {
    NSAlert *a = [NSAlert new];
    a.alertStyle = NSAlertStyleCritical;
    a.messageText = @"Shader Precompilation Failed";
    a.informativeText = [NSString stringWithFormat:
        @"xnative could not finish updating the shader cache (exit code %d; %u of %u shaders compiled, %u failed). "
        @"The game was not launched so it never runs on a half-compiled cache.\n\n"
        @"See the [PRECOMPILE] lines in the terminal log for details, then relaunch to retry.",
        rc, last.ok, last.total, last.failed];
    [a addButtonWithTitle:@"Quit"];
    [NSApp activateIgnoringOtherApps:YES];
    [a runModal];
    pcDrainEvents();
  }
  return rc;
}

int xnPrecompileRunUI(void *mtl_device, const XnPrecompileCheck *chk, const char *cache_dir, uint32_t jobs, int headless) {
  if (!mtl_device || !chk || !chk->worklist_path[0] || !cache_dir || !*cache_dir) return 2;
  if (headless) return pcRunHeadless(mtl_device, chk, cache_dir, jobs);
  @autoreleasepool {
    return pcRunWindow(mtl_device, chk, cache_dir, jobs);
  }
}
