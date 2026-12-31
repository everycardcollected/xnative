// The player's slots: list, names, folders, backups and the lock (xn_slot.h).
#import "xn_slot.h"
#import "xn_launch.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

enum { XL_NAME_MAX = 40 };

@implementation XlSlot
@end

static BOOL fail(NSString **error, NSString *why) { if (error) *error = why; return NO; }
static NSString *listPath(NSString *root) { return [root stringByAppendingPathComponent:@"runs/play/slots.txt"]; }
static BOOL isFolder(NSString *p) { BOOL d = NO; return [NSFileManager.defaultManager fileExistsAtPath:p isDirectory:&d] && d; }
static NSString *playFolder(NSString *root) { return [[root stringByAppendingPathComponent:@"runs/play"] stringByAppendingString:@"/"]; }
static NSString *trimmed(NSString *s) { return [s stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet]; }

// The newest save: a container "saves/SARC....", in it a folder for every version. Its short part starts with a 6 and holds the save's name at 36, two bytes a letter.
static void look(XlSlot *s) {
  NSFileManager *fm = NSFileManager.defaultManager;
  s.missing = !isFolder(s.path);
  NSString *saves = [s.path stringByAppendingPathComponent:@"saves"], *newest = nil;
  struct timespec best = {0};
  for (NSString *c in [fm contentsOfDirectoryAtPath:saves error:nil]) {
    if (![c hasPrefix:@"SARC"]) continue;
    NSString *in = [saves stringByAppendingPathComponent:c];
    for (NSString *v in [fm contentsOfDirectoryAtPath:in error:nil]) {
      struct stat st;
      NSString *dir = [in stringByAppendingPathComponent:v];
      if (stat([dir stringByAppendingPathComponent:@"manifest"].fileSystemRepresentation, &st)) continue;
      if (newest && (st.st_mtimespec.tv_sec < best.tv_sec || (st.st_mtimespec.tv_sec == best.tv_sec && st.st_mtimespec.tv_nsec <= best.tv_nsec))) continue;
      newest = dir;
      best = st.st_mtimespec;
    }
  }
  s.fresh = !newest;
  if (!newest) return;
  s.played = [NSDate dateWithTimeIntervalSince1970:best.tv_sec];
  for (NSString *part in @[@"0", @"1"]) {
    NSData *d = [NSData dataWithContentsOfFile:[newest stringByAppendingPathComponent:part] options:NSDataReadingMappedIfSafe error:nil];
    const uint8_t *b = d.bytes;
    if (d.length != 296 || b[0] != 6 || b[1] || b[2] || b[3]) continue;
    NSUInteger n = 36;
    while (n + 1 < d.length && (b[n] || b[n + 1])) n += 2;
    NSString *t = [[NSString alloc] initWithData:[d subdataWithRange:NSMakeRange(36, n - 36)] encoding:NSUTF16LittleEndianStringEncoding];
    const NSRange end = [t rangeOfString:@") "];
    if ([t hasPrefix:@"("] && end.location != NSNotFound) t = [t substringFromIndex:NSMaxRange(end)];   // "(Autosave) "
    if (trimmed(t).length && ![t rangeOfCharacterFromSet:NSCharacterSet.controlCharacterSet].length) s.place = trimmed(t);
  }
}
static XlSlot *make(NSString *root, int number, NSString *folder, NSString *name) {
  XlSlot *s = [XlSlot new];
  s.number = number; s.name = name; s.folder = folder;
  s.path = [root stringByAppendingPathComponent:folder];
  return s;
}
static NSString *defaultName(int number) { return [NSString stringWithFormat:@"Slot %d", number]; }
// The number meant with "3" or "Slot 3"; 0: a name.
static int meantNumber(NSString *s) {
  s = trimmed(s).lowercaseString;
  if ([s hasPrefix:@"slot"]) s = trimmed([s substringFromIndex:4]);
  return s.length && s.length < 7 && ![s stringByTrimmingCharactersInSet:NSCharacterSet.decimalDigitCharacterSet].length ? s.intValue : 0;
}
static NSString *nameFault(NSString *name, NSArray<XlSlot *> *all, int but) {
  if (!trimmed(name).length) return @"The name is missing.";
  if (trimmed(name).length > XL_NAME_MAX) return [NSString stringWithFormat:@"The name is too long: %d letters at most.", XL_NAME_MAX];
  if ([trimmed(name) rangeOfCharacterFromSet:NSCharacterSet.controlCharacterSet].length || [name containsString:@"|"]) return @"The name can't contain \"|\" or a line break.";
  // PLAY_STORY takes a number or a name: "3" and "Slot 3" always mean slot 3.
  if (![trimmed(name) stringByTrimmingCharactersInSet:NSCharacterSet.decimalDigitCharacterSet].length) return @"The name can't be only a number.";
  if (meantNumber(name) && meantNumber(name) != but) return [NSString stringWithFormat:@"\"%@\" is the name of another slot.", trimmed(name)];
  for (XlSlot *s in all) if (s.number != but && [s.name caseInsensitiveCompare:trimmed(name)] == NSOrderedSame) return [NSString stringWithFormat:@"There is a slot named \"%@\" already.", s.name];
  return nil;
}

static NSArray<XlSlot *> *listed(NSString *root, XlSlot **chosen, NSString **error, BOOL inside) {   // inside NO: only the list, no save folder is read
  NSMutableArray<XlSlot *> *all = [NSMutableArray array];
  int at = 0;
  NSError *err = nil;
  NSString *file = listPath(root), *text = [NSString stringWithContentsOfFile:file encoding:NSUTF8StringEncoding error:&err];
  struct stat st;
  if (!text && (!lstat(file.fileSystemRepresentation, &st) || errno != ENOENT)) { fail(error, [NSString stringWithFormat:@"The list of slots can't be read: %@", file]); return nil; }
  if (!text) {
    if (isFolder([root stringByAppendingPathComponent:@"runs/play/t_drive"])) [all addObject:make(root, 1, @"runs/play/t_drive", defaultName(1))];
    if (isFolder([root stringByAppendingPathComponent:@"runs/play/t_drive_newgame"])) [all addObject:make(root, 2, @"runs/play/t_drive_newgame", defaultName(2))];
    at = all.firstObject.number;
  }
  int n = 0;
  for (NSString *raw in [text componentsSeparatedByString:@"\n"]) {
    n++;
    NSString *line = trimmed(raw);
    if (!line.length || [line hasPrefix:@"#"]) continue;
    const NSRange eq = [line rangeOfString:@"="];
    NSString *key = eq.length ? trimmed([line substringToIndex:eq.location]) : @"", *v = eq.length ? trimmed([line substringFromIndex:eq.location + 1]) : @"", *why = @"not understood";
    if ([key isEqual:@"chosen"] && !at && v.intValue > 0) { at = v.intValue; continue; }
    const NSRange bar = [v rangeOfString:@"|"];
    if ([key hasPrefix:@"slot "] && [key substringFromIndex:5].intValue > 0 && bar.length) {
      const int number = [key substringFromIndex:5].intValue;
      NSString *folder = trimmed([v substringToIndex:bar.location]), *name = trimmed([v substringFromIndex:bar.location + 1]);
      why = nameFault(name, all, number);
      if (![folder hasPrefix:@"runs/play/"] || [[folder componentsSeparatedByString:@"/"] containsObject:@".."] || [folder hasSuffix:@"/"]) why = @"no folder in runs/play";
      for (XlSlot *s in all) if (s.number == number || [s.folder caseInsensitiveCompare:folder] == NSOrderedSame) why = @"the same number or folder twice";
      if (!why) { [all addObject:make(root, number, folder, name)]; continue; }
    }
    fail(error, [NSString stringWithFormat:@"%@ line %d: %@", file, n, why]);
    return nil;
  }
  XlSlot *it = nil;
  for (XlSlot *s in all) { if (inside) look(s); if (s.number == at) it = s; }
  if (text && !it) { fail(error, [NSString stringWithFormat:@"%@: the chosen slot is not in the list", file]); return nil; }
  if (chosen) *chosen = it;
  return all;
}
NSArray<XlSlot *> *xlSlots(NSString *root, XlSlot **chosen, NSString **error) { return listed(root, chosen, error, YES); }

// Whose folder a path means
static NSString *absolute(NSString *p) {
  p = p.stringByExpandingTildeInPath;
  return p.isAbsolutePath ? p : [NSFileManager.defaultManager.currentDirectoryPath stringByAppendingPathComponent:p];
}
// Where a path leads for the system, also when its end isn't there yet: links and ".." as mkdir and open would follow them.
static NSString *leads(NSString *p) {
  char b[PATH_MAX];
  if (realpath(p.fileSystemRepresentation, b)) return @(b);
  NSString *up = p.stringByDeletingLastPathComponent, *last = p.lastPathComponent;
  if (!up.length || up.length >= p.length) return p;
  up = leads(up);
  return [last isEqual:@".."] ? up.stringByDeletingLastPathComponent : [last isEqual:@"."] ? up : [up stringByAppendingPathComponent:last];
}
// The same path without ".", "..", doubled and trailing slashes, by its text alone: a link keeps its name.
static NSString *tidy(NSString *p) {
  NSMutableArray<NSString *> *a = [NSMutableArray array];
  for (NSString *c in p.pathComponents) {
    if ([c isEqual:@"/"] || [c isEqual:@"."]) continue;
    if (![c isEqual:@".."]) [a addObject:c]; else if (a.count) [a removeLastObject];
  }
  return [@"/" stringByAppendingString:[a componentsJoinedByString:@"/"]];
}
static BOOL under(NSString *dir, NSString *p) {   // or the folder itself; the disk takes "T_Drive" for "t_drive"
  dir = dir.lowercaseString; p = p.lowercaseString;
  return [p isEqual:dir] || [p hasPrefix:[dir stringByAppendingString:@"/"]];
}
BOOL xlPlayersFolder(NSString *root, NSString *path) {
  path = absolute(path);
  NSString *real = leads(path);
  // By name in any checkout: the launcher of a worktree has a root of its own, but the player's folders are in the main one.
  for (NSString *p in @[tidy(path), real]) {
    NSString *in = [p.lowercaseString stringByAppendingString:@"/"];
    if ([in containsString:@"/runs/play/"] || [in containsString:@"/data/t_drive/"]) return YES;
  }
  // And where ours lead to, should one of them be a link.
  NSMutableArray<NSString *> *mine = [@[[root stringByAppendingPathComponent:@"runs/play"], [root stringByAppendingPathComponent:@"data/t_drive"]] mutableCopy];
  for (XlSlot *s in listed(root, NULL, NULL, NO)) [mine addObject:s.path];
  for (NSString *m in mine) if (under(leads(m), real)) return YES;
  return NO;
}
NSString *xlSlotDrive(NSString *root, NSString *path) {
  path = absolute(path);
  NSString *real = leads(path), *play = [root stringByAppendingPathComponent:@"runs/play"], *there = leads(play);
  for (XlSlot *s in listed(root, NULL, NULL, NO)) if ([leads(s.path) caseInsensitiveCompare:real] == NSOrderedSame) return s.path;
  if (under(there, real) && real.length > there.length) return [play stringByAppendingString:[real substringFromIndex:there.length]];
  return [path.pathComponents containsObject:@".."] ? real : tidy(path);
}

static BOOL writeList(NSString *root, NSArray<XlSlot *> *all, int chosen, NSString **error) {
  NSMutableString *t = [NSMutableString stringWithString:@"# The slots of the launcher: number = save folder | name. \"chosen\" is the one played last. Taking a line out never deletes its saves.\n"];
  [t appendFormat:@"chosen = %d\n", chosen];
  for (XlSlot *s in all) [t appendFormat:@"slot %d = %@ | %@\n", s.number, s.folder, s.name];
  NSError *e = nil;
  return [t writeToFile:listPath(root) atomically:YES encoding:NSUTF8StringEncoding error:&e] || fail(error, [@"The list of slots could not be saved: " stringByAppendingString:e.localizedDescription]);
}
static XlSlot *numbered(NSArray<XlSlot *> *all, int number) {
  for (XlSlot *s in all) if (s.number == number) return s;
  return nil;
}
BOOL xlChooseSlot(NSString *root, int number, NSString **error) {
  XlSlot *now = nil;
  NSArray *all = xlSlots(root, &now, error);
  if (!all) return NO;
  if (!numbered(all, number)) return fail(error, @"This slot is no longer in the list.");
  return writeList(root, all, number, error);
}
BOOL xlRenameSlot(NSString *root, int number, NSString *name, NSString **error) {
  XlSlot *now = nil;
  NSArray *all = xlSlots(root, &now, error);
  if (!all) return NO;
  if (!trimmed(name).length) name = defaultName(number);
  NSString *why = nameFault(name, all, number);
  if (why || !numbered(all, number)) return fail(error, why ?: @"This slot is no longer in the list.");
  numbered(all, number).name = trimmed(name);
  return writeList(root, all, now.number, error);
}
XlSlot *xlNewSlot(NSString *root, NSString *name, NSString **error) {
  XlSlot *now = nil;
  NSArray<XlSlot *> *all = xlSlots(root, &now, error);
  if (!all) return nil;
  NSString *why = trimmed(name).length ? nameFault(name, all, 0) : nil;
  if (why) { fail(error, why); return nil; }
  NSFileManager *fm = NSFileManager.defaultManager;
  int number = 2;
  for (XlSlot *s in all) number = MAX(number, s.number);
  NSString *folder = nil;
  NSError *e = nil;
  if (![fm createDirectoryAtPath:[root stringByAppendingPathComponent:@"runs/play/slots"] withIntermediateDirectories:YES attributes:nil error:&e]) { fail(error, e.localizedDescription); return nil; }
  do {   // mkdir never takes a folder that is there
    folder = [NSString stringWithFormat:@"runs/play/slots/slot-%d", ++number];
    errno = 0;
  } while (mkdir([root stringByAppendingPathComponent:folder].fileSystemRepresentation, 0755) && errno == EEXIST);
  if (errno) { fail(error, [NSString stringWithFormat:@"The folder %@ could not be made: %s", folder, strerror(errno)]); return nil; }
  XlSlot *s = make(root, number, folder, trimmed(name).length ? trimmed(name) : defaultName(number));
  // Brightness, controls and so on come along. No save.
  NSString *options = @"pls/settings/settings.xml", *from = [now.path stringByAppendingPathComponent:options], *to = [s.path stringByAppendingPathComponent:options];
  if (from && [fm fileExistsAtPath:from]) {
    [fm createDirectoryAtPath:to.stringByDeletingLastPathComponent withIntermediateDirectories:YES attributes:nil error:nil];
    [fm copyItemAtPath:from toPath:to error:nil];
  }
  look(s);
  return writeList(root, [all arrayByAddingObject:s], number, error) ? s : nil;
}

// Before a start. The lock is a file of its own and lives as long as the process that holds it, the game included: it is handed on to the program
// this process becomes.
static int take(NSString *root, NSString *path, NSString **error) {
  NSString *dir = [root stringByAppendingPathComponent:@"runs/play/slots/playing"], *key = [[path substringFromIndex:playFolder(root).length] stringByReplacingOccurrencesOfString:@"/" withString:@"+"];
  [NSFileManager.defaultManager createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
  const int fd = open([dir stringByAppendingPathComponent:[key stringByAppendingString:@".lock"]].fileSystemRepresentation, O_RDWR | O_CREAT, 0644);
  if (fd < 0) { fail(error, [NSString stringWithFormat:@"The slot can't be locked: %s", strerror(errno)]); return -1; }
  if (flock(fd, LOCK_EX | LOCK_NB)) { close(fd); fail(error, @"This slot is being played already. Close that game first."); return -1; }
  return fd;
}
static BOOL ours(NSString *root, NSString *path) { return [path hasPrefix:playFolder(root)]; }
static BOOL backup(NSString *root, NSString *path, NSString **error) {
  NSFileManager *fm = NSFileManager.defaultManager;
  NSString *dir = [root stringByAppendingPathComponent:@"runs/play/backups"], *name = path.lastPathComponent;
  for (NSString *b in [fm contentsOfDirectoryAtPath:dir error:nil])   // "t_drive-2026-..." belongs to t_drive, "t_drive_newgame-2026-..." doesn't
    if ([b hasPrefix:[name stringByAppendingString:@"-20"]] && isFolder([dir stringByAppendingPathComponent:b]) && ![b hasSuffix:@".part"]) return YES;
  NSDateFormatter *f = [NSDateFormatter new];
  f.locale = [NSLocale localeWithLocaleIdentifier:@"en_US_POSIX"];
  f.dateFormat = @"yyyy-MM-dd-HHmmss";
  NSString *to = [dir stringByAppendingPathComponent:[NSString stringWithFormat:@"%@-%@", name, [f stringFromDate:NSDate.date]]], *part = [to stringByAppendingFormat:@"-%d.part", getpid()];
  NSError *e = nil;
  if (![fm createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:&e] || ![fm copyItemAtPath:path toPath:part error:&e] || ![fm contentsEqualAtPath:path andPath:part] ||
      ![fm moveItemAtPath:part toPath:to error:&e])
    return fail(error, [NSString stringWithFormat:@"No complete backup of the slot could be made, so the game was not started: %@", e.localizedDescription ?: @"the copy differs"]);
  for (NSString *p in [fm subpathsAtPath:to]) [fm setAttributes:@{NSFilePosixPermissions: @(isFolder([to stringByAppendingPathComponent:p]) ? 0555 : 0444)} ofItemAtPath:[to stringByAppendingPathComponent:p] error:nil];
  [fm setAttributes:@{NSFilePosixPermissions: @0555} ofItemAtPath:to error:nil];
  return YES;
}
BOOL xlSlotReady(NSString *root, NSString *path, NSString **error) {
  if (!ours(root, path)) return YES;
  XlSlot *now = nil, *it = nil;
  NSArray<XlSlot *> *all = xlSlots(root, &now, error);
  if (!all) return NO;
  for (XlSlot *s in all) if ([s.path isEqual:path]) it = s;
  if (it.missing) return fail(error, [NSString stringWithFormat:@"The saves of \"%@\" are gone: %@", it.name, it.folder]);
  int fd = take(root, path, error);
  if (fd < 0) return NO;
  BOOL ok = !it || it.fresh || backup(root, path, error);
  close(fd);
  for (XlSlot *s in all) {   // the others, too, unless somebody plays them
    if (!ok || s == it || s.missing || s.fresh || (fd = take(root, s.path, nil)) < 0) continue;
    (void)backup(root, s.path, nil);
    close(fd);
  }
  if (ok && all.count && access(listPath(root).fileSystemRepresentation, F_OK)) ok = writeList(root, all, now.number, error);   // from now on a folder that is gone is noticed
  return ok;
}
BOOL xlSlotHold(NSString *root, NSString *path, int *held, NSString **error) {
  const int fd = ours(root, path) ? take(root, path, error) : -1;
  if (held) *held = fd;
  return fd >= 0 || !ours(root, path);
}

int xlSlotMain(int argc, char **argv) {
  @autoreleasepool {
    NSString *want = argc > 2 ? trimmed(@(argv[2])) : @"", *err = nil;
    XlSlot *it = nil;
    NSArray<XlSlot *> *all = xlSlots(xlRoot(), &it, &err);
    if (all && want.length) {
      it = nil;
      NSMutableArray *there = [NSMutableArray array];
      for (XlSlot *s in all) {
        if (meantNumber(want) ? s.number == meantNumber(want) : [s.name caseInsensitiveCompare:want] == NSOrderedSame) it = s;
        [there addObject:[s.name isEqual:defaultName(s.number)] ? s.name : [NSString stringWithFormat:@"%@ (%d)", s.name, s.number]];
      }
      if (!it) err = [NSString stringWithFormat:@"There is no slot \"%@\". There are: %@", want, [there componentsJoinedByString:@", "]];
    }
    if (it.missing) err = [NSString stringWithFormat:@"The saves of \"%@\" are gone: %@", it.name, it.folder];
    if (err) { printf("%s\n", err.UTF8String); return XL_EXIT_REFUSED; }
    if (it) printf("%s\n%s\n%s\n", it.path.UTF8String, it.fresh ? "fresh" : "goes on", it.name.UTF8String);
    else printf("%s\nfirst\n\n", [xlRoot() stringByAppendingPathComponent:@"runs/play/t_drive"].UTF8String);
    return 0;
  }
}
