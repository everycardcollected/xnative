// xnative_launcher.m: the launcher window, and the command line around it (`--run`: xn_launch_cli.m).
// The launcher reads the graphics profile for display and leaves changes to the game's menu.
// What Play starts is decided by xlPlayRequest and xlPlan (xn_launch.m), the same code as `--run --play` and the play script, so the two cannot drift apart.
// No Metal here. Compiled with -fobjc-arc -Wall -Wextra -Werror.
#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>
#import "xn_launch.h"
#import "xn_slot.h"
#include <fcntl.h>
#include <sys/file.h>
#include "gpuc_build_id.h"
#include "xn_gfx_menu.h"
#include "xn_look.h"
#include "xn_player_file.h"
#include <errno.h>
#include <string.h>
#include <unistd.h>
#include "xn_launcher_look.inc"

// The choices of the window. Series X scales its scene only at these two resolutions (xnScaleConfigurePlanes), and "native" there renders as "quality".
static NSArray<NSArray<NSString *> *> *xlChoices(NSString *key) {   // {value, title}
  return @{@"console": @[@[@"seriesx", @"Series X"], @[@"seriess", @"Series S"]],
           @"display_res": @[@[@"1080p", @"1920 × 1080"], @[@"1440p", @"2560 × 1440"]],
           @"render_scale": @[@[@"quality", @"Quality"], @[@"balanced", @"Balanced"], @[@"performance", @"Performance"]]}[key];
}
static NSUInteger xlChoiceAt(NSString *key, NSString *value) {
  NSArray *all = xlChoices(key);
  for (NSUInteger i = 0; i < all.count; i++) if ([all[i][0] isEqual:value]) return i;
  return NSNotFound;
}
// A saved value the window does not offer (from an older launcher or by hand) becomes the default, native becomes what it renders as.
static void xlOffered(NSMutableDictionary *s) {
  if ([xlEnum(s, @"render_scale") isEqual:@"native"]) s[@"render_scale"] = @"quality";
  for (NSString *k in @[@"console", @"display_res", @"render_scale"]) if (xlChoiceAt(k, xlEnum(s, k)) == NSNotFound) s[k] = xlDefaults()[k];
}
// Are the version's shaders built by the compilers of this build? What is missing is built while playing, so this never stops a start.
static BOOL xlShadersReady(NSString *cache) {
  NSData *d = [NSData dataWithContentsOfFile:[cache stringByAppendingPathComponent:@"precompile_stamp.json"]];
  id j = d ? [NSJSONSerialization JSONObjectWithData:d options:0 error:nil] : nil;
  return [j isKindOfClass:NSDictionary.class] && [j[@"gpuc_build_id"] isEqual:@XN_GPUC_BUILD_ID] && [j[@"msc_build_id"] isEqual:@XN_MSC_BUILD_ID];
}

@interface XlController : NSObject <NSApplicationDelegate, NSWindowDelegate>
- (instancetype)initWithSettings:(NSMutableDictionary *)s path:(NSString *)path;
@end
@implementation XlController {
  NSMutableDictionary *_s;
  NSString *_path;
  NSWindow *_window;
  NSMutableDictionary<NSString *, NSControl *> *_controls;
  NSMutableDictionary<NSString *, NSTextField *> *_notes;
  NSMutableDictionary<NSString *, NSButton *> *_defaults;
  XlFrameView *_frame;
  XlPlayButton *_play;
  NSTextField *_summary, *_problem;
  NSArray<NSImageView *> *_checkIcons;
  NSArray<NSTextField *> *_checkTexts;
  NSButton *_fold;
  NSView *_folders;
  NSString *_saveError;
  NSArray<XlSlot *> *_slots;
  XlSlot *_slot;
  NSTimer *_tick;
  NSString *_shaderBusy, *_shaderError;   // what the shader row says while a question is answered; why nothing could start
  BOOL _building;
}
- (instancetype)initWithSettings:(NSMutableDictionary *)s path:(NSString *)path {
  if ((self = [super init])) {
    _s = s;
    _path = path;
    xlSmallerPicture(_s, path, xlRoot());
    xlOffered(_s);
    _controls = [NSMutableDictionary dictionary]; _notes = [NSMutableDictionary dictionary]; _defaults = [NSMutableDictionary dictionary];
  }
  return self;
}

// Rows

- (NSView *)row:(NSString *)key name:(NSString *)name control:(NSView *)trailing {
  NSTextField *note = xlText(@"", 11, NSFontWeightRegular, NSColor.secondaryLabelColor);
  note.lineBreakMode = NSLineBreakByTruncatingMiddle;
  [note setContentCompressionResistancePriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];
  _notes[key] = note;
  NSStackView *left = xlColumn(@[xlText(name, 13, NSFontWeightRegular, NSColor.labelColor), note], 1);
  [left setContentCompressionResistancePriority:200 forOrientation:NSLayoutConstraintOrientationHorizontal];
  _controls[key].identifier = key;
  _controls[key].accessibilityLabel = name;
  NSView *row = [NSView new];
  for (NSView *v in @[left, trailing]) {
    v.translatesAutoresizingMaskIntoConstraints = NO;
    [row addSubview:v];
    [v.centerYAnchor constraintEqualToAnchor:row.centerYAnchor].active = YES;
  }
  [trailing setContentCompressionResistancePriority:NSLayoutPriorityRequired forOrientation:NSLayoutConstraintOrientationHorizontal];
  [NSLayoutConstraint activateConstraints:@[
    [row.heightAnchor constraintEqualToConstant:kRowHeight],
    [left.leadingAnchor constraintEqualToAnchor:row.leadingAnchor constant:14],
    [trailing.trailingAnchor constraintEqualToAnchor:row.trailingAnchor constant:-14],
    [left.trailingAnchor constraintEqualToAnchor:trailing.leadingAnchor constant:-12],
  ]];
  [left setHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];
  [trailing setContentHuggingPriority:NSLayoutPriorityRequired forOrientation:NSLayoutConstraintOrientationHorizontal];
  return row;
}

- (NSView *)menuRow:(NSString *)key name:(NSString *)name titles:(NSArray<NSString *> *)titles {
  NSPopUpButton *p = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
  p.autoenablesItems = NO;
  for (NSUInteger i = 0; i < titles.count; i++) {
    [p.menu addItem:[[NSMenuItem alloc] initWithTitle:titles[i] action:nil keyEquivalent:@""]];
  }
  [p.widthAnchor constraintEqualToConstant:190].active = YES;
  p.target = self;
  p.action = @selector(changed:);
  _controls[key] = p;
  return [self row:key name:name control:p];
}

// All shaders: tools/play/build_shaders.py beside this program does the work and goes on when this window is closed.
static NSString *shaderTool(void) { return [xlVersionFilePath().stringByDeletingLastPathComponent stringByAppendingPathComponent:@"build/build_shaders.py"]; }
static NSString *shaderFile(NSString *name) { return [[xlVersionFilePath().stringByDeletingLastPathComponent stringByAppendingPathComponent:@"shaders"] stringByAppendingPathComponent:name]; }
static NSDictionary *shaderRead(NSString *name) {
  NSData *d = [NSData dataWithContentsOfFile:shaderFile(name)];
  id o = d ? [NSJSONSerialization JSONObjectWithData:d options:0 error:nil] : nil;
  return [o isKindOfClass:NSDictionary.class] ? o : @{};
}
static BOOL shadersBuilding(void) {   // the build holds this lock as long as it lives
  const int fd = open(shaderFile(@"lock").fileSystemRepresentation, O_RDWR | O_CLOEXEC);
  if (fd < 0) return NO;
  const BOOL held = flock(fd, LOCK_EX | LOCK_NB) != 0;
  close(fd);
  return held;
}
static NSString *thousands(long n) { return [NSNumberFormatter localizedStringFromNumber:@(n) numberStyle:NSNumberFormatterDecimalStyle]; }
static NSString *hours(long s) { return s >= 5400 ? [NSString stringWithFormat:@"about %ld hours", (s + 1800) / 3600] : [NSString stringWithFormat:@"about %ld minutes", MAX(1, (s + 30) / 60)]; }
static NSString *between(double low, double high, NSString *unit) {   // "3 to 5 hours", or "about 5 hours" when both ends are the same
  const long a = MAX(1, lround(low)), b = MAX(1, lround(high));
  return a < b ? [NSString stringWithFormat:@"%ld to %ld %@", a, b, unit] : [NSString stringWithFormat:@"about %ld %@", b, unit];
}
- (void)shaderTool:(NSString *)what then:(void (^)(int code, NSData *out))then {
  NSTask *t = [NSTask new];
  t.executableURL = [NSURL fileURLWithPath:@"/usr/bin/env"];
  t.arguments = @[@"python3", @"-B", shaderTool(), what];
  NSPipe *out = [NSPipe pipe];
  t.standardOutput = out;
  if (![t launchAndReturnError:nil]) { then(-1, nil); return; }
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    NSData *d = [out.fileHandleForReading readDataToEndOfFile];
    [t waitUntilExit];
    dispatch_async(dispatch_get_main_queue(), ^{ then(t.terminationStatus, d); });
  });
}
- (NSView *)shaderRow {
  NSButton *b = [NSButton buttonWithTitle:@"Build All…" target:self action:@selector(shaderButton:)];
  _controls[@"shaders"] = b;
  return [self row:@"shaders" name:@"Shaders" control:b];
}
- (void)refreshShaders {
  NSButton *b = (NSButton *)_controls[@"shaders"];
  NSDictionary *s = shaderRead(@"status.json"), *c = shaderRead(@"count.json");
  NSString *state = s[@"state"], *text = @"What is missing is built while you play", *title = @"Build All…";
  const long done = [s[@"done"] longValue], total = [s[@"total"] longValue], left = [s[@"left"] longValue];
  const BOOL job = access(shaderFile(@"job.json").fileSystemRepresentation, F_OK) == 0;
  BOOL warn = NO, on = access(shaderTool().fileSystemRepresentation, R_OK) == 0;
  _building = shadersBuilding();
  if (_building) {
    title = @"Stop";
    text = [state isEqual:@"building"] ? [NSString stringWithFormat:@"%@ of %@ built%@", thousands(done), thousands(total), left ? [@", " stringByAppendingFormat:@"%@ left", hours(left)] : @""]
         : [state isEqual:@"checking"] ? @"Checking the new shaders" : [state isEqual:@"waiting"] ? @"Waits until the Mac is free" : @"Getting ready";
  } else if ([state isEqual:@"failed"]) { warn = YES; text = [s[@"note"] length] ? s[@"note"] : @"The build ended with a problem"; title = job ? @"Continue" : title; }
  else if (job) { title = @"Continue"; text = [s[@"note"] length] ? s[@"note"] : [NSString stringWithFormat:@"Stopped: %@ of %@ built", thousands(done), thousands(total)]; }
  else if ([state isEqual:@"complete"]) {
    const long failed = [s[@"failed"] longValue];
    text = failed ? [NSString stringWithFormat:@"All built, but %@ can't be", thousands(failed)] : @"All built";
  } else if (c.count) text = [NSString stringWithFormat:@"%@ of %@ built", thousands([c[@"pipelines"] longValue] - [c[@"missing"] longValue]), thousands([c[@"pipelines"] longValue])];
  if (_shaderError && !_building) { text = _shaderError; warn = YES; }
  if (_shaderBusy) { text = _shaderBusy; on = NO; warn = NO; }
  b.title = title;
  b.enabled = on;
  [self note:@"shaders" text:text warn:warn];
}
- (void)shaderBusy:(NSString *)t { _shaderBusy = t; [self refreshShaders]; }
- (void)shaderButton:(NSButton *)b {
  if (_building) {
    [self shaderBusy:@"Stopping. What is finished is kept."];
    [self shaderTool:@"stop" then:^(int code, NSData *d) { (void)code; (void)d; [self shaderBusy:nil]; }];
    return;
  }
  _shaderError = nil;
  if ([b.title isEqual:@"Continue"]) { [self startShaders]; return; }
  [self shaderBusy:@"Counting"];
  [self shaderTool:@"count" then:^(int code, NSData *d) {
    [self shaderBusy:nil];
    NSDictionary *c = d.length ? [NSJSONSerialization JSONObjectWithData:d options:0 error:nil] : nil;
    if (code || ![c isKindOfClass:NSDictionary.class]) { [self shaderProblem:d or:@"The shaders could not be counted"]; return; }
    const long all = [c[@"pipelines"] longValue], missing = [c[@"missing"] longValue];
    if (!missing) { [self note:@"shaders" text:[NSString stringWithFormat:@"All %@ are built", thousands(all)] warn:NO]; return; }
    const BOOL room = [c[@"room"] boolValue];
    NSAlert *a = [self shaderQuestion:c];
    [a beginSheetModalForWindow:self->_window completionHandler:^(NSModalResponse r) { if (room && r == NSAlertFirstButtonReturn) [self startShaders]; }];
  }];
}
- (NSAlert *)shaderQuestion:(NSDictionary *)c {
  const long all = [c[@"pipelines"] longValue], missing = [c[@"missing"] longValue];
  const BOOL room = [c[@"room"] boolValue];
  NSAlert *a = [NSAlert new];
  a.messageText = room ? [NSString stringWithFormat:@"Build %@ shaders?", thousands(missing)] : @"Not enough space on the disk";
  const long most = [c[@"seconds"] longValue];
  NSString *time = most >= 5400 ? between([c[@"seconds_low"] doubleValue] / 3600, most / 3600.0, @"hours") : hours(most);
  NSString *space = [NSString stringWithFormat:@"%@. The disk has %ld GB free", room ? between([c[@"gb_low"] doubleValue], [c[@"gb"] doubleValue], @"GB") : [NSString stringWithFormat:@"up to %.0f GB", MAX(1, [c[@"gb"] doubleValue])], [c[@"free"] longValue]];
  a.informativeText = !room ? [NSString stringWithFormat:@"The %@ missing shaders can need %@, and %ld GB of it always stay free. Nothing was started.", thousands(missing), space, [c[@"keep"] longValue]]
    : [NSString stringWithFormat:@"%@ of %@ are built. The rest takes %@ and %@. The Mac is busy meanwhile.\n\nThey go into a new folder. Your present shaders stay as they are until all are built and checked. You can stop at any time and continue later. When you press Play, it stops for the game. It also stops by itself when the disk gets full.",
                         thousands(all - missing), thousands(all), time, space];
  if (room) [a addButtonWithTitle:@"Build"];
  [a addButtonWithTitle:room ? @"Cancel" : @"OK"];
  return a;
}
- (void)shaderProblem:(NSData *)d or:(NSString *)other {   // what the tool says stays until the next try
  id o = d.length ? [NSJSONSerialization JSONObjectWithData:d options:0 error:nil] : nil;
  NSString *e = [o isKindOfClass:NSDictionary.class] ? o[@"error"] : nil;
  _shaderError = [e isKindOfClass:NSString.class] && e.length ? e : other;
  [self shaderBusy:nil];
}
- (void)startShaders {
  [self shaderBusy:@"Starting"];
  [self shaderTool:@"start" then:^(int code, NSData *d) {
    if (code) [self shaderProblem:d or:@"The build did not start"];
    else { _shaderError = nil; [self shaderBusy:nil]; }
  }];
}

static NSString *slotNote(XlSlot *s) {   // the last save: when, and the mission
  if (!s) return @"";
  if (s.missing) return [@"Its folder is gone: " stringByAppendingString:s.folder];
  if (s.fresh) return @"Starts at the beginning";
  NSDateFormatter *f = [NSDateFormatter new];
  f.locale = [NSLocale localeWithLocaleIdentifier:@"en_US"];
  [f setLocalizedDateFormatFromTemplate:@"dMMMjmm"];
  return [NSString stringWithFormat:@"%@%@", s.place ? [s.place stringByAppendingString:@" · "] : @"", [f stringFromDate:s.played]];
}
- (NSView *)slotRow {
  NSView *row = [self menuRow:@"slot" name:@"Slot" titles:@[]];
  _controls[@"slot"].action = @selector(slotChosen:);
  return row;
}
- (void)refreshSlots {
  NSString *err = nil;
  XlSlot *now = nil;
  _slots = xlSlots(xlRoot(), &now, &err);
  _slot = now;
  NSPopUpButton *p = (NSPopUpButton *)_controls[@"slot"];
  [p removeAllItems];
  void (^add)(NSString *, NSInteger) = ^(NSString *title, NSInteger tag) {   // not addItemWithTitle:, which takes out an entry of the same name
    NSMenuItem *i = [[NSMenuItem alloc] initWithTitle:title action:nil keyEquivalent:@""];
    i.tag = tag;
    [p.menu addItem:i];
  };
  for (XlSlot *s in _slots) add(s.name, s.number);
  if (!_slots.count) add(_slots ? @"First game" : @"Not readable", 0);
  if (_slots) {
    [p.menu addItem:NSMenuItem.separatorItem];
    add(@"New Slot…", -1);
    if (now) add([NSString stringWithFormat:@"Rename “%@”…", now.name], -2);
  }
  [p selectItemWithTag:now.number];
  for (NSMenuItem *i in p.itemArray) for (XlSlot *s in _slots) if (i.tag == s.number) i.subtitle = slotNote(s);
  NSString *note = slotNote(now);
  [self note:@"slot" text:err ?: note warn:err || now.missing];
  _controls[@"slot"].toolTip = now.folder;
}
- (void)slotChosen:(NSPopUpButton *)p {
  const NSInteger tag = p.selectedItem.tag;
  NSString *err = nil;
  if (tag > 0) _saveError = xlChooseSlot(xlRoot(), (int)tag, &err) ? nil : err;
  [self refresh];   // the menu shows the chosen slot again
  if (tag < 0) [self askName:tag == -2 text:tag == -2 ? _slot.name : @"" fault:nil];
}
- (void)askName:(BOOL)rename text:(NSString *)text fault:(NSString *)fault {
  const int number = _slot.number;
  NSAlert *a = [NSAlert new];
  a.messageText = rename ? @"Rename this slot" : @"New slot";
  a.informativeText = fault ?: rename ? @"Only the name changes, not the saves." : @"It begins at the beginning of the game and has its own saves. Your other slots stay as they are.";
  NSTextField *f = [[NSTextField alloc] initWithFrame:NSMakeRect(0, 0, 230, 24)];
  f.stringValue = text;
  f.placeholderString = rename ? [NSString stringWithFormat:@"Slot %d", number] : @"Name, if you like";
  a.accessoryView = f;
  [a addButtonWithTitle:rename ? @"Rename" : @"Create"];
  [a addButtonWithTitle:@"Cancel"];
  [a layout];
  a.window.initialFirstResponder = f;
  [a beginSheetModalForWindow:_window completionHandler:^(NSModalResponse r) {
    if (r != NSAlertFirstButtonReturn) return;
    NSString *err = nil;
    const BOOL ok = rename ? xlRenameSlot(xlRoot(), number, f.stringValue, &err) : xlNewSlot(xlRoot(), f.stringValue, &err) != nil;
    [self refresh];
    if (!ok) dispatch_async(dispatch_get_main_queue(), ^{ [self askName:rename text:f.stringValue fault:err]; });
  }];
}

- (NSView *)choiceRow:(NSString *)key name:(NSString *)name titles:(NSArray<NSString *> *)titles {
  XlChoice *c = [XlChoice segmentedControlWithLabels:titles trackingMode:NSSegmentSwitchTrackingSelectOne
                                                                  target:self action:@selector(changed:)];
  CGFloat w = 0;
  for (NSString *t in titles) w = MAX(w, ceil([t sizeWithAttributes:@{NSFontAttributeName: [NSFont systemFontOfSize:13 weight:NSFontWeightMedium]}].width) + 20);
  for (NSUInteger i = 0; i < titles.count; i++) [c setWidth:w forSegment:(NSInteger)i];
  _controls[key] = c;
  return [self row:key name:name control:c];
}

- (NSView *)switchRow:(NSString *)key name:(NSString *)name {
  XlSwitch *w = [XlSwitch new];
  [w setButtonType:NSButtonTypeSwitch];
  w.title = @"";
  w.cell.accessibilitySubrole = NSAccessibilitySwitchSubrole;   // screen readers see the cell
  w.target = self;
  w.action = @selector(changed:);
  _controls[key] = w;
  return [self row:key name:name control:w];
}

- (NSView *)folderRow:(NSString *)key name:(NSString *)name reset:(NSString *)reset {
  NSButton *choose = [NSButton buttonWithTitle:@"Choose…" target:self action:@selector(choose:)];
  NSButton *def = [NSButton buttonWithTitle:reset target:self action:@selector(useDefault:)];
  def.identifier = key;
  def.accessibilityLabel = [NSString stringWithFormat:@"%@: %@", name, reset];
  _defaults[key] = def;
  _controls[key] = choose;
  NSStackView *buttons = [NSStackView stackViewWithViews:@[def, choose]];
  buttons.spacing = 6;
  NSView *row = [self row:key name:name control:buttons];
  choose.accessibilityLabel = [NSString stringWithFormat:@"Choose the %@", name.lowercaseString];
  return row;
}

- (NSView *)group:(NSString *)title rows:(NSArray<NSView *> *)rows {
  XlCard *card = [XlCard new];
  NSView *prev = nil;
  for (NSView *r in rows) {
    r.translatesAutoresizingMaskIntoConstraints = NO;
    [card addSubview:r];
    [r.leadingAnchor constraintEqualToAnchor:card.leadingAnchor].active = YES;
    [r.trailingAnchor constraintEqualToAnchor:card.trailingAnchor].active = YES;
    [r.topAnchor constraintEqualToAnchor:prev ? prev.bottomAnchor : card.topAnchor].active = YES;
    if (prev) {
      NSBox *line = [NSBox new];
      line.boxType = NSBoxSeparator;
      line.translatesAutoresizingMaskIntoConstraints = NO;
      [card addSubview:line];
      [line.leadingAnchor constraintEqualToAnchor:card.leadingAnchor constant:14].active = YES;
      [line.trailingAnchor constraintEqualToAnchor:card.trailingAnchor constant:-14].active = YES;
      [line.centerYAnchor constraintEqualToAnchor:r.topAnchor].active = YES;
    }
    prev = r;
  }
  [prev.bottomAnchor constraintEqualToAnchor:card.bottomAnchor].active = YES;
  [card.widthAnchor constraintEqualToConstant:kFormWidth - 40].active = YES;
  NSStackView *g = xlColumn(@[xlText(title, 13, NSFontWeightSemibold, NSColor.labelColor), card], 7);
  return g;
}

// Layout

- (NSView *)buildSide {
  XlSidePanel *side = [XlSidePanel new];
  side.appearance = [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua];
  _frame = [XlFrameView new];
  _summary = xlWrap(14, xlOnInk(0.85), kSideWidth - 48);
  NSMutableArray *icons = [NSMutableArray array], *texts = [NSMutableArray array], *rows = [NSMutableArray array];
  for (int i = 0; i < 3; i++) {
    NSImageView *iv = [NSImageView new];
    [iv.widthAnchor constraintEqualToConstant:16].active = YES;
    NSTextField *t = xlWrap(13, xlOnInk(0.88), kSideWidth - 48 - 23);
    NSStackView *r = [NSStackView stackViewWithViews:@[iv, t]];
    r.alignment = NSLayoutAttributeFirstBaseline;
    r.spacing = 7;
    [icons addObject:iv];
    [texts addObject:t];
    [rows addObject:r];
  }
  _checkIcons = icons;
  _checkTexts = texts;
  NSStackView *top = xlColumn(@[xlText(@"XNative", 32, NSFontWeightBold, xlOnInk(1)), _frame, _summary], 16);
  NSStackView *checks = xlColumn(rows, 10);

  _problem = xlWrap(11, xlRGB(0xFFB38A), kSideWidth - 48);
  _play = [XlPlayButton new];
  _play.title = @"Play";
  _play.bordered = NO;
  _play.target = self;
  _play.action = @selector(play:);
  _play.keyEquivalent = @"\r";
  NSStackView *bottom = xlColumn(@[checks, _problem, _play], 12);
  [bottom setCustomSpacing:20 afterView:checks];
  for (NSView *v in @[top, bottom]) {
    v.translatesAutoresizingMaskIntoConstraints = NO;
    [side addSubview:v];
    [v.leadingAnchor constraintEqualToAnchor:side.leadingAnchor constant:24].active = YES;
  }
  [NSLayoutConstraint activateConstraints:@[
    [side.widthAnchor constraintEqualToConstant:kSideWidth],
    [top.topAnchor constraintEqualToAnchor:side.topAnchor constant:46],
    [bottom.bottomAnchor constraintEqualToAnchor:side.bottomAnchor constant:-24],
    [bottom.topAnchor constraintGreaterThanOrEqualToAnchor:top.bottomAnchor constant:12],
  ]];
  return side;
}

// Window and settings
- (void)buildWindow {
  NSArray *(^titles)(NSString *) = ^(NSString *k) { NSMutableArray *a = [NSMutableArray array]; for (NSArray *c in xlChoices(k)) [a addObject:c[1]]; return a; };
  NSView *start = [self group:@"Before the start" rows:@[
    [self slotRow],
    [self choiceRow:@"console" name:@"Console" titles:titles(@"console")],
    [self menuRow:@"display_res" name:@"Output resolution" titles:titles(@"display_res")],
    [self menuRow:@"render_scale" name:@"Quality preset" titles:titles(@"render_scale")],
    [self switchRow:@"hdr" name:@"HDR"],
    [self shaderRow]]];
  _notes[@"menu"] = xlWrap(12, NSColor.secondaryLabelColor, kFormWidth - 40);
  _fold = [NSButton buttonWithTitle:@"Folders" target:self action:@selector(toggleFolders:)];
  _fold.bordered = NO;
  _fold.font = [NSFont systemFontOfSize:13 weight:NSFontWeightMedium];
  _fold.imagePosition = NSImageLeading;
  _fold.contentTintColor = NSColor.labelColor;
  NSStackView *folders = (NSStackView *)[self group:@"" rows:@[
    [self folderRow:@"game" name:@"Game folder" reset:@"Use Default"]]];
  folders.arrangedSubviews[0].hidden = YES;
  _folders = folders;
  NSStackView *form = xlColumn(@[start, _notes[@"menu"], _fold, folders], 14);
  [form setCustomSpacing:8 afterView:_fold];
  NSView *side = [self buildSide], *content = [NSView new];
  for (NSView *v in @[side, form]) { v.translatesAutoresizingMaskIntoConstraints = NO; [content addSubview:v]; }
  [NSLayoutConstraint activateConstraints:@[
    [side.leadingAnchor constraintEqualToAnchor:content.leadingAnchor], [side.topAnchor constraintEqualToAnchor:content.topAnchor], [side.bottomAnchor constraintEqualToAnchor:content.bottomAnchor],
    [form.leadingAnchor constraintEqualToAnchor:side.trailingAnchor constant:20], [form.topAnchor constraintEqualToAnchor:content.topAnchor constant:22],
    [form.bottomAnchor constraintLessThanOrEqualToAnchor:content.bottomAnchor constant:-22],
    [content.widthAnchor constraintEqualToConstant:kSideWidth + kFormWidth], [content.heightAnchor constraintGreaterThanOrEqualToConstant:540]]];
  _window = [[XlWindow alloc] initWithContentRect:NSMakeRect(0, 0, kSideWidth + kFormWidth, 540)
                                        styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskFullSizeContentView
                                          backing:NSBackingStoreBuffered defer:YES];
  _window.title = @"XNative";
  _window.movable = NO;   // XlWindow moves itself
  _window.restorable = NO; _window.releasedWhenClosed = NO; _window.titleVisibility = NSWindowTitleHidden; _window.titlebarAppearsTransparent = YES;
  _window.delegate = self;
  _window.contentView = content;
  [self openFolders:NO];
  [self refresh];
  __weak XlController *me = self;
  _tick = [NSTimer scheduledTimerWithTimeInterval:1 repeats:YES block:^(NSTimer *t) {
    XlController *c = me;
    if (!c) { [t invalidate]; return; }
    const BOOL was = c->_building;
    [c refreshShaders];
    if (was && !c->_building) [c refresh];   // the new shaders may be in use from now on
  }];
  [_window setContentSize:content.fittingSize];
}
- (void)openFolders:(BOOL)open {
  _folders.hidden = !open;
  _fold.image = [NSImage imageWithSystemSymbolName:open ? @"chevron.down" : @"chevron.right" accessibilityDescription:nil];
  _fold.accessibilityLabel = open ? @"Folders, shown" : @"Folders, hidden";
}
- (void)toggleFolders:(id)sender { (void)sender; [self openFolders:_folders.hidden]; [_window setContentSize:_window.contentView.fittingSize]; }

- (void)note:(NSString *)key text:(NSString *)t warn:(BOOL)warn {
  _notes[key].stringValue = t;
  _notes[key].textColor = warn ? xlWarn() : NSColor.secondaryLabelColor;
  _notes[key].hidden = !t.length;
}
- (void)check:(NSUInteger)i ok:(BOOL)ok text:(NSString *)t {
  _checkTexts[i].stringValue = t;
  _checkIcons[i].image = [NSImage imageWithSystemSymbolName:ok ? @"checkmark.circle.fill" : @"exclamationmark.triangle.fill" accessibilityDescription:ok ? @"Fine" : @"Problem"];
  _checkIcons[i].contentTintColor = ok ? xlSignal() : xlRGB(0xFFB38A);
}
static NSString *xlShort(NSString *path) {   // inside the project folder: without it
  NSString *root = [xlRoot().stringByStandardizingPath stringByAppendingString:@"/"], *p = path.stringByStandardizingPath;
  return [p hasPrefix:root] ? [p substringFromIndex:root.length] : path.stringByAbbreviatingWithTildeInPath;
}
- (XlPlan)plan {
  NSString *run = xlRunPath();
  XlRequest rq = xlPlayRequest(_s, xlReadVersionFile(xlVersionFilePath(), xlRoot(), nil), xlRoot());
  XlPlan p = xlPlan(rq, run, xlEnviron(), xlPackRoots(_s, run));
  if (p.ok && access(run.fileSystemRepresentation, X_OK)) { p.ok = NO; p.error = [NSString stringWithFormat:@"The game program is missing: %@", run]; }
  return p;
}
- (void)refresh {
  [self refreshSlots];
  [self refreshShaders];
  for (NSString *k in @[@"console", @"display_res", @"render_scale"]) {
    const NSInteger at = (NSInteger)xlChoiceAt(k, xlEnum(_s, k));
    if ([_controls[k] isKindOfClass:NSPopUpButton.class]) [(NSPopUpButton *)_controls[k] selectItemAtIndex:at];
    else ((NSSegmentedControl *)_controls[k]).selectedSegment = at;
  }
  ((NSButton *)_controls[@"hdr"]).state = xlBool(_s, @"hdr") ? NSControlStateValueOn : NSControlStateValueOff;
  const BOOL s = [xlEnum(_s, @"console") isEqual:@"seriess"];

  // what the menu in the game was set to last
  XnGm gm;
  xnGmInit(&gm);
  int err = 0;
  char *text = xnPfRead([xlRoot() stringByAppendingPathComponent:@"runs/play/graphics.txt"].fileSystemRepresentation, &err);
  if (text) (void)xnGmLoad(&gm, text);
  free(text);

  NSString *res = xlEnum(_s, @"display_res"), *scale = xlEnum(_s, @"render_scale");
  const uint32_t out = xlResHeight(res), in = xlRenderHeight(res, scale);
  _frame.renderText = [NSString stringWithFormat:@"%up", in];
  _frame.outputText = [NSString stringWithFormat:@"%up", out];
  _frame.fraction = (CGFloat)in / out;
  [self note:@"console" text:@"" warn:NO];
  [self note:@"display_res" text:@"" warn:NO];
  [self note:@"render_scale" text:[NSString stringWithFormat:@"The game renders at %up", in] warn:NO];
  [self note:@"hdr" text:@"Needs an HDR screen" warn:NO];
  [self note:@"menu" text:@"Everything else is in the game's menu: View + Menu on the controller, or G on the keyboard." warn:NO];
  NSMutableString *about = [NSMutableString stringWithFormat:@"%@, %up upscaled to %up.", s ? @"Series S" : @"Series X", in, out];
  if (!s) [about appendFormat:@"\nProfile: %s", gm.active >= 0 ? xnGmNamed(&gm) : xnGmProfileName(XN_GM_P_NEAR)];   // the first time the game picks it
  _summary.stringValue = about;

  NSString *gameWhy = nil;
  NSString *exe = xlGameExe(_s, &gameWhy);
  [self note:@"game" text:exe ? xlShort(exe.stringByDeletingLastPathComponent) : xlString(_s, @"game").length ? xlString(_s, @"game") : xlShort(xlDefaultGameDir()) warn:!exe];
  _defaults[@"game"].hidden = !xlString(_s, @"game").length;

  XlVersionFile v = xlReadVersionFile(xlVersionFilePath(), xlRoot(), nil);
  const BOOL ready = !v.error && xlShadersReady(xlCacheInUse(v.cache, v.pack));
  [self check:0 ok:exe != nil text:exe ? @"Game found" : @"Game not found"];
  [self check:1 ok:!v.error text:v.error ? @"This version cannot be started" : [@"Version " stringByAppendingString:[v.version stringByReplacingOccurrencesOfString:@"version-" withString:@""]]];
  [self check:2 ok:ready text:ready ? @"Shaders ready" : v.error ? @"Shaders not checked" : @"Shaders are built while you play"];
  XlPlan p = [self plan];
  _problem.stringValue = _saveError ?: p.ok ? @"" : exe ? p.error : gameWhy;
  _problem.hidden = !_problem.stringValue.length;
  _play.enabled = p.ok;
}
- (void)save {
  NSString *err = nil;
  _saveError = xlSave(_s, _path, &err) ? nil : [@"The settings could not be saved: " stringByAppendingString:err ?: @"unknown error"];
  [self refresh];
}
- (void)changed:(NSControl *)c {
  NSString *k = c.identifier;
  if ([k isEqual:@"hdr"]) _s[k] = @(((NSButton *)c).state == NSControlStateValueOn);
  else _s[k] = xlChoices(k)[(NSUInteger)([c isKindOfClass:NSPopUpButton.class] ? ((NSPopUpButton *)c).indexOfSelectedItem : ((NSSegmentedControl *)c).selectedSegment)][0];
  [self save];
}
- (void)useDefault:(NSButton *)b { _s[b.identifier] = @""; [self save]; }
- (void)choose:(NSButton *)b {
  NSOpenPanel *p = [NSOpenPanel openPanel];
  p.canChooseDirectories = YES;
  p.canChooseFiles = YES;
  p.message = @"Choose the game's folder, or its .exe.";
  NSString *k = b.identifier;
  [p beginSheetModalForWindow:_window completionHandler:^(NSModalResponse r) {
    if (r != NSModalResponseOK || !p.URL.path) return;
    self->_s[k] = p.URL.path;
    [self save];
  }];
}
- (void)play:(id)sender {
  if (shadersBuilding()) {   // the game needs the memory and the graphics chip: the build stops, keeps what it has, and "Continue" goes on with it later
    _play.enabled = NO;
    [self shaderBusy:@"Stopping for the game"];
    [self shaderTool:@"stop" then:^(int code, NSData *d) {
      (void)d;
      [self shaderBusy:nil];
      self->_play.enabled = YES;
      if (!code && !shadersBuilding()) [self play:nil];
      else [self note:@"shaders" text:@"Still stopping. Press Play again in a moment." warn:YES];
    }];
    return;
  }
  (void)sender;
  [self save];
  if (_saveError) return;
  XlPlan p = [self plan];
  if (!p.ok) { [self refresh]; return; }
  const char *with = getenv("XN_PLAY_WITH");   // tools/play/open-launcher.sh: a script that makes room for the game, keeps its log and starts `--run --play` with the same settings
  const BOOL script = with && *with;
  NSString *err = nil, *drive = xlLaunchDrive(p.launch) ?: @"";
  int held = -1;   // the script's `--run --play` takes the lock itself and would find it taken
  if (!xlSlotReady(xlRoot(), drive, &err) || (!script && !xlSlotHold(xlRoot(), drive, &held, &err))) {   // gone, being played, or no backup: said here, because this window is away afterwards
    [self refresh];
    _problem.stringValue = err;
    _problem.hidden = NO;
    return;
  }
  if (script) {
    execl("/bin/bash", "bash", with, xlRunPath().stringByDeletingLastPathComponent.fileSystemRepresentation, _path.fileSystemRepresentation, (char *)NULL);
    err = @(strerror(errno));
  } else {
    fprintf(stderr, "[launcher] exec %s\n", xlCommandLine(p.launch).UTF8String);
    xlExec(p.launch, xlEnviron(), &err);
    if (held >= 0) close(held);   // no game: the next Play, here or elsewhere, may take the slot
  }
  NSAlert *a = [NSAlert new];
  a.messageText = @"The game could not be started";
  a.informativeText = err ?: @"unknown error";
  a.alertStyle = NSAlertStyleCritical;
  [a beginSheetModalForWindow:_window completionHandler:nil];
}

- (void)applicationDidFinishLaunching:(NSNotification *)n {
  (void)n;
  NSApp.mainMenu = xlMenuBar();
  [self buildWindow];
  [_window center];
  [_window makeKeyAndOrderFront:nil];
  [NSApp activate];
}
- (void)applicationDidBecomeActive:(NSNotification *)n { (void)n; if (_window) [self refresh]; }   // the game's menu may have written its file
- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)app { (void)app; return YES; }

// The window as it is drawn, without showing it: for looking at a change.
- (BOOL)picture:(NSString *)to dark:(BOOL)dark folders:(BOOL)open {
  [self buildWindow];
  _window.appearance = [NSAppearance appearanceNamed:dark ? NSAppearanceNameDarkAqua : NSAppearanceNameAqua];
  [self openFolders:open];
  [_window setContentSize:_window.contentView.fittingSize];
  NSView *v = _window.contentView.superview;
  [v layoutSubtreeIfNeeded];
  NSBitmapImageRep *r = [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:NULL pixelsWide:(NSInteger)v.bounds.size.width * 2 pixelsHigh:(NSInteger)v.bounds.size.height * 2 bitsPerSample:8 samplesPerPixel:4
                                                                  hasAlpha:YES isPlanar:NO colorSpaceName:NSCalibratedRGBColorSpace bytesPerRow:0 bitsPerPixel:0];
  r.size = v.bounds.size;
  [_window.effectiveAppearance performAsCurrentDrawingAppearance:^{
    [NSGraphicsContext saveGraphicsState];
    NSGraphicsContext.currentContext = [NSGraphicsContext graphicsContextWithBitmapImageRep:r];
    [NSColor.windowBackgroundColor setFill];
    NSRectFill(v.bounds);
    [NSGraphicsContext restoreGraphicsState];
  }];
  [v cacheDisplayInRect:v.bounds toBitmapImageRep:r];
  return [[r representationUsingType:NSBitmapImageFileTypePNG properties:@{}] writeToFile:to atomically:YES];
}
@end

static void xlUsage(FILE *f) {
  fprintf(f, "usage: xnative_launcher [--settings <file>]   the window\n"
             "       xnative_launcher --slot [number or name]   the save folder of the chosen slot or of that one\n"
             "       xnative_launcher --run ...             start the game without the window (see --run --help)\n"
             "       xnative_launcher [--settings <file>] --picture <file.png> [--dark] [--folders]\n"
             "                                              draws the window into a file, shows nothing\n"
             "  --settings <file>  default: <project>/data/config/settings.json\n");
}
int main(int argc, char **argv) {
  if (argc > 1 && !strcmp(argv[1], "--slot")) return xlSlotMain(argc, argv);
  for (int i = 1; i < argc && strcmp(argv[i], "--"); i++)
    if (!strcmp(argv[i], "--run")) return xlRunMain(argc, argv);
  @autoreleasepool {
    NSString *settings = nil, *picture = nil;
    BOOL dark = NO, folders = NO;
    for (int i = 1; i < argc; i++) {
      if (!strcmp(argv[i], "--settings") && i + 1 < argc) settings = @(argv[++i]);
      else if (!strcmp(argv[i], "--picture") && i + 1 < argc) picture = @(argv[++i]);
      else if (!strcmp(argv[i], "--dark")) dark = YES;
      else if (!strcmp(argv[i], "--folders")) folders = YES;
      else if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) { xlUsage(stdout); return 0; }
      else if (!strncmp(argv[i], "-psn_", 5)) continue;   // Finder's process number
      else { xlUsage(stderr); return 2; }
    }
    NSString *path = xlSettingsPath(settings);
    NSMutableArray<NSString *> *notes = [NSMutableArray array];
    NSMutableDictionary *s = xlLoad(path, notes);
    for (NSString *n in notes) fprintf(stderr, "[launcher] %s\n", n.UTF8String);
    [NSApplication sharedApplication];
    XlController *c = [[XlController alloc] initWithSettings:s path:path];
    if (picture) return [c picture:picture dark:dark folders:folders] ? 0 : 1;
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
    NSApp.delegate = c;
    [NSApp run];
  }
  return 0;
}
