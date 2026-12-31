// The macOS window: NSWindow + CAMetalLayer, the Metal compositor for two planes, the FPS overlay, the graphics menu's view and keyboard input.

#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <ImageIO/ImageIO.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include "xn_hidden.h"
#include "xnative_window.h"
#include "gfx_show_even.h"
#include "xn_picture.h"
#include "xn_hdr.h"
#include "xnative_gameinput.h"
#include "gfx_front.h"
#include "xn_fg_pace.h"
#include "xn_gfx_menu.h"
#include "xn_hud.h"

#include <fcntl.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static NSString *const kCompositeMSL = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct VOut { float4 pos [[position]]; float2 uv; };\n"
"vertex VOut xn_comp_vs(uint vid [[vertex_id]]) {\n"
"  float2 p[3] = { float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0) };\n"
"  VOut o;\n"
"  o.pos = float4(p[vid], 0.0, 1.0);\n"
"  o.uv = float2((p[vid].x + 1.0) * 0.5, 1.0 - (p[vid].y + 1.0) * 0.5);\n"
"  return o;\n"
"}\n"
"fragment float4 xn_blit_fs(VOut in [[stage_in]],\n"
"                           texture2d<float> t0 [[texture(0)]]) {\n"
"  constexpr sampler s(mag_filter::linear, min_filter::linear, address::clamp_to_edge);\n"
"  return float4(t0.sample(s, in.uv).rgb, 1.0);\n"
"}\n";

// SCREEN_GAMMA (live switch, 0 by default; no menu row): the curve the finished picture is shown with. 0: sRGB, which lifts the dark tones over what
// a television makes of the same numbers. Else gamma in tenths, 22 or 24. Only the layer's label changes, no pixel of ours. Not with HDR.
uint32_t g_xn_screen_gamma = 0u;
static CGColorSpaceRef xnScreenSpace(uint32_t gamma) {
  if (!gamma) return CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
  const CGFloat g = gamma / 10.0, white[3] = {0.9505, 1.0, 1.0890}, black[3] = {0, 0, 0}, gam[3] = {g, g, g};
  const CGFloat to_xyz[9] = {0.4124, 0.2126, 0.0193, 0.3576, 0.7152, 0.1192, 0.1805, 0.0722, 0.9505};   // the primaries of sRGB: colours keep their hue
  return CGColorSpaceCreateCalibratedRGB(white, black, gam, to_xyz);
}
// Where the picture is in the view, in points: what lies over the picture is placed by it, not by the view.
static NSRect xnPictureRect(NSRect view) {
  double w, h;
  xnWindowFitShape(NSWidth(view), NSHeight(view), &w, &h);
  return NSMakeRect(NSMinX(view) + round((NSWidth(view) - w) / 2), NSMinY(view) + round((NSHeight(view) - h) / 2), w, h);
}

// Main-thread overlay. A rolling second smooths the displayed and guest
// counters together, including intervals where rendering stops entirely.
typedef struct { uint64_t ns, displayed, real; } XnHudSample;
typedef struct {
  XnHudSample history[4];
  unsigned next;
  uint64_t idle_since, burst_start;
  uint64_t compiles_seen, compile_until; // "Compiling" stays for a while: a compile can be shorter than the time between two samples
} XnHudState;
typedef struct {
  unsigned fps, real; // 0 = no sample (drawn as "–")
  double ms;          // unrounded guest frame time; 0 = no sample
  uint64_t frame;     // latest real guest frame number (matches play.log f=...)
  uint64_t inflight;
  double progress;
  uint64_t compiling; // real compiles, at least 1 while "Compiling" stays; 0: what is in flight is only loaded from the cache
} XnHudReading;

static XnHudReading xnHudSample(XnHudState *s, uint64_t now, uint64_t displayed, XnOverlayStats stats) {
  XnHudSample old = s->history[s->next];
  if (!old.ns) old = s->history[0];
  s->history[s->next] = (XnHudSample){now, displayed, stats.real_frames};
  s->next = (s->next + 1) % 4;
  XnHudReading r = {.frame = stats.real_frames, .inflight = stats.inflight};
  if (old.ns && now > old.ns && stats.real_frames >= old.real && displayed >= old.displayed) {
    double seconds = (now - old.ns) * 1e-9;
    uint64_t frames = stats.real_frames - old.real;
    r.fps = (unsigned)lround((displayed - old.displayed) / seconds);
    r.real = (unsigned)lround(frames / seconds);
    if (frames) r.ms = seconds * 1000 / frames;
  }
  if (stats.compiling || stats.compiles_begun > s->compiles_seen) s->compile_until = now + 1500000000ull;
  s->compiles_seen = stats.compiles_begun;
  if (now < s->compile_until) r.compiling = stats.compiling ? stats.compiling : 1;
  if (stats.inflight) {
    s->idle_since = 0;
    uint64_t done = stats.completed >= s->burst_start ? stats.completed - s->burst_start : 0;
    r.progress = (double)done / (done + stats.inflight);
  } else {
    if (!s->idle_since) s->idle_since = now;
    if (now - s->idle_since >= 1500000000ull) s->burst_start = stats.completed;
  }
  return r;
}

// Display clamps: three-digit counters, one-decimal milliseconds.
static unsigned xnHudClampCount(unsigned v) { return v > 999u ? 999u : v; }
static unsigned xnHudMs10(double ms) {
  if (!(ms > 0)) return 0;
  double t = floor(ms * 10 + 0.5);
  return t > 9999 ? 9999u : t < 1 ? 1u : (unsigned)t;
}

static unsigned xnHudAccent(unsigned real_fps) {
  return real_fps >= 30 ? 0x34d399 : real_fps >= 20 ? 0xfbbf24 : 0xf87171;
}

static NSColor *xnHudColor(unsigned rgb) {
  return [NSColor colorWithSRGBRed:(rgb >> 16) / 255.0 green:((rgb >> 8) & 255) / 255.0
                             blue:(rgb & 255) / 255.0 alpha:1];
}

static NSFont *xnHudFont(CGFloat size, NSFontWeight weight) {
  NSFont *f = [NSFont monospacedDigitSystemFontOfSize:size weight:weight];
  NSFontDescriptor *d = [f.fontDescriptor fontDescriptorByAddingAttributes:@{
    NSFontFeatureSettingsAttribute:@[@{NSFontFeatureTypeIdentifierKey:@(kNumberSpacingType),
                                       NSFontFeatureSelectorIdentifierKey:@(kMonospacedNumbersSelector)}]}];
  return [NSFont fontWithDescriptor:d size:size] ?: f;
}

static CGFloat xnHudMeasure(NSString *s, NSFont *f) {
  return ceil([s sizeWithAttributes:@{NSFontAttributeName:f}].width);
}

static void xnHudDrawRight(NSString *s, NSRect r, NSFont *f, NSColor *c) {
  NSMutableParagraphStyle *ps = [NSMutableParagraphStyle new];
  ps.alignment = NSTextAlignmentRight;
  ps.lineBreakMode = NSLineBreakByClipping;
  [s drawInRect:r withAttributes:@{NSFontAttributeName:f, NSForegroundColorAttributeName:c, NSParagraphStyleAttributeName:ps}];
}

// "Report saved", for a few seconds at the bottom right: only after key B, and only while the panel, which has a line for it, is closed.
@interface XnHudNotice : NSTextField
- (void)say:(NSString *)what;
- (void)place;
@end
@implementation XnHudNotice { uint64_t _said; }
- (NSView *)hitTest:(NSPoint)point { (void)point; return nil; }
- (BOOL)acceptsFirstResponder { return NO; }
- (void)place {
  if (!self.superview) return;
  const NSRect p = xnPictureRect(self.superview.bounds);
  [self setFrameOrigin:NSMakePoint(NSMaxX(p) - NSWidth(self.frame) - 12, NSMinY(p) + 12)];
}
- (void)resizeWithOldSuperviewSize:(NSSize)old { (void)old; [self place]; }
- (void)say:(NSString *)what {
  if (!self.superview) return;
  self.stringValue = what;
  self.editable = self.selectable = self.bezeled = NO;
  self.drawsBackground = YES;
  self.backgroundColor = [NSColor colorWithWhite:0.05 alpha:0.84];
  self.textColor = NSColor.whiteColor;
  self.font = [NSFont systemFontOfSize:13];
  [self sizeToFit];
  [self place];
  self.alphaValue = 1;
  self.hidden = NO;
  const uint64_t mine = ++_said;
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{ if (mine != self->_said) return;
    [NSAnimationContext runAnimationGroup:^(NSAnimationContext *c) { c.duration = 0.4; self.animator.alphaValue = 0; } completionHandler:^{ if (mine == self->_said) self.hidden = YES; }];
  });
}
@end

static XnHudCost g_hud_cost;   // main thread

// The overlay: ONE element whose size depends on the mode and on frame generation only. This class holds the mode and the numbers; where it stands and how it looks
// is xn_hud_look.inc, and what it says is xn_hud.h. Another design is another look file with the same two functions.
@interface XnHud : NSView {
@public
  XnHudPanel panel;                   // debug mode, filled before update:
  XnHudReading now;
  BOOL fg, made;                      // frame generation is on; its pictures really reach the screen (XN_FG_RUNS)
  NSString *said;                     // "Report saved", for five seconds
  NSString *tag, *state;              // xnPictureTag, not in the pill: what is not as usual, nil for nothing; the whole of it
}
@property(nonatomic) int mode;        // XN_HUD_OFF hides it
- (void)update:(XnHudReading)r frameGen:(BOOL)on;
- (void)place;
- (void)cycleMode;
- (void)say:(NSString *)what;
- (void)tag:(NSString *)t state:(NSString *)s;
- (void)made:(BOOL)on;
@end
static NSRect xnHudLookFrame(const XnHud *h, NSSize view);   // in the picture (xnPictureRect), whose origin is at the lower left
static void xnHudLookDraw(const XnHud *h, NSSize size);      // flipped: 0, 0 is the upper left
@implementation XnHud { uint64_t _said_n; }
- (BOOL)isFlipped { return YES; }
- (NSView *)hitTest:(NSPoint)point { (void)point; return nil; }
- (BOOL)acceptsFirstResponder { return NO; }
- (instancetype)initWithFrame:(NSRect)frame {
  if (!(self = [super initWithFrame:frame])) return nil;
  self.clipsToBounds = YES;
  _mode = XN_HUD_MINIMAL;
  return self;
}
- (void)place {
  if (!self.superview) return;
  const NSRect p = xnPictureRect(self.superview.bounds), f = NSOffsetRect(xnHudLookFrame(self, p.size), NSMinX(p), NSMinY(p));
  if (!NSEqualRects(self.frame, f)) { self.frame = f; self.needsDisplay = YES; }
}
- (void)viewDidMoveToSuperview { [super viewDidMoveToSuperview]; [self place]; }
- (void)resizeWithOldSuperviewSize:(NSSize)old { (void)old; [self place]; }
- (void)setMode:(int)mode {
  if (mode != XN_HUD_OFF && mode != XN_HUD_MEDIUM && mode != XN_HUD_DETAILED) mode = XN_HUD_MINIMAL;
  _mode = mode;
  self.hidden = mode == XN_HUD_OFF;
  if (mode != XN_HUD_OFF) [self place];
  self.needsDisplay = YES;
}
- (void)cycleMode { self.mode = _mode == XN_HUD_OFF ? XN_HUD_MINIMAL : _mode == XN_HUD_MINIMAL ? XN_HUD_MEDIUM : _mode == XN_HUD_MEDIUM ? XN_HUD_DETAILED : XN_HUD_OFF; }
- (void)say:(NSString *)what {
  said = what;
  self.needsDisplay = YES;
  const uint64_t mine = ++_said_n;
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{ if (mine == self->_said_n) { self->said = nil; self.needsDisplay = YES; } });
}
- (void)tag:(NSString *)t state:(NSString *)s {
  if (!t.length) t = nil;
  if ((t == tag || [t isEqualToString:tag]) && [s isEqualToString:state]) return;
  tag = t; state = s;
  [self place];   // the details are as wide as the names
  self.needsDisplay = YES;
}
- (void)made:(BOOL)on {
  if (made == on) return;
  made = on;
  [self place];
  self.needsDisplay = YES;
}
- (void)update:(XnHudReading)r frameGen:(BOOL)on {
  const BOOL same = r.fps == now.fps && r.real == now.real && fg == on;
  fg = on;
  [self place];
  now = r;
  if (!same || _mode != XN_HUD_MINIMAL) self.needsDisplay = YES;
}
- (void)drawRect:(NSRect)dirty {
  (void)dirty;
  const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  xnHudLookDraw(self, self.bounds.size);
  g_hud_cost.draw_ns += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0;
  g_hud_cost.draws++;
}
@end
#include "xn_hud_look.inc"

// The in-game graphics menu. It only draws: keys and pad arrive as buttons of the game's pad (xnative_gfxmenu.inc). Redrawn when something changed.
enum { XN_MENU_W = 520, XN_MENU_ROW = 22, XN_MENU_HEAD = 28, XN_MENU_TOP = 54, XN_MENU_FOOT = 78, XN_MENU_MARGIN = 16 };
@interface XnMenuView : NSView {
@public
  XnGm gm;
  unsigned fps, ms10;
  BOOL kept;
  XnFgState fg;       // for the notes beside the two rows of "Picture"
  uint32_t ran;
}
@end
@implementation XnMenuView
- (BOOL)isFlipped { return YES; }
- (NSView *)hitTest:(NSPoint)point { (void)point; return nil; }
- (BOOL)acceptsFirstResponder { return NO; }
- (CGFloat)fullHeight {
  CGFloat h = XN_MENU_TOP + XN_MENU_FOOT + (xnGmHas(&gm, 0) ? XN_MENU_ROW : 0);
  for (int i = 0, group = -1; i < XN_GM_N; i++) {
    if (!xnGmHas(&gm, i + 1)) continue;
    h += XN_MENU_ROW + (kXnGm[i].group != (XnGmGroup)group ? XN_MENU_HEAD : 0);
    group = kXnGm[i].group;
  }
  return h;
}
- (void)place {   // upper left of the picture; smaller when it is low
  const NSRect sb = xnPictureRect(self.superview.bounds);
  const CGFloat full = [self fullHeight], k = MIN(1.0, MAX(0.3, (NSHeight(sb) - 2 * XN_MENU_MARGIN) / full));
  const NSRect f = NSMakeRect(NSMinX(sb) + XN_MENU_MARGIN, NSMaxY(sb) - XN_MENU_MARGIN - full * k, XN_MENU_W * k, full * k);
  if (!NSEqualRects(self.frame, f)) { self.frame = f; self.needsDisplay = YES; }
}
- (void)row:(int)i y:(CGFloat)y {
  const BOOL sel = gm.sel == i;
  if (sel) {
    [[NSColor colorWithWhite:1 alpha:0.16] setFill];
    [[NSBezierPath bezierPathWithRoundedRect:NSMakeRect(10, y, XN_MENU_W - 20, XN_MENU_ROW) xRadius:5 yRadius:5] fill];
  }
  NSFont *f = [NSFont systemFontOfSize:13 weight:sel || !i ? NSFontWeightSemibold : NSFontWeightRegular];
  NSString *name, *value, *note = nil;
  BOOL less = NO, lo = YES, hi = YES, rests = NO;
  if (!i) {
    name = @"Profile";
    value = @(xnGmNamed(&gm));
  } else {
    const XnGmOption *o = &kXnGm[i - 1];
    const int shown = xnGmShown(&gm, i - 1), top = xnGmTop(&gm, i - 1), c = shown > top ? top : shown;
    name = @(o->label);
    value = @(o->c[c].text);
    less = c != o->x;
    lo = c > 0;
    hi = c < o->n - 1;
    if (gm.want[i - 1] >= 0 && xnGmUse(&gm, i - 1) != gm.want[i - 1]) note = [NSString stringWithFormat:@"now %s", o->c[xnGmUse(&gm, i - 1)].text];
    if (o->kind == XN_GM_AUTO && xnGmAutoOn(&gm)) note = !xnGmAuto(&gm) ? @"nothing to lower" : gm.level ? @"lowered now" : @"full quality now";
    if (!strcmp(o->key, "upscaler")) note = @(xnUpscalerNote(g_xn_upscaler_can, (uint32_t)o->c[c].v, ran));
    if (!strcmp(o->key, "frame_generation")) note = gm.few && !g_xn_frame_gen_can ? @"only on Series X" : @(xnFgNote(g_xn_frame_gen_can, fg, (uint32_t)o->c[c].v));   // xnative_run.m sets it up for that console only
    if (!strcmp(o->key, "kid_sound") && !strcmp(kXnGm[i - 2].key, "kid_mode") && !xnGmShown(&gm, i - 2)) note = @"with Kid Mode on";
    if (o->when == XN_GM_START) note = xnGmWaits(&gm, i - 1) ? @"after a restart" : @"needs a restart";
    if (o->when == XN_GM_PAUSE) note = xnGmWaits(&gm, i - 1) ? @"when you close this" : @"short pause";
    if ((rests = xnGmRests(i - 1, fg != XN_FG_OFF))) note = @"not with frame generation";
    if (gm.fast && xnGmField(o) && c == top && o->n - 1 > top) note = @"start switch";
  }
  NSColor *plain = [NSColor colorWithWhite:1 alpha:rests ? 0.4 : 0.92];
  [name drawAtPoint:NSMakePoint(22, y + 2) withAttributes:@{NSFontAttributeName:f, NSForegroundColorAttributeName:plain}];
  if (note) {
    const BOOL waits = xnGmWaits(&gm, i - 1);
    [note drawAtPoint:NSMakePoint(196, y + 4) withAttributes:@{NSFontAttributeName:[NSFont systemFontOfSize:11], NSForegroundColorAttributeName:waits ? xnHudColor(0xfbbf24) : [NSColor colorWithWhite:1 alpha:0.5]}];
  }
  NSMutableParagraphStyle *mid = [NSMutableParagraphStyle new];
  mid.alignment = NSTextAlignmentCenter;
  const CGFloat w = i ? 176 : 276, x = XN_MENU_W - 20 - w;   // "Custom, from Automatic: 30 FPS" is long
  [value drawInRect:NSMakeRect(x + 16, y + 2, w - 32, XN_MENU_ROW) withAttributes:@{NSFontAttributeName:f, NSForegroundColorAttributeName:less && !rests ? xnHudColor(0x7dd3fc) : plain, NSParagraphStyleAttributeName:mid}];
  if (sel) {
    if (lo) [@"\u25C2" drawAtPoint:NSMakePoint(x, y + 2) withAttributes:@{NSFontAttributeName:f, NSForegroundColorAttributeName:plain}];
    if (hi) [@"\u25B8" drawAtPoint:NSMakePoint(x + w - 12, y + 2) withAttributes:@{NSFontAttributeName:f, NSForegroundColorAttributeName:plain}];
  }
}
- (void)drawRect:(NSRect)dirty {
  (void)dirty;
  const CGFloat k = NSWidth(self.bounds) / XN_MENU_W, full = [self fullHeight];
  NSAffineTransform *tr = [NSAffineTransform transform];
  [tr scaleBy:k];
  [tr concat];
  [[NSColor colorWithWhite:0.05 alpha:0.84] setFill];
  [[NSBezierPath bezierPathWithRoundedRect:NSMakeRect(0, 0, XN_MENU_W, full) xRadius:12 yRadius:12] fill];
  [@"Settings" drawAtPoint:NSMakePoint(20, 14) withAttributes:@{NSFontAttributeName:[NSFont systemFontOfSize:19 weight:NSFontWeightBold], NSForegroundColorAttributeName:NSColor.whiteColor}];
  if (ms10) xnHudDrawRight([NSString stringWithFormat:@"%u FPS   %u.%u ms", fps, ms10 / 10, ms10 % 10], NSMakeRect(XN_MENU_W - 220, 18, 200, 20), xnHudFont(14, NSFontWeightSemibold), xnHudColor(xnHudAccent(fps)));
  CGFloat y = XN_MENU_TOP;
  if (xnGmHas(&gm, 0)) { [self row:0 y:y]; y += XN_MENU_ROW; }
  for (int i = 0, group = -1; i < XN_GM_N; i++) {
    if (!xnGmHas(&gm, i + 1)) continue;
    if (kXnGm[i].group != (XnGmGroup)group) {
      group = kXnGm[i].group;
      [[@(xnGmGroupName(kXnGm[i].group)) uppercaseString] drawAtPoint:NSMakePoint(22, y + 11) withAttributes:@{NSFontAttributeName:[NSFont systemFontOfSize:10.5 weight:NSFontWeightSemibold], NSForegroundColorAttributeName:[NSColor colorWithWhite:1 alpha:0.5]}];
      y += XN_MENU_HEAD;
    }
    [self row:i + 1 y:y];
    y += XN_MENU_ROW;
  }
  const int starts = xnGmWaiting(&gm, XN_GM_START), pauses = xnGmWaiting(&gm, XN_GM_PAUSE), waits = starts + pauses;
  const int home = xnGmHome(&gm);
  NSString *about = gm.sel ? @(kXnGm[gm.sel - 1].about)
                    : home == XN_GM_P_S ? @"The game's Series S graphics settings at the same picture size: softer shadows, less detail, faster. In heavy scenes more goes down by itself."
                    : home == XN_GM_P_X ? @"Every setting as on Series X, however slow the scene."
                    : home == XN_GM_P_NEAR ? @"Full quality but for a few things nobody notices while playing: so far the shadows of lamps at night. Every distance stays." : @"The full picture where there is room; settings go down by themselves in heavy scenes.";
  [about drawInRect:NSMakeRect(22, y + 10, XN_MENU_W - 44, 34) withAttributes:@{NSFontAttributeName:[NSFont systemFontOfSize:12], NSForegroundColorAttributeName:[NSColor colorWithWhite:1 alpha:0.8]}];
  NSString *foot = gm.ask ? [NSString stringWithFormat:@"This replaces your own set (%s). Press again to do it.", xnGmOwnName(&gm)] : pauses ? @"Closing the menu stops the picture for a second or two, then the marked settings change."
                   : starts ? [NSString stringWithFormat:@"%d setting%s from the next start of the game.", starts, starts == 1 ? " changes" : "s change"] : kept ? gm.few ? @"Up and down choose, left and right change, B closes." : @"Up and down choose, left and right change, X goes back to full, B closes." : @"Choices are not kept after the game ends.";
  [foot drawAtPoint:NSMakePoint(22, y + 50) withAttributes:@{NSFontAttributeName:[NSFont systemFontOfSize:11], NSForegroundColorAttributeName:waits || gm.ask ? xnHudColor(0xfbbf24) : [NSColor colorWithWhite:1 alpha:0.5]}];
}
@end

static BOOL xnHudKey(unsigned short code) { return code == 99 || code == 50; }

@interface XnMetalView : NSView {
@public
  XnLiveInput *input;
  _Atomic int *stopping;
  BOOL keys[256];
  XnHud *hud;
  XnHudNotice *notice;
  XnWindow *win;
  XnMenuView *menu;        // nil: no menu
  const XnMenuSource *menu_src;
  void *menu_ctx;
}
@property (nonatomic, strong) CAMetalLayer *metalLayer;
- (void)syncInputState;
- (void)releaseKeys;
@end

@implementation XnMetalView

- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)wantsUpdateLayer { return YES; }
+ (Class)layerClass { return [CAMetalLayer class]; }

- (CALayer *)makeBackingLayer {
  CAMetalLayer *l = [CAMetalLayer layer];
  self.metalLayer = l;
  return l;
}

- (void)syncInputState {
  if (!input) return;
  uint32_t btns = 0;
  // macOS virtual keycodes (Carbon HIToolbox)
  if (keys[36] || keys[49] || keys[6])  btns |= GameInputGamepadA;             // Return / Space / Z
  if (keys[51] || keys[53] || keys[8])  btns |= GameInputGamepadB;             // Delete / Esc / C
  if (keys[7])                          btns |= GameInputGamepadX;             // X
  if (keys[16])                         btns |= GameInputGamepadY;             // Y
  if (keys[126])                        btns |= GameInputGamepadDPadUp;        // Up Arrow
  if (keys[125])                        btns |= GameInputGamepadDPadDown;      // Down Arrow
  if (keys[123])                        btns |= GameInputGamepadDPadLeft;      // Left Arrow
  if (keys[124])                        btns |= GameInputGamepadDPadRight;     // Right Arrow
  if (keys[12])                         btns |= GameInputGamepadLeftShoulder;  // Q
  if (keys[14])                         btns |= GameInputGamepadRightShoulder; // E
  if (keys[48])                         btns |= GameInputGamepadView;          // Tab
  if (keys[46] || keys[35])             btns |= GameInputGamepadMenu;          // M / P
  if (keys[3])                          btns |= GameInputGamepadLeftThumbstick;  // F
  if (keys[4])                          btns |= GameInputGamepadRightThumbstick; // H

  float lx = (keys[2] ? 1.0f : 0.0f) - (keys[0] ? 1.0f : 0.0f);   // D - A
  float ly = (keys[13] ? 1.0f : 0.0f) - (keys[1] ? 1.0f : 0.0f);  // W - S
  float rx = (keys[37] ? 1.0f : 0.0f) - (keys[38] ? 1.0f : 0.0f); // L - J
  float ry = (keys[34] ? 1.0f : 0.0f) - (keys[40] ? 1.0f : 0.0f); // I - K
  float lt = keys[56] ? 1.0f : 0.0f;                              // Left Shift
  float rt = keys[15] ? 1.0f : 0.0f;                              // R

  const uint32_t went = btns & ~atomic_load_explicit(&input->buttons, memory_order_relaxed);
  if (went) xnTapDown(&input->taps, went, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
  atomic_store_explicit(&input->buttons, btns, memory_order_relaxed);
  atomic_store_explicit(&input->left_x, lx, memory_order_relaxed);
  atomic_store_explicit(&input->left_y, ly, memory_order_relaxed);
  atomic_store_explicit(&input->right_x, rx, memory_order_relaxed);
  atomic_store_explicit(&input->right_y, ry, memory_order_relaxed);
  atomic_store_explicit(&input->left_trigger, lt, memory_order_relaxed);
  atomic_store_explicit(&input->right_trigger, rt, memory_order_relaxed);
}

- (void)keyDown:(NSEvent *)event {
  if (event.modifierFlags & NSEventModifierFlagCommand) {   // Cmd+W, a screenshot: meant for the Mac, not for the game or its overlay
    // There is no menu bar that would take Cmd+Q: it ends the game as the window's close button does. Not Cmd+W: W is forward, a slip would end the game.
    if (!event.isARepeat && [event.charactersIgnoringModifiers.lowercaseString isEqualToString:@"q"]) [self.window close];
    return;
  }
  unsigned short kc = event.keyCode;
  if (xnHudKey(kc)) {
    if (!event.isARepeat) {
      [hud cycleMode];
      if (menu_src && menu_src->counter) menu_src->counter(menu_ctx, hud.mode);
    }
    return;
  }
  if (kc == 11 && win) {   // B: a report; the game's pad has no key there
    if (!event.isARepeat) xnWindowReport(win);
    return;
  }
  if (kc == 5 && menu) {   // G; the game's pad has no key there
    if (!event.isARepeat) menu_src->key(menu_ctx);
    return;
  }
  if (kc < 256) {
    keys[kc] = YES;
    [self syncInputState];
  }
}

- (void)keyUp:(NSEvent *)event {
  unsigned short kc = event.keyCode;
  if (xnHudKey(kc)) return;
  if (kc < 256) {
    keys[kc] = NO;
    [self syncInputState];
  }
}

- (void)flagsChanged:(NSEvent *)event {
  keys[56] = (event.modifierFlags & NSEventModifierFlagShift) != 0;
  [self syncInputState];
}

- (void)releaseKeys {
  memset(keys, 0, sizeof keys);
  [self syncInputState];
}

@end

// Main thread. Every way a picture gets to the screen goes through this one layer, so the shape is set here and nowhere else.
static void xnWindowSyncDrawableSize(CAMetalLayer *layer, NSView *view,
                                     _Atomic uint64_t *backing_wh,
                                     uint32_t max_w, uint32_t max_h) {
  if (!layer || !view) return;
  // The view passes its placement on to its layer, whenever it likes: both say the same. What the picture leaves free shows the layer's ground.
  // A view that is nearly 16:9 is filled (xnWindowNearShape), so its layer stretches.
  const BOOL keep = !xnWindowNearShape(NSWidth(view.bounds), NSHeight(view.bounds));
  view.layerContentsPlacement = keep ? NSViewLayerContentsPlacementScaleProportionallyToFit : NSViewLayerContentsPlacementScaleAxesIndependently;
  layer.contentsGravity = keep ? kCAGravityResizeAspect : kCAGravityResize;
  layer.backgroundColor = CGColorGetConstantColor(kCGColorBlack);
  CGSize sz = [view convertSizeToBacking:view.bounds.size];
  if (sz.width > 0 && sz.height > 0) {
    uint32_t w = (uint32_t)lround(sz.width);
    uint32_t h = (uint32_t)lround(sz.height);
    xnWindowPictureSize(w, h, max_w, max_h, keep, &w, &h);
    if (w > 0 && h > 0) {
      layer.drawableSize = CGSizeMake((CGFloat)w, (CGFloat)h);
      if (backing_wh) {
        uint64_t packed = ((uint64_t)w << 32) | (uint64_t)h;
        atomic_store_explicit(backing_wh, packed, memory_order_relaxed);
      }
    }
  }
}

@interface XnWindowDelegate : NSObject <NSWindowDelegate> {
@public
  _Atomic int *stopping;
  CAMetalLayer *layer;
  _Atomic uint64_t *backing_wh;
  _Atomic uint32_t *max_drawable_w, *max_drawable_h;
  _Atomic int *display_hz;
  _Atomic BOOL *hidden;
  __weak NSWindow *window;
}
@end

@implementation XnWindowDelegate
- (void)windowWillClose:(NSNotification *)notification {
  (void)notification;
  if (stopping) atomic_store(stopping, 1);
}
// The key-up of a key let go in another window never comes here. One that is still held when the window is back counts again from its next key-down (a repeat is one).
- (void)windowDidResignKey:(NSNotification *)notification {
  NSView *view = ((NSWindow *)notification.object).contentView;
  if ([view isKindOfClass:[XnMetalView class]]) [(XnMetalView *)view releaseKeys];
}
- (void)windowDidEnterFullScreen:(NSNotification *)notification {
  NSWindow *win = notification.object;
  // The picture's size must be the one it had in the window (the cap holds in full screen too).
  fprintf(stderr, "[FULLSCREEN] entered: picture %.0fx%.0f, screen %.0fx%.0f points at scale %.1f\n", layer.drawableSize.width, layer.drawableSize.height,
          win.screen.frame.size.width, win.screen.frame.size.height, win.screen.backingScaleFactor);
}
- (void)windowDidExitFullScreen:(NSNotification *)notification {
  (void)notification;
  fprintf(stderr, "[FULLSCREEN] left: picture %.0fx%.0f\n", layer.drawableSize.width, layer.drawableSize.height);
}
- (void)windowDidChangeScreen:(NSNotification *)notification {
  (void)notification;
  [self screensChanged:nil];
}
// Another rate chosen for the same display, or a display taken away: no windowDidChangeScreen for the first, and for a moment no screen for the second.
- (void)screensChanged:(NSNotification *)notification {
  (void)notification;
  const NSInteger hz = window.screen.maximumFramesPerSecond;
  if (hz > 0) atomic_store_explicit(display_hz, (int)hz, memory_order_relaxed);
}
- (void)windowDidChangeOcclusionState:(NSNotification *)notification {
  NSWindow *w = (NSWindow *)notification.object;
  atomic_store_explicit(hidden, !(w.occlusionState & NSWindowOcclusionStateVisible), memory_order_relaxed);
}
- (void)windowDidResize:(NSNotification *)notification {
  NSWindow *w = (NSWindow *)notification.object;
  uint32_t mw = max_drawable_w ? atomic_load_explicit(max_drawable_w, memory_order_relaxed) : 0u;
  uint32_t mh = max_drawable_h ? atomic_load_explicit(max_drawable_h, memory_order_relaxed) : 0u;
  xnWindowSyncDrawableSize(layer, w.contentView, backing_wh, mw, mh);
}
- (void)windowDidChangeBackingProperties:(NSNotification *)notification {
  NSWindow *w = (NSWindow *)notification.object;
  uint32_t mw = max_drawable_w ? atomic_load_explicit(max_drawable_w, memory_order_relaxed) : 0u;
  uint32_t mh = max_drawable_h ? atomic_load_explicit(max_drawable_h, memory_order_relaxed) : 0u;
  xnWindowSyncDrawableSize(layer, w.contentView, backing_wh, mw, mh);
}
@end

// A presented handler can outlive the window and its GPU completions.
@interface XnDisplayClock : NSObject {
@public
  _Atomic uint64_t displayed_frames, last_display_ns, last_cadence_ns;
  _Atomic uint64_t made_ns;   // when an in-between picture was last on the screen
  uint64_t pair_ns[2], pair_count[2], missed;
  // Callbacks retain this clock, never the window. Only the displayed
  // pair contributes feedback (producer submission is not scanout).
  _Atomic int64_t correction_ns;
  uint64_t last_interp_ns, last_real_ns;
  _Atomic uint64_t seen;      // the newest picture (XnWindow.fg_handed) whose callback came
  _Atomic uint64_t drained, held;   // pairs given fewer ticks; real pictures alone that kept the distance of a pair
}
@end
@implementation XnDisplayClock
@end

struct XnWindow {
  id<MTLDevice> dev;
  id<MTLCommandQueue> cmdq;
  id<MTLRenderPipelineState> blit_pso;
  NSWindow *window;
  XnMetalView *view;
  XnWindowDelegate *delegate;
  CAMetalLayer *layer;
  XnLiveInput *input;
  _Atomic int *stopping;
  _Atomic uint64_t backing_wh;
  _Atomic uint32_t max_drawable_w, max_drawable_h;
  XnDisplayClock *clock;
  _Atomic BOOL frame_gen;   // the way pictures go now; follows xnFrameGenOn (xnWindowFollowFrameGen, under mb_lock)
  double hdr_headroom; // XNATIVE_HDR: how many times brighter than white the screen can go; 0: SDR layer
  BOOL debug_title; // title shows frame/FPS stats only when set (--debug-title)
  _Atomic uint64_t replaced_frames;
  BOOL synced;       // display_q: the layer waits for the display (SHOW_EVEN, frame generation)
  uint32_t gamma_set; // main thread: the value of SCREEN_GAMMA the layer has
  FILE *shown_tsv;   // XNATIVE_SHOWN_TSV
  uint64_t last_fps_ns;
  uint64_t last_fps_frame;
  uint64_t last_fps_displayed;
  uint64_t fg_ema_ns;
  BOOL fg_had_paired;   // the real picture before was shown at its place behind an in-between one, or kept that place alone
  XnFgQueue fg_queue;   // display_q, as the two above
  uint64_t fg_handed;   // display_q: pictures handed over with frame generation on
  _Atomic int display_hz; // NSScreen is read only on the main thread
  NSLock *mb_lock;
  dispatch_queue_t display_q;
  dispatch_group_t inflight_grp;
  id<MTLTexture> mb_tex;
  uint64_t mb_frame_no;
  uint64_t mb_ready_ns;   // when the waiting picture was finished
  void (*mb_release_fn)(void *);
  void *mb_release_ctx;
  BOOL display_inflight;
  BOOL display_scheduled;
  _Atomic BOOL closing;
  _Atomic BOOL hidden;   // macOS says that no part of the window can be seen
  XnHidden starved;      // display_q
  const XnHudSource *hud_src;   // main thread
  void *hud_ctx;
  id<MTLRenderPipelineState> shot_pso;
  _Atomic(char *) shot;         // where the next picture is to be written, malloc
};

XnWindow *xnWindowCreate(void *mtl_device,
                         uint32_t width, uint32_t height,
                         const char *title,
                         XnLiveInput *input,
                         _Atomic int *stopping, int frame_gen) {
  if (!mtl_device) return NULL;
  @autoreleasepool {
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];

    XnWindow *w = (XnWindow *)calloc(1, sizeof(*w));
    if (!w) return NULL;
    w->dev = (__bridge id<MTLDevice>)mtl_device;
    w->input = input;
    w->stopping = stopping;
    w->cmdq = [w->dev newCommandQueue];
    if (!w->cmdq) { free(w); return NULL; }

    if (xnHdrAsked(getenv("XNATIVE_HDR"))) {
      const double most = NSScreen.mainScreen.maximumPotentialExtendedDynamicRangeColorComponentValue;
      if (most > 1.0) w->hdr_headroom = most;
    }
    // HDR: extended sRGB, so an SDR picture (sRGB values up to 1) looks the same in this layer as in the usual one.
    const MTLPixelFormat layer_fmt = w->hdr_headroom > 1.0 ? MTLPixelFormatRGBA16Float : MTLPixelFormatBGRA8Unorm;

    NSError *err = nil;
    id<MTLLibrary> lib = [w->dev newLibraryWithSource:kCompositeMSL options:nil error:&err];
    if (!lib) {
      fprintf(stderr, "[xnative] window shader compile error: %s\n", err.localizedDescription.UTF8String);
      free(w);
      return NULL;
    }
    MTLRenderPipelineDescriptor *bpd = [MTLRenderPipelineDescriptor new];
    bpd.vertexFunction = [lib newFunctionWithName:@"xn_comp_vs"];
    bpd.fragmentFunction = [lib newFunctionWithName:@"xn_blit_fs"];
    bpd.colorAttachments[0].pixelFormat = layer_fmt;
    w->blit_pso = [w->dev newRenderPipelineStateWithDescriptor:bpd error:&err];
    if (!w->blit_pso) {
      fprintf(stderr, "[xnative] window blit_pso error: %s\n", err.localizedDescription.UTF8String);
      free(w);
      return NULL;
    }
    w->shot_pso = w->blit_pso;
    if (layer_fmt != MTLPixelFormatBGRA8Unorm) {   // a report's picture is a plain one
      bpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
      w->shot_pso = [w->dev newRenderPipelineStateWithDescriptor:bpd error:NULL];
    }
    w->mb_lock = [NSLock new];
    w->display_q = dispatch_queue_create("xnative.win.display",
        dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
    w->inflight_grp = dispatch_group_create();
    NSRect frame = NSMakeRect(100, 100, width ? width : 1280, height ? height : 720);
    NSWindowStyleMask style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                              NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable;
    w->window = [[NSWindow alloc] initWithContentRect:frame styleMask:style backing:NSBackingStoreBuffered defer:NO];
    // We own the window (ARC). AppKit's default for a window made in code is to release it when it closes, which would free it under us, and
    // xnWindowDestroy would crash on it.
    w->window.releasedWhenClosed = NO;
    w->window.title = title ? @(title) : @"xnative — Metal 4";
    w->window.backgroundColor = [NSColor blackColor];

    w->view = [[XnMetalView alloc] initWithFrame:frame];
    w->view->input = input;
    w->view->stopping = stopping;
    w->view.wantsLayer = YES;
    w->layer = (CAMetalLayer *)w->view.layer;
    w->layer.device = w->dev;
    w->layer.pixelFormat = layer_fmt;
    if (w->hdr_headroom > 1.0) w->layer.wantsExtendedDynamicRangeContent = YES;
    CGColorSpaceRef srgb = CGColorSpaceCreateWithName(w->hdr_headroom > 1.0 ? kCGColorSpaceExtendedSRGB : kCGColorSpaceSRGB);
    if (srgb) {
      w->layer.colorspace = srgb;
      CGColorSpaceRelease(srgb);
    }
    w->layer.framebufferOnly = YES;
    w->clock = [XnDisplayClock new];
    const char *shown = getenv("XNATIVE_SHOWN_TSV");
    if (shown && *shown && (w->shown_tsv = fopen(shown, "w"))) { setvbuf(w->shown_tsv, NULL, _IOLBF, 0); fprintf(w->shown_tsv, "frame\teven\thanded_ns\tshown_ns\n"); }
    w->frame_gen = frame_gen != 0;
    __atomic_store_n(&g_xn_show_hold, (uint32_t)w->frame_gen, __ATOMIC_RELAXED);
    const char *even = getenv("XNATIVE_SHOW_EVEN");   // the switch SHOW_EVEN from the start; it rests while frame generation is on
    if (even && *even >= '1' && *even <= '8' && !even[1]) {
      __atomic_store_n(&g_xn_show_even, (uint32_t)(*even - '0'), __ATOMIC_RELAXED);
      fprintf(stderr, "[SHOW_EVEN] pictures are shown for 33.3 ms each, finished ones wait (%s)\n", even);
    }
    w->layer.displaySyncEnabled = w->synced = w->frame_gen; // otherwise PresentX controls pacing
    w->layer.maximumDrawableCount = 3;
    w->layer.allowsNextDrawableTimeout = YES;

    w->delegate = [XnWindowDelegate new];
    w->delegate->stopping = stopping;
    w->delegate->layer = w->layer;
    w->delegate->backing_wh = &w->backing_wh;
    w->delegate->max_drawable_w = &w->max_drawable_w;
    w->delegate->max_drawable_h = &w->max_drawable_h;
    w->delegate->display_hz = &w->display_hz;
    w->delegate->hidden = &w->hidden;
    w->delegate->window = w->window;
    w->window.delegate = w->delegate;
    [NSNotificationCenter.defaultCenter addObserver:w->delegate selector:@selector(screensChanged:) name:NSApplicationDidChangeScreenParametersNotification object:nil];
    w->window.contentView = w->view;
    w->view->hud = [[XnHud alloc] initWithFrame:NSZeroRect];
    [w->view addSubview:w->view->hud];
    w->view->notice = [[XnHudNotice alloc] initWithFrame:NSMakeRect(0, 0, 100, 20)];
    w->view->notice.hidden = YES;
    [w->view addSubview:w->view->notice];
    w->view->win = w;
    [w->window makeFirstResponder:w->view];
    [w->window center];
    [w->window makeKeyAndOrderFront:nil];
    atomic_store_explicit(&w->display_hz, (int)w->window.screen.maximumFramesPerSecond, memory_order_relaxed);
    [NSApp activateIgnoringOtherApps:YES];

    xnWindowSyncDrawableSize(w->layer, w->view, &w->backing_wh, 0u, 0u);
    w->last_fps_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    return w;
  }
}

static void xnWindowNoteDisplayed(XnDisplayClock *clock, uint64_t now_ns) {
  atomic_fetch_add_explicit(&clock->displayed_frames, 1u, memory_order_relaxed);
  uint64_t prev = atomic_exchange_explicit(&clock->last_display_ns, now_ns, memory_order_relaxed);
  if (prev && now_ns >= prev)
    atomic_store_explicit(&clock->last_cadence_ns, now_ns - prev, memory_order_relaxed);
}

void xnWindowDisplayedStats(const XnWindow *win,
                            uint64_t *out_displayed,
                            uint64_t *out_replaced,
                            uint64_t *out_last_cadence_ns) {
  if (out_displayed) *out_displayed = win ? atomic_load_explicit(&win->clock->displayed_frames, memory_order_relaxed) : 0ull;
  if (out_replaced) *out_replaced = win ? atomic_load_explicit(&win->replaced_frames, memory_order_relaxed) : 0ull;
  if (out_last_cadence_ns) *out_last_cadence_ns = win ? atomic_load_explicit(&win->clock->last_cadence_ns, memory_order_relaxed) : 0ull;
}

double xnWindowHdrHeadroom(const XnWindow *win) { return win ? win->hdr_headroom : 0.0; }

void xnWindowBackingSize(void *ctx, uint32_t *out_w, uint32_t *out_h) {
  XnWindow *win = (XnWindow *)ctx;
  uint64_t wh = win ? atomic_load_explicit(&win->backing_wh, memory_order_relaxed) : 0;
  if (out_w) *out_w = (uint32_t)(wh >> 32);
  if (out_h) *out_h = (uint32_t)(wh & 0xffffffffu);
}

static void xnWindowDrainDisplay(XnWindow *win);

static void xnWindowFinishDisplay(XnWindow *win,
                                  void (*release_fn)(void *),
                                  void *release_ctx,
                                  dispatch_group_t grp) {
  if (release_fn) release_fn(release_ctx);
  BOOL reschedule = NO;
  [win->mb_lock lock];
  win->display_inflight = NO;
  if (!win->closing && win->mb_tex && !win->display_scheduled) {
    win->display_scheduled = YES;
    reschedule = YES;
  }
  [win->mb_lock unlock];
  if (reschedule) dispatch_async(win->display_q, ^{ xnWindowDrainDisplay(win); });
  dispatch_group_leave(grp);
}

static void xnWindowUpdateTitle(XnWindow *win, uint64_t frame_no, uint64_t now, BOOL is_fg) {
  if (!win->debug_title) return;
  if (win->last_fps_ns == 0) {
    win->last_fps_ns = now;
    win->last_fps_frame = frame_no;
    win->last_fps_displayed = atomic_load_explicit(&win->clock->displayed_frames, memory_order_relaxed);
    return;
  }
  if (now - win->last_fps_ns >= 500000000ull) {
    double dt_s = (double)(now - win->last_fps_ns) * 1e-9;
    uint64_t disp_now = atomic_load_explicit(&win->clock->displayed_frames, memory_order_relaxed);
    double real_fps = (double)(frame_no - win->last_fps_frame) / dt_s;
    double disp_fps = (double)(disp_now - win->last_fps_displayed) / dt_s;
    win->last_fps_ns = now;
    win->last_fps_frame = frame_no;
    win->last_fps_displayed = disp_now;
    NSString *hdr = is_fg
        ? [NSString stringWithFormat:@"xnative — Metal 4  |  Frame #%llu  |  %.1f FPS (%.1f real, 2x MetalFX FG)",
                                     (unsigned long long)frame_no, disp_fps, real_fps]
        : [NSString stringWithFormat:@"xnative — Metal 4  |  Frame #%llu  |  %.1f FPS",
                                     (unsigned long long)frame_no, real_fps];
    NSWindow *nswin = win->window;
    dispatch_async(dispatch_get_main_queue(), ^{
      nswin.title = hdr;
    });
  }
}

// A report wants the picture: drawn once more into memory of its own, in the command buffer that shows it, and written when that has ended.
static void xnWindowShot(XnWindow *win, id<MTLTexture> tex, id<MTLCommandBuffer> cb) {
  if (__builtin_expect(!atomic_load_explicit(&win->shot, memory_order_relaxed), 1)) return;
  char *path = atomic_exchange(&win->shot, NULL);
  if (!path) return;
  const NSUInteger w = tex.width, h = tex.height;
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:w height:h mipmapped:NO];
  td.usage = MTLTextureUsageRenderTarget;
  td.storageMode = MTLStorageModeShared;
  id<MTLTexture> to = win->shot_pso ? [win->dev newTextureWithDescriptor:td] : nil;
  if (!to) { free(path); return; }
  MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
  rp.colorAttachments[0].texture = to;
  rp.colorAttachments[0].loadAction = MTLLoadActionDontCare;
  rp.colorAttachments[0].storeAction = MTLStoreActionStore;
  id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
  [enc setRenderPipelineState:win->shot_pso];
  [enc setFragmentTexture:tex atIndex:0];
  [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
  [enc endEncoding];
  [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
    const BOOL ok = done.error == nil;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
      NSMutableData *px = ok ? [NSMutableData dataWithLength:w * h * 4] : nil;
      if (px) {
        [to getBytes:px.mutableBytes bytesPerRow:w * 4 fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
        CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CGContextRef c = CGBitmapContextCreate(px.mutableBytes, w, h, 8, w * 4, cs, (CGBitmapInfo)kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little);
        CGImageRef img = c ? CGBitmapContextCreateImage(c) : NULL;
        CGImageDestinationRef d = img ? CGImageDestinationCreateWithURL((__bridge CFURLRef)[NSURL fileURLWithPath:@(path)], CFSTR("public.png"), 1, NULL) : NULL;
        if (d) { CGImageDestinationAddImage(d, img, NULL); (void)CGImageDestinationFinalize(d); CFRelease(d); }
        if (img) CGImageRelease(img);
        if (c) CGContextRelease(c);
        CGColorSpaceRelease(cs);
      }
      free(path);
    });
  }];
}

static id<MTLCommandBuffer> xnWindowBlit(XnWindow *win, id<MTLTexture> tex, id<CAMetalDrawable> drawable) {
  id<MTLCommandBuffer> cb = drawable ? [win->cmdq commandBuffer] : nil;
  if (!cb) return nil;
  MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
  rp.colorAttachments[0].texture = drawable.texture;
  rp.colorAttachments[0].loadAction = MTLLoadActionDontCare;
  rp.colorAttachments[0].storeAction = MTLStoreActionStore;

  id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
  [enc setRenderPipelineState:win->blit_pso];
  [enc setFragmentTexture:tex atIndex:0];
  [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
  [enc endEncoding];
  return cb;
}

static void xnWindowSync(XnWindow *win, BOOL on) { if (on != win->synced) { win->synced = on; win->layer.displaySyncEnabled = on; } }   // display_q

static void xnWindowPresentRealStage(XnWindow *win, id<MTLTexture> tex, uint64_t frame_no, uint64_t ready,
                                     void (*release_fn)(void *), void *release_ctx, dispatch_group_t grp) {
  @autoreleasepool {
    BOOL stop = win->closing || (win->stopping && atomic_load_explicit(win->stopping, memory_order_relaxed));
    id<CAMetalDrawable> drawable = stop ? nil : [win->layer nextDrawable];
    id<MTLCommandBuffer> cb = xnWindowBlit(win, tex, drawable);
    if (!cb) {
      xnWindowFinishDisplay(win, release_fn, release_ctx, grp);
      return;
    }
    xnWindowShot(win, tex, cb);
    [cb addCompletedHandler:^(id<MTLCommandBuffer> completed) {
      if (completed.error) {
        fprintf(stderr, "[xnative_window] GPU ERROR frame=%llu: %s\n",
                (unsigned long long)frame_no, completed.error.description.UTF8String);
      }
      (void)tex;
      xnWindowFinishDisplay(win, release_fn, release_ctx, grp);
    }];

    const uint32_t even = gfxShowEven();
    xnWindowSync(win, even && __atomic_load_n(&g_xn_show_sync, __ATOMIC_RELAXED));
    if (even >= GFX_SHOW_AT_SUBMIT)
      [drawable addPresentedHandler:^(id<MTLDrawable> d) { gfxShowSeen(frame_no, ready, (uint64_t)(d.presentedTime * 1e9)); }];
    if (win->shown_tsv) {   // when the picture was really on the screen; 0 = never
      FILE *f = win->shown_tsv; const uint64_t handed = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
      [drawable addPresentedHandler:^(id<MTLDrawable> d) {
        fprintf(f, "%llu\t%u\t%llu\t%.0f\n", (unsigned long long)frame_no, even, (unsigned long long)handed, d.presentedTime * 1e9); }];
    }
    // A little under four refreshes of a 120 Hz display, so that rounding never makes it five.
    if (gfxShowEvenKeeps(even)) [cb presentDrawable:drawable afterMinimumDuration:0.0325];
    else [cb presentDrawable:drawable];
    [cb commit];

    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (even && even < GFX_SHOW_AT_SUBMIT) atomic_store_explicit(&g_xn_show_due, gfxShowEvenNext(atomic_load_explicit(&g_xn_show_due, memory_order_relaxed), now), memory_order_relaxed);
    xnWindowNoteDisplayed(win->clock, now);
    xnWindowUpdateTitle(win, frame_no, now, NO);
  }
}

static void xnWindowDrainDisplay(XnWindow *win) {
  @autoreleasepool {
    id<MTLTexture> tex = nil;
    uint64_t frame_no = 0;
    void (*release_fn)(void *) = NULL;
    void *release_ctx = NULL;

    [win->mb_lock lock];
    BOOL stop = win->closing || (win->stopping && atomic_load_explicit(win->stopping, memory_order_relaxed));
    if (stop || win->display_inflight || !win->mb_tex) {
      win->display_scheduled = NO;
      if (stop && win->mb_tex) {
        win->mb_tex = nil;
        release_fn = win->mb_release_fn;
        release_ctx = win->mb_release_ctx;
        win->mb_release_fn = NULL;
        win->mb_release_ctx = NULL;
      }
      [win->mb_lock unlock];
      if (release_fn) release_fn(release_ctx);
      return;
    }
    tex = win->mb_tex;
    frame_no = win->mb_frame_no;
    const uint64_t ready = win->mb_ready_ns;
    win->mb_tex = nil;
    release_fn = win->mb_release_fn;
    release_ctx = win->mb_release_ctx;
    win->mb_release_fn = NULL;
    win->mb_release_ctx = NULL;
    win->display_inflight = YES;
    win->display_scheduled = NO;
    dispatch_group_enter(win->inflight_grp);
    [win->mb_lock unlock];

    xnWindowPresentRealStage(win, tex, frame_no, ready, release_fn, release_ctx, win->inflight_grp);
  }
}

// Called under the display clock lock. A short interp-to-real gap needs a longer minimum on the real image. Ignore stalls, unpaired callbacks and
// non-monotonic times.
static void xnWindowPhase(XnDisplayClock *clock, int hz, BOOL interp, uint64_t ns, uint64_t prev) {
  XnFgPhaseState st = {
    .last_interp_ns = clock->last_interp_ns,
    .last_real_ns = clock->last_real_ns,
    .correction_ns = atomic_load_explicit(&clock->correction_ns, memory_order_relaxed),
  };
  int64_t next = xnFgPhaseUpdate(&st, hz, interp ? 1 : 0, ns, prev);
  clock->last_interp_ns = st.last_interp_ns;
  clock->last_real_ns = st.last_real_ns;
  atomic_store_explicit(&clock->correction_ns, next, memory_order_relaxed);
}

static BOOL xnWindowSubmitHalf(XnWindow *win, id<MTLTexture> tex, dispatch_group_t readers,
                               double duration, BOOL interpolated, BOOL paired, uint64_t frame) {
  if (win->closing || (win->stopping && atomic_load(win->stopping))) return NO;
  const uint64_t asked = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  if (xnHiddenSkip(&win->starved, atomic_load_explicit(&win->hidden, memory_order_relaxed), asked)) return NO;
  id<CAMetalDrawable> drawable = [win->layer nextDrawable];
  xnHiddenAsked(&win->starved, drawable != nil, asked, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
  id<MTLCommandBuffer> cb = xnWindowBlit(win, tex, drawable);
  if (!cb) return NO;
  if (!interpolated) xnWindowShot(win, tex, cb);

  // Back-to-back commits are not display times. Measure actual scanout and
  // keep the clock alive independently of the window during teardown.
  XnDisplayClock *clock = win->clock;
  int hz = atomic_load_explicit(&win->display_hz, memory_order_relaxed);
  // While a pair is shortened the correction rests: a longer real half would take back what the pair saves.
  const int64_t corr_ns = win->fg_queue.draining ? 0 : atomic_load_explicit(&clock->correction_ns, memory_order_relaxed);
  duration = xnFgApplyCorrection(duration, hz, (interpolated || !paired) ? 1 : 0, corr_ns);   // it belongs to the way from an in-between picture to the real one
  FILE *tsv = win->shown_tsv;   // as in xnWindowPresentRealStage; in place of the switch: 101 an in-between picture, 100 the real one behind it
  const uint64_t handed = tsv ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
  const uint64_t number = ++win->fg_handed;
  [drawable addPresentedHandler:^(id<MTLDrawable> shown) {
    uint64_t ns = xnFgPresentedTimeNs(shown.presentedTime);
    if (tsv) fprintf(tsv, "%llu\t%u\t%llu\t%llu\n", (unsigned long long)frame, interpolated ? 101u : 100u, (unsigned long long)handed, (unsigned long long)ns);
    @synchronized (clock) {
      if (number > atomic_load_explicit(&clock->seen, memory_order_relaxed)) atomic_store_explicit(&clock->seen, number, memory_order_relaxed);
      if (!ns) { clock->missed++; return; }
      uint64_t prev = atomic_load_explicit(&clock->last_display_ns, memory_order_relaxed);
      xnWindowNoteDisplayed(clock, ns);
      if (interpolated) atomic_store_explicit(&clock->made_ns, ns, memory_order_relaxed);
      xnWindowPhase(clock, paired ? hz : 0, interpolated, ns, prev);
      if (paired && ns > prev && prev) {
        clock->pair_ns[interpolated] += ns - prev;
        clock->pair_count[interpolated]++;
        if (!interpolated && clock->pair_count[0] % 100 == 0 && clock->pair_count[1]) {
          fprintf(stderr, "[FG_PACING] pairs=%llu i_to_r_ms=%.3f r_to_i_ms=%.3f unpresented=%llu corr_ms=%.2f drained=%llu held=%llu\n",
                  clock->pair_count[0], 1e-6 * clock->pair_ns[0] / clock->pair_count[0],
                  1e-6 * clock->pair_ns[1] / clock->pair_count[1], clock->missed,
                  1e-6 * (double)atomic_load_explicit(&clock->correction_ns, memory_order_relaxed),
                  (unsigned long long)atomic_load_explicit(&clock->drained, memory_order_relaxed),
                  (unsigned long long)atomic_load_explicit(&clock->held, memory_order_relaxed));
        }
      }
    }
  }];
  dispatch_group_enter(readers);
  [cb addCompletedHandler:^(id<MTLCommandBuffer> completed) {
    if (completed.error)
      fprintf(stderr, "[xnative_window] GPU ERROR FG: %s\n", completed.error.description.UTF8String);
    dispatch_group_leave(readers);
  }];
  if (duration > 0) [cb presentDrawable:drawable afterMinimumDuration:duration];
  else [cb presentDrawable:drawable];
  [cb commit];
  xnFgQueueShow(&win->fg_queue, hz, duration);
  return YES;
}

// The executor's four presentation slots bound this queue. Retain each slot
// until both blits finish, including when acquisition of the second drawable
// fails. The next pair can be submitted without waiting for either callback.
static void xnWindowQueueFG(XnWindow *win, id<MTLTexture> interp, id<MTLTexture> real,
                            uint64_t frame, uint64_t dt, void (*release_fn)(void *), void *ctx) {
  dispatch_group_t inflight = win->inflight_grp;
  dispatch_group_enter(inflight);
  const uint64_t arrived = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);   // here, not on display_q: that one may stand waiting for a drawable
  dispatch_async(win->display_q, ^{
    @autoreleasepool {
      dispatch_group_t readers = dispatch_group_create();
      xnWindowSync(win, YES);
      const int hz = atomic_load_explicit(&win->display_hz, memory_order_relaxed);
      const uint64_t unseen = win->fg_handed - atomic_load_explicit(&win->clock->seen, memory_order_relaxed);
      double interp_dur = 0.0, real_dur = 0.0;
      win->fg_queue.now_ns = arrived;
      if (interp && xnFgPlanPair(&win->fg_queue, &win->fg_ema_ns, dt, hz, win->fg_had_paired ? 1 : 0,
                                 1, unseen, &interp_dur, &real_dur))
        atomic_fetch_add_explicit(&win->clock->drained, 1u, memory_order_relaxed);
      BOOL paired = interp && xnWindowSubmitHalf(win, interp, readers, interp_dur, YES, YES, frame);
      double duration = paired ? real_dur : xnFgLoneDuration(&win->fg_queue, win->fg_ema_ns, hz, win->fg_had_paired ? 1 : 0, 1, unseen);
      if (!paired && duration > 0.0) atomic_fetch_add_explicit(&win->clock->held, 1u, memory_order_relaxed);
      BOOL real_ok = xnWindowSubmitHalf(win, real, readers, duration, NO, paired, frame);
      win->fg_had_paired = (real_ok && (paired || duration > 0.0));
      if (real_ok)
        xnWindowUpdateTitle(win, frame, clock_gettime_nsec_np(CLOCK_UPTIME_RAW), paired);
      dispatch_group_notify(readers, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{
        if (release_fn) release_fn(ctx);
        dispatch_group_leave(inflight);
      });
    }
  });
}

// Frame generation was switched in the running game. Both ways use display_q, so what was handed over before is shown before. Only a picture that still waits in
// the mailbox could come after a newer one: coming on, it is left out, as any newer picture would have done.
static void xnWindowFollowFrameGen(XnWindow *win) {
  const BOOL on = xnFrameGenOn();
  if (on == win->frame_gen) return;
  void (*drop_fn)(void *) = NULL;
  void *drop_ctx = NULL;
  [win->mb_lock lock];
  const BOOL turned = on != win->frame_gen;
  win->frame_gen = on;
  if (turned && on && win->mb_tex) {
    atomic_fetch_add_explicit(&win->replaced_frames, 1u, memory_order_relaxed);
    win->mb_tex = nil;
    drop_fn = win->mb_release_fn; drop_ctx = win->mb_release_ctx;
    win->mb_release_fn = NULL; win->mb_release_ctx = NULL;
  }
  [win->mb_lock unlock];
  if (drop_fn) drop_fn(drop_ctx);
  if (!turned) return;
  __atomic_store_n(&g_xn_show_hold, (uint32_t)on, __ATOMIC_RELAXED);
  atomic_store_explicit(&g_xn_show_due, 0u, memory_order_relaxed);   // of a picture of long ago
  dispatch_async(win->display_q, ^{   // what was learned about the pace belongs to the time before
    win->fg_ema_ns = 0; win->fg_had_paired = NO; win->fg_queue = (XnFgQueue){0};
    XnDisplayClock *clock = win->clock;
    @synchronized (clock) { clock->last_interp_ns = clock->last_real_ns = 0; atomic_store_explicit(&clock->correction_ns, 0, memory_order_relaxed); }
  });
}
static XnFgState xnWindowFgState(XnWindow *win, uint64_t now) { return xnFgState(win->frame_gen, now, atomic_load_explicit(&win->clock->made_ns, memory_order_relaxed)); }

void xnWindowPresentPairSink(void *ctx, void *interp_mtl_tex, void *real_mtl_tex,
                             uint64_t frame_no, uint64_t real_frame_ns,
                             void (*release_fn)(void *), void *release_ctx) {
  XnWindow *win = (XnWindow *)ctx;
  if (!win || !real_mtl_tex) {
    if (release_fn) release_fn(release_ctx);
    return;
  }
  @autoreleasepool {
    id<MTLTexture> itex = interp_mtl_tex ? (__bridge id<MTLTexture>)interp_mtl_tex : nil;
    id<MTLTexture> tex = (__bridge id<MTLTexture>)real_mtl_tex;
    xnWindowFollowFrameGen(win);
    if (win->frame_gen) {
      xnWindowQueueFG(win, itex, tex, frame_no, real_frame_ns, release_fn, release_ctx);
      return;
    }
    void (*drop_fn)(void *) = NULL;
    void *drop_ctx = NULL;
    BOOL schedule = NO;

    [win->mb_lock lock];
    BOOL stop = win->closing || (win->stopping && atomic_load_explicit(win->stopping, memory_order_relaxed));
    if (stop) {
      drop_fn = release_fn;
      drop_ctx = release_ctx;
    } else {
      if (win->mb_tex) {
        atomic_fetch_add_explicit(&win->replaced_frames, 1u, memory_order_relaxed);
        drop_fn = win->mb_release_fn;
        drop_ctx = win->mb_release_ctx;
      }
      win->mb_tex = tex;
      win->mb_frame_no = frame_no;
      win->mb_ready_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
      win->mb_release_fn = release_fn;
      win->mb_release_ctx = release_ctx;
      if (!win->display_inflight && !win->display_scheduled) {
        win->display_scheduled = YES;
        schedule = YES;
      }
    }
    [win->mb_lock unlock];

    if (drop_fn) drop_fn(drop_ctx);
    if (schedule) dispatch_async(win->display_q, ^{ xnWindowDrainDisplay(win); });
  }
}

void xnWindowPresentSink(void *ctx, void *mtl_tex, uint64_t frame_no,
                         void (*release_fn)(void *), void *release_ctx) {
  xnWindowPresentPairSink(ctx, NULL, mtl_tex, frame_no, 0ull, release_fn, release_ctx);
}

// NSApplication keeps the key-up of a key let go while Command is held to itself, and the key would stay pressed. The window gets that one directly.
static void xnWindowSendEvent(NSWindow *window, NSEvent *ev) {
  if (ev.type == NSEventTypeKeyUp && (ev.modifierFlags & NSEventModifierFlagCommand)) [window sendEvent:ev];
  else [NSApp sendEvent:ev];
}

// SCREEN_GAMMA changed in the running game.
static void xnWindowFollowGamma(XnWindow *win) {
  const uint32_t want = __atomic_load_n(&g_xn_screen_gamma, __ATOMIC_RELAXED);
  if (want == win->gamma_set || win->hdr_headroom > 1.0) return;
  win->gamma_set = want;
  CGColorSpaceRef cs = xnScreenSpace(want);
  if (cs) { win->layer.colorspace = cs; CGColorSpaceRelease(cs); }
  fprintf(stderr, "[SCREEN_GAMMA] the picture is shown with %s %.1f\n", want ? "gamma" : "the sRGB curve,", want ? want / 10.0 : 0.0);
}

void xnWindowRunLoop(XnWindow *win, XnOverlaySource source, void *ctx) {
  if (!win) return;
  XnHudState state = {0};
  uint64_t next = 0;
  uint32_t menu_gen = UINT32_MAX;
  while (!win->stopping || !atomic_load(win->stopping)) {
    @autoreleasepool {
      uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
      if (source && now >= next) {
        next = now + 250000000ull;
        uint64_t shown = atomic_load_explicit(&win->clock->displayed_frames, memory_order_relaxed);
        const XnOverlayStats stats = source(ctx);
        const uint64_t compiled = state.compiles_seen; const BOOL was = now < state.compile_until;
        const uint64_t ask0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        XnHudReading reading = xnHudSample(&state, now, shown, stats);
        XnHud *hud = win->view->hud;
        const BOOL debug = !hud.hidden && hud.mode == XN_HUD_DETAILED;
        if (win->hud_src && debug) {   // the pill needs nothing but the counters
          static XnHudFrame last[600];
          const uint32_t n = win->hud_src->frames(win->hud_ctx, last, 600);
          const XnHudStats one = xnHudStats(last, n, 1000000u);
          XnHudFacts facts = {0};
          win->hud_src->facts(win->hud_ctx, &facts);
          facts.loading = stats.inflight; facts.compiling = stats.compiling;
          xnHudPanel(&hud->panel, &one, &facts, win->view->menu ? &win->view->menu->gm : NULL);
        }
        if (reading.compiling && !was)
          fprintf(stderr, "[COMPILING] f=%llu: real compiles, under way %llu, begun %llu since the start, %llu at the last look\n", (unsigned long long)reading.frame,
                  (unsigned long long)stats.compiling, (unsigned long long)stats.compiles_begun, (unsigned long long)compiled);
        if (!win->view->hud.hidden) [win->view->hud update:reading frameGen:win->frame_gen];
        g_hud_cost.ask_ns += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - ask0;
        g_hud_cost.asks++;
        XnMenuView *mv = win->view->menu;
        const XnFgState made = xnWindowFgState(win, now);
        const uint32_t ran = __atomic_load_n(&g_xn_upscaler_ran, __ATOMIC_RELAXED);
        char tag[48], all[48];
        xnPictureTag(tag, sizeof tag, ran, g_xn_upscaler_can, made, false);
        xnPictureTag(all, sizeof all, ran, g_xn_upscaler_can, made, true);
        [win->view->hud made:made == XN_FG_RUNS];
        [win->view->hud tag:@(tag) state:@(all)];
        if (mv && (mv->fg != made || mv->ran != ran)) { mv->fg = made; mv->ran = ran; if (!mv.hidden) mv.needsDisplay = YES; }
        const unsigned real = xnHudClampCount(reading.real), ms10 = xnHudMs10(reading.ms);
        if (mv && (mv->fps != real || mv->ms10 != ms10)) { mv->fps = real; mv->ms10 = ms10; if (!mv.hidden) mv.needsDisplay = YES; }
      }
      xnWindowFollowGamma(win);
      XnMenuView *menu = win->view->menu;
      if (menu) {
        const uint32_t gen = win->view->menu_src->view(win->view->menu_ctx, NULL);
        if (gen != menu_gen) {
          menu_gen = win->view->menu_src->view(win->view->menu_ctx, &menu->gm);
          menu.hidden = !menu->gm.open;
          menu.needsDisplay = YES;
        }
        if (!menu.hidden) [menu place];
      }
      NSDate *until = [NSDate dateWithTimeIntervalSinceNow:0.016];
      NSEvent *ev = [NSApp nextEventMatchingMask:NSEventMaskAny
                                       untilDate:until
                                          inMode:NSDefaultRunLoopMode
                                         dequeue:YES];
      if (ev) xnWindowSendEvent(win->window, ev);
      [NSApp updateWindows];
    }
  }
}

void xnWindowSetHudSource(XnWindow *win, const XnHudSource *src, void *ctx) {
  if (!win) return;
  win->hud_src = src;
  win->hud_ctx = ctx;
}
XnHudCost xnWindowHudCost(void) {
  const XnHudCost c = g_hud_cost;
  g_hud_cost = (XnHudCost){0};
  return c;
}
void xnWindowReport(XnWindow *win) {
  if (!win || !win->hud_src || !win->view) return;
  char dir[1024] = "", png[1100];
  if (!win->hud_src->report(win->hud_ctx, dir, sizeof dir)) { [win->view->notice say:@"  The report could not be written, see the log  "]; return; }
  snprintf(png, sizeof png, "%s/picture.png", dir);
  free(atomic_exchange(&win->shot, strdup(png)));
  // The overlay as it is on the screen, when it is.
  XnHud *p = win->view->hud;
  NSBitmapImageRep *rep = p.hidden ? nil : [p bitmapImageRepForCachingDisplayInRect:p.bounds];
  if (rep) {
    [p cacheDisplayInRect:p.bounds toBitmapImageRep:rep];
    [[rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}] writeToFile:[@(dir) stringByAppendingPathComponent:@"overlay.png"] atomically:YES];
  }
  NSString *said = [@"Report saved: " stringByAppendingString:@(dir).lastPathComponent];
  if (p.mode == XN_HUD_DETAILED) [p say:@"Report saved"];
  else [win->view->notice say:[NSString stringWithFormat:@"  %@  ", said]];
}

void xnWindowNote(XnWindow *win, const char *text) {
  if (win && win->view) [win->view->notice say:[NSString stringWithFormat:@"  %s  ", text]];
}

void xnWindowMenuShot(XnWindow *win, const char *path) {
  if (!win || !win->view || !win->view->menu || !path) return;
  XnMenuView *m = win->view->menu;
  NSString *to = @(path);
  dispatch_async(dispatch_get_main_queue(), ^{
    if (m.hidden) return;   // no file: the menu is not on the screen
    NSBitmapImageRep *rep = [m bitmapImageRepForCachingDisplayInRect:m.bounds];
    if (!rep) return;
    [m cacheDisplayInRect:m.bounds toBitmapImageRep:rep];
    [[rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}] writeToFile:to atomically:YES];
  });
}
void xnWindowSetMenu(XnWindow *win, const XnMenuSource *src, void *ctx, int kept) {
  if (!win || !win->view || !src || win->view->menu) return;
  XnMenuView *m = [[XnMenuView alloc] initWithFrame:NSMakeRect(0, 0, XN_MENU_W, XN_MENU_TOP)];
  m->kept = kept != 0;
  m.hidden = YES;
  win->view->menu_src = src;
  win->view->menu_ctx = ctx;
  win->view->menu = m;
  [win->view addSubview:m];
  [m place];
}

void xnWindowSetHudMode(XnWindow *win, int mode) {
  if (!win || !win->view) return;
  win->view->hud.mode = mode;
}

void xnWindowSetDebugTitle(XnWindow *win, int on) {
  if (win) win->debug_title = on != 0;
}

void xnWindowSetMaxDrawableSize(XnWindow *win, uint32_t max_w, uint32_t max_h) {
  if (!win) return;
  atomic_store_explicit(&win->max_drawable_w, max_w, memory_order_relaxed);
  atomic_store_explicit(&win->max_drawable_h, max_h, memory_order_relaxed);
  xnWindowSyncDrawableSize(win->layer, win->view, &win->backing_wh, max_w, max_h);
}

void xnWindowDestroy(XnWindow *win) {
  if (!win) return;
  @autoreleasepool {
    void (*drop_fn)(void *) = NULL;
    void *drop_ctx = NULL;
    if (win->mb_lock) {
      [win->mb_lock lock];
      win->closing = YES;
      if (win->mb_tex) {
        win->mb_tex = nil;
        drop_fn = win->mb_release_fn;
        drop_ctx = win->mb_release_ctx;
        win->mb_release_fn = NULL;
        win->mb_release_ctx = NULL;
      }
      [win->mb_lock unlock];
    }
    if (drop_fn) drop_fn(drop_ctx);
    if (win->inflight_grp) {
      dispatch_group_wait(win->inflight_grp, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
    }
    if (win->display_q) {
      dispatch_sync(win->display_q, ^{});
    }
    if (win->window) {
      win->window.delegate = nil;
      if (win->delegate) [NSNotificationCenter.defaultCenter removeObserver:win->delegate];
      [win->window close];
    }
    win->window = nil;
    win->view = nil;
    win->delegate = nil;
    win->layer = nil;
    win->blit_pso = nil;
    win->shot_pso = nil;
    free(atomic_exchange(&win->shot, NULL));
    win->cmdq = nil;
    win->mb_tex = nil;
    win->clock = nil;
    win->mb_lock = nil;
    win->display_q = nil;
    win->inflight_grp = nil;
    win->dev = nil;
    free(win);
  }
}

// A 160x90 thumbnail of each picture on the GPU, the writer of its file (XNTB v1), and a ring of 64 frames that finds flashes

static NSString *const kThumbMSL = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct ThumbParams {\n"
"  uint src_w;\n"
"  uint src_h;\n"
"  uint roi_y0;\n"
"  uint roi_y1;\n"
"};\n"
"struct ThumbGpuOut {\n"
"  atomic_uint nan_inf_count;\n"
"  atomic_uint neon_count;\n"
"  atomic_uint roi_pixels;\n"
"  uint _pad0;\n"
"  atomic_uint tile_dark[144];\n"
"  atomic_uint tile_pixels[144];\n"
"  uchar ycbcr[43200];\n"
"};\n"
"kernel void xn_thumb_160x90(texture2d<float, access::read> src [[texture(0)]],\n"
"                            constant ThumbParams &p [[buffer(0)]],\n"
"                            device ThumbGpuOut *out [[buffer(1)]],\n"
"                            uint2 gid [[thread_position_in_grid]]) {\n"
"  if (gid.x >= 160u || gid.y >= 90u) return;\n"
"  uint w = max(p.src_w, 1u);\n"
"  uint h = max(p.src_h, 1u);\n"
"  uint raw_x0 = (gid.x * w) / 160u;\n"
"  uint raw_x1 = ((gid.x + 1u) * w) / 160u;\n"
"  uint raw_y0 = (gid.y * h) / 90u;\n"
"  uint raw_y1 = ((gid.y + 1u) * h) / 90u;\n"
"  // For small textures (w < 160 or h < 90), empty bins sample nearest for thumbnail YCbCr only;\n"
"  // ONLY non-empty bins (raw_x1 > raw_x0 && raw_y1 > raw_y0) contribute to full-res atomics so\n"
"  // every source texel is counted exactly once without inflation.\n"
"  bool owns_box = (raw_x1 > raw_x0) && (raw_y1 > raw_y0);\n"
"  uint x0 = raw_x0;\n"
"  uint x1 = (raw_x1 > raw_x0) ? raw_x1 : min(raw_x0 + 1u, w);\n"
"  uint y0 = raw_y0;\n"
"  uint y1 = (raw_y1 > raw_y0) ? raw_y1 : min(raw_y0 + 1u, h);\n"
"\n"
"  uint local_nan = 0u;\n"
"  uint local_neon = 0u;\n"
"  uint local_roi = 0u;\n"
"  uint local_dark = 0u;\n"
"  uint local_px = 0u;\n"
"  float3 sum_rgb = float3(0.0f);\n"
"\n"
"  for (uint y = y0; y < y1; y++) {\n"
"    bool in_roi = (y >= p.roi_y0 && y < p.roi_y1);\n"
"    for (uint x = x0; x < x1; x++) {\n"
"      float4 c = src.read(uint2(x, y));\n"
"      bool bad = isnan(c.r) || isnan(c.g) || isnan(c.b) || isinf(c.r) || isinf(c.g) || isinf(c.b);\n"
"      float3 rgb;\n"
"      if (bad) {\n"
"        if (owns_box) local_nan++;\n"
"        rgb = float3(0.0f);\n"
"      } else {\n"
"        rgb = clamp(c.rgb, 0.0f, 1.0f);\n"
"      }\n"
"      sum_rgb += rgb;\n"
"      float3 rgb255 = rgb * 255.0f;\n"
"      float luma = 0.299f * rgb255.r + 0.587f * rgb255.g + 0.114f * rgb255.b;\n"
"      if (owns_box && luma < 8.0f) local_dark++;\n"
"      local_px++;\n"
"      if (owns_box && in_roi) {\n"
"        local_roi++;\n"
"        float mx = max(rgb255.r, max(rgb255.g, rgb255.b));\n"
"        float mn = min(rgb255.r, min(rgb255.g, rgb255.b));\n"
"        float sat = (mx - mn) / max(mx, 1.0f);\n"
"        bool neon = ((rgb255.g > 150.0f && rgb255.r < 55.0f && rgb255.b < 55.0f) ||\n"
"                     (rgb255.r > 180.0f && rgb255.b > 180.0f && rgb255.g < 50.0f) ||\n"
"                     (rgb255.g > 180.0f && rgb255.b > 180.0f && rgb255.r < 50.0f)) &&\n"
"                    (sat > 0.75f);\n"
"        if (neon) local_neon++;\n"
"      }\n"
"    }\n"
"  }\n"
"  float inv = 1.0f / float(max(local_px, 1u));\n"
"  float3 avg = sum_rgb * inv * 255.0f;\n"
"  float Y  = clamp(0.299f * avg.r + 0.587f * avg.g + 0.114f * avg.b, 0.0f, 255.0f);\n"
"  float Cb = clamp(128.0f - 0.168736f * avg.r - 0.331264f * avg.g + 0.500000f * avg.b, 0.0f, 255.0f);\n"
"  float Cr = clamp(128.0f + 0.500000f * avg.r - 0.418688f * avg.g - 0.081312f * avg.b, 0.0f, 255.0f);\n"
"  uint base = (gid.y * 160u + gid.x) * 3u;\n"
"  out->ycbcr[base + 0u] = uchar(min(uint(Y + 0.5f), 255u));\n"
"  out->ycbcr[base + 1u] = uchar(min(uint(Cb + 0.5f), 255u));\n"
"  out->ycbcr[base + 2u] = uchar(min(uint(Cr + 0.5f), 255u));\n"
"\n"
"  if (owns_box) {\n"
"    uint ti = (gid.y / 10u) * 16u + (gid.x / 10u);\n"
"    if (local_dark > 0u) atomic_fetch_add_explicit(&out->tile_dark[ti], local_dark, memory_order_relaxed);\n"
"    if (local_px > 0u)   atomic_fetch_add_explicit(&out->tile_pixels[ti], local_px, memory_order_relaxed);\n"
"    if (local_nan > 0u)  atomic_fetch_add_explicit(&out->nan_inf_count, local_nan, memory_order_relaxed);\n"
"    if (local_neon > 0u) atomic_fetch_add_explicit(&out->neon_count, local_neon, memory_order_relaxed);\n"
"    if (local_roi > 0u)  atomic_fetch_add_explicit(&out->roi_pixels, local_roi, memory_order_relaxed);\n"
"  }\n"
"}\n";

enum {
  XN_THUMB_RING_SLOTS   = 4,
  XN_THUMB_MAX_EVENTS   = 64,
  XN_THUMB_MAX_FULLRES  = 16,
};

typedef struct {
  uint32_t src_w;
  uint32_t src_h;
  uint32_t roi_y0;
  uint32_t roi_y1;
} XnThumbParams;

typedef struct {
  uint32_t nan_inf_count;
  uint32_t neon_count;
  uint32_t roi_pixels;
  uint32_t _pad0;
  uint32_t tile_dark[GFX_TILE_COUNT];
  uint32_t tile_pixels[GFX_TILE_COUNT];
  uint8_t  ycbcr[GFX_THUMB_PIXELS_BYTES];
} XnThumbGpuOut;

_Static_assert(offsetof(XnThumbGpuOut, ycbcr) == 1168u &&
               sizeof(XnThumbGpuOut) == 1168u + GFX_THUMB_PIXELS_BYTES,
               "XnThumbGpuOut ABI mismatch with MSL ThumbGpuOut");

typedef struct {
  BOOL ready;
  BOOL gpu_err;
  uint64_t seq;
  uint32_t sw, sh;
  GfxThumbFrameMeta meta;
  BOOL have_cap;
  uint64_t cap_hit_fno;
  uint32_t cap_w, cap_h, cap_bpr;
  int cap_bgra;
  int cap_fp16;
  id<MTLBuffer> cap_buf;
} XnThumbSlotDone;

typedef struct XnThumbCtx {
  id<MTLDevice> dev;
  id<MTLCommandQueue> cmdq;
  id<MTLComputePipelineState> pso;
  id<MTLBuffer> ring_buf[XN_THUMB_RING_SLOTS];
  BOOL slot_busy[XN_THUMB_RING_SLOTS];
  XnThumbSlotDone slot_done[XN_THUMB_RING_SLOTS];
  uint64_t next_submit_seq;
  uint64_t next_post_seq;
  id<MTLBuffer> fullres_buf;
  size_t fullres_buf_bytes;
  BOOL fullres_busy;
  uint64_t png_req_q[XN_THUMB_MAX_FULLRES];
  uint32_t png_req_head;
  uint32_t png_req_tail;
  uint32_t png_req_count;
  uint32_t png_reserved;
  NSLock *submit_lock;
  dispatch_semaphore_t slot_sem;
  dispatch_queue_t post_q;
  dispatch_group_t inflight_grp;
  BOOL closing;
  _Atomic int close_state; // 0=pending, 1=closing_now, 2=timed_out_aborted
  BOOL thumbs_write_err;
  FILE *thumbs_fp;
  char thumbs_path[512];
  char events_dir[512];
  GfxFlashRing ring;
  uint64_t thumbs_written_total;
  _Atomic uint64_t frames_done;
  _Atomic uint64_t events_dumped;
  _Atomic uint64_t fullres_dumped;
  _Atomic uint64_t dropped_slots;
  _Atomic uint64_t thumbs_write_errors;
  _Atomic uint64_t event_write_errors;
  _Atomic uint64_t event_cap_skipped;
  _Atomic uint64_t png_write_errors;
  _Atomic uint64_t png_cap_skipped;
} XnThumbCtx;

static uint8_t xn_fp16_to_u8(uint16_t h) {
  uint32_t sign = (h >> 15) & 1u;
  uint32_t exp  = (h >> 10) & 0x1Fu;
  uint32_t mant = h & 0x3FFu;
  if (exp == 31u) return (mant == 0u && !sign) ? 255u : 0u; // +Inf -> 255, NaN/-Inf -> 0
  if (sign) return 0u;
  float v = 0.0f;
  if (exp == 0u) {
    v = ldexpf((float)mant, -24);
  } else {
    uint32_t bits = ((exp + 112u) << 23) | (mant << 13);
    memcpy(&v, &bits, sizeof v);
  }
  if (v <= 0.0f) return 0u;
  if (v >= 1.0f) return 255u;
  return (uint8_t)(v * 255.0f + 0.5f);
}

static int xnThumbWritePngAtomicAt(const char *events_dir, const char *png_name,
                                   const uint8_t *pixels, uint32_t w, uint32_t h,
                                   uint32_t bpr, int is_bgra, int is_fp16) {
  if (!events_dir || !*events_dir || !png_name || !*png_name || !pixels || !w || !h) return -1;
  uint32_t min_bpr = is_fp16 ? (w * 8u) : (w * 4u);
  if (bpr < min_bpr) return -1;

  uint8_t *conv_rgba = NULL;
  const uint8_t *src_px = pixels;
  uint32_t src_bpr = bpr;
  int src_bgra = is_bgra;
  if (is_fp16) {
    conv_rgba = (uint8_t *)malloc((size_t)w * h * 4u);
    if (!conv_rgba) return -1;
    for (uint32_t y = 0; y < h; y++) {
      const uint16_t *row16 = (const uint16_t *)(pixels + (size_t)y * bpr);
      uint8_t *dst8 = conv_rgba + (size_t)y * w * 4u;
      for (uint32_t x = 0; x < w; x++) {
        dst8[x * 4u + 0u] = xn_fp16_to_u8(row16[x * 4u + 0u]);
        dst8[x * 4u + 1u] = xn_fp16_to_u8(row16[x * 4u + 1u]);
        dst8[x * 4u + 2u] = xn_fp16_to_u8(row16[x * 4u + 2u]);
        dst8[x * 4u + 3u] = 255u;
      }
    }
    src_px = conv_rgba;
    src_bpr = w * 4u;
    src_bgra = 0;
  }

  CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
  if (!cs) { free(conv_rgba); return -1; }
  CGBitmapInfo bi = src_bgra
      ? (CGBitmapInfo)(kCGBitmapByteOrder32Little | kCGImageAlphaNoneSkipFirst)
      : (CGBitmapInfo)(kCGBitmapByteOrder32Big | kCGImageAlphaNoneSkipLast);
  CGDataProviderRef prov = CGDataProviderCreateWithData(NULL, src_px, (size_t)src_bpr * h, NULL);
  CGImageRef img = prov ? CGImageCreate(w, h, 8, 32, src_bpr, cs, bi, prov, NULL, false, kCGRenderingIntentDefault) : NULL;
  CFMutableDataRef png_data = img ? CFDataCreateMutable(kCFAllocatorDefault, 0) : NULL;
  BOOL ok = NO;
  if (png_data) {
    CGImageDestinationRef dst = CGImageDestinationCreateWithData(png_data, CFSTR("public.png"), 1, NULL);
    if (dst) {
      CGImageDestinationAddImage(dst, img, NULL);
      ok = CGImageDestinationFinalize(dst);
      CFRelease(dst);
    }
  }
  if (img) CGImageRelease(img);
  if (prov) CGDataProviderRelease(prov);
  CGColorSpaceRelease(cs);
  free(conv_rgba);
  if (!ok || !png_data || CFDataGetLength(png_data) <= 0) {
    if (png_data) CFRelease(png_data);
    return -1;
  }

  int dirfd = open(events_dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
  if (dirfd < 0) { CFRelease(png_data); return -1; }

  static _Atomic uint64_t s_png_nonce = 0;
  uint64_t nonce = atomic_fetch_add_explicit(&s_png_nonce, 1u, memory_order_relaxed) + 1u;
  char tmp_name[256];
  int n = snprintf(tmp_name, sizeof tmp_name, ".%s.tmp.%d.%llu",
                   png_name, (int)getpid(), (unsigned long long)nonce);
  if (n < 0 || (size_t)n >= sizeof tmp_name) {
    close(dirfd);
    CFRelease(png_data);
    return -1;
  }
  int fd = openat(dirfd, tmp_name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_NONBLOCK, 0644);
  if (fd < 0) {
    close(dirfd);
    CFRelease(png_data);
    return -1;
  }
  FILE *fp = fdopen(fd, "wb");
  if (!fp) {
    close(fd);
    unlinkat(dirfd, tmp_name, 0);
    close(dirfd);
    CFRelease(png_data);
    return -1;
  }
  size_t len = (size_t)CFDataGetLength(png_data);
  int wrc = (fwrite(CFDataGetBytePtr(png_data), 1, len, fp) == len && !ferror(fp)) ? 0 : -1;
  CFRelease(png_data);
  if (fflush(fp) != 0) wrc = -1;
  if (wrc == 0 && fsync(fileno(fp)) != 0) wrc = -1;
  if (fclose(fp) != 0) wrc = -1;
  if (wrc != 0 || renameat(dirfd, tmp_name, dirfd, png_name) != 0) {
    unlinkat(dirfd, tmp_name, 0);
    close(dirfd);
    return -1;
  }
  if (fsync(dirfd) != 0) {
    close(dirfd);
    return -1;
  }
  close(dirfd);
  return 0;
}

// Emit delayed main thumbs.bin entries on post_q. Holding back the newest 2 entries
// ensures delayed temporal flash DETECTOR_HIT flags (decided at t+2) are reflected in
// the main thumbs.bin stream too; flush_tail=1 emits the remaining <=2 entries at shutdown.
static void xnThumbEmitMainStream(XnThumbCtx *ctx, int flush_tail) {
  if (!ctx || !ctx->thumbs_fp) return;
  uint64_t target = ctx->ring.total_pushed;
  if (!flush_tail) {
    if (target <= 2u) return;
    target -= 2u;
  }
  while (ctx->thumbs_written_total < target) {
    uint64_t idx = ctx->thumbs_written_total;
    if (ctx->ring.total_pushed - idx > GFX_FLASH_RING_CAP) {
      // Defensive skip if ring ever overran (unreachable when called every push).
      ctx->thumbs_written_total = ctx->ring.total_pushed - GFX_FLASH_RING_CAP;
      continue;
    }
    uint32_t pos = (uint32_t)(idx % GFX_FLASH_RING_CAP);
    const GfxFlashEntry *fe = &ctx->ring.entries[pos];
    if (gfxThumbWriteRecord(ctx->thumbs_fp, &fe->hdr, fe->ycbcr) == 0) {
      uint64_t dn = atomic_fetch_add_explicit(&ctx->frames_done, 1u, memory_order_relaxed) + 1u;
      if ((dn % 30u) == 0u && fflush(ctx->thumbs_fp) != 0) {
        atomic_fetch_add_explicit(&ctx->thumbs_write_errors, 1u, memory_order_relaxed);
        if (!ctx->thumbs_write_err) {
          ctx->thumbs_write_err = YES;
          fprintf(stderr, "[xn_thumb] WARN: fflush failed on %s\n", ctx->thumbs_path);
        }
      }
    } else {
      atomic_fetch_add_explicit(&ctx->thumbs_write_errors, 1u, memory_order_relaxed);
      if (!ctx->thumbs_write_err) {
        ctx->thumbs_write_err = YES;
        fprintf(stderr, "[xn_thumb] WARN: failed writing record f=%llu to %s\n",
                (unsigned long long)fe->hdr.frame_id, ctx->thumbs_path);
      }
    }
    ctx->thumbs_written_total++;
  }
}

static void xnThumbQueuePngRequest(XnThumbCtx *ctx, uint64_t hit_frame_id) {
  [ctx->submit_lock lock];
  if (ctx->png_reserved < XN_THUMB_MAX_FULLRES && ctx->png_req_count < XN_THUMB_MAX_FULLRES) {
    ctx->png_reserved++;
    ctx->png_req_q[ctx->png_req_tail] = hit_frame_id;
    ctx->png_req_tail = (ctx->png_req_tail + 1u) % XN_THUMB_MAX_FULLRES;
    ctx->png_req_count++;
    [ctx->submit_lock unlock];
  } else {
    [ctx->submit_lock unlock];
    atomic_fetch_add_explicit(&ctx->png_cap_skipped, 1u, memory_order_relaxed);
  }
}

static void xnThumbDrainReady(XnThumbCtx *ctx) {
  @autoreleasepool {
    for (;;) {
      int slot_idx = -1;
      XnThumbSlotDone done = {0};
      id<MTLBuffer> slot_buf = nil;

      [ctx->submit_lock lock];
      for (int i = 0; i < XN_THUMB_RING_SLOTS; i++) {
        if (ctx->slot_done[i].ready && ctx->slot_done[i].seq == ctx->next_post_seq) {
          slot_idx = i;
          done = ctx->slot_done[i];
          ctx->slot_done[i].ready = NO;
          ctx->slot_done[i].cap_buf = nil;
          slot_buf = ctx->ring_buf[i];
          ctx->next_post_seq++;
          break;
        }
      }
      [ctx->submit_lock unlock];

      if (slot_idx < 0) break;

      if (done.gpu_err) {
        atomic_fetch_add_explicit(&ctx->thumbs_write_errors, 1u, memory_order_relaxed);
      } else if (slot_buf) {
        const XnThumbGpuOut *go = (const XnThumbGpuOut *)slot_buf.contents;
        float tile_luma[GFX_TILE_COUNT];
        float tile_dark[GFX_TILE_COUNT];
        GfxThumbFrameHeader hdr;
        memset(&hdr, 0, sizeof hdr);
        hdr.frame_id = done.meta.frame_id;
        hdr.displayed_frame_id = done.meta.displayed_frame_id;
        hdr.ticket = done.meta.ticket;
        hdr.src_w = done.sw;
        hdr.src_h = done.sh;
        hdr.nan_inf_count = go->nan_inf_count;
        hdr.saturated_frac = go->roi_pixels ? ((float)go->neon_count / (float)go->roi_pixels) : 0.0f;
        hdr.flags = done.meta.flags & GFX_THUMB_FLAG_ALL_KNOWN;
        gfxThumbComputeStats(go->ycbcr, go->tile_dark, go->tile_pixels,
                             &hdr.mean_luma, &hdr.laplacian_var,
                             tile_luma, tile_dark);

        GfxDetectResult imm_det, flash_det;
        (void)gfxFlashRingPush(&ctx->ring, &hdr, go->ycbcr, tile_luma, tile_dark,
                               gfxThumbFrameMetaTw(&done.meta),
                               done.meta.draws, &imm_det, &flash_det);

        if (ctx->thumbs_fp) {
          xnThumbEmitMainStream(ctx, 0);
        } else {
          atomic_fetch_add_explicit(&ctx->frames_done, 1u, memory_order_relaxed);
        }

        if (ctx->events_dir[0] != '\0') {
          GfxDetectResult *dets[2] = {&imm_det, &flash_det};
          for (int di = 0; di < 2; di++) {
            if (dets[di]->hit_mask == GFX_DETECT_NONE) continue;
            uint64_t evn = atomic_load_explicit(&ctx->events_dumped, memory_order_relaxed);
            if (evn < XN_THUMB_MAX_EVENTS) {
              char jpath[512], tpath[512];
              if (gfxFlashDumpEvent(&ctx->ring, ctx->events_dir, dets[di], &done.meta.summary,
                                    jpath, sizeof jpath, tpath, sizeof tpath) == 0) {
                atomic_fetch_add_explicit(&ctx->events_dumped, 1u, memory_order_relaxed);
                fprintf(stderr, "[xnative] [FLASH_EVENT f=%llu reason=%s] json=%s thumbs=%s\n",
                        (unsigned long long)dets[di]->hit_frame_id,
                        gfxDetectReasonName(dets[di]->hit_mask), jpath, tpath);
                xnThumbQueuePngRequest(ctx, dets[di]->hit_frame_id);
              } else {
                atomic_fetch_add_explicit(&ctx->event_write_errors, 1u, memory_order_relaxed);
              }
            } else {
              atomic_fetch_add_explicit(&ctx->event_cap_skipped, 1u, memory_order_relaxed);
            }
          }
        }

        if (done.have_cap && done.cap_buf && ctx->events_dir[0] != '\0') {
          char pname[160];
          int pn = snprintf(pname, sizeof pname, "event_f%llu_after_%llu.png",
                            (unsigned long long)done.meta.frame_id,
                            (unsigned long long)done.cap_hit_fno);
          if (pn > 0 && (size_t)pn < sizeof pname &&
              xnThumbWritePngAtomicAt(ctx->events_dir, pname,
                                      (const uint8_t *)done.cap_buf.contents,
                                      done.cap_w, done.cap_h, done.cap_bpr,
                                      done.cap_bgra, done.cap_fp16) == 0) {
            atomic_fetch_add_explicit(&ctx->fullres_dumped, 1u, memory_order_relaxed);
          } else {
            atomic_fetch_add_explicit(&ctx->png_write_errors, 1u, memory_order_relaxed);
          }
        }
      }

      [ctx->submit_lock lock];
      ctx->slot_busy[slot_idx] = NO;
      if (done.have_cap) ctx->fullres_busy = NO;
      [ctx->submit_lock unlock];
      done.cap_buf = nil;
      dispatch_semaphore_signal(ctx->slot_sem);
      dispatch_group_leave(ctx->inflight_grp);
    }
  }
}

XnThumbCtx *xnThumbCreate(void *mtl_device, const char *thumbs_path, const char *events_dir) {
  if (!mtl_device) return NULL;
  if ((!thumbs_path || !*thumbs_path) && (!events_dir || !*events_dir)) return NULL;
  // Fail closed on overlong paths (never silently truncate).
  if (thumbs_path && *thumbs_path && strlen(thumbs_path) >= 512u) {
    fprintf(stderr, "[xn_thumb] FAIL: thumbs_path exceeds 511 bytes\n");
    return NULL;
  }
  if (events_dir && *events_dir && strlen(events_dir) >= 512u) {
    fprintf(stderr, "[xn_thumb] FAIL: events_dir exceeds 511 bytes\n");
    return NULL;
  }
  @autoreleasepool {
    XnThumbCtx *ctx = (XnThumbCtx *)calloc(1, sizeof(*ctx));
    if (!ctx) return NULL;
    ctx->dev = (__bridge id<MTLDevice>)mtl_device;
    ctx->cmdq = [ctx->dev newCommandQueue];
    if (!ctx->cmdq) { ctx->dev = nil; free(ctx); return NULL; }

    // MTLMathModeSafe: Metal's fast math would optimize isnan()/isinf() away.
    MTLCompileOptions *opts = [MTLCompileOptions new];
    opts.mathMode = MTLMathModeSafe;
    NSError *err = nil;
    id<MTLLibrary> lib = [ctx->dev newLibraryWithSource:kThumbMSL options:opts error:&err];
    if (!lib) {
      fprintf(stderr, "[xn_thumb] shader compile error: %s\n",
              err ? err.localizedDescription.UTF8String : "unknown");
      ctx->cmdq = nil; ctx->dev = nil; free(ctx); return NULL;
    }
    id<MTLFunction> fn = [lib newFunctionWithName:@"xn_thumb_160x90"];
    ctx->pso = fn ? [ctx->dev newComputePipelineStateWithFunction:fn error:&err] : nil;
    if (!ctx->pso) {
      fprintf(stderr, "[xn_thumb] pso error: %s\n",
              err ? err.localizedDescription.UTF8String : "unknown");
      ctx->cmdq = nil; ctx->dev = nil; free(ctx); return NULL;
    }
    for (int i = 0; i < XN_THUMB_RING_SLOTS; i++) {
      ctx->ring_buf[i] = [ctx->dev newBufferWithLength:sizeof(XnThumbGpuOut)
                                              options:MTLResourceStorageModeShared];
      if (!ctx->ring_buf[i]) {
        for (int j = 0; j < i; j++) ctx->ring_buf[j] = nil;
        ctx->pso = nil; ctx->cmdq = nil; ctx->dev = nil; free(ctx); return NULL;
      }
    }
    if (gfxFlashRingInit(&ctx->ring) != 0) {
      for (int i = 0; i < XN_THUMB_RING_SLOTS; i++) ctx->ring_buf[i] = nil;
      ctx->pso = nil; ctx->cmdq = nil; ctx->dev = nil; free(ctx); return NULL;
    }
    // Validate events_dir BEFORE opening/truncating thumbs_path so invalid events_dir
    // never truncates or deletes an existing thumbs.bin.
    if (events_dir && *events_dir) {
      memcpy(ctx->events_dir, events_dir, strlen(events_dir) + 1u);
      mkdir(events_dir, 0755);
      int dfd = open(events_dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
      if (dfd < 0) {
        fprintf(stderr, "[xn_thumb] failed to verify non-symlink events_dir %s\n", events_dir);
        gfxFlashRingDestroy(&ctx->ring);
        for (int i = 0; i < XN_THUMB_RING_SLOTS; i++) ctx->ring_buf[i] = nil;
        ctx->pso = nil; ctx->cmdq = nil; ctx->dev = nil; free(ctx); return NULL;
      }
      close(dfd);
    }
    if (thumbs_path && *thumbs_path) {
      memcpy(ctx->thumbs_path, thumbs_path, strlen(thumbs_path) + 1u);
      int tfd = open(thumbs_path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_NONBLOCK, 0644);
      struct stat tst;
      if (tfd >= 0 && (fstat(tfd, &tst) != 0 || !S_ISREG(tst.st_mode))) {
        close(tfd);
        tfd = -1;
      }
      ctx->thumbs_fp = (tfd >= 0) ? fdopen(tfd, "wb") : NULL;
      if (!ctx->thumbs_fp && tfd >= 0) close(tfd);
      if (!ctx->thumbs_fp || gfxThumbWriteFileHeader(ctx->thumbs_fp) != 0 || fflush(ctx->thumbs_fp) != 0) {
        fprintf(stderr, "[xn_thumb] failed to create %s\n", thumbs_path);
        if (ctx->thumbs_fp) {
          if (fclose(ctx->thumbs_fp) != 0) {
            fprintf(stderr, "[xn_thumb] WARN: fclose failed during create cleanup for %s\n", thumbs_path);
          }
          ctx->thumbs_fp = NULL;
          unlink(thumbs_path);
        }
        gfxFlashRingDestroy(&ctx->ring);
        for (int i = 0; i < XN_THUMB_RING_SLOTS; i++) ctx->ring_buf[i] = nil;
        ctx->pso = nil; ctx->cmdq = nil; ctx->dev = nil; free(ctx); return NULL;
      }
    }
    ctx->submit_lock = [NSLock new];
    ctx->slot_sem = dispatch_semaphore_create(XN_THUMB_RING_SLOTS);
    ctx->post_q = dispatch_queue_create("xnative.thumb.post", DISPATCH_QUEUE_SERIAL);
    ctx->inflight_grp = dispatch_group_create();
    return ctx;
  }
}

void xnThumbSubmitAsync(XnThumbCtx *ctx,
                        void *mtl_tex,
                        const GfxThumbFrameMeta *meta,
                        void (*release_fn)(void *),
                        void *release_ctx) {
  if (!ctx || !mtl_tex || !meta) {
    if (release_fn) release_fn(release_ctx);
    return;
  }
  @autoreleasepool {
    id<MTLTexture> tex = (__bridge id<MTLTexture>)mtl_tex;
    // NEVER stall exec.finish: non-blocking slot acquisition (DISPATCH_TIME_NOW).
    if (dispatch_semaphore_wait(ctx->slot_sem, DISPATCH_TIME_NOW) != 0) {
      atomic_fetch_add_explicit(&ctx->dropped_slots, 1u, memory_order_relaxed);
      if (release_fn) release_fn(release_ctx);
      return;
    }

    // Allocate Metal command buffer & encoder BEFORE acquiring sequence number so error paths never create seq holes.
    id<MTLCommandBuffer> cb = [ctx->cmdq commandBuffer];
    id<MTLComputeCommandEncoder> enc = cb ? [cb computeCommandEncoder] : nil;
    if (!cb || !enc) {
      if (enc) [enc endEncoding];
      dispatch_semaphore_signal(ctx->slot_sem);
      if (release_fn) release_fn(release_ctx);
      return;
    }

    int slot_idx = -1;
    uint64_t seq = 0;
    BOOL have_cap = NO;
    uint64_t cap_hit_fno = 0;
    uint32_t cap_w = 0, cap_h = 0, cap_bpr = 0;
    int cap_bgra = 1, cap_fp16 = 0;
    id<MTLBuffer> cap_buf = nil;
    id<MTLBuffer> slot_buf = nil;

    MTLPixelFormat pfmt = tex.pixelFormat;
    BOOL cap_fmt_ok = (pfmt == MTLPixelFormatBGRA8Unorm || pfmt == MTLPixelFormatBGRA8Unorm_sRGB ||
                       pfmt == MTLPixelFormatRGBA8Unorm || pfmt == MTLPixelFormatRGBA8Unorm_sRGB ||
                       pfmt == MTLPixelFormatRGBA16Float);

    [ctx->submit_lock lock];
    if (!ctx->closing) {
      for (int i = 0; i < XN_THUMB_RING_SLOTS; i++) {
        if (!ctx->slot_busy[i]) {
          ctx->slot_busy[i] = YES;
          slot_idx = i;
          slot_buf = ctx->ring_buf[i];
          seq = ctx->next_submit_seq++;
          dispatch_group_enter(ctx->inflight_grp);
          break;
        }
      }
      if (slot_idx >= 0 && ctx->events_dir[0] != '\0' && !ctx->fullres_busy &&
          ctx->png_req_count > 0u && cap_fmt_ok) {
        uint32_t tw = (uint32_t)tex.width, th = (uint32_t)tex.height;
        int is_fp16 = (pfmt == MTLPixelFormatRGBA16Float) ? 1 : 0;
        uint32_t bpp = is_fp16 ? 8u : 4u;
        uint32_t bpr = (tw * bpp + 255u) & ~255u;
        size_t need = (size_t)bpr * th;
        uint64_t req_fno = ctx->png_req_q[ctx->png_req_head];
        ctx->png_req_head = (ctx->png_req_head + 1u) % XN_THUMB_MAX_FULLRES;
        ctx->png_req_count--;
        if (need > 0 && need <= 128u * 1024u * 1024u) {
          if (!ctx->fullres_buf || ctx->fullres_buf_bytes < need) {
            ctx->fullres_buf = [ctx->dev newBufferWithLength:need options:MTLResourceStorageModeShared];
            ctx->fullres_buf_bytes = ctx->fullres_buf ? need : 0;
          }
          if (ctx->fullres_buf) {
            ctx->fullres_busy = YES;
            have_cap = YES;
            cap_buf = ctx->fullres_buf;
            cap_hit_fno = req_fno;
            cap_w = tw; cap_h = th; cap_bpr = bpr;
            cap_fp16 = is_fp16;
            cap_bgra = (pfmt == MTLPixelFormatBGRA8Unorm || pfmt == MTLPixelFormatBGRA8Unorm_sRGB) ? 1 : 0;
          } else {
            atomic_fetch_add_explicit(&ctx->png_write_errors, 1u, memory_order_relaxed);
          }
        } else {
          atomic_fetch_add_explicit(&ctx->png_write_errors, 1u, memory_order_relaxed);
        }
      }
    }
    [ctx->submit_lock unlock];

    if (slot_idx < 0 || !slot_buf) {
      [enc endEncoding];
      dispatch_semaphore_signal(ctx->slot_sem);
      if (release_fn) release_fn(release_ctx);
      return;
    }

    // Zero only the compact stats header (~1.2 KB) before GPU compute writes it.
    memset(slot_buf.contents, 0, offsetof(XnThumbGpuOut, ycbcr));

    uint32_t sw = (uint32_t)tex.width;
    uint32_t sh = (uint32_t)tex.height;
    uint32_t roi_margin = sh / 9u;
    XnThumbParams params = {
      .src_w = sw,
      .src_h = sh,
      .roi_y0 = roi_margin,
      .roi_y1 = (sh > 2u * roi_margin) ? (sh - roi_margin) : sh,
    };
    [enc setComputePipelineState:ctx->pso];
    [enc setTexture:tex atIndex:0];
    [enc setBytes:&params length:sizeof(params) atIndex:0];
    [enc setBuffer:slot_buf offset:0 atIndex:1];
    [enc dispatchThreads:MTLSizeMake(GFX_THUMB_WIDTH, GFX_THUMB_HEIGHT, 1)
   threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [enc endEncoding];

    if (have_cap && cap_buf) {
      id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
      if (blit) {
        [blit copyFromTexture:tex sourceSlice:0 sourceLevel:0
                 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(cap_w, cap_h, 1)
                     toBuffer:cap_buf destinationOffset:0
       destinationBytesPerRow:cap_bpr destinationBytesPerImage:(size_t)cap_bpr * cap_h];
        [blit endEncoding];
      } else {
        have_cap = NO;
        cap_buf = nil;
        [ctx->submit_lock lock];
        ctx->fullres_busy = NO;
        [ctx->submit_lock unlock];
        atomic_fetch_add_explicit(&ctx->png_write_errors, 1u, memory_order_relaxed);
      }
    }

    GfxThumbFrameMeta meta_copy = *meta;
    // Release source presented texture IMMEDIATELY on GPU completion (never held across disk/PNG I/O)
    // and dispatch non-blocking FIFO post-processing onto post_q.
    // Keep inflight_grp > 0 across BOTH the completion handler and the enqueued post_q drain block
    // so an already-running xnThumbDrainReady cannot drop inflight_grp to 0 and let teardown free ctx early.
    dispatch_group_t grp_ref = ctx->inflight_grp;
    dispatch_queue_t post_q_ref = ctx->post_q;
    [cb addCompletedHandler:^(id<MTLCommandBuffer> completed) {
      @autoreleasepool {
        (void)tex;
        if (release_fn) release_fn(release_ctx);
        BOOL gpu_err = (completed.error != nil);
        if (gpu_err) {
          fprintf(stderr, "[xn_thumb] GPU ERROR f=%llu: %s\n",
                  (unsigned long long)meta_copy.frame_id,
                  completed.error.localizedDescription.UTF8String);
        }
        dispatch_group_enter(grp_ref);
        [ctx->submit_lock lock];
        XnThumbSlotDone *sd = &ctx->slot_done[slot_idx];
        sd->gpu_err = gpu_err;
        sd->seq = seq;
        sd->sw = sw;
        sd->sh = sh;
        sd->meta = meta_copy;
        sd->have_cap = have_cap;
        sd->cap_hit_fno = cap_hit_fno;
        sd->cap_w = cap_w;
        sd->cap_h = cap_h;
        sd->cap_bpr = cap_bpr;
        sd->cap_bgra = cap_bgra;
        sd->cap_fp16 = cap_fp16;
        sd->cap_buf = cap_buf;
        sd->ready = YES;
        [ctx->submit_lock unlock];

        dispatch_async(post_q_ref, ^{
          xnThumbDrainReady(ctx);
          dispatch_group_leave(grp_ref);
        });
      }
    }];
    [cb commit];
  }
}

void xnThumbFlush(XnThumbCtx *ctx, int flush_tail) {
  if (!ctx || !ctx->post_q) return;
  if (ctx->inflight_grp) {
    long wrc = dispatch_group_wait(ctx->inflight_grp, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC));
    if (wrc != 0) {
      fprintf(stderr, "[xn_thumb] WARN: flush timed out waiting 3s for in-flight GPU/post_q work\n");
    }
  }
  // Bounded post_q flush (never unconditional dispatch_sync so slow disk I/O cannot wedge callers).
  dispatch_semaphore_t done_sem = dispatch_semaphore_create(0);
  dispatch_group_t grp_ref = ctx->inflight_grp;
  if (grp_ref) dispatch_group_enter(grp_ref);
  dispatch_async(ctx->post_q, ^{
    xnThumbDrainReady(ctx);
    if (flush_tail) xnThumbEmitMainStream(ctx, 1);
    if (ctx->thumbs_fp) {
      int ferr = 0;
      if (fflush(ctx->thumbs_fp) != 0) ferr = 1;
      if (fsync(fileno(ctx->thumbs_fp)) != 0) ferr = 1;
      if (ferr) {
        atomic_fetch_add_explicit(&ctx->thumbs_write_errors, 1u, memory_order_relaxed);
        if (!ctx->thumbs_write_err) {
          ctx->thumbs_write_err = YES;
          fprintf(stderr, "[xn_thumb] WARN: flush/fsync failed on %s\n", ctx->thumbs_path);
        }
      }
    }
    dispatch_semaphore_signal(done_sem);
    if (grp_ref) dispatch_group_leave(grp_ref);
  });
  if (dispatch_semaphore_wait(done_sem, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC)) != 0) {
    fprintf(stderr, "[xn_thumb] WARN: flush timed out waiting 3s for post_q I/O\n");
  }
}

void xnThumbStats(const XnThumbCtx *ctx, uint64_t *out_frames, uint64_t *out_events,
                  uint64_t *out_fullres_pngs, uint64_t *out_dropped_slots,
                  uint64_t *out_write_errors, uint64_t *out_cap_skipped) {
  if (out_frames)        *out_frames        = ctx ? atomic_load_explicit(&ctx->frames_done, memory_order_relaxed) : 0ull;
  if (out_events)        *out_events        = ctx ? atomic_load_explicit(&ctx->events_dumped, memory_order_relaxed) : 0ull;
  if (out_fullres_pngs)  *out_fullres_pngs  = ctx ? atomic_load_explicit(&ctx->fullres_dumped, memory_order_relaxed) : 0ull;
  if (out_dropped_slots) *out_dropped_slots = ctx ? atomic_load_explicit(&ctx->dropped_slots, memory_order_relaxed) : 0ull;
  if (out_write_errors)  *out_write_errors  = ctx ? (atomic_load_explicit(&ctx->thumbs_write_errors, memory_order_relaxed) +
                                                     atomic_load_explicit(&ctx->event_write_errors, memory_order_relaxed) +
                                                     atomic_load_explicit(&ctx->png_write_errors, memory_order_relaxed)) : 0ull;
  if (out_cap_skipped)   *out_cap_skipped   = ctx ? (atomic_load_explicit(&ctx->event_cap_skipped, memory_order_relaxed) +
                                                     atomic_load_explicit(&ctx->png_cap_skipped, memory_order_relaxed)) : 0ull;
}

void xnThumbDestroy(XnThumbCtx *ctx) {
  if (!ctx) return;
  @autoreleasepool {
    if (ctx->submit_lock) {
      [ctx->submit_lock lock];
      ctx->closing = YES;
      [ctx->submit_lock unlock];
    }
    long wait_rc = 0;
    if (ctx->inflight_grp) {
      wait_rc = dispatch_group_wait(ctx->inflight_grp, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
    }
    if (wait_rc != 0) {
      // Bounded shutdown: never hang forever, never race fclose against a late post_q drain,
      // and never UAF ctx if a wedged GPU/post_q task still references ctx.
      fprintf(stderr, "[xn_thumb] WARN: destroy timed out with in-flight GPU/post_q work; skipping close/free to avoid UAF\n");
      return;
    }
    if (ctx->post_q) {
      // Bounded final tail flush + close on post_q (never unconditional dispatch_sync).
      // close_state CAS (0->1 right before fclose, 0->2 on destroy timeout) cancels late
      // fclose even if fflush/fsync stalls past the 3s timeout.
      dispatch_semaphore_t close_sem = dispatch_semaphore_create(0);
      dispatch_async(ctx->post_q, ^{
        xnThumbDrainReady(ctx);
        xnThumbEmitMainStream(ctx, 1);
        if (ctx->thumbs_fp && atomic_load_explicit(&ctx->close_state, memory_order_acquire) == 0) {
          int cerr = 0;
          if (fflush(ctx->thumbs_fp) != 0) cerr = 1;
          if (fsync(fileno(ctx->thumbs_fp)) != 0) cerr = 1;
          int expected = 0;
          if (atomic_compare_exchange_strong_explicit(&ctx->close_state, &expected, 1,
                                                      memory_order_acq_rel, memory_order_acquire)) {
            if (fclose(ctx->thumbs_fp) != 0) cerr = 1;
            ctx->thumbs_fp = NULL;
          }
          if (cerr) {
            atomic_fetch_add_explicit(&ctx->thumbs_write_errors, 1u, memory_order_relaxed);
            fprintf(stderr, "[xn_thumb] WARN: final flush/fsync/close failed on %s\n", ctx->thumbs_path);
          }
        }
        dispatch_semaphore_signal(close_sem);
      });
      if (dispatch_semaphore_wait(close_sem, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC)) != 0) {
        int expected = 0;
        int cancelled = atomic_compare_exchange_strong_explicit(&ctx->close_state, &expected, 2,
                                                                memory_order_acq_rel, memory_order_acquire);
        fprintf(stderr, "[xn_thumb] WARN: destroy final flush/close timed out on post_q (%s); skipping free to avoid UAF\n",
                cancelled ? "close cancelled" : "fclose already in progress");
        return;
      }
    } else if (ctx->thumbs_fp) {
      int cerr = 0;
      if (fflush(ctx->thumbs_fp) != 0) cerr = 1;
      if (fsync(fileno(ctx->thumbs_fp)) != 0) cerr = 1;
      if (fclose(ctx->thumbs_fp) != 0) cerr = 1;
      ctx->thumbs_fp = NULL;
      if (cerr) {
        atomic_fetch_add_explicit(&ctx->thumbs_write_errors, 1u, memory_order_relaxed);
        fprintf(stderr, "[xn_thumb] WARN: destroy fallback flush/fsync/close failed on %s\n", ctx->thumbs_path);
      }
    }
    gfxFlashRingDestroy(&ctx->ring);
    for (int i = 0; i < XN_THUMB_RING_SLOTS; i++) {
      ctx->ring_buf[i] = nil;
      ctx->slot_done[i].cap_buf = nil;
    }
    ctx->fullres_buf = nil;
    ctx->submit_lock = nil;
    ctx->slot_sem = nil;
    ctx->post_q = nil;
    ctx->inflight_grp = nil;
    ctx->pso = nil;
    ctx->cmdq = nil;
    ctx->dev = nil;
    free(ctx);
  }
}

static id<MTLTexture> make_test_bgra_tex(id<MTLDevice> dev, uint32_t w, uint32_t h,
                                         const uint8_t *bgra) {
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                width:w height:h mipmapped:NO];
  td.storageMode = MTLStorageModeShared;
  td.usage = MTLTextureUsageShaderRead;
  id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
  if (tex && bgra) {
    [tex replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:bgra bytesPerRow:w * 4u];
  }
  return tex;
}

static id<MTLTexture> make_test_fp16_tex(id<MTLDevice> dev, uint32_t w, uint32_t h,
                                         uint32_t nan_count) {
  MTLTextureDescriptor *fd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                                                                                width:w height:h mipmapped:NO];
  fd.storageMode = MTLStorageModeShared;
  fd.usage = MTLTextureUsageShaderRead;
  id<MTLTexture> tex = [dev newTextureWithDescriptor:fd];
  uint16_t *fp16 = (uint16_t *)malloc((size_t)w * h * 8u);
  if (!tex || !fp16) { free(fp16); return nil; }
  for (size_t i = 0; i < (size_t)w * h; i++) {
    fp16[i * 4 + 0] = 0x3800u; // 0.5f
    fp16[i * 4 + 1] = 0x3800u;
    fp16[i * 4 + 2] = 0x3800u;
    fp16[i * 4 + 3] = 0x3C00u; // 1.0f
  }
  for (uint32_t i = 0; i < nan_count && i < w * h; i++) {
    fp16[i * 4u] = (i & 1u) ? 0x7C00u : 0x7E00u; // alternating qNaN / +Inf
  }
  [tex replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:fp16 bytesPerRow:w * 8u];
  free(fp16);
  return tex;
}

int xnThumbRunSelfTest(void *mtl_device, const char *out_dir) {
  if (!mtl_device || !out_dir || !*out_dir) return 2;
  @autoreleasepool {
    id<MTLDevice> dev = (__bridge id<MTLDevice>)mtl_device;
    mkdir(out_dir, 0755);
    char tpath[512], edir[512];
    int tn = snprintf(tpath, sizeof tpath, "%s/thumbs.bin", out_dir);
    int en = snprintf(edir, sizeof edir, "%s/events", out_dir);
    if (tn < 0 || (size_t)tn >= sizeof tpath || en < 0 || (size_t)en >= sizeof edir) return 2;
    mkdir(edir, 0755);

    XnThumbCtx *ctx = xnThumbCreate((__bridge void *)dev, tpath, edir);
    if (!ctx) { fprintf(stderr, "[thumb-self-test] FAIL: xnThumbCreate failed\n"); return 1; }

    const uint32_t W = 320u, H = 180u;
    uint8_t *clean = (uint8_t *)malloc((size_t)W * H * 4u);
    uint8_t *flash = (uint8_t *)malloc((size_t)W * H * 4u);
    uint8_t *neon  = (uint8_t *)malloc((size_t)W * H * 4u);
    uint8_t *black = (uint8_t *)calloc((size_t)W * H * 4u, 1u);
    if (!clean || !flash || !neon || !black) {
      free(clean); free(flash); free(neon); free(black);
      xnThumbDestroy(ctx);
      return 1;
    }
    for (uint32_t y = 0; y < H; y++) {
      for (uint32_t x = 0; x < W; x++) {
        uint8_t v = ((x / 8u + y / 8u) & 1u) ? 140u : 110u;
        size_t o = ((size_t)y * W + x) * 4u;
        clean[o + 0] = v; clean[o + 1] = v; clean[o + 2] = v; clean[o + 3] = 255u;
      }
    }
    memcpy(flash, clean, (size_t)W * H * 4u);
    for (uint32_t y = 60u; y < 100u; y++) {
      for (uint32_t x = 120u; x < 160u; x++) {
        size_t o = ((size_t)y * W + x) * 4u;
        flash[o + 0] = 0; flash[o + 1] = 0; flash[o + 2] = 0; flash[o + 3] = 255u;
      }
    }
    memcpy(neon, clean, (size_t)W * H * 4u);
    for (uint32_t y = 40u; y < 120u; y++) {
      for (uint32_t x = 80u; x < 180u; x++) {
        size_t o = ((size_t)y * W + x) * 4u;
        neon[o + 0] = 240u; neon[o + 1] = 10u; neon[o + 2] = 240u; neon[o + 3] = 255u;
      }
    }

    id<MTLTexture> tex_clean = make_test_bgra_tex(dev, W, H, clean);
    id<MTLTexture> tex_flash = make_test_bgra_tex(dev, W, H, flash);
    id<MTLTexture> tex_neon  = make_test_bgra_tex(dev, W, H, neon);
    id<MTLTexture> tex_black = make_test_bgra_tex(dev, W, H, black);
    id<MTLTexture> tex_nan   = make_test_fp16_tex(dev, W, H, 16u);
    id<MTLTexture> tex_1x1   = make_test_fp16_tex(dev, 1u, 1u, 1u);
    id<MTLTexture> tex_64x36 = make_test_fp16_tex(dev, 64u, 36u, 1u);
    if (!tex_clean || !tex_flash || !tex_neon || !tex_black || !tex_nan || !tex_1x1 || !tex_64x36) {
      free(clean); free(flash); free(neon); free(black);
      xnThumbDestroy(ctx);
      return 1;
    }

    // 13-frame sequence: f=1..11 standard detectors + f=12 (1x1 1 NaN) + f=13 (64x36 1 NaN).
    id<MTLTexture> seq[13] = {
      tex_clean, tex_clean, tex_clean, tex_clean,
      tex_flash, // f=5: 1-frame localized flash (caught at f=7; the delayed flag is written into the main thumbs.bin)
      tex_clean, tex_clean,
      tex_nan,   // f=8: 16 NaN/Inf texels on RGBA16Float
      tex_neon,  // f=9: neon magenta block
      tex_black, // f=10: all-black after gameplay
      tex_clean, // f=11: next full-res PNG capture after f10 (and queued hits)
      tex_1x1,   // f=12: 1x1 with 1 NaN -> must report nan_inf_count == 1
      tex_64x36, // f=13: 64x36 with 1 NaN -> must report nan_inf_count == 1
    };
    for (uint32_t i = 0; i < 13u; i++) {
      GfxThumbFrameMeta m;
      memset(&m, 0, sizeof m);
      m.frame_id = (uint64_t)(i + 1u);
      m.displayed_frame_id = (uint64_t)(i + 1u);
      m.ticket = (uint64_t)(i + 100u);
      m.draws = 100u;
      m.flags = (i == 7u || i >= 11u) ? GFX_THUMB_FLAG_HDR : 0u;
      m.summary.frames_submitted = m.frame_id;
      m.summary.frames_displayed = m.displayed_frame_id;
      xnThumbSubmitAsync(ctx, (__bridge void *)seq[i], &m, NULL, NULL);
      // Flush mid-stream without the 2-frame delayed tail, so that the non-blocking 4-slot ring never drops and the delayed DETECTOR_HIT flag reaches
      // the main thumbs.bin.
      xnThumbFlush(ctx, 0);
    }

    xnThumbFlush(ctx, 1);
    uint64_t dn = 0, ev = 0, pngs = 0, drops = 0, werr = 0, cskip = 0;
    xnThumbStats(ctx, &dn, &ev, &pngs, &drops, &werr, &cskip);
    xnThumbDestroy(ctx);
    free(clean); free(flash); free(neon); free(black);

    int fail = 0;
    if (dn != 13u || ev != 6u || pngs < 4u || drops != 0u || werr != 0u) {
      fprintf(stderr, "[thumb-self-test] FAIL stats: frames=%llu events=%llu pngs=%llu drops=%llu werr=%llu\n",
              (unsigned long long)dn, (unsigned long long)ev, (unsigned long long)pngs,
              (unsigned long long)drops, (unsigned long long)werr);
      fail++;
    }
    FILE *fp = fopen(tpath, "rb");
    GfxThumbFileHeader fh;
    if (!fp || gfxThumbReadFileHeader(fp, &fh) != 0) {
      fprintf(stderr, "[thumb-self-test] FAIL: invalid XNTB header in %s\n", tpath);
      if (fp) fclose(fp);
      return 1;
    }
    uint8_t *ycbcr = (uint8_t *)malloc(GFX_THUMB_PIXELS_BYTES);
    for (uint32_t i = 0; i < 13u; i++) {
      GfxThumbFrameHeader rh;
      if (gfxThumbReadRecord(fp, &rh, ycbcr) != 0 || rh.frame_id != (uint64_t)(i + 1u)) {
        fprintf(stderr, "[thumb-self-test] FAIL: record %u unreadable/mismatch\n", i + 1u);
        fail++; break;
      }
      if (i == 0u && (rh.mean_luma < 115.0f || rh.mean_luma > 135.0f || rh.nan_inf_count != 0u || rh.saturated_frac > 0.001f)) {
        fprintf(stderr, "[thumb-self-test] FAIL f1 clean: luma=%.2f nan=%u sat=%.5f\n",
                rh.mean_luma, rh.nan_inf_count, rh.saturated_frac);
        fail++;
      }
      if (i == 4u && (rh.flags & GFX_THUMB_FLAG_DETECTOR_HIT) == 0u) {
        fprintf(stderr, "[thumb-self-test] FAIL f5 flash missing DETECTOR_HIT flag in main thumbs.bin (flags=0x%x)\n", rh.flags);
        fail++;
      }
      if (i == 7u && rh.nan_inf_count != 16u) {
        fprintf(stderr, "[thumb-self-test] FAIL f8 nan_inf expected 16, got %u\n", rh.nan_inf_count);
        fail++;
      }
      if (i == 8u && rh.saturated_frac <= 0.05f) {
        fprintf(stderr, "[thumb-self-test] FAIL f9 neon expected >0.05, got %.5f\n", rh.saturated_frac);
        fail++;
      }
      if (i == 9u && rh.mean_luma >= 1.0f) {
        fprintf(stderr, "[thumb-self-test] FAIL f10 black expected <1.0, got %.2f\n", rh.mean_luma);
        fail++;
      }
      if (i == 11u && rh.nan_inf_count != 1u) {
        fprintf(stderr, "[thumb-self-test] FAIL f12 1x1 nan_inf expected 1 (no inflation), got %u\n", rh.nan_inf_count);
        fail++;
      }
      if (i == 12u && rh.nan_inf_count != 1u) {
        fprintf(stderr, "[thumb-self-test] FAIL f13 64x36 nan_inf expected 1 (no inflation), got %u\n", rh.nan_inf_count);
        fail++;
      }
    }
    free(ycbcr);
    fclose(fp);

    // Also verify frame_id == 0 PNG scheduling & strict <= 16 PNG cap on a small secondary context.
    {
      char sdir[512];
      snprintf(sdir, sizeof sdir, "%s/events_f0_cap", out_dir);
      mkdir(sdir, 0755);
      XnThumbCtx *c2 = xnThumbCreate((__bridge void *)dev, NULL, sdir);
      if (!c2) {
        fprintf(stderr, "[thumb-self-test] FAIL: secondary ctx create\n");
        fail++;
      } else {
        for (uint64_t k = 0; k < 20u; k++) {
          GfxThumbFrameMeta m;
          memset(&m, 0, sizeof m);
          m.frame_id = k; // starts at frame_id == 0
          m.displayed_frame_id = k;
          m.draws = 100u;
          xnThumbSubmitAsync(c2, (__bridge void *)tex_nan, &m, NULL, NULL);
          xnThumbFlush(c2, 0);
        }
        xnThumbFlush(c2, 1);
        uint64_t f2 = 0, e2 = 0, p2 = 0, d2 = 0, w2 = 0, cs2 = 0;
        xnThumbStats(c2, &f2, &e2, &p2, &d2, &w2, &cs2);
        xnThumbDestroy(c2);
        char f0png[576], f17png[576];
        snprintf(f0png, sizeof f0png, "%s/event_f1_after_0.png", sdir);
        snprintf(f17png, sizeof f17png, "%s/event_f17_after_16.png", sdir);
        if (access(f0png, R_OK) != 0 || access(f17png, F_OK) == 0 ||
            p2 != XN_THUMB_MAX_FULLRES || cs2 == 0u || w2 != 0u) {
          fprintf(stderr, "[thumb-self-test] FAIL f0/cap check: pngs=%llu cap_skip=%llu werr=%llu f0png=%d f17png=%d\n",
                  (unsigned long long)p2, (unsigned long long)cs2, (unsigned long long)w2,
                  access(f0png, R_OK), access(f17png, F_OK));
          fail++;
        }
      }
    }

    // Verify invalid/symlink events_dir fails closed BEFORE opening/truncating an existing thumbs.bin.
    {
      char keep_t[576], sym_e[576];
      snprintf(keep_t, sizeof keep_t, "%s/preserve_thumbs.bin", out_dir);
      snprintf(sym_e, sizeof sym_e, "%s/symlink_events_dir", out_dir);
      unlink(sym_e);
      static const char kSentinel[] = "KEEP_EXISTING_THUMBS_BYTES";
      FILE *kf = fopen(keep_t, "wb");
      if (kf) { fwrite(kSentinel, 1, sizeof kSentinel - 1u, kf); fclose(kf); }
      if (symlink(edir, sym_e) == 0) {
        XnThumbCtx *bad = xnThumbCreate((__bridge void *)dev, keep_t, sym_e);
        char rb[64] = {0};
        size_t rn = 0;
        FILE *rf = fopen(keep_t, "rb");
        if (rf) { rn = fread(rb, 1, sizeof rb - 1u, rf); fclose(rf); }
        if (bad != NULL || rn != sizeof kSentinel - 1u || memcmp(rb, kSentinel, sizeof kSentinel - 1u) != 0) {
          fprintf(stderr, "[thumb-self-test] FAIL: invalid events_dir truncated/corrupted existing thumbs.bin (bad=%p rn=%zu)\n",
                  (void *)bad, rn);
          if (bad) xnThumbDestroy(bad);
          fail++;
        }
        unlink(sym_e);
      }
      unlink(keep_t);
    }

    const char *req_files[6] = {
      "event_f5_flash.json",
      "event_f5_flash_thumbs.bin",
      "event_f8_nan_inf.json",
      "event_f9_neon.json",
      "event_f10_black.json",
      "event_f11_after_10.png",
    };
    for (int i = 0; i < 6; i++) {
      char p[576];
      snprintf(p, sizeof p, "%s/%s", edir, req_files[i]);
      if (access(p, R_OK) != 0) {
        fprintf(stderr, "[thumb-self-test] FAIL: missing event artifact %s\n", p);
        fail++;
      } else if (i == 5) {
        FILE *pf = fopen(p, "rb");
        uint8_t sig[8] = {0};
        static const uint8_t kPngSig[8] = {0x89u, 'P', 'N', 'G', 0x0Du, 0x0Au, 0x1Au, 0x0Au};
        if (!pf || fread(sig, 1, 8, pf) != 8 || memcmp(sig, kPngSig, 8) != 0) {
          fprintf(stderr, "[thumb-self-test] FAIL: invalid PNG signature in %s\n", p);
          fail++;
        }
        if (pf) fclose(pf);
      }
    }
    printf("[thumb-self-test] %s (frames=%llu events=%llu fullres_pngs=%llu drops=%llu werr=%llu)\n",
           fail ? "FAIL" : "PASS", (unsigned long long)dn, (unsigned long long)ev,
           (unsigned long long)pngs, (unsigned long long)drops, (unsigned long long)werr);
    return fail ? 1 : 0;
  }
}
