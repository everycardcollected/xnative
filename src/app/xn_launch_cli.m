// xn_launch_cli.m: `xnative_launcher --run`, the headless launch path. Same settings, argv and environment code as the
// window (xn_launch.m). Everything it decides is printed to stderr first; stdout is left to the game.
#import "xn_launch.h"
#import "xn_slot.h"
#include <string.h>
#include <unistd.h>

static void usage(FILE *f) {
  fprintf(f, "usage: xnative_launcher --run [--profile play|bench] [--settings <file>] [--set key=value]...\n"
             "                              [--env XNATIVE_NAME=value]... [--version-file <file>] [--print] [-- <xnative_run flags>]\n"
             "       xnative_launcher --run --play [--settings <file>] [--print]\n\n"
             "Starts the game without the window. The game replaces this process: same PID, exit code and open files.\n"
             "It starts from the built-in defaults; the player's saved settings are used only with --settings.\n\n"
             "  --version-file  shader cache, pack, flags and variables of a version for playing (runs/play/version-N/play.txt);\n"
             "                  its PLAY_ variables are read from the shell, and what this command names itself wins over the file\n"
             "  --play     what the Play button of the window starts: the version file beside this program and the settings\n"
             "  --print    print what would run (stdout) and exit\n"
             "  exit code  the game's own; %d: refused, nothing started; %d: the game could not be started\n\n"
             "settings for --set:\n", XL_EXIT_REFUSED, XL_EXIT_NOT_STARTED);
  unsigned n = 0;
  const XlSetting *t = xlSettings(&n);
  for (unsigned i = 0; i < n; i++)
    fprintf(f, "  %-13s %s; %s%s\n", t[i].key.UTF8String, t[i].meaning.UTF8String,
            t[i].kind == XL_KIND_PATH ? "a path" : [NSString stringWithFormat:@"%@ [%@]", t[i].allowed ?: @"on|off", t[i].def].UTF8String,
            t[i].dev ? " (development)" : "");
}

static int refuse(NSString *why) {
  for (NSString *line in [why componentsSeparatedByString:@"\n"]) fprintf(stderr, "[launch] refused: %s\n", line.UTF8String);
  return XL_EXIT_REFUSED;
}

int xlRunMain(int argc, char **argv) {
  @autoreleasepool {
    XlRequest rq = {.strictEnv = YES};
    NSMutableArray *sets = [NSMutableArray array], *env = [NSMutableArray array], *extra = [NSMutableArray array];
    NSString *file = nil, *version = nil;
    BOOL print = NO, run = NO, play = NO, other = NO;
    for (int i = 1; i < argc; i++) {
      const char *a = argv[i];
      BOOL value = !strcmp(a, "--profile") || !strcmp(a, "--settings") || !strcmp(a, "--set") || !strcmp(a, "--env") || !strcmp(a, "--version-file");
      other |= !strcmp(a, "--") || (value && strcmp(a, "--settings"));
      if (!strcmp(a, "--run") && !run) run = YES;
      else if (!strcmp(a, "--play")) play = YES;
      else if (!strcmp(a, "--print") || !strcmp(a, "--print-argv")) print = YES;
      else if (!strcmp(a, "--help") || !strcmp(a, "-h")) { usage(stdout); return 0; }
      else if (!strcmp(a, "--")) {
        while (++i < argc) {
          NSString *w = @(argv[i]);
          if (!w) return refuse(@"an argument is not UTF-8");
          [extra addObject:w];
        }
      } else if (value) {
        NSString *v = i + 1 < argc ? @(argv[++i]) : nil;
        if (!v.length) return refuse([NSString stringWithFormat:@"%s needs a value", a]);
        if (!strcmp(a, "--profile")) {
          if (![@[@"play", @"bench"] containsObject:v]) return refuse([NSString stringWithFormat:@"unknown profile '%@' (play|bench)", v]);
          rq.profile = [v isEqualToString:@"bench"] ? XL_PROFILE_BENCH : XL_PROFILE_PLAY;
        } else if (!strcmp(a, "--settings")) {
          file = xlSettingsPath(v);
        } else if (!strcmp(a, "--version-file")) {
          if (version) return refuse(@"--version-file was given twice");
          version = v;
        } else {
          NSRange eq = [v rangeOfString:@"="];
          if (eq.location == NSNotFound || eq.location == 0) return refuse([NSString stringWithFormat:@"%s '%@' is not name=value", a, v]);
          [(!strcmp(a, "--set") ? sets : env) addObject:@[[v substringToIndex:eq.location], [v substringFromIndex:eq.location + 1]]];
        }
      } else {
        return refuse([NSString stringWithFormat:@"unknown option '%s' (runtime flags go after --; see --run --help)", a]);
      }
    }

    NSMutableArray<NSString *> *notes = [NSMutableArray array];
    if (file) {
      // A window falls back to defaults on a bad file; a run that asked for one must not.
      NSData *d = [NSData dataWithContentsOfFile:file];
      if (!d || ![[NSJSONSerialization JSONObjectWithData:d options:0 error:nil] isKindOfClass:NSDictionary.class])
        return refuse([NSString stringWithFormat:@"cannot read the settings file %@", file]);
      rq.base = xlLoad(file, notes);
    }
    rq.sets = sets;
    rq.env = env;
    rq.extra = extra;
    NSString *runPath = xlRunPath(), *err = nil;
    NSDictionary *inherited = xlEnviron();
    if (play && other) return refuse(@"--play goes with --settings and --print only: it starts what the Play button starts");
    if (play) {
      NSMutableDictionary *mine = xlNormalize(rq.base, nil);
      xlSmallerPicture(mine, file, xlRoot());
      rq = xlPlayRequest(mine, xlReadVersionFile(xlVersionFilePath(), xlRoot(), nil), xlRoot());
    } else if (version) rq.version = xlReadVersionFile(version, xlRoot(), inherited);
    XlPlan p = xlPlan(rq, runPath, inherited, xlPackRoots(rq.base, runPath));
    for (NSString *n in notes) fprintf(stderr, "[launch] %s\n", n.UTF8String);
    if (!p.ok) return refuse(p.error);
    xlPrintPlan(print ? stdout : stderr, p, rq.profile, file ?: @"built-in defaults");
    if (print) return 0;
    if (access(runPath.fileSystemRepresentation, X_OK) != 0) {
      fprintf(stderr, "[launch] not started: %s is missing; build it with `make run`\n", runPath.UTF8String);
      return XL_EXIT_NOT_STARTED;
    }
    NSString *drive = xlLaunchDrive(p.launch);
    if (rq.profile == XL_PROFILE_PLAY && drive && (!xlSlotReady(xlRoot(), drive, &err) || !xlSlotHold(xlRoot(), drive, NULL, &err))) return refuse(err);
    xlExec(p.launch, inherited, &err);
    fprintf(stderr, "[launch] not started: %s\n", err.UTF8String);
    return XL_EXIT_NOT_STARTED;
  }
}
