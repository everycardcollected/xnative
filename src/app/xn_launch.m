// xn_launch.m: see xn_launch.h.
// The production command-line flags every run passes are kProdCliFlags. Proven engine settings are not here: they are
// built into xnative_run (include/xn_prod_defaults.h), so play and benchmarks get the same ones.
// Compiled with -fobjc-arc -Wall -Wextra -Werror.
#import "xn_launch.h"
#include "gpuc_build_id.h"    // XN_GPUC_BUILD_ID / XN_MSC_BUILD_ID (#define strings only)
#include "xn_env_names.h"     // generated: every XNATIVE_* name the source tree reads
#include "xn_prod_defaults.h" // the built-in production defaults (listed)
#include "xn_repo_paths.h"
#include "xnative_scale.h"

#include "xn_pack_file.h"
#include "xn_player_file.h"
#import "xn_slot.h"
#include <CommonCrypto/CommonDigest.h> // pack.json digest (matches gfxShaderPackFingerprint)
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern char **environ;

static NSString *const kGameExeName = @"game_scarlett_master.exe";

static NSString *xlRepoPath(NSString *rel) {
  char buf[PATH_MAX] = "";
  if (xnRepoPath(buf, sizeof buf, rel.UTF8String)) return @(buf);
  return rel;
}

NSString *xlRoot(void) { return xlRepoPath(@""); }
NSString *xlDefaultGameDir(void) { return xlRepoPath(@"data/game"); }
NSString *xlDefaultCacheDir(void) { return xlRepoPath(@"caches/xnative"); }

// ---------------------------------------------------------------------------------------------------------------
// Settings
// ---------------------------------------------------------------------------------------------------------------

const XlSetting *xlSettings(unsigned *count) {
  static const XlSetting t[] = {
    {@"console", XL_KIND_ENUM, @"seriesx", @"seriesx|seriess", @"which console the game thinks it runs on", NO},
    {@"display_res", XL_KIND_ENUM, @"1080p", @"720p|900p|1080p|1440p|4k", @"output resolution", NO},
    {@"render_scale", XL_KIND_ENUM, @"balanced", @"native|quality|balanced|performance|economy", @"quality preset (render resolution)", NO},
    {@"upscaler", XL_KIND_ENUM, @"fsr4", @"fsr4|metalfx|spatial|off", @"upscaler (fsr4 needs seriesx)", NO},
    {@"frame_gen", XL_KIND_BOOL, @"on", nil, @"frame generation", NO},
    {@"hdr", XL_KIND_BOOL, @"off", nil, @"HDR picture (needs an HDR screen)", NO},
    {@"hud", XL_KIND_ENUM, @"compact", @"off|minimal|compact|detailed", @"on-screen counter", NO},
    {@"audio", XL_KIND_BOOL, @"on", nil, @"sound", NO},
    {@"kid_mode", XL_KIND_BOOL, @"off", nil, @"Kid Mode", NO},
    {@"kid_audio", XL_KIND_ENUM, @"bleep", @"bleep|mute|off", @"Kid Mode sound (used when kid_mode is on)", NO},
    {@"game", XL_KIND_PATH, @"", nil, @"game folder, or its .exe (empty: <repo>/data/game)", NO},
    {@"save_dir", XL_KIND_PATH, @"", nil, @"save folder copied in at every start (empty: continue)", NO},
    {@"cache_dir", XL_KIND_PATH, @"", nil, @"shader cache folder (empty: <repo>/caches/xnative)", NO},
    {@"shader_pack", XL_KIND_PATH, @"", nil, @"shader pack folder, or 'none' (empty: match the cache)", YES},
  };
  if (count) *count = (unsigned)(sizeof t / sizeof t[0]);
  return t;
}

const XlSetting *xlSettingFor(NSString *key) {
  unsigned n = 0;
  const XlSetting *t = xlSettings(&n);
  for (unsigned i = 0; i < n; i++)
    if ([t[i].key isEqual:key]) return &t[i];
  return NULL;
}

NSArray<NSString *> *xlAllowed(NSString *key) { return [xlSettingFor(key)->allowed componentsSeparatedByString:@"|"]; }

static id xlDefaultValue(const XlSetting *d) { return d->kind == XL_KIND_BOOL ? @([d->def isEqualToString:@"on"]) : d->def; }

NSDictionary *xlDefaults(void) {
  NSMutableDictionary *s = [NSMutableDictionary dictionaryWithObject:@(XL_SETTINGS_VERSION) forKey:@"version"];
  unsigned n = 0;
  const XlSetting *t = xlSettings(&n);
  for (unsigned i = 0; i < n; i++) s[t[i].key] = xlDefaultValue(&t[i]);
  return s;
}

static BOOL xlValid(const XlSetting *d, id v) {
  if (d->kind == XL_KIND_BOOL) return [v isKindOfClass:NSNumber.class];
  if (![v isKindOfClass:NSString.class]) return NO;
  return d->kind == XL_KIND_PATH || [[d->allowed componentsSeparatedByString:@"|"] containsObject:v];
}

static id xlValue(NSDictionary *s, NSString *key) {
  const XlSetting *d = xlSettingFor(key);
  id v = s[key];
  return xlValid(d, v) ? v : xlDefaultValue(d);
}

NSString *xlString(NSDictionary *s, NSString *key) { return xlValue(s, key); }
NSString *xlEnum(NSDictionary *s, NSString *key) { return xlValue(s, key); }
BOOL xlBool(NSDictionary *s, NSString *key) { return [xlValue(s, key) boolValue]; }

NSString *xlValueText(NSDictionary *s, NSString *key) {
  id v = xlValue(s, key);
  return [v isKindOfClass:NSNumber.class] ? ([v boolValue] ? @"on" : @"off") : v;
}

static NSString *xlAbsolute(NSString *p) {
  p = p.stringByExpandingTildeInPath;
  if (p.length && !p.isAbsolutePath) p = [NSFileManager.defaultManager.currentDirectoryPath stringByAppendingPathComponent:p];
  return p.stringByStandardizingPath;
}

static NSArray<NSString *> *xlKeyNames(void) {
  NSMutableArray *a = [NSMutableArray array];
  unsigned n = 0;
  const XlSetting *t = xlSettings(&n);
  for (unsigned i = 0; i < n; i++) [a addObject:t[i].key];
  return a;
}

BOOL xlSetText(NSMutableDictionary *s, NSString *key, NSString *text, NSString **error) {
  const XlSetting *d = xlSettingFor(key);
  if (!d) {
    if (error) *error = [NSString stringWithFormat:@"unknown setting '%@' (known: %@)", key, [xlKeyNames() componentsJoinedByString:@" "]];
    return NO;
  }
  if (d->kind == XL_KIND_BOOL) {
    NSString *t = text.lowercaseString;
    BOOL on = [@[@"on", @"true", @"yes", @"1"] containsObject:t], off = [@[@"off", @"false", @"no", @"0"] containsObject:t];
    if (!on && !off) {
      if (error) *error = [NSString stringWithFormat:@"%@='%@' is not valid (on|off)", key, text];
      return NO;
    }
    s[key] = @(on);
    return YES;
  }
  if (d->kind == XL_KIND_ENUM) {
    if (!xlValid(d, text)) {
      if (error) *error = [NSString stringWithFormat:@"%@='%@' is not valid (%@)", key, text, d->allowed];
      return NO;
    }
    s[key] = text;
    return YES;
  }
  s[key] = ([key isEqualToString:@"shader_pack"] && [text isEqualToString:@"none"]) ? text : xlAbsolute(text);
  return YES;
}

// Version 1 and 2 had engine switches next to the player settings. They are gone from the file; a value that differed
// from its old default is reported. The pack stays matched to the cache: a hand-picked folder joins the search list.
static void xlMigrate(NSMutableDictionary *s, NSMutableArray<NSString *> *notes) {
  id v = s[@"version"];
  int ver = [v isKindOfClass:NSNumber.class] ? [v intValue] : 0;
  NSString *exe = s[@"exe"];
  if (!s[@"game"] && [exe isKindOfClass:NSString.class] && exe.length) {
    NSString *full = exe.stringByExpandingTildeInPath, *dir = full.stringByDeletingLastPathComponent;
    if (![full.lastPathComponent isEqualToString:kGameExeName]) s[@"game"] = exe;
    else s[@"game"] = [dir isEqualToString:xlDefaultGameDir()] ? @"" : dir;
  }
  if (ver < 3 && [s[@"cache_dir"] isEqual:xlDefaultCacheDir()]) s[@"cache_dir"] = @"";
  NSString *pack = s[@"shader_pack"];
  if ([pack isKindOfClass:NSString.class] && pack.length) {
    if ([pack isEqualToString:@"none"]) {
      [notes addObject:@"settings: 'no shader pack' removed; the pack is matched to the shader cache again"];
    } else {
      NSArray *old = [s[@"pack_search_dirs"] isKindOfClass:NSArray.class] ? s[@"pack_search_dirs"] : @[];
      if (![old containsObject:pack]) s[@"pack_search_dirs"] = [@[pack] arrayByAddingObjectsFromArray:old];
      [notes addObject:[NSString stringWithFormat:@"settings: shader pack %@ is now one of the folders searched for the pack "
                                                  @"that matches the shader cache", pack]];
    }
  }
  NSDictionary *gone = @{@"exe": s[@"exe"] ?: @"", @"shader_pack": s[@"shader_pack"] ?: @"", @"hw_rt": @"only", @"fg_guard": @"off",
                         @"debug_title": @NO, @"clean_env": @YES, @"extra_env": @{}};
  for (NSString *k in [gone.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
    id val = s[k];
    if (!val) continue;
    BOOL old_default = [val isEqual:gone[k]] || (ver == 1 && [k isEqualToString:@"hw_rt"]) ||
                       ([k isEqualToString:@"fg_guard"] && [val isEqual:@"raw"]);
    if (!old_default) {
      NSString *text = [val isKindOfClass:NSDictionary.class] ? [[val allKeys] componentsJoinedByString:@" "] : [val description];
      [notes addObject:[NSString stringWithFormat:@"settings: '%@' (%@) is no longer a saved setting and was removed", k, text]];
    }
    [s removeObjectForKey:k];
  }
}

NSMutableDictionary *xlNormalize(NSDictionary *raw, NSMutableArray<NSString *> *notes) {
  NSMutableDictionary *s = [NSMutableDictionary dictionaryWithDictionary:raw ?: @{}];
  xlMigrate(s, notes);
  unsigned n = 0;
  const XlSetting *t = xlSettings(&n);
  for (unsigned i = 0; i < n; i++) {
    NSString *key = t[i].key;
    id v = s[key];
    if (v && !xlValid(&t[i], v))
      [notes addObject:[NSString stringWithFormat:@"%@: '%@' is not valid (%@); using '%@'", key, v,
                                                  t[i].allowed ?: t[i].kind == XL_KIND_BOOL ? @"true|false" : @"a path", t[i].def]];
    s[key] = xlValue(s, key);
  }
  for (NSString *k in [s.allKeys sortedArrayUsingSelector:@selector(compare:)])
    if (!xlSettingFor(k) && ![@[@"version", @"pack_search_dirs"] containsObject:k])
      [notes addObject:[NSString stringWithFormat:@"settings: unknown key '%@' has no effect", k]];
  s[@"version"] = @(XL_SETTINGS_VERSION);
  return s;
}

NSString *xlSettingsPath(NSString *override) {
  return override.length ? xlAbsolute(override) : xlRepoPath(@"data/config/settings.json");
}

NSMutableDictionary *xlLoad(NSString *path, NSMutableArray<NSString *> *notes) {
  NSDictionary *raw = nil;
  NSData *data = [NSData dataWithContentsOfFile:path];
  if (data) {
    NSError *err = nil;
    id obj = [NSJSONSerialization JSONObjectWithData:data options:NSJSONReadingMutableContainers error:&err];
    if ([obj isKindOfClass:NSDictionary.class]) raw = obj;
    else [notes addObject:[NSString stringWithFormat:@"%@ is not a JSON object (%@); using defaults", path,
                                                     err.localizedDescription ?: @"wrong type"]];
  }
  return xlNormalize(raw, notes);
}

// Copies a file this version would not write itself (another version, or unreadable) to <name>.v2.json /
// <name>.unreadable.json, never over a different earlier copy.
static BOOL xlBackup(NSData *old, NSDictionary *oldObj, NSString *path, NSString **error) {
  id v = oldObj[@"version"];
  NSString *tag = !oldObj ? @"unreadable" : [NSString stringWithFormat:@"v%d", [v isKindOfClass:NSNumber.class] ? [v intValue] : 0];
  NSString *stem = path.stringByDeletingPathExtension;
  for (int i = 1; i < 1000; i++) {
    NSString *to = [NSString stringWithFormat:@"%@.%@%@.json", stem, tag, i == 1 ? @"" : [NSString stringWithFormat:@"-%d", i]];
    NSData *have = [NSData dataWithContentsOfFile:to];
    if ([have isEqualToData:old]) return YES;
    if (have || [NSFileManager.defaultManager fileExistsAtPath:to]) continue;
    NSError *err = nil;
    if ([old writeToFile:to options:NSDataWritingAtomic error:&err]) return YES;
    if (error) *error = [NSString stringWithFormat:@"could not keep a copy of the old settings: %@", err.localizedDescription];
    return NO;
  }
  if (error) *error = @"could not keep a copy of the old settings: too many copies";
  return NO;
}

BOOL xlSave(NSDictionary *s, NSString *path, NSString **error) {
  NSError *err = nil;
  if (![NSFileManager.defaultManager createDirectoryAtPath:path.stringByDeletingLastPathComponent
                               withIntermediateDirectories:YES attributes:nil error:&err]) {
    if (error) *error = err.localizedDescription;
    return NO;
  }
  NSMutableDictionary *out = [NSMutableDictionary dictionaryWithDictionary:s];
  [out removeObjectForKey:@"shader_pack"];   // never a saved setting
  if ([NSFileManager.defaultManager fileExistsAtPath:path]) {
    NSData *old = [NSData dataWithContentsOfFile:path options:0 error:&err];
    if (!old) {
      if (error) *error = err.localizedDescription;
      return NO;
    }
    id obj = [NSJSONSerialization JSONObjectWithData:old options:0 error:nil];
    if (![obj isKindOfClass:NSDictionary.class]) obj = nil;
    if ([obj isEqual:out]) return YES;
    if (old.length && ![obj[@"version"] isEqual:@(XL_SETTINGS_VERSION)] && !xlBackup(old, obj, path, error)) return NO;
  }
  NSData *data = [NSJSONSerialization dataWithJSONObject:out
                                                 options:NSJSONWritingPrettyPrinted | NSJSONWritingSortedKeys | NSJSONWritingWithoutEscapingSlashes
                                                   error:&err];
  if (!data || ![data writeToFile:path options:NSDataWritingAtomic error:&err]) {
    if (error) *error = err.localizedDescription ?: @"JSON encoding failed";
    return NO;
  }
  return YES;
}

// ---------------------------------------------------------------------------------------------------------------
// Derived values
// ---------------------------------------------------------------------------------------------------------------

uint32_t xlResWidth(NSString *res) {
  XnScaleConfig c = xnScaleDefault();
  return xnScaleParseDisplayRes(&c, res.UTF8String) ? c.display_w : 1920u;
}

uint32_t xlResHeight(NSString *res) {
  XnScaleConfig c = xnScaleDefault();
  return xnScaleParseDisplayRes(&c, res.UTF8String) ? c.display_h : 1080u;
}

// The runtime's own preset factor and 16-px rounding, so "Balanced · 624p" is what the game renders.
uint32_t xlRenderHeight(NSString *res, NSString *scale) {
  uint32_t h = xlResHeight(res);
  if ([scale isEqualToString:@"native"]) return h;
  XnScaleConfig c = xnScaleDefault();
  if (!xnScaleParsePreset(&c, scale.UTF8String) || !c.render_scale_set) return h;
  return xnScaleRoundDim(h, c.render_scale, XN_SCALE_ALIGN);
}

NSString *xlEffectiveUpscaler(NSDictionary *s) {
  NSString *up = xlEnum(s, @"upscaler");
  return up;   // FSR 4 also runs in Series S mode: the title picks FSR there by itself (rt_scale_configure)
}

NSString *xlCacheDir(NSDictionary *s) {
  NSString *p = xlString(s, @"cache_dir");
  return p.length ? p.stringByExpandingTildeInPath : xlDefaultCacheDir();
}

NSString *xlGameExe(NSDictionary *s, NSString **error) {
  NSString *p = xlString(s, @"game");
  p = p.length ? p.stringByExpandingTildeInPath : xlDefaultGameDir();
  NSFileManager *fm = NSFileManager.defaultManager;
  BOOL isDir = NO;
  NSString *why = nil;
  if (![fm fileExistsAtPath:p isDirectory:&isDir]) {
    why = [NSString stringWithFormat:@"The game folder was not found: %@", p];
  } else if (!isDir) {
    if ([fm isReadableFileAtPath:p]) return p;
    why = [NSString stringWithFormat:@"The game file cannot be read: %@", p];
  } else {
    NSString *std = [p stringByAppendingPathComponent:kGameExeName];
    if ([fm isReadableFileAtPath:std]) return std;
    NSMutableArray<NSString *> *exes = [NSMutableArray array];
    for (NSString *f in [fm contentsOfDirectoryAtPath:p error:nil])
      if ([f.pathExtension.lowercaseString isEqualToString:@"exe"] && ![f hasPrefix:@"."]) [exes addObject:f];
    if (exes.count == 1) return [p stringByAppendingPathComponent:exes[0]];
    why = exes.count ? [NSString stringWithFormat:@"This folder has several .exe files, so choose the game's .exe itself: %@", p]
                     : [NSString stringWithFormat:@"There is no game .exe in this folder: %@", p];
  }
  if (error) *error = why;
  return nil;
}

static BOOL xlNonEmptyFile(NSString *path) {
  NSDictionary *a = [NSFileManager.defaultManager attributesOfItemAtPath:path error:nil];
  return a && [a[NSFileType] isEqualToString:NSFileTypeRegular] && [a[NSFileSize] unsignedLongLongValue] > 0 &&
         [NSFileManager.defaultManager isReadableFileAtPath:path];
}

// "none" without a pack, the 64-hex SHA-256 of <dir>/pack.json, nil when it is unreadable.
NSString *xlPackSha(NSString *dir) {
  if (!dir.length) return @"none";
  NSData *d = [NSData dataWithContentsOfFile:[dir stringByAppendingPathComponent:@(xnPackFile(dir.fileSystemRepresentation))]];
  if (!d.length || d.length > (64u << 20)) return nil;
  uint8_t sha[CC_SHA256_DIGEST_LENGTH];
  CC_SHA256(d.bytes, (CC_LONG)d.length, sha);
  NSMutableString *h = [NSMutableString stringWithCapacity:64];
  for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++) [h appendFormat:@"%02x", sha[i]];
  return h;
}

static NSDictionary *xlStamp(NSString *cacheDir) {
  NSData *d = [NSData dataWithContentsOfFile:[cacheDir stringByAppendingPathComponent:@"precompile_stamp.json"]];
  id j = d ? [NSJSONSerialization JSONObjectWithData:d options:0 error:nil] : nil;
  return [j isKindOfClass:NSDictionary.class] ? j : nil;
}

// With a shader pack the game runs from <cache>-fixed, or <cache>-number for a pack that goes by object numbers, once that exists (rt_fixed_cache_dir
// in xnative_run.m), so its stamp counts. packDir nil: the pack is still to be found, the newer cache comes first.
NSString *xlCacheInUse(NSString *cacheDir, NSString *packDir) {
  NSString *on = NSProcessInfo.processInfo.environment[@"XNATIVE_FIXED_SHADERS"], *old = cacheDir.stringByStandardizingPath;
  if ([on isEqualToString:@"0"] || !old.length || [old hasSuffix:@"-fixed"] || [old hasSuffix:@"-number"] || [old hasSuffix:@"-own"]) return cacheDir;
  for (NSString *end in !packDir.length ? @[@"-own", @"-number", @"-fixed"] : !xnPackByNumber(packDir.fileSystemRepresentation) ? @[@"-fixed"] : @[@"-number", @"-fixed"])
    if ([NSFileManager.defaultManager fileExistsAtPath:[old stringByAppendingString:end]]) return [old stringByAppendingString:end];
  return cacheDir;
}
static NSDictionary *xlPackStamp(NSString *cacheDir, NSString *packDir) { return xlStamp(xlCacheInUse(cacheDir, packDir)); }
NSString *xlPackList(NSString *packDir) {
  NSString *f = packDir.length ? [packDir stringByAppendingPathComponent:@(xnPackFile(packDir.fileSystemRepresentation))] : nil;
  return f && xlNonEmptyFile(f) ? f : nil;
}

// Search roots for Auto: settings "pack_search_dirs" first, then the repo-local pack folders.
// Roots that do not exist are simply skipped.
NSArray<NSString *> *xlPackRoots(NSDictionary *s, NSString *runPath) {
  NSMutableArray<NSString *> *r = [NSMutableArray array];
  id extra = s[@"pack_search_dirs"];
  if ([extra isKindOfClass:NSArray.class])
    for (id p in extra)
      if ([p isKindOfClass:NSString.class] && [p length]) [r addObject:[p stringByExpandingTildeInPath]];
  if (runPath.length) {
    NSString *repo = runPath.stringByDeletingLastPathComponent.stringByDeletingLastPathComponent;
    [r addObject:[repo stringByAppendingPathComponent:@"data/shader-packs"]];
    [r addObject:[repo stringByAppendingPathComponent:@"shader-packs"]];
  } else {
    [r addObject:xlRepoPath(@"data/shader-packs")];
  }
  return r;
}

// Every directory holding a non-empty pack.json: each root itself, or its immediate subdirectories. Newest first.
NSArray<NSString *> *xlPackCandidates(NSArray<NSString *> *roots) {
  NSFileManager *fm = NSFileManager.defaultManager;
  NSMutableArray<NSString *> *dirs = [NSMutableArray array];
  NSMutableDictionary<NSString *, NSDate *> *mtime = [NSMutableDictionary dictionary];
  void (^consider)(NSString *) = ^(NSString *dir) {
    NSString *pj = [dir stringByAppendingPathComponent:@(xnPackFile(dir.fileSystemRepresentation))];
    if (mtime[dir] || !xlNonEmptyFile(pj)) return;
    mtime[dir] = [fm attributesOfItemAtPath:pj error:nil][NSFileModificationDate] ?: NSDate.distantPast;
    [dirs addObject:dir];
  };
  for (NSString *root in roots) {
    BOOL isDir = NO;
    if (![fm fileExistsAtPath:root isDirectory:&isDir] || !isDir) continue;
    consider(root);
    for (NSString *name in [fm contentsOfDirectoryAtPath:root error:nil] ?: @[]) {
      if ([name hasPrefix:@"."]) continue;
      NSString *sub = [root stringByAppendingPathComponent:name];
      if ([fm fileExistsAtPath:sub isDirectory:&isDir] && isDir) consider(sub);
    }
  }
  [dirs sortUsingComparator:^NSComparisonResult(NSString *a, NSString *b) {
    NSComparisonResult r = [mtime[b] compare:mtime[a]];
    return r != NSOrderedSame ? r : [b compare:a];
  }];
  return dirs;
}

XlPack xlResolvePack(NSDictionary *s, NSString *cacheDir, NSArray<NSString *> *roots) {
  NSString *p = xlString(s, @"shader_pack");
  if ([p isEqualToString:@"none"]) return (XlPack){nil, XL_PACK_NONE};
  if (p.length) return (XlPack){p.stringByExpandingTildeInPath, XL_PACK_MANUAL};
  NSArray<NSString *> *cands = xlPackCandidates(roots);
  if (!cands.count) return (XlPack){nil, XL_PACK_AUTO_MISSING};
  id want = xlPackStamp(cacheDir, nil)[@"pack_sha256"];
  if ([want isKindOfClass:NSString.class] && ![want isEqualToString:@"none"])
    for (NSString *dir in cands)
      if ([xlPackSha(dir) isEqualToString:want]) return (XlPack){dir, XL_PACK_AUTO_STAMP};
  return (XlPack){cands.firstObject, XL_PACK_AUTO_NEWEST};
}

static NSString *xlPackSourceText(XlPack pk) {
  switch (pk.source) {
    case XL_PACK_NONE: return @"none";
    case XL_PACK_MANUAL: return @"chosen";
    case XL_PACK_AUTO_STAMP: return @"auto: the pack the shader cache was built for";
    case XL_PACK_AUTO_NEWEST: return @"auto: newest pack found";
    default: return @"auto: no pack found";
  }
}

// The launcher checks the pack and compiler IDs, and the runtime also checks the stage cache and flags.

XlCacheState xlCacheState(NSString *dir, NSString *packDir) {
  if (!xlNonEmptyFile([dir stringByAppendingPathComponent:@"worklist_prewarm.xnw"]) &&
      !xlNonEmptyFile([dir stringByAppendingPathComponent:@"worklist.xnw"]))
    return XL_CACHE_NO_WORKLIST;
  NSDictionary *j = xlPackStamp(dir, packDir);
  if (!j) return XL_CACHE_NO_STAMP;
  id v = j[@"version"], g = j[@"gpuc_build_id"], m = j[@"msc_build_id"];
  if (![v isKindOfClass:NSNumber.class] || [v intValue] != 1 || ![g isKindOfClass:NSString.class] ||
      ![m isKindOfClass:NSString.class])
    return XL_CACHE_NO_STAMP;
  if (![g isEqualToString:@XN_GPUC_BUILD_ID] || ![m isEqualToString:@XN_MSC_BUILD_ID]) return XL_CACHE_STALE;
  // A stamp for a prewarm or combined list does not cover a separate worklist.xnw.
  id wp = j[@"worklist_path"];
  NSString *wb = [wp isKindOfClass:NSString.class] ? [wp lastPathComponent] : @"";
  if (xlNonEmptyFile([dir stringByAppendingPathComponent:@"worklist.xnw"]) &&
      ([wb isEqualToString:@"worklist_prewarm.xnw"] || [wb isEqualToString:@"worklist_combined.xnw"]))
    return XL_CACHE_NO_STAMP;
  id ps = j[@"pack_sha256"], sc = j[@"stock_covered"];
  NSString *prevPack = [ps isKindOfClass:NSString.class] ? ps : @"none";
  BOOL stock = [sc isKindOfClass:NSNumber.class] ? [sc boolValue] : [prevPack isEqualToString:@"none"];
  NSString *cur = xlPackSha(packDir);
  if (!cur) return XL_CACHE_PACK_STALE;
  if ([cur isEqualToString:@"none"]) return stock ? XL_CACHE_FRESH : XL_CACHE_PACK_STALE;
  return [cur isEqualToString:prevPack] ? XL_CACHE_FRESH : XL_CACHE_PACK_STALE;
}

static NSString *xlCacheText(XlCacheState st) {
  switch (st) {
    case XL_CACHE_FRESH: return @"Shader cache up to date";
    case XL_CACHE_STALE: return @"Shader compiler updated \u2014 will precompile before launch";
    case XL_CACHE_NO_STAMP: return @"Shader cache needs precompile \u2014 will run before launch";
    case XL_CACHE_PACK_STALE: return @"Shader pack changed \u2014 will precompile its shaders before launch";
    default: return @"First run \u2014 shaders will be cached as you play";
  }
}

NSString *xlRunPath(void) {
  NSString *self_ = NSBundle.mainBundle.executablePath ?: NSProcessInfo.processInfo.arguments.firstObject;
  return [self_.stringByResolvingSymlinksInPath.stringByDeletingLastPathComponent stringByAppendingPathComponent:@"xnative_run"];
}

// ---------------------------------------------------------------------------------------------------------------
// Launch
// ---------------------------------------------------------------------------------------------------------------

// Production flags every run passes (xnative_run defaults them off).
static NSArray<NSString *> *kProdCliFlags(void) { return @[@"--detach-residency", @"--async-pso", @"--live-pso-budget"]; }

// The runtime flags a caller may add after "--". xnative_run takes an unknown word before the executable as the
// executable, so nothing unlisted is forwarded. test_launch checks this table against the runtime's own parser.
typedef struct { const char *flag; int arity; XlFlagClass cls; const char *owner; } XlFlag;
static const XlFlag kFlags[] = {
  // Owned by a setting: use --set, so the printed settings are always the ones in effect.
  {"--perf-mode", 1, XL_FLAG_OWNED, "render_scale"}, {"--render-scale", 1, XL_FLAG_OWNED, "render_scale"},
  {"--display-res", 1, XL_FLAG_OWNED, "display_res"}, {"--fsr4", 0, XL_FLAG_OWNED, "upscaler"},
  {"--metalfx-present", 0, XL_FLAG_OWNED, "upscaler"}, {"--no-metalfx-present", 0, XL_FLAG_OWNED, "upscaler"},
  {"--metalfx-spatial", 0, XL_FLAG_OWNED, "upscaler"}, {"--no-metalfx-spatial", 0, XL_FLAG_OWNED, "upscaler"},
  {"--frame-gen", 0, XL_FLAG_OWNED, "frame_gen"}, {"--no-frame-gen", 0, XL_FLAG_OWNED, "frame_gen"},
  {"--frame-interp", 0, XL_FLAG_OWNED, "frame_gen"}, {"--no-frame-interp", 0, XL_FLAG_OWNED, "frame_gen"},
  {"--save-dir", 1, XL_FLAG_OWNED, "save_dir"}, {"--cache", 1, XL_FLAG_OWNED, "cache_dir"},
  {"--shader-pack", 1, XL_FLAG_OWNED, "shader_pack"}, {"--audio", 0, XL_FLAG_OWNED, "audio"},
  {"--no-audio", 0, XL_FLAG_OWNED, "audio"}, {"--hud", 1, XL_FLAG_OWNED, "hud"},
  {"--kid-mode", 0, XL_FLAG_OWNED, "kid_mode"}, {"--kid-audio", 1, XL_FLAG_OWNED, "kid_audio"},
  // Input tape, output files, save drive, run control.
  {"--record-input", 1, XL_FLAG_INPUT, 0}, {"--replay-input", 1, XL_FLAG_INPUT, 0}, {"--keys", 1, XL_FLAG_INPUT, 0},
  {"--counters-file", 1, XL_FLAG_OUTPUT, 0}, {"--frames-tsv", 1, XL_FLAG_OUTPUT, 0}, {"--thumbs", 1, XL_FLAG_OUTPUT, 0},
  {"--events-dir", 1, XL_FLAG_OUTPUT, 0}, {"--dump-frames", 1, XL_FLAG_OUTPUT, 0}, {"--dump-frames-at", 1, XL_FLAG_OUTPUT, 0},
  {"--dump-pso-worklist", 1, XL_FLAG_OUTPUT, 0}, {"--capture", 1, XL_FLAG_OUTPUT, 0},
  {"--capture-frame", 1, XL_FLAG_OUTPUT, 0}, {"--capture-dir", 1, XL_FLAG_OUTPUT, 0}, {"--kid-capture", 1, XL_FLAG_OUTPUT, 0},
  {"--temp", 1, XL_FLAG_SAVE, 0},
  {"--stop-frame", 1, XL_FLAG_RUN, 0}, {"--stop-after-load", 0, XL_FLAG_RUN, 0}, {"--jobs", 1, XL_FLAG_RUN, 0},
  {"--auto-precompile", 0, XL_FLAG_RUN, 0}, {"--no-auto-precompile", 0, XL_FLAG_RUN, 0},
  {"--precompile-worklist", 1, XL_FLAG_RUN, 0}, {"--prewarm-pso", 1, XL_FLAG_RUN, 0}, {"--root", 1, XL_FLAG_RUN, 0},
  {"--window", 0, XL_FLAG_RUN, 0}, {"--headless", 0, XL_FLAG_RUN, 0}, {"--quiet", 0, XL_FLAG_RUN, 0},
  {"--trace-all", 0, XL_FLAG_RUN, 0}, {"--audit", 0, XL_FLAG_RUN, 0}, {"--debug-title", 0, XL_FLAG_RUN, 0},
  // These change how the game renders or runs, so the report marks them as the thing under test.
  {"--no-pace", 0, XL_FLAG_TEST, 0}, {"--hw-rt", 1, XL_FLAG_TEST, 0},
  {"--fsr4-mode", 1, XL_FLAG_TEST, 0},
  {"--fsr4-root", 1, XL_FLAG_TEST, 0}, {"--async-pso", 0, XL_FLAG_TEST, 0}, {"--sync-pso", 0, XL_FLAG_TEST, 0},
  {"--live-pso-budget", 0, XL_FLAG_TEST, 0}, {"--no-live-pso-budget", 0, XL_FLAG_TEST, 0},
  {"--detach-residency", 0, XL_FLAG_TEST, 0}, {"--no-detach-residency", 0, XL_FLAG_TEST, 0},
  {"--tso-none", 0, XL_FLAG_TEST, 0}, {"--kid-find-text", 0, XL_FLAG_TEST, 0},
  // Not a play session: the runtime rejects them together with --async-pso.
  {"--precompile", 1, XL_FLAG_REFUSED, 0}, {"--self-test-thumb", 1, XL_FLAG_REFUSED, 0},
};

XlFlagClass xlFlagClass(NSString *flag, int *arity, NSString **owner) {
  for (size_t i = 0; i < sizeof kFlags / sizeof kFlags[0]; i++) {
    if (strcmp(kFlags[i].flag, flag.UTF8String)) continue;
    if (arity) *arity = kFlags[i].arity;
    if (owner) *owner = kFlags[i].owner ? @(kFlags[i].owner) : nil;
    return kFlags[i].cls;
  }
  return XL_FLAG_UNKNOWN;
}

BOOL xlKnownEnvName(NSString *name) {
  for (size_t i = 0; i < sizeof kXnEnvNames / sizeof kXnEnvNames[0]; i++)
    if (!strcmp(kXnEnvNames[i], name.UTF8String)) return YES;
  return NO;
}

// Variables that --env must not set, with what to use instead: the arguments this launcher always passes win over them
// in xnative_run, so the run would silently ignore the request.
NSString *xlEnvOwner(NSString *name) {
  return @{
    @"XNATIVE_CONSOLE_MODE": @"--set console=...", @"XNATIVE_KID_MODE": @"--set kid_mode=...",
    @"XNATIVE_KID_AUDIO": @"--set kid_audio=...", @"XNATIVE_HDR": @"--set hdr=...", @"XNATIVE_HUD": @"--set hud=...",
    @"XNATIVE_CACHE_DIR": @"--set cache_dir=...", @"XNATIVE_PERF_MODE": @"--set render_scale=...",
    @"XNATIVE_RENDER_SCALE": @"--set render_scale=...", @"XNATIVE_DISPLAY_RES": @"--set display_res=...",
    @"XNATIVE_METALFX_PRESENT": @"--set upscaler=...", @"XNATIVE_METALFX_SPATIAL": @"--set upscaler=...",
    @"XNATIVE_HW_RT": @"-- --hw-rt ...", @"XNATIVE_LIVE_PSO_BUDGET": @"-- --no-live-pso-budget",
    @"XNATIVE_AUTO_PRECOMPILE": @"-- --auto-precompile / --no-auto-precompile",
    @"XNATIVE_ROOT": @"XNATIVE_ROOT in the shell, which the launcher follows too",
  }[name];
}

// Order matters: --perf-mode / --render-scale resets the whole scale config, so it comes before --display-res; extra
// flags come late so they win over the production flags; the executable is last.
static XlLaunch xlBuild(NSDictionary *s, NSString *exe, NSArray<NSString *> *extra, NSDictionary<NSString *, NSString *> *addEnv,
                        BOOL headless, NSString *runPath, NSDictionary<NSString *, NSString *> *inherited, NSArray<NSString *> *packRoots) {
  NSMutableArray<NSString *> *a = [NSMutableArray arrayWithObject:runPath];
  NSMutableArray<NSString *> *notes = [NSMutableArray array];
  NSString *scale = xlEnum(s, @"render_scale"), *res = xlEnum(s, @"display_res"), *up = xlEffectiveUpscaler(s);
  if (![up isEqualToString:xlEnum(s, @"upscaler")]) [notes addObject:@"FSR 4 needs Series X: using MetalFX"];

  if ([scale isEqualToString:@"native"]) [a addObjectsFromArray:@[@"--render-scale", @"native"]];
  else [a addObjectsFromArray:@[@"--perf-mode", scale]];
  [a addObjectsFromArray:@[@"--display-res", [NSString stringWithFormat:@"%ux%u", xlResWidth(res), xlResHeight(res)]]];
  if ([up isEqualToString:@"fsr4"]) [a addObject:@"--fsr4"];
  else if ([up isEqualToString:@"metalfx"]) [a addObject:@"--metalfx-present"];
  else if ([up isEqualToString:@"spatial"]) [a addObject:@"--metalfx-spatial"];
  else [a addObjectsFromArray:@[@"--no-metalfx-present", @"--no-metalfx-spatial"]];
  [a addObject:xlBool(s, @"frame_gen") ? @"--frame-gen" : @"--no-frame-gen"];

  NSString *save = xlString(s, @"save_dir");
  if (save.length) [a addObjectsFromArray:@[@"--save-dir", save.stringByExpandingTildeInPath]];
  NSString *cacheDir = xlCacheDir(s);
  [a addObjectsFromArray:@[@"--cache", cacheDir]];
  // Hardware ray tracing skips the guest BVH builder. The shaders that read it are replaced by our own text (xn_rt_shaders.h), or by the pack's.
  XlPack pack = xlResolvePack(s, cacheDir, packRoots);
  if (pack.path) [a addObjectsFromArray:@[@"--shader-pack", pack.path]];
  else [notes addObject:pack.source == XL_PACK_NONE ? @"no shader pack: every shader is our own translation"
                                                    : @"no shader pack was found: every shader is our own translation"];
  [a addObjectsFromArray:@[@"--hw-rt", @"only"]];
  [a addObjectsFromArray:kProdCliFlags()];
  [a addObject:xlBool(s, @"audio") ? @"--audio" : @"--no-audio"];
  [a addObjectsFromArray:@[@"--hud", xlEnum(s, @"hud")]];
  BOOL kid = xlBool(s, @"kid_mode");
  if (kid) [a addObjectsFromArray:@[@"--kid-mode", @"--kid-audio", xlEnum(s, @"kid_audio")]];
  [a addObject:headless ? @"--headless" : @"--window"];
  [a addObjectsFromArray:extra ?: @[]];
  [a addObject:exe];

  NSMutableDictionary *env = [NSMutableDictionary dictionaryWithDictionary:addEnv ?: @{}];
  env[@"XNATIVE_CONSOLE_MODE"] = xlEnum(s, @"console");
  // The default folders above were resolved with it (xn_repo_paths.h), so the game has to see the same value.
  if (inherited[@"XNATIVE_ROOT"]) env[@"XNATIVE_ROOT"] = inherited[@"XNATIVE_ROOT"];
  if (kid) env[@"XNATIVE_KID_MODE"] = @"1";
  if (xlBool(s, @"hdr")) env[@"XNATIVE_HDR"] = @"1";

  NSMutableArray<NSString *> *unset = [NSMutableArray array];
  for (NSString *k in [inherited.allKeys sortedArrayUsingSelector:@selector(compare:)])
    if ([k hasPrefix:@"XNATIVE_"] && !env[k]) [unset addObject:k];
  if (unset.count)
    [notes addObject:[NSString stringWithFormat:@"ignored from the shell: %@", [unset componentsJoinedByString:@" "]]];
  return (XlLaunch){a, env, unset, notes, pack};
}

// What bench changes against play: this is the complete list (plus headless and its own save drive, see xlPlan).
// Everything else is the same code and the same values. The input tape, the output files and the save folder come from
// the command line and are listed with it.
static NSDictionary *xlBenchValues(void) { return @{@"audio": @NO, @"frame_gen": @NO, @"hdr": @NO}; }
static NSDictionary<NSString *, NSString *> *xlBenchEnv(void) { return @{@"XNATIVE_STREAM_GOVERNOR": @"0"}; }

XlPlan xlPlan(XlRequest rq, NSString *runPath, NSDictionary<NSString *, NSString *> *inherited, NSArray<NSString *> *packRoots) {
  XlPlan p = {0};
  NSMutableArray<NSString *> *errors = [NSMutableArray array], *changes = [NSMutableArray array], *requested = [NSMutableArray array];
  NSMutableDictionary *s = xlNormalize(rq.base, nil), *origin = [NSMutableDictionary dictionary];
  NSDictionary *def = xlDefaults();
  unsigned n = 0;
  const XlSetting *t = xlSettings(&n);
  for (unsigned i = 0; i < n; i++) origin[t[i].key] = [s[t[i].key] isEqual:def[t[i].key]] ? @"default" : @"file";

  BOOL bench = rq.profile == XL_PROFILE_BENCH;
  if (bench)
    for (NSString *k in [xlBenchValues().allKeys sortedArrayUsingSelector:@selector(compare:)]) {
      NSString *was = xlValueText(s, k);
      s[k] = xlBenchValues()[k];
      origin[k] = @"bench";
      [changes addObject:[NSString stringWithFormat:@"%@=%@ (play: %@)", k, xlValueText(s, k), was]];
    }

  const XlVersionFile *v = &rq.version;
  if (v->error) [errors addObject:v->error];
  if (rq.error) [errors addObject:rq.error];
  if (v->path && !v->error) {
    [requested addObject:[NSString stringWithFormat:@"%@: %@", v->version, v->path]];
    s[@"cache_dir"] = v->cache;
    s[@"shader_pack"] = v->pack ?: @"none";
    origin[@"cache_dir"] = origin[@"shader_pack"] = @"version file";
  }

  NSMutableSet *seen = [NSMutableSet set];
  for (NSArray<NSString *> *kv in rq.sets) {
    NSString *err = nil;
    if ([seen containsObject:kv[0]]) [errors addObject:[NSString stringWithFormat:@"--set %@ was given twice", kv[0]]];
    else if (!xlSetText(s, kv[0], kv[1], &err)) [errors addObject:err];
    else {
      origin[kv[0]] = @"--set";
      [requested addObject:[NSString stringWithFormat:@"setting: %@=%@", kv[0], xlValueText(s, kv[0])]];
    }
    [seen addObject:kv[0]];
  }

  // The player's shaders are built into the version's cache: a benchmark that wrote there too would change what is played with.
  if (bench && v->path && !v->error && ![seen containsObject:@"cache_dir"])
    [errors addObject:@"a benchmark needs a shader cache of its own: pass --set cache_dir=... beside the version file"];

  NSMutableDictionary *env = [NSMutableDictionary dictionary];
  for (NSArray<NSString *> *kv in rq.env) {
    NSString *owner = xlEnvOwner(kv[0]);
    if (owner) [errors addObject:[NSString stringWithFormat:@"%@ would be overridden: use %@", kv[0], owner]];
    else if (!xlKnownEnvName(kv[0])) [errors addObject:[NSString stringWithFormat:@"unknown or retired variable '%@'", kv[0]]];
    else if (env[kv[0]]) [errors addObject:[NSString stringWithFormat:@"--env %@ was given twice", kv[0]]];
    else {
      env[kv[0]] = kv[1];
      [requested addObject:[NSString stringWithFormat:@"variable: %@=%@", kv[0], kv[1]]];
    }
  }
  for (NSArray<NSString *> *kv in v->env) {
    if (env[kv[0]]) {
      if (![env[kv[0]] isEqual:kv[1]]) [requested addObject:[NSString stringWithFormat:@"in place of the version file's %@=%@", kv[0], kv[1]]];
      continue;
    }
    env[kv[0]] = kv[1];
    [requested addObject:[NSString stringWithFormat:@"variable: %@=%@", kv[0], kv[1]]];
  }
  for (NSString *c in v->changed) [requested addObject:[@"changed for this start: " stringByAppendingString:c]];
  if (rq.strictEnv)
    for (NSString *k in [inherited.allKeys sortedArrayUsingSelector:@selector(compare:)])
      if ([k hasPrefix:@"XNATIVE_"] && ![k isEqualToString:@"XNATIVE_ROOT"])
        [errors addObject:[NSString stringWithFormat:@"%@ is set in the shell: unset it, or pass --env %@=...", k, k]];

  if (bench)
    for (NSString *k in xlBenchEnv()) {
      if (env[k]) continue;   // --env decides, and is listed as asked for
      env[k] = xlBenchEnv()[k];
      [changes addObject:[NSString stringWithFormat:@"%@=%@ (play: not set)", k, env[k]]];
    }

  NSMutableArray<NSString *> *extra = [NSMutableArray array];
  BOOL headless = bench, modeAsked = NO, precompileAsked = NO;
  NSString *temp = nil;
  NSArray<NSString *> *flags = [v->flags ?: @[] arrayByAddingObjectsFromArray:rq.extra ?: @[]];
  for (NSUInteger i = 0; i < flags.count; i++) {
    NSString *f = flags[i], *owner = nil;
    int arity = 0;
    XlFlagClass c = xlFlagClass(f, &arity, &owner);
    if (c == XL_FLAG_UNKNOWN || c == XL_FLAG_REFUSED) {
      [errors addObject:[NSString stringWithFormat:c == XL_FLAG_UNKNOWN ? @"unknown runtime flag '%@'"
                                                                        : @"%@ is not a play session: run xnative_run directly", f]];
      break;   // its arguments cannot be told apart from flags
    }
    if (arity && (i + 1 >= flags.count || !flags[i + 1].length || [flags[i + 1] hasPrefix:@"--"])) {
      [errors addObject:[NSString stringWithFormat:@"%@ needs a value", f]];
      continue;
    }
    NSString *value = arity ? flags[i + 1] : nil;
    if ([f isEqualToString:@"--temp"]) {   // the game takes the last one and plays in it, the lock is taken for the first: only one, and the same text for both
      if (temp) [errors addObject:@"--temp was given twice"];
      value = temp = xlSlotDrive(xlRoot(), value);
    }
    NSString *text = arity ? [NSString stringWithFormat:@"%@ %@", f, value] : f;
    if (c == XL_FLAG_OWNED) {
      [errors addObject:[NSString stringWithFormat:@"%@ is decided by a setting: use --set %@=...", f, owner]];
    } else {
      static NSString *const kind[] = {[XL_FLAG_INPUT] = @"input tape", [XL_FLAG_OUTPUT] = @"output file", [XL_FLAG_SAVE] = @"save drive",
                                       [XL_FLAG_RUN] = @"run control", [XL_FLAG_TEST] = @"under test"};
      [requested addObject:[NSString stringWithFormat:@"%@: %@", kind[c], text]];
      if ([f isEqualToString:@"--headless"] || [f isEqualToString:@"--window"]) {
        headless = [f isEqualToString:@"--headless"];
        modeAsked = YES;
        continue;   // xlBuild passes exactly one of the two
      }
      precompileAsked |= [f hasSuffix:@"auto-precompile"];
      [extra addObject:f];
      if (arity) [extra addObject:value];
    }
    i += (NSUInteger)arity;
  }
  if (bench && !modeAsked) [changes addObject:@"--headless (play: --window)"];
  if (bench && !precompileAsked) {
    [extra addObject:@"--no-auto-precompile"];
    [changes addObject:@"--no-auto-precompile (play: shaders are compiled before the game starts when needed)"];
  }
  // The game writes saves to its T: drive. A benchmark gets its own, so it can never touch the player's sessions.
  if (bench && !temp) {
    NSString *dir = xlRepoPath(@"runs/bench/t_drive");
    [extra addObjectsFromArray:@[@"--temp", dir]];
    [changes addObject:[NSString stringWithFormat:@"save drive %@ (play: data/t_drive)", dir]];
    temp = dir;
  }
  // With a start save the game even writes over versions that are there (seed_save_snapshot).
  if (bench && xlPlayersFolder(xlRoot(), temp))
    [errors addObject:[NSString stringWithFormat:@"--temp %@ is the player's own save drive: a benchmark needs another folder", temp]];

  NSString *err = nil, *exe = xlGameExe(s, &err);
  if (!exe) [errors addObject:err];
  BOOL isDir = NO;
  NSString *save = xlString(s, @"save_dir").stringByExpandingTildeInPath;
  if (save.length && (![NSFileManager.defaultManager fileExistsAtPath:save isDirectory:&isDir] || !isDir))
    [errors addObject:[NSString stringWithFormat:@"The save folder was not found: %@", save]];
  p.launch = xlBuild(s, exe ?: @"", extra, env, headless, runPath, inherited, packRoots);
  if (p.launch.pack.source == XL_PACK_MANUAL && !xlNonEmptyFile([p.launch.pack.path stringByAppendingPathComponent:@(xnPackFile(p.launch.pack.path.fileSystemRepresentation))]))
    [errors addObject:[NSString stringWithFormat:@"There is no pack.json in the shader pack folder: %@", p.launch.pack.path]];
  p.ok = errors.count == 0;
  p.error = [errors componentsJoinedByString:@"\n"];
  p.settings = s;
  p.origin = origin;
  p.profileChanges = changes;
  p.requested = requested;
  return p;
}

NSString *xlVersionFilePath(void) {
  NSString *dir = xlRunPath().stringByDeletingLastPathComponent.stringByDeletingLastPathComponent;
  NSString *own = [dir stringByAppendingPathComponent:@"play.txt"], *plain = [dir stringByAppendingPathComponent:@XL_DEFAULT_PLAY];
  NSFileManager *fm = NSFileManager.defaultManager;
  return ![fm fileExistsAtPath:own] && [fm fileExistsAtPath:plain] ? plain : own;   // a version's folder has no default: without its play.txt it doesn't start
}

void xlSmallerPicture(NSMutableDictionary *settings, NSString *path, NSString *root) {
  NSData *d = path ? [NSData dataWithContentsOfFile:path] : nil;
  id own = d ? [NSJSONSerialization JSONObjectWithData:d options:0 error:nil] : nil;
  if ([own isKindOfClass:NSDictionary.class] && own[@"render_scale"]) return;
  char faster[64] = "";
  int err = 0;
  char *text = xnPfRead([root stringByAppendingPathComponent:@"runs/play/graphics.txt"].fileSystemRepresentation, &err);   // none, or none that can be read: the game says so
  if (text && xnPfGet(text, "faster_start", faster, sizeof faster) && !strcmp(faster, "On, smaller picture")) settings[@"render_scale"] = @"performance";
  free(text);
}

XlRequest xlPlayRequest(NSDictionary *settings, XlVersionFile version, NSString *root) {
  NSString *(^in)(NSString *) = ^(NSString *rel) { return [root stringByAppendingPathComponent:rel]; };
  NSString *error = nil, *choices = in(@"runs/play/graphics.txt");
  NSMutableArray *sets = [NSMutableArray array];
  for (NSString *k in @[@"console", @"display_res", @"render_scale", @"hdr", @"game"]) {
    NSString *v = xlValueText(settings, k);
    if (v.length) [sets addObject:@[k, v]];
  }
  // A save folder is copied over the present progress at every start. Play never does that, whatever a settings file says: only the first start of all brings a save along.
  XlSlot *slot = nil;
  NSArray *all = xlSlots(root, &slot, &error);
  if (slot.missing) error = [NSString stringWithFormat:@"The saves of \"%@\" are gone: %@", slot.name, slot.folder];
  NSString *drive = slot.path ?: in(@"runs/play/t_drive");
  // Without that save the first start is a new game.
  NSString *save = in(@"data/saves/save_worst_spin_base");
  const BOOL first = all && !slot, brings = first && [NSFileManager.defaultManager fileExistsAtPath:save];
  [sets addObject:@[@"save_dir", brings ? save : @""]];
  // Frame generation, sound and the rest are chosen in the game's menu; this is what the game begins with.
  [sets addObjectsFromArray:@[@[@"frame_gen", @"off"], @[@"audio", @"on"]]];
  NSMutableArray *env = [@[@[@"XNATIVE_FIRST_PLAY", in(@"runs/play/first-play.list")], @[@"XNATIVE_MISSED_LIST", in(@"runs/play/missed.list")], @[@"XNATIVE_GFX_FILE", choices]] mutableCopy];
  if (slot.fresh || (first && !brings)) [env addObject:@[@"XNATIVE_SKIP_INTRO", @"0"]];   // the opening film belongs to a new game
  return (XlRequest){
    .profile = XL_PROFILE_PLAY, .error = error, .version = version, .sets = sets, .extra = @[@"--temp", drive],
    .env = env,
  };
}

// The process environment as a dictionary (the exec's inherited environment).
NSDictionary<NSString *, NSString *> *xlEnviron(void) {
  NSMutableDictionary<NSString *, NSString *> *env = [NSMutableDictionary dictionary];
  for (char **e = environ; e && *e; e++) {
    const char *eq = strchr(*e, '=');
    if (!eq) continue;
    NSString *k = [[NSString alloc] initWithBytes:*e length:(NSUInteger)(eq - *e) encoding:NSUTF8StringEncoding];
    NSString *v = @(eq + 1);
    if (k && v) env[k] = v;
  }
  return env;
}

// inherited - unset + env: exactly what xnative_run sees.
NSDictionary<NSString *, NSString *> *xlFinalEnv(NSDictionary<NSString *, NSString *> *inherited, XlLaunch L) {
  NSMutableDictionary *env = [NSMutableDictionary dictionaryWithDictionary:inherited ?: @{}];
  [env removeObjectsForKeys:L.unset];
  [env addEntriesFromDictionary:L.env];
  return env;
}

static NSString *xlShellQuote(NSString *s) {
  NSCharacterSet *safe = [NSCharacterSet characterSetWithCharactersInString:
      @"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_./=:,@%+"];
  if (s.length && [s stringByTrimmingCharactersInSet:safe].length == 0) return s;
  return [NSString stringWithFormat:@"'%@'", [s stringByReplacingOccurrencesOfString:@"'" withString:@"'\\''"]];
}

// One pasteable shell line: `env -u NAME ... NAME=value ... xnative_run ...` (for bug reports / terminal reruns).
NSString *xlCommandLine(XlLaunch L) {
  NSMutableArray<NSString *> *q = [NSMutableArray array];
  if (L.unset.count || L.env.count) [q addObject:@"env"];
  for (NSString *k in L.unset) [q addObjectsFromArray:@[@"-u", k]];
  for (NSString *k in [L.env.allKeys sortedArrayUsingSelector:@selector(compare:)])
    [q addObject:xlShellQuote([NSString stringWithFormat:@"%@=%@", k, L.env[k]])];
  for (NSString *a in L.argv) [q addObject:xlShellQuote(a)];
  return [q componentsJoinedByString:@" "];
}

NSString *xlLaunchDrive(XlLaunch L) {
  const NSUInteger t = [L.argv indexOfObject:@"--temp"];
  return t != NSNotFound && t + 1 < L.argv.count ? L.argv[t + 1] : nil;
}

void xlPrintPlan(FILE *f, XlPlan p, XlProfile profile, NSString *source) {
  BOOL bench = profile == XL_PROFILE_BENCH;
  XlLaunch L = p.launch;
  NSDictionary *s = p.settings;
  fprintf(f, "profile: %s\nstarting from: %s\n", bench ? "bench" : "play", source.UTF8String);
  unsigned n = 0;
  const XlSetting *t = xlSettings(&n);
  for (unsigned i = 0; i < n; i++) {
    NSString *k = t[i].key, *v = xlValueText(s, k);
    if ([k isEqualToString:@"game"]) v = L.argv.lastObject;
    else if ([k isEqualToString:@"cache_dir"]) v = xlCacheDir(s);
    else if ([k isEqualToString:@"save_dir"] && !v.length) v = @"- (continue the last session)";
    else if ([k isEqualToString:@"shader_pack"]) v = [NSString stringWithFormat:@"%@ (%@)", L.pack.path ?: @"-", xlPackSourceText(L.pack)];
    fprintf(f, "setting: %s=%s [%s]\n", k.UTF8String, v.UTF8String, [p.origin[k] UTF8String]);
  }
  if (bench) {
    fprintf(f, "bench differs from play only in:\n");
    for (NSString *c in p.profileChanges) fprintf(f, "  %s\n", c.UTF8String);
  }
  if (p.requested.count) fprintf(f, "asked for by this command:\n");
  for (NSString *r in p.requested) fprintf(f, "  %s\n", r.UTF8String);
  NSString *res = xlEnum(s, @"display_res"), *scale = xlEnum(s, @"render_scale");
  fprintf(f, "render: %ux%u, %s -> %up\n", xlResWidth(res), xlResHeight(res), scale.UTF8String, xlRenderHeight(res, scale));
  XlCacheState cs = xlCacheState(xlCacheDir(s), L.pack.path);
  NSUInteger no = [L.argv indexOfObject:@"--no-auto-precompile"];
  BOOL needs = cs != XL_CACHE_FRESH && cs != XL_CACHE_NO_WORKLIST;
  fprintf(f, "shader_cache: %s\n", needs && no != NSNotFound ? "NOT up to date, and this run does not precompile: expect shader stalls"
                                                              : xlCacheText(cs).UTF8String);
  fprintf(f, "cache_in_use: %s\npack_list: %s\n", xlCacheInUse(xlCacheDir(s), L.pack.path).UTF8String, (xlPackList(L.pack.path) ?: @"-").UTF8String);   // build_shaders.py goes by these
  NSMutableArray *q = [NSMutableArray array];
  for (NSString *a in L.argv) [q addObject:xlShellQuote(a)];
  fprintf(f, "argv: %s\n", [q componentsJoinedByString:@" "].UTF8String);
  for (NSString *k in [L.env.allKeys sortedArrayUsingSelector:@selector(compare:)])
    fprintf(f, "env: %s=%s\n", k.UTF8String, L.env[k].UTF8String);
  for (NSString *k in L.unset) fprintf(f, "unset: %s\n", k.UTF8String);
  for (NSString *x in L.notes) fprintf(f, "note: %s\n", x.UTF8String);
  const XnProdDefault *d = xnProdDefaults(&n);
  fprintf(f, "built-in defaults (xnative_run fills unset names):");
  for (unsigned i = 0; i < n; i++) fprintf(f, " %s=%s", d[i].name, d[i].value);
  fprintf(f, "\ncommand: %s\n", xlCommandLine(L).UTF8String);
}

// Replaces the process with xnative_run. Returns only on failure (errno-style message in *error).
void xlExec(XlLaunch L, NSDictionary<NSString *, NSString *> *inherited, NSString **error) {
  NSDictionary<NSString *, NSString *> *env = xlFinalEnv(inherited, L);
  size_t argc = L.argv.count, envc = env.count;
  char **argv = calloc(argc + 1, sizeof *argv), **envp = calloc(envc + 1, sizeof *envp);
  if (!argv || !envp) {
    free(argv);
    free(envp);
    if (error) *error = @"out of memory";
    return;
  }
  for (size_t i = 0; i < argc; i++) argv[i] = strdup(L.argv[i].fileSystemRepresentation ?: "");
  size_t j = 0;
  for (NSString *k in env) envp[j++] = strdup([NSString stringWithFormat:@"%@=%@", k, env[k]].UTF8String);
  fflush(stdout);
  fflush(stderr);
  execve(argv[0], argv, envp);
  int e = errno;
  for (size_t i = 0; i < argc; i++) free(argv[i]);
  for (size_t i = 0; i < j; i++) free(envp[i]);
  free(argv);
  free(envp);
  if (error) *error = [NSString stringWithFormat:@"execve(%@) failed: %s", L.argv[0], strerror(e)];
}

