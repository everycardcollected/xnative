// How the FPS overlay looks. Included once by xnative_window.m, which says what the two functions at the end must do.
// A small dark pill at the upper right, below the game's wanted stars: the game's own FPS, and with frame generation what reaches the screen to the
// left of it, behind a thin line. The own FPS is always the number at the right, so it never moves: not when frame generation starts, pauses or
// stops, and not when the pill is opened (debug mode) and grows down and to the left into a panel. Only the own FPS has a colour: yellow below
// XN_LOOK_SLOW. In between (medium mode) the pill has a second line: the names of the upscaler and of frame generation at the left, the milliseconds
// under the own FPS.
// Clear of what the game shows: bars at the upper left, compass, stars, map, subtitles. All sizes are for a window 1080 high.
enum { XN_LOOK_SLOW = 25 };   // FPS
enum { XN_LOOK_RIGHT = 30, XN_LOOK_TOP = 104, XN_LOOK_PILL = 38, XN_LOOK_PAD = 16, XN_LOOK_UNIT = 5, XN_LOOK_GAP = 12, XN_LOOK_MORE = 20, XN_LOOK_W = 330, XN_LOOK_SIDE = 16, XN_LOOK_ROW = 24, XN_LOOK_LINE = 19,
       XN_LOOK_H = XN_LOOK_PILL + 10 + 14 * XN_LOOK_ROW + 3 * XN_LOOK_LINE + XN_LOOK_ROW + 12 };   // 14: the rows of kXnHudRoom
typedef struct { NSFont *num, *made, *unit, *row, *foot; CGFloat wfps, wfg; } XnLook;
static NSFont *xnLookRound(NSFont *f) {
  NSFontDescriptor *d = [f.fontDescriptor fontDescriptorWithDesign:NSFontDescriptorSystemDesignRounded];
  return (d ? [NSFont fontWithDescriptor:d size:f.pointSize] : nil) ?: f;
}
static const XnLook *xnLook(void) {   // main thread
  static XnLook l;
  if (l.num) return &l;
  l.num = xnLookRound(xnHudFont(25, NSFontWeightBold));
  l.made = xnLookRound(xnHudFont(25, NSFontWeightMedium));
  l.unit = xnLookRound(xnHudFont(12, NSFontWeightSemibold));
  l.row = xnHudFont(15, NSFontWeightMedium);
  l.foot = xnHudFont(13, NSFontWeightMedium);
  l.wfps = xnHudMeasure(@"FPS", l.unit);
  l.wfg = xnHudMeasure(@"FG", l.unit);
  return &l;
}
// A number with its unit. Room for two digits, or for three: a number between 0 and 99 never changes the pill's width.
static CGFloat xnLookNumber(unsigned v, NSFont *f, CGFloat unit) { return xnHudMeasure(v > 99 ? @"888" : @"88", f) + XN_LOOK_UNIT + unit; }
static CGFloat xnLookOwn(unsigned real) { return xnLookNumber(real, xnLook()->num, xnLook()->wfps); }
static CGFloat xnLookMade(unsigned fps) { return xnLookNumber(fps, xnLook()->made, xnLook()->wfg) + 2 * XN_LOOK_GAP + 1; }   // with the thin line
// Frame generation on: the panel has one more line, under the number, with the names. It stays there while frame generation pauses, or the panel would jump.
static CGFloat xnLookNames(const XnHud *h) { return h->fg ? XN_LOOK_LINE : 0; }
// Its pictures reach the screen. While they don't its place stays, with a dash.
static BOOL xnLookShown(const XnHud *h) { return h->fg && h->made && h->now.fps; }
// The second line. The dash above already says that frame generation pauses: the names, and the width with them, stay.
static NSString *xnLookNamed(const XnHud *h) { return [h->state stringByReplacingOccurrencesOfString:@" paused" withString:@""] ?: @""; }
static NSString *xnLookMs(const XnHud *h) { const unsigned t = xnHudMs10(h->now.ms); return t ? [NSString stringWithFormat:@"%u.%u ms", t / 10, t % 10] : @"– ms"; }
static CGFloat xnLookPill(const XnHud *h, unsigned real, unsigned fps) {   // its width
  CGFloat w = xnLookOwn(real) + (h->fg ? xnLookMade(fps) : 0);
  if (h.mode == XN_HUD_MEDIUM) w = MAX(w, xnHudMeasure(xnLookNamed(h), xnLook()->foot) + 16 + xnHudMeasure(@"88.8 ms", xnLook()->foot));   // 100 ms and more go into the 16
  return 2 * XN_LOOK_PAD + w;
}
static NSSize xnLookSize(const XnHud *h) {   // all it may ever draw on; what is not drawn on is clear
  return h.mode == XN_HUD_DETAILED ? NSMakeSize(XN_LOOK_W, XN_LOOK_H + xnLookNames(h)) : NSMakeSize(xnLookPill(h, 999, 999), XN_LOOK_PILL + (h.mode == XN_HUD_MEDIUM ? XN_LOOK_MORE : 0));
}
static void xnLookText(NSString *s, CGFloat x, CGFloat base, NSFont *f, NSColor *c) {   // base: the line the letters stand on
  [s drawAtPoint:NSMakePoint(x, base - f.ascender) withAttributes:@{NSFontAttributeName:f, NSForegroundColorAttributeName:c}];
}
static void xnLookRight(NSString *s, CGFloat right, CGFloat base, NSFont *f, NSColor *c) { xnLookText(s, right - [s sizeWithAttributes:@{NSFontAttributeName:f}].width, base, f, c); }

static NSRect xnHudLookFrame(const XnHud *h, NSSize view) {
  const NSSize s = xnLookSize(h);
  // A small window: letters one can still read, never out of it. Both modes have the same scale, so the number does not move when the panel opens.
  const CGFloat k = MIN(MAX(view.height / 1080, 0.7), MIN(view.width / (XN_LOOK_W + 2 * XN_LOOK_RIGHT), view.height / (XN_LOOK_TOP + XN_LOOK_H + xnLookNames(h) + 8)));
  const CGFloat w = ceil(s.width * k), t = round(s.height * k);
  return NSMakeRect(view.width - round(XN_LOOK_RIGHT * k) - w, view.height - round(XN_LOOK_TOP * k) - t, w, t);
}
static void xnHudLookDraw(const XnHud *h, NSSize size) {
  const XnLook *l = xnLook();
  const NSSize s = xnLookSize(h);
  NSAffineTransform *tr = [NSAffineTransform transform];
  [tr scaleXBy:size.width / s.width yBy:size.height / s.height];
  [tr concat];
  const BOOL open = h.mode == XN_HUD_DETAILED;
  const unsigned real = xnHudClampCount(h->now.real ? h->now.real : h->fg ? 0 : h->now.fps);   // the game's own pictures, without those made in between
  const unsigned fps = xnLookShown(h) ? xnHudClampCount(h->now.fps) : 0;   // counted on the screen, not the game's times two
  const CGFloat ground = open ? s.width : xnLookPill(h, real, fps);
  NSBezierPath *g = [NSBezierPath bezierPathWithRoundedRect:NSInsetRect(NSMakeRect(s.width - ground, 0, ground, s.height), 0.5, 0.5) xRadius:18.5 yRadius:18.5];
  [[NSColor colorWithSRGBRed:10 / 255.0 green:12 / 255.0 blue:16 / 255.0 alpha:open ? 0.88 : 0.78] setFill];
  [g fill];
  [[NSColor colorWithWhite:1 alpha:0.13] setStroke];
  [g stroke];
  NSColor *plain = [NSColor colorWithWhite:1 alpha:0.96], *dim = [NSColor colorWithWhite:1 alpha:0.7], *faint = [NSColor colorWithWhite:1 alpha:0.13];
  NSColor *blue = xnHudColor(0x8fd3ff), *amber = xnHudColor(0xffc861), *mint = xnHudColor(0x6ee7b7), *red = xnHudColor(0xff8a7d);

  const CGFloat base = 28, x = s.width - XN_LOOK_PAD, own = x - xnLookOwn(real), line = own - XN_LOOK_GAP - 1;   // base: the digits stand in the middle of the pill
  xnLookRight(@"FPS", x, base, l->unit, dim);
  xnLookRight(real ? [NSString stringWithFormat:@"%u", real] : @"–", x - l->wfps - XN_LOOK_UNIT, base, l->num, real && real < XN_LOOK_SLOW ? amber : plain);
  if (h->fg) {
    [[NSColor colorWithWhite:1 alpha:0.2] setFill];
    NSRectFillUsingOperation(NSMakeRect(line, 11, 1, XN_LOOK_PILL - 22), NSCompositingOperationSourceOver);
    xnLookRight(@"FG", line - XN_LOOK_GAP, base, l->unit, fps ? mint : dim);
    xnLookRight(fps ? [NSString stringWithFormat:@"%u", fps] : @"–", line - XN_LOOK_GAP - l->wfg - XN_LOOK_UNIT, base, l->made, fps ? plain : dim);
  }
  if (h.mode == XN_HUD_MEDIUM) {
    xnLookText(xnLookNamed(h), s.width - ground + XN_LOOK_PAD, base + XN_LOOK_MORE - 1, l->foot, dim);
    xnLookRight(xnLookMs(h), x, base + XN_LOOK_MORE - 1, l->foot, dim);
  }
  if (!open) return;

  const CGFloat left = XN_LOOK_SIDE, right = s.width - XN_LOOK_SIDE;
  const unsigned ms10 = xnHudMs10(h->now.ms);
  NSString *ms = ms10 ? [NSString stringWithFormat:@"%u.%u ms a frame", ms10 / 10, ms10 % 10] : @"– ms a frame";
  if (h->fg) ms = [ms stringByReplacingOccurrencesOfString:@" a frame" withString:@""];   // the room is the second number's
  xnLookText(ms, left, base - 2.5, l->row, dim);
  NSMutableParagraphStyle *cut = [NSMutableParagraphStyle new];
  cut.lineBreakMode = NSLineBreakByTruncatingTail;
  if (h->fg && h->state) xnLookText(h->state, left, XN_LOOK_PILL + 10, l->foot, blue);
  CGFloat y = XN_LOOK_PILL + xnLookNames(h);   // the upper edge of the next row
  for (int i = 0; i < XN_HUD_BLOCKS; i++) {
    const XnHudBlock *b = &h->panel.b[i];
    [faint setFill];
    NSRectFillUsingOperation(NSMakeRect(left, i ? y + 9 : y, right - left, 1), NSCompositingOperationSourceOver);
    y += i ? XN_LOOK_LINE : 10;
    for (int r = 0; r < b->n; r++) {
      const XnHudRow *w = &b->r[r];
      const CGFloat ry = y + r * XN_LOOK_ROW, in = i == XN_HUD_CHIP && r ? 14 : 0;   // the chip's parts stand in a little
      NSString *v = @(w->value);
      NSColor *c = w->tone == XN_HUD_BAD ? red : w->tone == XN_HUD_WARN ? amber : w->tone == XN_HUD_NOTE ? blue : plain;
      xnLookRight(v, right, ry + 17, l->row, c);
      const CGFloat room = right - left - in - (v.length ? [v sizeWithAttributes:@{NSFontAttributeName:l->row}].width + 8 : 0);
      [@(w->label) drawInRect:NSMakeRect(left + in, ry + 17 - l->row.ascender, room, XN_LOOK_ROW)
               withAttributes:@{NSFontAttributeName:l->row, NSForegroundColorAttributeName:w->tone == XN_HUD_PLAIN ? dim : c, NSParagraphStyleAttributeName:cut}];
    }
    y += kXnHudRoom[i] * XN_LOOK_ROW;
  }
  xnLookText(h->said ?: @"B saves a bug report", left, y + 16, l->foot, h->said ? plain : [NSColor colorWithWhite:1 alpha:0.55]);
  if (h->state && !h->said && !h->fg) xnLookRight(h->state, right, y + 16, l->foot, h->tag ? blue : dim);
}
