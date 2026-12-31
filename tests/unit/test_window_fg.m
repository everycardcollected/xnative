// Drives the real picture sink with fake drawables, delaying both completion and presentation until after the next pair has been submitted. CPU only.
#include "../../src/app/xnative_window.m"
#include <assert.h>
// In the game they are in gfx_queue.c, which this test does not link.
uint32_t g_xn_show_even, g_xn_show_hold, g_xn_show_sync = 1u;
uint32_t g_xn_frame_gen_ran, g_xn_anr_fast, g_xn_frame_gen, g_xn_frame_gen_can = 1u, g_xn_upscaler, g_xn_upscaler_can = 1u, g_xn_upscaler_ran;
static int g_scene; static uint64_t g_seen[3];
int gfxShowEvenKeeps(uint32_t even) { return even != 0u && (even < GFX_SHOW_AT_SUBMIT || g_scene); }
void gfxShowSeen(uint64_t f, uint64_t r, uint64_t s) { g_seen[0] = f; g_seen[1] = r; g_seen[2] = s; }
_Atomic uint64_t g_xn_show_due;

@interface TestDisplay : NSObject {
@public
  unsigned acquired, commits, fail_at;
  double durations[32], shown;
  BOOL sync;
  MTLCommandBufferHandler done[32];
  MTLDrawablePresentedHandler presented[32];
}
@end
@implementation TestDisplay
- (id)nextDrawable { return ++acquired == fail_at ? nil : self; }
- (id)texture { return nil; }
- (id)commandBuffer { return self; }
- (NSError *)error { return nil; }
- (id)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)desc { (void)desc; return nil; }
- (void)addPresentedHandler:(MTLDrawablePresentedHandler)handler { presented[commits] = handler; }
- (void)addCompletedHandler:(MTLCommandBufferHandler)handler { done[commits] = handler; }
- (void)presentDrawable:(id)drawable { assert(drawable == self); durations[commits] = 0; }
- (void)presentDrawable:(id)drawable afterMinimumDuration:(double)delay {
  assert(drawable == self);
  durations[commits] = delay;
}
- (void)commit { ++commits; }
- (void)setDisplaySyncEnabled:(BOOL)on { sync = on; }
- (double)presentedTime { return shown; }
@end

static void released(void *ctx) { atomic_fetch_add((_Atomic int *)ctx, 1); }

static NSEvent *keyWith(NSEventType type, unsigned short code, BOOL repeat, NSEventModifierFlags flags) {
  return [NSEvent keyEventWithType:type location:NSZeroPoint modifierFlags:flags timestamp:1
                      windowNumber:0 context:nil characters:@"" charactersIgnoringModifiers:@""
                         isARepeat:repeat keyCode:code];
}
static NSEvent *key(NSEventType type, unsigned short code, BOOL repeat) { return keyWith(type, code, repeat, 0); }

@interface TestTitle : NSObject
@property(nonatomic, copy) NSString *title;
@end
@implementation TestTitle
@end

static int g_reports;
static uint32_t noFrames(void *c, XnHudFrame *o, uint32_t n) { (void)c; (void)o; (void)n; return 0; }
static void noFacts(void *c, XnHudFacts *o) { (void)c; (void)o; }
static int report(void *c, char *dir, size_t cap) { (void)c; (void)dir; (void)cap; g_reports++; return 0; }

// The overlay over a plain picture, written to $XN_HUD_SHOTS: for looking at.
static void shot(NSView *v, NSString *name) {
  const char *to = getenv("XN_HUD_SHOTS");
  if (!to) return;
  NSBitmapImageRep *rep = [v bitmapImageRepForCachingDisplayInRect:v.bounds];
  [v cacheDisplayInRect:v.bounds toBitmapImageRep:rep];
  assert([[rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}] writeToFile:[@(to) stringByAppendingPathComponent:name] atomically:YES]);
}
static NSData *pixels(NSView *v) {
  NSBitmapImageRep *rep = [v bitmapImageRepForCachingDisplayInRect:v.bounds];
  [v cacheDisplayInRect:v.bounds toBitmapImageRep:rep];
  return [NSData dataWithBytes:rep.bitmapData length:(NSUInteger)(rep.bytesPerRow * rep.pixelsHigh)];
}
enum { HUD_PICS = 150 };
static void fill(XnHud *hud, int heavy) {   // two very different moments
  static XnHudFrame f[HUD_PICS];
  memset(f, 0, sizeof f);
  for (int i = 0; i < HUD_PICS; i++)
    f[i] = heavy ? (XnHudFrame){.frame = i, .wall_us = i == 120 ? 188000 : 34000 + 900 * (i % 7), .gpu_us = 32000 + 800 * (i % 5), .draws = 16100, .dispatches = 1420, .passes = 130, .tex_jobs = 1340, .tex_kb = 109000, .game_cpu_us = 390000}
                 : (XnHudFrame){.frame = i, .wall_us = 26000 + 300 * (i % 3), .gpu_us = 22000 + 200 * (i % 4), .draws = 9000, .dispatches = 90, .passes = 40, .game_cpu_us = 19000};
  XnGm gm;
  xnGmInit(&gm);
  xnGmTake(&gm, XN_GM_P_AUTO);
  XnHudFacts x = {.kind_ms = {4.1f, 0, 3.2f, 0, 0, 0, 0.9f}, .free_mb = 21300, .phys_mb = 49152, .pressure = 1};
  snprintf(x.version, sizeof x.version, "example");
  snprintf(x.picture, sizeof x.picture, "1920x1080 to 3840x2160, FSR 4");
  if (heavy) {
    gm.level = 1;
    while (xnGmFollow(&gm)) {}
    XnHudFacts y = {.kind_ms = {13.1f, 0.2f, 14.8f, 0, 0.3f, 0, 3.9f, 0, 0.4f, 0}, .free_mb = 1300, .phys_mb = 49152, .pressure = 2, .loading = 3, .compiling = 3, .compiled = 412, .faults = 2, .left_out = 14,
                    .has_place = true, .player = {-668.2f, 1210.4f, 31.0f}, .streaming = 1, .heat = 2};
    memcpy(y.version, x.version, sizeof x.version); memcpy(y.picture, x.picture, sizeof x.picture);
    snprintf(y.fault_names, sizeof y.fault_names, "GPU lost 1, bad descriptor 1");
    y.stop.frame = 47990; y.stop.ms = 412; y.stop.ago_s = 9;
    x = y;
  }
  const XnHudStats one = xnHudStats(f, HUD_PICS, 1000000);
  xnHudPanel(&hud->panel, &one, &x, &gm);
  XnHudReading calm = {.fps = 38, .real = 38, .ms = 26.3, .frame = 991}, busy = {.fps = 24, .real = 24, .ms = 41.7, .frame = 48210, .inflight = 3, .progress = .5, .compiling = 3};
  [hud update:heavy ? busy : calm frameGen:NO];
}
// One element, one size a mode: two moments that differ in every number, state and line take the same place. Below the game's stars, and the number stays where it is when the panel opens.
static void testPanel(void) {
  const char *to = getenv("XN_HUD_SHOTS"), *behind[2] = {getenv("XN_HUD_DAY"), getenv("XN_HUD_NIGHT")};   // game pictures to look at it on
  const int modes[] = {XN_HUD_MINIMAL, XN_HUD_MEDIUM, XN_HUD_DETAILED};
  NSString *names[] = {@"pill", @"medium", @"panel"};
  XnHud *hud;
  NSView *v;
  for (int night = 0; night < 2; night++) {
    v = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 1920, 1080)];
    v.wantsLayer = YES;
    v.layer.backgroundColor = [NSColor colorWithRed:0.35 green:0.42 blue:0.5 alpha:1].CGColor;
    if (to && behind[night]) {
      NSImageView *iv = [[NSImageView alloc] initWithFrame:v.bounds];
      iv.image = [[NSImage alloc] initWithContentsOfFile:@(behind[night])];
      iv.imageScaling = NSImageScaleAxesIndependently;
      [v addSubview:iv];
    }
    hud = [[XnHud alloc] initWithFrame:NSZeroRect];
    [v addSubview:hud];
    NSRect pill = NSZeroRect;
    for (int m = 0; m < 3; m++) {
      hud.mode = modes[m];
      fill(hud, 0);
      const NSRect at = hud.frame;
      NSData *calm = pixels(hud);
      shot(v, [NSString stringWithFormat:@"%@-%@-calm.png", names[m], night ? @"night" : @"day"]);
      fill(hud, 1);
      assert(NSEqualRects(at, hud.frame) && ![calm isEqual:pixels(hud)]);
      shot(v, [NSString stringWithFormat:@"%@-%@-busy.png", names[m], night ? @"night" : @"day"]);
      fill(hud, 0);
      assert(NSEqualRects(at, hud.frame) && [calm isEqual:pixels(hud)] && hud.subviews.count == 0);
      assert(NSMaxX(at) == 1890 && NSMaxY(at) == 1080 - 104 && NSMinX(at) >= 1560 && NSMinY(at) > 480);
      assert(m ? NSContainsRect(at, pill) && NSHeight(at) > NSHeight(pill) : NSHeight(at) == 38);
      pill = at;
    }
  }
  [v setFrameSize:NSMakeSize(640, 360)];   // a small window: smaller, never out of it
  fill(hud, 1);
  assert(NSMinX(hud.frame) >= 0 && NSMaxX(hud.frame) < 640 && NSMinY(hud.frame) >= 0 && NSMaxY(hud.frame) < 360);
}

static void testHud(void) {
  testPanel();
  XnHudState state = {0};
  xnHudSample(&state, 1, 0, (XnOverlayStats){0});
  XnHudReading r = xnHudSample(&state, 1000000001, 52, (XnOverlayStats){26, 3, 1, 0, 0});
  assert(r.fps == 52 && r.real == 26 && fabs(r.ms - 1000.0 / 26) < 1e-3);
  assert(xnHudMs10(r.ms) == 385 && xnHudMs10(0) == 0 && xnHudMs10(5000) == 9999);
  assert(xnHudClampCount(52) == 52 && xnHudClampCount(1200) == 999);
  assert(r.inflight == 3 && r.progress == .25);
  assert(xnHudAccent(30) == 0x34d399 && xnHudAccent(29) == 0xfbbf24 &&
         xnHudAccent(20) == 0xfbbf24 && xnHudAccent(19) == 0xf87171);
  r = xnHudSample(&state, 2000000001, 62, (XnOverlayStats){62, 0, 4, 0, 0});
  assert(r.fps == 31 && fabs(r.ms - 1000.0 / 31) < 1e-3 && !r.inflight);
  r = xnHudSample(&state, 2250000001, 65, (XnOverlayStats){65, 1, 4, 0, 0});
  assert(r.progress == .8);
  xnHudSample(&state, 2500000001, 70, (XnOverlayStats){70, 0, 5, 0, 0});
  xnHudSample(&state, 4000000001, 75, (XnOverlayStats){75, 0, 5, 0, 0});
  r = xnHudSample(&state, 4250000001, 80, (XnOverlayStats){80, 2, 5, 0, 0});
  assert(r.progress == 0);
  // Loading against compiling: only a real compile, under way or begun since the last sample, says "Compiling", and for 1.5 s after it.
  XnHudState cs = {0};
  assert(!xnHudSample(&cs, 1000000000, 0, (XnOverlayStats){1, 40, 0, 0, 0}).compiling);
  assert(xnHudSample(&cs, 1250000000, 0, (XnOverlayStats){2, 40, 1, 3, 3}).compiling == 3);
  assert(xnHudSample(&cs, 1500000000, 0, (XnOverlayStats){3, 40, 2, 0, 3}).compiling == 1);
  assert(xnHudSample(&cs, 2740000000, 0, (XnOverlayStats){4, 40, 3, 0, 3}).compiling == 1);
  assert(!xnHudSample(&cs, 2760000000, 0, (XnOverlayStats){5, 40, 4, 0, 3}).compiling);
  assert(xnHudSample(&cs, 3000000000, 0, (XnOverlayStats){6, 0, 5, 0, 4}).compiling == 1);   // begun and ended between two samples

  XnLiveInput input = {0};
  XnMetalView *view = [[XnMetalView alloc] initWithFrame:NSMakeRect(0, 0, 640, 360)];
  view->input = &input;
  view->hud = [[XnHud alloc] initWithFrame:NSZeroRect];
  [view addSubview:view->hud];
  assert(![view->hud hitTest:NSZeroPoint] && !view->hud.acceptsFirstResponder);
  assert(view->hud.mode == XN_HUD_MINIMAL && !view->hud.hidden);

  // No jitter: the frame is bit-identical across values (fps 0 = no sample yet) and shader states, with and without frame generation.
  static const unsigned fpsSeq[] = {120, 52, 9, 1, 0};
  static const double msSeq[] = {8.3, 19.2, 111.1, 1000.0, 0};
  static const uint64_t frameSeq[] = {1, 99, 12345, 9999999, 0}, jobSeq[] = {0, 1, 14, 99999, 0};
  for (int mode = XN_HUD_DETAILED; mode <= XN_HUD_MEDIUM; mode++) {
    view->hud.mode = mode;
    CGFloat width[2];
    for (int fg = 0; fg < 2; fg++) {
      [view->hud update:(XnHudReading){.fps = 60} frameGen:fg];
      const NSRect ref = view->hud.frame;
      width[fg] = NSWidth(ref);
      for (unsigned i = 0; i < 5; i++) {
        [view->hud update:(XnHudReading){fpsSeq[i], fpsSeq[i] / 2, msSeq[i], frameSeq[i], jobSeq[i], 0.5, i == 3 ? 2 : 0} frameGen:fg];
        const NSRect h = view->hud.frame;
        assert(memcmp(&ref, &h, sizeof h) == 0);
      }
    }
    // The panel has a line more with frame generation; a window under 430 points high shrinks it for that, so that it stays inside.
    assert(width[0] <= width[1] || (NSHeight(view.bounds) < 430 && width[1] > 0.95 * width[0]));
  }
  view->hud.mode = XN_HUD_COMPACT;

  // NSView -layout must never collide with a property of XnHud or a subview.
  [NSApplication sharedApplication];
  NSWindow *lw = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 640, 360)
      styleMask:NSWindowStyleMaskTitled backing:NSBackingStoreBuffered defer:NO];
  lw.contentView = view;
  [lw layoutIfNeeded];
  [view layoutSubtreeIfNeeded];
  view->hud.mode = XN_HUD_DETAILED;
  [view layoutSubtreeIfNeeded];
  lw.contentView = nil;
  view->hud.mode = XN_HUD_COMPACT;

  // Mode setter: off hides; anything unknown is the pill.
  view->hud.mode = XN_HUD_OFF;
  assert(view->hud.hidden);
  view->hud.mode = 7;
  assert(view->hud.mode == XN_HUD_MINIMAL && !view->hud.hidden);

  // F3 / ` go pill -> details -> panel -> off -> pill; repeats and key-ups are ignored and never reach the guest.
  [view keyDown:key(NSEventTypeKeyDown, 49, NO)];
  [view keyDown:key(NSEventTypeKeyDown, 99, NO)];
  [view keyDown:key(NSEventTypeKeyDown, 99, YES)];
  [view keyUp:key(NSEventTypeKeyUp, 99, NO)];
  assert(view->hud.mode == XN_HUD_MEDIUM && !view->hud.hidden && input.buttons == GameInputGamepadA);
  [view keyDown:key(NSEventTypeKeyDown, 99, NO)];
  assert(view->hud.mode == XN_HUD_DETAILED && !view->hud.hidden);
  [view keyDown:key(NSEventTypeKeyDown, 50, NO)];
  assert(view->hud.mode == XN_HUD_OFF && view->hud.hidden && !view->keys[50] && !view->keys[99]);
  [view keyDown:key(NSEventTypeKeyDown, 99, NO)];
  assert(view->hud.mode == XN_HUD_MINIMAL && !view->hud.hidden && input.buttons == GameInputGamepadA);
  [view keyUp:key(NSEventTypeKeyUp, 49, NO)];
  assert(!input.buttons);

  // Keys held while the window loses the keyboard: their key-ups go elsewhere, so they count as let go. As AppKit does it, by the notification.
  XnWindowDelegate *del = [XnWindowDelegate new];
  lw.contentView = view;
  lw.delegate = del;
  [view keyDown:key(NSEventTypeKeyDown, 13, NO)];   // W
  [view keyDown:key(NSEventTypeKeyDown, 15, NO)];   // R
  [view keyDown:key(NSEventTypeKeyDown, 49, NO)];   // Space
  assert(input.left_y == 1 && input.right_trigger == 1 && input.buttons == GameInputGamepadA);
  [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidResignKeyNotification object:lw];
  assert(input.left_y == 0 && input.right_trigger == 0 && !input.buttons && !view->keys[13] && !view->keys[15] && !view->keys[49]);
  [view keyDown:key(NSEventTypeKeyDown, 13, YES)];  // back, and W is still down: its repeat counts
  assert(input.left_y == 1);
  [view keyUp:key(NSEventTypeKeyUp, 13, NO)];
  assert(input.left_y == 0);

  // With Command: a key let go is let go (the application alone would keep that event), and a key pressed is for the Mac, not for the game or the overlay.
  assert([lw makeFirstResponder:view]);
  [view keyDown:key(NSEventTypeKeyDown, 13, NO)];   // W, then Command
  [view keyDown:keyWith(NSEventTypeKeyDown, 13, YES, NSEventModifierFlagCommand)];
  assert(input.left_y == 1);                        // still held: still walking
  xnWindowSendEvent(lw, keyWith(NSEventTypeKeyUp, 13, NO, NSEventModifierFlagCommand));
  assert(input.left_y == 0 && !view->keys[13]);
  [view keyDown:keyWith(NSEventTypeKeyDown, 8, NO, NSEventModifierFlagCommand)];    // Cmd+C
  [view keyDown:keyWith(NSEventTypeKeyDown, 13, NO, NSEventModifierFlagCommand)];   // Cmd+W
  const int hud_mode = view->hud.mode;
  [view keyDown:keyWith(NSEventTypeKeyDown, 99, NO, NSEventModifierFlagCommand)];   // Cmd+F3
  assert(!input.buttons && input.left_y == 0 && !view->keys[8] && !view->keys[13] && view->hud.mode == hud_mode);
  lw.delegate = nil;
  lw.contentView = nil;

  // A key down and up before the game looks: noted for its next read, once. A repeat is no new press.
  (void)xnTapRead(&input.taps, 0, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
  (void)xnTapRead(&input.taps, 0, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
  [view keyDown:key(NSEventTypeKeyDown, 49, NO)];
  [view keyUp:key(NSEventTypeKeyUp, 49, NO)];
  assert(!input.buttons && xnTapRead(&input.taps, 0, clock_gettime_nsec_np(CLOCK_UPTIME_RAW)) == GameInputGamepadA);
  assert(!xnTapRead(&input.taps, 0, clock_gettime_nsec_np(CLOCK_UPTIME_RAW)));
  [view keyDown:key(NSEventTypeKeyDown, 49, NO)];
  assert(xnTapRead(&input.taps, input.buttons, clock_gettime_nsec_np(CLOCK_UPTIME_RAW)) == GameInputGamepadA);
  [view keyDown:key(NSEventTypeKeyDown, 49, YES)];
  [view keyUp:key(NSEventTypeKeyUp, 49, NO)];
  assert(!input.taps.bits);

  // B asks for one report a press, in every mode, and never reaches the game.
  XnWindow rw = {0};
  static const XnHudSource src = {noFrames, noFacts, report};
  rw.view = view;
  view->win = &rw;
  [view keyDown:key(NSEventTypeKeyDown, 11, NO)];
  assert(g_reports == 0);   // nobody to ask yet
  xnWindowSetHudSource(&rw, &src, NULL);
  view->hud.mode = XN_HUD_OFF;
  [view keyDown:key(NSEventTypeKeyDown, 11, NO)];
  [view keyDown:key(NSEventTypeKeyDown, 11, YES)];
  [view keyUp:key(NSEventTypeKeyUp, 11, NO)];
  assert(g_reports == 1 && !input.buttons && !view->keys[11]);
  view->win = NULL;
  view->hud.mode = XN_HUD_COMPACT;

  // Title bar: clean by default, debug stats only with debug_title.
  TestTitle *tt = [TestTitle new];
  tt.title = @"xnative";
  XnWindow tw = {0};
  tw.window = (id)tt;
  tw.clock = [XnDisplayClock new];
  tw.view = view;
  xnWindowSetHudMode(&tw, XN_HUD_DETAILED);
  assert(view->hud.mode == XN_HUD_DETAILED);
  xnWindowSetHudMode(&tw, XN_HUD_COMPACT);
  uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  tw.last_fps_ns = t0;
  xnWindowUpdateTitle(&tw, 120, t0 + 1000000000ull, YES);
  [[NSRunLoop mainRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.05]];
  assert([tt.title isEqualToString:@"xnative"]);
  xnWindowSetDebugTitle(&tw, 1);
  assert(tw.debug_title);
  xnWindowUpdateTitle(&tw, 240, t0 + 2000000000ull, YES);
  for (int i = 0; i < 50 && [tt.title isEqualToString:@"xnative"]; i++)
    [[NSRunLoop mainRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
  assert([tt.title hasPrefix:@"xnative — Metal 4  |  Frame #240"]);
  xnWindowSetDebugTitle(&tw, 0);
  assert(!tw.debug_title);
}

// Frame generation and the even pictures while the game runs: every picture is given back once, none is shown after a newer one, and the display's pace follows.
static void testSwitching(XnWindow *win, TestDisplay *d, void *tex) {
  _Atomic int back = 0;
  g_xn_show_even = GFX_SHOW_AT_INPUT; g_xn_show_sync = 1; g_scene = 1; g_xn_show_hold = 0;
  assert(gfxShowEven() == GFX_SHOW_AT_INPUT);
  win->fg_ema_ns = 5; win->fg_had_paired = YES; atomic_store(&win->clock->correction_ns, 7);
  const unsigned c = d->commits;
  xnWindowPresentSink(win, tex, 40, released, &back);        // on its way to the display
  dispatch_sync(win->display_q, ^{});
  xnWindowPresentSink(win, tex, 41, released, &back);        // waits in the mailbox
  assert(d->commits == c + 1 && win->mb_tex && !back && d->sync);
  g_xn_frame_gen = 1;                                        // the menu
  xnWindowPresentPairSink(win, NULL, tex, 42, 0, released, &back);   // the first one after it has no in-between picture yet
  dispatch_sync(win->display_q, ^{});
  assert(win->frame_gen && !win->mb_tex && back == 1 && d->commits == c + 2 && !d->durations[c + 1] && d->sync);   // 41 is left out, 42 shown at once
  assert(win->fg_ema_ns == 0 && !win->fg_had_paired && !atomic_load(&win->clock->correction_ns));
  assert(gfxShowEven() == 0 && g_xn_show_even == GFX_SHOW_AT_INPUT);   // even pictures rest, the choice stays
  xnWindowPresentPairSink(win, tex, tex, 43, 40000000, released, &back);
  dispatch_sync(win->display_q, ^{});
  assert(d->commits == c + 4 && d->durations[c + 3] > 0);
  const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  atomic_store(&win->clock->made_ns, 0);
  assert(xnWindowFgState(win, now) == XN_FG_PAUSED);
  d->shown = now / 1e9;
  d->presented[c + 3]((id)d); assert(xnWindowFgState(win, now) == XN_FG_PAUSED);   // a real picture is no proof
  d->presented[c + 2]((id)d); assert(xnWindowFgState(win, now + 1000) == XN_FG_RUNS && xnWindowFgState(win, now + 2ull * XN_FG_SEEN_NS) == XN_FG_PAUSED);
  g_xn_frame_gen = 0;
  xnWindowPresentPairSink(win, tex, tex, 44, 40000000, released, &back);   // made while it was on: its in-between picture is left out
  dispatch_sync(win->display_q, ^{});
  assert(!win->frame_gen && win->mb_frame_no == 44 && d->commits == c + 4 && gfxShowEven() == GFX_SHOW_AT_INPUT);   // 40 is still read
  g_xn_show_even = 0;
  d->done[c]((id)d);
  dispatch_sync(win->display_q, ^{});
  assert(d->commits == c + 5 && !d->durations[c + 4] && !d->sync && xnWindowFgState(win, now) == XN_FG_OFF);
  for (unsigned i = 1; i < 5; i++) d->done[c + i]((id)d);
  assert(!dispatch_group_wait(win->inflight_grp, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)));
  assert(back == 5 && !win->display_inflight);
  g_xn_frame_gen_can = 0; g_xn_frame_gen = 1;                // a Mac or a start without it: the choice does nothing
  xnWindowPresentSink(win, tex, 45, released, &back);
  dispatch_sync(win->display_q, ^{});
  assert(!win->frame_gen && d->commits == c + 6);
  d->done[c + 5]((id)d);
  assert(back == 6);
  for (unsigned i = 0; i < 200; i++) {                       // on and off at every picture
    g_xn_frame_gen_can = 1; g_xn_frame_gen = i % 3 == 0;
    const unsigned at = d->commits; d->commits = 0;
    xnWindowPresentPairSink(win, tex, tex, 50 + i, 40000000, released, &back);
    dispatch_sync(win->display_q, ^{});
    for (unsigned k = 0; k < d->commits; k++) d->done[k]((id)d);
    dispatch_sync(win->display_q, ^{});
    assert(d->commits == (i % 3 ? 1u : 2u) && d->sync == (i % 3 == 0));
    d->commits = at;
  }
  assert(!dispatch_group_wait(win->inflight_grp, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)) && back == 206);
  g_xn_frame_gen = 0;
}

// Delay left behind by long frames: a pair that finds pictures waiting is given fewer ticks.
static void testCatchUp(XnWindow *win, TestDisplay *d, void *tex) {
  _Atomic int back = 0;
  g_xn_frame_gen = 1; d->commits = 0;
  for (unsigned i = 0; i < 2; i++) {
    atomic_store(&win->clock->seen, win->fg_handed);   // the tests before this one leave callbacks out
    xnWindowPresentPairSink(win, tex, tex, 300 + i, 33333333, released, &back);
    dispatch_sync(win->display_q, ^{});
    win->fg_queue.end_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + NSEC_PER_SEC;   // a picture that is not due for a long time
  }
  assert(d->commits == 4 && win->clock->drained == 1 && win->fg_queue.draining);
  assert(ceil(d->durations[1] * 120) == 2);
  assert(!d->durations[2] && ceil(d->durations[3] * 120) == 2);
  // A real picture alone: a whole pair behind the one before if nothing waits, at once if something does.
  for (unsigned i = 0; i < 3; i++) {
    atomic_store(&win->clock->seen, win->fg_handed);
    win->fg_queue.end_ns = i == 2 ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + NSEC_PER_SEC : 1u;
    xnWindowPresentPairSink(win, NULL, tex, 310 + i, 0, released, &back);
    dispatch_sync(win->display_q, ^{});
    assert(win->fg_had_paired == (i < 2));
  }
  assert(d->commits == 7 && win->clock->held == 2);
  assert(ceil(d->durations[4] * 120) == 4 && ceil(d->durations[5] * 120) == 4 && !d->durations[6]);
  const uint64_t handed = win->fg_handed;
  d->presented[6]((id)d); d->presented[5]((id)d);   // callbacks out of order: the newest counts
  assert(win->clock->seen == handed);
  for (unsigned i = 0; i < 7; i++) d->done[i]((id)d);
  assert(!dispatch_group_wait(win->inflight_grp, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)) && back == 5);
  g_xn_frame_gen = 0;
}

// In a view that is not 16:9 the layer keeps the picture's shape on black, and the pill, the menu and the note stand on the picture, not on the bars.
static void testShape(void) {
  XnMetalView *v = [[XnMetalView alloc] initWithFrame:NSMakeRect(0, 0, 1500, 1000)];
  v.wantsLayer = YES;
  CAMetalLayer *l = (CAMetalLayer *)v.layer;
  assert([l isKindOfClass:[CAMetalLayer class]]);
  XnHud *hud = v->hud = [[XnHud alloc] initWithFrame:NSZeroRect];
  XnHudNotice *note = v->notice = [[XnHudNotice alloc] initWithFrame:NSMakeRect(0, 0, 100, 20)];
  XnMenuView *menu = [[XnMenuView alloc] initWithFrame:NSMakeRect(0, 0, XN_MENU_W, XN_MENU_TOP)];
  xnGmInit(&menu->gm);
  [v addSubview:hud]; [v addSubview:note]; [v addSubview:menu];
  XnWindow w = {0};
  w.view = v; w.layer = l;
  xnWindowSetMaxDrawableSize(&w, 4000, 4000);   // no cap, also on a screen with two pixels to a point
  uint32_t pw, ph;
  xnWindowSyncDrawableSize(l, v, &w.backing_wh, 4000, 4000);
  [hud place]; [menu place]; [note place];
  xnWindowBackingSize(&w, &pw, &ph);
  const NSRect p = xnPictureRect(v.bounds);
  assert(l.drawableSize.width == pw && l.drawableSize.height == ph && CGColorEqualToColor(l.backgroundColor, CGColorGetConstantColor(kCGColorBlack)));
  assert([l.contentsGravity isEqualToString:kCAGravityResizeAspect]);
  assert(abs((int)pw * 9 - (int)ph * 16) < 16);
  assert(NSEqualRects(p, NSMakeRect(0, 78, 1500, 843.75)));
  assert(NSContainsRect(p, hud.frame) && NSContainsRect(p, menu.frame) && NSContainsRect(p, note.frame));
  assert(NSMinY(note.frame) == NSMinY(p) + 12 && fabs(NSMaxY(menu.frame) - (NSMaxY(p) - XN_MENU_MARGIN)) < 0.01);
  // Within 2 percent the layer fills the view, just beyond it keeps the shape: the size and the layer's placement change together.
  static const struct { double h; BOOL fills; } near[] = {{988, YES}, {953, YES}, {952, NO}, {991, YES}, {992, NO}};
  for (size_t i = 0; i < sizeof near / sizeof *near; i++) {
    [v setFrameSize:NSMakeSize(1728, near[i].h)];
    xnWindowSetMaxDrawableSize(&w, 4000, 4000);
    assert([l.contentsGravity isEqualToString:near[i].fills ? kCAGravityResize : kCAGravityResizeAspect]);
    assert(NSEqualRects(xnPictureRect(v.bounds), v.bounds) == near[i].fills);
  }
  assert(NSEqualRects(xnPictureRect(NSMakeRect(0, 0, 2000, 900)), NSMakeRect(200, 0, 1600, 900)));
  assert(NSEqualRects(xnPictureRect(NSMakeRect(0, 0, 1728, 1117)), NSMakeRect(0, 73, 1728, 972)));   // 72.5
  assert(NSEqualRects(xnPictureRect(NSMakeRect(0, 0, 1920, 1080)), NSMakeRect(0, 0, 1920, 1080)));
}

static void testPicture(void) {
  char t[48];
  xnPictureTag(t, sizeof t, XN_RAN_FSR4, true, XN_FG_OFF, false); assert(!*t);
  xnPictureTag(t, sizeof t, XN_RAN_NONE, true, XN_FG_OFF, true); assert(!*t);
  xnPictureTag(t, sizeof t, XN_RAN_FSR4, true, XN_FG_OFF, true); assert(!strcmp(t, "FSR 4"));
  xnPictureTag(t, sizeof t, XN_RAN_APPLE, true, XN_FG_OFF, false); assert(!strcmp(t, "Apple"));
  xnPictureTag(t, sizeof t, XN_RAN_APPLE, false, XN_FG_OFF, false); assert(!*t);
  xnPictureTag(t, sizeof t, XN_RAN_FSR4, true, XN_FG_RUNS, false); assert(!strcmp(t, "FSR 4 · FG"));
  xnPictureTag(t, sizeof t, XN_RAN_APPLE, true, XN_FG_PAUSED, false); assert(!strcmp(t, "Apple · FG paused"));
  xnPictureTag(t, sizeof t, XN_RAN_NONE, true, XN_FG_PAUSED, false); assert(!strcmp(t, "FG paused"));
  assert(!strcmp(xnFgNote(true, XN_FG_RUNS, XN_FG_KIND_ANR), "Apple's runs"));   // while ANR's network loads
  g_xn_frame_gen_ran = XN_FG_KIND_REDSTONE; assert(!strcmp(xnFgNote(true, XN_FG_RUNS, XN_FG_KIND_LITE), "changing") && !strcmp(xnFgNote(true, XN_FG_RUNS, XN_FG_KIND_REDSTONE), "running"));
  g_xn_frame_gen_ran = XN_FG_KIND_LITE; assert(!strcmp(xnFgNote(true, XN_FG_RUNS, XN_FG_KIND_LITE), "running") && !strcmp(xnFgKindName(XN_FG_KIND_LITE), "Redstone Lite"));
  g_xn_frame_gen_ran = XN_FG_KIND_ANR; xnPictureTag(t, sizeof t, XN_RAN_FSR4, true, XN_FG_RUNS, false); assert(!strcmp(t, "FSR 4 · ANR") && !strcmp(xnFgNote(true, XN_FG_RUNS, XN_FG_KIND_ANR), "running")); g_xn_frame_gen_ran = XN_FG_KIND_APPLE; xnPictureTag(t, sizeof t, XN_RAN_APPLE, true, XN_FG_RUNS, true); assert(!strcmp(t, "Apple · Apple FG")); g_xn_frame_gen_ran = 0;
  xnPictureTag(t, sizeof t, XN_RAN_ARM, true, XN_FG_RUNS, false); assert(!strcmp(t, "Arm · FG") && !strcmp(xnUpscalerNote(true, XN_UP_ARM, XN_RAN_ARM), "running"));
  xnPictureTag(t, sizeof t, XN_RAN_FSR4_MAX, true, XN_FG_OFF, false); assert(!strcmp(t, "FSR 4 max"));
  assert(!strcmp(xnUpscalerNote(true, XN_UP_FSR4_BIG, XN_RAN_FSR4_BIG), "running") && !strcmp(xnUpscalerNote(true, XN_UP_FSR4_BIG, XN_RAN_FSR4), "FSR 4 runs") && !strcmp(xnUpscalerNote(true, XN_UP_FSR4, XN_RAN_FSR4_BIG), "changing"));
  assert(!strcmp(xnUpscalerNote(true, XN_UP_FSR4, XN_RAN_APPLE), "Apple's runs") && !strcmp(xnUpscalerNote(true, XN_UP_APPLE, XN_RAN_APPLE), "running"));
  assert(!strcmp(xnUpscalerNote(false, XN_UP_FSR4, XN_RAN_APPLE), "not in this game") && !strcmp(xnFgNote(false, XN_FG_OFF, 0), "not in this game"));
  // Names are for the panel: the pill is the same with and without them.
  XnHud *h = [[XnHud alloc] initWithFrame:NSZeroRect];
  const NSRect a = xnHudLookFrame(h, NSMakeSize(1920, 1080));
  [h tag:@"" state:@"FSR 4"]; assert(!h->tag);
  [h tag:@"Apple · FG paused" state:@"Apple · FG paused"];
  assert(h->tag && NSEqualRects(a, xnHudLookFrame(h, NSMakeSize(1920, 1080))));
}

// Frame generation in the overlay: the game's own FPS stays where it is, and only it has a colour; what reaches the screen is to the left of it.
static NSColor *ownColor(XnHud *h, unsigned fps, unsigned real, BOOL fg, NSRect part) {   // the strongest yellow in a part of the overlay, or nil
  [h made:fg];
  [h update:(XnHudReading){.fps = fps, .real = real, .ms = 1000.0 / real, .frame = 48210} frameGen:fg];
  NSBitmapImageRep *rep = [h bitmapImageRepForCachingDisplayInRect:h.bounds];
  [h cacheDisplayInRect:h.bounds toBitmapImageRep:rep];
  const CGFloat k = rep.pixelsWide / NSWidth(h.bounds);
  for (NSInteger y = 0; y < rep.pixelsHigh; y++)
    for (NSInteger x = (NSInteger)(NSMinX(part) * k); x < (NSInteger)(NSMaxX(part) * k); x++) {
      NSColor *c = [[rep colorAtX:x y:y] colorUsingColorSpace:NSColorSpace.sRGBColorSpace];
      if (c.alphaComponent > 0.95 && c.redComponent > 0.9 && c.blueComponent < 0.6) return c;
    }
  return nil;
}
static void testShown(void) {
  const struct { NSString *name; BOOL on, made; unsigned fps, real; double ms; NSString *state; } k[] = {
    {@"off", NO, NO, 38, 38, 26.3, @"FSR 4"}, {@"off-slow", NO, NO, 21, 21, 48.5, @"FSR 4"}, {@"on", YES, YES, 60, 30, 33.3, @"FSR 4 · Redstone"}, {@"on-25", YES, YES, 50, 25, 40, @"FSR 4 · Redstone"},
    {@"on-slow", YES, YES, 42, 21, 48.5, @"FSR 4 · Apple FG"}, {@"three", YES, YES, 118, 59, 16.9, @"FSR 4 · Redstone"}, {@"paused", YES, NO, 31, 31, 32.3, @"FSR 4 · Redstone paused"},
    {@"none", YES, NO, 0, 0, 0, @"FSR 4 · Redstone paused"}};
  const char *behind[2] = {getenv("XN_HUD_DAY"), getenv("XN_HUD_NIGHT")};
  for (int night = 0; night < 2; night++) {
    NSView *v = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 1920, 1080)];
    v.wantsLayer = YES;
    v.layer.backgroundColor = [NSColor colorWithRed:0.35 green:0.42 blue:0.5 alpha:1].CGColor;
    if (behind[night]) {
      NSImageView *iv = [[NSImageView alloc] initWithFrame:v.bounds];
      iv.image = [[NSImage alloc] initWithContentsOfFile:@(behind[night])];
      iv.imageScaling = NSImageScaleAxesIndependently;
      [v addSubview:iv];
    }
    XnHud *h = [[XnHud alloc] initWithFrame:NSZeroRect];
    [v addSubview:h];
    CGFloat top = 0, right = 0;
    NSData *first = nil;
    for (int m = 0; m < 3; m++) {
      h.mode = m == 2 ? XN_HUD_DETAILED : m ? XN_HUD_MEDIUM : XN_HUD_MINIMAL;
      fill(h, 1);
      for (size_t i = 0; i < sizeof k / sizeof *k; i++) {
        [h made:k[i].made];
        [h tag:k[i].on ? k[i].state : @"" state:k[i].state];
        [h update:(XnHudReading){.fps = k[i].fps, .real = k[i].real, .ms = k[i].ms, .frame = 48210} frameGen:k[i].on];
        if (!right) { right = NSMaxX(h.frame); top = NSMaxY(h.frame); }
        assert(NSMaxX(h.frame) == right && NSMaxY(h.frame) == top && NSContainsRect(v.bounds, h.frame) && xnLookShown(h) == k[i].made);
        if (m == 2) assert(NSHeight(h.frame) == XN_LOOK_H + (k[i].on ? XN_LOOK_LINE : 0) && NSWidth(h.frame) == XN_LOOK_W);
        shot(v, [NSString stringWithFormat:@"shown-%@-%@-%@.png", m == 2 ? @"panel" : m ? @"medium" : @"pill", night ? @"night" : @"day", k[i].name]);
        if (!i) first = pixels(h);
      }
      [h made:NO]; [h tag:@"" state:k[0].state];
      [h update:(XnHudReading){.fps = 38, .real = 38, .ms = 26.3, .frame = 48210} frameGen:NO];
      assert([first isEqual:pixels(h)]);
    }
    h.mode = XN_HUD_MINIMAL;
    for (int fg = 0; fg < 2; fg++) {
      (void)ownColor(h, 50, 25, fg, NSZeroRect);
      const CGFloat w = NSWidth(h.bounds), own = w - XN_LOOK_PAD - xnLookOwn(25);
      const NSRect mine = NSMakeRect(own, 0, w - own, 38), made = NSMakeRect(0, 0, own, 38);
      assert(ownColor(h, 24 << fg, 24, fg, mine) && !ownColor(h, 25 << fg, 25, fg, mine) && !ownColor(h, 24 << fg, 24, fg, made));   // yellow from 24 down, and never the made one
    }
  }
}

int main(void) {
  @autoreleasepool {
    testHud();
    testPicture();
    testShape();
    testShown();
    if (getenv("XN_HUD_SHOTS_ONLY")) return 0;
    XnDisplayClock *phase = [XnDisplayClock new];
    uint64_t prev = 1000000000ull;
    for (int i = 0; i < 80; ++i) {
      xnWindowPhase(phase, 120, YES, prev + 33333333, prev);
      xnWindowPhase(phase, 120, NO, prev + 50000000, prev + 33333333);
      prev += 50000000;
    }
    // Gentle clamp ceiling: min(10ms, 0.5 * target_half=12.5ms) = 10ms.
    assert(phase->correction_ns == 10000000ll);
    xnWindowPhase(phase, 120, YES, prev + 100000000, prev);
    assert(!phase->correction_ns);
    xnWindowPhase(phase, 120, YES, prev + 33333333, prev);
    xnWindowPhase(phase, 120, NO, prev + 50000000, prev + 33333333);
    assert(phase->correction_ns == 1000000ll); // ±1ms step limit on first pair
    uint64_t ema = 0;
    assert(xnFgBaseDuration(&ema, 1, 0) == .004);
    ema = 0;
    assert(xnFgBaseDuration(&ema, 200000000, 120) == .045);
    for (int hz = 60; hz <= 120; hz += 60) {
      for (int ticks = 1; ticks <= hz / 25; ++ticks) {
        for (int delta = -1; delta <= 1; delta++) {
          ema = 0;
          uint64_t dt = (uint64_t)(2e9 * ticks / hz) + delta * 200000;
          double delay = xnFgBaseDuration(&ema, dt, hz);
          assert(delay >= .004 && ceil(delay * hz) == ticks);
        }
      }
    }
    ema = 0;
    assert(xnFgBaseDuration(&ema, 1, 120) >= .004);
    ema = 0;
    assert(fabs(xnFgBaseDuration(&ema, 50200000, 120) - .023) < 1e-8);
    TestDisplay *display = [TestDisplay new];
    _Atomic int releases = 0;
    XnWindow win = {0};
    g_xn_frame_gen = 1; win.frame_gen = YES;
    win.display_hz = 120;
    win.display_q = dispatch_queue_create("test.display", DISPATCH_QUEUE_SERIAL);
    win.inflight_grp = dispatch_group_create();
    win.layer = (id)display;
    win.cmdq = (id)display;
    win.clock = [XnDisplayClock new];
    win.last_fps_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    void *tex = (__bridge void *)display;
    xnWindowPresentPairSink(&win, tex, tex, 1, 40000000, released, &releases);
    dispatch_sync(win.display_q, ^{});
    win.fg_queue.end_ns = 0;   // the two pairs arrive at the same moment: by the rule that catches up the second would be shortened (testCatchUp)
    xnWindowPresentPairSink(&win, tex, tex, 2, 56000000, released, &releases);
    dispatch_sync(win.display_q, ^{});
    assert(display->commits == 4 && releases == 0 && !win.display_inflight && win.replaced_frames == 0);
    // First pair has no prior real frame -> interp duration is 0; second pair paces interp to floor(half_ema*120)=2 ticks.
    assert(!display->durations[0] && ceil(display->durations[2] * 120) == 2);
    assert(ceil(display->durations[1] * 120) == 2 && ceil(display->durations[3] * 120) == 3);
    assert(win.clock->displayed_frames == 0);
    for (unsigned i = 0; i < 4; i++) {
      display->shown = 1 + i * .020;
      display->presented[i]((id)display);
    }
    assert(win.clock->displayed_frames == 4 && win.clock->last_cadence_ns == 20000000);
    display->done[1]((id)display);
    display->done[2]((id)display);
    assert(releases == 0);
    display->done[0]((id)display);
    display->done[3]((id)display);
    assert(!dispatch_group_wait(win.inflight_grp, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)));
    assert(releases == 2);

    // Losing the second drawable must not recycle the interpolation source early.
    display->fail_at = 6;
    xnWindowPresentPairSink(&win, tex, tex, 3, 44000000, released, &releases);
    dispatch_sync(win.display_q, ^{});
    assert(display->commits == 5 && releases == 2);
    display->done[4]((id)display);
    assert(!dispatch_group_wait(win.inflight_grp, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)));
    assert(releases == 3);

    // Without frame generation one real frame may wait in the mailbox. A newer frame replaces only the waiting one, never the one being read.
    g_xn_frame_gen = 0; win.frame_gen = NO;
    win.mb_lock = [NSLock new];
    xnWindowPresentSink(&win, tex, 4, released, &releases);
    dispatch_sync(win.display_q, ^{});
    assert(display->commits == 6 && win.display_inflight);
    xnWindowPresentSink(&win, tex, 5, released, &releases);
    xnWindowPresentSink(&win, tex, 6, released, &releases);
    assert(win.replaced_frames == 1 && releases == 4 && win.mb_frame_no == 6);
    display->done[5]((id)display);
    dispatch_sync(win.display_q, ^{});
    assert(display->commits == 7 && releases == 5 && !display->durations[6]);
    display->done[6]((id)display);
    assert(!win.display_inflight && releases == 6);
    // If the first drawable is lost, the real image is still presented, without the paired delay. It is released exactly once, after that one reader
    // finishes.
    g_xn_frame_gen = 1; win.frame_gen = YES;
    display->fail_at = display->acquired + 1;
    xnWindowPresentPairSink(&win, tex, tex, 7, 44000000, released, &releases);
    dispatch_sync(win.display_q, ^{});
    assert(display->commits == 8 && !display->durations[7] && releases == 6);
    display->done[7]((id)display);
    assert(!dispatch_group_wait(win.inflight_grp, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)));
    assert(releases == 7);
    // SHOW_EVEN 7: the picture stays 33.3 ms only while a 3D scene is drawn, the display's time comes back, and off is off at the next picture.
    g_xn_frame_gen = 0; win.frame_gen = NO;
    for (unsigned i = 0; i < 3; i++) {
      g_xn_show_even = i < 2 ? GFX_SHOW_AT_SUBMIT : 0u; g_scene = i == 1;
      const unsigned c = display->commits;
      xnWindowPresentSink(&win, tex, 20 + i, released, &releases);
      dispatch_sync(win.display_q, ^{});
      assert(display->commits == c + 1 && (display->durations[c] > 0) == (i == 1) && display->sync == (i < 2));
      display->done[c]((id)display);
      if (i == 1) { display->shown = 5; display->presented[c]((id)display); assert(g_seen[0] == 21 && g_seen[1] && g_seen[2] == 5000000000ull); }
    }
    g_xn_show_even = GFX_SHOW_AT_INPUT; g_xn_show_sync = 0; g_scene = 1;
    const unsigned c = display->commits;
    xnWindowPresentSink(&win, tex, 30, released, &releases);
    dispatch_sync(win.display_q, ^{});
    assert(!display->sync && display->durations[c] > 0);
    display->done[c]((id)display);
    assert(!win.display_inflight);
    testSwitching(&win, display, tex);
    atomic_store(&win.clock->drained, 0); atomic_store(&win.clock->held, 0);
    testCatchUp(&win, display, tex);
    puts("test_window_fg: HUD no-jitter, modes, title, keys, pairs, smoothing, timestamps, slot ownership and non-FG mailbox passed");
  }
  return 0;
}
