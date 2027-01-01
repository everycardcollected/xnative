// Reads and checks a version's play.txt (xn_version_file.h).
#import "xn_version_file.h"
#import "xn_launch.h"

enum { XL_FILE_FORMAT = 1, XL_FILE_MAX = 65536 };

// The flags a version may ask for. Flags with the same `what` set the same thing, and so does the variable.
static const struct { const char *flag, *what, *env; } kXlFileFlags[] = {
  {"--auto-precompile", "shaders built before the start", "XNATIVE_AUTO_PRECOMPILE"}, {"--no-auto-precompile", "shaders built before the start", "XNATIVE_AUTO_PRECOMPILE"},
  {"--async-pso", "pipelines built beside the game", "XNATIVE_SYNC_PSO"}, {"--sync-pso", "pipelines built beside the game", "XNATIVE_SYNC_PSO"},
  {"--live-pso-budget", "the live pipeline budget", "XNATIVE_LIVE_PSO_BUDGET"}, {"--no-live-pso-budget", "the live pipeline budget", "XNATIVE_LIVE_PSO_BUDGET"},
  {"--detach-residency", "residency on the queues", NULL}, {"--no-detach-residency", "residency on the queues", NULL},
  {"--no-pace", "pacing", NULL}, {"--tso-none", "memory order", NULL}, {"--debug-title", "the debug title", NULL},
};
// The player's choices and what belongs to one session. Those with a setting of their own (console, HDR, preset, ...) are refused through xlEnvOwner.
static const char *const kXlNotInFile[] = {
  "XNATIVE_LOOK_S_GRAPHICS", "XNATIVE_GFX_FILE", "XNATIVE_GFX_PROFILE", "XNATIVE_FIRST_PLAY", "XNATIVE_MISSED_LIST", "XNATIVE_STOP_FILE", "XNATIVE_CONTROL",
  "XNATIVE_PASS_TRACE", "XNATIVE_PASS_TRACE_FRAMES", "XNATIVE_KID_FIND_TEXT", "XNATIVE_KID_AUDIO_DELAY_MS",
};
// Variables of the play script itself: as a switch they would do two things.
static const char *const kXlScriptVars[] = {
  "PLAY_DRIVE", "PLAY_LOG", "PLAY_GFX", "PLAY_KID", "PLAY_FRESH", "PLAY_FG", "PLAY_AUDIO", "PLAY_HDR", "PLAY_HYBRID", "PLAY_FIRST", "PLAY_MISSED", "PLAY_CONTROL", "PLAY_PRINT", "PLAY_REC", "PLAY_TEST",
};
static BOOL listed(const char *const *t, size_t n, NSString *name) {
  for (size_t i = 0; i < n; i++) if (!strcmp(t[i], name.UTF8String)) return YES;
  return NO;
}
#define LISTED(t, name) listed(t, sizeof t / sizeof *t, name)

static BOOL upperName(NSString *s, NSString *prefix) {
  NSCharacterSet *ok = [NSCharacterSet characterSetWithCharactersInString:@"ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_"];
  return s.length > prefix.length && [s hasPrefix:prefix] && ![s stringByTrimmingCharactersInSet:ok].length;
}
static BOOL insideProject(NSString *p) {
  if (p.isAbsolutePath || [p hasPrefix:@"~"]) return NO;
  for (NSString *part in [p componentsSeparatedByString:@"/"]) if (!part.length || [part isEqual:@".."] || [part isEqual:@"."]) return NO;
  return YES;
}
static BOOL isFolder(NSString *p) {
  BOOL dir = NO;
  return [NSFileManager.defaultManager fileExistsAtPath:p isDirectory:&dir] && dir;
}

XlVersionFile xlReadVersionFile(NSString *path, NSString *root, NSDictionary<NSString *, NSString *> *shell) {
  XlVersionFile f = {.path = path};
#define STOP(...) do { f.error = [NSString stringWithFormat:@"%@%@", path, [NSString stringWithFormat:__VA_ARGS__]]; return f; } while (0)
#define BAD(fmt, ...) STOP(@" line %lu: " fmt, (unsigned long)n, ##__VA_ARGS__)
  NSError *err = nil;
  NSData *data = [NSData dataWithContentsOfFile:path options:0 error:&err];
  if (!data) STOP(@" can't be read: %@", err.localizedDescription);
  if (data.length > XL_FILE_MAX) STOP(@" is no version file: too large");
  NSString *text = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
  if (!text || memchr(data.bytes, 0, data.length)) STOP(@" is no text file");

  NSMutableDictionary<NSString *, NSNumber *> *seen = [NSMutableDictionary dictionary];   // what was set, and on which line
  NSMutableDictionary<NSString *, NSString *> *one = [NSMutableDictionary dictionary];
  NSMutableArray *flags = [NSMutableArray array], *env = [NSMutableArray array], *changed = [NSMutableArray array];
  NSCharacterSet *blank = [NSCharacterSet characterSetWithCharactersInString:@" \t\r"];
  NSUInteger n = 0;
  for (NSString *raw in [text componentsSeparatedByString:@"\n"]) {
    n++;
    NSString *line = [raw componentsSeparatedByString:@"#"][0];
    NSArray<NSString *> *w = [[line componentsSeparatedByCharactersInSet:blank] filteredArrayUsingPredicate:[NSPredicate predicateWithFormat:@"length > 0"]];
    if (!w.count) continue;
    NSString *kind = w[0], *value = w.lastObject;
    if ([kind isEqual:@"shader_pack"]) kind = @"pack";
    if ([kind isEqual:@"pack"] && w.count == 2 && [value isEqual:@"="]) { w = [w arrayByAddingObject:@""]; value = @""; }
    const NSUInteger want = [kind isEqual:@"switch"] ? 5 : [kind isEqual:@"fixed"] ? 4 : 3;
    if (w.count != want || ![w[want - 2] isEqual:@"="]) BAD(@"not understood: %@", [w componentsJoinedByString:@" "]);
    if (!seen.count && ![kind isEqual:@"format"]) BAD(@"the first entry must be the format");
    // Everything a line sets, by the name a reader would use. Setting one of them twice is an error, whichever way it is written.
    NSMutableArray<NSString *> *sets = [NSMutableArray array];
    if (want == 3) {
      if ([kind isEqual:@"format"]) {
        if (value.integerValue > XL_FILE_FORMAT) BAD(@"format %@ is newer than this program understands (%d)", value, XL_FILE_FORMAT);
        if (![value isEqual:@"1"]) BAD(@"there is no format %@", value);
        [sets addObject:kind];
      } else if ([@[@"version", @"commit", @"cache", @"pack", @"folder"] containsObject:kind]) {
        const BOOL place = [@[@"cache", @"folder"] containsObject:kind];
        if (place && !insideProject(value)) BAD(@"not a folder inside the project: %@", value);
        const BOOL later = [kind isEqual:@"cache"] && [path.lastPathComponent isEqual:@XL_DEFAULT_PLAY];   // the first start makes it
        if (place && !later && !isFolder([root stringByAppendingPathComponent:value])) BAD(@"the folder is missing: %@", value);
        [sets addObject:[kind isEqual:@"folder"] ? [@"folder " stringByAppendingString:value] : kind];
        one[kind] = value;
      } else if ([kind isEqual:@"flag"]) {
        size_t i = 0;
        const size_t all = sizeof kXlFileFlags / sizeof *kXlFileFlags;
        while (i < all && strcmp(kXlFileFlags[i].flag, value.UTF8String)) i++;
        if (i == all) BAD(@"a version may not ask for the flag %@", value);
        [sets addObject:@(kXlFileFlags[i].what)];
        if (kXlFileFlags[i].env) [sets addObject:@(kXlFileFlags[i].env)];
        [flags addObject:value];
      } else BAD(@"unknown entry: %@", kind);
    } else {
      NSString *name = w[want - 3];
      if (!upperName(name, @"XNATIVE_")) BAD(@"not a variable of the game: %@", name);
      [sets addObject:name];
      if (LISTED(kXlNotInFile, name)) BAD(@"%@ belongs to the person or the session, not to the version", name);
      if (want == 5) {
        NSString *play = w[1];
        if (!upperName(play, @"PLAY_")) BAD(@"not a variable of the play script: %@", play);
        if (LISTED(kXlScriptVars, play)) BAD(@"%@ already means something else in the play script", play);
        [sets addObject:play];
        if (shell[play].length) {
          value = shell[play];
          [changed addObject:[NSString stringWithFormat:@"%@ by %@", name, play]];
        } else if ([value isEqual:@"-"]) value = nil;
      }
      // Checked behind the names of the flags, so that a flag and a variable for the same thing are told as such.
      for (NSString *s in sets) if (seen[s]) BAD(@"%@ is already set on line %@", s, seen[s]);
      NSString *owner = xlEnvOwner(name);
      if (owner) BAD(@"%@ can't be set here: it is the person's choice, or it has a flag of its own", name);
      if (!xlKnownEnvName(name)) BAD(@"this version doesn't know %@", name);
      if (value) [env addObject:@[name, value]];
    }
    for (NSString *s in sets) if (seen[s]) BAD(@"%@ is already set on line %@", s, seen[s]);
    for (NSString *s in sets) seen[s] = @(n);
  }
  for (NSString *k in @[@"format", @"version", @"commit", @"cache"])
    if (!seen[k]) STOP(@": the entry '%@' is missing", k);
  // A file copied from another version and not brought up to date.
  NSString *dir = path.stringByStandardizingPath.stringByDeletingLastPathComponent;
  if ([dir.lastPathComponent hasPrefix:@"version-"] && ![dir.lastPathComponent isEqual:one[@"version"]])
    STOP(@" line %@: this is %@, not %@", seen[@"version"], dir.lastPathComponent, one[@"version"]);
  NSString *commit = [NSString stringWithContentsOfFile:[dir stringByAppendingPathComponent:@"COMMIT"] encoding:NSUTF8StringEncoding error:nil];
  commit = [[commit componentsSeparatedByCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet] firstObject];
  if (commit.length && ![commit isEqual:one[@"commit"]]) STOP(@" line %@: the file COMMIT beside it says %@", seen[@"commit"], commit);
  f.version = one[@"version"];
  f.commit = one[@"commit"];
  f.cache = [root stringByAppendingPathComponent:one[@"cache"]];
  // "Build All Shaders" (tools/play/build_shaders.py) names its finished cache in a file beside this one. Gone or damaged: the version's own, which is never changed.
  NSString *full = [[NSString stringWithContentsOfFile:[dir stringByAppendingPathComponent:@"cache"] encoding:NSUTF8StringEncoding error:nil] stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
  if (full.length && insideProject(full) && [NSFileManager.defaultManager fileExistsAtPath:[[root stringByAppendingPathComponent:full] stringByAppendingPathComponent:@"full.json"]]) f.cache = [root stringByAppendingPathComponent:full];
  if (one[@"pack"].length && ![one[@"pack"] isEqual:@"none"]) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{ fprintf(stderr, "[launch] This version has no shader packs. Ignoring the pack in the version file.\n"); });
  }
  f.flags = flags;
  f.env = env;
  f.changed = changed;
  return f;
#undef BAD
#undef STOP
}
