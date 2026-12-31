// test_launch.m: the shared launch path (src/app/xn_launch.m, xn_launch_cli.m). Settings, migration, the play / bench
// difference, what is refused, the runtime flag table against the runtime's own parsers, and real `--run` processes
// against a stand-in for xnative_run. No window, no Metal, no game. Run from the repository root; fixtures live in
// build/test_launch.<pid> and are removed at exit.
// --neg: wrong claims that must all fail ("ALL N/N caught", exit 1).
#import "xn_launch.h"
#import "xn_slot.h"
#include "xn_prod_defaults.h"
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

static int g_pass, g_fail;
#define CHECK(cond, msg) do { if (cond) g_pass++; else { g_fail++; \
  fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, [NSString stringWithFormat:@"%@", msg].UTF8String); } } while (0)

#define CHECKF(cond, ...) CHECK(cond, ([NSString stringWithFormat:__VA_ARGS__]))
static NSString *g_tmp, *g_packs, *g_game, *g_save;
static NSString *at(NSString *rel) { return [g_tmp stringByAppendingPathComponent:rel]; }
static void put(NSString *path, NSString *text) {
  [NSFileManager.defaultManager createDirectoryAtPath:path.stringByDeletingLastPathComponent withIntermediateDirectories:YES attributes:nil error:nil];
  [text writeToFile:path atomically:NO encoding:NSUTF8StringEncoding error:nil];
}
static NSString *readText(NSString *p) { return [NSString stringWithContentsOfFile:p encoding:NSUTF8StringEncoding error:nil] ?: @""; }

static XlPlan plan(XlProfile prof, NSArray *sets, NSArray *env, NSArray *extra, NSDictionary *inherited, NSArray *roots) {
  XlRequest rq = {.profile = prof, .sets = [@[@[@"game", g_game]] arrayByAddingObjectsFromArray:sets ?: @[]], .env = env, .extra = extra, .strictEnv = YES};
  return xlPlan(rq, @"/x/build/xnative_run", inherited ?: @{}, roots ?: @[g_packs]);
}
static BOOL has(XlPlan p, NSString *a) { return [p.launch.argv containsObject:a]; }
static NSString *after(XlPlan p, NSString *a) {
  NSUInteger i = [p.launch.argv indexOfObject:a];
  return i == NSNotFound || i + 1 >= p.launch.argv.count ? nil : p.launch.argv[i + 1];
}
static BOOL refused(XlPlan p, NSString *part) { return !p.ok && [p.error containsString:part]; }

static void testDefaults(void) {
  unsigned n = 0, players = 0;
  const XlSetting *t = xlSettings(&n);
  for (unsigned i = 0; i < n; i++) {
    players += !t[i].dev;
    if (t[i].kind == XL_KIND_ENUM) CHECK([xlAllowed(t[i].key) containsObject:t[i].def], t[i].key);
  }
  CHECK(players == 13, @"exactly the 13 player settings");
  CHECK(xlRenderHeight(@"1080p", @"balanced") == 624, @"render height uses the runtime's rounding");
  CHECK(xlRenderHeight(@"1440p", @"economy") == 624, @"1440p economy draws what 1080p balanced draws");
  XlPlan p = plan(XL_PROFILE_PLAY, nil, nil, nil, nil, nil);
  NSArray *want = @[@"/x/build/xnative_run", @"--perf-mode", @"balanced", @"--display-res", @"1920x1080", @"--fsr4", @"--frame-gen",
                    @"--cache", xlDefaultCacheDir(), @"--shader-pack", [g_packs stringByAppendingPathComponent:@"a"], @"--hw-rt", @"only",
                    @"--detach-residency", @"--async-pso", @"--live-pso-budget", @"--audio", @"--hud", @"compact", @"--window",
                    [g_game stringByAppendingPathComponent:@"game_scarlett_master.exe"]];
  CHECK(p.ok && [p.launch.argv isEqual:want], ([NSString stringWithFormat:@"play argv: %@ %@", p.error, p.launch.argv]));
  CHECK([p.launch.env isEqual:@{@"XNATIVE_CONSOLE_MODE": @"seriesx"}], @"play env");
  XlPlan h = plan(XL_PROFILE_PLAY, @[@[@"hdr", @"on"]], nil, nil, nil, nil), hb = plan(XL_PROFILE_BENCH, @[@[@"hdr", @"on"]], nil, nil, nil, nil);
  CHECK(([h.launch.env isEqual:@{@"XNATIVE_CONSOLE_MODE": @"seriesx", @"XNATIVE_HDR": @"1"}] && [h.launch.argv isEqual:p.launch.argv]), @"hdr only adds its variable");
  CHECK([hb.launch.env[@"XNATIVE_HDR"] isEqual:@"1"], @"a benchmark can ask for hdr");
}

static void testBenchDiffersOnlyAsListed(void) {
  XlPlan a = plan(XL_PROFILE_PLAY, nil, nil, nil, nil, nil), b = plan(XL_PROFILE_BENCH, nil, nil, nil, nil, nil);
  // Undo the listed differences on the bench command: what is left must be exactly play.
  NSMutableArray *v = [b.launch.argv mutableCopy];
  NSDictionary *swap = @{@"--no-frame-gen": @"--frame-gen", @"--no-audio": @"--audio", @"--headless": @"--window"};
  for (NSString *k in swap) {
    CHECK([v containsObject:k] && ![a.launch.argv containsObject:k], k);
    if ([v containsObject:k]) v[[v indexOfObject:k]] = swap[k];
  }
  [v removeObject:@"--no-auto-precompile"];
  NSUInteger t = [v indexOfObject:@"--temp"];
  CHECK(t != NSNotFound && [v[t + 1] hasSuffix:@"/runs/bench/t_drive"], @"bench has its own save drive");
  if (t != NSNotFound) [v removeObjectsInRange:NSMakeRange(t, 2)];
  CHECK([v isEqual:a.launch.argv], ([NSString stringWithFormat:@"an unlisted difference: %@", b.launch.argv]));
  NSMutableDictionary *e = [b.launch.env mutableCopy];
  CHECK([e[@"XNATIVE_STREAM_GOVERNOR"] isEqual:@"0"], @"governor off");
  [e removeObjectForKey:@"XNATIVE_STREAM_GOVERNOR"];
  CHECK([e isEqual:a.launch.env], @"an unlisted environment difference");
  CHECK(b.profileChanges.count == 7 && a.profileChanges.count == 0, b.profileChanges);
  XlPlan c = plan(XL_PROFILE_BENCH, @[@[@"audio", @"on"]], @[@[@"XNATIVE_STREAM_GOVERNOR", @"1"]], @[@"--window", @"--temp", at(@"t")], nil, nil);
  CHECK(c.ok && has(c, @"--audio") && has(c, @"--window") && !has(c, @"--headless") &&
        [c.launch.env[@"XNATIVE_STREAM_GOVERNOR"] isEqual:@"1"] && [after(c, @"--temp") isEqual:at(@"t")], @"the command wins over the profile");
}

static void testRefusals(void) {
  XlProfile B = XL_PROFILE_BENCH;
  CHECK(refused(plan(B, @[@[@"vsync", @"on"]], nil, nil, nil, nil), @"unknown setting 'vsync'"), @"unknown key");
  CHECK(refused(plan(B, @[@[@"upscaler", @"dlss"]], nil, nil, nil, nil), @"not valid"), @"bad value");
  CHECK(refused(plan(B, @[@[@"hud", @"off"], @[@"hud", @"off"]], nil, nil, nil, nil), @"twice"), @"repeated key");
  CHECK(refused(plan(B, nil, @[@[@"XNATIVE_STREAM_GOVERNER", @"0"]], nil, nil, nil), @"unknown or retired"), @"misspelt variable");
  CHECK(plan(B, nil, @[@[@"XNATIVE_CONST_READS", @"1"]], nil, nil, nil).ok, @"pixel shader switch");
  CHECK(refused(plan(B, nil, @[@[@"XNATIVE_FG_EXIT_FIX", @"1"]], nil, nil, nil), @"unknown or retired"), @"retired variable");
  for (NSString *k in @[@"XNATIVE_CONSOLE_MODE", @"XNATIVE_LIVE_PSO_BUDGET", @"XNATIVE_HW_RT", @"XNATIVE_DISPLAY_RES", @"XNATIVE_ROOT"])
    CHECK(refused(plan(B, nil, @[@[k, @"0"]], nil, nil, nil), @"would be overridden"), k);
  CHECK(refused(plan(B, nil, nil, nil, @{@"XNATIVE_STAGED_WHOLE": @"0"}, nil), @"set in the shell"), @"inherited variable");
  XlPlan r = plan(B, nil, nil, nil, @{@"XNATIVE_ROOT": @"/r"}, nil);
  CHECK(r.ok && [r.launch.env[@"XNATIVE_ROOT"] isEqual:@"/r"], @"XNATIVE_ROOT passes, because the launcher follows it too");
  CHECK(refused(plan(B, nil, nil, @[@"--fps-boost"], nil, nil), @"unknown runtime flag"), @"unknown flag");
  CHECK(refused(plan(B, nil, nil, @[@"other.exe"], nil, nil), @"unknown runtime flag"), @"a stray word would become the executable");
  CHECK(refused(plan(B, nil, nil, @[@"--no-audio"], nil, nil), @"--set audio"), @"flag owned by a setting");
  CHECK(refused(plan(B, nil, nil, @[@"--frames-tsv"], nil, nil), @"needs a value"), @"missing value at the end");
  CHECK(refused(plan(B, nil, nil, @[@"--frames-tsv", @"--thumbs", @"x"], nil, nil), @"needs a value"), @"missing value before a flag");
  CHECK(refused(plan(B, @[@[@"save_dir", at(@"nope")]], nil, nil, nil, nil), @"save folder was not found"), @"missing save");
  CHECK(refused(plan(B, @[@[@"game", at(@"nope")]], nil, nil, nil, nil), @"twice"), @"game twice");
  char root[4096];
  NSString *drive = [@(getcwd(root, sizeof root)) stringByAppendingPathComponent:@"data/t_drive"];
  CHECK(refused(plan(B, nil, nil, @[@"--temp", drive], nil, nil), @"player's own save drive"), @"bench on the player's session");
  // The plan asks for all of them, and only in bench. None of these folders is made or opened.
  for (NSString *d in @[@"runs/play/t_drive", @"runs/play/slots/slot-4/", @"runs/play/x/../t_drive", @"runs/Play/t_drive_newgame", [@(root) stringByAppendingPathComponent:@"runs/play/t_drive"]])
    CHECKF(refused(plan(B, nil, nil, @[@"--temp", d], nil, nil), @"player's own save drive"), @"bench on %@", d);
  CHECK(plan(B, nil, nil, @[@"--temp", @"runs/bench/some-tag/t_drive"], nil, nil).ok && plan(XL_PROFILE_PLAY, nil, nil, @[@"--temp", drive], nil, nil).ok, @"a folder of its own, and play");
  for (NSNumber *prof in @[@(XL_PROFILE_BENCH), @(XL_PROFILE_PLAY)])
    CHECK(refused(plan((XlProfile)prof.intValue, nil, nil, @[@"--temp", at(@"t"), @"--temp", at(@"t2")], nil, nil), @"--temp was given twice"), @"two save drives");
}

// xnative_run stops on a retired or unknown name, so none may reach it: --run refuses, the window drops and says so.
static void testInheritedNames(void) {
  NSDictionary *inh = @{@"PATH": @"/bin", @"XNATIVE_FG_EXIT_FIX": @"1", @"XNATIVE_NOT_A_NAME": @"1", @"XNATIVE_STAGED_WHOLE": @"0"};
  XlRequest rq = {.sets = @[@[@"game", g_game]]};   // as the window: not strict
  XlPlan p = xlPlan(rq, @"/x/build/xnative_run", inh, @[g_packs]);
  NSDictionary *fin = xlFinalEnv(inh, p.launch);
  CHECK(p.ok && [fin isEqual:(@{@"PATH": @"/bin", @"XNATIVE_CONSOLE_MODE": @"seriesx"})], fin);
  NSString *notes = [p.launch.notes componentsJoinedByString:@"\n"];
  for (NSString *k in inh)
    if ([k hasPrefix:@"XNATIVE_"]) {
      CHECK([notes containsString:k], ([k stringByAppendingString:@" was dropped without a word"]));
      CHECK(refused(plan(XL_PROFILE_BENCH, nil, nil, nil, @{k: @"1"}, nil), k), k);
    }
}

static void testRayTracingGuard(void) {
  NSArray *none = @[at(@"no_packs")];
  XlPlan p = plan(XL_PROFILE_BENCH, nil, nil, nil, nil, none);
  CHECK(p.ok && [after(p, @"--hw-rt") isEqual:@"only"] && !has(p, @"--shader-pack") && p.launch.notes.count, @"no pack: ray tracing on, with a note");
  p = plan(XL_PROFILE_PLAY, @[@[@"shader_pack", @"none"]], nil, nil, nil, nil);
  CHECK(p.ok && [after(p, @"--hw-rt") isEqual:@"only"] && !has(p, @"--shader-pack"), @"pack 'none': ray tracing on");
  CHECK(plan(XL_PROFILE_BENCH, nil, nil, @[@"--hw-rt", @"off"], nil, none).ok, @"can be turned off for a test");
  CHECK(refused(plan(XL_PROFILE_BENCH, @[@[@"shader_pack", at(@"nope")]], nil, nil, nil, nil), @"no pack.json"), @"a folder that is no pack");
}

static void testMigration(void) {
  NSString *f = at(@"cfg/settings.json");
  put(f, @"{\"version\":2,\"exe\":\"/g/game_scarlett_master.exe\",\"display_res\":\"720p\",\"hw_rt\":\"off\",\"kid_mode\":true,"
         @"\"extra_env\":{\"XNATIVE_X\":\"1\"},\"later\":7}");
  NSString *before = readText(f), *err = nil;
  NSMutableArray *notes = [NSMutableArray array];
  NSMutableDictionary *s = xlLoad(f, notes);
  CHECK([s[@"game"] isEqual:@"/g"] && [s[@"display_res"] isEqual:@"720p"] && [s[@"kid_mode"] isEqual:@YES], s);
  CHECK(!s[@"hw_rt"] && !s[@"extra_env"] && !s[@"exe"] && [s[@"later"] isEqual:@7], @"engine switches leave, unknown keys stay");
  CHECK(notes.count == 3, notes);   // hw_rt, extra_env, later
  CHECK([readText(f) isEqual:before], @"loading does not write");
  CHECK(xlSave(s, f, &err) && [readText(at(@"cfg/settings.v2.json")) isEqual:before], @"the old file is kept as a copy");
  CHECK([xlLoad(f, nil) isEqual:s], @"round trip");
  put(f, @"not json");
  CHECK(xlSave(xlDefaults(), f, &err) && [readText(at(@"cfg/settings.unreadable.json")) isEqual:@"not json"], @"an unreadable file is kept too");
}

// Every flag the runtime parses is in the launcher's table, with the right number of values.
static void testFlagTable(void) {
  NSString *src = [readText(@"src/app/xnative_run.m") stringByAppendingString:readText(@"src/app/xnative_scale.c")];
  NSRegularExpression *re = [NSRegularExpression regularExpressionWithPattern:@"strcmp\\((?:argv\\[i\\]|arg), \"(--[a-z0-9-]+)\"\\)" options:0 error:nil];
  NSMutableSet *flags = [NSMutableSet set];
  for (NSTextCheckingResult *m in [re matchesInString:src options:0 range:NSMakeRange(0, src.length)]) [flags addObject:[src substringWithRange:[m rangeAtIndex:1]]];
  CHECK(flags.count > 55, ([NSString stringWithFormat:@"only %lu flags found: the scan is broken", flags.count]));
  for (NSString *f in flags) {
    int arity = -1;
    CHECK(xlFlagClass(f, &arity, NULL) != XL_FLAG_UNKNOWN, ([f stringByAppendingString:@" is missing from the table"]));
    // One line of the parser decides: a value is taken with ++i, a helper, or on the following lines.
    NSString *q = [NSString stringWithFormat:@"\"%@\")", f];
    NSRange r = [src rangeOfString:q];
    if ([f isEqualToString:@"--fsr4-mode"] || [f isEqualToString:@"--fsr4-root"])
      r = [src rangeOfString:q options:NSBackwardsSearch];
    if (r.location == NSNotFound) continue;
    NSString *tail = [src substringWithRange:NSMakeRange(r.location, MIN((NSUInteger)700, src.length - r.location))];
    NSRange end = [tail rangeOfString:@"strcmp(arg" options:0 range:NSMakeRange(4, tail.length - 4)];
    if (end.location != NSNotFound) tail = [tail substringToIndex:end.location];
    BOOL takes = [tail containsString:@"++i"] || [tail containsString:@"rt_take_path_arg"] || [tail containsString:@"i++"] || [tail containsString:@"*idx + 1 < argc"];
    CHECK(takes == (arity == 1), ([NSString stringWithFormat:@"%@: the table says %d value(s)", f, arity]));
  }
}

typedef struct { int code; NSString *err, *out, *got; pid_t pid; } Ran;
// Runs the real launcher binary, copied next to the stand-in, with a clean environment plus `env`.
static Ran runCli(NSArray<NSString *> *args, NSDictionary *env, BOOL term) {
  Ran r = {0};
  NSString *exe = at(@"bin/build/xnative_launcher"), *got = at(@"got.txt"), *so = at(@"out.txt"), *se = at(@"err.txt");
  [NSFileManager.defaultManager removeItemAtPath:got error:nil];
  int lock = open(at(@"lockfile").fileSystemRepresentation, O_RDWR | O_CREAT, 0644);   // like xn_lock.py's inherited lock
  fcntl(lock, F_SETFD, 0);
  NSMutableDictionary *e = [@{@"PATH": @"/usr/bin:/bin", @"FAKE_OUT": got, @"FAKE_FD": @(lock).stringValue} mutableCopy];
  if (term) e[@"FAKE_WAIT"] = @"1";
  [e addEntriesFromDictionary:env ?: @{}];
  char *av[64] = {0}, *ev[32] = {0};
  int n = 0, m = 0;
  av[n++] = strdup(exe.UTF8String);
  for (NSString *a in args) av[n++] = strdup(a.UTF8String);
  for (NSString *k in e) ev[m++] = strdup([NSString stringWithFormat:@"%@=%@", k, e[k]].UTF8String);
  posix_spawn_file_actions_t fa;
  posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_addopen(&fa, 1, so.UTF8String, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  posix_spawn_file_actions_addopen(&fa, 2, se.UTF8String, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  int st = 0;
  if (posix_spawn(&r.pid, av[0], &fa, NULL, av, ev) != 0) { r.code = -1; return r; }
  if (term) {
    for (int i = 0; i < 500 && access(got.UTF8String, F_OK); i++) usleep(10000);
    kill(r.pid, SIGTERM);
  }
  waitpid(r.pid, &st, 0);
  close(lock);
  posix_spawn_file_actions_destroy(&fa);
  for (int i = 0; i < n; i++) free(av[i]);
  for (int i = 0; i < m; i++) free(ev[i]);
  r.code = WIFEXITED(st) ? WEXITSTATUS(st) : 1000 + WTERMSIG(st);
  r.out = readText(so);
  r.err = readText(se);
  r.got = readText(got);
  return r;
}

static NSArray *spin(void) {
  return @[@"--run", @"--profile", @"bench", @"--set", [@"game=" stringByAppendingString:g_game], @"--set", [@"save_dir=" stringByAppendingString:g_save],
           @"--env", [@"XNATIVE_CONTROL=" stringByAppendingString:at(@"control.txt")], @"--env", [@"XNATIVE_STOP_FILE=" stringByAppendingString:at(@"stop")]];
}
static NSArray *tail(void) { return @[@"--", @"--temp", at(@"t"), @"--frames-tsv", at(@"f r.tsv"), @"--counters-file", at(@"c.txt")]; }

static void testRealRuns(void) {
  Ran r = runCli([spin() arrayByAddingObjectsFromArray:tail()], nil, NO);
  CHECK(r.code == 42, ([NSString stringWithFormat:@"the game's exit code: %d %@", r.code, r.err]));
  CHECK(([r.got containsString:[NSString stringWithFormat:@"pid %d\n", r.pid]]), @"the game keeps the caller's PID");
  CHECK([r.got containsString:@"fd open"], @"an inherited lock file stays open");
  CHECK(([r.got containsString:[NSString stringWithFormat:@"arg --frames-tsv\narg %@\n", at(@"f r.tsv")]] && [r.got containsString:@"arg --headless\n"] &&
        [r.got containsString:[NSString stringWithFormat:@"arg --save-dir\narg %@\n", g_save]] && ![r.got containsString:@"--window"]), r.got);
  CHECK(([r.got containsString:[NSString stringWithFormat:@"env XNATIVE_STOP_FILE=%@\n", at(@"stop")]] && [r.got containsString:@"env XNATIVE_CONTROL="] &&
        [r.got containsString:@"env XNATIVE_STREAM_GOVERNOR=0\n"]), r.got);
  CHECK([r.err containsString:@"argv: "] && [r.err containsString:@"bench differs from play only in:"] && !r.out.length, @"the full settings are printed on stderr");
  r = runCli([spin() arrayByAddingObjectsFromArray:tail()], nil, YES);
  CHECK(r.code == 43, ([NSString stringWithFormat:@"SIGTERM reaches the game: %d", r.code]));
  r = runCli([[spin() arrayByAddingObject:@"--print"] arrayByAddingObjectsFromArray:tail()], nil, NO);
  CHECK(r.code == 0 && !r.got.length && [r.out containsString:@"argv: "], @"--print starts nothing");
  r = runCli([spin() arrayByAddingObjectsFromArray:@[@"--set", @"hudd=off"]], nil, NO);
  CHECK(r.code == XL_EXIT_REFUSED && !r.got.length && [r.err containsString:@"unknown setting 'hudd'"], r.err);
  r = runCli(spin(), @{@"XNATIVE_STAGED_WHOLE": @"0"}, NO);
  CHECK(r.code == XL_EXIT_REFUSED && !r.got.length, @"a variable from the shell stops the run");
  r = runCli([spin() arrayByAddingObject:@"--headless"], nil, NO);
  CHECK(r.code == XL_EXIT_REFUSED && !r.got.length, @"a runtime flag before --");
  r = runCli([spin() arrayByAddingObjectsFromArray:@[@"--settings", at(@"missing.json")]], nil, NO);
  CHECK(r.code == XL_EXIT_REFUSED && !r.got.length, @"a missing settings file is not replaced by defaults");
  [NSFileManager.defaultManager removeItemAtPath:at(@"bin/build/xnative_run") error:nil];
  r = runCli(spin(), nil, NO);
  CHECK(r.code == XL_EXIT_NOT_STARTED, @"no game program");
}

// ---- The version file (xn_version_file.h) ----
// Every way to write a folder of the player, in a made-up project. was: the rule before, which knew only data/t_drive.
static BOOL was(NSString *root, NSString *path) {
  char a[4096], b[4096];
  return realpath(path.fileSystemRepresentation, a) && realpath([root stringByAppendingPathComponent:@"data/t_drive"].fileSystemRepresentation, b) && !strcmp(a, b);
}
static void testPlayersFolders(void) {
  NSString *root = at(@"folders"), *(^of)(NSString *) = ^(NSString *rel) { return [NSString stringWithFormat:@"%@/%@", root, rel]; };
  NSFileManager *fm = NSFileManager.defaultManager;
  for (NSString *d in @[@"runs/play/t_drive", @"runs/play/slots/slot-4", @"runs/bench/tag/t_drive", @"data/t_drive", @"far", @"elsewhere"])
    [fm createDirectoryAtPath:of(d) withIntermediateDirectories:YES attributes:nil error:nil];
  symlink("runs/play/slots", of(@"link").fileSystemRepresentation);
  symlink("../../far", of(@"runs/play/away").fileSystemRepresentation);   // a slot that lies elsewhere
  put(of(@"runs/play/slots.txt"), @"chosen = 4\nslot 4 = runs/play/slots/slot-4 | Four\nslot 5 = runs/play/away | Away\n");
  for (NSString *p in @[@"runs/play/t_drive", @"runs/play/t_drive/", @"runs/play/t_drive/saves", @"runs/play/slots/slot-4", @"runs/play/slots/slot-9/new", @"runs/play", @"runs/play/x/../t_drive", @"runs//play/./t_drive",
                        @"runs/bench/../play/t_drive", @"RUNS/Play/T_Drive", @"link/slot-4", @"link/slot-9", @"link/../t_drive", @"runs/play/away", @"far", @"far/saves"]) {
    CHECKF(xlPlayersFolder(root, of(p)), @"%@ is the player's", p);
    CHECKF(!was(root, of(p)), @"%@: the rule before knew it already", p);
  }
  CHECK(xlPlayersFolder(root, of(@"data/t_drive")) && xlPlayersFolder(root, of(@"Data/T_drive/")), @"data/t_drive");
  CHECK(xlPlayersFolder(at(@"another checkout"), of(@"runs/play/t_drive")), @"seen from a worktree's launcher");
  for (NSString *p in @[@"runs/bench/tag/t_drive", @"runs/bench/new/t_drive", @"runs/rt-shadows/tag/t_drive", @"runs/playable/t_drive", @"runs/play-test", @"data/t_drive2", @"elsewhere", @"runs/play/../bench/t"])
    CHECKF(!xlPlayersFolder(root, of(p)), @"%@ is a benchmark's own", p);
  // One text for the run, the lock and the backup.
  for (NSString *p in @[@"runs/play/slots/slot-4", @"runs/play/slots/slot-4/", @"runs/play/x/../slots//slot-4", @"link/slot-4", @"runs/bench/../play/./slots/slot-4"])
    CHECKF([xlSlotDrive(root, of(p)) isEqual:of(@"runs/play/slots/slot-4")], @"%@ -> %@", p, xlSlotDrive(root, of(p)));
  CHECK([xlSlotDrive(root, of(@"far")) isEqual:of(@"runs/play/away")] && [xlSlotDrive(root, of(@"runs/play/away/")) isEqual:of(@"runs/play/away")], @"a slot that lies elsewhere, by both names");
  CHECK([xlSlotDrive(root, of(@"runs/play/new")) isEqual:of(@"runs/play/new")] && [xlSlotDrive(root, of(@"runs/bench/new/")) isEqual:of(@"runs/bench/new")], @"folders that aren't there yet");
  char cwd[4096];
  CHECK([xlSlotDrive(root, @"some/t") isEqual:[@(getcwd(cwd, sizeof cwd)) stringByAppendingPathComponent:@"some/t"]], @"a relative one");
  [fm removeItemAtPath:root error:nil];
}

static NSString *g_root;   // a project folder of its own with a version-99 in it
static NSString *in(NSString *rel) { return [g_root stringByAppendingPathComponent:rel]; }
static NSString *const kHead = @"format = 1\nversion = version-99\ncommit = abc123\ncache = caches/play-99\npack = data/shader-packs/r1\n";   // lines 1 to 5
static NSString *const kGood =
  @"# how version 99 is started\n\nformat = 1\nversion = version-99\r\ncommit =\tabc123   # as in COMMIT\ncache = caches/play-99\npack = data/shader-packs/r1\nfolder = data/nss\nfolder = data/anr\n"
  @"flag = --no-auto-precompile\nflag = --no-pace\nfixed XNATIVE_MATCH_WINMAC = 1\nswitch PLAY_GRID XNATIVE_TILES = 0\nswitch PLAY_LARGE XNATIVE_LARGE_MESH = -\nfixed XNATIVE_STAGED_WHOLE = 0";   // no line end
static XlVersionFile readText99(NSString *text, NSDictionary *shell) {
  put(in(@"runs/play/version-99/play.txt"), text);
  return xlReadVersionFile(in(@"runs/play/version-99/play.txt"), g_root, shell);
}
static void makeRoot(void) {
  g_root = at(@"project");
  NSFileManager *fm = NSFileManager.defaultManager;
  for (NSString *d in @[@"src", @"caches/play-99", @"caches/bench-99", @"data/nss", @"data/anr", @"data/saves/save_worst_spin_base", @"runs/play/t_drive", @"runs/play/version-99/build", @"runs/bin"])
    [fm createDirectoryAtPath:in(d) withIntermediateDirectories:YES attributes:nil error:nil];
  put(in(@"Makefile"), @"");
  put(in(@"data/shader-packs/r1/pack.json"), @"{}");
  put(in(@"data/game/game_scarlett_master.exe"), @"x");
  put(in(@"runs/play/first-play.list"), @"");
  put(in(@"runs/play/version-99/COMMIT"), @"abc123\n");
  put(in(@"runs/play/precompile.sh"), @"#!/bin/bash\n");
  [fm setAttributes:@{NSFilePosixPermissions: @0755} ofItemAtPath:in(@"runs/play/precompile.sh") error:nil];
  put(in(@"runs/bin/xn_lock.py"), @"import os,sys\na=sys.argv[sys.argv.index('--')+1:]\nos.execv(a[0],a)\n");
  [fm createDirectoryAtPath:in(@"tools/play") withIntermediateDirectories:YES attributes:nil error:nil];
  [fm copyItemAtPath:@"tools/play/start_over.py" toPath:in(@"tools/play/start_over.py") error:nil];
  [fm copyItemAtPath:@"build/xnative_launcher" toPath:in(@"runs/play/version-99/build/xnative_launcher") error:nil];
  [fm copyItemAtPath:@"build/fake_xnative_run" toPath:in(@"runs/play/version-99/build/xnative_run") error:nil];
}

static void testVersionFile(void) {
  XlVersionFile f = readText99(kGood, nil);
  CHECK(!f.error, f.error);
  CHECK(([f.version isEqual:@"version-99"] && [f.commit isEqual:@"abc123"] && [f.cache isEqual:in(@"caches/play-99")] && [f.pack isEqual:in(@"data/shader-packs/r1")]), @"names and folders");
  CHECK(([f.flags isEqual:@[@"--no-auto-precompile", @"--no-pace"]] && !f.changed.count), @"flags");
  CHECK(([f.env isEqual:@[@[@"XNATIVE_MATCH_WINMAC", @"1"], @[@"XNATIVE_TILES", @"0"], @[@"XNATIVE_STAGED_WHOLE", @"0"]]]), f.env.description);
  f = readText99(kGood, @{@"PLAY_GRID": @"1", @"PLAY_LARGE": @"2"});
  CHECK(([f.env isEqual:@[@[@"XNATIVE_MATCH_WINMAC", @"1"], @[@"XNATIVE_TILES", @"1"], @[@"XNATIVE_LARGE_MESH", @"2"], @[@"XNATIVE_STAGED_WHOLE", @"0"]]] && f.changed.count == 2), @"PLAY_ variables");
  CHECK([readText99(kGood, @{@"PLAY_GRID": @""}).env[1][1] isEqual:@"0"], @"an empty PLAY_ variable is none, as in the script before");

  // Each of these stops the start, with the number of the line and the reason.
  NSString *(^with)(NSString *) = ^(NSString *more) { return [kHead stringByAppendingString:more]; };
  NSArray<NSArray<NSString *> *> *bad = @[
    @[@"", @"'format' is missing"], @[@"version = version-99\n", @"line 1: the first entry must be the format"],
    @[@"format = 2\n", @"line 1: format 2 is newer"], @[@"format = x\n", @"line 1: there is no format x"], @[@"format = 1\n", @"'version' is missing"],
    @[@"format = 1\nversion = version-99\ncommit = abc123\npack = data/shader-packs/r1\n", @"'cache' is missing"],
    @[@"format = 1\nversion = version-98\ncommit = abc123\ncache = caches/play-99\npack = data/shader-packs/r1\n", @"line 2: this is version-99, not version-98"],
    @[@"format = 1\nversion = version-99\ncommit = abc124\ncache = caches/play-99\npack = data/shader-packs/r1\n", @"line 3: the file COMMIT beside it says abc123"],
    @[with(@"cache = caches/play-99\n"), @"line 6: cache is already set on line 4"], @[with(@"\nformat = 1\n"), @"line 7: format is already set on line 1"],
    @[with(@"folder = data/nss\nfolder = data/nss\n"), @"line 7: folder data/nss is already set on line 6"],
    @[with(@"fixed XNATIVE_TILES = 0\nfixed XNATIVE_TILES = 0\n"), @"line 7: XNATIVE_TILES is already set on line 6"],
    @[with(@"fixed XNATIVE_TILES = 0\nswitch PLAY_GRID XNATIVE_TILES = 1\n"), @"line 7: XNATIVE_TILES is already set on line 6"],
    @[with(@"switch PLAY_A XNATIVE_TILES = -\nswitch PLAY_B XNATIVE_TILES = 1\n"), @"line 7: XNATIVE_TILES is already set on line 6"],
    @[with(@"switch PLAY_A XNATIVE_TILES = 0\nswitch PLAY_A XNATIVE_RT_OFF = 1\n"), @"line 7: PLAY_A is already set on line 6"],
    @[with(@"flag = --no-pace\nflag = --no-pace\n"), @"line 7: pacing is already set on line 6"],
    @[with(@"flag = --auto-precompile\nflag = --no-auto-precompile\n"), @"line 7: shaders built before the start is already set on line 6"],
    @[with(@"flag = --no-auto-precompile\nfixed XNATIVE_AUTO_PRECOMPILE = 0\n"), @"line 7: XNATIVE_AUTO_PRECOMPILE is already set on line 6"],
    @[with(@"fixed XNATIVE_SYNC_PSO = 1\nflag = --async-pso\n"), @"line 7: XNATIVE_SYNC_PSO is already set on line 6"],
    @[with(@"flag = --window\n"), @"line 6: a version may not ask for the flag --window"], @[with(@"flag = --temp\n"), @"line 6: a version may not"], @[with(@"flag = --hud off\n"), @"line 6: not understood"],
    @[with(@"fixed XNATIVE_CONSOLE_MODE = seriess\n"), @"line 6: XNATIVE_CONSOLE_MODE can't be set here"], @[with(@"fixed XNATIVE_HDR = 1\n"), @"line 6: XNATIVE_HDR can't"],
    @[with(@"fixed XNATIVE_DISPLAY_RES = 1x1\n"), @"line 6: XNATIVE_DISPLAY_RES can't"], @[with(@"fixed XNATIVE_KID_MODE = 1\n"), @"line 6: XNATIVE_KID_MODE can't"],
    @[with(@"switch PLAY_A XNATIVE_LOOK_S_GRAPHICS = 0\n"), @"line 6: XNATIVE_LOOK_S_GRAPHICS belongs to the person"], @[with(@"fixed XNATIVE_GFX_FILE = x\n"), @"line 6: XNATIVE_GFX_FILE belongs"],
    @[with(@"switch PLAY_KID XNATIVE_TILES = 0\n"), @"line 6: PLAY_KID already means something else"], @[with(@"switch GRID XNATIVE_TILES = 0\n"), @"line 6: not a variable of the play script"],
    @[with(@"fixed XNATIVE_WIDE_GRIT = 0\n"), @"line 6: this version doesn't know XNATIVE_WIDE_GRIT"], @[with(@"fixed PATH = x\n"), @"line 6: not a variable of the game"],
    @[with(@"fixed XNATIVE_TILES 0\n"), @"line 6: not understood"], @[with(@"fixed XNATIVE_TILES =\n"), @"line 6: not understood"], @[with(@"fixed XNATIVE_TILES = # 0\n"), @"line 6: not understood"],
    @[with(@"fixed XNATIVE_TILES = 0 1\n"), @"line 6: not understood"], @[with(@"XNATIVE_TILES=0\n"), @"line 6: not understood"], @[with(@"shader = x\n"), @"line 6: unknown entry: shader"],
    @[with(@"folder = data/none\n"), @"line 6: the folder is missing: data/none"], @[with(@"folder = ../../data\n"), @"line 6: not a folder inside the project"], @[with(@"folder = /usr\n"), @"line 6: not a folder inside"],
    @[with(@"folder = ~/x\n"), @"line 6: not a folder inside"], @[with(@"folder = data//nss\n"), @"line 6: not a folder inside"],
  ];
  for (NSArray<NSString *> *b in bad) {
    f = readText99(b[0], nil);
    CHECK([f.error containsString:b[1]] && !f.cache, ([NSString stringWithFormat:@"wanted '%@', got '%@'", b[1], f.error]));
  }
  CHECK([xlReadVersionFile(in(@"runs/play/version-98/play.txt"), g_root, nil).error containsString:@"can't be read"], @"no file");

  // What the command names wins over the file, and is told; the player's cache is never a benchmark's.
  f = readText99(kGood, nil);
  XlRequest rq = {.version = f, .sets = @[@[@"game", g_game]], .env = @[@[@"XNATIVE_TILES", @"2"]], .strictEnv = YES};
  XlPlan p = xlPlan(rq, @"/x/build/xnative_run", @{}, @[g_packs]);
  CHECK((p.ok && [p.launch.env[@"XNATIVE_TILES"] isEqual:@"2"] && [p.requested containsObject:@"in place of the version file's XNATIVE_TILES=0"]), p.requested.description);
  CHECK(([after(p, @"--cache") isEqual:f.cache] && [after(p, @"--shader-pack") isEqual:f.pack] && has(p, @"--no-pace") && [p.origin[@"cache_dir"] isEqual:@"version file"]), p.launch.argv.description);
  rq.profile = XL_PROFILE_BENCH;
  CHECK(refused(xlPlan(rq, @"/x/build/xnative_run", @{}, @[g_packs]), @"needs a shader cache of its own"), @"a benchmark in the person's cache");
  rq.sets = @[@[@"game", g_game], @[@"cache_dir", in(@"caches/bench-99")]];
  p = xlPlan(rq, @"/x/build/xnative_run", @{}, @[g_packs]);
  CHECK((p.ok && [after(p, @"--cache") isEqual:in(@"caches/bench-99")] && [after(p, @"--shader-pack") isEqual:f.pack]), p.error);
  // pack = none: every shader is our own translation, ray tracing stays, and no pack that lies around is taken.
  f = readText99([kHead stringByReplacingOccurrencesOfString:@"data/shader-packs/r1" withString:@"none"], nil);
  CHECK(!f.error && !f.pack && [f.cache isEqual:in(@"caches/play-99")], f.error);
  rq.version = f;
  p = xlPlan(rq, @"/x/build/xnative_run", @{}, @[g_packs]);
  CHECK((p.ok && !has(p, @"--shader-pack") && [after(p, @"--hw-rt") isEqual:@"only"] && [p.origin[@"shader_pack"] isEqual:@"version file"]), p.error);
  CHECK([readText99([kHead stringByReplacingOccurrencesOfString:@"caches/play-99" withString:@"none"], nil).error containsString:@"line 4"], @"only the pack can be none");
  rq.version = readText99(@"format = 9\n", nil);
  CHECK(refused(xlPlan(rq, @"/x/build/xnative_run", @{}, @[g_packs]), @"line 1: format 9 is newer"), @"a faulty file stops the plan");
}

// Runs a program in the test's project folder with only the given variables on top of a small environment; `got` is what the stand-in for the game was started with.
static Ran runThere(NSArray<NSString *> *args, NSDictionary *more) {
  NSTask *t = [NSTask new];
  NSString *got = at(@"there.got"), *so = at(@"there.out"), *se = at(@"there.err");
  for (NSString *f in @[got, so, se]) [NSFileManager.defaultManager removeItemAtPath:f error:nil];
  put(so, @""); put(se, @"");
  NSMutableDictionary *env = [@{@"PATH": @"/usr/bin:/bin:/usr/sbin:/sbin", @"TMPDIR": g_tmp, @"FAKE_OUT": got} mutableCopy];
  [env addEntriesFromDictionary:more ?: @{}];
  t.executableURL = [NSURL fileURLWithPath:args[0]];
  t.arguments = [args subarrayWithRange:NSMakeRange(1, args.count - 1)];
  t.environment = env;
  t.standardOutput = [NSFileHandle fileHandleForWritingAtPath:so];
  t.standardError = [NSFileHandle fileHandleForWritingAtPath:se];
  Ran r = {0};
  if (![t launchAndReturnError:nil]) { r.code = -1; return r; }
  [t waitUntilExit];
  r.code = t.terminationStatus;
  r.out = readText(so); r.err = readText(se); r.got = readText(got);
  return r;
}
// The play script (tools/play/play-best.sh) and the Play button start the same game: every argument, every variable, cache, pack and folders. Only this may differ:
static NSArray<NSString *> *scriptOnly(void) {
  return @[
    @"env XNATIVE_STOP_FILE=",          // the script's session can be ended from outside
    @"env XNATIVE_PASS_TRACE=",         // and it is recorded for reading it afterwards
    @"env XNATIVE_PASS_TRACE_FRAMES=",
    @"arg --frames-tsv",                // with its value, the line behind it
  ];
}
static NSArray<NSString *> *startLines(NSString *got, BOOL script, NSUInteger *left) {
  NSMutableArray *a = [NSMutableArray array];
  BOOL skip = NO;
  *left = 0;
  for (NSString *l in [got componentsSeparatedByString:@"\n"]) {
    if (skip) { skip = NO; continue; }
    if (!l.length || [l hasPrefix:@"pid "] || [l hasPrefix:@"fd "]) continue;
    BOOL known = NO;
    for (NSString *k in scriptOnly()) known |= script && [l hasPrefix:k];
    if (known) { (*left)++; skip = [l isEqual:@"arg --frames-tsv"]; continue; }
    [a addObject:l];
  }
  // The order of arguments counts, that of variables does not.
  NSPredicate *arg = [NSPredicate predicateWithFormat:@"SELF BEGINSWITH 'arg '"];
  return [[a filteredArrayUsingPredicate:arg] arrayByAddingObjectsFromArray:[[a filteredArrayUsingPredicate:[NSCompoundPredicate notPredicateWithSubpredicate:arg]] sortedArrayUsingSelector:@selector(compare:)]];
}
// The same of --print, without how it was asked for: where a value comes from, the list of requests, and the command line, which repeats argv and env.
static NSArray<NSString *> *printLines(NSString *out) {
  NSMutableArray *a = [NSMutableArray array];
  for (NSString *l in [out componentsSeparatedByString:@"\n"]) {
    if (!l.length || [l hasPrefix:@"  "] || [l hasPrefix:@"starting from: "] || [l hasPrefix:@"command: "] || [l hasPrefix:@"env: XNATIVE_STOP_FILE="]) continue;
    NSRange tag = [l hasPrefix:@"setting: "] ? [l rangeOfString:@" [" options:NSBackwardsSearch] : NSMakeRange(NSNotFound, 0);
    [a addObject:tag.location == NSNotFound ? l : [l substringToIndex:tag.location]];
  }
  return a;
}
static NSString *playScript(void) {   // the script as it is, with this project folder and version-99
  NSString *s = readText(@"tools/play/play-best.sh"), *to = in(@"runs/play/play-best.sh");
  NSRegularExpression *w = [NSRegularExpression regularExpressionWithPattern:@"(?m)^W=[^;\\n]+;" options:0 error:nil], *v = [NSRegularExpression regularExpressionWithPattern:@"(?m)^N=\\$W/runs/play/version-\\d+/build" options:0 error:nil];
  CHECK([w numberOfMatchesInString:s options:0 range:NSMakeRange(0, s.length)] == 1 && [v numberOfMatchesInString:s options:0 range:NSMakeRange(0, s.length)] == 1, @"the script's W and N");
  s = [w stringByReplacingMatchesInString:s options:0 range:NSMakeRange(0, s.length) withTemplate:[NSString stringWithFormat:@"W=%@;", g_root]];
  s = [v stringByReplacingMatchesInString:s options:0 range:NSMakeRange(0, s.length) withTemplate:@"N=\\$W/runs/play/version-99/build"];
  put(to, s);
  return to;
}
static BOOL sameStart(NSString *what, NSDictionary *vars, NSString *settings, BOOL tell) {
  NSString *launcher = in(@"runs/play/version-99/build/xnative_launcher"), *script = playScript();
  NSMutableDictionary *env = [@{@"PLAY_TEST": @"1", @"PLAY_LOG": in(@"log")} mutableCopy], *pr = nil;
  [env addEntriesFromDictionary:vars ?: @{}];
  pr = [env mutableCopy];
  pr[@"PLAY_PRINT"] = @"1";
  NSArray *play = @[launcher, @"--run", @"--play"];
  if (settings) { put(in(@"settings.json"), settings); play = [play arrayByAddingObjectsFromArray:@[@"--settings", in(@"settings.json")]]; }
  Ran a = runThere(@[@"/bin/bash", script], env), b = runThere(play, nil);
  Ran pa = runThere(@[@"/bin/bash", script], pr), pb = runThere([play arrayByAddingObject:@"--print"], nil);
  NSUInteger left = 0, none = 0;
  NSArray *la = startLines(a.got, YES, &left), *lb = startLines(b.got, NO, &none), *qa = printLines(pa.out), *qb = printLines(pb.out);
  const BOOL same = a.code == 42 && b.code == 42 && la.count > 20 && [la isEqual:lb] && left == scriptOnly().count && !none && qa.count > 20 && [qa isEqual:qb];
  if (!same && tell) {
    fprintf(stderr, "%s: codes %d %d, script only %lu\n%s%s", what.UTF8String, a.code, b.code, (unsigned long)left, a.err.UTF8String, b.err.UTF8String);
    for (NSArray *pair in @[@[la, lb], @[qa, qb]]) {
      for (NSString *l in pair[0]) if (![pair[1] containsObject:l]) fprintf(stderr, "  only the script:   %s\n", l.UTF8String);
      for (NSString *l in pair[1]) if (![pair[0] containsObject:l]) fprintf(stderr, "  only the launcher: %s\n", l.UTF8String);
    }
  }
  return same;
}
// Slots: what could cost progress. The stand-in for the game writes nothing, so a changed folder would be the launcher's doing.
static NSString *sums(NSString *folder) {
  NSMutableString *t = [NSMutableString string];
  for (NSString *p in [[NSFileManager.defaultManager subpathsAtPath:folder] sortedArrayUsingSelector:@selector(compare:)]) [t appendFormat:@"%@ %@\n", p, [NSData dataWithContentsOfFile:[folder stringByAppendingPathComponent:p]] ?: @""];
  return t;
}
static void testSlots(void) {
  NSFileManager *fm = NSFileManager.defaultManager;
  NSString *launcher = in(@"runs/play/version-99/build/xnative_launcher"), *a = in(@"runs/play/t_drive"), *b = in(@"runs/play/t_drive_newgame"), *list = in(@"runs/play/slots.txt"), *backups = in(@"runs/play/backups"), *err = nil;
  readText99(kGood, nil);
  put([a stringByAppendingPathComponent:@"saves/SARC0015~1/v7/manifest"], @"a7");
  put([b stringByAppendingPathComponent:@"saves/SARC0015/v2/manifest"], @"b2");
  uint8_t head[296] = {6};
  [@"(Autosave) First Steps" getBytes:head + 36 maxLength:200 usedLength:NULL encoding:NSUTF16LittleEndianStringEncoding options:0 range:NSMakeRange(0, 22) remainingRange:NULL];
  [[NSData dataWithBytes:head length:sizeof head] writeToFile:[b stringByAppendingPathComponent:@"saves/SARC0015/v2/1"] atomically:YES];
  for (NSString *p in @[list, backups]) { runThere(@[@"/bin/chmod", @"-R", @"u+w", p], nil); [fm removeItemAtPath:p error:nil]; }
  NSString *a0 = sums(a), *b0 = sums(b), *toA = [NSString stringWithFormat:@"arg --temp\narg %@\n", a], *toB = [NSString stringWithFormat:@"arg --temp\narg %@\n", b];
  XlSlot *now = nil;
  NSArray<XlSlot *> *all = xlSlots(g_root, &now, &err);
  CHECKF(all.count == 2 && [now.name isEqual:@"Slot 1"] && [now.path isEqual:a] && [all[1].place isEqual:@"First Steps"] && !all[1].fresh && ![fm fileExistsAtPath:list], @"the two folders from before: %@", err);

  // Choosing: the other folder is started, by the button and by the script, and neither folder changes. Both are backed up before the first start, once.
  CHECKF(xlChooseSlot(g_root, 2, &err), @"%@", err);
  CHECKF(sameStart(@"the other slot", nil, nil, YES), @"with the other slot");
  Ran r = runThere(@[launcher, @"--run", @"--play"], nil);
  CHECKF([r.got containsString:toB] && ![r.got containsString:@"--save-dir"], @"%@", r.err);
  r = runThere(@[@"/bin/bash", playScript()], @{@"PLAY_TEST": @"1", @"PLAY_LOG": in(@"log"), @"PLAY_STORY": @"slot 1"});
  CHECKF([r.got containsString:toA], @"by its name: %@", r.out);
  r = runThere(@[@"/bin/bash", playScript()], @{@"PLAY_TEST": @"1", @"PLAY_LOG": in(@"log"), @"PLAY_STORY": @"nobody"});
  CHECKF(r.code == 2 && !r.got.length && [r.out containsString:@"Slot 1, Slot 2"], @"a name that isn't there: %@", r.out);
  CHECKF([sums(a) isEqual:a0] && [sums(b) isEqual:b0], @"a start changed a slot");
  NSArray *kept = [[fm contentsOfDirectoryAtPath:backups error:nil] sortedArrayUsingSelector:@selector(compare:)];
  CHECKF(kept.count == 2 && [kept[0] hasPrefix:@"t_drive-20"] && [kept[1] hasPrefix:@"t_drive_newgame-20"], @"%@", kept);
  if (kept.count == 2) CHECKF([sums([backups stringByAppendingPathComponent:kept[0]]) isEqual:a0] && [sums([backups stringByAppendingPathComponent:kept[1]]) isEqual:b0], @"the backups are complete");

  // A new one gets a folder nobody has, even if one with its number lies there, and begins with the opening film.
  put(in(@"runs/play/slots/slot-3/saves/x"), @"somebody's");
  XlSlot *c = xlNewSlot(g_root, @" Third ", &err);
  CHECKF([c.folder isEqual:@"runs/play/slots/slot-4"] && c.fresh && [c.name isEqual:@"Third"] && [readText(in(@"runs/play/slots/slot-3/saves/x")) isEqual:@"somebody's"], @"%@ %@", c.folder, err);
  CHECKF(!xlNewSlot(g_root, @"third", &err) && !xlNewSlot(g_root, @"a|b", &err) && !xlNewSlot(g_root, @"7", &err) && !xlNewSlot(g_root, @"slot 2", &err) && xlSlots(g_root, &now, nil).count == 3 && [now.name isEqual:@"Third"], @"names");
  CHECKF(sameStart(@"a new slot", nil, nil, YES), @"a new slot");
  CHECKF([runThere(@[launcher, @"--run", @"--play"], nil).got containsString:@"env XNATIVE_SKIP_INTRO=0\n"], @"the film");
  CHECKF(!xlRenameSlot(g_root, 2, @"Ann | Bob", &err) && !xlRenameSlot(g_root, 2, @"12", &err) && !xlRenameSlot(g_root, 2, @"THIRD", &err) && !xlRenameSlot(g_root, 2, @"Slot 1", &err) && xlRenameSlot(g_root, 2, @"", &err) && xlRenameSlot(g_root, 2, @"Ann", &err) && [xlSlots(g_root, &now, nil)[1].path isEqual:b] && [now.name isEqual:@"Third"] && [sums(b) isEqual:b0], @"only the name changes");

  for (NSString *w in @[@"2", @"Slot 2", @"ann"]) {   // renamed: by its number and by its new name
    r = runThere(@[@"/bin/bash", playScript()], @{@"PLAY_TEST": @"1", @"PLAY_LOG": in(@"log"), @"PLAY_STORY": w});
    CHECKF([r.got containsString:toB], @"PLAY_STORY=%@: %@", w, r.out);
  }
  // Two games in one slot: the second doesn't start. The lock goes with the game, whatever ends it.
  CHECKF(xlChooseSlot(g_root, 1, &err), @"%@", err);
  NSPipe *in0 = [NSPipe pipe];
  NSTask *game = [NSTask new];
  game.executableURL = [NSURL fileURLWithPath:launcher];
  game.arguments = @[@"--run", @"--play"];
  game.environment = @{@"PATH": @"/usr/bin:/bin", @"FAKE_OUT": at(@"first.got"), @"FAKE_WAIT": @"1"};
  game.standardError = [NSFileHandle fileHandleWithNullDevice];
  game.standardInput = in0;
  [game launchAndReturnError:nil];
  for (int i = 0; i < 100 && !readText(at(@"first.got")).length; i++) usleep(50000);
  r = runThere(@[launcher, @"--run", @"--play"], nil);
  CHECKF(r.code == XL_EXIT_REFUSED && !r.got.length && [r.err containsString:@"being played already"], @"a second game: %d %@", r.code, r.err);
  CHECKF(!xlSlotReady(g_root, a, &err) && xlSlotReady(g_root, b, &err), @"only this slot is taken");
  [game terminate];
  [game waitUntilExit];
  CHECKF(xlSlotReady(g_root, a, &err), @"free again: %@", err);
  // The same when the folder is named another way: the slot is taken, and the game gets the full path.
  [fm removeItemAtPath:at(@"first.got") error:nil];
  game = [NSTask new];
  game.executableURL = [NSURL fileURLWithPath:launcher];
  game.arguments = @[@"--run", @"--profile", @"play", @"--", @"--temp", @"runs/play/t_drive"];
  game.currentDirectoryURL = [NSURL fileURLWithPath:g_root];
  game.environment = @{@"PATH": @"/usr/bin:/bin", @"FAKE_OUT": at(@"first.got"), @"FAKE_WAIT": @"1"};
  game.standardError = [NSFileHandle fileHandleWithNullDevice];
  game.standardInput = [NSPipe pipe];   // a new one: the first start closed our reading end of in0
  [game launchAndReturnError:nil];
  for (int i = 0; i < 100 && !readText(at(@"first.got")).length; i++) usleep(50000);
  CHECKF([readText(at(@"first.got")) containsString:toA], @"the full path: %@", readText(at(@"first.got")));
  CHECK(!xlSlotReady(g_root, a, &err), @"a relative --temp plays the slot without its lock");
  if (game.running) { [game terminate]; [game waitUntilExit]; }

  // A folder that is gone is said and not made again; a list nobody understands stays as it is.
  [fm moveItemAtPath:a toPath:at(@"moved") error:nil];
  r = runThere(@[launcher, @"--run", @"--play"], nil);
  CHECKF(r.code == XL_EXIT_REFUSED && [r.err containsString:@"are gone"] && ![fm fileExistsAtPath:a], @"%@", r.err);
  r = runThere(@[@"/bin/bash", playScript()], @{@"PLAY_TEST": @"1", @"PLAY_LOG": in(@"log")});
  CHECKF(r.code == 2 && !r.got.length && ![fm fileExistsAtPath:a], @"%@", r.out);
  [fm moveItemAtPath:at(@"moved") toPath:a error:nil];
  put(list, @"chosen = 1\nslot 1 = runs/play/t_drive | One\nslot 2 = /elsewhere | Two\n");
  CHECKF(!xlSlots(g_root, &now, &err) && [err containsString:@"line 3"] && !xlChooseSlot(g_root, 1, nil) && !xlNewSlot(g_root, @"x", nil) && [readText(list) containsString:@"/elsewhere"], @"%@", err);
  [fm removeItemAtPath:list error:nil];
  runThere(@[@"/bin/chmod", @"-R", @"u+w", backups], nil);
  for (NSString *p in @[backups, a, b, in(@"runs/play/slots")]) [fm removeItemAtPath:p error:nil];
  [fm createDirectoryAtPath:a withIntermediateDirectories:YES attributes:nil error:nil];
}
static void testPlayIsTheScript(void) {
  NSString *choices = in(@"runs/play/graphics.txt");
  readText99(kGood, nil);
  CHECK(sameStart(@"as it is", nil, nil, YES), @"the play script and the Play button start different games");
  put(choices, @"profile = Full\nfaster_start = On\n");
  CHECK(sameStart(@"faster settings", nil, nil, YES), @"with faster settings");
  CHECK([runThere(@[in(@"runs/play/version-99/build/xnative_launcher"), @"--run", @"--play"], nil).got containsString:@"XNATIVE_LOOK_S_GRAPHICS"] == NO, @"the start switch is gone: the game's menu does it");
  put(choices, @"faster_start = Off\nfaster_start = On, smaller picture\n");
  CHECK(sameStart(@"smaller picture", nil, nil, YES), @"with a smaller picture");
  CHECK([runThere(@[in(@"runs/play/version-99/build/xnative_launcher"), @"--run", @"--play"], nil).got containsString:@"arg --perf-mode\narg performance\n"], @"the smaller picture reaches the game");
  put(in(@"mine.json"), @"{\"version\": 3, \"render_scale\": \"quality\"}");
  CHECK([runThere(@[in(@"runs/play/version-99/build/xnative_launcher"), @"--run", @"--play", @"--settings", in(@"mine.json")], nil).got containsString:@"arg --perf-mode\narg quality\n"], @"a preset chosen in the launcher counts more");
  [NSFileManager.defaultManager removeItemAtPath:choices error:nil];
  CHECK(sameStart(@"HDR", @{@"PLAY_HDR": @"on"}, @"{\"version\": 3, \"hdr\": true, \"audio\": false, \"frame_gen\": true, \"cache_dir\": \"/x\"}", YES), @"HDR on in both; old settings that are no longer the launcher's do nothing");
  put(in(@"old.json"), [NSString stringWithFormat:@"{\"version\": 3, \"save_dir\": \"%@\"}", g_save]);
  CHECK(![runThere(@[in(@"runs/play/version-99/build/xnative_launcher"), @"--run", @"--play", @"--settings", in(@"old.json")], nil).got containsString:@"--save-dir"], @"a save of an old settings file is copied over the progress");
  // PLAY_FRESH: the progress is kept first, once more for every time, and without a copy nothing starts.
  NSString *saves = in(@"runs/play/t_drive/saves/a/v1/0"), *backups = in(@"runs/play/backups");
  NSString *later = in(@"runs/play/t_drive/saves/a/v9/0"), *options = in(@"runs/play/t_drive/pls/settings/settings.xml");
  put(options, @"options");
  put(in(@"data/saves/save_worst_spin_base/saves/0009/a/v1/manifest"), @"start");
  NSDictionary *fresh = @{@"PLAY_FRESH": @"1", @"PLAY_TEST": @"1", @"PLAY_LOG": in(@"log")};
  for (NSUInteger n = 1; n <= 2; n++) {
    put(saves, @"progress");
    put(later, @"further");   // a higher version than the start save has: the game would go on with it
    CHECK([runThere(@[@"/bin/bash", playScript()], fresh).got containsString:@"--save-dir"], @"PLAY_FRESH starts from the save");
    CHECK([readText(in(@"runs/play/t_drive/saves/a/v1/manifest")) isEqual:@"start"] && !readText(saves).length && !readText(later).length && [readText(options) isEqual:@"options"], @"the slot has the start save, none of before, and its options");
    NSArray *aside = [[NSFileManager.defaultManager contentsOfDirectoryAtPath:backups error:nil] filteredArrayUsingPredicate:[NSPredicate predicateWithFormat:@"SELF BEGINSWITH 'replaced-t_drive-'"]];
    CHECKF(aside.count == n && [readText([backups stringByAppendingFormat:@"/%@/a/v9/0", aside.lastObject]) isEqual:@"further"], @"moved, not deleted: %@", aside);
    NSArray *kept = [[NSFileManager.defaultManager contentsOfDirectoryAtPath:backups error:nil] filteredArrayUsingPredicate:[NSPredicate predicateWithFormat:@"SELF BEGINSWITH 't_drive-'"]];
    CHECKF(kept.count == n, @"%lu backups after %lu fresh starts", (unsigned long)kept.count, (unsigned long)n);
    for (NSString *k in kept) CHECK([readText([backups stringByAppendingFormat:@"/%@/saves/a/v1/0", k]) isEqual:@"progress"], @"the backup holds the progress");
  }
  // A copy that breaks off is not left under the name of a whole backup, and the slot stays as it is.
  put(saves, @"progress");
  put(in(@"bad/cp"), @"#!/bin/bash\nmkdir -p \"${@: -1}\"; echo half > \"${@: -1}/half\"; exit 1\n");
  runThere(@[@"/bin/chmod", @"+x", in(@"bad/cp")], nil);
  NSMutableDictionary *full = [fresh mutableCopy];
  full[@"PATH"] = [in(@"bad") stringByAppendingString:@":/usr/bin:/bin:/usr/sbin:/sbin"];
  NSPredicate *whole = [NSPredicate predicateWithFormat:@"SELF BEGINSWITH 't_drive-' AND NOT SELF ENDSWITH '.part'"];
  const NSUInteger before = [[NSFileManager.defaultManager contentsOfDirectoryAtPath:backups error:nil] filteredArrayUsingPredicate:whole].count;
  Ran half = runThere(@[@"/bin/bash", playScript()], full);
  CHECKF(half.code == 2 && !half.got.length && [half.out containsString:@"no complete backup"] && [readText(saves) isEqual:@"progress"], @"%d %@", half.code, half.out);
  CHECK([[NSFileManager.defaultManager contentsOfDirectoryAtPath:backups error:nil] filteredArrayUsingPredicate:whole].count == before, @"half a backup has the name of a whole one");
  // Under a game that plays there nothing is moved.
  put(saves, @"progress");
  int held = -1;
  CHECK(xlSlotHold(g_root, in(@"runs/play/t_drive"), &held, NULL) && held >= 0, @"the lock");
  fcntl(held, F_SETFD, FD_CLOEXEC);
  Ran taken = runThere(@[@"/bin/bash", playScript()], fresh);
  CHECKF(taken.code == 2 && !taken.got.length && [readText(in(@"log/log.txt")) containsString:@"being played already"] && [readText(saves) isEqual:@"progress"], @"%d %@", taken.code, readText(in(@"log/log.txt")));
  close(held);
  // A start that is broken off while it waits for its turn (xn_lock.py) has changed nothing.
  NSString *lock = in(@"runs/bin/xn_lock.py"), *lockText = readText(lock);
  put(lock, @"import sys\nsys.exit(7)\n");
  Ran broken = runThere(@[@"/bin/bash", playScript()], fresh);
  CHECKF(broken.code == 7 && !broken.got.length && [readText(saves) isEqual:@"progress"], @"%d: broken off, and the progress is not in the slot", broken.code);
  put(lock, lockText);
  runThere(@[@"/bin/chmod", @"-R", @"u+w", backups], nil);
  [NSFileManager.defaultManager removeItemAtPath:backups error:nil];
  put(backups, @"a file in the way");
  Ran no = runThere(@[@"/bin/bash", playScript()], fresh);
  CHECK(no.code == 2 && !no.got.length && [readText(saves) isEqual:@"progress"], @"it starts without a backup");
  [NSFileManager.defaultManager removeItemAtPath:backups error:nil];
  [NSFileManager.defaultManager removeItemAtPath:in(@"runs/play/slots.txt") error:nil];
  [NSFileManager.defaultManager removeItemAtPath:in(@"runs/play/t_drive") error:nil];
  CHECK(sameStart(@"first start", nil, nil, YES), @"the first start brings the save along");
  [NSFileManager.defaultManager createDirectoryAtPath:in(@"runs/play/t_drive") withIntermediateDirectories:YES attributes:nil error:nil];
  // The comparison sees a difference.
  CHECK(!sameStart(@"", @{@"PLAY_GRID": @"1"}, nil, NO), @"a changed switch is not noticed");
  CHECK(!sameStart(@"", @{@"PLAY_AUDIO": @"off"}, nil, NO), @"a changed argument is not noticed");
  // A faulty file: neither starts anything, both say which line.
  for (NSString *faulty in @[[kGood stringByAppendingString:@"\nfixed XNATIVE_TILES = 1\n"], @""]) {
    if (faulty.length) readText99(faulty, nil); else [NSFileManager.defaultManager removeItemAtPath:in(@"runs/play/version-99/play.txt") error:nil];
    NSString *say = faulty.length ? @"line 16: XNATIVE_TILES is already set on line 13" : @"play.txt can't be read";
    Ran a = runThere(@[@"/bin/bash", playScript()], @{@"PLAY_TEST": @"1", @"PLAY_LOG": in(@"log2")}), b = runThere(@[in(@"runs/play/version-99/build/xnative_launcher"), @"--run", @"--play"], nil);
    CHECK(a.code == 2 && !a.got.length && [a.out containsString:say] && ![NSFileManager.defaultManager fileExistsAtPath:in(@"log2")], ([a.out stringByAppendingString:a.err]));
    CHECK(b.code == XL_EXIT_REFUSED && !b.got.length && [b.err containsString:say], b.err);
  }
}

// A plain checkout: no play.txt, no saves, no cache yet. The default-play.txt of the repository starts a new game; a play.txt goes before it.
static void testPlainCheckout(void) {
  NSString *was = g_root;
  g_root = at(@"plain");
  NSFileManager *fm = NSFileManager.defaultManager;
  NSString *launcher = in(@"build/xnative_launcher"), *file = in(@XL_DEFAULT_PLAY), *start = in(@"data/saves/save_worst_spin_base");
  for (NSString *d in @[@"src", @"build"]) [fm createDirectoryAtPath:in(d) withIntermediateDirectories:YES attributes:nil error:nil];
  put(in(@"Makefile"), @"");
  put(in(@"data/game/game_scarlett_master.exe"), @"x");
  [fm copyItemAtPath:@"build/xnative_launcher" toPath:launcher error:nil];
  [fm copyItemAtPath:@"build/fake_xnative_run" toPath:in(@"build/xnative_run") error:nil];
  NSArray *play = @[launcher, @"--run", @"--play"];
  Ran none = runThere(play, nil);
  CHECK(none.code == XL_EXIT_REFUSED && [none.err containsString:@"play.txt can't be read"], none.err);
  [fm copyItemAtPath:@XL_DEFAULT_PLAY toPath:file error:nil];
  XlVersionFile f = xlReadVersionFile(file, g_root, nil);
  CHECKF(!f.error && f.env.count > 20 && [f.cache isEqual:in(@"caches/play")] && !f.pack, @"%@", f.error);
  Ran a = runThere(play, nil);
  NSString *got = [a.got description];
  CHECKF(a.code != XL_EXIT_REFUSED && got.length && [got containsString:@"XNATIVE_SKIP_INTRO=0"] && ![got containsString:@"--save-dir"], @"a new game: %d %@ %@", a.code, a.err, got);
  [fm createDirectoryAtPath:start withIntermediateDirectories:YES attributes:nil error:nil];
  Ran b = runThere(play, nil);
  CHECKF([[b.got description] containsString:@"XNATIVE_SKIP_INTRO=1"] && [[b.got description] containsString:@"save_worst_spin_base"], @"with a start save: %@", b.got);
  put(in(@"play.txt"), @"");
  Ran c = runThere(play, nil);
  CHECKF(c.code == XL_EXIT_REFUSED && [c.err containsString:@"/play.txt: the entry 'format' is missing"], @"a play.txt goes first: %@", c.err);
  put(in(@"play.txt"), [NSString stringWithContentsOfFile:file encoding:NSUTF8StringEncoding error:nil]);
  CHECK([xlReadVersionFile(in(@"play.txt"), g_root, nil).error containsString:@"the folder is missing: caches/play"], @"only the default may lack its cache");
  g_root = was;
}

static int runNeg(void) {
  XlPlan p = plan(XL_PROFILE_PLAY, nil, nil, nil, nil, nil), b = plan(XL_PROFILE_BENCH, nil, nil, nil, nil, nil);
  CHECK([p.launch.argv isEqual:b.launch.argv], @"neg: play and bench are identical");
  CHECK(has(b, @"--window"), @"neg: bench opens a window");
  CHECK(plan(XL_PROFILE_BENCH, @[@[@"vsync", @"on"]], nil, nil, nil, nil).ok, @"neg: an unknown key is accepted");
  CHECK(plan(XL_PROFILE_BENCH, nil, @[@[@"XNATIVE_STREAM_GOVERNER", @"0"]], nil, nil, nil).ok, @"neg: a misspelt variable is accepted");
  CHECK([after(plan(XL_PROFILE_PLAY, nil, nil, nil, nil, @[at(@"no_packs")]), @"--hw-rt") isEqual:@"off"], @"neg: no ray tracing without a pack");
  CHECK(xlFlagClass(@"--not-a-flag", NULL, NULL) != XL_FLAG_UNKNOWN, @"neg: an unlisted flag is known");
  CHECK(runCli([spin() arrayByAddingObjectsFromArray:tail()], nil, NO).code == 0, @"neg: the game's exit code is lost");
  CHECK(runCli([spin() arrayByAddingObjectsFromArray:tail()], nil, YES).code == 42, @"neg: SIGTERM does not reach the game");
  const int want = 8;
  BOOL all = g_fail == want && g_pass == 0;
  fprintf(stderr, all ? "test_launch --neg: ALL %d/%d caught\n" : "test_launch --neg: only %d/%d caught\n", g_fail, want);
  return all ? 1 : 0;
}

// Which folder and which list file: a pack that goes by numbers, one from before, and what is missing.
static void testCacheInUse(void) {
  NSString *c = at(@"use/play-1"), *num = at(@"use/num"), *old = at(@"use/old");
  put([num stringByAppendingPathComponent:@"pack_number.json"], @"{}");
  put([old stringByAppendingPathComponent:@"pack.json"], @"{}");
  CHECK([xlPackList(num).lastPathComponent isEqual:@"pack_number.json"] && [xlPackList(old).lastPathComponent isEqual:@"pack.json"] && !xlPackList(at(@"use/none")) && !xlPackList(nil), @"the list file of a pack");
  CHECKF([xlCacheInUse(c, num) isEqual:c], @"no other folder yet: %@", xlCacheInUse(c, num));
  put([c stringByAppendingString:@"-fixed/x"], @"");
  put([c stringByAppendingString:@"-number/x"], @"");
  CHECKF([xlCacheInUse(c, num) hasSuffix:@"play-1-number"] && [xlCacheInUse(c, old) hasSuffix:@"play-1-fixed"], @"%@, %@", xlCacheInUse(c, num), xlCacheInUse(c, old));
  CHECK([xlCacheInUse(c, nil) hasSuffix:@"play-1-number"], @"without a pack: what its own folder will be cloned from");
  put([c stringByAppendingString:@"-own/x"], @"");
  CHECK([xlCacheInUse(c, nil) hasSuffix:@"play-1-own"] && [xlCacheInUse(c, num) hasSuffix:@"play-1-number"], @"without a pack: its own folder");
  NSString *full = at(@"use/v-full-number");
  CHECK([xlCacheInUse(full, num) isEqual:full], @"a finished build is used as it is");
}
int main(int argc, char **argv) {
  int rc = 0;
  @autoreleasepool {
    char cwd[4096];
    if (!getcwd(cwd, sizeof cwd) || access("src/app/xnative_run.m", R_OK) || access("build/xnative_launcher", X_OK)) {
      fprintf(stderr, "test_launch: run it from the repository root, after `make xn_config launcher`\n");
      return 2;
    }
    g_tmp = [NSString stringWithFormat:@"%s/build/test_launch.%d", cwd, getpid()];
    g_packs = at(@"packs");
    g_game = at(@"game");
    g_save = at(@"save");
    put([g_packs stringByAppendingPathComponent:@"a/pack.json"], @"{}");
    put([g_game stringByAppendingPathComponent:@"game_scarlett_master.exe"], @"x");
    put([g_save stringByAppendingPathComponent:@"saves/s"], @"x");
    NSFileManager *fm = NSFileManager.defaultManager;
    [fm createDirectoryAtPath:at(@"bin/build") withIntermediateDirectories:YES attributes:nil error:nil];
    [fm createDirectoryAtPath:at(@"bin/src") withIntermediateDirectories:YES attributes:nil error:nil];
    put(at(@"bin/Makefile"), @"");   // makes at("bin") a repository root of its own, so nothing real is resolved
    [fm copyItemAtPath:@"build/xnative_launcher" toPath:at(@"bin/build/xnative_launcher") error:nil];
    [fm copyItemAtPath:@"build/fake_xnative_run" toPath:at(@"bin/build/xnative_run") error:nil];
    if (argc > 1 && !strcmp(argv[1], "--neg")) rc = runNeg();
    else {
      testDefaults();
      testBenchDiffersOnlyAsListed();
      testRefusals();
      testPlayersFolders();
      testInheritedNames();
      testRayTracingGuard();
      testMigration();
      testFlagTable();
      makeRoot();
      testVersionFile();
    testPlainCheckout();
    testCacheInUse();
      testPlayIsTheScript();
    testSlots();
      testRealRuns();
      fprintf(stderr, "test_launch: %d passed, %d failed\n", g_pass, g_fail);
      rc = g_fail ? 1 : 0;
    }
    [fm removeItemAtPath:g_tmp error:nil];
  }
  return rc;
}
