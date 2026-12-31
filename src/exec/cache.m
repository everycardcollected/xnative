// cache.m: see cache.h. Invariants:
//  * Metal never opens a shard whose size and SHA-256 do not match the manifest (it maps flipped bytes
//    without complaint and faults on truncated files).
//  * Lookups go to MTL4Archive directly, because a compiler with a serializer would capture hits again.
//  * Serializers capture binaries only: asking for descriptors too makes archive serialization fail.
#import "cache.h"
#include "cache_heavy.h"
#include "cache_repack.h"
#import <CommonCrypto/CommonDigest.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <os/lock.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <stdatomic.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

enum {
  MANIFEST_MAGIC = 0x434e5831,
  MANIFEST_MAGIC_VAL = 0x564e5831,
  EST_FIRST = 32 * 1024,
  CACHE_KNOWN_FLAGS = CACHE_SPECIALIZE | CACHE_READ_ONLY | CACHE_SHADER_VALIDATION
};

// Layout and the compact flag (ManEntry.flags) live in cache_repack.h.
typedef XnManHead ManHead;
typedef XnManShard ManShard;   // file name is the hex of sha
typedef XnManEntry ManEntry;

@interface XNEntry : NSObject { @public NSData *key; MTL4PipelineDescriptor *desc; } @end
@implementation XNEntry @end

@interface XNShard : NSObject {
  @public ManShard rec;
  id<MTL4Archive> archive;
  NSMutableArray<NSData *> *keys;
  struct stat verified;
  struct stat mirrorVerified;
  os_unfair_lock lock;
  BOOL rejected;
  BOOL compact;   // written by the re-packer (manifest XN_MAN_ENTRY_COMPACT); set before the shard is shared
  BOOL hasMirror; // external-volume mmap mirror: mirrorVerified matches a verified copy in c->mirrorFd
  // archive != nil <=> inLru (counted in openCount / openBytes), both changed only under `lock`.
  BOOL inLru;
} @end
@implementation XNShard @end

// The shard being filled: one serializer and the compiler bound to it.
@interface XNOpen : NSObject {
  @public id<MTL4PipelineDataSetSerializer> ser; id<MTL4Compiler> comp;
  NSMutableArray<XNEntry *> *entries; uint32_t inflight, started; BOOL closing;
  BOOL spec, specWait;   // speculative shard; specWait: closed with compiles in flight (counted in specPending)
  BOOL compact;          // re-pack shard (filled on repackQ only; entries keep no descriptor)
} @end
@implementation XNOpen @end

// an archive hit waiting to be re-captured into a compact shard. `arch` is the archive that served it (its
// bytes are already pinned by the hit's pipeline), so the re-capture is a lookup, not a compile.
@interface XNRepackItem : NSObject { @public NSData *key; MTL4PipelineDescriptor *desc; id<MTL4Archive> arch; } @end
@implementation XNRepackItem @end

@interface XNSlot : NSObject { @public id pso; NSString *why; BOOL done; } @end
@implementation XNSlot @end

// Libraries kept open for the next pipeline of the same shader.
enum { CACHE_LIB_MAX_ENTRIES = 256, CACHE_LIB_MAX_BYTES = 64 << 20 };
@interface XNLibNode : NSObject {
  @public NSData *key; id<MTLLibrary> lib; uint64_t bytes;
  __unsafe_unretained XNLibNode *prev, *next;
} @end
@implementation XNLibNode @end

@interface XNCache : NSObject {
  @public id<MTLDevice> dev; id<MTL4Compiler> plain;
  NSString *dir; uint64_t cap; uint32_t sealMax, flags; BOOL readOnly; int dirFd, lockFd, mirrorFd;
  uint64_t mirrorCap;   // internal-volume mmap mirror cap (default 40 GiB; XNATIVE_ARCHIVE_MMAP_MIRROR_MB overrides)
  _Atomic uint64_t mirrorHits, mirrorCopies, mirrorBytes;
  uint8_t identity[32];
  void (*log)(void *, const char *); void *ctx;
  pthread_mutex_t mu, io; pthread_cond_t cv;
  NSMutableDictionary<NSData *, XNSlot *> *memo;
  NSMutableDictionary<NSData *, XNLibNode *> *libs;
  __unsafe_unretained XNLibNode *libsHead, *libsTail;
  uint64_t libsBytes;
  NSMutableDictionary<NSData *, XNShard *> *where;
  NSMutableArray<XNShard *> *shards;
  XNOpen *open; uint32_t sealing, heavyInflight; uint64_t est; BOOL ioBad;
  // speculative compiles record into openSpec. specPending: closed speculative shards still waiting on their
  // in-flight compiles (part of sealing); cacheFlush waits only for sealing - specPending.
  XNOpen *openSpec; uint32_t specPending;
  int (*speculative)(void), (*promoted)(void);
  dispatch_queue_t sealQ;
  CacheStats st;
  // the open MTL4Archives (they stay open).
  // Lock order: a shard's `lock` may be held while taking lruLock; never take a shard lock while holding lruLock.
  os_unfair_lock lruLock;
  uint64_t openBytes;
  uint32_t openCount;
  // compact re-pack. Under mu: rpSeen, rpBuf, rpPending (hits buffered + dispatched, not yet processed),
  // rpBlocks (blocks on repackQ not yet finished). rpOpen and rpSlow are touched only on repackQ. rpStop: atomic.
  XnRepackCfg rp;
  NSMutableSet<NSData *> *rpSeen;
  NSMutableArray<XNRepackItem *> *rpBuf;
  uint32_t rpPending, rpBlocks, rpSlow;
  XNOpen *rpOpen;
  dispatch_queue_t repackQ;
  _Atomic int rpStop;
  BOOL rpFinished;   // under mu: cacheRepackFinish ran (the exit path); cacheClose then only stops and drains
  uint64_t rpNs;   // under mu: background time spent re-capturing and sealing
} @end
@implementation XNCache @end

static XNCache *C_(const Cache *c) { return (__bridge XNCache *)(const void *)c; }

static void say(XNCache *c, NSString *f, ...) NS_FORMAT_FUNCTION(2, 3);
static void say(XNCache *c, NSString *f, ...) {
  if (!c->log) return;
  va_list a; va_start(a, f);
  NSString *s = [[NSString alloc] initWithFormat:f arguments:a];
  va_end(a);
  c->log(c->ctx, s.UTF8String);
}
static void fail(char why[160], NSString *s) {
  if (why) snprintf(why, 160, "%s", s.UTF8String ? s.UTF8String : "unknown");
}
static NSString *errText(NSError *e) { return e ? e.localizedDescription : @"Metal gave no error"; }

// ---- files ----

static NSString *hex(const uint8_t sha[32]) {
  char s[65];
  for (int i = 0; i < 32; i++) snprintf(s + 2 * i, 3, "%02x", sha[i]);
  return @(s);
}
static NSString *shardName(const uint8_t sha[32]) {
  return [NSString stringWithFormat:@"%@.mtl4a", hex(sha)];
}
static int syncFd(int fd) { return fcntl(fd, F_FULLFSYNC) == 0 || fsync(fd) == 0; }
static void sha256Bytes(const uint8_t *p, size_t len, uint8_t out[32]) {
  CC_SHA256_CTX h; CC_SHA256_Init(&h);
  while (len) {
    CC_LONG k = (CC_LONG)MIN(len, (size_t)1 << 30);
    CC_SHA256_Update(&h, p, k);
    p += k;
    len -= k;
  }
  CC_SHA256_Final(out, &h);
}
// Streams the file, so verifying a 512 MiB shard costs 1 MiB of memory.
static int hashFileAt(int dirFd, const char *name, uint8_t sha[32], uint64_t *bytes) {
  int fd = openat(dirFd, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  if (fd < 0) return 0;
  struct stat sb;
  if (fstat(fd, &sb) != 0 || !S_ISREG(sb.st_mode)) { close(fd); return 0; }
  size_t cap = 1 << 20;
  uint8_t *buf = malloc(cap);
  CC_SHA256_CTX h; CC_SHA256_Init(&h);
  uint64_t n = 0; ssize_t r = -1;
  while (buf && ((r = read(fd, buf, cap)) > 0 || (r < 0 && errno == EINTR)))
    if (r > 0) { CC_SHA256_Update(&h, buf, (CC_LONG)r); n += (uint64_t)r; }
  free(buf); close(fd);
  CC_SHA256_Final(sha, &h);
  *bytes = n;
  return r == 0;
}
static int removeStageDirAt(int dirFd, const char *stageName) {
  int sfd = openat(dirFd, stageName, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (sfd < 0) {
    if (errno == ENOTDIR || errno == ELOOP) return unlinkat(dirFd, stageName, 0) == 0;
    return 0;
  }
  DIR *dp = fdopendir(sfd);
  if (dp) {
    struct dirent *e;
    while ((e = readdir(dp)) != NULL) {
      if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
      if (unlinkat(dirfd(dp), e->d_name, 0) != 0 && errno == EISDIR)
        unlinkat(dirfd(dp), e->d_name, AT_REMOVEDIR);
    }
    closedir(dp);
  } else {
    close(sfd);
  }
  return unlinkat(dirFd, stageName, AT_REMOVEDIR) == 0;
}
static _Atomic uint64_t g_atomic_nonce = 0;
static int writeAtomic(XNCache *c, NSString *name, NSData *d) {
  if (c->dirFd < 0) return 0;
  const char *target = name.fileSystemRepresentation;
  char tmpName[160] = {0};
  int fd = -1;
  for (int attempt = 0; attempt < 16; attempt++) {
    uint64_t nonce = atomic_fetch_add_explicit(&g_atomic_nonce, 1, memory_order_relaxed);
    int wn = snprintf(tmpName, sizeof tmpName, ".%s.%d.%llu.tmp", target, (int)getpid(), (unsigned long long)nonce);
    if (wn <= 0 || (size_t)wn >= sizeof tmpName) return 0;
    fd = openat(c->dirFd, tmpName, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0644);
    if (fd >= 0) break;
    if (errno != EEXIST) return 0;
  }
  if (fd < 0) return 0;
  const uint8_t *p = d.bytes; size_t left = d.length; int ok = 1;
  while (left && ok) {
    size_t chunk = left > (1u << 20) ? (1u << 20) : left;
    ssize_t w = write(fd, p, chunk);
    if (w < 0 && errno == EINTR) continue;
    if (w <= 0) ok = 0; else { p += w; left -= (size_t)w; }
  }
  ok = ok && syncFd(fd);
  if (close(fd) != 0) ok = 0;
  ok = ok && renameat(c->dirFd, tmpName, c->dirFd, target) == 0;
  if (!ok) unlinkat(c->dirFd, tmpName, 0);
  return ok && syncFd(c->dirFd);
}

// ---- manifest (mu held) ----

static NSData *manifestData(XNCache *c) {
  NSMutableData *d = [NSMutableData data];
  uint32_t n = 0, ns = 0;
  // R86-25: a shard whose every key moved to a compact shard is left out (swept as an orphan on the next writable open;
  // it stays in c->shards this session because the open-archive LRU may still reference it).
  for (XNShard *s in c->shards) { n += (uint32_t)s->keys.count; ns += s->keys.count != 0; }
  uint32_t magic = (c->flags & CACHE_SHADER_VALIDATION) ? MANIFEST_MAGIC_VAL : MANIFEST_MAGIC;
  ManHead h = {magic, CACHE_VERSION, {0}, ns, n};
  memcpy(h.identity, c->identity, 32);
  [d appendBytes:&h length:sizeof h];
  for (XNShard *s in c->shards) if (s->keys.count) [d appendBytes:&s->rec length:sizeof s->rec];
  uint32_t i = 0;
  for (XNShard *s in c->shards) {
    if (!s->keys.count) continue;
    for (NSData *k in s->keys) {
      ManEntry e = xn_man_entry_make(k.bytes, i, s->compact);
      [d appendBytes:&e length:sizeof e];
    }
    i++;
  }
  uint8_t sha[32];
  sha256Bytes(d.bytes, d.length, sha);
  [d appendBytes:sha length:32];
  return d;
}

typedef enum {
  MAN_UNKNOWN = 0,
  MAN_PROD = 1,
  MAN_VAL = 2
} ManifestKind;

static BOOL isCacheArtifactName(const char *name) {
  if (!name || !name[0]) return NO;
  if (strncmp(name, ".stage_", 7) == 0) return YES;
  size_t n = strlen(name);
  if (n > 6 && strcmp(name + n - 6, ".mtl4a") == 0) return YES;
  if (n > 4 && strcmp(name + n - 4, ".tmp") == 0) return YES;
  if (n > 9 && strcmp(name + n - 9, ".metallib") == 0) return YES;
  return NO;
}

static BOOL dirHasCacheFilesAt(int dirFd, BOOL *outHasFiles, NSString **why) {
  *outHasFiles = NO;
  int dfd = dup(dirFd);
  if (dfd < 0) { *why = @"cannot inspect cache directory"; return NO; }
  if (lseek(dfd, 0, SEEK_SET) < 0 && errno != ESPIPE) {
    close(dfd);
    *why = @"cannot rewind cache directory";
    return NO;
  }
  DIR *dp = fdopendir(dfd);
  if (!dp) {
    close(dfd);
    *why = @"cannot open cache directory stream";
    return NO;
  }
  for (;;) {
    errno = 0;
    struct dirent *e = readdir(dp);
    if (!e) {
      if (errno != 0) {
        int err = errno;
        closedir(dp);
        *why = [NSString stringWithFormat:@"cannot read cache directory: %s", strerror(err)];
        return NO;
      }
      break;
    }
    if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
    if (isCacheArtifactName(e->d_name)) {
      *outHasFiles = YES;
      break;
    }
  }
  closedir(dp);
  return YES;
}

static BOOL readExactFd(int fd, uint8_t *dst, size_t need, size_t *outGot, NSString **why) {
  size_t got = 0;
  while (got < need) {
    size_t rem = need - got;
    size_t chunk = rem > (1u << 20) ? (1u << 20) : rem;
    ssize_t r = read(fd, dst + got, chunk);
    if (r < 0 && errno == EINTR) continue;
    if (r < 0) {
      *why = [NSString stringWithFormat:@"cannot read cache manifest: %s", strerror(errno)];
      return NO;
    }
    if (r == 0) break;
    got += (size_t)r;
  }
  *outGot = got;
  return YES;
}

static BOOL readRegularManifestAt(int dirFd, BOOL wantVal, NSData **outData, BOOL *outMissing, NSString **why) {
  *outData = nil;
  *outMissing = NO;
  int fd = openat(dirFd, "manifest", O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  if (fd < 0) {
    if (errno == ENOENT) { *outMissing = YES; return YES; }
    if (errno == ELOOP) { *why = @"cache manifest must not be a symlink"; return NO; }
    *why = [NSString stringWithFormat:@"cannot inspect cache manifest: %s", strerror(errno)];
    return NO;
  }
  struct stat sb;
  if (fstat(fd, &sb) != 0) {
    int err = errno;
    close(fd);
    *why = [NSString stringWithFormat:@"cannot stat cache manifest: %s", strerror(err)];
    return NO;
  }
  if (!S_ISREG(sb.st_mode)) {
    close(fd);
    *why = @"cache manifest is not a regular file";
    return NO;
  }
  if (sb.st_size < 0) {
    close(fd);
    *why = @"invalid cache manifest size";
    return NO;
  }
  // Header-first bounded read: inspect the fixed ManHead prefix before allocating/reading the body
  // so malformed, opposite-mode, or growing files never trigger unbounded allocation, while valid
  // manifests of any size (> 64 MiB included) whose header matches st_size are read completely.
  uint8_t hdrBytes[sizeof(ManHead)];
  size_t hdrGot = 0;
  if (!readExactFd(fd, hdrBytes, sizeof hdrBytes, &hdrGot, why)) {
    close(fd);
    return NO;
  }
  if (hdrGot < sizeof hdrBytes) {
    close(fd);
    *outData = [NSData dataWithBytes:hdrBytes length:hdrGot];
    return YES;
  }
  ManHead h;
  memcpy(&h, hdrBytes, sizeof h);
  uint32_t wantMagic = wantVal ? MANIFEST_MAGIC_VAL : MANIFEST_MAGIC;
  if (h.magic != wantMagic) {
    // Opposite-mode or unrecognized magic: 48-byte header suffices for isolation & corrupt classification.
    close(fd);
    *outData = [NSData dataWithBytes:hdrBytes length:sizeof hdrBytes];
    return YES;
  }
  uint64_t shardsBytes = (uint64_t)h.shards * (uint64_t)sizeof(ManShard);
  uint64_t entriesBytes = (uint64_t)h.entries * (uint64_t)sizeof(ManEntry);
  uint64_t fileSz = (uint64_t)sb.st_size;
  BOOL lenOk = (shardsBytes <= fileSz && entriesBytes <= fileSz - shardsBytes &&
                fileSz >= sizeof(ManHead) + 32ull &&
                sizeof(ManHead) + shardsBytes + entriesBytes + 32ull == fileSz &&
                fileSz <= (uint64_t)SIZE_MAX);
  if (!lenOk) {
    // Header counts disagree with file size (truncated/growing/corrupt): return 48-byte prefix without unbounded read.
    close(fd);
    *outData = [NSData dataWithBytes:hdrBytes length:sizeof hdrBytes];
    return YES;
  }
  NSMutableData *buf = [NSMutableData dataWithLength:(NSUInteger)fileSz];
  if (!buf) {
    close(fd);
    *why = @"out of memory reading cache manifest";
    return NO;
  }
  uint8_t *dst = buf.mutableBytes;
  memcpy(dst, hdrBytes, sizeof hdrBytes);
  size_t remNeed = (size_t)fileSz - sizeof hdrBytes;
  size_t remGot = 0;
  if (!readExactFd(fd, dst + sizeof hdrBytes, remNeed, &remGot, why)) {
    close(fd);
    return NO;
  }
  uint8_t extra = 0;
  ssize_t trail = 0;
  do { trail = read(fd, &extra, 1); } while (trail < 0 && errno == EINTR);
  close(fd);
  if (remGot != remNeed || trail > 0) {
    // File shrank or grew during read: return header prefix so manifestParse treats it as corrupt/stale safely.
    *outData = [NSData dataWithBytes:hdrBytes length:sizeof hdrBytes];
    return YES;
  }
  if (trail < 0) {
    *why = [NSString stringWithFormat:@"cannot verify cache manifest EOF: %s", strerror(errno)];
    return NO;
  }
  *outData = buf;
  return YES;
}

static ManifestKind classifyManifestData(NSData *d) {
  if (!d || d.length < 4) return MAN_UNKNOWN;
  uint32_t magic = 0;
  memcpy(&magic, d.bytes, 4);
  if (magic == MANIFEST_MAGIC) return MAN_PROD;
  if (magic == MANIFEST_MAGIC_VAL) return MAN_VAL;
  return MAN_UNKNOWN;
}

static BOOL checkManifestIsolationAt(int dirFd, BOOL wantVal, NSData **outData, NSString **why) {
  NSData *d = nil;
  BOOL missing = NO;
  if (!readRegularManifestAt(dirFd, wantVal, &d, &missing, why)) return NO;
  if (missing) {
    if (wantVal) {
      BOOL hasFiles = NO;
      if (!dirHasCacheFilesAt(dirFd, &hasFiles, why)) return NO;
      if (hasFiles) {
        *why = @"refusing to sweep populated directory without validation manifest";
        return NO;
      }
    }
    if (outData) *outData = nil;
    return YES;
  }
  ManifestKind mk = classifyManifestData(d);
  if (wantVal) {
    if (mk == MAN_PROD) {
      *why = @"refusing to open production shader cache with CACHE_SHADER_VALIDATION";
      return NO;
    }
    if (mk != MAN_VAL) {
      BOOL hasFiles = NO;
      if (!dirHasCacheFilesAt(dirFd, &hasFiles, why)) return NO;
      if (hasFiles) {
        *why = @"refusing to sweep populated directory with unrecognized or truncated manifest";
        return NO;
      }
    }
  } else if (mk == MAN_VAL) {
    *why = @"refusing to open validation shader cache without CACHE_SHADER_VALIDATION";
    return NO;
  }
  if (outData) *outData = d;
  return YES;
}

static BOOL isValidateDirComponents(NSArray<NSString *> *comps) {
  NSUInteger n = comps.count;
  if (n == 0) return NO;
  if ([comps[n - 1] isEqualToString:@"validate"]) return YES;
  if (n >= 2 && [comps[n - 2] isEqualToString:@"validate"]) return YES;
  return NO;
}

static BOOL fdBaseMatchesExact(int fd, const char *wantBase) {
  char pathBuf[PATH_MAX] = {0};
  if (fcntl(fd, F_GETPATH, pathBuf) != 0) return NO;
  const char *slash = strrchr(pathBuf, '/');
  const char *gotBase = slash ? slash + 1 : pathBuf;
  return strcmp(gotBase, wantBase) == 0;
}

static BOOL openValidationDir(const char *rawDir, BOOL readOnly, int *outDirFd, NSString **outDirPath, NSString **why) {
  *outDirFd = -1;
  *outDirPath = nil;
  if (!rawDir || !rawDir[0]) { *why = @"empty cache directory"; return NO; }

  // Split raw bytes BEFORE any normalization and reject any '.' or '..' component.
  BOOL isAbs = (rawDir[0] == '/');
  NSMutableArray<NSString *> *comps = [NSMutableArray array];
  const char *p = rawDir;
  while (*p) {
    while (*p == '/') p++;
    if (!*p) break;
    const char *start = p;
    while (*p && *p != '/') p++;
    size_t len = (size_t)(p - start);
    if ((len == 1 && start[0] == '.') || (len == 2 && start[0] == '.' && start[1] == '.')) {
      *why = @"validation cache path must not contain '.' or '..' components";
      return NO;
    }
    NSString *c = [NSFileManager.defaultManager stringWithFileSystemRepresentation:start length:len];
    if (!c.length) { *why = @"invalid validation cache directory component"; return NO; }
    [comps addObject:c];
  }
  if (!isValidateDirComponents(comps)) {
    *why = @"CACHE_SHADER_VALIDATION requires an isolated validate/ directory";
    return NO;
  }

  // On macOS, /tmp -> private/tmp and /var -> private/var are OS root symlinks; map only those exact OS prefixes.
  NSMutableArray<NSString *> *walkComps = [comps mutableCopy];
  if (isAbs && walkComps.count >= 1 &&
      ([walkComps[0] isEqualToString:@"tmp"] || [walkComps[0] isEqualToString:@"var"])) {
    char rootPath[16];
    snprintf(rootPath, sizeof rootPath, "/%s", walkComps[0].fileSystemRepresentation);
    char target[64] = {0};
    ssize_t tlen = readlink(rootPath, target, sizeof target - 1);
    char expect[32];
    snprintf(expect, sizeof expect, "private/%s", walkComps[0].fileSystemRepresentation);
    if (tlen > 0 && strcmp(target, expect) == 0) {
      [walkComps insertObject:@"private" atIndex:0];
    }
  }

  int curFd = open(isAbs ? "/" : ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (curFd < 0) {
    *why = [NSString stringWithFormat:@"cannot open base directory: %s", strerror(errno)];
    return NO;
  }

  for (NSUInteger i = 0; i < walkComps.count; i++) {
    const char *comp = walkComps[i].fileSystemRepresentation;
    int nextFd = openat(curFd, comp, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (nextFd >= 0) {
      if (!fdBaseMatchesExact(nextFd, comp)) {
        close(nextFd);
        close(curFd);
        *why = @"validation cache path component case mismatch on filesystem";
        return NO;
      }
      close(curFd);
      curFd = nextFd;
      continue;
    }
    int err = errno;
    if (err == ELOOP) {
      close(curFd);
      *why = @"validation cache path must not traverse symlinks";
      return NO;
    }
    if (err == ENOTDIR) {
      close(curFd);
      *why = @"validation cache path component is not a directory";
      return NO;
    }
    if (err != ENOENT) {
      close(curFd);
      *why = [NSString stringWithFormat:@"cannot inspect validation cache directory: %s", strerror(err)];
      return NO;
    }
    // Missing suffix: read-only mode creates nothing on disk.
    if (readOnly) {
      close(curFd);
      return YES;
    }
    // Create missing suffix directories strictly under the verified, symlink-free parent FD.
    for (NSUInteger j = i; j < walkComps.count; j++) {
      const char *c2 = walkComps[j].fileSystemRepresentation;
      if (mkdirat(curFd, c2, 0755) != 0 && errno != EEXIST) {
        int merr = errno;
        close(curFd);
        *why = [NSString stringWithFormat:@"cannot create validation cache directory: %s", strerror(merr)];
        return NO;
      }
      int nf = openat(curFd, c2, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
      if (nf < 0) {
        int oerr = errno;
        close(curFd);
        *why = (oerr == ELOOP) ? @"validation cache path must not traverse symlinks"
                               : [NSString stringWithFormat:@"cannot open validation cache directory: %s", strerror(oerr)];
        return NO;
      }
      if (!fdBaseMatchesExact(nf, c2)) {
        close(nf);
        close(curFd);
        *why = @"validation cache path component case mismatch on filesystem";
        return NO;
      }
      close(curFd);
      curFd = nf;
    }
    break;
  }

  char finalBuf[PATH_MAX] = {0};
  if (fcntl(curFd, F_GETPATH, finalBuf) != 0) {
    close(curFd);
    *why = @"cannot resolve validation cache directory path";
    return NO;
  }
  NSString *finalPath = [NSFileManager.defaultManager stringWithFileSystemRepresentation:finalBuf length:strlen(finalBuf)];
  if (!isValidateDirComponents(finalPath.pathComponents)) {
    close(curFd);
    *why = @"CACHE_SHADER_VALIDATION requires an isolated validate/ directory";
    return NO;
  }
  if (!checkManifestIsolationAt(curFd, YES, NULL, why)) {
    close(curFd);
    return NO;
  }
  *outDirFd = curFd;
  *outDirPath = finalPath;
  return YES;
}

static BOOL openProdDir(const char *rawDir, BOOL readOnly, int *outDirFd, NSString **outDirPath, NSString **why) {
  *outDirFd = -1;
  *outDirPath = nil;
  if (!rawDir || !rawDir[0]) { *why = @"empty cache directory"; return NO; }
  NSString *rawNs = [NSFileManager.defaultManager stringWithFileSystemRepresentation:rawDir length:strlen(rawDir)];
  if (!rawNs.length) { *why = @"invalid cache directory"; return NO; }
  NSString *std = [rawNs stringByStandardizingPath];
  if (!std.length) { *why = @"invalid cache directory"; return NO; }
  struct stat sb;
  BOOL exists = (stat(std.fileSystemRepresentation, &sb) == 0);
  if (exists) {
    if (!S_ISDIR(sb.st_mode)) {
      *why = @"cache path exists and is not a directory";
      return NO;
    }
  } else {
    if (errno != ENOENT) {
      *why = [NSString stringWithFormat:@"cannot inspect cache directory: %s", strerror(errno)];
      return NO;
    }
    if (readOnly) return YES;
    NSError *mkErr = nil;
    if (![NSFileManager.defaultManager createDirectoryAtPath:std withIntermediateDirectories:YES attributes:nil error:&mkErr]) {
      *why = [NSString stringWithFormat:@"cannot create cache directory: %@", errText(mkErr)];
      return NO;
    }
  }
  char resolved[PATH_MAX];
  if (!realpath(std.fileSystemRepresentation, resolved)) {
    if (readOnly && errno == ENOENT) return YES;
    *why = [NSString stringWithFormat:@"cannot resolve cache directory: %s", strerror(errno)];
    return NO;
  }
  int dfd = open(resolved, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (dfd < 0) {
    *why = [NSString stringWithFormat:@"cannot open cache directory: %s", strerror(errno)];
    return NO;
  }
  if (!checkManifestIsolationAt(dfd, NO, NULL, why)) {
    close(dfd);
    return NO;
  }
  *outDirFd = dfd;
  *outDirPath = [NSFileManager.defaultManager stringWithFileSystemRepresentation:resolved length:strlen(resolved)];
  return YES;
}

// Every count is checked against the real length before use, and nothing is used before the digest matches.
static NSMutableArray<XNShard *> *manifestParse(XNCache *c, NSData *d, BOOL *stale) {
  ManHead h; uint8_t sha[32];
  if (d.length < sizeof h + 32) return nil;
  size_t body = d.length - 32;
  const uint8_t *p = d.bytes;
  sha256Bytes(p, body, sha);
  if (memcmp(sha, p + body, 32)) return nil;
  memcpy(&h, p, sizeof h);
  uint32_t wantMagic = (c->flags & CACHE_SHADER_VALIDATION) ? MANIFEST_MAGIC_VAL : MANIFEST_MAGIC;
  if (h.magic != wantMagic) return nil;
  if (h.version != CACHE_VERSION || memcmp(h.identity, c->identity, 32)) { *stale = YES; return nil; }
  XnManView v;
  if (!xn_man_view(p, d.length, &v) || !xn_man_entries_ok(&v)) return nil;
  NSMutableArray *out = [NSMutableArray array];
  for (uint32_t i = 0; i < h.shards; i++) {
    XNShard *s = [XNShard new];
    s->rec = xn_man_shard_at(&v, i);
    s->keys = [NSMutableArray array];
    [out addObject:s];
  }
  // Every entry, duplicates included (a key re-packed by an older binary's sibling, or a v1 manifest): loadShards routes
  // each key to its newest verified shard (xn_man_route) once the shards are verified.
  for (uint32_t i = 0; i < h.entries; i++) {
    ManEntry e = xn_man_entry_at(&v, i);
    XNShard *s = out[e.shard];
    if (xn_man_entry_compact(&e)) s->compact = YES;
    [s->keys addObject:[NSData dataWithBytes:e.key length:32]];
  }
  return out;
}

static void refreshDisk(XNCache *c) {
  c->st.shards = 0;
  c->st.shard_bytes = c->st.largest_shard = c->st.entries = 0;
  for (XNShard *s in c->shards) {
    if (!s->keys.count) continue;   // R86-25: superseded by compact shards, not in the manifest
    c->st.shards++;
    c->st.shard_bytes += s->rec.bytes;
    c->st.largest_shard = MAX(c->st.largest_shard, s->rec.bytes);
    c->st.entries += s->keys.count;
  }
}

// ---- open ----

// ---- external-volume mmap mirror ----
// On macOS 27 Metal 4, [MTLDevice newArchiveWithURL:] loads .mtl4a via mapped-if-safe, which refuses
// to mmap external volumes (e.g. USB SSDs) and instead reads the entire shard into dirty NSConcreteData
// heap memory that Metal retains permanently once any PSO is created from it. Mirroring verified shards
// into a content-addressed directory on an internal volume restores clean, evictable file-backed mmap
// (~0 MB malloc / phys_footprint / VM compression).

static BOOL pathOnInternalVolume(NSString *path) {
  NSNumber *internal = nil;
  if (!path.length ||
      ![[NSURL fileURLWithPath:path] getResourceValue:&internal forKey:NSURLVolumeIsInternalKey error:nil] ||
      !internal)
    return YES;
  return internal.boolValue;
}

static BOOL mirrorHasSpace(int mirrorFd, uint64_t needBytes) {
  struct statvfs vfs;
  if (mirrorFd < 0 || fstatvfs(mirrorFd, &vfs) != 0) return NO;
  uint64_t avail = (uint64_t)vfs.f_bavail * (uint64_t)vfs.f_frsize;
  const uint64_t floorBytes = 2ull << 30;   // always preserve >= 2 GiB free on the internal volume
  return avail >= floorBytes && avail - floorBytes >= needBytes;
}

static BOOL mirrorReserveBytes(XNCache *c, uint64_t needBytes) {
  if (c->mirrorFd < 0) return NO;
  if (!c->mirrorCap) {
    atomic_fetch_add_explicit(&c->mirrorBytes, needBytes, memory_order_relaxed);
    return YES;
  }
  uint64_t cur = atomic_load_explicit(&c->mirrorBytes, memory_order_relaxed);
  for (;;) {
    if (needBytes > c->mirrorCap || cur > c->mirrorCap - needBytes) return NO;
    if (atomic_compare_exchange_weak_explicit(&c->mirrorBytes, &cur, cur + needBytes,
                                              memory_order_relaxed, memory_order_relaxed))
      return YES;
  }
}

static void initMirror(XNCache *c) {
  c->mirrorFd = -1;
  c->mirrorCap = 0;
  if (c->dirFd < 0 || !c->dir || (c->flags & CACHE_SHADER_VALIDATION)) return;
  if (pathOnInternalVolume(c->dir)) return;
  uint64_t cap = 40960ull << 20;   // 40 GiB default: 8 held a fifth of the archives of version 76
  const char *envCap = getenv("XNATIVE_ARCHIVE_MMAP_MIRROR_MB");
  if (envCap && envCap[0]) {
    uint64_t mb = strtoull(envCap, NULL, 0);
    if (!mb) return;
    cap = mb << 20;
  }
  const char *envDir = getenv("XNATIVE_ARCHIVE_MMAP_DIR");
  if (!envDir || !envDir[0]) return;
  NSString *raw = @(envDir);
  NSString *std = [raw stringByStandardizingPath];
  if (!std.length) return;
  NSError *made = nil;
  if (![NSFileManager.defaultManager createDirectoryAtPath:std withIntermediateDirectories:YES attributes:nil error:&made]) {
    say(c, @"cache: shader archives stay in memory (about 3 GB): can't make %@: %@", std, errText(made));
    return;
  }
  char resolved[PATH_MAX];
  if (!realpath(std.fileSystemRepresentation, resolved)) return;
  NSString *resNs = [NSFileManager.defaultManager stringWithFileSystemRepresentation:resolved length:strlen(resolved)];
  int mfd = pathOnInternalVolume(resNs) ? open(resolved, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC) : -1;
  if (mfd < 0) {
    say(c, @"cache: shader archives stay in memory (about 3 GB): %@ is not a folder on the internal disk that we can open", resNs);
    return;
  }
  if (!mirrorHasSpace(mfd, 0)) {
    close(mfd);
    say(c, @"cache: skipping external-volume mmap mirror (< 2 GiB free on internal volume)");
    return;
  }
  c->mirrorFd = mfd;
  c->mirrorCap = cap;
}

// Streams c->dirFd/leaf for SHA-256 verification and, when possible, tees the exact bytes into a
// temp file in c->mirrorFd so cold mirroring costs zero extra external-volume reads.
static int hashAndMirrorAt(XNCache *c, const char *leaf, const uint8_t wantSha[32], uint64_t wantBytes,
                           uint8_t sha[32], uint64_t *bytes, BOOL *mirroredOut, struct stat *mirrorStatOut) {
  *mirroredOut = NO;
  int fd = openat(c->dirFd, leaf, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  if (fd < 0) return 0;
  struct stat sb;
  if (fstat(fd, &sb) != 0 || !S_ISREG(sb.st_mode)) { close(fd); return 0; }
  int mfd = -1;
  char tmpName[160] = {0};
  BOOL reserved = NO;
  if (c->mirrorFd >= 0 && mirrorHasSpace(c->mirrorFd, wantBytes) && mirrorReserveBytes(c, wantBytes)) {
    reserved = YES;
    for (int attempt = 0; attempt < 8; attempt++) {
      uint64_t nonce = atomic_fetch_add_explicit(&g_atomic_nonce, 1, memory_order_relaxed);
      int wn = snprintf(tmpName, sizeof tmpName, ".mirror.%d.%llu.tmp", (int)getpid(), (unsigned long long)nonce);
      if (wn <= 0 || (size_t)wn >= sizeof tmpName) break;
      mfd = openat(c->mirrorFd, tmpName, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
      if (mfd >= 0) break;
      if (errno != EEXIST) break;
    }
    if (mfd < 0) {
      atomic_fetch_sub_explicit(&c->mirrorBytes, wantBytes, memory_order_relaxed);
      reserved = NO;
    }
  }
  size_t cap = 1 << 20;
  uint8_t *buf = malloc(cap);
  CC_SHA256_CTX h; CC_SHA256_Init(&h);
  uint64_t n = 0; ssize_t r = -1;
  BOOL writeOk = (mfd >= 0);
  while (buf && ((r = read(fd, buf, cap)) > 0 || (r < 0 && errno == EINTR))) {
    if (r <= 0) continue;
    CC_SHA256_Update(&h, buf, (CC_LONG)r);
    n += (uint64_t)r;
    if (writeOk) {
      size_t off = 0;
      while (off < (size_t)r) {
        ssize_t w = write(mfd, buf + off, (size_t)r - off);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) { writeOk = NO; break; }
        off += (size_t)w;
      }
      if (!writeOk) {
        close(mfd); mfd = -1;
        unlinkat(c->mirrorFd, tmpName, 0);
        if (reserved) {
          atomic_fetch_sub_explicit(&c->mirrorBytes, wantBytes, memory_order_relaxed);
          reserved = NO;
        }
      }
    }
  }
  free(buf); close(fd);
  CC_SHA256_Final(sha, &h);
  *bytes = n;
  if (mfd >= 0) {
    BOOL ok = (r == 0 && n == wantBytes && memcmp(sha, wantSha, 32) == 0);
    if (close(mfd) != 0) ok = NO;
    if (ok && renameat(c->mirrorFd, tmpName, c->mirrorFd, leaf) == 0) {
      struct stat msb;
      if (fstatat(c->mirrorFd, leaf, &msb, AT_SYMLINK_NOFOLLOW) == 0 &&
          S_ISREG(msb.st_mode) && (uint64_t)msb.st_size == wantBytes) {
        *mirrorStatOut = msb;
        *mirroredOut = YES;
      }
    } else {
      unlinkat(c->mirrorFd, tmpName, 0);
      ok = NO;
    }
    if (!*mirroredOut && reserved)
      atomic_fetch_sub_explicit(&c->mirrorBytes, wantBytes, memory_order_relaxed);
  }
  return r == 0;
}

static void trimMirrorDir(XNCache *c) {
  if (c->mirrorFd < 0) return;
  NSMutableSet<NSString *> *keep = [NSMutableSet setWithCapacity:c->shards.count];
  for (XNShard *s in c->shards) [keep addObject:shardName(s->rec.sha)];
  int dfd = dup(c->mirrorFd);
  uint64_t totalDisk = 0, swept = 0;
  if (dfd >= 0) {
    if (lseek(dfd, 0, SEEK_SET) < 0 && errno != ESPIPE) {
      close(dfd);
    } else {
      DIR *dp = fdopendir(dfd);
      if (dp) {
        time_t now = time(NULL);
        NSMutableArray<NSDictionary *> *evictable = [NSMutableArray array];
        for (;;) {
          errno = 0;
          struct dirent *e = readdir(dp);
          if (!e) break;
          if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
          struct stat sb;
          if (fstatat(c->mirrorFd, e->d_name, &sb, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(sb.st_mode)) continue;
          if (strncmp(e->d_name, ".mirror.", 8) == 0) {
            if (now > sb.st_mtimespec.tv_sec + 60) unlinkat(c->mirrorFd, e->d_name, 0);
            continue;
          }
          size_t len = strlen(e->d_name);
          if (len <= 6 || strcmp(e->d_name + len - 6, ".mtl4a") != 0) continue;
          uint64_t sz = (uint64_t)sb.st_size;
          totalDisk += sz;
          NSString *fn = [NSFileManager.defaultManager stringWithFileSystemRepresentation:e->d_name length:len];
          if (fn && ![keep containsObject:fn]) {
            [evictable addObject:@{@"n": fn, @"sz": @(sz), @"t": @(sb.st_mtimespec.tv_sec)}];
          }
        }
        closedir(dp);
        if (c->mirrorCap > 0 && totalDisk > c->mirrorCap && evictable.count) {
          [evictable sortUsingComparator:^NSComparisonResult(NSDictionary *a, NSDictionary *b) {
            return [a[@"t"] compare:b[@"t"]];
          }];
          for (NSDictionary *item in evictable) {
            if (totalDisk <= c->mirrorCap) break;
            NSString *fn = item[@"n"];
            if (unlinkat(c->mirrorFd, fn.fileSystemRepresentation, 0) == 0) {
              uint64_t sz = [item[@"sz"] unsignedLongLongValue];
              totalDisk = totalDisk >= sz ? totalDisk - sz : 0;
              swept++;
            }
          }
        }
      } else {
        close(dfd);
      }
    }
  }
  uint64_t hits = atomic_load_explicit(&c->mirrorHits, memory_order_relaxed);
  uint64_t copies = atomic_load_explicit(&c->mirrorCopies, memory_order_relaxed);
  say(c, @"cache: external-volume mmap mirror active (hits=%llu copied=%llu swept=%llu disk=%.1f MiB cap=%.0f MiB)",
      (unsigned long long)hits, (unsigned long long)copies, (unsigned long long)swept,
      (double)totalDisk / (1024.0 * 1024.0), (double)c->mirrorCap / (1024.0 * 1024.0));
  NSUInteger without = 0;
  for (XNShard *s in c->shards) without += !s->hasMirror;
  if (without) say(c, @"cache: %lu of %lu shader archives have no copy on the internal disk (disk full, over the cap, or unreadable); those use the original and stay in memory once opened",
                   (unsigned long)without, (unsigned long)c->shards.count);
}

// Keep the parallel checksum scan at open. A Metal archive can consume its
// entire file size in process memory. Preload the active set and defer the rest.
static BOOL sameFile(const struct stat *a, const struct stat *b) {
  return a->st_dev == b->st_dev && a->st_ino == b->st_ino && a->st_gen == b->st_gen &&
         a->st_size == b->st_size && a->st_mtimespec.tv_sec == b->st_mtimespec.tv_sec &&
         a->st_mtimespec.tv_nsec == b->st_mtimespec.tv_nsec && a->st_ctimespec.tv_sec == b->st_ctimespec.tv_sec &&
         a->st_ctimespec.tv_nsec == b->st_ctimespec.tv_nsec;
}

static NSString *verifyShard(XNCache *c, XNShard *s) {
  NSString *name = shardName(s->rec.sha);
  const char *leaf = name.fileSystemRepresentation;
  struct stat sb;
  if (fstatat(c->dirFd, leaf, &sb, AT_SYMLINK_NOFOLLOW) != 0 ||
      !S_ISREG(sb.st_mode) || (uint64_t)sb.st_size != s->rec.bytes) return @"is missing or has the wrong size";
  if (c->mirrorFd >= 0) {
    struct stat msb;
    BOOL hasExistingMirror = (fstatat(c->mirrorFd, leaf, &msb, AT_SYMLINK_NOFOLLOW) == 0 &&
                              S_ISREG(msb.st_mode) && (uint64_t)msb.st_size == s->rec.bytes);
    if (hasExistingMirror) {
      // Verify the source shard itself (never mask source corruption with a stale mirror entry),
      // then verify the existing internal-volume mirror copy without re-copying.
      uint8_t sha[32];
      uint64_t bytes = 0;
      if (!hashFileAt(c->dirFd, leaf, sha, &bytes)) return @"cannot be read";
      if (bytes != s->rec.bytes || memcmp(sha, s->rec.sha, 32)) return @"fails its SHA-256";
      if (fstatat(c->dirFd, leaf, &s->verified, AT_SYMLINK_NOFOLLOW) != 0 ||
          !sameFile(&sb, &s->verified)) return @"changed during verification";
      uint8_t msha[32];
      uint64_t mbytes = 0;
      if (hashFileAt(c->mirrorFd, leaf, msha, &mbytes) &&
          mbytes == s->rec.bytes && memcmp(msha, s->rec.sha, 32) == 0) {
        struct stat msb2;
        if (fstatat(c->mirrorFd, leaf, &msb2, AT_SYMLINK_NOFOLLOW) == 0 && sameFile(&msb, &msb2)) {
          if (msb2.st_mtimespec.tv_sec + 3600 < time(NULL)) {
            utimensat(c->mirrorFd, leaf, NULL, AT_SYMLINK_NOFOLLOW);
            if (fstatat(c->mirrorFd, leaf, &msb2, AT_SYMLINK_NOFOLLOW) != 0 ||
                !S_ISREG(msb2.st_mode) || msb2.st_dev != msb.st_dev || msb2.st_ino != msb.st_ino ||
                msb2.st_gen != msb.st_gen || msb2.st_size != msb.st_size) {
              msb2.st_size = -1;
            }
          }
          if (msb2.st_size == msb.st_size) {
            s->mirrorVerified = msb2;
            s->hasMirror = YES;
            atomic_fetch_add_explicit(&c->mirrorHits, 1, memory_order_relaxed);
            atomic_fetch_add_explicit(&c->mirrorBytes, s->rec.bytes, memory_order_relaxed);
            return nil;
          }
        }
      }
      // Mirror entry was corrupt or raced: unlink and fall through to repopulate from verified source.
      unlinkat(c->mirrorFd, leaf, 0);
    }
    uint8_t sha[32];
    uint64_t bytes = 0;
    BOOL mirrored = NO;
    struct stat mstat;
    memset(&mstat, 0, sizeof mstat);
    if (!hashAndMirrorAt(c, leaf, s->rec.sha, s->rec.bytes, sha, &bytes, &mirrored, &mstat)) return @"cannot be read";
    if (bytes != s->rec.bytes || memcmp(sha, s->rec.sha, 32)) return @"fails its SHA-256";
    if (fstatat(c->dirFd, leaf, &s->verified, AT_SYMLINK_NOFOLLOW) != 0 ||
        !sameFile(&sb, &s->verified)) {
      if (mirrored) {
        unlinkat(c->mirrorFd, leaf, 0);
        atomic_fetch_sub_explicit(&c->mirrorBytes, s->rec.bytes, memory_order_relaxed);
      }
      return @"changed during verification";
    }
    if (mirrored) {
      s->mirrorVerified = mstat;
      s->hasMirror = YES;
      atomic_fetch_add_explicit(&c->mirrorCopies, 1, memory_order_relaxed);
    }
    return nil;
  }
  uint8_t sha[32];
  uint64_t bytes = 0;
  if (!hashFileAt(c->dirFd, leaf, sha, &bytes)) return @"cannot be read";
  if (bytes != s->rec.bytes || memcmp(sha, s->rec.sha, 32)) return @"fails its SHA-256";
  if (fstatat(c->dirFd, leaf, &s->verified, AT_SYMLINK_NOFOLLOW) != 0 ||
      !sameFile(&sb, &s->verified)) return @"changed during verification";
  return nil;
}

static NSString *openShard(XNCache *c, XNShard *s) {
  // Recheck identity and both timestamps after the deferral. Hash a
  // replacement in full before passing its URL to the driver.
  NSString *name = shardName(s->rec.sha);
  const char *leaf = name.fileSystemRepresentation;
  struct stat sb;
  if (fstatat(c->dirFd, leaf, &sb, AT_SYMLINK_NOFOLLOW) != 0 ||
      !S_ISREG(sb.st_mode) || !sameFile(&sb, &s->verified)) {
    s->hasMirror = NO;
    NSString *bad = verifyShard(c, s);
    if (bad) return bad;
  }
  if (c->mirrorFd >= 0) {
    struct stat msb;
    BOOL mirrorOk = s->hasMirror &&
                    fstatat(c->mirrorFd, leaf, &msb, AT_SYMLINK_NOFOLLOW) == 0 &&
                    S_ISREG(msb.st_mode) && sameFile(&msb, &s->mirrorVerified);
    if (!mirrorOk && s->hasMirror) {
      s->hasMirror = NO;
      NSString *bad = verifyShard(c, s);
      if (bad) return bad;
      mirrorOk = s->hasMirror;
    }
    if (mirrorOk) {
      char mpath[PATH_MAX];
      if (fcntl(c->mirrorFd, F_GETPATH, mpath) == 0) {
        NSString *mdir = [NSFileManager.defaultManager stringWithFileSystemRepresentation:mpath length:strlen(mpath)];
        NSURL *murl = [NSURL fileURLWithPath:[mdir stringByAppendingPathComponent:name]];
        NSError *me = nil;
        s->archive = [c->dev newArchiveWithURL:murl error:&me];
        if (s->archive) return nil;
        say(c, @"cache: Metal refused the copy of %@ on the internal disk (%@); using the original", name, errText(me));
      }
    }
  }
  char path[PATH_MAX];
  if (fcntl(c->dirFd, F_GETPATH, path) != 0) return @"has no resolved directory";
  NSString *dir = [NSFileManager.defaultManager stringWithFileSystemRepresentation:path length:strlen(path)];
  NSURL *url = [NSURL fileURLWithPath:[dir stringByAppendingPathComponent:name]];
  NSError *e = nil;
  s->archive = [c->dev newArchiveWithURL:url error:&e];
  return s->archive ? nil : [@"is refused by Metal: " stringByAppendingString:errText(e)];
}

// ---- count of open archives ----

// s->lock held (or s not yet shared) and s->archive != nil: count s as open.
static void lruTouch(XNCache *c, XNShard *s) {
  os_unfair_lock_lock(&c->lruLock);
  if (!s->inLru) {
    s->inLru = YES;
    c->openBytes += s->rec.bytes;
    c->openCount++;
  }
  os_unfair_lock_unlock(&c->lruLock);
}

static BOOL loadShards(XNCache *c, NSString **why) {
  BOOL wantVal = (c->flags & CACHE_SHADER_VALIDATION) != 0;
  NSData *d = nil;
  if (!checkManifestIsolationAt(c->dirFd, wantVal, &d, why)) return NO;
  NSMutableArray<XNShard *> *list = [NSMutableArray array];
  BOOL stale = NO, dirty = NO;
  if (d) {
    NSMutableArray *got = manifestParse(c, d, &stale);
    if (got) list = got;
    else {
      dirty = YES;
      if (stale) { c->st.stale++; say(c, @"cache: built for another OS, GPU or version; rebuilding"); }
      else { c->st.manifest_bad++; say(c, @"cache: manifest is corrupt; rebuilding"); }
    }
  }
  NSUInteger n = list.count;
  uint8_t *good = calloc(n ? n : 1, 1);
  if (!good) { *why = @"cannot allocate shard validation table"; return NO; }
  // shards open lazily on first hit.
  dispatch_apply(n, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t i) {
    @autoreleasepool {
      XNShard *s = list[i];
      NSString *bad = verifyShard(c, s);
      if (bad) say(c, @"cache: shard %@ %@; its %lu pipelines will be rebuilt", hex(s->rec.sha), bad,
                   (unsigned long)s->keys.count);
      good[i] = !bad;
    }
  });
  // R86-25: each key goes to its newest verified shard (shards are listed in seal order, so a compact re-pack beats the
  // sparse shard it came from, and a rejected compact shard falls back to the older copy). Superseded entries are
  // dropped from older shards; a shard left with no keys leaves the manifest and is swept below as an orphan.
  uint64_t ne64 = 0;
  for (NSUInteger i = 0; i < n; i++) ne64 += list[i]->keys.count;
  uint32_t ne = (uint32_t)MIN(ne64, (uint64_t)UINT32_MAX);
  if (ne) {
    NSMutableData *eb = [NSMutableData dataWithLength:(NSUInteger)ne * sizeof(ManEntry)];
    uint8_t *win = malloc(ne);
    uint32_t *scratch = malloc((size_t)ne * 2u * sizeof(uint32_t));
    if (!eb || !win || !scratch || ne64 != ne) {
      free(win); free(scratch); free(good);
      *why = @"cannot allocate shard routing table";
      return NO;
    }
    uint32_t at = 0;
    for (NSUInteger i = 0; i < n; i++)
      for (NSData *k in list[i]->keys) {
        ManEntry e = xn_man_entry_make(k.bytes, (uint32_t)i, list[i]->compact);
        memcpy((uint8_t *)eb.mutableBytes + (size_t)at++ * sizeof e, &e, sizeof e);
      }
    XnManView v = {.head = {.shards = (uint32_t)n, .entries = ne}, .shards = NULL, .entries = eb.bytes};
    uint32_t wins = xn_man_route(&v, good, win, scratch);
    if (wins != ne) {
      at = 0;
      uint64_t superseded = 0;
      for (NSUInteger i = 0; i < n; i++) {
        XNShard *s = list[i];
        NSMutableArray<NSData *> *keep = [NSMutableArray arrayWithCapacity:s->keys.count];
        for (NSData *k in s->keys) if (win[at++]) [keep addObject:k];
        if (good[i]) superseded += s->keys.count - keep.count;
        s->keys = keep;
      }
      if (superseded) {
        dirty = YES;
        say(c, @"[CACHE_REPACK] load: %llu superseded manifest entries dropped (newest shard wins)",
            (unsigned long long)superseded);
      }
    }
    free(win); free(scratch);
  }
  for (NSUInteger i = 0; i < n; i++) {
    XNShard *s = list[i];
    if (!good[i]) { c->st.corrupt_shards++; dirty = YES; continue; }
    if (!s->keys.count) { dirty = YES; continue; }   // R86-25: every key lives in a newer shard
    [c->shards addObject:s];
    for (NSData *k in s->keys) c->where[k] = s;
    if (s->archive) lruTouch(c, s);   // preloaded (hinted or eager); the cache is not shared yet
  }
  free(good);
  BOOL hasValManifest = (d != nil && classifyManifestData(d) == MAN_VAL);
  if (!c->readOnly) {
    // Manifest first: a crash here leaves orphans, never a manifest naming deleted files.
    BOOL ok = !dirty || writeAtomic(c, @"manifest", manifestData(c));
    if (!ok) { c->st.io_errors++; c->readOnly = YES; say(c, @"cache: cannot write the manifest; read only"); }
    else if (!wantVal || hasValManifest) {
      // In validation mode, only sweep orphans when affirmative MANIFEST_MAGIC_VAL was present (never on uninitialized dirs).
      NSMutableSet *keep = [NSMutableSet set];
      for (XNShard *s in c->shards) [keep addObject:shardName(s->rec.sha)];
      int dfd = dup(c->dirFd);
      if (dfd >= 0) {
        if (lseek(dfd, 0, SEEK_SET) < 0 && errno != ESPIPE) {
          close(dfd);
        } else {
          DIR *dp = fdopendir(dfd);
          if (dp) {
            NSMutableArray<NSString *> *sweep = [NSMutableArray array];
            for (;;) {
              errno = 0;
              struct dirent *e = readdir(dp);
              if (!e) break;
              if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
              if (!isCacheArtifactName(e->d_name)) continue;
              NSString *f = [NSFileManager.defaultManager stringWithFileSystemRepresentation:e->d_name length:strlen(e->d_name)];
              if (f && ![keep containsObject:f]) [sweep addObject:f];
            }
            closedir(dp);
            for (NSString *f in sweep) {
              const char *fn = f.fileSystemRepresentation;
              if ([f hasPrefix:@".stage_"]) {
                if (removeStageDirAt(c->dirFd, fn)) c->st.orphans++;
              } else if (unlinkat(c->dirFd, fn, 0) == 0) {
                c->st.orphans++;
              }
            }
          } else {
            close(dfd);
          }
        }
      }
    }
  }
  refreshDisk(c);
  if (c->st.entries && c->st.shard_bytes)
    c->est = MAX((uint64_t)1024, c->st.shard_bytes / c->st.entries);
  trimMirrorDir(c);
  return YES;
}

Cache *cacheOpen(void *device, const CacheConfig *cfg, char why[160]) {
  @autoreleasepool {
    if (!device || !cfg || cfg->version != CACHE_VERSION) { fail(why, @"bad arguments or version"); return NULL; }
    if ((cfg->flags & ~CACHE_KNOWN_FLAGS) != 0) { fail(why, @"unknown cache flags"); return NULL; }
    BOOL wantVal = (cfg->flags & CACHE_SHADER_VALIDATION) != 0;
    BOOL wantRo = (cfg->flags & CACHE_READ_ONLY) != 0;
    int dirFd = -1;
    NSString *resolvedDir = nil;
    if (cfg->dir) {
      NSString *guardWhy = nil;
      BOOL ok = wantVal ? openValidationDir(cfg->dir, wantRo, &dirFd, &resolvedDir, &guardWhy)
                        : openProdDir(cfg->dir, wantRo, &dirFd, &resolvedDir, &guardWhy);
      if (!ok) {
        fail(why, guardWhy);
        return NULL;
      }
    }
    XNCache *c = [XNCache new];
    c->dev = (__bridge id<MTLDevice>)device;
    c->cap = cfg->shard_bytes ? cfg->shard_bytes : 512ull << 20;
    c->sealMax = cfg->seal_entries ? cfg->seal_entries : 256;
    c->flags = cfg->flags; c->log = cfg->log; c->ctx = cfg->ctx; c->speculative = cfg->speculative; c->promoted = cfg->promoted;
    c->est = EST_FIRST; c->dirFd = dirFd; c->lockFd = -1; c->mirrorFd = -1;
    c->readOnly = wantRo;
    c->memo = [NSMutableDictionary dictionary]; c->libs = [NSMutableDictionary dictionary];
    c->where = [NSMutableDictionary dictionary]; c->shards = [NSMutableArray array];
    // open archives are never closed.
    // On macOS 27 Metal 4, [MTLDevice newArchiveWithURL:] uses mapped-if-safe: on internal volumes
    // (including via our external-volume mmap mirror) it mmaps clean file-backed pages (~0 MB malloc /
    // phys_footprint), whereas on external volumes it falls back to dirty NSConcreteData heap memory
    // that Metal permanently pins once any PSO is created from it (so evict+reopen doubles RAM).
    c->lruLock = OS_UNFAIR_LOCK_INIT;
    c->dev.shouldMaximizeConcurrentCompilation = YES;
    NSError *e = nil;
    c->plain = [c->dev newCompilerWithDescriptor:[MTL4CompilerDescriptor new] error:&e];
    if (!c->plain) {
      if (c->dirFd >= 0) { close(c->dirFd); c->dirFd = -1; }
      fail(why, errText(e));
      return NULL;
    }
    pthread_mutex_init(&c->mu, NULL); pthread_mutex_init(&c->io, NULL); pthread_cond_init(&c->cv, NULL);
    c->sealQ = dispatch_queue_create("xnative.cache.seal", DISPATCH_QUEUE_SERIAL);
    // Binaries are only valid for the GPU and OS build that made them; validation caches use an isolated identity.
    char os[64] = {0}; size_t len = sizeof os - 1;
    sysctlbyname("kern.osversion", os, &len, NULL, 0);
    NSString *prodId = [NSString stringWithFormat:@"%@|%@|%s|%d", c->dev.name, c->dev.architecture.name, os, CACHE_VERSION];
    NSString *id_ = wantVal ? [NSString stringWithFormat:@"%@|sv=1", prodId] : prodId;
    CC_SHA256(id_.UTF8String, (CC_LONG)strlen(id_.UTF8String), c->identity);
    if (c->dirFd >= 0 && resolvedDir) {
      c->dir = resolvedDir;
      if (!c->readOnly) {
        c->lockFd = openat(c->dirFd, "lock", O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0644);
        struct stat lsb;
        if (c->lockFd < 0 || fstat(c->lockFd, &lsb) != 0 || !S_ISREG(lsb.st_mode) || flock(c->lockFd, LOCK_EX | LOCK_NB)) {
          if (c->lockFd >= 0) { close(c->lockFd); c->lockFd = -1; }
          c->readOnly = YES;
          say(c, @"cache: another process writes %@; read only", c->dir);
        }
      }
      initMirror(c);
      NSString *loadWhy = nil;
      if (!loadShards(c, &loadWhy)) {
        if (c->mirrorFd >= 0) { close(c->mirrorFd); c->mirrorFd = -1; }
        if (c->lockFd >= 0) { close(c->lockFd); c->lockFd = -1; }
        if (c->dirFd >= 0) { close(c->dirFd); c->dirFd = -1; }
        pthread_mutex_destroy(&c->mu); pthread_mutex_destroy(&c->io); pthread_cond_destroy(&c->cv);
        fail(why, loadWhy ? loadWhy : @"cache isolation check failed");
        return NULL;
      }
    } else c->readOnly = YES;
    c->st.read_only = c->readOnly;
    // R86-25 compact re-pack (default on; XNATIVE_CACHE_REPACK=0 is the kill switch). Never when read only.
    c->rp = xn_repack_cfg(getenv("XNATIVE_CACHE_REPACK"), c->readOnly, wantVal, c->dir != nil);
    c->st.repack_on = (uint32_t)c->rp.enabled;
    if (c->rp.enabled) {
      c->rpSeen = [NSMutableSet set];
      c->rpBuf = [NSMutableArray array];
      c->repackQ = dispatch_queue_create("xnative.cache.repack",
                                         dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0));
    }
    return (Cache *)(void *)CFBridgingRetain(c);
  }
}

// ---- keys ----

static int nameOk(const CacheStage *s) { return s->lib && s->bytes; }
static void hashStage(CC_SHA256_CTX *h, const CacheStage *s) {
  uint8_t sha[32] = {0};
  uint32_t n = 0;
  if (nameOk(s)) {
    CC_SHA256_CTX l; CC_SHA256_Init(&l);
    const uint8_t *p = s->lib; size_t left = s->bytes;
    while (left) { CC_LONG k = (CC_LONG)MIN(left, (size_t)1 << 30); CC_SHA256_Update(&l, p, k); p += k; left -= k; }
    CC_SHA256_Final(sha, &l);
    n = s->name ? (uint32_t)strlen(s->name) + 1 : 0;
  }
  CC_SHA256_Update(h, sha, 32);
  CC_SHA256_Update(h, &n, 4);
  if (n) CC_SHA256_Update(h, s->name, n);
}

// State that cannot affect the pipeline is zeroed, so equal pipelines get equal keys.
static int canon(const CacheDesc *in, CacheDesc *d, BOOL base) {
  *d = *in;
  if (d->kind > CACHE_MESH || d->targets > 8) return 0;
  if (d->kind == CACHE_COMPUTE) {
    if (!nameOk(&d->compute)) return 0;
    CacheDesc z = {.kind = CACHE_COMPUTE, .compute = d->compute, .indirect = !!d->indirect};
    memcpy(z.group, d->group, sizeof z.group);
    *d = z;
    return 1;
  }
  memset(&d->compute, 0, sizeof d->compute);
  if (d->kind == CACHE_RENDER) {
    if (!nameOk(&d->vertex)) return 0;
    memset(&d->object, 0, sizeof d->object); memset(&d->mesh, 0, sizeof d->mesh);
    memset(d->group, 0, sizeof d->group);
  } else {
    if (!nameOk(&d->mesh)) return 0;
    memset(&d->vertex, 0, sizeof d->vertex);
    d->topology = 0;
  }
  if (!d->samples) d->samples = 1;
  d->alpha_to_coverage = !!d->alpha_to_coverage; d->alpha_to_one = !!d->alpha_to_one;
  d->indirect = !!d->indirect;
  for (uint32_t i = 0; i < 8; i++) {
    CacheBlend *b = &d->blend[i];
    if (i >= d->targets || !d->format[i]) { memset(b, 0, sizeof *b); d->format[i] = 0; continue; }
    b->enable = !!b->enable;
    if (!b->enable) { uint8_t m = b->mask; memset(b, 0, sizeof *b); b->mask = m; }
    // The base of a specialization family keeps only which attachments exist.
    if (base) { memset(b, 0, sizeof *b); b->enable = 2; d->format[i] = 1; }
  }
  return 1;
}

// macOS 27+ MTL4ComputePipelineDescriptor scheduling hints.
// Default 0 (Automatic) for both: setting non-zero values alters MTL4ComputePipelineDescriptor and XNCache keys,
// which would miss existing warm scratch/cache .mtl4a shards and trigger a cold recompile of 4,000+ compute PSOs.
// Opt-in for A/B benchmarking or next single precompile:
//   XNATIVE_MTL4_FWD_PROGRESS=0|1|2  (0=Automatic, 1=Weak, 2=SIMDGroupParallel)
//   XNATIVE_MTL4_CONTENTION_RELIEF=0|1 (0=Automatic, 1=None)
static void mtl4ComputeHints(uint32_t *out_fp, uint32_t *out_cr) {
  static _Atomic int g_inited = 0;
  static uint32_t g_fp = 0u, g_cr = 0u;
  if (__builtin_expect(atomic_load_explicit(&g_inited, memory_order_acquire) == 0, 0)) {
    const char *efp = getenv("XNATIVE_MTL4_FWD_PROGRESS");
    const char *ecr = getenv("XNATIVE_MTL4_CONTENTION_RELIEF");
    int fp = (efp && efp[0]) ? atoi(efp) : 0;
    int cr = (ecr && ecr[0]) ? atoi(ecr) : 0;
    uint32_t ufp = (fp >= 0 && fp <= 2) ? (uint32_t)fp : 0u;
    uint32_t ucr = (cr >= 0 && cr <= 1) ? (uint32_t)cr : 0u;
    g_fp = ufp;
    g_cr = ucr;
    if (atomic_exchange_explicit(&g_inited, 1, memory_order_acq_rel) == 0 && (ufp || ucr)) {
      fprintf(stderr, "[CACHE] XNATIVE_MTL4_FWD_PROGRESS=%u XNATIVE_MTL4_CONTENTION_RELIEF=%u (compute PSO hints active)\n",
              ufp, ucr);
    }
  }
  *out_fp = g_fp;
  *out_cr = g_cr;
}

static void keyBytes(uint32_t flags, const CacheDesc *d, BOOL base, uint8_t out[32]) {
  CC_SHA256_CTX h; CC_SHA256_Init(&h);
  uint32_t head[3] = {CACHE_VERSION, base, d->kind};
  CC_SHA256_Update(&h, head, sizeof head);
  const CacheStage *s[5] = {&d->compute, &d->vertex, &d->fragment, &d->object, &d->mesh};
  for (int i = 0; i < 5; i++) hashStage(&h, s[i]);
  CC_SHA256_Update(&h, d->group, sizeof d->group);
  CC_SHA256_Update(&h, d->format, sizeof d->format);
  CC_SHA256_Update(&h, d->blend, sizeof d->blend);
  uint32_t t[7] = {d->targets, d->samples, d->topology, d->mapping, d->alpha_to_coverage, d->alpha_to_one, d->indirect};
  CC_SHA256_Update(&h, t, sizeof t);
  if (flags & CACHE_SHADER_VALIDATION) {
    static const char sv_tag[8] = "XN_SV=1";
    CC_SHA256_Update(&h, sv_tag, sizeof sv_tag);
  }
  if (d->kind == CACHE_COMPUTE) {
    uint32_t fp = 0u, cr = 0u;
    mtl4ComputeHints(&fp, &cr);
    if (fp || cr) {
      uint32_t hints[3] = {0x4D34484Eu, fp, cr}; // "M4HN"
      CC_SHA256_Update(&h, hints, sizeof hints);
    }
  }
  CC_SHA256_Final(out, &h);
}
static NSData *keyOf(const XNCache *c, const CacheDesc *d, BOOL base) {
  NSMutableData *k = [NSMutableData dataWithLength:32];
  keyBytes(c ? c->flags : 0u, d, base, k.mutableBytes);
  return k;
}

int cacheKeyOf(uint32_t flags, const CacheDesc *d, CacheKey *out) {
  CacheDesc n;
  if (!d || !out || !canon(d, &n, NO)) return 0;
  keyBytes(flags, &n, NO, out->b);
  return 1;
}

// ---- descriptors ----

static void libUnlinkLocked(XNCache *c, XNLibNode *n) {
  if (n->prev) n->prev->next = n->next; else if (c->libsHead == n) c->libsHead = n->next;
  if (n->next) n->next->prev = n->prev; else if (c->libsTail == n) c->libsTail = n->prev;
  n->prev = nil; n->next = nil;
}
static void libPushHeadLocked(XNCache *c, XNLibNode *n) {
  n->prev = nil; n->next = c->libsHead;
  if (c->libsHead) c->libsHead->prev = n; else c->libsTail = n;
  c->libsHead = n;
}
static void libTouchLocked(XNCache *c, XNLibNode *n) {
  if (c->libsHead == n) return;
  libUnlinkLocked(c, n);
  libPushHeadLocked(c, n);
}

static MTL4FunctionDescriptor *function(XNCache *c, const CacheStage *s, NSString **why) {
  if (!nameOk(s)) return nil;
  uint8_t sha[32];
  CC_SHA256_CTX h; CC_SHA256_Init(&h);
  const uint8_t *p = s->lib; size_t left = s->bytes;
  while (left) { CC_LONG k = (CC_LONG)MIN(left, (size_t)1 << 30); CC_SHA256_Update(&h, p, k); p += k; left -= k; }
  CC_SHA256_Final(sha, &h);
  NSData *key = [NSData dataWithBytes:sha length:32];
  id<MTLLibrary> lib = nil;
  pthread_mutex_lock(&c->mu);
  XNLibNode *hit = c->libs[key];
  if (hit) {
    libTouchLocked(c, hit);
    lib = hit->lib;
  }
  pthread_mutex_unlock(&c->mu);
  if (!lib) {
    NSError *e = nil;
    dispatch_data_t data = dispatch_data_create(s->lib, s->bytes, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    lib = [c->dev newLibraryWithData:data error:&e];
    data = nil;
    if (!lib) { *why = errText(e); return nil; }
    NSMutableArray<XNLibNode *> *evicted = nil;
    pthread_mutex_lock(&c->mu);
    XNLibNode *ex = c->libs[key];
    if (ex) {
      libTouchLocked(c, ex);
      lib = ex->lib;
    } else {
      XNLibNode *n = [XNLibNode new];
      n->key = key; n->lib = lib; n->bytes = (uint64_t)s->bytes;
      c->libs[key] = n;
      c->libsBytes += n->bytes;
      libPushHeadLocked(c, n);
      while (c->libsTail &&
             (c->libs.count > CACHE_LIB_MAX_ENTRIES || (c->libsBytes > CACHE_LIB_MAX_BYTES && c->libs.count > 1))) {
        XNLibNode *v = c->libsTail;
        libUnlinkLocked(c, v);
        c->libsBytes = c->libsBytes >= v->bytes ? c->libsBytes - v->bytes : 0;
        if (!evicted) evicted = [NSMutableArray array];
        [evicted addObject:v];
        [c->libs removeObjectForKey:v->key];
      }
    }
    pthread_mutex_unlock(&c->mu);
    evicted = nil;
  }
  NSArray<NSString *> *names = lib.functionNames;
  NSString *name = s->name ? @(s->name) : (names.count == 1 ? names[0] : nil);
  if (!name || ![names containsObject:name]) { *why = @"library lacks the entry point, or it is ambiguous"; return nil; }
  MTL4LibraryFunctionDescriptor *f = [MTL4LibraryFunctionDescriptor new];
  f.library = lib; f.name = name;
  return f;
}

static void colors(MTL4RenderPipelineColorAttachmentDescriptorArray *a, const CacheDesc *d, BOOL base) {
  for (uint32_t i = 0; i < d->targets; i++) {
    if (!d->format[i]) continue;
    MTL4RenderPipelineColorAttachmentDescriptor *t = a[i];
    const CacheBlend *b = &d->blend[i];
    if (base) {
      t.pixelFormat = MTLPixelFormatUnspecialized;
      t.blendingState = MTL4BlendStateUnspecialized;
      t.writeMask = MTLColorWriteMaskUnspecialized;
      t.sourceRGBBlendFactor = t.destinationRGBBlendFactor = MTLBlendFactorUnspecialized;
      t.sourceAlphaBlendFactor = t.destinationAlphaBlendFactor = MTLBlendFactorUnspecialized;
      t.rgbBlendOperation = t.alphaBlendOperation = MTLBlendOperationUnspecialized;
      continue;
    }
    t.pixelFormat = (MTLPixelFormat)d->format[i];
    t.writeMask = b->mask;
    if (!b->enable) continue;
    t.blendingState = MTL4BlendStateEnabled;
    t.sourceRGBBlendFactor = b->src_rgb; t.destinationRGBBlendFactor = b->dst_rgb; t.rgbBlendOperation = b->op_rgb;
    t.sourceAlphaBlendFactor = b->src_a; t.destinationAlphaBlendFactor = b->dst_a; t.alphaBlendOperation = b->op_a;
  }
}

static void applyPipelineOptions(XNCache *c, MTL4PipelineDescriptor *p) {
  if (!(c->flags & CACHE_SHADER_VALIDATION)) return;
  MTL4PipelineOptions *opts = [MTL4PipelineOptions new];
  opts.shaderValidation = MTLShaderValidationEnabled;
  p.options = opts;
}

static MTL4PipelineDescriptor *describe(XNCache *c, const CacheDesc *d, BOOL base, NSString **why) {
  MTLSize g = MTLSizeMake(d->group[0], d->group[1], d->group[2]);
  MTL4IndirectCommandBufferSupportState icb =
      d->indirect ? MTL4IndirectCommandBufferSupportStateEnabled : MTL4IndirectCommandBufferSupportStateDisabled;
  *why = nil;
  if (d->kind == CACHE_COMPUTE) {
    MTL4ComputePipelineDescriptor *p = [MTL4ComputePipelineDescriptor new];
    p.computeFunctionDescriptor = function(c, &d->compute, why);
    p.requiredThreadsPerThreadgroup = g;
    p.supportIndirectCommandBuffers = icb;
#if defined(__MAC_27_0) && __MAC_OS_X_VERSION_MAX_ALLOWED >= __MAC_27_0
    if (@available(macOS 27.0, *)) {
      uint32_t fp = 0u, cr = 0u;
      mtl4ComputeHints(&fp, &cr);
      if (fp != 0u && [p respondsToSelector:@selector(setForwardProgressUsage:)])
        p.forwardProgressUsage = (MTLForwardProgressUsage)fp;
      if (cr != 0u && [p respondsToSelector:@selector(setContentionRelief:)])
        p.contentionRelief = (MTLContentionRelief)cr;
    }
#endif
    if (*why) return nil;
    applyPipelineOptions(c, p);
    return p;
  }
  if (d->kind == CACHE_RENDER) {
    MTL4RenderPipelineDescriptor *p = [MTL4RenderPipelineDescriptor new];
    p.vertexFunctionDescriptor = function(c, &d->vertex, why);
    p.fragmentFunctionDescriptor = *why ? nil : function(c, &d->fragment, why);
    p.rasterSampleCount = d->samples;
    p.inputPrimitiveTopology = d->topology;
    p.colorAttachmentMappingState = (MTL4LogicalToPhysicalColorAttachmentMappingState)d->mapping;
    p.alphaToCoverageState = (MTL4AlphaToCoverageState)d->alpha_to_coverage;
    p.alphaToOneState = (MTL4AlphaToOneState)d->alpha_to_one;
    p.supportIndirectCommandBuffers = icb;
    colors(p.colorAttachments, d, base);
    if (*why) return nil;
    applyPipelineOptions(c, p);
    return p;
  }
  MTL4MeshRenderPipelineDescriptor *p = [MTL4MeshRenderPipelineDescriptor new];
  p.meshFunctionDescriptor = function(c, &d->mesh, why);
  p.objectFunctionDescriptor = *why ? nil : function(c, &d->object, why);
  p.fragmentFunctionDescriptor = *why ? nil : function(c, &d->fragment, why);
  p.rasterSampleCount = d->samples;
  p.requiredThreadsPerMeshThreadgroup = g;
  p.colorAttachmentMappingState = (MTL4LogicalToPhysicalColorAttachmentMappingState)d->mapping;
  p.alphaToCoverageState = (MTL4AlphaToCoverageState)d->alpha_to_coverage;
  p.alphaToOneState = (MTL4AlphaToOneState)d->alpha_to_one;
  p.supportIndirectCommandBuffers = icb;
  colors(p.colorAttachments, d, base);
  if (*why) return nil;
  applyPipelineOptions(c, p);
  return p;
}

static id compile(id<MTL4Compiler> comp, MTL4PipelineDescriptor *d, MTL4CompilerTaskOptions *o, NSError **e) {
  if ([d isKindOfClass:MTL4ComputePipelineDescriptor.class])
    return [comp newComputePipelineStateWithDescriptor:(MTL4ComputePipelineDescriptor *)d compilerTaskOptions:o error:e];
  return [comp newRenderPipelineStateWithDescriptor:d compilerTaskOptions:o error:e];
}
// Same lock order as sealing. Remove only mappings still pointing to this
// shard. An orphan is swept on a later writable open, after the manifest.
static void rejectShard(XNCache *c, XNShard *s, NSString *reason) {
  pthread_mutex_lock(&c->io);
  pthread_mutex_lock(&c->mu);
  c->st.corrupt_shards++;
  for (NSData *key in s->keys)
    if (c->where[key] == s) [c->where removeObjectForKey:key];
  [c->shards removeObjectIdenticalTo:s];
  refreshDisk(c);
  NSData *man = c->readOnly ? nil : manifestData(c);
  pthread_mutex_unlock(&c->mu);
  if (man && !writeAtomic(c, @"manifest", man)) {
    pthread_mutex_lock(&c->mu);
    c->st.io_errors++;
    c->ioBad = YES;
    pthread_mutex_unlock(&c->mu);
  }
  pthread_mutex_unlock(&c->io);
  say(c, @"cache: shard %@ %@; its %lu pipelines will be rebuilt", hex(s->rec.sha), reason,
      (unsigned long)s->keys.count);
}

static id lookup(XNCache *c, XNShard *s, MTL4PipelineDescriptor *d, NSError **e, id<MTL4Archive> __strong *usedArch) {
  // Different keys may share the same shard. No global mutex over file
  // reads, hashing, archive creation or Metal pipeline lookup.
  os_unfair_lock_lock(&s->lock);
  NSString *bad = nil;
  if (!s->archive && !s->rejected) {
    bad = openShard(c, s);
    s->rejected = bad != nil;
  }
  id p = nil;
  if (s->archive) {
    if ([d isKindOfClass:MTL4ComputePipelineDescriptor.class])
      p = [s->archive newComputePipelineStateWithDescriptor:(MTL4ComputePipelineDescriptor *)d error:e];
    else
      p = [s->archive newRenderPipelineStateWithDescriptor:d error:e];
    if (p && usedArch) *usedArch = s->archive;   // R86-25: the re-capture looks the binary up in this archive
    lruTouch(c, s);   // s->lock -> lruLock (the only nesting order)
  }
  os_unfair_lock_unlock(&s->lock);
  if (bad) rejectShard(c, s, bad);
  return p;
}

// ---- sealing ----

static XNOpen *newOpen(XNCache *c) {
  MTL4PipelineDataSetSerializerDescriptor *sd = [MTL4PipelineDataSetSerializerDescriptor new];
  sd.configuration = MTL4PipelineDataSetSerializerConfigurationCaptureBinaries;
  MTL4CompilerDescriptor *cd = [MTL4CompilerDescriptor new];
  XNOpen *o = [XNOpen new];
  o->ser = [c->dev newPipelineDataSetSerializerWithDescriptor:sd];
  cd.pipelineDataSetSerializer = o->ser;
  o->comp = [c->dev newCompilerWithDescriptor:cd error:nil];
  o->entries = [NSMutableArray array];
  return o->ser && o->comp ? o : nil;
}

static void drop(XNCache *c, NSUInteger n, BOOL io, NSString *what, BOOL compact) {
  pthread_mutex_lock(&c->mu);
  if (compact) c->st.repack_failed += n;   // R86-25: still served by their sparse shards; queued again next session
  else c->st.unpersisted += n;
  if (io) { c->st.io_errors++; c->ioBad = YES; }
  pthread_mutex_unlock(&c->mu);
  say(c, @"cache: %lu pipelines not saved: %@", (unsigned long)n, what);
}

// io held. Serializes `o`; a file over the cap is split by re-capturing its halves out of the temporary archive.
static void persist(XNCache *c, XNOpen *o) {
  NSArray<XNEntry *> *list = o->entries;
  if (!list.count) return;
  if (c->dirFd < 0) { drop(c, list.count, YES, @"no cache directory fd", o->compact); return; }
  NSString *stageName = [NSString stringWithFormat:@".stage_%@", NSUUID.UUID.UUIDString];
  const char *stageC = stageName.fileSystemRepresentation;
  if (mkdirat(c->dirFd, stageC, 0755) != 0) {
    drop(c, list.count, YES, [NSString stringWithFormat:@"stage mkdir failed: %s", strerror(errno)], o->compact);
    return;
  }
  // macOS MTL4PipelineDataSetSerializer / MTL4Archive only expose URL APIs, not fd-based APIs;
  // anchor staging to a verified O_DIRECTORY|O_NOFOLLOW stageDirFd and derive the URL via F_GETPATH.
  int sfd = openat(c->dirFd, stageC, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  char stageBuf[PATH_MAX] = {0};
  if (sfd < 0 || fcntl(sfd, F_GETPATH, stageBuf) != 0) {
    if (sfd >= 0) close(sfd);
    removeStageDirAt(c->dirFd, stageC);
    drop(c, list.count, YES, @"stage dirfd verification failed", o->compact);
    return;
  }
  NSString *stage = [NSFileManager.defaultManager stringWithFileSystemRepresentation:stageBuf length:strlen(stageBuf)];
  NSError *e = nil;
  NSString *req = [stage stringByAppendingPathComponent:@"shard.mtl4a"];
  BOOL ok = [o->ser serializeAsArchiveAndFlushToURL:[NSURL fileURLWithPath:req] error:&e];
  NSString *leaf = @"shard.mtl4a";
  struct stat sb;
  if (ok && (fstatat(sfd, leaf.fileSystemRepresentation, &sb, AT_SYMLINK_NOFOLLOW) || !S_ISREG(sb.st_mode))) {
    // macOS Metal 4 may rewrite the output extension (e.g. to .metallib); accept the serialized regular file in stage.
    leaf = nil;
    int dupSfd = dup(sfd);
    if (dupSfd >= 0) {
      DIR *dp = fdopendir(dupSfd);
      if (dp) {
        struct dirent *de;
        while ((de = readdir(dp)) != NULL) {
          if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
          if (fstatat(sfd, de->d_name, &sb, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(sb.st_mode) && sb.st_size > 0) {
            leaf = [NSFileManager.defaultManager stringWithFileSystemRepresentation:de->d_name length:strlen(de->d_name)];
            break;
          }
        }
        closedir(dp);
      } else {
        close(dupSfd);
      }
    }
  }
  if (!ok || sfd < 0 || !leaf || fstatat(sfd, leaf.fileSystemRepresentation, &sb, AT_SYMLINK_NOFOLLOW) || !S_ISREG(sb.st_mode)) {
    if (sfd >= 0) close(sfd);
    removeStageDirAt(c->dirFd, stageC);
    drop(c, list.count, YES, errText(e), o->compact);
    return;
  }
  NSString *tmp = [stage stringByAppendingPathComponent:leaf];
  if ((uint64_t)sb.st_size > c->cap) {
    if (list.count == 1) {
      pthread_mutex_lock(&c->mu); c->st.oversize++; pthread_mutex_unlock(&c->mu);
      close(sfd);
      removeStageDirAt(c->dirFd, stageC);
      drop(c, 1, NO, @"one pipeline is larger than the shard cap", o->compact);
      return;
    }
    pthread_mutex_lock(&c->mu); c->st.splits++; pthread_mutex_unlock(&c->mu);
    MTL4CompilerTaskOptions *opt = [MTL4CompilerTaskOptions new];
    id<MTL4Archive> whole = [c->dev newArchiveWithURL:[NSURL fileURLWithPath:tmp] error:&e];
    if (whole) opt.lookupArchives = @[ whole ];
    NSUInteger half = list.count / 2;
    for (int i = 0; i < 2; i++) @autoreleasepool {
      NSArray<XNEntry *> *part = [list subarrayWithRange:i ? NSMakeRange(half, list.count - half) : NSMakeRange(0, half)];
      XNOpen *n = newOpen(c);
      if (!n) { drop(c, part.count, YES, @"no serializer", o->compact); continue; }
      n->compact = o->compact;
      for (XNEntry *en in part) {
        // A compact entry keeps no descriptor (R86-25); xn_repack_shard_full keeps compact shards well under the cap.
        if (en->desc && compile(n->comp, en->desc, opt, &e)) [n->entries addObject:en];
        else drop(c, 1, NO, en->desc ? errText(e) : @"re-pack entry has no descriptor to split", o->compact);
      }
      persist(c, n);
    }
    close(sfd);
    removeStageDirAt(c->dirFd, stageC);
    return;
  }
  XNShard *s = [XNShard new];
  const char *leafC = leaf.fileSystemRepresentation;
  int fd = openat(sfd, leafC, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  BOOL good = fd >= 0 && syncFd(fd);
  if (fd >= 0) close(fd);
  good = good && hashFileAt(sfd, leafC, s->rec.sha, &s->rec.bytes) && s->rec.bytes == (uint64_t)sb.st_size;
  good = good && renameat(sfd, leafC, c->dirFd, shardName(s->rec.sha).fileSystemRepresentation) == 0;
  close(sfd);
  removeStageDirAt(c->dirFd, stageC);
  good = good && syncFd(c->dirFd);
  if (!good) { drop(c, list.count, YES, @"shard write failed", o->compact); return; }
  s->keys = [NSMutableArray array];
  for (XNEntry *en in list) [s->keys addObject:en->key];
  s->compact = o->compact;
  pthread_mutex_lock(&c->mu);
  [c->shards addObject:s];
  if (s->compact) {
    // R86-25: newest wins. The key leaves its sparse shard (which drops out of the manifest once empty) and routes here.
    // This session's pipelines keep the old archive open; the saving starts with the next session.
    for (NSData *k in s->keys) {
      XNShard *old = c->where[k];
      if (old && old != s) [old->keys removeObject:k];
      c->where[k] = s;
    }
    c->st.repack_shards++;
    c->st.repack_packed += list.count;
  } else c->st.sealed++;
  c->est = MAX((uint64_t)1024, (c->est + s->rec.bytes / list.count) / 2);
  refreshDisk(c);
  NSData *man = manifestData(c);
  pthread_mutex_unlock(&c->mu);
  if (!writeAtomic(c, @"manifest", man)) drop(c, list.count, YES, @"manifest write failed", o->compact);
}

// mu held: takes an open shard (c->open or c->openSpec) out of use; caller seals only once inflight reaches 0.
static XNOpen *detachOpen(XNCache *c, XNOpen *__strong *slot) {
  XNOpen *o = *slot;
  *slot = nil;
  if (o) {
    o->closing = YES; c->sealing++;
    if (o->spec && o->inflight) { o->specWait = YES; c->specPending++; }
  }
  return o;
}
static XNOpen *detach(XNCache *c) { return detachOpen(c, &c->open); }
static void seal(XNCache *c, XNOpen *o) {
  pthread_mutex_lock(&c->io);
  @autoreleasepool { persist(c, o); }
  pthread_mutex_unlock(&c->io);
  pthread_mutex_lock(&c->mu);
  c->sealing--;
  pthread_cond_broadcast(&c->cv);
  pthread_mutex_unlock(&c->mu);
}

// ---- R86-25 compact re-pack ----
// About 7 of each opened sparse shard's 64 pipelines are used, and every pipeline built from an archive pins that whole
// archive in memory (macOS 27), so a session opens ~950 shards / 3.6 GiB to serve ~6.8k hits. Each archive hit from a
// sparse shard is re-captured once, in the background, into a dense compact shard: a serializer-bound compiler with
// lookupArchives = the archive that just served the hit copies the binary (the persist() split path does the same), so
// nothing compiles. The manifest then routes the key to the compact shard (newest wins); the sparse shard leaves the
// manifest once all its keys have moved. Hits from compact shards are never queued, so session 2+ does no work.

static uint64_t nowNs(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

// repackQ only. Writes the compact shard being filled.
static void repackSeal(XNCache *c) {
  XNOpen *o = c->rpOpen;
  c->rpOpen = nil;
  if (!o || !o->entries.count) return;
  pthread_mutex_lock(&c->io);
  @autoreleasepool { persist(c, o); }
  pthread_mutex_unlock(&c->io);
}

// repackQ only. Re-captures one batch of hits; never holds mu across a Metal call.
static void repackRun(XNCache *c, NSArray<XNRepackItem *> *items) {
  uint64_t t0 = nowNs();
  uint64_t failed = 0, skipped = 0;
  for (XNRepackItem *it in items) {
    @autoreleasepool {
      pthread_mutex_lock(&c->mu);
      BOOL ro = c->readOnly;
      uint64_t est = c->est;
      pthread_mutex_unlock(&c->mu);
      if (ro || atomic_load_explicit(&c->rpStop, memory_order_acquire)) { skipped++; goto next; }
      if (!c->rpOpen) {
        c->rpOpen = newOpen(c);
        if (c->rpOpen) c->rpOpen->compact = YES;
      }
      if (!c->rpOpen) { failed++; goto next; }
      {
        MTL4CompilerTaskOptions *opt = [MTL4CompilerTaskOptions new];
        opt.lookupArchives = @[ it->arch ];
        NSError *e = nil;
        uint64_t a = nowNs();
        id pso = compile(c->rpOpen->comp, it->desc, opt, &e);
        uint64_t ms = (nowNs() - a) / 1000000ull;
        if (pso) {
          XNEntry *en = [XNEntry new];
          en->key = it->key;   // no descriptor: it would pin the stage libraries until the shard seals
          [c->rpOpen->entries addObject:en];
        } else failed++;
        pso = nil;
        if (xn_repack_slow_trip(&c->rp, &c->rpSlow, ms)) {
          atomic_store_explicit(&c->rpStop, 1, memory_order_release);
          // Immediately release any in-progress serializer and queued descriptors/archives.
          c->rpOpen = nil;
          pthread_mutex_lock(&c->mu);
          if (c->rpBuf.count) {
            NSUInteger dropN = c->rpBuf.count;
            c->st.repack_dropped += dropN;
            c->rpPending -= (uint32_t)MIN((NSUInteger)c->rpPending, dropN);
            [c->rpBuf removeAllObjects];
          }
          pthread_mutex_unlock(&c->mu);
          say(c, @"[CACHE_REPACK] stopped: %u re-captures took >= %u ms (lookup archive misses?)", c->rpSlow, c->rp.slow_ms);
        }
        if (c->rpOpen && xn_repack_shard_full(&c->rp, (uint32_t)c->rpOpen->entries.count, est,
                                              xn_repack_shard_cap(&c->rp, c->cap)))
          repackSeal(c);
      }
    next:
      it->desc = nil;
      it->arch = nil;
    }
  }
  pthread_mutex_lock(&c->mu);
  c->st.repack_failed += failed;
  c->st.repack_dropped += skipped;
  c->rpPending -= (uint32_t)MIN((NSUInteger)c->rpPending, items.count);
  c->rpBlocks--;
  c->rpNs += nowNs() - t0;
  pthread_cond_broadcast(&c->cv);
  pthread_mutex_unlock(&c->mu);
}

// An archive hit (any thread, no lock held). Queues the key once per session if it came from a sparse shard.
static void repackNote(XNCache *c, NSData *key, MTL4PipelineDescriptor *md, XNShard *s, id<MTL4Archive> arch) {
  NSArray<XNRepackItem *> *batch = nil;
  pthread_mutex_lock(&c->mu);
  XnRepackVerdict v = xn_repack_verdict(&c->rp, c->readOnly, atomic_load_explicit(&c->rpStop, memory_order_acquire),
                                        s->compact, [c->rpSeen containsObject:key], c->rpPending);
  if (v == XN_RP_COMPACT) c->st.repack_skipped_compact++;
  else if (v == XN_RP_FULL) c->st.repack_dropped++;
  else if (v == XN_RP_QUEUE) {
    [c->rpSeen addObject:key];
    XNRepackItem *it = [XNRepackItem new];
    it->key = key; it->desc = md; it->arch = arch;
    [c->rpBuf addObject:it];
    c->rpPending++;
    c->st.repack_queued++;
    if (xn_repack_batch_ready(&c->rp, (uint32_t)c->rpBuf.count)) {
      batch = [c->rpBuf copy];
      [c->rpBuf removeAllObjects];
      c->rpBlocks++;
    }
  }
  pthread_mutex_unlock(&c->mu);
  if (batch) dispatch_async(c->repackQ, ^{ repackRun(c, batch); });
}

static void repackLog(XNCache *c, const char *why, BOOL drained) {
  pthread_mutex_lock(&c->mu);
  CacheStats st = c->st;
  uint64_t ms = c->rpNs / 1000000ull;
  pthread_mutex_unlock(&c->mu);
  say(c, @"[CACHE_REPACK] %s on=%u queued=%llu packed=%llu shards=%llu skipped_compact=%llu failed=%llu dropped=%llu ms=%llu drained=%d stop=%d",
      why, st.repack_on, (unsigned long long)st.repack_queued, (unsigned long long)st.repack_packed,
      (unsigned long long)st.repack_shards, (unsigned long long)st.repack_skipped_compact,
      (unsigned long long)st.repack_failed, (unsigned long long)st.repack_dropped, (unsigned long long)ms, (int)drained,
      atomic_load_explicit(&c->rpStop, memory_order_acquire));
}

static int repackFinish(XNCache *c, const char *why) {
  if (!c->rp.enabled || !c->repackQ) return 1;
  NSArray<XNRepackItem *> *rest = nil;
  pthread_mutex_lock(&c->mu);
  c->rpFinished = YES;
  if (c->rpBuf.count) {
    rest = [c->rpBuf copy];
    [c->rpBuf removeAllObjects];
    c->rpBlocks++;
  }
  c->rpBlocks++;   // the final block
  pthread_mutex_unlock(&c->mu);
  if (rest) dispatch_async(c->repackQ, ^{ repackRun(c, rest); });
  dispatch_async(c->repackQ, ^{
    XNOpen *o = c->rpOpen;
    uint32_t n = o ? (uint32_t)o->entries.count : 0u;
    uint32_t dropped = 0;
    if (n && !atomic_load_explicit(&c->rpStop, memory_order_acquire) && xn_repack_final_keep(&c->rp, n)) repackSeal(c);
    else { dropped = n; c->rpOpen = nil; }   // too few for a file (or stopped): those keys stay sparse for a later session
    pthread_mutex_lock(&c->mu);
    c->st.repack_dropped += dropped;
    c->rpBlocks--;
    pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->mu);
  });
  // Bounded: exit never waits more than exit_ms for background re-capture; past it, queued batches are skipped.
  uint64_t deadline = nowNs() + (uint64_t)c->rp.exit_ms * 1000000ull;
  pthread_mutex_lock(&c->mu);
  while (c->rpBlocks) {
    uint64_t t = nowNs();
    if (t >= deadline) break;
    uint64_t left = deadline - t;
    struct timespec ts = {(time_t)(left / 1000000000ull), (long)(left % 1000000000ull)};
    pthread_cond_timedwait_relative_np(&c->cv, &c->mu, &ts);
  }
  BOOL drained = c->rpBlocks == 0;
  pthread_mutex_unlock(&c->mu);
  if (!drained) atomic_store_explicit(&c->rpStop, 1, memory_order_release);
  repackLog(c, why, drained);
  return drained;
}
int cacheRepackFinish(Cache *cache) { return cache ? repackFinish(C_(cache), "exit") : 1; }

static _Atomic uint32_t g_heavy_queued;
uint32_t cacheHeavyQueued(void) { return atomic_load_explicit(&g_heavy_queued, memory_order_relaxed); }

enum { CACHE_HEAVY_MAX = 4 };   // big compiles at once

// Test games that swap shaders wait for their copies and time nothing meanwhile: XNATIVE_CACHE_SPEC_HEAVY=8 lets more of them compile at once (1 to 12, usually 2).
static uint32_t cacheSpecHeavyMax(void) {
  static _Atomic uint32_t v;
  uint32_t n = atomic_load_explicit(&v, memory_order_relaxed);
  if (n) return n;
  const char *e = getenv("XNATIVE_CACHE_SPEC_HEAVY");
  const long x = e ? strtol(e, NULL, 10) : 0;
  n = x >= 1 && x <= 12 ? (uint32_t)x : 2u;
  atomic_store_explicit(&v, n, memory_order_relaxed);
  return n;
}

// Real compiles, for the overlay: under way now (waiting for a slot included), and begun in this session. No lock.
static _Atomic uint32_t g_cold_now;
static _Atomic uint64_t g_cold_begun;
void cacheCompiling(uint32_t *now, uint64_t *begun) {
  *now = atomic_load_explicit(&g_cold_now, memory_order_relaxed);
  *begun = atomic_load_explicit(&g_cold_begun, memory_order_relaxed);
}
static id buildCold1(XNCache *c, NSData *key, MTL4PipelineDescriptor *d, size_t totalBytes, NSString **why);
__attribute__((weak)) uint64_t xnProf3dFrame(void) { return 0; }   // xn_prof.c; tests link without it
static id buildCold(XNCache *c, NSData *key, MTL4PipelineDescriptor *d, size_t totalBytes, NSString **why) {
  const uint64_t nth = atomic_fetch_add_explicit(&g_cold_begun, 1u, memory_order_relaxed) + 1u;
  if (key.length == 32) fprintf(stderr, "[REAL_COMPILE] %llu key=%s kind=%s bytes=%zu%s f3d=%llu\n", (unsigned long long)nth, hex(key.bytes).UTF8String,
                                [d isKindOfClass:MTL4ComputePipelineDescriptor.class] ? "compute" : [d isKindOfClass:MTL4MeshRenderPipelineDescriptor.class] ? "mesh" : "render", totalBytes,
                                c->speculative && c->speculative() ? " ahead" : "", (unsigned long long)xnProf3dFrame());
  else fprintf(stderr, "[REAL_COMPILE] %llu key of %zu bytes f3d=%llu\n", (unsigned long long)nth, (size_t)key.length, (unsigned long long)xnProf3dFrame());
  atomic_fetch_add_explicit(&g_cold_now, 1u, memory_order_relaxed);
  id pso = buildCold1(c, key, d, totalBytes, why);
  atomic_fetch_sub_explicit(&g_cold_now, 1u, memory_order_relaxed);
  return pso;
}
static id buildCold1(XNCache *c, NSData *key, MTL4PipelineDescriptor *d, size_t totalBytes, NSString **why) {
  BOOL heavy = (totalBytes >= 65536u);
  const BOOL spec = c->speculative && c->speculative();   // R85-1c: this thread's compile is speculative
  XNOpen *__strong *slot = spec ? &c->openSpec : &c->open;
  for (int attempt = 0; attempt < 3; attempt++) {
    XNOpen *o = nil, *ready = nil;
    NSError *e = nil;
    pthread_mutex_lock(&c->mu);
    if (heavy) {
      // R86-3 (P2): speculative (idle prewarm) compiles take a heavy slot only while fewer than 2 are held, demand
      // compiles while fewer than 4. A speculative one that a
      // submission starts to wait for while it stands here counts as demand from then on. Only the idle queue is
      // speculative here: hint and specialization builds count as demand and can hold all 4. Scheduling only.
      atomic_fetch_add_explicit(&g_heavy_queued, 1u, memory_order_relaxed);
      cacheHeavyTake(&c->mu, &c->cv, &c->heavyInflight, spec, c->promoted, cacheSpecHeavyMax(), CACHE_HEAVY_MAX);
    }
    if (!c->readOnly) {
      if (!*slot) { *slot = newOpen(c); if (*slot) (*slot)->spec = spec; }
      o = *slot;
      if (o) {
        o->inflight++; o->started++;
        if (o->started >= c->sealMax || (uint64_t)o->started * c->est > c->cap / 4 * 3) detachOpen(c, slot);
      }
    }
    pthread_mutex_unlock(&c->mu);
    uint64_t t0_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    id pso = compile(o ? o->comp : c->plain, d, nil, &e);
    uint64_t dt_ms = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0_ns) / 1000000ull;
    NSString *etxt = pso ? nil : errText(e);
    BOOL xpcDrop = (!pso && etxt && [etxt rangeOfString:@"XPC_ERROR_CONNECTION_INTERRUPTED"].location != NSNotFound);
    pthread_mutex_lock(&c->mu);
    if (heavy) { c->heavyInflight--; atomic_fetch_sub_explicit(&g_heavy_queued, 1u, memory_order_relaxed); }
    if (pso) c->st.compiled++;
    if (pso && spec) c->st.compiled_spec++;
    if (o) {
      if (pso) { XNEntry *en = [XNEntry new]; en->key = key; en->desc = d; [o->entries addObject:en]; }
      o->inflight--;
      if (!o->closing && *slot == o && ((pso && dt_ms >= 1000) || xpcDrop)) detachOpen(c, slot);
      if (o->closing && o->inflight == 0) {
        ready = o;
        if (o->specWait) { o->specWait = NO; c->specPending--; }   // R85-1c: now only the seal I/O remains
      }
    } else if (pso) {
      c->st.unpersisted++;
    }
    pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->mu);
    if (ready) {
      if (c->sealQ) dispatch_async(c->sealQ, ^{ seal(c, ready); });
      else seal(c, ready);
    }
    if (pso) return pso;
    *why = etxt;
    if (!xpcDrop || attempt == 2) return nil;
    say(c, @"cache: MTLCompilerService XPC interrupted (attempt %d/3, bytes=%zu); retrying", attempt + 1, totalBytes);
    usleep((useconds_t)(200000u * (unsigned)(attempt + 1)));
  }
  return nil;
}

static id get(XNCache *c, const CacheDesc *in, BOOL base, BOOL warm, CacheOutcome *out_outcome, NSString **why);

static id produce(XNCache *c, const CacheDesc *d, NSData *key, BOOL base, BOOL warm, CacheOutcome *out_outcome, NSString **why) {
  if (out_outcome) *out_outcome = CACHE_OUTCOME_FAIL;
  MTL4PipelineDescriptor *md = describe(c, d, base, why);
  if (!md) return nil;
  NSError *e = nil;
  // Specializing needs at least one attachment; with none the pipeline is already its own base.
  BOOL any = NO;
  for (int i = 0; i < 8; i++) any |= d->format[i] != 0;
  if (!base && any && (c->flags & CACHE_SPECIALIZE)) {
    if (warm) return nil;
    id<MTLRenderPipelineState> b = get(c, d, YES, NO, NULL, why);
    if (!b) return nil;
    id pso = [c->plain newRenderPipelineStateBySpecializationWithDescriptor:md pipeline:b error:&e];
    if (!pso) *why = errText(e);
    pthread_mutex_lock(&c->mu);
    if (pso) c->st.specialized++;
    pthread_mutex_unlock(&c->mu);
    if (pso && out_outcome) *out_outcome = CACHE_OUTCOME_COMPILED;
    return pso;
  }
  pthread_mutex_lock(&c->mu);
  XNShard *s = c->where[key];
  pthread_mutex_unlock(&c->mu);
  if (s) {
    id<MTL4Archive> arch = nil;
    BOOL wantArch = c->rp.enabled && !s->compact;
    id pso = lookup(c, s, md, &e, wantArch ? &arch : NULL);
    pthread_mutex_lock(&c->mu);
    if (pso) {
      c->st.archive_hits++;
      if (c->rp.enabled && s->compact && !c->readOnly && !atomic_load_explicit(&c->rpStop, memory_order_acquire))
        c->st.repack_skipped_compact++;
    } else c->st.archive_miss++;
    pthread_mutex_unlock(&c->mu);
    if (pso) {
      if (wantArch && arch) repackNote(c, key, md, s, arch);
      if (out_outcome) *out_outcome = CACHE_OUTCOME_ARCHIVE_HIT;
      return pso;
    }
    if (warm) return nil;
    say(c, @"cache: shard %@ lacks a pipeline its manifest lists; compiling", hex(s->rec.sha));
  }
  if (warm) return nil;
  // One line per cold compile: the pipeline key and a digest of each stage's library, so runs can be compared (a key
  // compiled again in a later run means a lost shard; a new key for the same stages means unstable libraries).
  {
    const CacheStage *st[5] = {&d->compute, &d->vertex, &d->fragment, &d->object, &d->mesh};
    NSMutableString *libs = [NSMutableString string];
    for (int i = 0; i < 5; i++) {
      if (!st[i]->lib || !st[i]->bytes) continue;
      uint8_t h[32]; CC_SHA256(st[i]->lib, (CC_LONG)MIN(st[i]->bytes, (size_t)UINT32_MAX), h);
      [libs appendFormat:@" %c=%@/%zu", "cvfom"[i], [hex(h) substringToIndex:12], st[i]->bytes];
    }
    NSMutableString *st8 = [NSMutableString string];
    for (uint32_t i = 0; i < d->targets && i < 8; i++) {
      const CacheBlend *b = &d->blend[i];
      [st8 appendFormat:@" t%u=%u/%u.%u.%u.%u.%u.%u.%u.%u", i, d->format[i], b->enable, b->src_rgb, b->dst_rgb, b->op_rgb, b->src_a, b->dst_a, b->op_a, b->mask];
    }
    say(c, @"cold key=%@ kind=%u%@ g=%u,%u,%u n=%u s=%u top=%u map=%u a2c=%u a21=%u ind=%u%@", [hex(key.bytes) substringToIndex:16], d->kind,
        libs, d->group[0], d->group[1], d->group[2], d->targets, d->samples, d->topology, d->mapping, d->alpha_to_coverage,
        d->alpha_to_one, d->indirect, st8);
  }
  size_t totalBytes = d->compute.bytes + d->vertex.bytes + d->fragment.bytes + d->object.bytes + d->mesh.bytes;
  id pso = buildCold(c, key, md, totalBytes, why);
  if (pso && out_outcome) *out_outcome = CACHE_OUTCOME_COMPILED;
  return pso;
}

// One thread builds a key; the others wait for it.
static id get(XNCache *c, const CacheDesc *in, BOOL base, BOOL warm, CacheOutcome *out_outcome, NSString **why) {
  if (out_outcome) *out_outcome = CACHE_OUTCOME_FAIL;
  CacheDesc d;
  if (!canon(in, &d, base)) { *why = @"descriptor lacks a stage or is out of range"; return nil; }
  NSData *key = keyOf(c, &d, base);
  pthread_mutex_lock(&c->mu);
  if (!base) c->st.requests++;
  XNSlot *s = c->memo[key];
  if (s) {
    BOOL waited = !s->done;
    while (!s->done) pthread_cond_wait(&c->cv, &c->mu);
    if (!base && s->pso) c->st.memory_hits++;
    pthread_mutex_unlock(&c->mu);
    if (out_outcome) *out_outcome = s->pso ? (waited ? CACHE_OUTCOME_WAIT_HIT : CACHE_OUTCOME_MEM_HIT) : CACHE_OUTCOME_FAIL;
    *why = s->why;
    return s->pso;
  }
  s = c->memo[key] = [XNSlot new];
  pthread_mutex_unlock(&c->mu);
  NSString *w = nil;
  CacheOutcome prod_out = CACHE_OUTCOME_FAIL;
  id pso = produce(c, &d, key, base, warm, &prod_out, &w);
  pthread_mutex_lock(&c->mu);
  s->pso = pso; s->why = w; s->done = YES;
  if (!pso) { if (!warm) c->st.failed++; [c->memo removeObjectForKey:key]; }  // let a later call retry
  pthread_cond_broadcast(&c->cv);
  pthread_mutex_unlock(&c->mu);
  if (out_outcome) *out_outcome = pso ? prod_out : CACHE_OUTCOME_FAIL;
  *why = w;
  return pso;
}

void *cachePipelineWarm(Cache *cache, const CacheDesc *d, char why[160]) {
  if (!cache || !d) return NULL;
  @autoreleasepool {
    NSString *w = nil;
    id pso = get(C_(cache), d, NO, YES, NULL, &w);
    if (!pso) fail(why, w ?: @"archive miss");
    return (__bridge void *)pso;
  }
}

void *cachePipelineEx(Cache *cache, const CacheDesc *d, CacheOutcome *out_outcome, char why[160]) {
  if (out_outcome) *out_outcome = CACHE_OUTCOME_FAIL;
  if (!cache || !d) { fail(why, @"bad arguments"); return NULL; }
  @autoreleasepool {
    NSString *w = nil;
    CacheOutcome co = CACHE_OUTCOME_FAIL;
    id pso = get(C_(cache), d, NO, NO, &co, &w);
    if (out_outcome) *out_outcome = pso ? co : CACHE_OUTCOME_FAIL;
    if (!pso) { fail(why, w ? w : @"unknown"); say(C_(cache), @"cache: pipeline failed: %@", w); }
    return (__bridge void *)pso;
  }
}


// R85-1c: wait_spec 0 (cacheFlush): a closed speculative shard whose compile is still running is left to seal when
// that compile ends (its seal is not waited; an _exit meanwhile loses only that shard). cacheClose waits for all.
static int flushImpl(XNCache *c, BOOL wait_spec) {
  if (!c->dir) return 1;
  pthread_mutex_lock(&c->mu);
  XNOpen *o = detach(c);
  XNOpen *os = detachOpen(c, &c->openSpec);
  BOOL sealNow = (o && o->inflight == 0), sealSpecNow = (os && os->inflight == 0);
  pthread_mutex_unlock(&c->mu);
  if (sealNow) seal(c, o);
  if (sealSpecNow) seal(c, os);
  pthread_mutex_lock(&c->mu);
  int late = 0;
  while (c->sealing > (wait_spec ? 0u : c->specPending) && !late) {
    if (wait_spec) { pthread_cond_wait(&c->cv, &c->mu); continue; }
    // Metal can stop responding, so let a pending shard seal later if shutdown makes no progress for ten seconds.
    const struct timespec ten = {.tv_sec = 10};
    late = pthread_cond_timedwait_relative_np(&c->cv, &c->mu, &ten) == ETIMEDOUT;
  }
  if (late) fprintf(stderr, "[CACHE] flush: %u shards still have compiles running after 10 s without news, left\n", c->sealing);
  int ok = !c->ioBad && !c->readOnly && !late;
  c->ioBad = NO;
  pthread_mutex_unlock(&c->mu);
  return ok;
}
int cacheFlush(Cache *cache) { return flushImpl(C_(cache), NO); }

CacheStats cacheStats(Cache *cache) {
  XNCache *c = C_(cache);
  pthread_mutex_lock(&c->mu);
  CacheStats s = c->st;
  s.repack_ms = c->rpNs / 1000000ull;
  pthread_mutex_unlock(&c->mu);
  os_unfair_lock_lock(&c->lruLock);
  s.open_shards = c->openCount;
  s.open_bytes = c->openBytes;
  os_unfair_lock_unlock(&c->lruLock);
  return s;
}

void cacheClose(Cache *cache) {
  if (!cache) return;
  {   // R86-25: bounded re-pack finish, then no re-capture may outlive the cache (it writes through dirFd)
    XNCache *rc = C_(cache);
    if (rc->repackQ) {
      pthread_mutex_lock(&rc->mu);
      BOOL finished = rc->rpFinished;
      pthread_mutex_unlock(&rc->mu);
      if (!finished) repackFinish(rc, "close");
      atomic_store_explicit(&rc->rpStop, 1, memory_order_release);
      dispatch_sync(rc->repackQ, ^{});
    }
  }
  flushImpl(C_(cache), YES);   // R85-1c: no compile may outlive the cache
  XNCache *c = CFBridgingRelease(cache);
  if (c->sealQ) dispatch_sync(c->sealQ, ^{});
  c->libsHead = nil; c->libsTail = nil; c->libsBytes = 0;
  [c->libs removeAllObjects];
  if (c->mirrorFd >= 0) close(c->mirrorFd);
  if (c->lockFd >= 0) close(c->lockFd);
  if (c->dirFd >= 0) close(c->dirFd);
  pthread_mutex_destroy(&c->mu); pthread_mutex_destroy(&c->io); pthread_cond_destroy(&c->cv);
}
