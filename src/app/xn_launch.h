// xn_launch.h: the one path from settings to a running game. The launcher window, --print-argv and the headless --run
// mode all resolve their settings, argv and environment here, so play and benchmarks cannot drift apart.
// Pure model plus one execve(); no AppKit, no Metal. See xnative_launcher.m for the command line and the window.
#ifndef XN_LAUNCH_H
#define XN_LAUNCH_H
#import <Foundation/Foundation.h>
#import "xn_version_file.h"
#include <stdint.h>
#include <stdio.h>

enum { XL_SETTINGS_VERSION = 3 };

// Settings: the 13 player settings, plus shader_pack (development: only --set can change it; a settings file cannot).
typedef enum { XL_KIND_PATH, XL_KIND_ENUM, XL_KIND_BOOL } XlKind;
typedef struct {
  __unsafe_unretained NSString *key;
  XlKind kind;
  __unsafe_unretained NSString *def;      // bool: "on" / "off"
  __unsafe_unretained NSString *allowed;  // enum: "a|b|c"
  __unsafe_unretained NSString *meaning;  // one line for --help
  BOOL dev;                               // not a player setting
} XlSetting;
const XlSetting *xlSettings(unsigned *count);
const XlSetting *xlSettingFor(NSString *key);              // NULL = unknown key
NSArray<NSString *> *xlAllowed(NSString *key);             // enum values, nil for other kinds
NSDictionary *xlDefaults(void);                            // the only defaults there are ("version" included)
NSString *xlValueText(NSDictionary *s, NSString *key);     // "on", "1080p", "/a/b", "" (always a string)
BOOL xlSetText(NSMutableDictionary *s, NSString *key, NSString *text, NSString **error);  // --set key=text

NSString *xlString(NSDictionary *s, NSString *key);
NSString *xlEnum(NSDictionary *s, NSString *key);          // falls back to the default when invalid
BOOL xlBool(NSDictionary *s, NSString *key);

// Fills absent keys, repairs invalid values, migrates version 1 / 2. Unknown keys stay in the file but do nothing.
// notes (may be nil) says what changed.
NSMutableDictionary *xlNormalize(NSDictionary *raw, NSMutableArray<NSString *> *notes);
NSString *xlSettingsPath(NSString *override);
NSMutableDictionary *xlLoad(NSString *path, NSMutableArray<NSString *> *notes);
// A file of another version, or one that is not JSON, is copied next to itself before it is replaced.
BOOL xlSave(NSDictionary *s, NSString *path, NSString **error);

// Derived values
uint32_t xlResWidth(NSString *res);
uint32_t xlResHeight(NSString *res);
uint32_t xlRenderHeight(NSString *res, NSString *scale);   // the runtime's own rounding
NSString *xlEffectiveUpscaler(NSDictionary *s);
NSString *xlDefaultGameDir(void);
NSString *xlDefaultCacheDir(void);
NSString *xlCacheDir(NSDictionary *s);
NSString *xlGameExe(NSDictionary *s, NSString **error);    // nil + what to do about it
NSString *xlRunPath(void);                                 // the xnative_run next to this executable

typedef enum { XL_PACK_NONE, XL_PACK_MANUAL, XL_PACK_AUTO_STAMP, XL_PACK_AUTO_NEWEST, XL_PACK_AUTO_MISSING } XlPackSource;
typedef struct {
  NSString *path;       // nil = run without a pack
  XlPackSource source;
} XlPack;
NSArray<NSString *> *xlPackRoots(NSDictionary *s, NSString *runPath);
NSArray<NSString *> *xlPackCandidates(NSArray<NSString *> *roots);
XlPack xlResolvePack(NSDictionary *s, NSString *cacheDir, NSArray<NSString *> *roots);
NSString *xlPackSha(NSString *dir);

typedef enum { XL_CACHE_FRESH, XL_CACHE_STALE, XL_CACHE_NO_STAMP, XL_CACHE_NO_WORKLIST, XL_CACHE_PACK_STALE } XlCacheState;
XlCacheState xlCacheState(NSString *dir, NSString *packDir);
// The folder the game really runs from (<cache>-number, <cache>-fixed or the cache itself), and the list file of a pack, nil without a readable one.
NSDictionary *xlStamp(NSString *cacheDir);
NSString *xlCacheInUse(NSString *cacheDir, NSString *packDir);
NSString *xlPackList(NSString *packDir);

// Launch
typedef struct {
  NSArray<NSString *> *argv;                  // argv[0] = xnative_run path, last = the game executable
  NSDictionary<NSString *, NSString *> *env;  // XNATIVE_* the launcher sets
  NSArray<NSString *> *unset;                 // inherited XNATIVE_* the launcher removes (all of them)
  NSArray<NSString *> *notes;                 // adjustments made (e.g. FSR 4 on Series S)
  XlPack pack;
} XlLaunch;

typedef enum { XL_PROFILE_PLAY, XL_PROFILE_BENCH } XlProfile;

// Everything that decides a run. Zero-initialised = the Play button with built-in defaults.
typedef struct {
  NSDictionary *base;               // nil = built-in defaults; otherwise a loaded settings file
  XlProfile profile;
  NSArray<NSArray<NSString *> *> *sets;   // {key, text} pairs, applied after the profile
  NSArray<NSArray<NSString *> *> *env;    // {XNATIVE_NAME, value} pairs
  NSArray<NSString *> *extra;             // runtime flags after "--"
  BOOL strictEnv;                         // refuse inherited XNATIVE_* instead of dropping them
  NSString *error;                        // nil, or why nothing may start (the chosen slot)
  XlVersionFile version;                  // path nil = none. Its cache, pack, flags and variables lie under sets, env and extra, which win over them
} XlRequest;

typedef struct {
  BOOL ok;
  NSString *error;                              // one line per problem when !ok
  NSDictionary *settings;                       // fully resolved
  NSDictionary<NSString *, NSString *> *origin; // key -> "default" / "file" / "bench" / "--set"
  NSArray<NSString *> *profileChanges;          // the complete list of what bench changes against play
  NSArray<NSString *> *requested;               // what this command asked for on top (--set, --env, --)
  XlLaunch launch;
} XlPlan;

XlPlan xlPlan(XlRequest rq, NSString *runPath, NSDictionary<NSString *, NSString *> *inherited, NSArray<NSString *> *packRoots);

// Play uses the version file beside the launcher and the settings selected in the window.
// xlSmallerPicture: an old choice "Faster settings: On, smaller picture" of the game's menu stands for the quality preset Performance. It is taken
// over as long as no preset has been chosen in the launcher (path: its settings file).
void xlSmallerPicture(NSMutableDictionary *settings, NSString *path, NSString *root);
XlRequest xlPlayRequest(NSDictionary *settings, XlVersionFile version, NSString *root);
NSString *xlVersionFilePath(void);                         // <folder of the version>/play.txt, seen from its build folder; in a checkout without one, its default-play.txt
NSString *xlRoot(void);                                    // the project folder

typedef enum { XL_FLAG_UNKNOWN, XL_FLAG_OWNED, XL_FLAG_INPUT, XL_FLAG_OUTPUT, XL_FLAG_SAVE, XL_FLAG_RUN, XL_FLAG_TEST, XL_FLAG_REFUSED } XlFlagClass;
XlFlagClass xlFlagClass(NSString *flag, int *arity, NSString **owner);  // runtime flags the launcher knows about
NSString *xlEnvOwner(NSString *name);                                    // what to use in place of --env for a variable that has a setting, or nil
BOOL xlKnownEnvName(NSString *name);                                    // read somewhere in the source tree

NSDictionary<NSString *, NSString *> *xlEnviron(void);
NSDictionary<NSString *, NSString *> *xlFinalEnv(NSDictionary<NSString *, NSString *> *inherited, XlLaunch L);
NSString *xlCommandLine(XlLaunch L);
NSString *xlLaunchDrive(XlLaunch L);                       // the save folder it plays in (--temp), nil without one
// Every setting with its origin, the differences from play, argv, env and the runtime's built-in defaults.
void xlPrintPlan(FILE *f, XlPlan p, XlProfile profile, NSString *source);
// Replaces this process with xnative_run: the caller's PID, signals and exit code are the game's. Returns only on failure.
void xlExec(XlLaunch L, NSDictionary<NSString *, NSString *> *inherited, NSString **error);

// `xnative_launcher --run ...` (xn_launch_cli.m): the headless way in, for benchmarks and scripts. argv is main's.
// Returns an exit code, or does not return because the process became the game.
enum { XL_EXIT_REFUSED = 64, XL_EXIT_NOT_STARTED = 71 };
int xlRunMain(int argc, char **argv);

#endif
