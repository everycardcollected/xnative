// xn_launcher_look.inc: the look of the launcher window: the side panel with its picture sizes, Play, switches, choices and cards. Views only, no settings.
// Included once by xnative_launcher.m.
enum { kSideWidth = 340, kFormWidth = 508, kRowHeight = 44 };

// Readable on the light and on the dark form.
static NSColor *xlPair(int light, int dark) {
  return [NSColor colorWithName:nil dynamicProvider:^NSColor *(NSAppearance *a) {
    return xlRGB([[a bestMatchFromAppearancesWithNames:@[NSAppearanceNameAqua, NSAppearanceNameDarkAqua]] isEqual:NSAppearanceNameDarkAqua] ? dark : light);
  }];
}
static NSColor *xlWarn(void) { return xlPair(0xA84300, 0xFFB38A); }

static NSTextField *xlText(NSString *s, CGFloat size, NSFontWeight w, NSColor *c) {
  NSTextField *t = [NSTextField labelWithString:s];
  t.font = [NSFont systemFontOfSize:size weight:w];
  t.textColor = c;
  return t;
}

static NSTextField *xlWrap(CGFloat size, NSColor *c, CGFloat width) {
  NSTextField *t = [NSTextField wrappingLabelWithString:@""];
  t.font = [NSFont systemFontOfSize:size];
  t.textColor = c;
  t.selectable = NO;
  t.preferredMaxLayoutWidth = width;
  return t;
}

static NSStackView *xlColumn(NSArray<NSView *> *v, CGFloat gap) {
  NSStackView *s = [NSStackView stackViewWithViews:v];
  s.orientation = NSUserInterfaceLayoutOrientationVertical;
  s.alignment = NSLayoutAttributeLeading;
  s.spacing = gap;
  return s;
}

// The output frame with the part the game really renders filled in, to scale. A second frame behind it stands for
// frame generation.
@interface XlFrameView : NSView
@property(nonatomic) CGFloat fraction;   // rendered height / output height; animatable
@property(nonatomic, copy) NSString *renderText, *outputText;
@property(nonatomic) BOOL generated;
@end

@implementation XlFrameView
+ (id)defaultAnimationForKey:(NSAnimatablePropertyKey)key {
  return [key isEqualToString:@"fraction"] ? [CABasicAnimation animation] : [super defaultAnimationForKey:key];
}
- (NSSize)intrinsicContentSize { return NSMakeSize(kSideWidth - 48, 178); }
- (void)setFraction:(CGFloat)f { _fraction = f; self.needsDisplay = YES; }
- (void)setGenerated:(BOOL)g { _generated = g; self.needsDisplay = YES; }
- (void)drawRect:(NSRect)dirty {
  (void)dirty;
  const CGFloat dx = 14, dy = 20, w = self.bounds.size.width - (_generated ? dx : 0) - 1, h = round(w * 9 / 16);
  NSRect out = NSMakeRect(0.5, 0.5, w, h);
  if (_generated) {
    NSBezierPath *g = [NSBezierPath bezierPathWithRoundedRect:NSOffsetRect(out, dx, dy) xRadius:7 yRadius:7];
    [[xlSignal() colorWithAlphaComponent:0.45] setStroke];
    const CGFloat dash[] = {3, 3};
    [g setLineDash:dash count:2 phase:0];
    [g stroke];
    [@"Generated frame" drawAtPoint:NSMakePoint(dx + 10, NSMaxY(out) + 3)
                     withAttributes:@{NSFontAttributeName: [NSFont systemFontOfSize:11 weight:NSFontWeightMedium], NSForegroundColorAttributeName: xlSignal()}];
  }
  NSBezierPath *o = [NSBezierPath bezierPathWithRoundedRect:out xRadius:7 yRadius:7];
  [xlRGB(0x1A222B) setFill];
  [o fill];
  [NSGraphicsContext saveGraphicsState];
  [o addClip];
  NSRect in = NSMakeRect(out.origin.x, out.origin.y, w * _fraction, h * _fraction);
  [[xlSignal() colorWithAlphaComponent:0.20] setFill];
  NSRectFillUsingOperation(in, NSCompositingOperationSourceOver);
  [NSGraphicsContext restoreGraphicsState];
  [xlOnInk(0.28) setStroke];
  [o stroke];
  // The green edge follows the frame's rounded corners where the two meet.
  [NSGraphicsContext saveGraphicsState];
  [NSBezierPath clipRect:NSMakeRect(0, 0, NSMaxX(in) + 0.75, NSMaxY(in) + 0.75)];
  [xlSignal() setStroke];
  o.lineWidth = 1.5;
  [o stroke];
  [o addClip];
  NSBezierPath *i = [NSBezierPath bezierPathWithRect:in];
  i.lineWidth = 1.5;
  if (_fraction < 0.98) [i stroke];
  [NSGraphicsContext restoreGraphicsState];
  NSDictionary *big = @{NSFontAttributeName: [NSFont monospacedDigitSystemFontOfSize:28 weight:NSFontWeightSemibold], NSForegroundColorAttributeName: xlSignal()};
  NSDictionary *small = @{NSFontAttributeName: [NSFont monospacedDigitSystemFontOfSize:13 weight:NSFontWeightMedium], NSForegroundColorAttributeName: xlOnInk(0.75)};
  [_renderText drawAtPoint:NSMakePoint(11, 8) withAttributes:big];
  if (_fraction < 0.98) {
    NSSize s = [_outputText sizeWithAttributes:small];
    [_outputText drawAtPoint:NSMakePoint(w - s.width - 9, h - s.height - 7) withAttributes:small];
  }
}
- (BOOL)isAccessibilityElement { return YES; }
- (NSAccessibilityRole)accessibilityRole { return NSAccessibilityImageRole; }
- (NSString *)accessibilityLabel {
  return [NSString stringWithFormat:@"The game renders at %@ and is shown at %@%@", _renderText, _outputText, _generated ? @", with generated frames" : @""];
}
@end

@interface XlPlayButton : NSButton
@end
@implementation XlPlayButton
- (NSSize)intrinsicContentSize { return NSMakeSize(kSideWidth - 48, 46); }
- (NSRect)focusRingMaskBounds { return self.bounds; }
- (void)drawFocusRingMask { [[NSBezierPath bezierPathWithRoundedRect:self.bounds xRadius:12 yRadius:12] fill]; }
- (void)drawRect:(NSRect)dirty {
  (void)dirty;
  NSColor *bg = !self.enabled ? xlOnInk(0.10) : self.highlighted ? [xlSignal() blendedColorWithFraction:0.22 ofColor:NSColor.blackColor] : xlSignal();
  [bg setFill];
  [[NSBezierPath bezierPathWithRoundedRect:self.bounds xRadius:12 yRadius:12] fill];
  NSDictionary *a = @{NSFontAttributeName: [NSFont systemFontOfSize:16 weight:NSFontWeightSemibold],
                      NSForegroundColorAttributeName: self.enabled ? xlInk() : xlOnInk(0.45)};
  NSSize s = [self.title sizeWithAttributes:a];
  [self.title drawAtPoint:NSMakePoint(NSMidX(self.bounds) - s.width / 2, NSMidY(self.bounds) - s.height / 2) withAttributes:a];
}
@end

// An on/off switch. The system one turns grey whenever the window is not in front, which makes on look like off.
@interface XlSwitch : NSButton
@end
@implementation XlSwitch
- (NSSize)intrinsicContentSize { return NSMakeSize(38, 22); }
- (NSBezierPath *)track { return [NSBezierPath bezierPathWithRoundedRect:self.bounds xRadius:self.bounds.size.height / 2 yRadius:self.bounds.size.height / 2]; }
- (NSRect)focusRingMaskBounds { return self.bounds; }
- (void)drawFocusRingMask { [self.track fill]; }
- (void)drawRect:(NSRect)dirty {
  (void)dirty;
  const BOOL on = self.state == NSControlStateValueOn;
  const CGFloat d = self.bounds.size.height - 4;
  [on ? xlSignal() : [NSColor.labelColor colorWithAlphaComponent:0.22] setFill];
  [self.track fill];
  if (self.highlighted) {
    [[NSColor.blackColor colorWithAlphaComponent:0.15] setFill];
    [self.track fill];
  }
  [on ? xlInk() : NSColor.whiteColor setFill];
  [[NSBezierPath bezierPathWithOvalInRect:NSMakeRect(on ? self.bounds.size.width - d - 2 : 2, 2, d, d)] fill];
}
@end

// A row of choices with the chosen one in the Play colour, in front or not. Clicks, keys and accessibility are the
// system's; all segments are equally wide so that what is drawn is what is hit.
@interface XlChoice : NSSegmentedControl
@end
@implementation XlChoice
- (void)drawRect:(NSRect)dirty {
  (void)dirty;
  const NSInteger n = self.segmentCount;
  const NSRect b = NSInsetRect(self.bounds, 0, (self.bounds.size.height - 24) / 2);
  const CGFloat w = b.size.width / n, a = self.enabled ? 1 : 0.4;
  [[NSColor.labelColor colorWithAlphaComponent:0.09 * a] setFill];
  [[NSBezierPath bezierPathWithRoundedRect:b xRadius:7 yRadius:7] fill];
  for (NSInteger i = 0; i < n; i++) {
    const BOOL on = i == self.selectedSegment;
    NSRect c = NSMakeRect(b.origin.x + i * w, b.origin.y, w, b.size.height);
    if (on) {
      [[xlSignal() colorWithAlphaComponent:a] setFill];
      [[NSBezierPath bezierPathWithRoundedRect:NSInsetRect(c, 2, 2) xRadius:5 yRadius:5] fill];
    }
    NSString *t = [self labelForSegment:i];
    NSDictionary *at = @{NSFontAttributeName: [NSFont systemFontOfSize:13 weight:on ? NSFontWeightMedium : NSFontWeightRegular],
                         NSForegroundColorAttributeName: on && self.enabled ? xlInk() : [NSColor.labelColor colorWithAlphaComponent:self.enabled ? 0.85 : 0.4]};
    const NSSize s = [t sizeWithAttributes:at];
    [t drawAtPoint:NSMakePoint(NSMidX(c) - s.width / 2, NSMidY(c) - s.height / 2) withAttributes:at];
  }
}
@end

@interface XlSidePanel : NSView
@end
@implementation XlSidePanel
- (void)drawRect:(NSRect)dirty { (void)dirty; [xlInk() setFill]; NSRectFill(self.bounds); }
@end

// A rounded group of rows that follows light and dark.
@interface XlCard : NSView
@end
@implementation XlCard
- (void)drawRect:(NSRect)dirty {
  (void)dirty;
  NSBezierPath *p = [NSBezierPath bezierPathWithRoundedRect:NSInsetRect(self.bounds, 0.5, 0.5) xRadius:10 yRadius:10];
  [NSColor.controlBackgroundColor setFill];
  [p fill];
  [NSColor.separatorColor setStroke];
  [p stroke];
}
@end

// The launcher's window: it can be dragged by everything that is not a control, the side panel, the strip at the top and the empty form alike. The system would
// only take the thin invisible strip at the top (the content lies under it), and nothing here shows where that is. So the window moves itself (movable = NO).
@interface XlWindow : NSWindow
@end
@implementation XlWindow
static BOOL xlIsControl(NSView *v) {   // labels and pictures are NSControls, too
  for (; v; v = v.superview)
    if ([v isKindOfClass:NSControl.class] && ![v isKindOfClass:NSImageView.class] && !([v isKindOfClass:NSTextField.class] && !((NSTextField *)v).editable)) return YES;
  return NO;
}
- (void)sendEvent:(NSEvent *)e {
  NSView *all = self.contentView.superview;
  if (e.type != NSEventTypeLeftMouseDown || e.clickCount > 1 || (e.modifierFlags & NSEventModifierFlagControl) || self.attachedSheet || xlIsControl([all hitTest:e.locationInWindow])) {
    [super sendEvent:e];
    return;
  }
#ifndef XL_STAYS_BEHIND
  [NSApp activate];
#endif
  if (!(e.modifierFlags & NSEventModifierFlagCommand)) [self makeKeyAndOrderFront:nil];
  const NSPoint from = [self convertPointToScreen:e.locationInWindow], origin = self.frame.origin;
  while ((e = [self nextEventMatchingMask:NSEventMaskLeftMouseDragged | NSEventMaskLeftMouseUp untilDate:NSDate.distantFuture inMode:NSEventTrackingRunLoopMode dequeue:YES])) {
    const NSPoint at = [self convertPointToScreen:e.locationInWindow];
    NSPoint to = NSMakePoint(origin.x + at.x - from.x, origin.y + at.y - from.y);
    for (NSScreen *s in NSScreen.screens)   // never under the menu bar
      if (NSPointInRect(at, s.frame)) to.y = MIN(to.y, NSMaxY(s.visibleFrame) - self.frame.size.height);
    if (!NSEqualPoints(to, self.frame.origin)) [self setFrameOrigin:to];
    if (e.type == NSEventTypeLeftMouseUp) break;
  }
}
@end

// Without a menu bar Cmd-Q, Cmd-W, Cmd-M and Cmd-H do nothing. Edit: for the text fields of the folder panel.
static NSMenu *xlMenuBar(void) {
  NSMenu *bar = [NSMenu new];
  void (^menu)(NSString *, NSArray *) = ^(NSString *title, NSArray<NSArray *> *items) {
    NSMenu *m = [[NSMenu alloc] initWithTitle:title];
    for (NSArray *i in items) [m addItemWithTitle:i[0] action:NSSelectorFromString(i[1]) keyEquivalent:i[2]];
    NSMenuItem *top = [[NSMenuItem alloc] initWithTitle:title action:nil keyEquivalent:@""];
    top.submenu = m;
    [bar addItem:top];
  };
  menu(@"XNative", @[@[@"Hide XNative", @"hide:", @"h"], @[@"Quit XNative", @"terminate:", @"q"]]);
  menu(@"Edit", @[@[@"Cut", @"cut:", @"x"], @[@"Copy", @"copy:", @"c"], @[@"Paste", @"paste:", @"v"], @[@"Select All", @"selectAll:", @"a"]]);
  menu(@"Window", @[@[@"Close", @"performClose:", @"w"], @[@"Minimize", @"performMiniaturize:", @"m"]]);
  return bar;
}
