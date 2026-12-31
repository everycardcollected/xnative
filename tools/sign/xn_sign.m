// xn_sign: says which test runs. A line over the title bar of a test game's window, and a word in the menu bar for tests without a window and for what comes next.
// The line is a window of this program that lies on the game's title bar, so it works with every version of the game and the game itself is not touched.
// The user's own game gets no line. What is shown comes from xn_sign.py; the picture area is never covered, and nothing is redrawn while nothing changes.
//   xn_sign FOLDER    FOLDER: the repository. One at a time; ends by its menu or by a normal kill.
#import <AppKit/AppKit.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/sysctl.h>

// Is a process of this name younger than this program? A younger WindowServer means that the login session this program
// belongs to is gone: it can't show anything any more, and its lock keeps a new one from starting.
static BOOL younger(const char *name) {
  int all[] = {CTL_KERN, KERN_PROC, KERN_PROC_ALL}; size_t n = 0;
  if (sysctl(all, 3, NULL, &n, NULL, 0)) return NO;
  n += n / 4; struct kinfo_proc *p = malloc(n); if (!p) return NO;
  if (sysctl(all, 3, p, &n, NULL, 0)) { free(p); return NO; }
  time_t mine = 0, its = 0; const pid_t me = getpid();
  for (size_t i = 0; i < n / sizeof *p; i++) {
    const time_t t = p[i].kp_proc.p_starttime.tv_sec;
    if (p[i].kp_proc.p_pid == me) mine = t;
    else if (!strcmp(p[i].kp_proc.p_comm, name) && t > its) its = t;
  }
  free(p); return mine && its > mine;
}

@interface XnSign : NSObject <NSApplicationDelegate, NSMenuDelegate>
@end

@implementation XnSign {
  NSString *root_, *tool_;
  NSStatusItem *item_;
  NSDictionary *state_;
  NSMutableDictionary<NSNumber *, NSDictionary *> *games_;   // process -> what xn_sign.py said about it
  NSMutableSet<NSNumber *> *asked_;
  NSPanel *line_;
  NSTextField *text_;
  NSRect at_;            // where the game's window was
  NSNumber *shown_;      // process whose window is up now
  struct timespec dir_;  // queue folder: changes when a job is filed
  NSTimeInterval read_, session_;
  BOOL reading_;
  dispatch_queue_t work_;
}

- (instancetype)initWithRoot:(NSString *)root {
  if ((self = [super init])) {
    root_ = root; tool_ = [root stringByAppendingPathComponent:@"runs/sign/xn_sign.py"];
    games_ = [NSMutableDictionary new]; asked_ = [NSMutableSet new];
    work_ = dispatch_queue_create("sign", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0));
  }
  return self;
}

- (NSDictionary *)ask:(NSArray<NSString *> *)args {
  NSTask *t = [NSTask new]; NSPipe *out = [NSPipe pipe];
  t.executableURL = [NSURL fileURLWithPath:@"/opt/homebrew/bin/python3"];
  t.arguments = [@[ @"-B", tool_ ] arrayByAddingObjectsFromArray:args];
  t.currentDirectoryURL = [NSURL fileURLWithPath:root_]; t.standardOutput = out; t.standardInput = NSFileHandle.fileHandleWithNullDevice;
  if (![t launchAndReturnError:nil]) return nil;
  NSData *d = [out.fileHandleForReading readDataToEndOfFile]; [t waitUntilExit];
  id o = d.length ? [NSJSONSerialization JSONObjectWithData:d options:0 error:nil] : nil;
  return [o isKindOfClass:NSDictionary.class] ? o : nil;
}

- (NSDictionary *)test {   // the job that has the GPU
  for (NSDictionary *r in state_[@"runs"]) if (![r[@"kind"] isEqual:@"build"]) return r;
  return nil;
}

- (void)applicationDidFinishLaunching:(NSNotification *)n {
  item_ = [NSStatusBar.systemStatusBar statusItemWithLength:NSVariableStatusItemLength];
  NSMenu *m = [NSMenu new]; m.delegate = self; m.autoenablesItems = NO; item_.menu = m;
  line_ = [[NSPanel alloc] initWithContentRect:NSMakeRect(0, 0, 400, 22) styleMask:NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel backing:NSBackingStoreBuffered defer:YES];
  line_.floatingPanel = NO; line_.hidesOnDeactivate = NO; line_.level = NSNormalWindowLevel; line_.ignoresMouseEvents = YES; line_.opaque = NO; line_.hasShadow = NO;
  line_.backgroundColor = NSColor.clearColor; line_.animationBehavior = NSWindowAnimationBehaviorNone;
  line_.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorIgnoresCycle;
  NSView *v = line_.contentView; v.wantsLayer = YES; v.layer.backgroundColor = [NSColor colorWithSRGBRed:1.0 green:0.72 blue:0.10 alpha:1].CGColor; v.layer.cornerRadius = 6;
  text_ = [NSTextField labelWithString:@""]; text_.font = [NSFont systemFontOfSize:13 weight:NSFontWeightSemibold]; text_.textColor = NSColor.blackColor;
  text_.alignment = NSTextAlignmentCenter; text_.lineBreakMode = NSLineBreakByTruncatingTail; [v addSubview:text_];
  item_.button.title = @"Test"; [self tick];
}

// macOS hides a word whole that reaches the camera notch, so what does not fit up to there gives way to a shorter one.
- (void)word:(NSString *)s or:(NSString *)brief {
  if (s.length > 34) {
    s = [s substringToIndex:33]; NSRange r = [s rangeOfString:@" " options:NSBackwardsSearch];
    s = [[s substringToIndex:r.location != NSNotFound && r.location > 20 ? r.location : 33] stringByAppendingString:@"…"];
  }
  NSWindow *w = item_.button.window; const NSRect right = w.screen ? w.screen.auxiliaryTopRightArea : NSZeroRect;
  if (right.size.width > 0) {
    const CGFloat room = NSMaxX(w.frame) - NSMinX(right), need = ceil([s sizeWithAttributes:@{NSFontAttributeName : item_.button.font}].width) + 24;
    if (need > room) s = brief;
  }
  if (![item_.button.title isEqual:s]) item_.button.title = s;
}

- (void)readState {
  if (reading_) return;
  reading_ = YES; read_ = NSProcessInfo.processInfo.systemUptime;
  dispatch_async(work_, ^{
    NSDictionary *s = [self ask:@[ @"state" ]];
    dispatch_async(dispatch_get_main_queue(), ^{ self->reading_ = NO; if (s) self->state_ = s; [self say]; });
  });
}

- (BOOL)changed {
  struct stat st; NSString *q = [root_ stringByAppendingPathComponent:@"runs/queue"];
  if (!state_) return YES;
  if (stat(q.fileSystemRepresentation, &st) == 0 && (st.st_mtimespec.tv_sec != dir_.tv_sec || st.st_mtimespec.tv_nsec != dir_.tv_nsec)) { dir_ = st.st_mtimespec; return YES; }
  NSString *(^f)(NSDictionary *, NSString *) = ^(NSDictionary *r, NSString *n) { return [NSString stringWithFormat:@"%@/%@/%@", q, r[@"name"], n]; };
  for (NSDictionary *r in state_[@"runs"]) if (access([f(r, @"result.json") fileSystemRepresentation], F_OK) == 0) return YES;
  for (NSDictionary *r in state_[@"next"]) if (access([f(r, @"start.json") fileSystemRepresentation], F_OK) == 0 || access([f(r, @"result.json") fileSystemRepresentation], F_OK) == 0) return YES;
  // whether a test still stands in line for the GPU is written nowhere it could be seen changing; a timed test with its game up is left in peace
  NSDictionary *t = [self test];
  return t && !([t[@"kind"] isEqual:@"alone"] && shown_) && NSProcessInfo.processInfo.systemUptime - read_ > 30;
}

- (void)say {
  NSDictionary *g = shown_ ? games_[shown_] : nil, *t = [self test]; NSString *paused = [state_[@"paused"] isKindOfClass:NSString.class] ? state_[@"paused"] : nil;
  if ([g[@"kind"] isEqual:@"own"]) [self word:@"Your game" or:@"Play"];
  else if ([g[@"kind"] isEqual:@"test"]) [self word:[@"Test: " stringByAppendingString:g[@"short"]] or:@"Test"];
  else if (t && [t[@"waits"] boolValue]) [self word:[@"Test waits: " stringByAppendingString:t[@"say"]] or:@"Waits"];
  else if (t) [self word:[@"Test, no window: " stringByAppendingString:t[@"say"]] or:@"Hidden"];
  else [self word:paused ? @"Tests paused" : @"No test running" or:paused ? @"Paused" : @"Idle"];
}

- (void)tick {
  const NSTimeInterval up = NSProcessInfo.processInfo.systemUptime;
  if (up - session_ > 60) { session_ = up; if (younger("WindowServer")) exit(0); }   // the queue starts a new one
  NSArray *all = CFBridgingRelease(CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements, kCGNullWindowID));
  NSDictionary *win = nil; NSRect r = NSZeroRect; NSInteger above = 0, last = 0;   // above: the window right in front of the game's
  for (NSDictionary *w in all) {
    if ([w[(id)kCGWindowLayer] intValue] != 0) continue;
    CGRect b; CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)w[(id)kCGWindowBounds], &b);
    NSString *o = [w[(id)kCGWindowOwnerName] lowercaseString] ?: @"";
    if (b.size.width >= 500 && b.size.height >= 300 && ([o hasPrefix:@"xnative_run"] || [o containsString:@"winmac"] || [o containsString:@"wine"] || [o containsString:@"game_scarlett"])) { win = w; r = b; above = last; break; }
    last = [w[(id)kCGWindowNumber] integerValue];
  }
  NSNumber *pid = win[(id)kCGWindowOwnerPID]; const BOOL other = !(pid == shown_ || [pid isEqual:shown_]), moved = !NSEqualRects(r, at_);
  shown_ = pid; at_ = r;
  if (!pid) { [games_ removeAllObjects]; [asked_ removeAllObjects]; }
  else if (![asked_ containsObject:pid]) {
    [asked_ addObject:pid];
    dispatch_async(work_, ^{
      NSDictionary *g = [self ask:@[ @"game", pid.stringValue ]];
      dispatch_async(dispatch_get_main_queue(), ^{ if (g) self->games_[pid] = g; [self say]; [self place:[self->shown_ isEqual:pid] ? win : nil rect:self->at_ above:-1]; });
    });
  }
  [self place:win rect:r above:above];
  if ([self changed]) [self readState]; else if (other) [self say];
  // while the window is being dragged the line follows quickly, else one look a second is enough
  [NSTimer scheduledTimerWithTimeInterval:pid && moved ? 0.03 : 1.0 target:self selector:@selector(tick) userInfo:nil repeats:NO];
}

- (void)place:(NSDictionary *)win rect:(NSRect)r above:(NSInteger)above {
  NSDictionary *g = win ? games_[win[(id)kCGWindowOwnerPID]] : nil; const CGFloat top = NSMaxY(NSScreen.screens.firstObject.frame);
  BOOL full = NO; for (NSScreen *s in NSScreen.screens) if (r.size.width >= s.frame.size.width && r.size.height >= s.frame.size.height - 45) full = YES;   // full screen has no title bar
  if (!g[@"title"] || full) { if (line_.visible) [line_ orderOut:nil]; return; }
  if (![text_.stringValue isEqual:g[@"title"]]) text_.stringValue = g[@"title"];
  const CGFloat bar = [NSWindow frameRectForContentRect:NSMakeRect(0, 0, 100, 100) styleMask:NSWindowStyleMaskTitled].size.height - 100, h = MIN(22, bar - 4);
  const CGFloat w = MIN(ceil(text_.intrinsicContentSize.width) + 28, r.size.width - 170);      // free of the three buttons on the left
  const NSRect f = NSIntegralRect(NSMakeRect(r.origin.x + MAX(85, (r.size.width - w) / 2), top - r.origin.y - bar + (bar - h) / 2, w, h));
  if (!NSEqualRects(f, line_.frame)) { [line_ setFrame:f display:YES]; const CGFloat th = text_.intrinsicContentSize.height; text_.frame = NSMakeRect(10, (h - th) / 2, w - 20, th); }
  if (!line_.visible || (above != -1 && above != line_.windowNumber)) [line_ orderWindow:NSWindowAbove relativeTo:[win[(id)kCGWindowNumber] integerValue]];
}

- (void)hide {   // stays away until start.sh is run by hand
  [NSFileManager.defaultManager createFileAtPath:[root_ stringByAppendingPathComponent:@"runs/sign/off"] contents:nil attributes:nil];
  [NSApp terminate:nil];
}

- (void)menuNeedsUpdate:(NSMenu *)m {
  NSDictionary *s = [self ask:@[ @"state" ]]; if (s) state_ = s;
  [m removeAllItems];
  void (^add)(NSString *, BOOL) = ^(NSString *t, BOOL head) {
    NSMenuItem *i = head ? [NSMenuItem sectionHeaderWithTitle:t] : [[NSMenuItem alloc] initWithTitle:t action:nil keyEquivalent:@""];
    [m addItem:i];
  };
  NSDateFormatter *f = [NSDateFormatter new]; f.timeStyle = NSDateFormatterShortStyle; f.dateStyle = NSDateFormatterNoStyle;
  const double now = NSDate.date.timeIntervalSince1970; NSDictionary *t = [self test], *g = shown_ ? games_[shown_] : nil;
  add(@"Running now", YES);
  if ([g[@"kind"] isEqual:@"own"]) add(@"Your own game", NO);
  if (t) {
    add(t[@"say"], NO);
    if ([g[@"job"] isEqual:t[@"name"]]) add([@"   Window: " stringByAppendingString:[g[@"title"] substringFromIndex:6]], NO);
    else add([t[@"waits"] boolValue] ? @"   Waits for the graphics chip or for builds to end" : @"   Has no window at the moment", NO);
    const double min = (now - [t[@"since"] doubleValue]) / 60, plan = [t[@"minutes"] doubleValue];
    add([NSString stringWithFormat:@"   Since %@ (%.0f of about %.0f min)%@", [f stringFromDate:[NSDate dateWithTimeIntervalSince1970:[t[@"since"] doubleValue]]], min, plan, min > plan * 1.5 + 1 ? @", longer than planned" : @""], NO);
    if ([t[@"kind"] isEqual:@"alone"]) add(@"   It measures speed: best leave the Mac alone", NO);
  } else if ([g[@"kind"] isEqual:@"test"]) add(g[@"title"], NO);
  else if (!shown_) add(@"No test", NO);
  int builds = 0; for (NSDictionary *r in state_[@"runs"]) builds += [r[@"kind"] isEqual:@"build"];
  if (builds) add([NSString stringWithFormat:@"%d build%s in the background", builds, builds == 1 ? "" : "s"], NO);
  if ([state_[@"paused"] isKindOfClass:NSString.class]) add([NSString stringWithFormat:@"No new test starts: %@", state_[@"paused"]], NO);
  add(@"Next", YES); int n = 0, more = 0;
  for (NSDictionary *r in state_[@"next"]) {
    if ([r[@"kind"] isEqual:@"build"]) continue;
    if (n++ < 6) add([NSString stringWithFormat:@"%@, about %.0f min", r[@"say"], [r[@"minutes"] doubleValue]], NO); else more++;
  }
  if (!n) add(@"Nothing waits", NO); else if (more) add([NSString stringWithFormat:@"and %d more", more], NO);
  [m addItem:NSMenuItem.separatorItem];
  NSMenuItem *q = [[NSMenuItem alloc] initWithTitle:@"Hide this and the line over test windows" action:@selector(hide) keyEquivalent:@""]; q.target = self; [m addItem:q];
  [self say];
}
@end

int main(int argc, char **argv) {
  @autoreleasepool {
    if (argc != 2) { fprintf(stderr, "usage: xn_sign FOLDER\n"); return 2; }
    NSString *root = @(argv[1]); const int lock = open([root stringByAppendingPathComponent:@"runs/sign/lock"].fileSystemRepresentation, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB)) return 0;   // there is one already
    NSApplication *app = NSApplication.sharedApplication; app.activationPolicy = NSApplicationActivationPolicyAccessory;
    XnSign *s = [[XnSign alloc] initWithRoot:root]; app.delegate = s; [app run];
  }
  return 0;
}
