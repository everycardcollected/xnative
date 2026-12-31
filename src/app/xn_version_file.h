// The launcher and play script share this reader for play.txt.
// format = 1                              first entry
// version = version-22                    the folder the file lies in
// commit = <40 hex digits>                as in the file COMMIT beside it
// cache = caches/play-24                  project folders only, no "..", must be there
// pack = data/shader-packs/r87_10_number
// folder = data/nss                       must be there, or nothing starts; any number of them
// flag = --no-auto-precompile             any number of them, only those of kXlFileFlags
// fixed XNATIVE_STAGED_WHOLE = 1          always passed
// switch PLAY_TILES XNATIVE_TILES = 6     the variable PLAY_TILES changes it for one start of the play script; "-": not passed unless PLAY_TILES is
// set
// default-play.txt, in the repository, is the same for a plain checkout (tools/play/default_play.py): there the cache folder need not be there yet.
// "#" starts a comment. Anything unknown, given twice or missing stops the start and names the line: a version never starts half configured. What the
// player chooses (console, resolution, preset, HDR, frame generation, sound, Kid Mode, faster settings) and what belongs to one session may not stand
// here.
#ifndef XN_VERSION_FILE_H
#define XN_VERSION_FILE_H
#import <Foundation/Foundation.h>

#define XL_DEFAULT_PLAY "default-play.txt"

typedef struct {
  NSString *error;                          // nil: everything below is there
  NSString *path, *version, *commit, *cache, *pack;   // cache and pack are full paths
  NSArray<NSString *> *flags;
  NSArray<NSArray<NSString *> *> *env;      // {XNATIVE_NAME, value}, in the file's order
  NSArray<NSString *> *changed;             // "XNATIVE_NAME by PLAY_NAME" for each switch this start changes
} XlVersionFile;

// root: the project folder. shell: where the PLAY_ variables are looked up, nil for the launcher window, which knows none.
XlVersionFile xlReadVersionFile(NSString *path, NSString *root, NSDictionary<NSString *, NSString *> *shell);

#endif
