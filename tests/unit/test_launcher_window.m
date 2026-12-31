// The launcher's window under real window events (down, dragged, up through the app's event queue; no action is called directly).
// It writes only into a temporary folder. The window is on screen, but fully transparent, does not take the keyboard and never sees the real mouse.
#include <stdio.h>
#include <unistd.h>
#define XL_STAYS_BEHIND   // never takes the keyboard
static int g_exec;
static char g_exec_with[1024];
static int fake_execl(const char *path, const char *name, const char *script, ...) { (void)path; (void)name; g_exec++; snprintf(g_exec_with, sizeof g_exec_with, "%s", script); return -1; }
#define execl fake_execl
// Play without XN_PLAY_WITH: the window becomes the game itself. Here it only looks whether the slot is taken at that moment, and nothing starts.
#import "xn_launch.h"
#import "xn_slot.h"
static int g_became, g_taken;
static NSString *g_version, *g_game;   // nil: the real ones
static void fake_xlExec(XlLaunch L, NSDictionary<NSString *, NSString *> *inherited, NSString **error) {
  (void)inherited;
  g_became++;
  g_taken = !xlSlotReady(xlRoot(), xlLaunchDrive(L), NULL);
  if (error) *error = @"a test";
}
static NSString *fake_version(void) { return g_version ?: xlVersionFilePath(); }
static NSString *fake_run(void) { return g_game ?: xlRunPath(); }
#define xlExec fake_xlExec
#define xlVersionFilePath fake_version
#define xlRunPath fake_run
#define main launcher_main
#include "xnative_launcher.m"
#undef main

static int g_good, g_bad;
#define CHECK(c, ...) do { if (c) g_good++; else { g_bad++; printf("FAILED line %d: %s\n", __LINE__, [NSString stringWithFormat:__VA_ARGS__].UTF8String); } } while (0)

@interface XlController (Test)
- (NSWindow *)w;
- (NSControl *)control:(NSString *)key;
- (NSButton *)fold;
- (NSView *)folders;
- (NSButton *)playButton;
- (NSView *)frameView;
- (NSMutableDictionary *)settings;
- (NSString *)problem;
- (void)hold;
@end
@implementation XlController (Test)
- (NSWindow *)w { return _window; }
- (NSControl *)control:(NSString *)key { return _controls[key]; }
- (NSButton *)fold { return _fold; }
- (NSView *)folders { return _folders; }
- (NSButton *)playButton { return _play; }
- (NSView *)frameView { return _frame; }
- (NSMutableDictionary *)settings { return _s; }
- (NSString *)problem { return _problem.hidden ? @"" : _problem.stringValue; }
- (void)hold { _play.enabled = YES; }
@end

static NSWindow *W;
static NSEvent *mouse(NSEventType t, NSPoint inWindow) {
  static NSInteger n;
  return [NSEvent mouseEventWithType:t location:inWindow modifierFlags:0 timestamp:NSProcessInfo.processInfo.systemUptime windowNumber:W.windowNumber context:nil eventNumber:++n clickCount:1 pressure:t == NSEventTypeLeftMouseUp ? 0 : 1];
}
static void turn(double seconds) {   // the app's own loop: next event, sendEvent
  NSDate *end = [NSDate dateWithTimeIntervalSinceNow:seconds];
  NSEvent *e;
  while ((e = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:end inMode:NSDefaultRunLoopMode dequeue:YES])) [NSApp sendEvent:e];
}
static NSPoint middle(NSView *v) { return [v convertPoint:NSMakePoint(NSMidX(v.bounds), NSMidY(v.bounds)) toView:nil]; }
static void click(NSPoint p) {
  [NSApp postEvent:mouse(NSEventTypeLeftMouseDown, p) atStart:NO];
  [NSApp postEvent:mouse(NSEventTypeLeftMouseUp, p) atStart:NO];
  turn(0.15);
}
static NSSize drag(NSPoint p, CGFloat dx, CGFloat dy) {   // how far the window went
  const NSPoint a = W.frame.origin;
  [NSApp postEvent:mouse(NSEventTypeLeftMouseDown, p) atStart:NO];
  // A location is counted from the window as it stands when the event is read, as with a real mouse: after the first step the pointer is over the same place again.
  [NSApp postEvent:mouse(NSEventTypeLeftMouseDragged, NSMakePoint(p.x + dx, p.y + dy)) atStart:NO];
  [NSApp postEvent:mouse(NSEventTypeLeftMouseUp, p) atStart:NO];
  turn(0.15);
  return NSMakeSize(W.frame.origin.x - a.x, W.frame.origin.y - a.y);
}
static void key(NSString *k, NSEventModifierFlags f) {
  [NSApp postEvent:[NSEvent keyEventWithType:NSEventTypeKeyDown location:NSZeroPoint modifierFlags:f timestamp:NSProcessInfo.processInfo.systemUptime windowNumber:W.windowNumber context:nil characters:k charactersIgnoringModifiers:k isARepeat:NO keyCode:0] atStart:NO];
  turn(0.15);
}

@interface Quit : NSObject <NSApplicationDelegate>
@property int asked;
@end
@implementation Quit
- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication *)a { (void)a; _asked++; return NSTerminateCancel; }
- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)a { (void)a; return NO; }
@end

int main(void) {
  @autoreleasepool {
    NSString *dir = [NSTemporaryDirectory() stringByAppendingPathComponent:[NSString stringWithFormat:@"launcher-window-%d", getpid()]];
    [NSFileManager.defaultManager createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
    NSString *file = [dir stringByAppendingPathComponent:@"settings.json"];
    setenv("XN_PLAY_WITH", "/play-here", 1);
    // a project folder of its own, with what the version file beside this program asks for and two slots
    NSString *root = [dir stringByAppendingPathComponent:@"root"];
    NSFileManager *fm = NSFileManager.defaultManager;
    for (NSString *l in [[NSString stringWithContentsOfFile:xlVersionFilePath() encoding:NSUTF8StringEncoding error:nil] componentsSeparatedByString:@"\n"]) {
      NSArray *w = [[l componentsSeparatedByCharactersInSet:NSCharacterSet.whitespaceCharacterSet] filteredArrayUsingPredicate:[NSPredicate predicateWithFormat:@"length > 0"]];
      if (w.count > 2 && [@[@"cache", @"pack", @"folder"] containsObject:w[0]]) [fm createDirectoryAtPath:[root stringByAppendingPathComponent:w[2]] withIntermediateDirectories:YES attributes:nil error:nil];
    }
    for (NSString *f in @[@"data/game/game_scarlett_master.exe", @"runs/play/t_drive/saves/SARC0015/v1/manifest", @"runs/play/t_drive_newgame/saves/SARC0015/v1/manifest"]) {
      NSString *p = [root stringByAppendingPathComponent:f];
      [fm createDirectoryAtPath:p.stringByDeletingLastPathComponent withIntermediateDirectories:YES attributes:nil error:nil];
      [f writeToFile:p atomically:YES encoding:NSUTF8StringEncoding error:nil];
    }
    setenv("XNATIVE_ROOT", root.fileSystemRepresentation, 1);
    [NSUserDefaults.standardUserDefaults registerDefaults:@{@"NSWindowResizeTime": @0.001}];   // sheets without their animation, which can wait for the screen
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
    Quit *quit = [Quit new];
    NSApp.delegate = quit;
    NSApp.mainMenu = xlMenuBar();
    [NSApp finishLaunching];
    XlController *c = [[XlController alloc] initWithSettings:[xlLoad(file, [NSMutableArray array]) mutableCopy] path:file];
    [c buildWindow];
    W = c.w;
    W.alphaValue = 0;
    W.ignoresMouseEvents = YES;   // the real mouse goes through it
    [W center];
    [W orderFrontRegardless];
    turn(0.3);
    NSView *all = W.contentView.superview;
    const CGFloat h = all.bounds.size.height;

    // dragging: panel, picture, title text, strip at the top on both sides, empty form, a label in a row
    NSControl *hdr = [c control:@"hdr"];
    const struct { const char *what; NSPoint at; } places[] = {
      {"empty panel", NSMakePoint(12, h / 2)}, {"picture in the panel", middle(c.frameView)}, {"name", NSMakePoint(80, h - 65)}, {"strip above the panel", NSMakePoint(200, h - 8)},
      {"strip above the form", NSMakePoint(600, h - 8)}, {"empty form", NSMakePoint(600, 40)}, {"label in a row", NSMakePoint(385, middle(hdr).y + 6)}};
    for (size_t i = 0; i < sizeof places / sizeof *places; i++) {
      const NSSize d = drag(places[i].at, i & 1 ? 40 : -40, -30);
      CHECK(d.width == (i & 1 ? 40 : -40) && d.height == -30, @"drag by the %s moved %g, %g", places[i].what, d.width, d.height);
    }
    (void)drag(NSMakePoint(12, h / 2), 0, 5000);
    CHECK(NSMaxY(W.frame) <= NSMaxY(W.screen.visibleFrame), @"it went under the menu bar");
    [W center];

    // controls: they answer, and the window stays
    const NSPoint stays = W.frame.origin;
    NSSegmentedControl *con = (NSSegmentedControl *)[c control:@"console"];
    const NSPoint m = middle(con);
    click(NSMakePoint(m.x + 35, m.y)); CHECK([c.settings[@"console"] isEqual:@"seriess"] && con.selectedSegment == 1, @"Console, Series S");
    click(NSMakePoint(m.x - 35, m.y)); CHECK([c.settings[@"console"] isEqual:@"seriesx"], @"Console, Series X");
    click(middle(hdr)); CHECK(xlBool(c.settings, @"hdr"), @"HDR on");
    click(middle(hdr)); CHECK(!xlBool(c.settings, @"hdr"), @"HDR off");
    for (NSString *k in @[@"slot", @"display_res", @"render_scale"]) {
      NSPopUpButton *p = (NSPopUpButton *)[c control:k];
      __block int opened = 0;
      const NSInteger other = p.indexOfSelectedItem ? 0 : 1;
      id o = [NSNotificationCenter.defaultCenter addObserverForName:NSMenuDidBeginTrackingNotification object:p.menu queue:nil usingBlock:^(NSNotification *n) {
        (void)n;
        opened++;
        CFRunLoopPerformBlock(CFRunLoopGetMain(), kCFRunLoopCommonModes, ^{ [p.menu cancelTrackingWithoutAnimation]; });
        CFRunLoopWakeUp(CFRunLoopGetMain());
      }];
      click(middle(p));
      [NSNotificationCenter.defaultCenter removeObserver:o];
      CHECK(opened == 1, @"%@: the menu opened %d times", k, opened);
      [p.menu performActionForItemAtIndex:other];   // the choice in the open menu is the system's
      if ([k isEqual:@"slot"]) {
        XlSlot *now = nil;
        CHECK(xlSlots(root, &now, nil).count == 2 && [now.name isEqual:@"Slot 2"] && [p.titleOfSelectedItem isEqual:@"Slot 2"], @"the slot is chosen: %@", now.name);
        for (int renaming = 0; renaming < 2; renaming++) {   // New Slot…, then Rename: a sheet, typed into, its button clicked
          [p.menu performActionForItemAtIndex:[p.menu indexOfItemWithTag:renaming ? -2 : -1]];
          for (int i = 0; i < 20 && !W.attachedSheet; i++) turn(0.1);
          NSWindow *sheet = W.attachedSheet, *was = W;
          NSTextField *f = nil;
          NSButton *b = nil;
          NSMutableArray<NSView *> *todo = [NSMutableArray arrayWithObject:sheet.contentView ?: [NSView new]];
          while (todo.count) {
            NSView *v = todo.lastObject;
            [todo removeLastObject];
            if ([v isKindOfClass:NSTextField.class] && ((NSTextField *)v).editable) f = (NSTextField *)v;
            if ([v isKindOfClass:NSButton.class] && [((NSButton *)v).title isEqual:renaming ? @"Rename" : @"Create"]) b = (NSButton *)v;
            [todo addObjectsFromArray:v.subviews];
          }
          CHECK(sheet && f && b, @"the sheet for a name");
          f.stringValue = renaming ? @"Second try" : @"Another one";
          W = sheet; click(middle(b)); W = was; turn(0.6);
          NSArray<XlSlot *> *all = xlSlots(root, &now, nil);
          CHECK(all.count == 3 && [now.name isEqual:renaming ? @"Second try" : @"Another one"] && now.fresh && [p.titleOfSelectedItem isEqual:now.name], @"%@", now.name);
        }
        continue;
      }
      CHECK([c.settings[k] isEqual:xlChoices(k)[(NSUInteger)other][0]], @"%@: chosen", k);
    }
    CHECK(c.folders.hidden, @"folders closed at first");
    click(middle(c.fold)); CHECK(!c.folders.hidden, @"folders open");
    for (NSString *k in @[@"game"]) {
      click(middle([c control:k]));
      for (int i = 0; i < 40 && !W.attachedSheet; i++) turn(0.1);
      CHECK(W.attachedSheet != nil, @"Choose of %@ opens a panel", k);
      if (W.attachedSheet) [W endSheet:W.attachedSheet returnCode:NSModalResponseCancel];
      turn(0.5);
      CHECK(!W.attachedSheet, @"the panel closes");
    }
    click(middle(c.fold)); CHECK(c.folders.hidden, @"folders closed again");
    CHECK(W.frame.origin.x == stays.x, @"a click on a control moved the window");
    CHECK(NSEqualSizes(drag(middle(hdr), 40, 0), NSZeroSize), @"a drag that begins on a control moves the window");

    [c hold];   // this checkout has no version file, so Play would be grey
    click(middle(c.playButton));
    NSData *saved = [NSData dataWithContentsOfFile:file];
    CHECK(saved.length > 0, @"Play saves the settings first");
    printf("Play: %s\n", g_exec ? g_exec_with : c.playButton.enabled ? "clicked, nothing started" : "clicked: the start was refused, there is no version here");
    CHECK(g_exec == 1 || !c.playButton.enabled, @"Play");
    if (W.attachedSheet) [W endSheet:W.attachedSheet];
    turn(0.3);

    // The same button in a launcher that was opened directly: the slot is taken when the game starts, and given back when it did not start.
    unsetenv("XN_PLAY_WITH");
    for (NSString *d in @[@"caches/play-99", @"data/shader-packs/r1", @"v"]) [fm createDirectoryAtPath:[root stringByAppendingPathComponent:d] withIntermediateDirectories:YES attributes:nil error:nil];
    [@"{}" writeToFile:[root stringByAppendingPathComponent:@"data/shader-packs/r1/pack.json"] atomically:YES encoding:NSUTF8StringEncoding error:nil];
    [@"abc123\n" writeToFile:[root stringByAppendingPathComponent:@"v/COMMIT"] atomically:YES encoding:NSUTF8StringEncoding error:nil];
    g_version = [root stringByAppendingPathComponent:@"v/play.txt"];
    [@"format = 1\nversion = v\ncommit = abc123\ncache = caches/play-99\npack = data/shader-packs/r1\n" writeToFile:g_version atomically:YES encoding:NSUTF8StringEncoding error:nil];
    g_game = @"/usr/bin/true";   // only looked at, never started
    NSString *why = nil;
    CHECK(xlChooseSlot(root, 1, &why), @"%@", why);
    [c refresh];
    NSString *drive = xlLaunchDrive([c plan].launch);
    CHECK([c plan].ok && [drive hasSuffix:@"/runs/play/t_drive"], @"the plan: %@ %@", [c plan].error, drive);
    [c play:nil];
    CHECK(g_became == 1 && g_taken, @"Play starts the game without the slot's lock (%d, %d)", g_became, g_taken);
    CHECK(xlSlotReady(xlRoot(), drive, &why), @"no game, but the slot stays taken: %@", why);   // xlRoot(): the folder without the link in /var
    turn(0.3);
    if (W.attachedSheet) [W endSheet:W.attachedSheet];
    turn(0.3);
    // Somebody plays in it: it is said in the window and nothing starts.
    int other = -1;
    CHECK(xlSlotHold(xlRoot(), drive, &other, &why) && other >= 0, @"%@", why);
    [c play:nil];
    CHECK(g_became == 1 && [c.problem containsString:@"being played already"], @"%@", c.problem);
    close(other);
    turn(0.1);

    NSButton *mini = [W standardWindowButton:NSWindowMiniaturizeButton], *close = [W standardWindowButton:NSWindowCloseButton];
    CHECK(xlIsControl([all hitTest:middle(mini)]) && xlIsControl([all hitTest:middle(close)]) && mini.enabled && close.enabled, @"close and minimise are reached");
    key(@"q", NSEventModifierFlagCommand); CHECK(quit.asked == 1, @"Cmd-Q asked %d times", quit.asked);
    click(middle(close)); CHECK(!W.visible, @"the close button");
    [W orderFrontRegardless]; turn(0.2);
    [W makeKeyWindow];
    key(@"w", NSEventModifierFlagCommand); 
    if (W.visible) { NSMenuItem *i = [NSApp.mainMenu.itemArray.lastObject.submenu itemWithTitle:@"Close"]; CHECK([i.keyEquivalent isEqual:@"w"] && [W respondsToSelector:i.action], @"Cmd-W"); puts("Cmd-W: only the menu entry checked, this process is not in front"); [W close]; }
    CHECK([[[XlController alloc] init] applicationShouldTerminateAfterLastWindowClosed:NSApp], @"closing the window ends the launcher");
    for (NSString *p in [fm subpathsAtPath:dir]) [fm setAttributes:@{NSFilePosixPermissions: @0755} ofItemAtPath:[dir stringByAppendingPathComponent:p] error:nil];   // backups are read only
    [NSFileManager.defaultManager removeItemAtPath:dir error:nil];
    printf("test_launcher_window: %d passed, %d failed\n", g_good, g_bad);
  }
  return g_bad != 0;
}
