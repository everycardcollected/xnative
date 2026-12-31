// replay.m: replays one captured frame on Metal 4, stops at the first doubt, and helps to find which step differs.
//
// CPU-only modes (never open Metal, safe without GPU lock):
//   xn_replay --check-dir <capture_dir>
//   xn_replay --compare <ref_hashes.tsv> <cand_hashes.tsv> [--unstable <file>] [--overlap]
//   xn_replay --scan-log <log_file>
//   xn_replay --neg [<device-loss.log>]
//   xn_replay --make-synthetic <out_dir>
//   xn_replay --make-synthetic-oob <out_dir>
//
// GPU replay modes (optional lock path via XNATIVE_GPU_LOCK, default <repo>/runs/.gpu.lock):
//   xn_replay <capture_dir> <out_dir> [options]
//     --cache <dir>                 Cache root (<dir>/pipelines normally; <dir>/validate under --validate)
//     --validate                    Isolated validation cache (<cache>/validate/) + explicit MTLShaderValidationEnabled
//     --against <ref_dir_or_tsv>    Fail-closed comparison against reference hashes.tsv
//     --unstable <file>             Explicit reason-required unstable.txt allowlist
//     --stop-after <op_id>          Diagnosis: stop after canonical op_id (qN:sM:lL:oO)
//     --max-barriers                Diagnosis: force full encoder & dispatch barriers (execSetMaxBarriers)
//     --pixel <x,y>                 Diagnosis: trace pixel (x,y) after every pass -> <out_dir>/pixel_trace.tsv
//     --msl <file> --pipe <id> [--stage compute|geometry|pixel] [--metal-flags "..."]
//     --png                         Write tone-mapped PNGs for pass attachments and present
//     --perf [--repeats N]          Timing mode (overlapped, default N=20) -> <out_dir>/perf.json
//     --frame-name <name>           Frame name in perf.json/result.json
//     --git-sha <sha>               Explicit build git SHA for perf.json/result.json
//     --dirty <0|1>                 Explicit dirty flag for perf.json/result.json
//     --machine-fp <fp>             Machine fingerprint override
//     --timeout <sec>               Watchdog timeout (default 300s diagnosis, 900s perf)
//
// No getenv calls. --validate never uses the production cache.
// Exit: 0 on pass; 1 on any mismatch, capture refusal, runtime/GPU error, or failed negative control.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <ImageIO/ImageIO.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CommonCrypto/CommonDigest.h>

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>
#if defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#endif

extern char **environ;

#include "exec.h"
#include "exec_dev.h"
#include "xn_observer.h"
#include "xn_observer_hub.h"
#include "xn_plan_digest.h"
#include "mem.h"
#include "tex.h"
#include "fcap.h"
#include "fcap_msaa.h"
#include "fcap_cmp.h"
#include "capture.h"

// Globals & watchdog

static const char *g_phase = "init";
static _Atomic uint32_t g_faults = 0;
static char g_first_fault[320];

static void watchdogHandler(int sig) {
  (void)sig;
  const char msg[] = "xn_replay FAIL: watchdog timeout\n";
  (void)!write(2, msg, sizeof(msg) - 1u);
  _exit(1);
}

static _Atomic uint32_t g_failed_tickets = 0;
static _Atomic uint32_t g_val_stderr_faults = 0;
static char g_first_val_fault[256] = {0};

typedef struct {
  int active;
  int read_fd;
  int saved_stderr;
  int saved_flags;
  int saved_nonblock_set;
  int fwd_enabled;
  pthread_t thr;
} ValStderrWatcher;

// Environment lookup without getenv, and the guard that only one program uses the GPU

static const char *envLookup(const char *key) {
  if (!key || !environ) return NULL;
  size_t klen = strlen(key);
  for (char **ep = environ; *ep; ep++) {
    if (strncmp(*ep, key, klen) == 0 && (*ep)[klen] == '=') {
      return *ep + klen + 1u;
    }
  }
  return NULL;
}

static int checkGpuLeaseHeld(char why[320]) {
  const char *held = envLookup("XN_GPU_LEASE_HELD");
  if (!held || strcmp(held, "1") != 0) {
    snprintf(why, 320,
             "refusing GPU replay without active ./xn gpu lease (XN_GPU_LEASE_HELD != 1)");
    return 0;
  }
  const char *lock_env = envLookup("XNATIVE_GPU_LOCK");
  char repo_lock[PATH_MAX] = "";
  const char *kLockPath = (lock_env && *lock_env) ? lock_env : "runs/.gpu.lock";
  (void)repo_lock;
  int lfd = open(kLockPath, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (lfd < 0) {
    snprintf(why, 320,
             "refusing GPU replay: cannot open %s (%s); run under ./xn gpu",
             kLockPath, strerror(errno));
    return 0;
  }
  struct stat lst;
  if (fstat(lfd, &lst) != 0 || !S_ISREG(lst.st_mode)) {
    close(lfd);
    snprintf(why, 320, "refusing GPU replay: %s is not a regular file", kLockPath);
    return 0;
  }
  int frc = flock(lfd, LOCK_EX | LOCK_NB);
  if (frc == 0) {
    (void)flock(lfd, LOCK_UN);
    close(lfd);
    snprintf(why, 320,
             "refusing GPU replay: %s is not held by an active ./xn gpu lease",
             kLockPath);
    return 0;
  }
  int fe = errno;
  close(lfd);
  if (fe != EWOULDBLOCK && fe != EAGAIN) {
    snprintf(why, 320, "refusing GPU replay: flock probe on %s failed (%s)",
             kLockPath, strerror(fe));
    return 0;
  }
  return 1;
}

typedef struct {
  const char *key;
  const char *val;
} ValEnvSpec;

static const ValEnvSpec kValidateEnvs[] = {
  {"MTL_DEBUG_LAYER", "1"},
  {"MTL_SHADER_VALIDATION", "1"},
  {"MTL_SHADER_VALIDATION_DEFAULT_STATE", "none"},
  {"MTL_SHADER_VALIDATION_ENABLE_ERROR_REPORTING", "1"},
  {"MTL_SHADER_VALIDATION_REPORT_TO_STDERR", "1"},
  {"MTL_SHADER_VALIDATION_FAIL_MODE", "zerofill"},
  {"MTL_SHADER_VALIDATION_ABORT_ON_FAULT", "0"},
};

static int verifyValidateEnvsActive(char why[320]) {
  for (size_t i = 0; i < sizeof(kValidateEnvs) / sizeof(kValidateEnvs[0]); i++) {
    const char *got = envLookup(kValidateEnvs[i].key);
    if (!got || strcmp(got, kValidateEnvs[i].val) != 0) {
      snprintf(why, 320,
               "required Metal validation env %s='%s' is not active (got '%s')",
               kValidateEnvs[i].key, kValidateEnvs[i].val, got ? got : "<unset>");
      return 0;
    }
  }
  return 1;
}

// Atomic output through temp files, opened with O_NOFOLLOW

static _Atomic uint64_t g_atomic_tmp_nonce = 0;

static int fsyncParentDirPath(const char *path) {
  char dir[PATH_MAX];
  const char *sl = strrchr(path, '/');
  if (!sl) snprintf(dir, sizeof(dir), ".");
  else if (sl == path) snprintf(dir, sizeof(dir), "/");
  else {
    size_t dlen = (size_t)(sl - path);
    if (dlen >= sizeof(dir)) return 0;
    memcpy(dir, path, dlen);
    dir[dlen] = '\0';
  }
  int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (dfd < 0) return 0;
  int ok = 1;
  while (fsync(dfd) != 0) {
    if (errno == EINTR) continue;
    ok = 0;
    break;
  }
  if (close(dfd) != 0) ok = 0;
  return ok;
}

static FILE *openAtomicTempFile(const char *final_path, char tmp_path[PATH_MAX], char why[320]) {
  struct stat st;
  if (lstat(final_path, &st) == 0 && S_ISLNK(st.st_mode)) {
    snprintf(why, 320, "refusing to overwrite symlink %s", final_path);
    return NULL;
  }
  uint64_t nonce = atomic_fetch_add_explicit(&g_atomic_tmp_nonce, 1u, memory_order_relaxed) + 1u;
  int n = snprintf(tmp_path, PATH_MAX, "%s.tmp.%ld.%llu",
                   final_path, (long)getpid(), (unsigned long long)nonce);
  if (n <= 0 || (size_t)n >= PATH_MAX) {
    snprintf(why, 320, "atomic temp path too long for %s", final_path);
    return NULL;
  }
  int fd = open(tmp_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
  if (fd < 0) {
    snprintf(why, 320, "open %s failed: %s", tmp_path, strerror(errno));
    return NULL;
  }
  FILE *fp = fdopen(fd, "w");
  if (!fp) {
    int e = errno;
    close(fd);
    unlink(tmp_path);
    snprintf(why, 320, "fdopen %s failed: %s", tmp_path, strerror(e));
    return NULL;
  }
  return fp;
}

static int commitAtomicTempFile(FILE **fp_ptr, const char *tmp_path, const char *final_path, char why[320]) {
  if (!fp_ptr || !*fp_ptr) return 1;
  FILE *fp = *fp_ptr;
  *fp_ptr = NULL;
  int werr = (fflush(fp) != 0 || ferror(fp));
  if (!werr) {
    while (fsync(fileno(fp)) != 0) {
      if (errno == EINTR) continue;
      werr = 1;
      break;
    }
  }
  if (fclose(fp) != 0) werr = 1;
  if (werr) {
    unlink(tmp_path);
    snprintf(why, 320, "write/fsync failed for %s", final_path);
    return 0;
  }
  struct stat st;
  if (lstat(final_path, &st) == 0 && S_ISLNK(st.st_mode)) {
    unlink(tmp_path);
    snprintf(why, 320, "refusing to rename over symlink %s", final_path);
    return 0;
  }
  if (rename(tmp_path, final_path) != 0) {
    int e = errno;
    unlink(tmp_path);
    snprintf(why, 320, "rename %s -> %s failed: %s", tmp_path, final_path, strerror(e));
    return 0;
  }
  if (!fsyncParentDirPath(final_path)) {
    snprintf(why, 320, "fsync parent dir failed for %s", final_path);
    return 0;
  }
  return 1;
}

static void abortAtomicTempFile(FILE **fp_ptr, char tmp_path[PATH_MAX]) {
  if (fp_ptr && *fp_ptr) {
    fclose(*fp_ptr);
    *fp_ptr = NULL;
  }
  if (tmp_path && tmp_path[0]) {
    unlink(tmp_path);
    tmp_path[0] = '\0';
  }
}

static int writeBytesAtomicNoFollow(const char *final_path, const void *bytes, size_t len, char why[320]) {
  char tmp[PATH_MAX];
  FILE *fp = openAtomicTempFile(final_path, tmp, why);
  if (!fp) return 0;
  if (len > 0u && fwrite(bytes, 1u, len, fp) != len) {
    abortAtomicTempFile(&fp, tmp);
    snprintf(why, 320, "short write for %s", final_path);
    return 0;
  }
  return commitAtomicTempFile(&fp, tmp, final_path, why);
}

static int lineIsBenignMetalBanner(const char *line) {
  if (!line || !line[0]) return 0;
  size_t len = strlen(line);
  while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == '\n' ||
                     line[len - 1] == ' ' || line[len - 1] == '\t')) {
    len--;
  }
  static const char *const kBanners[] = {
    "Metal API Validation Enabled",
    "Metal GPU Validation Enabled",
    "Metal Shader Validation Enabled",
  };
  for (size_t i = 0; i < sizeof(kBanners) / sizeof(kBanners[0]); i++) {
    size_t blen = strlen(kBanners[i]);
    if (len == blen && memcmp(line, kBanners[i], blen) == 0) return 1;
    if (len > blen + 2u &&
        line[len - blen - 2u] == ']' &&
        line[len - blen - 1u] == ' ' &&
        memcmp(line + (len - blen), kBanners[i], blen) == 0) {
      return 1;
    }
  }
  return 0;
}

static int lineIsShaderValidationFault(const char *line) {
  if (!line || !line[0]) return 0;
  // Never match our own xn_replay diagnostic lines, cache cold logs, or Metal's startup banners.
  if (strncmp(line, "xn_replay", 9) == 0 || strncmp(line, "[CACHE]", 7) == 0) return 0;
  if (lineIsBenignMetalBanner(line)) return 0;
  static const char *const kNeedles[] = {
    "invalid metal usage:",
    "error detected in ",
    "invalid store in",
    "invalid load in",
    "invalid atomic",
    "out-of-bounds",
    "out of bounds",
    "invalid threadgroup",
    "invalid device",
    "invalid memory",
    "invalid buffer",
    "invalid texture",
    "null texture",
    "shader validation",
    "threadgroup memory access",
    "device memory access",
    "global memory access",
    "mtl_debug_layer",
    "failed assertion",
    "validation failed",
    "api validation",
  };
  for (size_t i = 0; i < sizeof(kNeedles) / sizeof(kNeedles[0]); i++) {
    if (strcasestr(line, kNeedles[i]) != NULL) return 1;
  }
  return 0;
}

static void *valStderrLoop(void *arg) {
  ValStderrWatcher *w = (ValStderrWatcher *)arg;
  char buf[4096];
  char line[1024];
  size_t lpos = 0;
  int fwd_broken = !w->fwd_enabled;
  for (;;) {
    ssize_t n = read(w->read_fd, buf, sizeof(buf));
    if (n <= 0) {
      if (n < 0 && errno == EINTR) continue;
      break;
    }
    // Forward verbatim to real stderr via non-blocking bounded chunks (<= PIPE_BUF)
    // so a stalled stderr consumer can never block pipe draining or pthread_join.
    if (!fwd_broken) {
      size_t off = 0;
      while (off < (size_t)n) {
        size_t chunk = (size_t)n - off;
        if (chunk > 512u) chunk = 512u;
        struct pollfd pfd = {.fd = w->saved_stderr, .events = POLLOUT, .revents = 0};
        int pr = poll(&pfd, 1, 50);
        if (pr <= 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
          if (pr < 0 && errno == EINTR) continue;
          fwd_broken = 1;
          break;
        }
        ssize_t wr = write(w->saved_stderr, buf + off, chunk);
        if (wr <= 0) {
          if (wr < 0 && errno == EINTR) continue;
          // Non-blocking fd backed up even after poll(POLLOUT) -> stop forwarding, keep draining.
          fwd_broken = 1;
          break;
        }
        off += (size_t)wr;
      }
    }
    for (ssize_t i = 0; i < n; i++) {
      char ch = buf[i];
      if (ch == '\n' || lpos + 1u >= sizeof(line)) {
        line[lpos] = '\0';
        if (lineIsShaderValidationFault(line)) {
          if (atomic_fetch_add_explicit(&g_val_stderr_faults, 1u, memory_order_acq_rel) == 0u) {
            snprintf(g_first_val_fault, sizeof(g_first_val_fault), "%s", line);
          }
        }
        lpos = 0;
      } else if (ch != '\r') {
        line[lpos++] = ch;
      }
    }
  }
  if (lpos > 0) {
    line[lpos] = '\0';
    if (lineIsShaderValidationFault(line)) {
      if (atomic_fetch_add_explicit(&g_val_stderr_faults, 1u, memory_order_acq_rel) == 0u) {
        snprintf(g_first_val_fault, sizeof(g_first_val_fault), "%s", line);
      }
    }
  }
  return NULL;
}

static int startValStderrWatcher(ValStderrWatcher *w) {
  memset(w, 0, sizeof(*w));
  w->read_fd = -1;
  w->saved_stderr = -1;
  fflush(stderr);
  int pfd[2] = {-1, -1};
  if (pipe(pfd) != 0) return 0;
  (void)fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
  (void)fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
  int saved = dup(STDERR_FILENO);
  if (saved < 0) {
    close(pfd[0]); close(pfd[1]);
    return 0;
  }
  (void)fcntl(saved, F_SETFD, FD_CLOEXEC);
  if (dup2(pfd[1], STDERR_FILENO) < 0) {
    close(saved); close(pfd[0]); close(pfd[1]);
    return 0;
  }
  close(pfd[1]);
  w->read_fd = pfd[0];
  w->saved_stderr = saved;
  w->saved_flags = fcntl(saved, F_GETFL);
  w->saved_nonblock_set = 0;
  w->fwd_enabled = 0;
  if (w->saved_flags >= 0) {
    if (w->saved_flags & O_NONBLOCK) {
      w->fwd_enabled = 1;
    } else if (fcntl(saved, F_SETFL, w->saved_flags | O_NONBLOCK) == 0) {
      w->saved_nonblock_set = 1;
      w->fwd_enabled = 1;
    }
  }
  if (pthread_create(&w->thr, NULL, valStderrLoop, w) != 0) {
    if (w->saved_nonblock_set && w->saved_flags >= 0) {
      (void)fcntl(w->saved_stderr, F_SETFL, w->saved_flags);
    }
    dup2(w->saved_stderr, STDERR_FILENO);
    close(w->saved_stderr);
    close(w->read_fd);
    w->read_fd = -1;
    w->saved_stderr = -1;
    w->saved_nonblock_set = 0;
    return 0;
  }
  w->active = 1;
  return 1;
}

static void stopValStderrWatcher(ValStderrWatcher *w) {
  if (!w || !w->active) return;
  fflush(stderr);
  // Restore real stderr first (closes the pipe write end at STDERR_FILENO -> EOF to reader thread),
  // while keeping w->saved_stderr open until pthread_join completes.
  dup2(w->saved_stderr, STDERR_FILENO);
  pthread_join(w->thr, NULL);
  if (w->saved_nonblock_set && w->saved_flags >= 0) {
    (void)fcntl(w->saved_stderr, F_SETFL, w->saved_flags);
  }
  close(w->read_fd);
  close(w->saved_stderr);
  w->read_fd = -1;
  w->saved_stderr = -1;
  w->saved_nonblock_set = 0;
  w->active = 0;
}

static void onExecEnded(void *ctx, uint64_t ticket, int failed) {
  (void)ctx;
  if (failed) {
    atomic_fetch_add_explicit(&g_failed_tickets, 1u, memory_order_acq_rel);
    if (atomic_fetch_add_explicit(&g_faults, 1u, memory_order_acq_rel) == 0u) {
      snprintf(g_first_fault, sizeof(g_first_fault), "gpu-ticket-failed: ticket=%llu",
               (unsigned long long)ticket);
    }
    fprintf(stderr, "xn_replay: GPU TICKET FAILED ticket=%llu\n", (unsigned long long)ticket);
  }
}

static void onExecFault(void *ctx, const char *name, const char *detail) {
  (void)ctx;
  if (atomic_fetch_add_explicit(&g_faults, 1u, memory_order_acq_rel) == 0u) {
    snprintf(g_first_fault, sizeof(g_first_fault), "%s: %s",
             name ? name : "fault", detail ? detail : "");
  }
  fprintf(stderr, "xn_replay: EXEC FAULT [%s] %s\n",
          name ? name : "fault", detail ? detail : "");
}

static double nowSec(void) {
  return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9;
}

static uint32_t mipDim(uint32_t v, uint32_t lv) {
  uint32_t d = (lv < 32u) ? (v >> lv) : 0u;
  return d ? d : 1u;
}

static void sha256Hw(const void *data, size_t len, FcapHash *out) {
  CC_SHA256_CTX ctx;
  CC_SHA256_Init(&ctx);
  const uint8_t *p = (const uint8_t *)data;
  size_t rem = len;
  while (rem > 0) {
    CC_LONG chunk = (rem > (size_t)UINT32_MAX) ? UINT32_MAX : (CC_LONG)rem;
    CC_SHA256_Update(&ctx, p, chunk);
    p += chunk;
    rem -= chunk;
  }
  CC_SHA256_Final(out->b, &ctx);
}

_Static_assert((MEM_PAGE % 32u) == 0u, "MEM_PAGE must be a multiple of 32 bytes");

static uint64_t crc32Page(const void *page) {
#if defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
  const uint8_t *p = (const uint8_t *)page;
  uint32_t c0 = 0xffffffffu, c1 = 0x12345678u, c2 = 0x9abcdef0u, c3 = 0x0fedcba9u;
  for (size_t off = 0; off < MEM_PAGE; off += 32u) {
    uint64_t w0, w1, w2, w3;
    memcpy(&w0, p + off,       8u);
    memcpy(&w1, p + off + 8u,  8u);
    memcpy(&w2, p + off + 16u, 8u);
    memcpy(&w3, p + off + 24u, 8u);
    c0 = __crc32cd(c0, w0);
    c1 = __crc32cd(c1, w1);
    c2 = __crc32cd(c2, w2);
    c3 = __crc32cd(c3, w3);
  }
  uint32_t hi = __crc32cd(c0, (uint64_t)c2);
  uint32_t lo = __crc32cd(c1, (uint64_t)c3);
  return ((uint64_t)hi << 32) | (uint64_t)lo;
#else
  return (uint64_t)crc32(0u, (const Bytef *)page, (uInt)MEM_PAGE);
#endif
}

static int ensureDir(const char *path) {
  if (!path || !path[0]) return 0;
  struct stat st;
  if (stat(path, &st) == 0) return S_ISDIR(st.st_mode);
  if (mkdir(path, 0755) == 0) return 1;
  return (errno == EEXIST && stat(path, &st) == 0 && S_ISDIR(st.st_mode));
}

// Metal compiler helper (for --msl and --make-synthetic*; zero getenv)

static NSString *findMetalCompiler(void) {
  glob_t g;
  memset(&g, 0, sizeof(g));
  NSString *found = nil;
  if (glob("/var/run/com.apple.security.cryptexd/mnt/com.apple.MobileAsset.MetalToolchain*/Metal.xctoolchain/usr/bin/metal",
           0, NULL, &g) == 0 && g.gl_pathc > 0) {
    found = @(g.gl_pathv[g.gl_pathc - 1]);
  }
  globfree(&g);
  if (found) return found;
  NSArray<NSString *> *cands = @[
    @"/Applications/Xcode-27.1.0.app/Contents/Developer/Toolchains/XcodeDefault.xctoolchain/usr/bin/metal",
    @"/Applications/Xcode.app/Contents/Developer/Toolchains/XcodeDefault.xctoolchain/usr/bin/metal",
    @"/usr/bin/xcrun"
  ];
  for (NSString *p in cands) {
    if (access(p.UTF8String, X_OK) == 0) return p;
  }
  return nil;
}

static NSString *metalCompilerVersionBanner(NSString *tool) {
  static NSString *cached_banner = nil;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    NSTask *task = [NSTask new];
    task.executableURL = [NSURL fileURLWithPath:tool];
    task.arguments = [tool hasSuffix:@"/xcrun"]
      ? @[@"--sdk", @"macosx", @"metal", @"--version"]
      : @[@"--version"];
    NSPipe *op = [NSPipe pipe];
    NSPipe *ep = [NSPipe pipe];
    task.standardOutput = op;
    task.standardError = ep;
    NSError *err = nil;
    if ([task launchAndReturnError:&err]) {
      NSData *od = [op.fileHandleForReading readDataToEndOfFile];
      NSData *ed = [ep.fileHandleForReading readDataToEndOfFile];
      [task waitUntilExit];
      if (task.terminationStatus == 0) {
        NSString *s = [[NSString alloc] initWithData:(od.length ? od : ed) encoding:NSUTF8StringEncoding];
        if (s.length > 0 && [s containsString:@"Metal"]) {
          cached_banner = [s stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
        }
      }
    }
  });
  return cached_banner;
}

static int validReplayMetallib(NSData *lib) {
  if (!lib || lib.length < 88u) return 0;
  const uint8_t *b = (const uint8_t *)lib.bytes;
  if (memcmp(b, "MTLB", 4) != 0) return 0;
  uint64_t hdr_size = 0;
  memcpy(&hdr_size, b + 16, sizeof(hdr_size));
  return hdr_size == (uint64_t)lib.length;
}

static int writeAllFdNoSigpipe(int fd, const uint8_t *p, size_t n) {
  size_t off = 0;
  while (off < n) {
    ssize_t w = write(fd, p + off, n - off);
    if (w > 0) {
      off += (size_t)w;
    } else if (w < 0 && errno == EINTR) {
      continue;
    } else {
      return 0;
    }
  }
  return 1;
}

static NSData *compileMslTextCached(NSData *text, NSString *flags, const char *tag,
                                    const char *metallib_cache_dir, int *out_disk_hit, char why[320]) {
  if (out_disk_hit) *out_disk_hit = 0;
  NSString *tool = findMetalCompiler();
  if (!tool) {
    snprintf(why, 320, "Metal compiler not found");
    return nil;
  }

  // Deterministic disk cache key: tool version banner + flags + MSL text.
  char cache_path[PATH_MAX] = {0};
  if (metallib_cache_dir && metallib_cache_dir[0]) {
    NSString *banner = metalCompilerVersionBanner(tool);
    if (banner.length > 0) {
      CC_SHA256_CTX h;
      CC_SHA256_Init(&h);
      static const char kDom[] = "xn_replay_ml_v1";
      CC_SHA256_Update(&h, kDom, (CC_LONG)sizeof(kDom));
      NSData *bd = [banner dataUsingEncoding:NSUTF8StringEncoding];
      if (bd.length > 0) CC_SHA256_Update(&h, bd.bytes, (CC_LONG)bd.length);
      uint8_t sep = 0;
      CC_SHA256_Update(&h, &sep, 1);
      if (flags.length > 0) {
        NSData *fd = [flags dataUsingEncoding:NSUTF8StringEncoding];
        if (fd.length > 0) CC_SHA256_Update(&h, fd.bytes, (CC_LONG)fd.length);
      }
      CC_SHA256_Update(&h, &sep, 1);
      const uint8_t *tp = (const uint8_t *)text.bytes;
      size_t rem = text.length;
      while (rem > 0) {
        CC_LONG chunk = (rem > (size_t)UINT32_MAX) ? UINT32_MAX : (CC_LONG)rem;
        CC_SHA256_Update(&h, tp, chunk);
        tp += chunk;
        rem -= chunk;
      }
      uint8_t dig[32];
      CC_SHA256_Final(dig, &h);
      char hex[65];
      static const char kHex[] = "0123456789abcdef";
      for (int i = 0; i < 32; i++) {
        hex[2 * i] = kHex[dig[i] >> 4];
        hex[2 * i + 1] = kHex[dig[i] & 15];
      }
      hex[64] = '\0';
      int wr = snprintf(cache_path, sizeof(cache_path), "%s/%s.metallib", metallib_cache_dir, hex);
      if (wr > 0 && (size_t)wr < sizeof(cache_path)) {
        NSData *hit = [NSData dataWithContentsOfFile:@(cache_path)];
        if (validReplayMetallib(hit)) {
          if (out_disk_hit) *out_disk_hit = 1;
          return hit;
        }
      } else {
        cache_path[0] = '\0';
      }
    }
  }

  // Compile via stdin ("-") with fixed relative output name "lib.metallib" inside a private temp dir
  // so no random temp path leaks into the metallib bytes (matching metal.c for archive hits).
  char tmp_tmpl[PATH_MAX];
  NSString *tmp_base = NSTemporaryDirectory();
  if (!tmp_base || tmp_base.length == 0) tmp_base = @"/tmp";
  int twr = snprintf(tmp_tmpl, sizeof(tmp_tmpl), "%s/xn_rep_XXXXXX", tmp_base.UTF8String);
  if (twr <= 0 || (size_t)twr >= sizeof(tmp_tmpl) || !mkdtemp(tmp_tmpl)) {
    snprintf(why, 320, "mkdtemp failed for %s: %s", tag, strerror(errno));
    return nil;
  }
  char out_path[PATH_MAX];
  snprintf(out_path, sizeof(out_path), "%s/lib.metallib", tmp_tmpl);

  NSMutableArray<NSString *> *args = [NSMutableArray array];
  if ([tool hasSuffix:@"/xcrun"]) {
    [args addObjectsFromArray:@[@"--sdk", @"macosx", @"metal"]];
  }
  [args addObjectsFromArray:@[@"-x", @"metal", @"-std=metal4.0", @"-fbracket-depth=4096", @"-w"]];
  if (flags.length > 0) {
    for (NSString *tok in [flags componentsSeparatedByCharactersInSet:[NSCharacterSet whitespaceCharacterSet]]) {
      if (tok.length > 0) [args addObject:tok];
    }
  }
  [args addObjectsFromArray:@[@"-", @"-o", @"lib.metallib"]];

  NSTask *task = [NSTask new];
  task.executableURL = [NSURL fileURLWithPath:tool];
  task.currentDirectoryURL = [NSURL fileURLWithPath:@(tmp_tmpl)];
  task.arguments = args;
  NSPipe *ip = [NSPipe pipe];
  NSPipe *ep = [NSPipe pipe];
  task.standardInput = ip;
  task.standardError = ep;
  NSError *err = nil;
  if (![task launchAndReturnError:&err]) {
    rmdir(tmp_tmpl);
    snprintf(why, 320, "launch %s failed: %s", tool.UTF8String, err.localizedDescription.UTF8String);
    return nil;
  }
  // Close child-side read end in parent so writer gets EPIPE immediately if metal exits early.
  [ip.fileHandleForReading closeFile];
  int wfd = dup(ip.fileHandleForWriting.fileDescriptor);
  [ip.fileHandleForWriting closeFile];
  if (wfd >= 0) {
    (void)fcntl(wfd, F_SETNOSIGPIPE, 1);
  }
  dispatch_semaphore_t wdone = dispatch_semaphore_create(0);
  NSData *text_copy = text;
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    if (wfd >= 0) {
      if (text_copy.length > 0) {
        (void)writeAllFdNoSigpipe(wfd, (const uint8_t *)text_copy.bytes, text_copy.length);
      }
      close(wfd);
    }
    dispatch_semaphore_signal(wdone);
  });

  NSData *ed = [ep.fileHandleForReading readDataToEndOfFile];
  [task waitUntilExit];
  dispatch_semaphore_wait(wdone, DISPATCH_TIME_FOREVER);

  if (task.terminationStatus != 0) {
    unlink(out_path);
    rmdir(tmp_tmpl);
    snprintf(why, 320, "metal %s exit %d: %.*s", tag, task.terminationStatus,
             (int)(ed.length > 220u ? 220u : ed.length), (const char *)ed.bytes);
    return nil;
  }
  NSData *lib = [NSData dataWithContentsOfFile:@(out_path)];
  unlink(out_path);
  rmdir(tmp_tmpl);
  if (!validReplayMetallib(lib)) {
    snprintf(why, 320, "metal %s produced invalid/empty metallib (%zu B)", tag, (size_t)lib.length);
    return nil;
  }

  if (cache_path[0]) {
    (void)mkdir(metallib_cache_dir, 0755);
    char tmp_cache[PATH_MAX];
    int cwr = snprintf(tmp_cache, sizeof(tmp_cache), "%s/.tmp_%d_%u.metallib",
                       metallib_cache_dir, (int)getpid(), arc4random());
    if (cwr > 0 && (size_t)cwr < sizeof(tmp_cache)) {
      int fd = open(tmp_cache, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
      if (fd >= 0) {
        int wok = writeAllFdNoSigpipe(fd, (const uint8_t *)lib.bytes, lib.length);
        int cok = (close(fd) == 0);
        if (wok && cok) {
          if (rename(tmp_cache, cache_path) != 0) unlink(tmp_cache);
        } else {
          unlink(tmp_cache);
        }
      }
    }
  }
  return lib;
}

static NSData *compileMslText(NSData *text, NSString *flags, const char *tag, char why[320]) {
  return compileMslTextCached(text, flags, tag, NULL, NULL, why);
}

// Fail-closed isolation of the --validate cache path

static int pathHasDotOrDotDot(const char *p) {
  const char *s = p;
  while (*s) {
    while (*s == '/') s++;
    const char *e = s;
    while (*e && *e != '/') e++;
    size_t len = (size_t)(e - s);
    if ((len == 1u && s[0] == '.') || (len == 2u && s[0] == '.' && s[1] == '.')) return 1;
    s = e;
  }
  return 0;
}

static int absolutizePath(const char *p, char out[PATH_MAX]) {
  if (!p || !p[0]) return 0;
  if (p[0] == '/') {
    size_t n = strlen(p);
    if (n >= PATH_MAX) return 0;
    memcpy(out, p, n + 1u);
    return 1;
  }
  char cwd[PATH_MAX];
  if (!getcwd(cwd, sizeof(cwd))) return 0;
  size_t clen = strlen(cwd);
  while (clen > 1u && cwd[clen - 1u] == '/') cwd[--clen] = '\0';
  int wr = (clen == 1u && cwd[0] == '/')
         ? snprintf(out, PATH_MAX, "/%s", p)
         : snprintf(out, PATH_MAX, "%s/%s", cwd, p);
  return wr > 0 && (size_t)wr < PATH_MAX;
}

static void canonicalizePrefixPath(const char *abs_p, char out[PATH_MAX]) {
  char cand[PATH_MAX];
  snprintf(cand, sizeof(cand), "%s", abs_p);
  size_t clen = strlen(cand);
  while (clen > 1u && cand[clen - 1u] == '/') cand[--clen] = '\0';
  if (realpath(cand, out) != NULL) return;
  snprintf(out, PATH_MAX, "%s", cand);
  char probe[PATH_MAX];
  snprintf(probe, sizeof(probe), "%s", cand);
  for (;;) {
    char *sl = strrchr(probe, '/');
    if (!sl || sl == probe) break;
    *sl = '\0';
    char base_real[PATH_MAX];
    if (realpath(probe, base_real) != NULL) {
      const char *tail = cand + strlen(probe);
      snprintf(out, PATH_MAX, "%s%s", base_real, tail);
      break;
    }
  }
}

// Verify no path component (other than macOS root symlinks /tmp, /var, /etc) is a symlink.
static int pathHasSymlinkComponent(const char *p) {
  char buf[PATH_MAX];
  if (!absolutizePath(p, buf)) return 1;
  size_t n = strlen(buf);
  for (size_t i = 1u; i <= n; i++) {
    if (buf[i] == '/' || buf[i] == '\0') {
      char saved = buf[i];
      buf[i] = '\0';
      if (strcmp(buf, "/tmp") != 0 && strcmp(buf, "/var") != 0 && strcmp(buf, "/etc") != 0) {
        struct stat st;
        if (lstat(buf, &st) == 0 && S_ISLNK(st.st_mode)) return 1;
      }
      buf[i] = saved;
    }
  }
  return 0;
}

// On case-insensitive APFS, verify an existing directory's on-disk leaf matches exact ASCII case.
static int existingDirExactLeaf(const char *dir, const char *expect_leaf) {
  int fd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
  if (fd < 0) return (errno == ENOENT) ? 1 : 0; // non-existent is ok (will be created as lowercase)
  char real_p[PATH_MAX];
  int ok = (fcntl(fd, F_GETPATH, real_p) == 0);
  close(fd);
  if (!ok) return 0;
  const char *sl = strrchr(real_p, '/');
  const char *leaf = sl ? sl + 1 : real_p;
  return strcmp(leaf, expect_leaf) == 0;
}

static int pathComponentsTargetProdCache(const char *p) {
  if (!p || !p[0]) return 1;
  const char *s = p;
  while (*s) {
    while (*s == '/') s++;
    if (!*s) break;
    const char *e = s;
    while (*e && *e != '/') e++;
    size_t len = (size_t)(e - s);
    if (len == 9u && strncasecmp(s, "pipelines", 9u) == 0) {
      return 1;
    }
    s = e;
  }
  if (strcasestr(p, "/caches/xnative") != NULL) return 1;
  return 0;
}

// Check if any component of path p (resolved against CWD + canonicalized existing prefix)
// matches forbidden production cache directories ('pipelines',
// '.../caches/xnative', or prod_pipelines_dir prefix).
static int pathTargetsProdCache(const char *p, const char *prod_pipelines_dir) {
  char abs_p[PATH_MAX];
  if (!absolutizePath(p, abs_p)) return 1; // fail closed on empty/oversized/getcwd failure
  char cand_norm[PATH_MAX];
  canonicalizePrefixPath(abs_p, cand_norm);
  if (pathComponentsTargetProdCache(abs_p) || pathComponentsTargetProdCache(cand_norm)) {
    return 1;
  }
  if (prod_pipelines_dir && prod_pipelines_dir[0]) {
    char prod_abs[PATH_MAX];
    if (!absolutizePath(prod_pipelines_dir, prod_abs)) return 1;
    char prod_norm[PATH_MAX];
    canonicalizePrefixPath(prod_abs, prod_norm);
    size_t plen = strlen(prod_norm);
    while (plen > 1u && prod_norm[plen - 1u] == '/') plen--;
    size_t nlen = strlen(cand_norm);
    while (nlen > 1u && cand_norm[nlen - 1u] == '/') nlen--;
    if (nlen >= plen && strncasecmp(cand_norm, prod_norm, plen) == 0 &&
        (nlen == plen || cand_norm[plen] == '/')) {
      return 1;
    }
  }
  return 0;
}

static int validateOutDirIsolation(const char *out_dir, const char *cache_root,
                                   const char *archive_dir, char why[320]) {
  if (!out_dir || !out_dir[0]) {
    snprintf(why, 320, "--validate output directory is empty");
    return 0;
  }
  if (pathHasDotOrDotDot(out_dir)) {
    snprintf(why, 320, "--validate output path must not contain '.' or '..': %s", out_dir);
    return 0;
  }
  if (pathHasSymlinkComponent(out_dir)) {
    snprintf(why, 320, "--validate output path contains symlink component: %s", out_dir);
    return 0;
  }
  char prod_pipes[PATH_MAX] = {0};
  if (cache_root && cache_root[0]) {
    size_t n = strlen(cache_root);
    while (n > 1u && cache_root[n - 1u] == '/') n--;
    snprintf(prod_pipes, sizeof(prod_pipes), "%.*s/pipelines", (int)n, cache_root);
  }
  if (pathTargetsProdCache(out_dir, prod_pipes[0] ? prod_pipes : NULL)) {
    snprintf(why, 320, "--validate output path must not target production cache/pipelines: %s", out_dir);
    return 0;
  }
  if (archive_dir && archive_dir[0] && pathTargetsProdCache(archive_dir, prod_pipes[0] ? prod_pipes : NULL)) {
    snprintf(why, 320, "--validate archive path targets production cache/pipelines: %s", archive_dir);
    return 0;
  }
  return 1;
}

static int resolveCacheArchiveDir(const char *cache_root, const char *out_dir, int validate_mode, int has_msl,
                                  char out_arch[PATH_MAX], char why[320]) {
  char raw[PATH_MAX];
  if (validate_mode) {
    if (!out_dir || !out_dir[0]) {
      snprintf(why, 320, "--validate output path is empty");
      return 0;
    }
    if (cache_root && cache_root[0]) {
      if (pathHasDotOrDotDot(cache_root)) {
        snprintf(why, 320, "--validate cache path must not contain '.' or '..': %s", cache_root);
        return 0;
      }
      size_t n = strlen(cache_root);
      while (n > 1u && cache_root[n - 1u] == '/') n--;
      const char *slash = NULL;
      for (size_t i = n; i > 0; i--) {
        if (cache_root[i - 1u] == '/') { slash = cache_root + i; break; }
      }
      const char *leaf = slash ? slash : cache_root;
      size_t leaf_len = (size_t)((cache_root + n) - leaf);
      if (leaf_len == 8u && strncasecmp(leaf, "validate", 8u) == 0 &&
          memcmp(leaf, "validate", 8u) != 0) {
        snprintf(why, 320, "--validate cache leaf has wrong case on APFS (must be lowercase 'validate'): %s",
                 cache_root);
        return 0;
      }
      if (leaf_len == 8u && memcmp(leaf, "validate", 8u) == 0) {
        if (n >= sizeof(raw)) { snprintf(why, 320, "cache path too long"); return 0; }
        memcpy(raw, cache_root, n);
        raw[n] = '\0';
      } else {
        int wr = snprintf(raw, sizeof(raw), "%.*s/validate", (int)n, cache_root);
        if (wr <= 0 || (size_t)wr >= sizeof(raw)) {
          snprintf(why, 320, "validate cache path too long");
          return 0;
        }
      }
    } else {
      if (pathHasDotOrDotDot(out_dir)) {
        snprintf(why, 320, "--validate output path must not contain '.' or '..': %s", out_dir);
        return 0;
      }
      int wr = snprintf(raw, sizeof(raw), "%s/validate", out_dir);
      if (wr <= 0 || (size_t)wr >= sizeof(raw)) {
        snprintf(why, 320, "validate cache path too long");
        return 0;
      }
    }
    if (pathHasSymlinkComponent(raw)) {
      snprintf(why, 320, "--validate cache path contains symlink component: %s", raw);
      return 0;
    }
    struct stat lst;
    if (lstat(raw, &lst) == 0 && !S_ISDIR(lst.st_mode)) {
      snprintf(why, 320, "--validate cache path is not a directory: %s", raw);
      return 0;
    }
    if (!existingDirExactLeaf(raw, "validate")) {
      snprintf(why, 320, "--validate cache directory on-disk name is not exact lowercase 'validate': %s", raw);
      return 0;
    }
    const char *sl = strrchr(raw, '/');
    const char *leaf = sl ? sl + 1 : raw;
    if (strcmp(leaf, "validate") != 0) {
      snprintf(why, 320, "--validate archive leaf must be 'validate', got '%s'", leaf);
      return 0;
    }
    if (pathTargetsProdCache(raw, NULL)) {
      snprintf(why, 320, "--validate cache must not reside inside production cache or 'pipelines' dir: %s", raw);
      return 0;
    }
    if (!validateOutDirIsolation(out_dir, cache_root, raw, why)) {
      return 0;
    }
    snprintf(out_arch, PATH_MAX, "%s", raw);
    return 1;
  }

  if (cache_root && cache_root[0]) {
    if (has_msl) {
      if (pathHasDotOrDotDot(cache_root)) {
        snprintf(why, 320, "--msl --cache must not contain '.' or '..': %s", cache_root);
        return 0;
      }
      if (pathHasSymlinkComponent(cache_root)) {
        snprintf(why, 320, "--msl --cache contains symlink component: %s", cache_root);
        return 0;
      }
      if (pathTargetsProdCache(cache_root, NULL)) {
        snprintf(why, 320, "--msl must use an isolated scratch --cache (refusing production cache or 'pipelines' dir): %s",
                 cache_root);
        return 0;
      }
    }
    size_t n = strlen(cache_root);
    while (n > 1u && cache_root[n - 1u] == '/') n--;
    int wr = snprintf(out_arch, PATH_MAX, "%.*s/pipelines", (int)n, cache_root);
    if (wr <= 0 || (size_t)wr >= PATH_MAX) {
      snprintf(why, 320, "cache path too long");
      return 0;
    }
    if (has_msl && pathHasSymlinkComponent(out_arch)) {
      snprintf(why, 320, "--msl --cache pipelines path contains symlink component: %s", out_arch);
      return 0;
    }
    return 1;
  }
  if (has_msl) {
    if (!out_dir || !out_dir[0] || pathHasDotOrDotDot(out_dir) ||
        pathHasSymlinkComponent(out_dir) || pathTargetsProdCache(out_dir, NULL)) {
      snprintf(why, 320, "--msl default scratch cache out_dir must be a clean non-production path: %s",
               out_dir ? out_dir : "");
      return 0;
    }
  }
  int wr = snprintf(out_arch, PATH_MAX, "%s/.pcache", out_dir);
  if (wr <= 0 || (size_t)wr >= PATH_MAX) {
    snprintf(why, 320, "default cache path too long");
    return 0;
  }
  return 1;
}

// Loaded v2 capture in memory

typedef struct {
  char dir[PATH_MAX];
  FcapHeader hdr;
  FcapEndRec end;

  FcapQueueTypeRec *qtypes;
  uint32_t nqtypes, cap_qtypes;

  FcapPageRunRec *page_runs;
  uint32_t npage_runs, cap_page_runs;

  FcapTextureRec *texs;
  uint32_t ntexs, cap_texs;

  FcapTexSubRec *subs;
  uint32_t nsubs, cap_subs;

  FcapTexViewRec *views;
  uint32_t nviews, cap_views;

  FcapPipelineRec *pipes;
  uint32_t npipes, cap_pipes;

  FcapViewRowRec *vrows;
  uint32_t nvrows, cap_vrows;

  FcapSamplerRowRec *srows;
  uint32_t nsrows, cap_srows;

  FcapItemRec *items;
  uint32_t nitems, cap_items;

  FcapAnchorRec *anchors;
  uint32_t nanchors, cap_anchors;

  FcapUncheckedRec *unchecked;
  uint32_t nunchecked, cap_unchecked;

  uint32_t max_cap_handle;
  // O(1) handle -> (index + 1) lookup tables for texs[] and views[] (0 = absent).
  uint32_t *tex_by_handle;
  uint32_t *view_by_handle;
  uint32_t handle_lut_len;
} LoadedCapture;

#define CAP_PUSH(arr, n, cap, elem) do { \
  if ((n) == (cap)) { \
    uint32_t ncap_ = (cap) ? (cap) * 2u : 16u; \
    void *np_ = realloc((arr), (size_t)ncap_ * sizeof(*(arr))); \
    if (!np_) { st = FCAP_E_NOMEM; break; } \
    (arr) = np_; \
    (cap) = ncap_; \
  } \
  (arr)[(n)++] = (elem); \
} while (0)

static void loadedCaptureFree(LoadedCapture *c) {
  if (!c) return;
  free(c->qtypes);
  for (uint32_t i = 0; i < c->npage_runs; i++) free(c->page_runs[i].entries);
  free(c->page_runs);
  free(c->texs);
  free(c->subs);
  free(c->views);
  free(c->pipes);
  free(c->vrows);
  free(c->srows);
  for (uint32_t i = 0; i < c->nitems; i++) fcapItemFree(&c->items[i]);
  free(c->items);
  free(c->anchors);
  free(c->unchecked);
  free(c->tex_by_handle);
  free(c->view_by_handle);
  memset(c, 0, sizeof(*c));
}

static FcapStatus loadCapture(const char *dir, LoadedCapture *out, FcapErr *err) {
  memset(out, 0, sizeof(*out));
  snprintf(out->dir, sizeof(out->dir), "%s", dir);

  // Fail-closed full directory + SHA256SUMS + per-slice/blob integrity check first.
  FcapStatus st = fcapVerifyDir(dir, &out->hdr, &out->end, err);
  if (st != FCAP_OK) return st;

  FcapReader *r = fcapReaderOpen(dir, err);
  if (!r) return err ? err->status : FCAP_E_IO;

  for (;;) {
    uint32_t rtype = 0;
    uint8_t *payload = NULL;
    size_t plen = 0;
    int eof = 0;
    st = fcapReaderNextRaw(r, &rtype, &payload, &plen, &eof, err);
    if (st != FCAP_OK) { free(payload); fcapReaderClose(r); loadedCaptureFree(out); return st; }
    if (eof) { free(payload); break; }

    switch ((FcapRecType)rtype) {
      case FCAP_REC_QUEUE_TYPE: {
        FcapQueueTypeRec rec;
        st = fcapDecodeQueueType(payload, plen, &rec, err);
        if (st == FCAP_OK) CAP_PUSH(out->qtypes, out->nqtypes, out->cap_qtypes, rec);
        break;
      }
      case FCAP_REC_PAGE_RUN: {
        FcapPageRunRec rec;
        st = fcapDecodePageRun(payload, plen, &rec, err);
        if (st == FCAP_OK) {
          if (out->npage_runs == out->cap_page_runs) {
            uint32_t ncap = out->cap_page_runs ? out->cap_page_runs * 2u : 16u;
            FcapPageRunRec *np = (FcapPageRunRec *)realloc(out->page_runs, (size_t)ncap * sizeof(*np));
            if (!np) { free(rec.entries); st = FCAP_E_NOMEM; break; }
            out->page_runs = np;
            out->cap_page_runs = ncap;
          }
          out->page_runs[out->npage_runs++] = rec;
        }
        break;
      }
      case FCAP_REC_TEXTURE: {
        FcapTextureRec rec;
        st = fcapDecodeTexture(payload, plen, &rec, err);
        if (st == FCAP_OK) {
          if (rec.handle > out->max_cap_handle) out->max_cap_handle = rec.handle;
          CAP_PUSH(out->texs, out->ntexs, out->cap_texs, rec);
        }
        break;
      }
      case FCAP_REC_TEX_SUB: {
        FcapTexSubRec rec;
        st = fcapDecodeTexSub(payload, plen, &rec, err);
        if (st == FCAP_OK) CAP_PUSH(out->subs, out->nsubs, out->cap_subs, rec);
        break;
      }
      case FCAP_REC_TEX_VIEW: {
        FcapTexViewRec rec;
        st = fcapDecodeTexView(payload, plen, &rec, err);
        if (st == FCAP_OK) {
          if (rec.handle > out->max_cap_handle) out->max_cap_handle = rec.handle;
          CAP_PUSH(out->views, out->nviews, out->cap_views, rec);
        }
        break;
      }
      case FCAP_REC_PIPELINE: {
        FcapPipelineRec rec;
        st = fcapDecodePipeline(payload, plen, &rec, err);
        if (st == FCAP_OK) {
          if (rec.handle > out->max_cap_handle) out->max_cap_handle = rec.handle;
          CAP_PUSH(out->pipes, out->npipes, out->cap_pipes, rec);
        }
        break;
      }
      case FCAP_REC_VIEW_ROW: {
        FcapViewRowRec rec;
        st = fcapDecodeViewRow(payload, plen, &rec, err);
        if (st == FCAP_OK) CAP_PUSH(out->vrows, out->nvrows, out->cap_vrows, rec);
        break;
      }
      case FCAP_REC_SAMPLER_ROW: {
        FcapSamplerRowRec rec;
        st = fcapDecodeSamplerRow(payload, plen, &rec, err);
        if (st == FCAP_OK) CAP_PUSH(out->srows, out->nsrows, out->cap_srows, rec);
        break;
      }
      case FCAP_REC_ITEM: {
        FcapItemRec rec;
        st = fcapDecodeItem(payload, plen, &rec, err);
        if (st == FCAP_OK) {
          if (out->nitems == out->cap_items) {
            uint32_t ncap = out->cap_items ? out->cap_items * 2u : 32u;
            FcapItemRec *np = (FcapItemRec *)realloc(out->items, (size_t)ncap * sizeof(*np));
            if (!np) { fcapItemFree(&rec); st = FCAP_E_NOMEM; break; }
            out->items = np;
            out->cap_items = ncap;
          }
          out->items[out->nitems++] = rec;
        }
        break;
      }
      case FCAP_REC_ANCHOR: {
        FcapAnchorRec rec;
        st = fcapDecodeAnchor(payload, plen, &rec, err);
        if (st == FCAP_OK) CAP_PUSH(out->anchors, out->nanchors, out->cap_anchors, rec);
        break;
      }
      case FCAP_REC_UNCHECKED: {
        FcapUncheckedRec rec;
        st = fcapDecodeUnchecked(payload, plen, &rec, err);
        if (st == FCAP_OK) CAP_PUSH(out->unchecked, out->nunchecked, out->cap_unchecked, rec);
        break;
      }
      case FCAP_REC_END:
        st = fcapDecodeEnd(payload, plen, &out->end, err);
        break;
      default:
        st = FCAP_E_UNSUPPORTED_RECORD;
        if (err) {
          err->status = st;
          snprintf(err->what, sizeof(err->what), "unsupported record type %u", rtype);
        }
        break;
    }
    free(payload);
    if (st != FCAP_OK) {
      fcapReaderClose(r);
      loadedCaptureFree(out);
      return st;
    }
  }
  fcapReaderClose(r);
  if ((out->hdr.capture_flags & FCAP_FLAG_HAS_ANCHORS) && out->nanchors == 0u) {
    loadedCaptureFree(out);
    if (err) {
      err->status = FCAP_E_SYNTAX;
      snprintf(err->what, sizeof(err->what), "header sets FCAP_FLAG_HAS_ANCHORS but capture has 0 anchors");
    }
    return FCAP_E_SYNTAX;
  }
  // Build O(1) handle -> index+1 lookup tables so findCapTex/findCapView avoid O(N*M) scans.
  if (out->max_cap_handle > 0u && out->max_cap_handle <= (4u * 1024u * 1024u)) {
    uint32_t lut_len = out->max_cap_handle + 1u;
    uint32_t *tmap = (uint32_t *)calloc(lut_len, sizeof(uint32_t));
    uint32_t *vmap = (uint32_t *)calloc(lut_len, sizeof(uint32_t));
    if (tmap && vmap) {
      for (uint32_t i = 0; i < out->ntexs; i++) {
        uint32_t h = out->texs[i].handle;
        if (h < lut_len && !tmap[h]) tmap[h] = i + 1u;
      }
      for (uint32_t i = 0; i < out->nviews; i++) {
        uint32_t h = out->views[i].handle;
        if (h < lut_len && !vmap[h]) vmap[h] = i + 1u;
      }
      out->tex_by_handle = tmap;
      out->view_by_handle = vmap;
      out->handle_lut_len = lut_len;
    } else {
      free(tmap);
      free(vmap);
    }
  }
  return FCAP_OK;
}

// Aux file mmap helper (read-only)

typedef struct {
  const uint8_t *ptr;
  size_t len;
} MmapFile;

static int mmapReadOnly(const char *dir, const char *name, MmapFile *out, char why[320]) {
  memset(out, 0, sizeof(*out));
  char p[PATH_MAX];
  int wr = snprintf(p, sizeof(p), "%s/%s", dir, name);
  if (wr <= 0 || (size_t)wr >= sizeof(p)) {
    snprintf(why, 320, "path too long for %s", name);
    return 0;
  }
  struct stat lst;
  if (lstat(p, &lst) != 0 || !S_ISREG(lst.st_mode)) {
    snprintf(why, 320, "%s is not a regular file", p);
    return 0;
  }
  int fd = open(p, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
  if (fd < 0) {
    snprintf(why, 320, "open %s failed: %s", p, strerror(errno));
    return 0;
  }
  struct stat fst;
  if (fstat(fd, &fst) != 0 || !S_ISREG(fst.st_mode) ||
      fst.st_dev != lst.st_dev || fst.st_ino != lst.st_ino) {
    close(fd);
    snprintf(why, 320, "%s failed regular-file verification", p);
    return 0;
  }
  size_t sz = (size_t)fst.st_size;
  if (sz == 0) {
    close(fd);
    return 1;
  }
  void *m = mmap(NULL, sz, PROT_READ, MAP_PRIVATE, fd, 0);
  close(fd);
  if (m == MAP_FAILED) {
    snprintf(why, 320, "mmap %s (%zu bytes) failed: %s", p, sz, strerror(errno));
    return 0;
  }
  out->ptr = (const uint8_t *)m;
  out->len = sz;
  return 1;
}

static void mmapClose(MmapFile *f) {
  if (f && f->ptr && f->len > 0) munmap((void *)(uintptr_t)f->ptr, f->len);
  if (f) memset(f, 0, sizeof(*f));
}

// Physical page map & dirty-page tracker

typedef struct {
  uint32_t cap_phys;
  uint32_t live_phys;
  uint32_t is_zero;
  uint64_t data_offset;
  uint64_t canonical_va; // first mapped VA (0 if unmapped)
  uint64_t last_crc;
} UniquePage;

typedef struct {
  uint32_t cap_phys; // MEM_NONE => empty
  uint32_t idx;      // index into UniquePage[]
} PhysHashSlot;

typedef struct {
  uint64_t va;
  uint64_t bytes;
} VaInterval;

typedef struct {
  uint32_t live_phys;
  uint32_t page_off;
  uint32_t len;
} ClockMaskRange;

typedef struct {
  uint32_t cap_pipe;
  ExecHandle handles[16]; // 0 = baseline, 1..15 = variant arms
} ReplayVariantEntry;

static int parseVariantArmChar(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
  if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
  return -1;
}

typedef struct {
  const LoadedCapture *cap;
  id<MTLDevice> dev;
  id<MTLCommandQueue> readback_q;
  Mem *mem;
  Exec *exec;
  MmapFile pages_file;
  MmapFile textures_file;
  MmapFile blobs_file;

  UniquePage *upages;
  uint32_t nupages, cap_upages;
  PhysHashSlot *phash;
  size_t phash_cap;

  // Preallocated dirty-page scan scratch buffers (reused across all passes/dispatches; zero per-scan calloc).
  uint8_t *dirty_changed;
  uint8_t *dirty_unreadable;
  uint64_t *dirty_new_crc;
  uint8_t dirty_chunk_flag[64];

  VaInterval *reserved;
  uint32_t nreserved;

  uint64_t stage_va;
  uint32_t stage_first;
  uint32_t stage_pages;

  ExecHandle *hmap;     // cap_handle -> live ExecHandle
  uint32_t hmap_len;
  uint8_t *tex_writable; // cap_handle -> 1 if base texture may be written by frame (conservative)
  uint32_t *row_write_cap; // view_row -> captured write texture handle
  uint32_t nrows_cap;

  ClockMaskRange *clock_ranges;
  uint32_t nclock_ranges, cap_clock_ranges;

  // Headless present sink state (execSetPresentSink for live PRESENT_PLANES execution).
  pthread_mutex_t present_mu;
  pthread_cond_t present_cv;
  int present_sync_init;
  int want_present_tex;
  uint64_t present_calls;
  id<MTLTexture> present_tex;
  ExecPresentReleaseFn present_rel_fn;
  void *present_rel_ctx;

  // Saved executor stats when quiesceOrDestroyExec destroys r->exec early on an async stream error.
  int saved_exec_stats;
  int saved_exec_dead;
  ExecCounts saved_cnt;
  ExecFaultCounts saved_faults;
  ExecTripwires saved_tw;

  FcapRun run;
  FILE *pixel_fp;
  char pixel_tmp_path[PATH_MAX];
  char pixel_final_path[PATH_MAX];
  int have_pixel;
  uint32_t pixel_x, pixel_y;
  int dump_png;
  const char *out_dir;
  uint32_t png_seq;
  uint32_t discarded_targets;

  // Variants for paired replays that stay loaded (--variant-dir / --variant-seq), and the list of the active dispatches.
  const char *variant_dir;
  const char *variant_seq;
  ReplayVariantEntry *variants;
  uint32_t nvariants, cap_variants;
  FILE *dispatch_manifest_fp;
} ReplayCtx;

static const FcapPipelineRec *findCapPipe(const LoadedCapture *c, uint32_t h);

static uint32_t mixU32(uint32_t x) {
  x ^= x >> 16; x *= 0x7feb352du;
  x ^= x >> 15; x *= 0x846ca68bu;
  x ^= x >> 16; return x;
}

static int phashGrow(ReplayCtx *r) {
  size_t ncap = r->phash_cap ? r->phash_cap * 2u : 1024u;
  PhysHashSlot *ns = (PhysHashSlot *)malloc(ncap * sizeof(*ns));
  if (!ns) return 0;
  for (size_t i = 0; i < ncap; i++) ns[i].cap_phys = MEM_NONE;
  size_t mask = ncap - 1u;
  for (size_t i = 0; i < r->phash_cap; i++) {
    if (r->phash[i].cap_phys == MEM_NONE) continue;
    size_t pos = (size_t)mixU32(r->phash[i].cap_phys) & mask;
    while (ns[pos].cap_phys != MEM_NONE) pos = (pos + 1u) & mask;
    ns[pos] = r->phash[i];
  }
  free(r->phash);
  r->phash = ns;
  r->phash_cap = ncap;
  return 1;
}

static int32_t phashFind(const ReplayCtx *r, uint32_t cap_phys) {
  if (!r->phash || cap_phys == MEM_NONE) return -1;
  size_t mask = r->phash_cap - 1u;
  size_t pos = (size_t)mixU32(cap_phys) & mask;
  while (r->phash[pos].cap_phys != MEM_NONE) {
    if (r->phash[pos].cap_phys == cap_phys) return (int32_t)r->phash[pos].idx;
    pos = (pos + 1u) & mask;
  }
  return -1;
}

static int phashInsert(ReplayCtx *r, uint32_t cap_phys, uint32_t idx) {
  if (!r->phash || (r->nupages + 1u) * 10u >= r->phash_cap * 6u) {
    if (!phashGrow(r)) return 0;
  }
  size_t mask = r->phash_cap - 1u;
  size_t pos = (size_t)mixU32(cap_phys) & mask;
  while (r->phash[pos].cap_phys != MEM_NONE) {
    if (r->phash[pos].cap_phys == cap_phys) return 1;
    pos = (pos + 1u) & mask;
  }
  r->phash[pos].cap_phys = cap_phys;
  r->phash[pos].idx = idx;
  return 1;
}

static const FcapTextureRec *findCapTex(const LoadedCapture *c, uint32_t h) {
  if (c->tex_by_handle && h < c->handle_lut_len) {
    uint32_t idx1 = c->tex_by_handle[h];
    return idx1 ? &c->texs[idx1 - 1u] : NULL;
  }
  for (uint32_t i = 0; i < c->ntexs; i++) if (c->texs[i].handle == h) return &c->texs[i];
  return NULL;
}

static const FcapTexViewRec *findCapView(const LoadedCapture *c, uint32_t h) {
  if (c->view_by_handle && h < c->handle_lut_len) {
    uint32_t idx1 = c->view_by_handle[h];
    return idx1 ? &c->views[idx1 - 1u] : NULL;
  }
  for (uint32_t i = 0; i < c->nviews; i++) if (c->views[i].handle == h) return &c->views[i];
  return NULL;
}

static ExecHandle mapHandle(ReplayCtx *r, uint32_t cap_h) {
  if (!cap_h) return 0u;
  if (cap_h < r->hmap_len && r->hmap[cap_h]) return r->hmap[cap_h];
  r->run.meta.unknown_objects++;
  return 0u;
}

static int cmpVaInterval(const void *a, const void *b) {
  const VaInterval *x = (const VaInterval *)a;
  const VaInterval *y = (const VaInterval *)b;
  if (x->va < y->va) return -1;
  if (x->va > y->va) return 1;
  if (x->bytes < y->bytes) return -1;
  if (x->bytes > y->bytes) return 1;
  return 0;
}

// Guest memory read across page boundaries

static int readGuestBytes(Mem *m, uint64_t va, void *dst, size_t bytes) {
  uint8_t *out = (uint8_t *)dst;
  size_t done = 0;
  while (done < bytes) {
    uint64_t cur = va + done;
    uint32_t pg = memGpuPageAt(m, cur);
    if (pg == MEM_NONE) return 0;
    const uint8_t *p = (const uint8_t *)memPageBytes(m, pg);
    if (!p) return 0;
    size_t po = (size_t)(cur % MEM_PAGE);
    size_t chunk = MEM_PAGE - po;
    if (chunk > bytes - done) chunk = bytes - done;
    memcpy(out + done, p + po, chunk);
    done += chunk;
  }
  return 1;
}

// Tone-mapped PNG & pixel trace helper

static float fp16ToF32(uint16_t h) {
  uint32_t s = (uint32_t)(h >> 15) << 31;
  uint32_t e = (h >> 10) & 31u;
  uint32_t m = h & 1023u;
  uint32_t f = 0;
  if (e == 0u) {
    if (m == 0u) f = s;
    else {
      float v = (float)m / (float)(1u << 24);
      return (h >> 15) ? -v : v;
    }
  } else if (e == 31u) {
    f = s | 0x7f800000u | (m << 13);
  } else {
    f = s | ((e + 112u) << 23) | (m << 13);
  }
  float r = 0.0f;
  memcpy(&r, &f, 4);
  return r;
}

static float ufloatToF32(uint32_t bits, int mbits) {
  uint32_t e = bits >> mbits;
  uint32_t m = bits & ((1u << mbits) - 1u);
  if (e == 31u) return m ? NAN : INFINITY;
  if (e == 0u) return ldexpf((float)m, -14 - mbits);
  return ldexpf((float)((1u << mbits) | m), (int)e - 15 - mbits);
}

static void decodePixelRgb(uint32_t fmt, uint32_t bpp, const uint8_t *px,
                           float *r, float *g, float *b, float *a) {
  *r = *g = *b = 0.0f; *a = 1.0f;
  if (fmt == 70u || fmt == 71u) { // RGBA8
    *r = px[0] / 255.0f; *g = px[1] / 255.0f; *b = px[2] / 255.0f; *a = px[3] / 255.0f;
  } else if (fmt == 80u || fmt == 81u) { // BGRA8
    *b = px[0] / 255.0f; *g = px[1] / 255.0f; *r = px[2] / 255.0f; *a = px[3] / 255.0f;
  } else if (fmt == 90u) { // RGB10A2Unorm
    uint32_t v = 0; memcpy(&v, px, 4);
    *r = (v & 0x3ffu) / 1023.0f; *g = ((v >> 10) & 0x3ffu) / 1023.0f;
    *b = ((v >> 20) & 0x3ffu) / 1023.0f; *a = ((v >> 30) & 3u) / 3.0f;
  } else if (fmt == 92u) { // RG11B10Float
    uint32_t v = 0; memcpy(&v, px, 4);
    *r = ufloatToF32(v & 0x7ffu, 6); *g = ufloatToF32((v >> 11) & 0x7ffu, 6);
    *b = ufloatToF32((v >> 22) & 0x3ffu, 5);
  } else if (fmt == 115u) { // RGBA16Float
    uint16_t hw[4]; memcpy(hw, px, 8);
    *r = fp16ToF32(hw[0]); *g = fp16ToF32(hw[1]); *b = fp16ToF32(hw[2]); *a = fp16ToF32(hw[3]);
  } else if (fmt == 125u) { // RGBA32Float
    float fw[4]; memcpy(fw, px, 16);
    *r = fw[0]; *g = fw[1]; *b = fw[2]; *a = fw[3];
  } else if (fmt == 55u || fmt == 252u || fmt == 260u) { // R32F / Depth32F
    float d = 0.0f; memcpy(&d, px, 4);
    *r = *g = *b = d;
  } else if (fmt == 25u) { // R16Float
    uint16_t hw = 0; memcpy(&hw, px, 2);
    *r = *g = *b = fp16ToF32(hw);
  } else if (fmt == 10u) { // R8Unorm
    *r = *g = *b = px[0] / 255.0f;
  } else if (bpp >= 4u) {
    *r = px[0] / 255.0f; *g = px[1] / 255.0f; *b = px[2] / 255.0f; *a = px[3] / 255.0f;
  }
}

static void analyzePixelsAndMaybePng(ReplayCtx *r, const FcapOpId *op_id, const char *tag,
                                     uint32_t fmt, uint32_t bpp, uint32_t w, uint32_t h,
                                     const uint8_t *raw, char out_stats[128]) {
  if (!w || !h || !bpp || !raw) { out_stats[0] = '\0'; return; }
  uint32_t block = 1u;
  (void)execCaptureFormatBytes(fmt, fmt == 260u ? 1u : 0u, &block);
  if (block != 1u) { snprintf(out_stats, 128, "fmt=%u %ux%u", fmt, w, h); return; }

  size_t npix = (size_t)w * (size_t)h;
  uint64_t nans = 0, infs = 0, zeros = 0, white = 0;
  int is_hdr = (fmt == 115u || fmt == 92u || fmt == 93u || fmt == 125u ||
                fmt == 65u || fmt == 105u || fmt == 25u || fmt == 55u);
  uint8_t *rgba = r->dump_png ? (uint8_t *)malloc(npix * 4u) : NULL;

  for (size_t i = 0; i < npix; i++) {
    float cr, cg, cb, ca;
    decodePixelRgb(fmt, bpp, raw + i * (size_t)bpp, &cr, &cg, &cb, &ca);
    if (isnan(cr) || isnan(cg) || isnan(cb)) nans++;
    else if (isinf(cr) || isinf(cg) || isinf(cb)) infs++;
    else {
      if (cr == 0.0f && cg == 0.0f && cb == 0.0f) zeros++;
      if (cr >= 0.995f && cg >= 0.995f && cb >= 0.995f) white++;
    }
    if (rgba) {
      float tr = isnan(cr) ? 1.0f : (isinf(cr) ? (cr > 0.0f ? 1.0f : 0.0f) : (is_hdr ? cr / (1.0f + fabsf(cr)) : cr));
      float tg = isnan(cg) ? 0.0f : (isinf(cg) ? (cg > 0.0f ? 1.0f : 0.0f) : (is_hdr ? cg / (1.0f + fabsf(cg)) : cg));
      float tb = isnan(cb) ? 1.0f : (isinf(cb) ? (cb > 0.0f ? 1.0f : 0.0f) : (is_hdr ? cb / (1.0f + fabsf(cb)) : cb));
      tr = tr < 0.0f ? 0.0f : (tr > 1.0f ? 1.0f : tr);
      tg = tg < 0.0f ? 0.0f : (tg > 1.0f ? 1.0f : tg);
      tb = tb < 0.0f ? 0.0f : (tb > 1.0f ? 1.0f : tb);
      rgba[i * 4u + 0u] = (uint8_t)(tr * 255.0f + 0.5f);
      rgba[i * 4u + 1u] = (uint8_t)(tg * 255.0f + 0.5f);
      rgba[i * 4u + 2u] = (uint8_t)(tb * 255.0f + 0.5f);
      rgba[i * 4u + 3u] = 255u;
    }
  }
  snprintf(out_stats, 128, "fmt=%u %ux%u nan=%llu inf=%llu z=%.1f%% w=%.1f%%",
           fmt, w, h, (unsigned long long)nans, (unsigned long long)infs,
           npix ? (100.0 * (double)zeros / (double)npix) : 0.0,
           npix ? (100.0 * (double)white / (double)npix) : 0.0);

  if (r->have_pixel && r->pixel_fp && r->pixel_x < w && r->pixel_y < h) {
    size_t pi = (size_t)r->pixel_y * (size_t)w + (size_t)r->pixel_x;
    float cr, cg, cb, ca;
    decodePixelRgb(fmt, bpp, raw + pi * (size_t)bpp, &cr, &cg, &cb, &ca);
    char oid[64];
    fcapOpIdFormat(op_id, oid, sizeof(oid));
    if (fprintf(r->pixel_fp, "%s\t%s\t%u\t%ux%u\t%u,%u\t%.6g\t%.6g\t%.6g\t%.6g\n",
                oid, tag, fmt, w, h, r->pixel_x, r->pixel_y, cr, cg, cb, ca) < 0) {
      r->run.meta.device_error++;
    }
  }

  if (rgba && r->out_dir) {
    char png_path[PATH_MAX];
    char oid[64];
    fcapOpIdFormat(op_id, oid, sizeof(oid));
    for (char *q = oid; *q; q++) if (*q == ':') *q = '_';
    snprintf(png_path, sizeof(png_path), "%s/%04u_%s_%s.png",
             r->out_dir, r->png_seq++, oid, tag);
    int png_ok = 0;
    char png_why[320] = {0};
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef cg = cs ? CGBitmapContextCreate(rgba, w, h, 8, (size_t)w * 4u, cs,
                                                 (CGBitmapInfo)kCGImageAlphaPremultipliedLast) : NULL;
    if (cg) {
      CGImageRef img = CGBitmapContextCreateImage(cg);
      if (img) {
        CFMutableDataRef mdata = CFDataCreateMutable(kCFAllocatorDefault, 0);
        if (mdata) {
          CGImageDestinationRef dst = CGImageDestinationCreateWithData(mdata, CFSTR("public.png"), 1, NULL);
          if (dst) {
            CGImageDestinationAddImage(dst, img, NULL);
            if (CGImageDestinationFinalize(dst)) {
              png_ok = writeBytesAtomicNoFollow(png_path, CFDataGetBytePtr(mdata),
                                                (size_t)CFDataGetLength(mdata), png_why);
            }
            CFRelease(dst);
          }
          CFRelease(mdata);
        }
        CGImageRelease(img);
      }
      CGContextRelease(cg);
    }
    if (cs) CGColorSpaceRelease(cs);
    if (!png_ok) {
      r->run.meta.device_error++;
      fprintf(stderr, "xn_replay: failed writing PNG %s (%s)\n",
              png_path, png_why[0] ? png_why : "ImageIO encode error");
    }
  }
  free(rgba);
}

// Memory & texture setup / restore

enum {
  MAP_BATCH_MAX_MAPS   = 256u,
  MAP_BATCH_MAX_PAGES  = 16384u,
  UPLOAD_STAGE_PAGES   = 1024u, // 64 MiB staging aperture for batched initial texture uploads
  UPLOAD_BATCH_MAX_OPS = 2048u,
  UPLOAD_ALIGN_BYTES   = 256u,
  DIRTY_SCAN_CHUNKS    = 64u,
};

static int mapPageRunsBatched(ReplayCtx *r, int allow_missing_none,
                              const char *ctx_name, char why[320]) {
  const LoadedCapture *cap = r->cap;
  ExecMap *maps = (ExecMap *)malloc((size_t)MAP_BATCH_MAX_MAPS * sizeof(ExecMap));
  uint32_t *pages = (uint32_t *)malloc((size_t)MAP_BATCH_MAX_PAGES * sizeof(uint32_t));
  if (!maps || !pages) {
    free(maps);
    free(pages);
    snprintf(why, 320, "%s: oom allocating map batch buffers", ctx_name);
    return 0;
  }
  uint32_t nmaps = 0u, npages = 0u;
  int ok = 1;
  for (uint32_t i = 0; i < cap->npage_runs && ok; i++) {
    const FcapPageRunRec *run = &cap->page_runs[i];
    if (!run->va_base || !run->count) continue;
    for (uint32_t off = 0; off < run->count; ) {
      uint32_t chunk = (run->count - off > MAP_BATCH_MAX_PAGES)
                       ? (uint32_t)MAP_BATCH_MAX_PAGES : (run->count - off);
      if (nmaps > 0u && (nmaps == MAP_BATCH_MAX_MAPS || npages + chunk > MAP_BATCH_MAX_PAGES)) {
        if (!execMapSync(r->exec, maps, nmaps, pages, npages)) {
          snprintf(why, 320, "%s: execMapSync batch (%u maps, %u pages) failed",
                   ctx_name, nmaps, npages);
          ok = 0;
          break;
        }
        nmaps = 0u;
        npages = 0u;
      }
      uint32_t first = npages;
      for (uint32_t k = 0; k < chunk; k++) {
        int32_t idx = phashFind(r, run->entries[off + k].phys_id);
        if (idx < 0) {
          if (!allow_missing_none) {
            snprintf(why, 320, "%s: missing phys_id %u", ctx_name, run->entries[off + k].phys_id);
            ok = 0;
            break;
          }
          pages[npages++] = MEM_NONE;
        } else {
          pages[npages++] = r->upages[idx].live_phys;
        }
      }
      if (!ok) break;
      maps[nmaps++] = (ExecMap){
        .va = run->va_base + (uint64_t)off * MEM_PAGE,
        .first_page = first,
        .pages = chunk,
      };
      off += chunk;
    }
  }
  if (ok && nmaps > 0u) {
    if (!execMapSync(r->exec, maps, nmaps, pages, npages)) {
      snprintf(why, 320, "%s: execMapSync final batch (%u maps, %u pages) failed",
               ctx_name, nmaps, npages);
      ok = 0;
    }
  }
  free(maps);
  free(pages);
  return ok;
}

static int unmapReservedBatched(ReplayCtx *r, const char *ctx_name, char why[320]) {
  if (r->nreserved == 0u) return 1;
  // Stack-allocated batch buffer (4 KiB) avoids wrapper heap allocation during teardown when why == NULL.
  ExecMap maps[MAP_BATCH_MAX_MAPS];
  uint32_t nmaps = 0u, npages = 0u;
  int ok = 1;
  for (uint32_t i = 0; i < r->nreserved && ok; i++) {
    uint64_t va = r->reserved[i].va;
    uint64_t np = r->reserved[i].bytes / MEM_PAGE;
    for (uint64_t off = 0; off < np; ) {
      uint32_t chunk = (np - off > MAP_BATCH_MAX_PAGES)
                       ? (uint32_t)MAP_BATCH_MAX_PAGES : (uint32_t)(np - off);
      if (nmaps > 0u && (nmaps == MAP_BATCH_MAX_MAPS || npages + chunk > MAP_BATCH_MAX_PAGES)) {
        if (!execMapSync(r->exec, maps, nmaps, NULL, npages)) {
          if (why) snprintf(why, 320, "%s: execMapSync unmap batch failed", ctx_name);
          ok = 0;
          break;
        }
        nmaps = 0u;
        npages = 0u;
      }
      maps[nmaps++] = (ExecMap){
        .va = va + off * MEM_PAGE,
        .first_page = npages,
        .pages = chunk,
      };
      npages += chunk;
      off += chunk;
    }
  }
  if (ok && nmaps > 0u) {
    if (!execMapSync(r->exec, maps, nmaps, NULL, npages)) {
      if (why) snprintf(why, 320, "%s: execMapSync final unmap batch failed", ctx_name);
      ok = 0;
    }
  }
  return ok;
}

static int setupPages(ReplayCtx *r, char why[320]) {
  const LoadedCapture *cap = r->cap;
  g_phase = "setup_pages";

  // 1. Collect unique physical pages across all PAGE_RUN records.
  for (uint32_t i = 0; i < cap->npage_runs; i++) {
    const FcapPageRunRec *run = &cap->page_runs[i];
    for (uint32_t k = 0; k < run->count; k++) {
      const FcapPageEntry *e = &run->entries[k];
      if (e->phys_id == MEM_NONE) continue;
      int32_t idx = phashFind(r, e->phys_id);
      if (idx < 0) {
        if (r->nupages == r->cap_upages) {
          uint32_t ncap = r->cap_upages ? r->cap_upages * 2u : 1024u;
          UniquePage *np = (UniquePage *)realloc(r->upages, (size_t)ncap * sizeof(*np));
          if (!np) { snprintf(why, 320, "oom unique pages"); return 0; }
          r->upages = np;
          r->cap_upages = ncap;
        }
        uint32_t nidx = r->nupages++;
        r->upages[nidx] = (UniquePage){
          .cap_phys     = e->phys_id,
          .live_phys    = MEM_NONE,
          .is_zero      = e->is_zero,
          .data_offset  = e->data_offset,
          .canonical_va = run->va_base ? (run->va_base + (uint64_t)k * MEM_PAGE) : 0u,
          .last_crc     = 0u,
        };
        if (!phashInsert(r, e->phys_id, nidx)) {
          snprintf(why, 320, "oom phys hash");
          return 0;
        }
      } else if (r->upages[idx].canonical_va == 0u && run->va_base != 0u) {
        r->upages[idx].canonical_va = run->va_base + (uint64_t)k * MEM_PAGE;
      }
    }
  }

  // 2. Allocate physical pages in batches of 256.
  for (uint32_t i = 0; i < r->nupages; ) {
    uint32_t batch = (r->nupages - i > 256u) ? 256u : (r->nupages - i);
    uint32_t first = 0;
    MemErr me = memPages(r->mem, batch, 1u, &first);
    if (me != MEM_OK) {
      snprintf(why, 320, "memPages(%u) failed: %s", batch, memText(me));
      return 0;
    }
    for (uint32_t k = 0; k < batch; k++) r->upages[i + k].live_phys = first + k;
    i += batch;
  }

  // 3. Collect all VA intervals to reserve (initial PAGE_RUNs + mid-frame EXEC_OP_MAP targets).
  uint32_t cap_iv = cap->npage_runs + 32u;
  VaInterval *ivs = (VaInterval *)malloc((size_t)cap_iv * sizeof(*ivs));
  uint32_t niv = 0;
  if (!ivs) { snprintf(why, 320, "oom intervals"); return 0; }
  for (uint32_t i = 0; i < cap->npage_runs; i++) {
    const FcapPageRunRec *run = &cap->page_runs[i];
    if (!run->va_base || !run->count) continue;
    if (niv == cap_iv) {
      cap_iv *= 2u;
      VaInterval *np = (VaInterval *)realloc(ivs, (size_t)cap_iv * sizeof(*np));
      if (!np) { free(ivs); snprintf(why, 320, "oom intervals"); return 0; }
      ivs = np;
    }
    ivs[niv++] = (VaInterval){run->va_base, (uint64_t)run->count * MEM_PAGE};
  }
  for (uint32_t i = 0; i < cap->nitems; i++) {
    const FcapItemRec *it = &cap->items[i];
    const ExecMap *maps = NULL;
    uint32_t nmaps = 0;
    if (it->kind == FCAP_ITEM_SUBMIT) { maps = it->u.submit.maps; nmaps = it->u.submit.nmaps; }
    else if (it->kind == FCAP_ITEM_MAP) { maps = it->u.map_op.maps; nmaps = it->u.map_op.nmaps; }
    for (uint32_t m = 0; m < nmaps; m++) {
      if (!maps[m].pages) continue;
      if (niv == cap_iv) {
        cap_iv *= 2u;
        VaInterval *np = (VaInterval *)realloc(ivs, (size_t)cap_iv * sizeof(*np));
        if (!np) { free(ivs); snprintf(why, 320, "oom intervals"); return 0; }
        ivs = np;
      }
      ivs[niv++] = (VaInterval){maps[m].va, (uint64_t)maps[m].pages * MEM_PAGE};
    }
  }
  if (niv > 0u) {
    qsort(ivs, niv, sizeof(*ivs), cmpVaInterval);
    // Coalesce overlapping/adjacent intervals, splitting at 1 GiB max per memReserve.
    uint32_t out_n = 0;
    VaInterval *merged = (VaInterval *)malloc((size_t)(niv + 64u) * sizeof(*merged));
    uint32_t merged_cap = niv + 64u;
    if (!merged) { free(ivs); snprintf(why, 320, "oom merged intervals"); return 0; }
    for (uint32_t i = 0; i < niv; ) {
      uint64_t s = ivs[i].va;
      uint64_t e = s + ivs[i].bytes;
      uint32_t j = i + 1u;
      while (j < niv && ivs[j].va <= e) {
        uint64_t je = ivs[j].va + ivs[j].bytes;
        if (je > e) e = je;
        j++;
      }
      i = j;
      if (s < MEM_LO || e > MEM_HI || e <= s) {
        free(ivs); free(merged);
        snprintf(why, 320, "VA interval [0x%llx, 0x%llx) outside [MEM_LO, MEM_HI)",
                 (unsigned long long)s, (unsigned long long)e);
        return 0;
      }
      while (s < e) {
        uint64_t chunk = e - s;
        if (chunk > (1ull << 30)) chunk = (1ull << 30);
        uint64_t got = 0;
        MemErr me = memReserve(r->mem, s, chunk, MEM_PAGE, MEM_LO, MEM_HI, &got);
        if (me != MEM_OK) {
          free(ivs); free(merged);
          snprintf(why, 320, "memReserve(0x%llx, %llu) failed: %s",
                   (unsigned long long)s, (unsigned long long)chunk, memText(me));
          return 0;
        }
        if (out_n == merged_cap) {
          merged_cap *= 2u;
          VaInterval *np = (VaInterval *)realloc(merged, (size_t)merged_cap * sizeof(*np));
          if (!np) { free(ivs); free(merged); snprintf(why, 320, "oom"); return 0; }
          merged = np;
        }
        merged[out_n++] = (VaInterval){s, chunk};
        s += chunk;
      }
    }
    r->reserved = merged;
    r->nreserved = out_n;
  }
  free(ivs);

  // 4. Populate page contents & compute initial 64-bit CRC32C baselines in coarse parallel chunks.
  if (r->nupages > 0u) {
    r->dirty_changed = (uint8_t *)calloc(r->nupages, 1u);
    r->dirty_unreadable = (uint8_t *)calloc(r->nupages, 1u);
    r->dirty_new_crc = (uint64_t *)calloc(r->nupages, sizeof(uint64_t));
    if (!r->dirty_changed || !r->dirty_unreadable || !r->dirty_new_crc) {
      snprintf(why, 320, "oom allocating dirty-page scan scratch buffers (%u pages)", r->nupages);
      return 0;
    }
    _Atomic int copy_err = 0;
    _Atomic int *copy_err_p = &copy_err;
    UniquePage *up = r->upages;
    const uint8_t *pbytes = r->pages_file.ptr;
    size_t plen = r->pages_file.len;
    Mem *mem = r->mem;
    uint32_t nup = r->nupages;
    size_t nchunks = (nup < DIRTY_SCAN_CHUNKS) ? (size_t)nup : (size_t)DIRTY_SCAN_CHUNKS;
    dispatch_apply(nchunks, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t c) {
      size_t start = (size_t)(((uint64_t)c * nup) / nchunks);
      size_t end = (size_t)(((uint64_t)(c + 1u) * nup) / nchunks);
      for (size_t i = start; i < end; i++) {
        uint8_t *dst = (uint8_t *)(uintptr_t)memPageBytes(mem, up[i].live_phys);
        if (!dst) { atomic_store_explicit(copy_err_p, 1, memory_order_relaxed); return; }
        if (up[i].is_zero) {
          memset(dst, 0, MEM_PAGE);
        } else {
          if (up[i].data_offset > plen || plen - up[i].data_offset < MEM_PAGE) {
            atomic_store_explicit(copy_err_p, 1, memory_order_relaxed);
            return;
          }
          memcpy(dst, pbytes + up[i].data_offset, MEM_PAGE);
        }
        up[i].last_crc = crc32Page(dst);
      }
    });
    if (atomic_load_explicit(&copy_err, memory_order_acquire)) {
      snprintf(why, 320, "failed populating initial guest memory pages from pages.bin");
      return 0;
    }
  }

  // 5. Map initial PAGE_RUNs (va_base >= MEM_LO) into GPU page table via batched execMapSync.
  if (!mapPageRunsBatched(r, 0, "setupPages", why)) return 0;

  // 6. Staging aperture (64 MiB) for batched initial texture uploads.
  r->stage_pages = UPLOAD_STAGE_PAGES;
  uint64_t sva = 0;
  MemErr me = memReserve(r->mem, 0u, (uint64_t)r->stage_pages * MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &sva);
  if (me != MEM_OK) { snprintf(why, 320, "memReserve staging: %s", memText(me)); return 0; }
  uint32_t sfirst = 0;
  if ((me = memPages(r->mem, r->stage_pages, 1u, &sfirst)) != MEM_OK) {
    snprintf(why, 320, "memPages staging: %s", memText(me));
    return 0;
  }
  uint32_t slist[UPLOAD_STAGE_PAGES];
  for (uint32_t k = 0; k < r->stage_pages; k++) slist[k] = sfirst + k;
  ExecMap smp = {.va = sva, .first_page = 0u, .pages = r->stage_pages};
  if (!execMapSync(r->exec, &smp, 1u, slist, r->stage_pages)) {
    snprintf(why, 320, "execMapSync staging failed");
    return 0;
  }
  r->stage_va = sva;
  r->stage_first = sfirst;
  return 1;
}

static void releasePendingPresentTex(ReplayCtx *r) {
  if (!r || !r->present_sync_init) return;
  ExecPresentReleaseFn rel_fn = NULL;
  void *rel_ctx = NULL;
  pthread_mutex_lock(&r->present_mu);
  r->present_tex = nil;
  rel_fn = r->present_rel_fn;
  rel_ctx = r->present_rel_ctx;
  r->present_rel_fn = NULL;
  r->present_rel_ctx = NULL;
  r->want_present_tex = 0;
  pthread_mutex_unlock(&r->present_mu);
  if (rel_fn) rel_fn(rel_ctx);
}

static void quiesceOrDestroyExec(ReplayCtx *r) {
  if (!r || !r->exec) return;
  releasePendingPresentTex(r);
  if (execWaitIdleNoFault(r->exec, 2000000000ull)) return;
  if (!r->saved_exec_stats) {
    r->saved_cnt = execCount(r->exec);
    r->saved_faults = execFaultCounts(r->exec);
    memset(&r->saved_tw, 0, sizeof(r->saved_tw));
    execTripwires(r->exec, &r->saved_tw);
    r->saved_exec_dead = execIsDead(r->exec);
    r->saved_exec_stats = 1;
  }
  execSetPresentSink(r->exec, NULL, NULL, NULL);
  releasePendingPresentTex(r);
  execCacheFlush(r->exec);
  execDestroy(r->exec);
  r->exec = NULL;
}

static int restoreInitialPages(ReplayCtx *r, char why[320]) {
  if (r->nupages > 0u) {
    UniquePage *up = r->upages;
    const uint8_t *pbytes = r->pages_file.ptr;
    Mem *mem = r->mem;
    uint32_t nup = r->nupages;
    size_t nchunks = (nup < DIRTY_SCAN_CHUNKS) ? (size_t)nup : (size_t)DIRTY_SCAN_CHUNKS;
    __block _Atomic uint32_t null_pages = 0;
    dispatch_apply(nchunks, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t c) {
      size_t start = (size_t)(((uint64_t)c * nup) / nchunks);
      size_t end = (size_t)(((uint64_t)(c + 1u) * nup) / nchunks);
      for (size_t i = start; i < end; i++) {
        uint8_t *dst = (uint8_t *)(uintptr_t)memPageBytes(mem, up[i].live_phys);
        if (!dst) {
          atomic_fetch_add_explicit(&null_pages, 1u, memory_order_relaxed);
          continue;
        }
        if (up[i].is_zero) memset(dst, 0, MEM_PAGE);
        else memcpy(dst, pbytes + up[i].data_offset, MEM_PAGE);
        up[i].last_crc = crc32Page(dst);
      }
    });
    uint32_t nnull = atomic_load_explicit(&null_pages, memory_order_acquire);
    if (nnull > 0u) {
      snprintf(why, 320, "restoreInitialPages: memPageBytes returned NULL for %u page(s)", nnull);
      return 0;
    }
  }
  // Re-establish initial VA mappings via batched execMapSync (first unmap any mid-frame EXEC_OP_MAP ranges).
  if (!unmapReservedBatched(r, "restoreInitialPages", why)) return 0;
  return mapPageRunsBatched(r, 1, "restoreInitialPages", why);
}

static int flushUploadBatch(ReplayCtx *r, ExecOp *ops, ExecCopy *copies,
                            uint32_t *batch_n, uint64_t *stage_used, char why[320]) {
  if (*batch_n == 0u) return 1;
  ExecStream st = {
    .version = EXEC_VERSION,
    .nops = *batch_n,
    .ops = ops,
    .ncopies = *batch_n,
    .copies = copies,
  };
  uint64_t sub_no = execSubmit(r->exec, 0u, &st);
  if (!sub_no || !execWaitIdleNoFault(r->exec, 30000000000ull)) {
    if (sub_no) quiesceOrDestroyExec(r);
    snprintf(why, 320, "batched texture upload (%u ops, %llu bytes) failed or timed out",
             *batch_n, (unsigned long long)*stage_used);
    return 0;
  }
  *batch_n = 0u;
  *stage_used = 0u;
  return 1;
}

static void markCapTexWritable(ReplayCtx *r, uint32_t cap_h) {
  if (!cap_h || !r || !r->tex_writable) return;
  const FcapTexViewRec *v = findCapView(r->cap, cap_h);
  uint32_t base = v ? v->parent : cap_h;
  if (base < r->hmap_len) r->tex_writable[base] = 1u;
  if (cap_h < r->hmap_len) r->tex_writable[cap_h] = 1u;
}

static void buildTexWritableSet(ReplayCtx *r) {
  const LoadedCapture *cap = r->cap;
  if (!r->tex_writable) return;
  // 1. Any base texture whose Metal usage allows shader/RT/atomic writes.
  const uint32_t kWriteUsage = (uint32_t)(MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget | MTLTextureUsageShaderAtomic);
  for (uint32_t i = 0; i < cap->ntexs; i++) {
    if (cap->texs[i].usage & kWriteUsage) markCapTexWritable(r, cap->texs[i].handle);
  }
  // 2. Any texture bound to a write (UAV) view row.
  for (uint32_t i = 0; i < cap->nvrows; i++) {
    if (cap->vrows[i].write_handle) markCapTexWritable(r, cap->vrows[i].write_handle);
  }
  // 3. Any texture referenced as a pass target, copy/scale destination, clear target, or convert target.
  for (uint32_t ii = 0; ii < cap->nitems; ii++) {
    const FcapItemRec *it = &cap->items[ii];
    if (it->kind == FCAP_ITEM_SUBMIT) {
      const FcapStreamData *st = &it->u.submit;
      for (uint32_t i = 0; i < st->npasses; i++) {
        for (int k = 0; k < 8; k++) markCapTexWritable(r, st->passes[i].color[k].texture);
        markCapTexWritable(r, st->passes[i].depth.texture);
        markCapTexWritable(r, st->passes[i].stencil.texture);
      }
      for (uint32_t i = 0; i < st->ncopies; i++) {
        markCapTexWritable(r, st->copies[i].to_texture);
      }
      for (uint32_t i = 0; i < st->nclears; i++) {
        markCapTexWritable(r, st->clears[i].texture);
      }
    } else if (it->kind == FCAP_ITEM_CONVERT) {
      for (uint32_t j = 0; j < it->u.convert.njobs; j++) {
        markCapTexWritable(r, it->u.convert.jobs[j].texture);
      }
    }
  }
}

static int uploadSubresourcesFiltered(ReplayCtx *r, int only_writable, char why[320]) {
  const LoadedCapture *cap = r->cap;
  if (cap->nsubs == 0u) return 1;
  if (r->stage_pages == 0u) {
    snprintf(why, 320, "uploadAllSubresources: staging aperture uninitialized");
    return 0;
  }
  uint64_t stage_bytes = (uint64_t)r->stage_pages * MEM_PAGE;
  uint8_t **stage_ptrs = (uint8_t **)malloc((size_t)r->stage_pages * sizeof(uint8_t *));
  ExecOp *ops = (ExecOp *)malloc((size_t)UPLOAD_BATCH_MAX_OPS * sizeof(ExecOp));
  ExecCopy *copies = (ExecCopy *)malloc((size_t)UPLOAD_BATCH_MAX_OPS * sizeof(ExecCopy));
  if (!stage_ptrs || !ops || !copies) {
    free(stage_ptrs); free(ops); free(copies);
    snprintf(why, 320, "uploadAllSubresources: oom allocating batch buffers");
    return 0;
  }
  for (uint32_t p = 0; p < r->stage_pages; p++) {
    stage_ptrs[p] = (uint8_t *)(uintptr_t)memPageBytes(r->mem, r->stage_first + p);
    if (!stage_ptrs[p]) {
      free(stage_ptrs); free(ops); free(copies);
      snprintf(why, 320, "uploadAllSubresources: staging page %u NULL", p);
      return 0;
    }
  }

  uint32_t batch_n = 0u;
  uint64_t stage_used = 0u;
  int ok = 1;

  for (uint32_t i = 0; i < cap->nsubs && ok; i++) {
    const FcapTexSubRec *s = &cap->subs[i];
    const FcapTextureRec *t = findCapTex(cap, s->handle);
    if (!t) { snprintf(why, 320, "tex_sub references unknown texture %u", s->handle); ok = 0; break; }
    if (t->flags & FCAP_TEX_FLAG_LAZY) continue;
    if (only_writable && r->tex_writable && s->handle < r->hmap_len && !r->tex_writable[s->handle]) continue;
    ExecHandle live_h = mapHandle(r, s->handle);
    if (!live_h) { snprintf(why, 320, "tex_sub unmapped texture %u", s->handle); ok = 0; break; }
    if (s->data_offset > r->textures_file.len ||
        r->textures_file.len - s->data_offset < s->data_bytes) {
      snprintf(why, 320, "tex_sub %u out of textures.bin bounds", s->handle);
      ok = 0;
      break;
    }
    const uint8_t *src = r->textures_file.ptr + s->data_offset;
    uint32_t block = 1u;
    uint32_t elem = execCaptureFormatBytes(t->format, s->plane, &block);
    if (!elem || !block) {
      snprintf(why, 320, "tex_sub %u unsupported format %u plane %u", s->handle, t->format, s->plane);
      ok = 0;
      break;
    }
    uint32_t depth = s->depth ? s->depth : 1u;
    uint32_t total_brows = (s->height + block - 1u) / block;
    uint64_t row = s->row_bytes;
    if (!row || !total_brows || row > stage_bytes) {
      snprintf(why, 320, "tex_sub %u invalid row_bytes %llu (stage %llu)",
               s->handle, (unsigned long long)row, (unsigned long long)stage_bytes);
      ok = 0;
      break;
    }
    uint64_t z_stride = row * (uint64_t)total_brows;
    if (z_stride > s->data_bytes / depth) {
      snprintf(why, 320, "tex_sub %u data_bytes %llu too small for %u slices",
               s->handle, (unsigned long long)s->data_bytes, depth);
      ok = 0;
      break;
    }
    uint32_t brows_per = (uint32_t)(stage_bytes / row);
    if (!brows_per) brows_per = 1u;
    for (uint32_t z = 0; z < depth && ok; z++) {
      const uint8_t *zsrc = src + z_stride * (uint64_t)z;
      for (uint32_t by = 0; by < total_brows; by += brows_per) {
        uint32_t bh = (total_brows - by < brows_per) ? (total_brows - by) : brows_per;
        uint64_t chunk_bytes = row * bh;
        uint32_t y_px = by * block;
        uint32_t h_px = (bh * block < s->height - y_px) ? (bh * block) : (s->height - y_px);
        const uint8_t *csrc = zsrc + row * by;

        uint64_t off_aligned = (stage_used + (UPLOAD_ALIGN_BYTES - 1u)) &
                               ~(uint64_t)(UPLOAD_ALIGN_BYTES - 1u);
        if (batch_n >= UPLOAD_BATCH_MAX_OPS || off_aligned > stage_bytes ||
            chunk_bytes > stage_bytes - off_aligned) {
          if (!flushUploadBatch(r, ops, copies, &batch_n, &stage_used, why)) {
            ok = 0;
            break;
          }
          off_aligned = 0u;
        }
        for (uint64_t copied = 0; copied < chunk_bytes; ) {
          uint64_t st_off = off_aligned + copied;
          uint64_t pn = st_off / MEM_PAGE;
          uint64_t po = st_off % MEM_PAGE;
          uint64_t n = chunk_bytes - copied;
          if (n > MEM_PAGE - po) n = MEM_PAGE - po;
          memcpy(stage_ptrs[pn] + po, csrc + copied, (size_t)n);
          copied += n;
        }
        ops[batch_n] = (ExecOp){EXEC_OP_COPY, batch_n};
        copies[batch_n] = (ExecCopy){
          .kind       = EXEC_COPY_TO_TEXTURE,
          .to_texture = live_h,
          .to_level   = (uint16_t)s->level,
          .to_slice   = (uint16_t)s->slice,
          .plane      = s->plane,
          .from_va    = r->stage_va + off_aligned,
          .bytes      = chunk_bytes,
          .row_bytes  = row,
          .to_origin  = {0u, y_px, z},
          .size       = {s->width, h_px, 1u},
        };
        batch_n++;
        stage_used = off_aligned + chunk_bytes;
      }
    }
  }
  if (ok) {
    ok = flushUploadBatch(r, ops, copies, &batch_n, &stage_used, why);
  }
  free(stage_ptrs);
  free(ops);
  free(copies);
  return ok;
}

enum { MAX_MSL_SWAPS = 256 };

typedef struct {
  const char *msl_path;
  uint32_t pipe_handle;
  int stage; // 0=geometry, 1=pixel, 2=compute
} MslSwapSpec;

#define XN_BPLAN_MAGIC 0x4E504258u // "XBPN"
typedef struct {
  uint32_t magic;
  uint32_t nslots;
  uint64_t plan_hash;
} XnBplanHdr;

static int loadBplanSidecar(const char *path, ExecBindSlot **out_slots, uint32_t *out_nslots, uint64_t *out_hash) {
  *out_slots = NULL; *out_nslots = 0u; *out_hash = 0ull;
  struct stat st;
  if (!path || stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < (off_t)sizeof(XnBplanHdr)) return 0;
  FILE *fp = fopen(path, "rb");
  if (!fp) return 0;
  XnBplanHdr hdr;
  if (fread(&hdr, sizeof(hdr), 1, fp) != 1 || hdr.magic != XN_BPLAN_MAGIC || hdr.nslots == 0u || hdr.nslots > 4096u) {
    fclose(fp);
    return 0;
  }
  size_t need = (size_t)hdr.nslots * sizeof(ExecBindSlot);
  ExecBindSlot *slots = (ExecBindSlot *)malloc(need);
  if (!slots || fread(slots, sizeof(ExecBindSlot), hdr.nslots, fp) != hdr.nslots) {
    free(slots);
    fclose(fp);
    return 0;
  }
  fclose(fp);
  *out_slots = slots;
  *out_nslots = hdr.nslots;
  *out_hash = hdr.plan_hash;
  return 1;
}

typedef struct {
  int active;
  int matched;
  uint32_t pipe_handle;
  int stage; // 0=geometry, 1=pixel, 2=compute
  uint32_t wave_split;
  const void *lib_bytes;
  size_t lib_len;
  const ExecBindSlot *bind_slots;
  uint32_t nbind_slots;
  uint64_t bind_plan_hash;
} MslSwap;

typedef struct {
  Exec *exec;
  const ExecPipelineDesc *descs;
  ExecHandle *handles;
  char (*whys)[160];
  uint32_t count;
  _Atomic uint32_t next_idx;
  _Atomic int failed;
} PipeBuildPool;

static void *pipeBuildWorker(void *arg) {
  PipeBuildPool *pool = (PipeBuildPool *)arg;
  for (;;) {
    if (atomic_load_explicit(&pool->failed, memory_order_relaxed)) break;
    uint32_t i = atomic_fetch_add_explicit(&pool->next_idx, 1u, memory_order_relaxed);
    if (i >= pool->count) break;
    @autoreleasepool {
      ExecHandle h = execPipeline(pool->exec, &pool->descs[i], pool->whys[i]);
      pool->handles[i] = h;
      if (!h) atomic_store_explicit(&pool->failed, 1, memory_order_relaxed);
    }
  }
  return NULL;
}

static int setupObjects(ReplayCtx *r, MslSwap *swaps, uint32_t nswaps, uint32_t compile_jobs, char why[320]) {
  const LoadedCapture *cap = r->cap;
  g_phase = "setup_objects";

  r->hmap_len = cap->max_cap_handle + 1u;
  r->hmap = (ExecHandle *)calloc(r->hmap_len, sizeof(ExecHandle));
  r->tex_writable = (uint8_t *)calloc(r->hmap_len, sizeof(uint8_t));
  r->nrows_cap = cap->hdr.view_rows + 1u;
  r->row_write_cap = (uint32_t *)calloc(r->nrows_cap, sizeof(uint32_t));
  if (!r->hmap || !r->tex_writable || !r->row_write_cap) {
    snprintf(why, 320, "oom handle/row maps");
    return 0;
  }
  buildTexWritableSet(r);
  double t_obj0 = nowSec();

  // 1. Base textures.
  for (uint32_t i = 0; i < cap->ntexs; i++) {
    const FcapTextureRec *t = &cap->texs[i];
    ExecTextureDesc td = {
      .format  = t->format, .type = t->type,
      .width   = t->width,  .height = t->height, .depth = t->depth ? t->depth : 1u,
      .levels  = t->levels ? t->levels : 1u,
      .slices  = t->slices ? t->slices : 1u,
      .samples = t->samples ? t->samples : 1u,
      .usage   = t->usage,
    };
    ExecHandle h = (t->flags & FCAP_TEX_FLAG_LAZY)
                   ? execTextureLazy(r->exec, &td)
                   : execTexture(r->exec, &td);
    if (!h) {
      snprintf(why, 320, "execTexture failed for cap handle %u (fmt=%u %ux%u)",
               t->handle, t->format, t->width, t->height);
      return 0;
    }
    r->hmap[t->handle] = h;
  }
  if (!uploadSubresourcesFiltered(r, 0, why)) return 0;
  double t_tex_end = nowSec();

  // 2. Texture views.
  for (uint32_t i = 0; i < cap->nviews; i++) {
    const FcapTexViewRec *v = &cap->views[i];
    ExecHandle parent = mapHandle(r, v->parent);
    if (!parent) {
      snprintf(why, 320, "view %u references unknown parent %u", v->handle, v->parent);
      return 0;
    }
    ExecHandle h = execTextureViewTyped(r->exec, parent, v->format, v->type,
                                        v->level, v->levels, v->slice, v->slices);
    if (!h) {
      snprintf(why, 320, "execTextureViewTyped failed for view %u of %u", v->handle, v->parent);
      return 0;
    }
    r->hmap[v->handle] = h;
  }

  // 3. Pipelines (fail closed on any missing/failed pipeline — never drop draws/dispatches).
  // Prepare descriptors sequentially for deterministic validation, then run execPipeline in parallel
  // (up to compile_jobs threads, matching --precompile --jobs) so cold/swapped pipelines compile fast.
  if (cap->npipes > 0u) {
    ExecPipelineDesc *pdescs = (ExecPipelineDesc *)calloc(cap->npipes, sizeof(ExecPipelineDesc));
    ExecHandle *phandles = (ExecHandle *)calloc(cap->npipes, sizeof(ExecHandle));
    char (*pwhys)[160] = (char (*)[160])calloc(cap->npipes, sizeof(*pwhys));
    if (!pdescs || !phandles || !pwhys) {
      free(pdescs); free(phandles); free(pwhys);
      snprintf(why, 320, "oom pipeline descriptor table");
      return 0;
    }
    for (uint32_t i = 0; i < cap->npipes; i++) {
      const FcapPipelineRec *p = &cap->pipes[i];
      const void *libs[3] = {NULL, NULL, NULL};
      size_t lbytes[3] = {0, 0, 0};
      int matched_any = 0;
      CC_SHA256_CTX kh_ctx;
      for (int stg = 0; stg < 3; stg++) {
        MslSwap *hit = NULL;
        for (uint32_t si = 0; si < nswaps; si++) {
          if (swaps[si].active && swaps[si].pipe_handle == p->handle && swaps[si].stage == stg) {
            hit = &swaps[si];
            break;
          }
        }
        if (hit) {
          if (p->stage[stg].lib_bytes == 0u) {
            snprintf(why, 320, "--msl --pipe %u stage %d is not present in capture pipeline",
                     p->handle, stg);
            free(pdescs); free(phandles); free(pwhys);
            return 0;
          }
          hit->matched = 1;
          libs[stg] = hit->lib_bytes;
          lbytes[stg] = hit->lib_len;
          if (!matched_any) {
            CC_SHA256_Init(&kh_ctx);
            CC_SHA256_Update(&kh_ctx, p->key, (CC_LONG)sizeof(p->key));
            matched_any = 1;
          }
          uint32_t stg_u32 = (uint32_t)stg;
          uint64_t len_u64 = (uint64_t)hit->lib_len;
          CC_SHA256_Update(&kh_ctx, &stg_u32, (CC_LONG)sizeof(stg_u32));
          CC_SHA256_Update(&kh_ctx, &len_u64, (CC_LONG)sizeof(len_u64));
          const uint8_t *bp = (const uint8_t *)hit->lib_bytes;
          size_t rem = hit->lib_len;
          while (rem > 0) {
            CC_LONG chunk = (rem > (size_t)UINT32_MAX) ? UINT32_MAX : (CC_LONG)rem;
            CC_SHA256_Update(&kh_ctx, bp, chunk);
            bp += chunk;
            rem -= chunk;
          }
        } else if (p->stage[stg].lib_bytes > 0u) {
          if (p->stage[stg].lib_offset > r->blobs_file.len ||
              r->blobs_file.len - p->stage[stg].lib_offset < p->stage[stg].lib_bytes) {
            snprintf(why, 320, "pipeline %u stage %d blob out of bounds", p->handle, stg);
            free(pdescs); free(phandles); free(pwhys);
            return 0;
          }
          libs[stg] = r->blobs_file.ptr + p->stage[stg].lib_offset;
          lbytes[stg] = (size_t)p->stage[stg].lib_bytes;
        }
      }
      ExecPipelineDesc *d = &pdescs[i];
      d->geometry_lib   = libs[0]; d->geometry_bytes = lbytes[0];
      d->pixel_lib      = libs[1]; d->pixel_bytes    = lbytes[1];
      d->compute_lib    = libs[2]; d->compute_bytes  = lbytes[2];
      memcpy(d->key, p->key, sizeof(d->key));
      d->simd           = p->simd;
      memcpy(d->group, p->group, sizeof(d->group));
      memcpy(d->guest_group, p->guest_group, sizeof(d->guest_group));
      d->mesh           = p->mesh;
      d->targets        = p->targets;
      memcpy(d->format, p->format, sizeof(d->format));
      d->depth_format   = p->depth_format;
      d->samples        = p->samples;
      memcpy(d->blend, p->blend, sizeof(d->blend));
      memcpy(d->depth, p->depth, sizeof(d->depth));
      memcpy(d->stencil_front, p->stencil_front, sizeof(d->stencil_front));
      memcpy(d->stencil_back, p->stencil_back, sizeof(d->stencil_back));
      memcpy(d->write_mask, p->write_mask, sizeof(d->write_mask));
      d->strip_cut      = p->strip_cut;
      if (matched_any) {
        int any_nb = 0;
        for (uint32_t si = 0; si < nswaps; si++) {
          if (!swaps[si].active || swaps[si].pipe_handle != p->handle) continue;
          if (swaps[si].stage == 2) {
            if (swaps[si].wave_split > 1u) {
              d->wave_split = swaps[si].wave_split;
              d->group[0] = 64u; d->group[1] = 1u; d->group[2] = 1u;
              uint32_t ws_tag[2] = {0x5753504cu, d->wave_split};
              CC_SHA256_Update(&kh_ctx, ws_tag, (CC_LONG)sizeof(ws_tag));
            }
            if (swaps[si].bind_slots && swaps[si].nbind_slots > 0u) {
              d->bind_slots = swaps[si].bind_slots;
              d->nbind_slots = swaps[si].nbind_slots;
              d->bind_plan_hash = swaps[si].bind_plan_hash;
              any_nb = 1;
            }
          } else if (swaps[si].stage == 0 && swaps[si].bind_slots && swaps[si].nbind_slots > 0u) {
            d->geom_bind_slots = swaps[si].bind_slots;
            d->ngeom_bind_slots = swaps[si].nbind_slots;
            d->geom_bind_plan_hash = swaps[si].bind_plan_hash;
            any_nb = 1;
          } else if (swaps[si].stage == 1 && swaps[si].bind_slots && swaps[si].nbind_slots > 0u) {
            d->pixel_bind_slots = swaps[si].bind_slots;
            d->npixel_bind_slots = swaps[si].nbind_slots;
            d->pixel_bind_plan_hash = swaps[si].bind_plan_hash;
            any_nb = 1;
          }
        }
        if (any_nb) {
          ExecPipelineDesc fd = *d;
          int fb_ok = 1;
          for (int stg = 0; stg < 3; stg++) {
            const void *orig_ptr = NULL; size_t orig_len = 0;
            if (p->stage[stg].lib_bytes > 0u) {
              if (p->stage[stg].lib_offset <= r->blobs_file.len &&
                  r->blobs_file.len - p->stage[stg].lib_offset >= p->stage[stg].lib_bytes) {
                orig_ptr = r->blobs_file.ptr + p->stage[stg].lib_offset;
                orig_len = (size_t)p->stage[stg].lib_bytes;
              } else {
                fb_ok = 0;
              }
            }
            if (stg == 0) { fd.geometry_lib = orig_ptr; fd.geometry_bytes = orig_len; }
            else if (stg == 1) { fd.pixel_lib = orig_ptr; fd.pixel_bytes = orig_len; }
            else { fd.compute_lib = orig_ptr; fd.compute_bytes = orig_len; }
          }
          if (fb_ok) {
            fd.bind_slots = NULL; fd.nbind_slots = 0u; fd.bind_plan_hash = 0ull;
            fd.geom_bind_slots = NULL; fd.ngeom_bind_slots = 0u; fd.geom_bind_plan_hash = 0ull;
            fd.pixel_bind_slots = NULL; fd.npixel_bind_slots = 0u; fd.pixel_bind_plan_hash = 0ull;
            fd.fallback_pipeline = 0u;
            memcpy(fd.key, p->key, sizeof(fd.key));
            char fwhy[160] = {0};
            ExecHandle fh = execPipeline(r->exec, &fd, fwhy);
            if (fh) d->fallback_pipeline = fh;
          }
        }
        // Perturb pipeline cache key from original key + every matched stage swap so prod key isn't hit.
        FcapHash sh;
        CC_SHA256_Final(sh.b, &kh_ctx);
        memcpy(d->key, sh.b, sizeof(d->key));
      }
    }
    for (uint32_t si = 0; si < nswaps; si++) {
      if (swaps[si].active && !swaps[si].matched) {
        snprintf(why, 320, "--msl --pipe %u (stage %d) did not match any pipeline in capture",
                 swaps[si].pipe_handle, swaps[si].stage);
        free(pdescs); free(phandles); free(pwhys);
        return 0;
      }
    }
    uint32_t njobs = compile_jobs < 1u ? 1u : (compile_jobs > 4u ? 4u : compile_jobs);
    if (njobs > cap->npipes) njobs = cap->npipes;
    PipeBuildPool pool = {
      .exec = r->exec,
      .descs = pdescs,
      .handles = phandles,
      .whys = pwhys,
      .count = cap->npipes,
      .next_idx = 0u,
      .failed = 0,
    };
    if (njobs <= 1u) {
      pipeBuildWorker(&pool);
    } else {
      pthread_t thrs[4];
      uint32_t spawned = 0u;
      for (uint32_t t = 0; t + 1u < njobs; t++) {
        if (pthread_create(&thrs[spawned], NULL, pipeBuildWorker, &pool) == 0) spawned++;
      }
      pipeBuildWorker(&pool);
      for (uint32_t t = 0; t < spawned; t++) pthread_join(thrs[t], NULL);
    }
    for (uint32_t i = 0; i < cap->npipes; i++) {
      if (!phandles[i]) {
        snprintf(why, 320, "execPipeline failed for cap handle %u: %s", cap->pipes[i].handle, pwhys[i]);
        free(pdescs); free(phandles); free(pwhys);
        return 0;
      }
      r->hmap[cap->pipes[i].handle] = phandles[i];
    }
    if (r->variant_dir) {
      uint32_t arm_mask = 0u;
      if (r->variant_seq && r->variant_seq[0]) {
        for (const char *sp = r->variant_seq; *sp; sp++) {
          int d = (*sp >= '0' && *sp <= '9') ? (*sp - '0')
                : (*sp >= 'a' && *sp <= 'f') ? (10 + *sp - 'a')
                : (*sp >= 'A' && *sp <= 'F') ? (10 + *sp - 'A') : -1;
          if (d >= 0 && d < 16) arm_mask |= (1u << d);
        }
      } else {
        arm_mask = 0xfffeu;
      }
      typedef struct { uint32_t ent_idx, arm, cap_id; ExecHandle base_h; } VarJob;
      uint32_t nvj = 0u, cap_vj = 0u;
      VarJob *vjobs = NULL;
      ExecPipelineDesc *vdescs = NULL;
      ExecBindSlot **vslots_arr = NULL;
      NSMutableArray<NSData *> *vdatas = [NSMutableArray new];
      for (uint32_t i = 0; i < cap->npipes; i++) {
        if (pdescs[i].compute_bytes == 0u) continue;
        uint32_t cap_id = cap->pipes[i].handle;
        uint32_t ent_idx = UINT32_MAX;
        for (uint32_t arm = 1u; arm < 16u; arm++) {
          if (!(arm_mask & (1u << arm))) continue;
          char vpath[PATH_MAX];
          snprintf(vpath, sizeof(vpath), "%s/%u_%u.metallib", r->variant_dir, cap_id, arm);
          struct stat vst;
          if (stat(vpath, &vst) != 0 || !S_ISREG(vst.st_mode)) continue;
          NSData *vdata = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:vpath]];
          if (!vdata || vdata.length == 0u) {
            snprintf(why, 320, "failed reading variant metallib %s", vpath);
            for (uint32_t k = 0; k < nvj; k++) free(vslots_arr[k]);
            free(vjobs); free(vdescs); free(vslots_arr);
            free(pdescs); free(phandles); free(pwhys);
            return 0;
          }
          if (ent_idx == UINT32_MAX) {
            if (r->nvariants == r->cap_variants) {
              uint32_t nc = r->cap_variants ? r->cap_variants * 2u : 32u;
              ReplayVariantEntry *nv = (ReplayVariantEntry *)realloc(r->variants, (size_t)nc * sizeof(*nv));
              if (!nv) {
                snprintf(why, 320, "oom variants table");
                for (uint32_t k = 0; k < nvj; k++) free(vslots_arr[k]);
                free(vjobs); free(vdescs); free(vslots_arr);
                free(pdescs); free(phandles); free(pwhys);
                return 0;
              }
              r->variants = nv;
              r->cap_variants = nc;
            }
            ent_idx = r->nvariants++;
            memset(&r->variants[ent_idx], 0, sizeof(r->variants[ent_idx]));
            r->variants[ent_idx].cap_pipe = cap_id;
            r->variants[ent_idx].handles[0] = phandles[i];
          }
          if (nvj == cap_vj) {
            uint32_t nc = cap_vj ? cap_vj * 2u : 64u;
            VarJob *nj = (VarJob *)realloc(vjobs, (size_t)nc * sizeof(*nj));
            ExecPipelineDesc *nd = (ExecPipelineDesc *)realloc(vdescs, (size_t)nc * sizeof(*nd));
            ExecBindSlot **ns = (ExecBindSlot **)realloc(vslots_arr, (size_t)nc * sizeof(*ns));
            if (!nj || !nd || !ns) {
              snprintf(why, 320, "oom variant jobs");
              for (uint32_t k = 0; k < nvj; k++) free((ns ? ns : vslots_arr)[k]);
              free(nj ? nj : vjobs); free(nd ? nd : vdescs); free(ns ? ns : vslots_arr);
              free(pdescs); free(phandles); free(pwhys);
              return 0;
            }
            vjobs = nj; vdescs = nd; vslots_arr = ns; cap_vj = nc;
          }
          [vdatas addObject:vdata];
          ExecPipelineDesc vd = pdescs[i];
          vd.compute_lib = vdata.bytes;
          vd.compute_bytes = (size_t)vdata.length;
          vd.bind_slots = NULL;
          vd.nbind_slots = 0u;
          vd.bind_plan_hash = 0ull;
          vd.fallback_pipeline = phandles[i];
          ExecBindSlot *vslots = NULL;
          uint32_t vnslots = 0u;
          uint64_t vphash = 0ull;
          char bpath[PATH_MAX];
          snprintf(bpath, sizeof(bpath), "%s/%u_%u.bplan", r->variant_dir, cap_id, arm);
          if (!loadBplanSidecar(bpath, &vslots, &vnslots, &vphash)) {
            snprintf(bpath, sizeof(bpath), "%s/%u.bplan", r->variant_dir, cap_id);
            (void)loadBplanSidecar(bpath, &vslots, &vnslots, &vphash);
          }
          if (vslots && vnslots > 0u) {
            vd.bind_slots = vslots;
            vd.nbind_slots = vnslots;
            vd.bind_plan_hash = vphash;
          }
          vd.msc_abi = NULL;
          vd.msc_abi_bytes = 0u;
          {
            char mpath[PATH_MAX];
            snprintf(mpath, sizeof(mpath), "%s/%u_%u.mscabi", r->variant_dir, cap_id, arm);
            struct stat mst;
            if (stat(mpath, &mst) != 0 || !S_ISREG(mst.st_mode))
              snprintf(mpath, sizeof(mpath), "%s/%u.mscabi", r->variant_dir, cap_id);
            if (stat(mpath, &mst) == 0 && S_ISREG(mst.st_mode) && mst.st_size > 0) {
              NSData *mdata = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:mpath]];
              if (mdata && mdata.length > 0u) {
                [vdatas addObject:mdata];
                vd.msc_abi = mdata.bytes;
                vd.msc_abi_bytes = (uint32_t)mdata.length;
              }
            }
          }
          CC_SHA256_CTX vctx;
          CC_SHA256_Init(&vctx);
          CC_SHA256_Update(&vctx, vd.key, (CC_LONG)sizeof(vd.key));
          uint32_t arm_tag = arm;
          uint64_t vlen = (uint64_t)vd.compute_bytes;
          CC_SHA256_Update(&vctx, &arm_tag, (CC_LONG)sizeof(arm_tag));
          CC_SHA256_Update(&vctx, &vlen, (CC_LONG)sizeof(vlen));
          const uint8_t *bp = (const uint8_t *)vd.compute_lib;
          size_t rem = vd.compute_bytes;
          while (rem > 0u) {
            CC_LONG chunk = (rem > (size_t)UINT32_MAX) ? UINT32_MAX : (CC_LONG)rem;
            CC_SHA256_Update(&vctx, bp, chunk);
            bp += chunk;
            rem -= chunk;
          }
          CC_SHA256_Final(vd.key, &vctx);
          vjobs[nvj] = (VarJob){ ent_idx, arm, cap_id, phandles[i] };
          vdescs[nvj] = vd;
          vslots_arr[nvj] = vslots;
          nvj++;
        }
      }
      if (nvj > 0u) {
        ExecHandle *vhandles = (ExecHandle *)calloc(nvj, sizeof(*vhandles));
        char (*vwhys)[160] = (char (*)[160])calloc(nvj, sizeof(*vwhys));
        if (!vhandles || !vwhys) {
          snprintf(why, 320, "oom variant handles");
          free(vhandles); free(vwhys);
          for (uint32_t k = 0; k < nvj; k++) free(vslots_arr[k]);
          free(vjobs); free(vdescs); free(vslots_arr);
          free(pdescs); free(phandles); free(pwhys);
          return 0;
        }
        uint32_t vnjobs = njobs > nvj ? nvj : njobs;
        PipeBuildPool vpool = {
          .exec = r->exec,
          .descs = vdescs,
          .handles = vhandles,
          .whys = vwhys,
          .count = nvj,
          .next_idx = 0u,
          .failed = 0,
        };
        if (vnjobs <= 1u) {
          pipeBuildWorker(&vpool);
        } else {
          pthread_t vthrs[4];
          uint32_t vsp = 0u;
          for (uint32_t t = 0; t + 1u < vnjobs; t++) {
            if (pthread_create(&vthrs[vsp], NULL, pipeBuildWorker, &vpool) == 0) vsp++;
          }
          pipeBuildWorker(&vpool);
          for (uint32_t t = 0; t < vsp; t++) pthread_join(vthrs[t], NULL);
        }
        for (uint32_t k = 0; k < nvj; k++) {
          if (!vhandles[k]) {
            snprintf(why, 320, "execPipeline failed for variant pipe=%u arm=%u: %s",
                     vjobs[k].cap_id, vjobs[k].arm, vwhys[k]);
            free(vhandles); free(vwhys);
            for (uint32_t j = 0; j < nvj; j++) free(vslots_arr[j]);
            free(vjobs); free(vdescs); free(vslots_arr);
            free(pdescs); free(phandles); free(pwhys);
            return 0;
          }
          r->variants[vjobs[k].ent_idx].handles[vjobs[k].arm] = vhandles[k];
          fprintf(stderr, "ALT pipe=%u arm=%u bytes=%zu slots=%u base=%u var=%u\n",
                  vjobs[k].cap_id, vjobs[k].arm, vdescs[k].compute_bytes,
                  vdescs[k].nbind_slots, vjobs[k].base_h, vhandles[k]);
        }
        free(vhandles); free(vwhys);
      }
      for (uint32_t k = 0; k < nvj; k++) free(vslots_arr[k]);
      free(vjobs); free(vdescs); free(vslots_arr);
    }
    free(pdescs); free(phandles); free(pwhys);
  } else {
    for (uint32_t si = 0; si < nswaps; si++) {
      if (swaps[si].active && !swaps[si].matched) {
        snprintf(why, 320, "--msl --pipe %u (stage %d) did not match any pipeline in capture",
                 swaps[si].pipe_handle, swaps[si].stage);
        return 0;
      }
    }
  }

  // 4. View rows & sampler rows.
  double t_pipes_end = nowSec();
  {
    uint64_t wr_bytes = 0, tot_bytes = 0;
    uint32_t wr_subs = 0;
    for (uint32_t i = 0; i < cap->nsubs; i++) {
      tot_bytes += cap->subs[i].data_bytes;
      if (cap->subs[i].handle < r->hmap_len && r->tex_writable[cap->subs[i].handle]) {
        wr_subs++;
        wr_bytes += cap->subs[i].data_bytes;
      }
    }
    fprintf(stderr, "xn_replay: setup tex=%.2fs pipes=%.2fs (writable_repeat=%u/%u subs %.1f/%.1f MiB)\n",
            t_tex_end - t_obj0, t_pipes_end - t_tex_end, wr_subs, cap->nsubs,
            (double)wr_bytes / (1024.0 * 1024.0), (double)tot_bytes / (1024.0 * 1024.0));
  }
  for (uint32_t i = 0; i < cap->nvrows; i++) {
    const FcapViewRowRec *vr = &cap->vrows[i];
    ExecHandle rh = vr->read_handle ? mapHandle(r, vr->read_handle) : 0u;
    ExecHandle wh = vr->write_handle ? mapHandle(r, vr->write_handle) : 0u;
    if ((vr->read_handle && !rh) || (vr->write_handle && !wh)) {
      snprintf(why, 320, "view row %u references unmapped texture handle", vr->row);
      return 0;
    }
    if (!execViewRow(r->exec, vr->row, vr->generation, rh, wh, vr->word1, vr->word3)) {
      snprintf(why, 320, "execViewRow failed for row %u", vr->row);
      return 0;
    }
    if (vr->row < r->nrows_cap) r->row_write_cap[vr->row] = vr->write_handle;
  }
  for (uint32_t i = 0; i < cap->nsrows; i++) {
    const FcapSamplerRowRec *sr = &cap->srows[i];
    char swhy[96] = {0};
    if (execSamplerRow(r->exec, sr->row, sr->w, swhy) != EXEC_OK) {
      snprintf(why, 320, "execSamplerRow failed for row %u: %s", sr->row, swhy);
      return 0;
    }
  }
  return 1;
}

static int teardownPages(ReplayCtx *r) {
  if (!r->mem || !r->exec) return 1;
  if (execIsDead(r->exec)) return 0;
  int ok = unmapReservedBatched(r, "teardownPages", NULL);
  if (r->stage_va) {
    ExecMap smp = {.va = r->stage_va, .first_page = 0u, .pages = r->stage_pages};
    if (!execMapSync(r->exec, &smp, 1u, NULL, r->stage_pages)) ok = 0;
  }
  if (!ok || !execWaitIdleNoFault(r->exec, 10000000000ull)) return 0;
  for (uint32_t i = 0; i < r->nreserved; i++) {
    memRelease(r->mem, r->reserved[i].va, r->reserved[i].bytes);
  }
  for (uint32_t i = 0; i < r->nupages; i++) {
    if (r->upages[i].live_phys != MEM_NONE) memFree(r->mem, r->upages[i].live_phys, 1u);
  }
  if (r->stage_va) {
    memRelease(r->mem, r->stage_va, (uint64_t)r->stage_pages * MEM_PAGE);
    memFree(r->mem, r->stage_first, r->stage_pages);
  }
  return 1;
}

// Output recording helpers (fail-closed)

static void appendOut(ReplayCtx *r, const FcapOpId *op_id, FcapOutKind kind,
                      const char *res, const char *sub, FcapOutStatus status,
                      uint64_t bytes, const FcapHash *sha, const char *label) {
  FcapOutRec rec;
  memset(&rec, 0, sizeof(rec));
  rec.op_id  = *op_id;
  rec.kind   = kind;
  rec.status = status;
  rec.bytes  = bytes;
  if (sha) rec.sha256 = *sha;
  snprintf(rec.resource, sizeof(rec.resource), "%s", res ? res : "");
  snprintf(rec.sub, sizeof(rec.sub), "%s", sub ? sub : "");
  snprintf(rec.label, sizeof(rec.label), "%s", label ? label : "");
  FcapErr err;
  if (fcapRunAppend(&r->run, &rec, &err) != FCAP_OK) {
    r->run.meta.device_error++;
    fprintf(stderr, "xn_replay: failed appending output record: %s\n", err.what);
  }
}

static void hashTextureSlice(ReplayCtx *r, const FcapOpId *op_id, FcapOutKind kind,
                             uint32_t cap_handle, const char *sub_name,
                             uint32_t req_level, uint32_t req_slice, uint32_t layers,
                             uint32_t req_plane, int do_pixel_png, const char *png_tag) {
  char rname[64];
  snprintf(rname, sizeof(rname), "tex:%u", cap_handle);

  const FcapTextureRec *t = findCapTex(r->cap, cap_handle);
  uint32_t read_cap = cap_handle;
  uint32_t level = req_level;
  uint32_t slice = req_slice;
  if (!t) {
    const FcapTexViewRec *v = findCapView(r->cap, cap_handle);
    if (!v) {
      appendOut(r, op_id, kind, rname, sub_name, FCAP_OUT_UNCHECKED, 0, NULL, "unknown_tex_handle");
      return;
    }
    t = findCapTex(r->cap, v->parent);
    if (!t) {
      appendOut(r, op_id, kind, rname, sub_name, FCAP_OUT_UNCHECKED, 0, NULL, "unknown_parent_tex");
      return;
    }
    read_cap = v->parent;
    level = v->level + req_level;
    slice = v->slice + req_slice;
  }
  ExecHandle live_h = mapHandle(r, read_cap);
  if (live_h ? execTextureIsLazy(live_h) : ((t->flags & FCAP_TEX_FLAG_LAZY) != 0u)) {
    appendOut(r, op_id, kind, rname, sub_name, FCAP_OUT_UNCHECKED, 0, NULL, "lazy_texture");
    return;
  }
  if (t->samples > 1u) {
    appendOut(r, op_id, kind, rname, sub_name, FCAP_OUT_UNCHECKED, 0, NULL, "msaa_samples_gt_1");
    return;
  }
  uint32_t plane = req_plane;
  if (t->format == 260u && plane == 0u) plane = 1u;
  if (t->format != 260u && plane != 0u) plane = 0u;
  uint32_t block = 1u;
  uint32_t tb = execCaptureFormatBytes(t->format, plane, &block);
  if (!tb || !block) {
    appendOut(r, op_id, kind, rname, sub_name, FCAP_OUT_UNCHECKED, 0, NULL, "unsupported_format");
    return;
  }
  uint32_t W = mipDim(t->width, level);
  uint32_t H = mipDim(t->height, level);
  uint32_t D = (t->type == 7u) ? mipDim(t->depth, level) : 1u;
  uint32_t nlayers = layers ? layers : 1u;
  uint32_t max_sl = t->slices ? t->slices : 1u;
  if (slice >= max_sl || nlayers > max_sl - slice) {
    appendOut(r, op_id, kind, rname, sub_name, FCAP_OUT_UNCHECKED, 0, NULL, "slice_out_of_range");
    return;
  }
  uint64_t row = ((uint64_t)W + block - 1u) / block * tb;
  uint64_t slice_bytes = row * (((uint64_t)H + block - 1u) / block) * D;
  uint64_t total_bytes = slice_bytes * nlayers;
  if (!total_bytes || total_bytes > (256ull << 20)) {
    appendOut(r, op_id, kind, rname, sub_name, FCAP_OUT_UNCHECKED, 0, NULL, "tex_size_invalid");
    return;
  }
  uint8_t *buf = (uint8_t *)malloc((size_t)total_bytes);
  if (!buf) {
    appendOut(r, op_id, kind, rname, sub_name, FCAP_OUT_UNCHECKED, 0, NULL, "oom_readback");
    return;
  }
  int ok = (live_h != 0u);
  for (uint32_t l = 0; ok && l < nlayers; l++) {
    uint32_t reg[6] = {0u, 0u, 0u, W, H, D};
    ok = execReadTexturePlane(r->exec, live_h, level, slice + l, plane, reg,
                              buf + (size_t)l * (size_t)slice_bytes, (size_t)slice_bytes);
  }
  if (!ok) {
    free(buf);
    appendOut(r, op_id, kind, rname, sub_name, FCAP_OUT_UNCHECKED, 0, NULL, "readback_failed");
    return;
  }
  FcapHash sha;
  sha256Hw(buf, (size_t)total_bytes, &sha);
  const char *dump_dir = getenv("XNATIVE_REPLAY_DUMP_TEX");
  const char *dump_sub = getenv("XNATIVE_REPLAY_DUMP_SUB");
  const char *dump_op = getenv("XNATIVE_REPLAY_DUMP_OP");
  int dump_hit = 0;
  if (dump_dir && dump_dir[0]) {
    if (dump_sub && dump_sub[0]) {
      dump_hit = (op_id->submission == (uint32_t)strtoul(dump_sub, NULL, 10)) &&
                 (!dump_op || !dump_op[0] || op_id->op_ord == (uint32_t)strtoul(dump_op, NULL, 10));
    } else {
      dump_hit = ((op_id->submission == 47484 && op_id->op_ord == 10) ||
                  (op_id->submission == 47551 && op_id->op_ord == 56));
    }
  }
  if (dump_hit) {
    char dp[512];
    snprintf(dp, sizeof dp, "%s/s%llu_o%u_%s_%s_fmt%u_%ux%u.bin", dump_dir,
             (unsigned long long)op_id->submission, op_id->op_ord, rname, sub_name,
             t->format, W, H);
    for (char *p = dp + strlen(dump_dir) + 1; *p; p++) if (*p == ':') *p = '_';
    FILE *df = fopen(dp, "wb");
    if (df) { fwrite(buf, 1, (size_t)total_bytes, df); fclose(df); }
  }
  char stats[128] = {0};
  if (do_pixel_png && D == 1u) {
    analyzePixelsAndMaybePng(r, op_id, png_tag ? png_tag : sub_name,
                             t->format, tb, W, H, buf, stats);
  }
  free(buf);
  appendOut(r, op_id, kind, rname, sub_name, FCAP_OUT_OK, total_bytes, &sha, stats);
}

static void hashGuestBuffer(ReplayCtx *r, const FcapOpId *op_id, FcapOutKind kind,
                            const char *res_prefix, uint64_t va, uint64_t bytes,
                            const char *sub_name, const char *label) {
  char rname[64];
  snprintf(rname, sizeof(rname), "%s:0x%llx", res_prefix, (unsigned long long)va);
  if (!bytes || bytes > (256ull << 20)) {
    appendOut(r, op_id, kind, rname, sub_name, FCAP_OUT_UNCHECKED, 0, NULL, "buffer_size_invalid");
    return;
  }
  uint8_t *buf = (uint8_t *)malloc((size_t)bytes);
  if (!buf) {
    appendOut(r, op_id, kind, rname, sub_name, FCAP_OUT_UNCHECKED, 0, NULL, "oom_buffer_read");
    return;
  }
  if (!readGuestBytes(r->mem, va, buf, (size_t)bytes)) {
    free(buf);
    appendOut(r, op_id, kind, rname, sub_name, FCAP_OUT_UNCHECKED, 0, NULL, "unmapped_guest_va");
    return;
  }
  FcapHash sha;
  sha256Hw(buf, (size_t)bytes, &sha);
  free(buf);
  appendOut(r, op_id, kind, rname, sub_name, FCAP_OUT_OK, bytes, &sha, label);
}

static void hashTextureRect(ReplayCtx *r, const FcapOpId *op_id, FcapOutKind kind,
                            uint32_t cap_handle, const char *sub_name,
                            const int32_t src_rect[4], int do_pixel_png, const char *png_tag) {
  int has_rect = (src_rect && (src_rect[0] || src_rect[1] || src_rect[2] || src_rect[3]));
  if (!has_rect) {
    hashTextureSlice(r, op_id, kind, cap_handle, sub_name, 0u, 0u, 1u, 0u, do_pixel_png, png_tag);
    return;
  }
  char rname[64];
  snprintf(rname, sizeof(rname), "tex:%u", cap_handle);
  const FcapTextureRec *t = findCapTex(r->cap, cap_handle);
  uint32_t read_cap = cap_handle, level = 0u, slice = 0u;
  if (!t) {
    const FcapTexViewRec *v = findCapView(r->cap, cap_handle);
    if (!v || !(t = findCapTex(r->cap, v->parent))) {
      appendOut(r, op_id, kind, rname, sub_name, FCAP_OUT_UNCHECKED, 0, NULL, "unknown_tex_handle");
      return;
    }
    read_cap = v->parent;
    level = v->level;
    slice = v->slice;
  }
  uint32_t W = mipDim(t->width, level), H = mipDim(t->height, level);
  if (src_rect[0] < 0 || src_rect[1] < 0 || src_rect[2] <= src_rect[0] || src_rect[3] <= src_rect[1] ||
      (uint32_t)src_rect[2] > W || (uint32_t)src_rect[3] > H) {
    r->run.meta.device_error++;
    appendOut(r, op_id, kind, rname, sub_name, FCAP_OUT_UNCHECKED, 0, NULL, "invalid_present_src_rect");
    return;
  }
  if (src_rect[0] == 0 && src_rect[1] == 0 && (uint32_t)src_rect[2] == W && (uint32_t)src_rect[3] == H) {
    hashTextureSlice(r, op_id, kind, cap_handle, sub_name, 0u, 0u, 1u, 0u, do_pixel_png, png_tag);
    return;
  }
  uint32_t rw = (uint32_t)(src_rect[2] - src_rect[0]);
  uint32_t rh = (uint32_t)(src_rect[3] - src_rect[1]);
  uint32_t plane = (t->format == 260u) ? 1u : 0u;
  uint32_t block = 1u;
  uint32_t tb = execCaptureFormatBytes(t->format, plane, &block);
  ExecHandle live_h = mapHandle(r, read_cap);
  int is_lazy = live_h ? execTextureIsLazy(live_h) : ((t->flags & FCAP_TEX_FLAG_LAZY) != 0u);
  if (!tb || block != 1u || t->samples > 1u || is_lazy) {
    appendOut(r, op_id, kind, rname, sub_name, FCAP_OUT_UNCHECKED, 0, NULL, "unsupported_present_rect_fmt");
    return;
  }
  uint64_t total_bytes = (uint64_t)rw * (uint64_t)rh * (uint64_t)tb;
  if (!total_bytes || total_bytes > (256ull << 20)) {
    appendOut(r, op_id, kind, rname, sub_name, FCAP_OUT_UNCHECKED, 0, NULL, "tex_size_invalid");
    return;
  }
  uint8_t *buf = (uint8_t *)malloc((size_t)total_bytes);
  if (!buf) {
    appendOut(r, op_id, kind, rname, sub_name, FCAP_OUT_UNCHECKED, 0, NULL, "oom_readback");
    return;
  }
  uint32_t reg[6] = {(uint32_t)src_rect[0], (uint32_t)src_rect[1], 0u, rw, rh, 1u};
  int ok = live_h && execReadTexturePlane(r->exec, live_h, level, slice, plane, reg, buf, (size_t)total_bytes);
  if (!ok) {
    free(buf);
    appendOut(r, op_id, kind, rname, sub_name, FCAP_OUT_UNCHECKED, 0, NULL, "readback_failed");
    return;
  }
  FcapHash sha;
  sha256Hw(buf, (size_t)total_bytes, &sha);
  char stats[128] = {0};
  if (do_pixel_png) {
    analyzePixelsAndMaybePng(r, op_id, png_tag ? png_tag : sub_name, t->format, tb, rw, rh, buf, stats);
  }
  free(buf);
  appendOut(r, op_id, kind, rname, sub_name, FCAP_OUT_OK, total_bytes, &sha, stats);
}

static void replayPresentSink(void *ctx, void *mtl_tex, uint64_t frame_no,
                              ExecPresentReleaseFn release_fn, void *release_ctx) {
  (void)frame_no;
  ReplayCtx *r = (ReplayCtx *)ctx;
  if (!r || !r->present_sync_init) {
    if (release_fn) release_fn(release_ctx);
    return;
  }
  int handed_off = 0;
  pthread_mutex_lock(&r->present_mu);
  r->present_calls++;
  if (r->want_present_tex && mtl_tex && !r->present_tex) {
    r->present_tex = (__bridge id<MTLTexture>)mtl_tex;
    r->present_rel_fn = release_fn;
    r->present_rel_ctx = release_ctx;
    handed_off = 1;
  }
  pthread_cond_broadcast(&r->present_cv);
  pthread_mutex_unlock(&r->present_mu);
  if (!handed_off && release_fn) release_fn(release_ctx);
}

static int waitPresentCalls(ReplayCtx *r, uint64_t target_calls, uint32_t timeout_ms) {
  if (!r || !r->present_sync_init) return 0;
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  ts.tv_sec += (time_t)(timeout_ms / 1000u);
  ts.tv_nsec += (long)((timeout_ms % 1000u) * 1000000u);
  if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
  pthread_mutex_lock(&r->present_mu);
  while (r->present_calls < target_calls) {
    if (pthread_cond_timedwait(&r->present_cv, &r->present_mu, &ts) == ETIMEDOUT) break;
  }
  int ok = (r->present_calls >= target_calls);
  pthread_mutex_unlock(&r->present_mu);
  return ok;
}

static int hashMtlTexture2D(ReplayCtx *r, id<MTLTexture> tex, FcapHash *out_sha, uint64_t *out_bytes) {
  if (!r || !r->dev || !r->readback_q || !tex) return 0;
  NSUInteger w = tex.width, h = tex.height;
  uint32_t bpp = 0;
  if (tex.pixelFormat == MTLPixelFormatBGRA8Unorm || tex.pixelFormat == MTLPixelFormatRGBA8Unorm ||
      tex.pixelFormat == MTLPixelFormatBGRA8Unorm_sRGB || tex.pixelFormat == MTLPixelFormatRGBA8Unorm_sRGB) {
    bpp = 4u;
  } else if (tex.pixelFormat == MTLPixelFormatRGBA16Float) {
    bpp = 8u;
  } else {
    return 0;
  }
  uint64_t row_bytes = (uint64_t)w * bpp;
  uint64_t total_bytes = row_bytes * (uint64_t)h;
  if (!total_bytes || total_bytes > (256ull << 20)) return 0;
  id<MTLBuffer> sb = [r->dev newBufferWithLength:(NSUInteger)total_bytes options:MTLResourceStorageModeShared];
  if (!sb) return 0;
  id<MTLCommandBuffer> cb = [r->readback_q commandBuffer];
  id<MTLBlitCommandEncoder> bl = cb ? [cb blitCommandEncoder] : nil;
  if (!bl) return 0;
  [bl copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
           sourceSize:MTLSizeMake(w, h, 1) toBuffer:sb destinationOffset:0
    destinationBytesPerRow:(NSUInteger)row_bytes destinationBytesPerImage:(NSUInteger)total_bytes];
  [bl endEncoding];
  [cb commit];
  [cb waitUntilCompleted];
  if (cb.status != MTLCommandBufferStatusCompleted) return 0;
  sha256Hw(sb.contents, (size_t)total_bytes, out_sha);
  *out_bytes = total_bytes;
  return 1;
}

static void recordClockMask(ReplayCtx *r, uint64_t va, uint32_t bytes) {
  if (!bytes) return;
  uint64_t done = 0;
  while (done < (uint64_t)bytes) {
    uint64_t cur = va + done;
    uint32_t po = (uint32_t)(cur % MEM_PAGE);
    uint32_t chunk = (uint32_t)(MEM_PAGE - po);
    if ((uint64_t)chunk > (uint64_t)bytes - done) chunk = (uint32_t)((uint64_t)bytes - done);
    uint32_t lpg = memGpuPageAt(r->mem, cur);
    if (lpg != MEM_NONE) {
      if (r->nclock_ranges == r->cap_clock_ranges) {
        uint32_t ncap = r->cap_clock_ranges ? r->cap_clock_ranges * 2u : 16u;
        ClockMaskRange *np = (ClockMaskRange *)realloc(r->clock_ranges, (size_t)ncap * sizeof(*np));
        if (!np) {
          r->run.meta.device_error++;
          return;
        }
        r->clock_ranges = np;
        r->cap_clock_ranges = ncap;
      }
      r->clock_ranges[r->nclock_ranges++] = (ClockMaskRange){lpg, po, chunk};
    }
    done += chunk;
  }
}

// Resync 64-bit CRC32C for pages covering [va, va + bytes) after explicit buffer/label ops.
static void resyncPageCrcsForRange(ReplayCtx *r, uint64_t va, uint64_t bytes) {
  if (!bytes) return;
  uint64_t start = va & ~(MEM_PAGE - 1u);
  uint64_t end = (va + bytes + MEM_PAGE - 1u) & ~(MEM_PAGE - 1u);
  for (uint64_t a = start; a < end; a += MEM_PAGE) {
    uint32_t lpg = memGpuPageAt(r->mem, a);
    if (lpg == MEM_NONE) continue;
    const void *p = memPageBytes(r->mem, lpg);
    if (!p) continue;
    uint64_t crc = crc32Page(p);
    for (uint32_t i = 0; i < r->nupages; i++) {
      if (r->upages[i].live_phys == lpg) {
        r->upages[i].last_crc = crc;
        break;
      }
    }
  }
}

// Parallel dirty-page scan across all unique guest physical pages.
// Uses a 64-bit 4-way hardware CRC32C dirty-page detector across 64 coarse GCD chunks with
// preallocated scratch buffers, then computes full cryptographic SHA-256 on every changed page.
static void scanDirtyWritablePages(ReplayCtx *r, const FcapOpId *op_id) {
  if (r->nupages == 0u) return;
  uint8_t *changed = r->dirty_changed;
  uint8_t *unreadable = r->dirty_unreadable;
  uint64_t *new_crc = r->dirty_new_crc;
  if (!changed || !unreadable || !new_crc) {
    r->run.meta.device_error++;
    appendOut(r, op_id, FCAP_OUT_BUF, "buf:all", "dirty_scan", FCAP_OUT_UNCHECKED, 0, NULL, "oom_dirty_scan");
    return;
  }

  UniquePage *up = r->upages;
  Mem *mem = r->mem;
  uint32_t nup = r->nupages;
  size_t nchunks = (nup < DIRTY_SCAN_CHUNKS) ? (size_t)nup : (size_t)DIRTY_SCAN_CHUNKS;
  uint8_t *chunk_flags = r->dirty_chunk_flag;
  dispatch_apply(nchunks, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t c) {
    size_t start = (size_t)(((uint64_t)c * nup) / nchunks);
    size_t end = (size_t)(((uint64_t)(c + 1u) * nup) / nchunks);
    uint8_t any = 0u;
    for (size_t i = start; i < end; i++) {
      const void *p = memPageBytes(mem, up[i].live_phys);
      if (!p) {
        unreadable[i] = 1u;
        any = 1u;
        continue;
      }
      uint64_t h = crc32Page(p);
      if (h != up[i].last_crc) {
        new_crc[i] = h;
        changed[i] = 1u;
        any = 1u;
      }
    }
    chunk_flags[c] = any;
  });

  // Deterministic order: emit changed pages (or fail-closed UNCHECKED for any unreadable page),
  // resetting per-page flags to 0 in place so clean chunks incur zero serial work or memset traffic.
  for (size_t c = 0; c < nchunks; c++) {
    if (!chunk_flags[c]) continue;
    chunk_flags[c] = 0u;
    size_t start = (size_t)(((uint64_t)c * nup) / nchunks);
    size_t end = (size_t)(((uint64_t)(c + 1u) * nup) / nchunks);
    for (size_t i = start; i < end; i++) {
      uint8_t is_unrd = unreadable[i];
      uint8_t is_chg = changed[i];
      if (!is_unrd && !is_chg) continue;
      unreadable[i] = 0u;
      changed[i] = 0u;

      char rname[64];
      if (up[i].canonical_va) snprintf(rname, sizeof(rname), "buf:0x%llx", (unsigned long long)up[i].canonical_va);
      else snprintf(rname, sizeof(rname), "buf:phys%u", up[i].cap_phys);

      if (is_unrd) {
        r->run.meta.device_error++;
        appendOut(r, op_id, FCAP_OUT_BUF, rname, "page", FCAP_OUT_UNCHECKED, 0, NULL, "unreadable_page");
        continue;
      }
      up[i].last_crc = new_crc[i];
      const uint8_t *p = (const uint8_t *)memPageBytes(mem, up[i].live_phys);
      if (!p) {
        r->run.meta.device_error++;
        appendOut(r, op_id, FCAP_OUT_BUF, rname, "page", FCAP_OUT_UNCHECKED, 0, NULL, "unreadable_page");
        continue;
      }
      uint8_t copy[MEM_PAGE];
      const uint8_t *hash_src = p;
      // Mask out any GPU clock timestamp bytes targeting this physical page (works across all VA aliases/remaps).
      if (r->nclock_ranges > 0u) {
        int masked = 0;
        for (uint32_t ci = 0; ci < r->nclock_ranges; ci++) {
          if (r->clock_ranges[ci].live_phys != up[i].live_phys) continue;
          uint32_t po = r->clock_ranges[ci].page_off;
          uint32_t ln = r->clock_ranges[ci].len;
          if (po < MEM_PAGE && ln > 0u) {
            if (ln > MEM_PAGE - po) ln = MEM_PAGE - po;
            if (!masked) { memcpy(copy, p, MEM_PAGE); masked = 1; }
            memset(copy + po, 0, ln);
          }
        }
        if (masked) hash_src = copy;
      }
      FcapHash sha;
      sha256Hw(hash_src, MEM_PAGE, &sha);
      appendOut(r, op_id, FCAP_OUT_BUF, rname, "page", FCAP_OUT_OK, MEM_PAGE, &sha, "dirty_page");
    }
  }
}

static int cmpU32(const void *a, const void *b) {
  uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
  return (x > y) - (x < y);
}

// Drain GPU UAV-dirty row bitset completely and hash every modified compute-writable texture.
static void hashDirtyUavTextures(ReplayCtx *r, const FcapOpId *op_id) {
  uint32_t *cap_hs = NULL;
  uint32_t ncap_hs = 0, cap_cap_hs = 0;
  uint32_t batch[1024];
  for (;;) {
    uint32_t n = execDrainUavDirty(r->exec, batch, 1024u);
    if (n == 0u) break;
    for (uint32_t i = 0; i < n; i++) {
      uint32_t row = batch[i];
      if (row >= r->nrows_cap) continue;
      uint32_t cap_h = r->row_write_cap[row];
      if (!cap_h) continue;
      if (ncap_hs == cap_cap_hs) {
        uint32_t next = cap_cap_hs ? cap_cap_hs * 2u : 64u;
        uint32_t *np = (uint32_t *)realloc(cap_hs, (size_t)next * sizeof(uint32_t));
        if (!np) {
          free(cap_hs);
          r->run.meta.device_error++;
          appendOut(r, op_id, FCAP_OUT_TEX_UAV, "tex:uav", "dirty", FCAP_OUT_UNCHECKED, 0, NULL, "oom_uav_dirty");
          return;
        }
        cap_hs = np;
        cap_cap_hs = next;
      }
      cap_hs[ncap_hs++] = cap_h;
    }
    if (n < 1024u) break;
  }
  if (ncap_hs == 0u) { free(cap_hs); return; }
  qsort(cap_hs, ncap_hs, sizeof(uint32_t), cmpU32);
  uint32_t last_cap = 0u;
  for (uint32_t i = 0; i < ncap_hs; i++) {
    uint32_t cap_h = cap_hs[i];
    if (cap_h == last_cap) continue;
    last_cap = cap_h;
    const FcapTexViewRec *v = findCapView(r->cap, cap_h);
    if (v) {
      uint32_t nl = v->levels ? v->levels : 1u;
      uint32_t ns = v->slices ? v->slices : 1u;
      for (uint32_t lv = 0; lv < nl; lv++) {
        for (uint32_t sl = 0; sl < ns; sl++) {
          char sub[64];
          snprintf(sub, sizeof(sub), "l%u:s%u:p0", lv, sl);
          hashTextureSlice(r, op_id, FCAP_OUT_TEX_UAV, cap_h, sub, lv, sl, 1u, 0u, 0, NULL);
        }
      }
    } else {
      const FcapTextureRec *t = findCapTex(r->cap, cap_h);
      uint32_t nl = (t && t->levels) ? t->levels : 1u;
      uint32_t ns = (t && t->slices) ? t->slices : 1u;
      for (uint32_t lv = 0; lv < nl; lv++) {
        for (uint32_t sl = 0; sl < ns; sl++) {
          char sub[64];
          snprintf(sub, sizeof(sub), "l%u:s%u:p0", lv, sl);
          hashTextureSlice(r, op_id, FCAP_OUT_TEX_UAV, cap_h, sub, lv, sl, 1u, 0u, 0, NULL);
        }
      }
    }
  }
  free(cap_hs);
}

// Stream remapping

static void freeStreamData(FcapStreamData *sd) {
  FcapItemRec tmp;
  memset(&tmp, 0, sizeof(tmp));
  tmp.kind = FCAP_ITEM_SUBMIT;
  tmp.u.submit = *sd;
  fcapItemFree(&tmp);
  memset(sd, 0, sizeof(*sd));
}

static int remapStream(ReplayCtx *r, const FcapStreamData *src, FcapStreamData *dst, char why[320]) {
  memset(dst, 0, sizeof(*dst));
  dst->flags        = src->flags;
  dst->nops         = src->nops;
  dst->npasses      = src->npasses;
  dst->ndraws       = src->ndraws;
  dst->ndispatches  = src->ndispatches;
  dst->ncopies      = src->ncopies;
  dst->nclears      = src->nclears;
  dst->nrects       = src->nrects;
  dst->nbarriers    = src->nbarriers;
  dst->nlabels      = src->nlabels;
  dst->nresolves    = src->nresolves;
  dst->nmaps        = src->nmaps;
  dst->npage_list   = src->npage_list;
  dst->nrasters     = src->nrasters;
  dst->nbinds       = src->nbinds;
  dst->nbuild_as    = src->nbuild_as;
  dst->ncopy_as     = src->ncopy_as;
  dst->nrt_geoms    = src->nrt_geoms;
  dst->upload_bytes = src->upload_bytes;

#define DUP_ARR(cnt, field) do { \
  if (src->cnt > 0u) { \
    size_t b_ = (size_t)src->cnt * sizeof(*src->field); \
    dst->field = malloc(b_); \
    if (!dst->field) { freeStreamData(dst); snprintf(why, 320, "oom dup " #field); return 0; } \
    memcpy(dst->field, src->field, b_); \
  } \
} while (0)
  DUP_ARR(nops, ops);
  DUP_ARR(npasses, passes);
  DUP_ARR(ndraws, draws);
  DUP_ARR(ndispatches, dispatches);
  DUP_ARR(ncopies, copies);
  DUP_ARR(nclears, clears);
  DUP_ARR(nrects, rects);
  DUP_ARR(nbarriers, barriers);
  DUP_ARR(nlabels, labels);
  DUP_ARR(nresolves, resolves);
  DUP_ARR(nmaps, maps);
  DUP_ARR(npage_list, page_list);
  DUP_ARR(nrasters, rasters);
  DUP_ARR(nbinds, binds);
  DUP_ARR(nbuild_as, build_as);
  DUP_ARR(ncopy_as, copy_as);
  DUP_ARR(nrt_geoms, rt_geoms);
  if (src->upload_bytes > 0u) {
    dst->upload = (uint8_t *)malloc((size_t)src->upload_bytes);
    if (!dst->upload) { freeStreamData(dst); snprintf(why, 320, "oom dup upload"); return 0; }
    memcpy(dst->upload, src->upload, (size_t)src->upload_bytes);
  }
#undef DUP_ARR

  for (uint32_t i = 0; i < dst->npasses; i++) {
    for (int k = 0; k < 8; k++) dst->passes[i].color[k].texture = mapHandle(r, dst->passes[i].color[k].texture);
    dst->passes[i].depth.texture   = mapHandle(r, dst->passes[i].depth.texture);
    dst->passes[i].stencil.texture = mapHandle(r, dst->passes[i].stencil.texture);
  }
  for (uint32_t i = 0; i < dst->ndraws; i++) {
    dst->draws[i].pipeline = mapHandle(r, dst->draws[i].pipeline);
  }
  for (uint32_t i = 0; i < dst->ndispatches; i++) {
    dst->dispatches[i].pipeline = mapHandle(r, dst->dispatches[i].pipeline);
  }
  for (uint32_t i = 0; i < dst->ncopies; i++) {
    ExecCopy *cp = &dst->copies[i];
    cp->from_texture = mapHandle(r, cp->from_texture);
    cp->to_texture   = mapHandle(r, cp->to_texture);
    if (cp->kind == EXEC_COPY_SCALE) {
      ExecHandle zh = mapHandle(r, (uint32_t)(cp->from_va & 0xffffffffu));
      ExecHandle mh = mapHandle(r, (uint32_t)(cp->from_va >> 32));
      ExecHandle rh = mapHandle(r, (uint32_t)(cp->to_va & 0xffffffffu));
      cp->from_va = (uint64_t)zh | ((uint64_t)mh << 32);
      cp->to_va   = (uint64_t)rh | (cp->to_va & 0xffffffff00000000ull);
    }
  }
  for (uint32_t i = 0; i < dst->nclears; i++) {
    dst->clears[i].texture = mapHandle(r, dst->clears[i].texture);
  }
  for (uint32_t i = 0; i < dst->npage_list; i++) {
    if (dst->page_list[i] == MEM_NONE) continue;
    int32_t idx = phashFind(r, dst->page_list[i]);
    if (idx < 0) {
      r->run.meta.unknown_objects++;
      uint32_t bad_pg = dst->page_list[i];
      freeStreamData(dst);
      snprintf(why, 320, "EXEC_OP_MAP references unknown physical page %u", bad_pg);
      return 0;
    }
    dst->page_list[i] = r->upages[idx].live_phys;
  }
  if (r->run.meta.unknown_objects > 0u) {
    freeStreamData(dst);
    snprintf(why, 320, "stream contains %u unmapped handle(s)", r->run.meta.unknown_objects);
    return 0;
  }
  return 1;
}

typedef struct {
  uint64_t id;
  uint64_t *cell_ptr;
  ExecFence *fence;
} StableFence;

static StableFence *g_fences = NULL;
static uint32_t g_nfences = 0, g_cap_fences = 0;

static ExecFence *acquireFence(Exec *e, uint64_t fence_id, uint64_t initial_cell) {
  for (uint32_t i = 0; i < g_nfences; i++) {
    if (g_fences[i].id == fence_id) return g_fences[i].fence;
  }
  if (g_nfences == g_cap_fences) {
    uint32_t ncap = g_cap_fences ? g_cap_fences * 2u : 32u;
    StableFence *np = (StableFence *)realloc(g_fences, (size_t)ncap * sizeof(*np));
    if (!np) return NULL;
    g_fences = np;
    g_cap_fences = ncap;
  }
  uint64_t *cell = (uint64_t *)calloc(1u, sizeof(uint64_t));
  if (!cell) return NULL;
  *cell = initial_cell;
  ExecFence *f = execFence(e, cell);
  if (!f) { free(cell); return NULL; }
  g_fences[g_nfences++] = (StableFence){fence_id, cell, f};
  return f;
}

static void resetFencesCells(const LoadedCapture *cap) {
  for (uint32_t i = 0; i < g_nfences; i++) {
    uint64_t init_val = 0;
    for (uint32_t k = 0; k < cap->nitems; k++) {
      const FcapItemRec *it = &cap->items[k];
      if ((it->kind == FCAP_ITEM_SIGNAL || it->kind == FCAP_ITEM_WAIT) &&
          it->u.fence.fence_id == g_fences[i].id) {
        init_val = it->u.fence.initial_cell;
        break;
      }
    }
    execFenceSet(g_fences[i].fence, init_val);
  }
}

static void freeAllFences(void) {
  for (uint32_t i = 0; i < g_nfences; i++) free(g_fences[i].cell_ptr);
  free(g_fences);
  g_fences = NULL;
  g_nfences = 0;
  g_cap_fences = 0;
}

// Diagnosis mode: a scheduler with one FIFO per queue that knows the dependencies

typedef struct {
  uint64_t fence_id;
  uint64_t val;
} SimFenceVal;

static uint64_t simFenceGet(const SimFenceVal *sf, uint32_t nsf, uint64_t fid) {
  for (uint32_t i = 0; i < nsf; i++) if (sf[i].fence_id == fid) return sf[i].val;
  return 0u;
}

static uint64_t fenceLiveCellValue(uint64_t fid, uint64_t fallback) {
  for (uint32_t i = 0; i < g_nfences; i++) {
    if (g_fences[i].id == fid && g_fences[i].cell_ptr) {
      return __atomic_load_n(g_fences[i].cell_ptr, __ATOMIC_ACQUIRE);
    }
  }
  return fallback;
}

static void simFenceSet(SimFenceVal *sf, uint32_t nsf, uint64_t fid, uint64_t v) {
  for (uint32_t i = 0; i < nsf; i++) {
    if (sf[i].fence_id == fid) {
      sf[i].val = v; // the exact cell value, as exec.c applies it (signals may lower a fence)
      return;
    }
  }
}

static int evalWaitLabelReady(Mem *m, uint64_t va, uint32_t bytes, uint64_t mask,
                              ExecCmp cmp, uint64_t want) {
  uint64_t cur = 0u;
  if (bytes == 4u) {
    uint32_t w = 0u;
    if (!readGuestBytes(m, va, &w, 4u)) return 0;
    cur = w;
  } else if (bytes == 8u) {
    if (!readGuestBytes(m, va, &cur, 8u)) return 0;
  } else {
    return 0;
  }
  cur &= mask; // exactly as pred_ok() in exec.c (never special-case mask==0)
  switch (cmp) {
    case EXEC_CMP_GE: return cur >= want;
    case EXEC_CMP_EQ: return cur == want;
    case EXEC_CMP_NE: return cur != want;
    case EXEC_CMP_GT: return cur > want;
    default:          return 0;
  }
}

// Validate every GpuConvertJob's target level & slice/3D z-bound before submitting to exec/Metal.
static int validateConvertJobs(const LoadedCapture *cap, const GpuConvertJob *jobs,
                               uint32_t njobs, uint32_t item_idx, char why[320]) {
  for (uint32_t j = 0; j < njobs; j++) {
    const GpuConvertJob *cj = &jobs[j];
    const FcapTexViewRec *cv = findCapView(cap, cj->texture);
    const FcapTextureRec *ct = cv ? findCapTex(cap, cv->parent) : findCapTex(cap, cj->texture);
    if (!ct) continue; // unmapped handle check below catches unknown handles
    uint32_t eff_type = (cv && cv->type != ~0u) ? cv->type : ct->type;
    if (cv) {
      uint32_t v_lv = cv->levels ? cv->levels : 1u;
      if (cj->level >= v_lv) {
        snprintf(why, 320, "CONVERT item %u job %u view %u level %u out of range (view levels=%u)",
                 item_idx, j, cj->texture, cj->level, v_lv);
        return 0;
      }
      if (eff_type != 7u) {
        uint32_t v_sl = cv->slices ? cv->slices : 1u;
        if (cj->slice >= v_sl) {
          snprintf(why, 320, "CONVERT item %u job %u view %u slice %u out of range (view slices=%u)",
                   item_idx, j, cj->texture, cj->slice, v_sl);
          return 0;
        }
      }
    }
    uint32_t c_level = cv ? (cv->level + cj->level) : cj->level;
    uint32_t c_slice = cv ? (cv->slice + cj->slice) : cj->slice;
    uint32_t max_lv = ct->levels ? ct->levels : 1u;
    if ((cv && c_level < cv->level) || c_level >= max_lv) {
      snprintf(why, 320, "CONVERT item %u job %u tex %u level %u out of range (levels=%u)",
               item_idx, j, cj->texture, c_level, max_lv);
      return 0;
    }
    if (eff_type == 7u) {
      uint32_t d_mip = mipDim(ct->depth ? ct->depth : 1u, c_level);
      if (cj->slice >= d_mip) {
        snprintf(why, 320, "CONVERT item %u job %u 3D tex %u z-slice %u out of range (depth=%u at level %u)",
                 item_idx, j, cj->texture, cj->slice, d_mip, c_level);
        return 0;
      }
    } else {
      uint32_t max_sl = ct->slices ? ct->slices : 1u;
      if ((cv && c_slice < cv->slice) || c_slice >= max_sl) {
        snprintf(why, 320, "CONVERT item %u job %u tex %u slice %u out of range (slices=%u)",
                 item_idx, j, cj->texture, c_slice, max_sl);
        return 0;
      }
    }
  }
  return 1;
}

static int runDiagnosis(ReplayCtx *r, int has_stop, const FcapOpId *stop_id, char why[320]) {
  const LoadedCapture *cap = r->cap;
  g_phase = "diagnosis";
  execResetScalers();

  // Drain any stale UAV dirty bits before frame begins.
  uint32_t tmp_rows[256];
  while (execDrainUavDirty(r->exec, tmp_rows, 256u) == 256u) {}

  uint32_t nitems = cap->nitems;
  uint8_t *item_done = (uint8_t *)calloc(nitems + 1u, 1u);
  uint32_t *next_op = (uint32_t *)calloc(nitems + 1u, sizeof(uint32_t));
  FcapStreamData *remapped_arr = (FcapStreamData *)calloc(nitems + 1u, sizeof(FcapStreamData));
  uint8_t *remapped_init = (uint8_t *)calloc(nitems + 1u, 1u);
  SimFenceVal *sim_fences = NULL;
  uint32_t nsim_fences = 0u, cap_sim_fences = 0u;
  if (!item_done || !next_op || !remapped_arr || !remapped_init) {
    snprintf(why, 320, "oom diagnosis scheduler");
    goto diag_fail;
  }

  // Initialize simulated fence values from capture initial_cell values.
  for (uint32_t i = 0; i < nitems; i++) {
    const FcapItemRec *it = &cap->items[i];
    if (it->kind != FCAP_ITEM_SIGNAL && it->kind != FCAP_ITEM_WAIT) continue;
    int seen = 0;
    for (uint32_t k = 0; k < nsim_fences; k++) {
      if (sim_fences[k].fence_id == it->u.fence.fence_id) { seen = 1; break; }
    }
    if (!seen) {
      if (nsim_fences == cap_sim_fences) {
        uint32_t ncap = cap_sim_fences ? cap_sim_fences * 2u : 16u;
        SimFenceVal *np = (SimFenceVal *)realloc(sim_fences, (size_t)ncap * sizeof(*np));
        if (!np) { snprintf(why, 320, "oom sim fences"); goto diag_fail; }
        sim_fences = np;
        cap_sim_fences = ncap;
      }
      sim_fences[nsim_fences++] = (SimFenceVal){it->u.fence.fence_id, it->u.fence.initial_cell};
    }
  }

  uint32_t remaining = nitems;
  int stopped = 0;
  int stop_matched = 0;

  while (remaining > 0u && !stopped) {
    if (execIsDead(r->exec) || atomic_load_explicit(&g_faults, memory_order_acquire) > 0u) {
      r->run.meta.device_error++;
      snprintf(why, 320, "executor dead/faulted during diagnosis (%s)", g_first_fault);
      goto diag_fail;
    }

    // Pick the lowest-index unfinished item that is FIFO-head on its queue and whose wait is satisfied.
    uint32_t pick = nitems;
    for (uint32_t ii = 0; ii < nitems; ii++) {
      if (item_done[ii]) continue;
      const FcapItemRec *it = &cap->items[ii];
      // Check queue FIFO order: no earlier unfinished item on the same queue.
      int q_blocked = 0;
      for (uint32_t jj = 0; jj < ii; jj++) {
        if (!item_done[jj] && cap->items[jj].id.queue == it->id.queue) {
          q_blocked = 1;
          break;
        }
      }
      if (q_blocked) continue;

      if (it->kind == FCAP_ITEM_WAIT) {
        if (simFenceGet(sim_fences, nsim_fences, it->u.fence.fence_id) < it->u.fence.value) continue;
      } else if (it->kind == FCAP_ITEM_WAIT_LABEL) {
        if (!evalWaitLabelReady(r->mem, it->u.wait_label.va, it->u.wait_label.bytes,
                                it->u.wait_label.mask, (ExecCmp)it->u.wait_label.cmp,
                                it->u.wait_label.value)) {
          continue;
        }
      }
      pick = ii;
      break;
    }

    if (pick == nitems) {
      r->run.meta.not_idle = 1u;
      snprintf(why, 320,
               "cross-queue dependency deadlock in diagnosis (%u unfinished item(s) blocked on unsatisfied waits)",
               remaining);
      goto diag_fail;
    }

    uint32_t ii = pick;
    const FcapItemRec *it = &cap->items[ii];

    switch (it->kind) {
      case FCAP_ITEM_CONVERT: {
        if (it->u.convert.njobs > 0u) {
          if (!validateConvertJobs(cap, it->u.convert.jobs, it->u.convert.njobs, ii, why)) {
            r->run.meta.unsupported_records++;
            goto diag_fail;
          }
          GpuConvertJob *jobs = (GpuConvertJob *)malloc((size_t)it->u.convert.njobs * sizeof(*jobs));
          if (!jobs) { snprintf(why, 320, "oom convert jobs"); goto diag_fail; }
          memcpy(jobs, it->u.convert.jobs, (size_t)it->u.convert.njobs * sizeof(*jobs));
          for (uint32_t j = 0; j < it->u.convert.njobs; j++) {
            jobs[j].texture = mapHandle(r, jobs[j].texture);
            if (!jobs[j].texture) {
              free(jobs);
              snprintf(why, 320, "CONVERT item %u has unmapped texture handle", ii);
              goto diag_fail;
            }
          }
          execConvertSync(r->exec, jobs, it->u.convert.njobs);
          free(jobs);
        }
        if (!execWaitIdleNoFault(r->exec, 30000000000ull)) {
          r->run.meta.not_idle = 1u;
          snprintf(why, 320, "not idle after CONVERT item %u", ii);
          goto diag_fail;
        }
        for (uint32_t j = 0; j < it->u.convert.njobs; j++) {
          const GpuConvertJob *cj = &it->u.convert.jobs[j];
          char sub[64];
          snprintf(sub, sizeof(sub), "conv%u", j);
          if (cj->to_title && cj->va && cj->bytes) {
            hashGuestBuffer(r, &it->id, FCAP_OUT_BUF, "buf",
                            cj->va, cj->bytes, sub, "convert_to_title");
            resyncPageCrcsForRange(r, cj->va, cj->bytes);
          } else {
            uint32_t cplane = (cj->param[5] >> 1) & 3u;
            uint32_t h_slice = cj->slice;
            const FcapTexViewRec *cv = findCapView(r->cap, cj->texture);
            const FcapTextureRec *ct = cv ? findCapTex(r->cap, cv->parent) : findCapTex(r->cap, cj->texture);
            uint32_t c_level = cv ? (cv->level + cj->level) : cj->level;
            uint32_t eff_type = (cv && cv->type != ~0u) ? cv->type : (ct ? ct->type : 0u);
            if (ct && eff_type == 7u) {
              uint32_t d_mip = mipDim(ct->depth ? ct->depth : 1u, c_level);
              if (cj->slice >= d_mip) {
                char rname[64];
                snprintf(rname, sizeof(rname), "tex:%u", cj->texture);
                appendOut(r, &it->id, FCAP_OUT_TEX_UAV, rname, sub,
                          FCAP_OUT_UNCHECKED, 0, NULL, "slice_out_of_range");
                continue;
              }
              // For 3D textures, GpuConvertJob.slice is the z-slice (exec_metal.m);
              // hashTextureSlice hashes the full 3D mip volume on slice 0.
              h_slice = 0u;
            }
            hashTextureSlice(r, &it->id, FCAP_OUT_TEX_UAV, cj->texture,
                             sub, cj->level, h_slice, 1u, cplane, 0, NULL);
          }
        }
        item_done[ii] = 1u;
        remaining--;
        if (has_stop && fcapOpIdEqual(&it->id, stop_id)) { stop_matched = 1; stopped = 1; }
        break;
      }

      case FCAP_ITEM_SIGNAL:
      case FCAP_ITEM_WAIT: {
        ExecFence *f = acquireFence(r->exec, it->u.fence.fence_id, it->u.fence.initial_cell);
        if (!f) { snprintf(why, 320, "execFence failed"); goto diag_fail; }
        if (it->kind == FCAP_ITEM_SIGNAL) {
          if (it->id.queue == FCAP_QUEUE_LANE) execSignalMaint(r->exec, f, it->u.fence.value);
          else execSignal(r->exec, it->id.queue, f, it->u.fence.value);
          if (!execWaitIdleNoFault(r->exec, 30000000000ull)) {
            r->run.meta.not_idle = 1u;
            snprintf(why, 320, "not idle after SIGNAL item %u", ii);
            goto diag_fail;
          }
          simFenceSet(sim_fences, nsim_fences, it->u.fence.fence_id,
                      fenceLiveCellValue(it->u.fence.fence_id, it->u.fence.value));
        } else {
          execWait(r->exec, it->id.queue, f, it->u.fence.value);
          if (!execWaitIdleNoFault(r->exec, 30000000000ull)) {
            r->run.meta.not_idle = 1u;
            snprintf(why, 320, "not idle after WAIT item %u", ii);
            goto diag_fail;
          }
        }
        item_done[ii] = 1u;
        remaining--;
        if (has_stop && fcapOpIdEqual(&it->id, stop_id)) { stop_matched = 1; stopped = 1; }
        break;
      }

      case FCAP_ITEM_WAIT_LABEL:
        execWaitLabelPred(r->exec, it->id.queue, it->u.wait_label.va, it->u.wait_label.bytes,
                          it->u.wait_label.mask, (ExecCmp)it->u.wait_label.cmp, it->u.wait_label.value);
        if (!execWaitIdleNoFault(r->exec, 30000000000ull)) {
          r->run.meta.not_idle = 1u;
          snprintf(why, 320, "not idle after WAIT_LABEL item %u", ii);
          goto diag_fail;
        }
        item_done[ii] = 1u;
        remaining--;
        if (has_stop && fcapOpIdEqual(&it->id, stop_id)) { stop_matched = 1; stopped = 1; }
        break;

      case FCAP_ITEM_MAP: {
        if (it->u.map_op.nmaps > 0u) {
          ExecOp *ops = (ExecOp *)malloc((size_t)it->u.map_op.nmaps * sizeof(ExecOp));
          uint32_t *pl = (uint32_t *)malloc((size_t)(it->u.map_op.npage_list ? it->u.map_op.npage_list : 1u) * sizeof(uint32_t));
          if (!ops || !pl) { free(ops); free(pl); snprintf(why, 320, "oom map_op"); goto diag_fail; }
          for (uint32_t m = 0; m < it->u.map_op.nmaps; m++) ops[m] = (ExecOp){EXEC_OP_MAP, m};
          for (uint32_t p = 0; p < it->u.map_op.npage_list; p++) {
            if (it->u.map_op.page_list[p] == MEM_NONE) pl[p] = MEM_NONE;
            else {
              int32_t idx = phashFind(r, it->u.map_op.page_list[p]);
              if (idx < 0) {
                r->run.meta.unknown_objects++;
                free(ops); free(pl);
                snprintf(why, 320, "MAP item %u unknown phys_id %u", ii, it->u.map_op.page_list[p]);
                goto diag_fail;
              }
              pl[p] = r->upages[idx].live_phys;
            }
          }
          ExecStream s = {
            .version = EXEC_VERSION, .nops = it->u.map_op.nmaps, .ops = ops,
            .nmaps = it->u.map_op.nmaps, .maps = it->u.map_op.maps,
            .npage_list = it->u.map_op.npage_list, .page_list = pl,
          };
          uint64_t sub_no = execSubmit(r->exec, it->id.queue, &s);
          if (!sub_no || !execWaitIdleNoFault(r->exec, 30000000000ull)) {
            if (sub_no) quiesceOrDestroyExec(r);
            free(ops); free(pl);
            r->run.meta.not_idle = 1u;
            snprintf(why, 320, "MAP item %u failed or not idle", ii);
            goto diag_fail;
          }
          for (uint32_t m = 0; m < it->u.map_op.nmaps; m++) {
            const ExecMap *em = &it->u.map_op.maps[m];
            if (em->first_page > it->u.map_op.npage_list ||
                em->pages > it->u.map_op.npage_list - em->first_page) continue;
            for (uint32_t p = 0; p < em->pages; p++) {
              uint32_t cap_pg = it->u.map_op.page_list[em->first_page + p];
              if (cap_pg == MEM_NONE) continue;
              int32_t idx = phashFind(r, cap_pg);
              if (idx >= 0 && r->upages[idx].canonical_va == 0u) {
                r->upages[idx].canonical_va = em->va + (uint64_t)p * MEM_PAGE;
              }
            }
          }
          free(ops); free(pl);
        }
        item_done[ii] = 1u;
        remaining--;
        if (has_stop && fcapOpIdEqual(&it->id, stop_id)) { stop_matched = 1; stopped = 1; }
        break;
      }

      case FCAP_ITEM_PRESENT: {
        if (!execWaitIdleNoFault(r->exec, 30000000000ull)) {
          r->run.meta.not_idle = 1u;
          snprintf(why, 320, "not idle before PRESENT item %u", ii);
          goto diag_fail;
        }
        hashTextureRect(r, &it->id, FCAP_OUT_PRESENT, it->u.present.image_handle,
                        "present", it->u.present.src, 1, "present");
        item_done[ii] = 1u;
        remaining--;
        if (has_stop && fcapOpIdEqual(&it->id, stop_id)) { stop_matched = 1; stopped = 1; }
        break;
      }

      case FCAP_ITEM_PRESENT_PLANES: {
        if (it->u.present_planes.p2_flags & ~(uint32_t)EXEC_PRESENT2_DO_NOT_WAIT) {
          r->run.meta.unsupported_records++;
          snprintf(why, 320, "PRESENT_PLANES item %u has unknown p2_flags 0x%x",
                   ii, it->u.present_planes.p2_flags);
          goto diag_fail;
        }
        if (!execWaitIdleNoFault(r->exec, 30000000000ull)) {
          r->run.meta.not_idle = 1u;
          snprintf(why, 320, "not idle before PRESENT_PLANES item %u", ii);
          goto diag_fail;
        }
        if (it->u.present_planes.plane0) {
          hashTextureSlice(r, &it->id, FCAP_OUT_PRESENT, it->u.present_planes.plane0,
                           "present", 0u, 0u, 1u, 0u, 1, "present");
        }
        if (it->u.present_planes.plane1) {
          const char *sub = it->u.present_planes.plane0 ? "plane1" : "present";
          hashTextureSlice(r, &it->id, FCAP_OUT_PRESENT, it->u.present_planes.plane1,
                           sub, 0u, 0u, 1u, 0u, 1, sub);
        }
        // Execute the actual executor PRESENT_PLANES compositor via our headless present sink.
        ExecHandle live_p0 = it->u.present_planes.plane0 ? mapHandle(r, it->u.present_planes.plane0) : 0u;
        ExecHandle live_p1 = it->u.present_planes.plane1 ? mapHandle(r, it->u.present_planes.plane1) : 0u;
        if (live_p0 || live_p1) {
          uint64_t drops_before = execPresent2Dropped(r->exec);
          pthread_mutex_lock(&r->present_mu);
          uint64_t want_calls = r->present_calls + 1u;
          r->want_present_tex = 1;
          pthread_mutex_unlock(&r->present_mu);
          execPresentPlanesEx(r->exec, it->id.queue, live_p0, live_p1,
                              it->u.present_planes.frame_no, it->u.present_planes.p2_flags);
          if (!execWaitIdleNoFault(r->exec, 30000000000ull)) {
            releasePendingPresentTex(r);
            r->run.meta.not_idle = 1u;
            snprintf(why, 320, "not idle after PRESENT_PLANES item %u", ii);
            goto diag_fail;
          }
          uint64_t drops_after = execPresent2Dropped(r->exec);
          if (drops_after > drops_before) {
            releasePendingPresentTex(r);
            r->run.meta.dropped_ops += (uint32_t)(drops_after - drops_before);
            snprintf(why, 320, "PRESENT_PLANES item %u dropped by executor", ii);
            goto diag_fail;
          }
          if (waitPresentCalls(r, want_calls, 5000u)) {
            id<MTLTexture> ctex = nil;
            pthread_mutex_lock(&r->present_mu);
            ctex = r->present_tex;
            pthread_mutex_unlock(&r->present_mu);
            if (ctex) {
              FcapHash csha;
              uint64_t cbytes = 0u;
              if (hashMtlTexture2D(r, ctex, &csha, &cbytes)) {
                appendOut(r, &it->id, FCAP_OUT_PRESENT, "tex:composed", "composed",
                          FCAP_OUT_OK, cbytes, &csha, "present_composed");
              } else {
                appendOut(r, &it->id, FCAP_OUT_PRESENT, "tex:composed", "composed",
                          FCAP_OUT_UNCHECKED, 0u, NULL, "present_composed_readback_failed");
              }
            }
            releasePendingPresentTex(r);
          } else {
            releasePendingPresentTex(r);
            // If source planes were non-2D/non-ShaderRead, t_present2 legitimately skips composing;
            // only flag error if executor died.
            if (execIsDead(r->exec)) {
              r->run.meta.device_error++;
              snprintf(why, 320, "PRESENT_PLANES item %u faulted executor", ii);
              goto diag_fail;
            }
          }
        }
        item_done[ii] = 1u;
        remaining--;
        if (has_stop && fcapOpIdEqual(&it->id, stop_id)) { stop_matched = 1; stopped = 1; }
        break;
      }

      case FCAP_ITEM_SUBMIT: {
        if (!remapped_init[ii]) {
          if (!remapStream(r, &it->u.submit, &remapped_arr[ii], why)) goto diag_fail;
          if (r->variant_dir && r->nvariants > 0u) {
            const char *seq = (r->variant_seq && r->variant_seq[0]) ? r->variant_seq : "1";
            int a = parseVariantArmChar(seq[0]);
            if (a > 0 && a < 16) {
              for (uint32_t j = 0u; j < remapped_arr[ii].ndispatches; j++) {
                uint32_t cid = it->u.submit.dispatches[j].pipeline;
                for (uint32_t vi = 0u; vi < r->nvariants; vi++) {
                  if (r->variants[vi].cap_pipe == cid) {
                    ExecHandle vh = r->variants[vi].handles[a];
                    if (vh) remapped_arr[ii].dispatches[j].pipeline = vh;
                    break;
                  }
                }
              }
            }
          }
          remapped_init[ii] = 1u;
        }
        FcapStreamData *remapped = &remapped_arr[ii];
        const FcapStreamData *orig = &it->u.submit;
        uint32_t op_i = next_op[ii];
        if (op_i >= remapped->nops) {
          freeStreamData(remapped);
          remapped_init[ii] = 0u;
          item_done[ii] = 1u;
          remaining--;
          break;
        }

        uint32_t kind = remapped->ops[op_i].op;
        uint32_t chunk_end = op_i + 1u;

        // Group consecutive DIRECT (non-indirect) EXEC_OP_DISPATCH (+ intervening BARRIER) into one
        // group. Never merge an indirect dispatch so its args buffer is hashed right before that dispatch.
        int cur_is_indirect_disp = (kind == EXEC_OP_DISPATCH &&
                                    remapped->ops[op_i].at < remapped->ndispatches &&
                                    (remapped->dispatches[remapped->ops[op_i].at].flags & EXEC_DRAW_INDIRECT) != 0u);
        if (kind == EXEC_OP_DISPATCH && !cur_is_indirect_disp) {
          while (chunk_end < remapped->nops) {
            uint32_t nk = remapped->ops[chunk_end].op;
            if (nk != EXEC_OP_DISPATCH && nk != EXEC_OP_BARRIER) break;
            if (nk == EXEC_OP_DISPATCH && remapped->ops[chunk_end].at < remapped->ndispatches &&
                (remapped->dispatches[remapped->ops[chunk_end].at].flags & EXEC_DRAW_INDIRECT) != 0u) {
              break;
            }
            if (has_stop && stop_id->queue == it->id.queue &&
                stop_id->submission == it->id.submission &&
                stop_id->list_ord == it->id.list_ord &&
                stop_id->op_ord == chunk_end - 1u) {
              break;
            }
            chunk_end++;
          }
        }

        // Pre-op: hash consumed indirect argument buffers.
        for (uint32_t k = op_i; k < chunk_end; k++) {
          FcapOpId oid = it->id;
          oid.op_ord = k;
          ExecOp op = remapped->ops[k];
          if (op.op == EXEC_OP_PASS && op.at < remapped->npasses) {
            const ExecPass *p = &remapped->passes[op.at];
            for (uint32_t d = 0; d < p->draws; d++) {
              const ExecDraw *dr = &remapped->draws[p->first_draw + d];
              if (!(dr->flags & EXEC_DRAW_INDIRECT)) continue;
              uint32_t rec_bytes = dr->args_stride ? dr->args_stride
                                 : ((dr->flags & EXEC_DRAW_INDEXED) ? 20u : 16u);
              uint32_t cnt = dr->args_max ? dr->args_max : 1u;
              if (dr->count_va) {
                uint32_t live_cnt = 0;
                if (readGuestBytes(r->mem, dr->count_va, &live_cnt, 4u)) {
                  if (live_cnt < cnt) cnt = live_cnt;
                }
              }
              char sub[64];
              snprintf(sub, sizeof(sub), "draw%u", d);
              hashGuestBuffer(r, &oid, FCAP_OUT_INDIRECT, "ind",
                              dr->args_va, (uint64_t)rec_bytes * cnt, sub, "draw_indirect");
            }
          } else if (op.op == EXEC_OP_DISPATCH && op.at < remapped->ndispatches) {
            const ExecDispatch *di = &remapped->dispatches[op.at];
            if (di->flags & EXEC_DRAW_INDIRECT) {
              uint32_t rec_bytes = di->args_stride ? di->args_stride : 12u;
              uint32_t cnt = di->args_max ? di->args_max : 1u;
              hashGuestBuffer(r, &oid, FCAP_OUT_INDIRECT, "ind",
                              di->args_va, (uint64_t)rec_bytes * cnt, "dispatch", "dispatch_indirect");
            }
            if (r->dispatch_manifest_fp && op.at < orig->ndispatches) {
              const ExecDispatch *orig_di = &orig->dispatches[op.at];
              int is_ind = (orig_di->flags & EXEC_DRAW_INDIRECT) != 0u;
              uint32_t gx = orig_di->count[0], gy = orig_di->count[1], gz = orig_di->count[2];
              uint64_t groups = (uint64_t)gx * (uint64_t)gy * (uint64_t)gz;
              uint32_t ind_cnt = 1u;
              if (is_ind) {
                uint32_t rec_bytes = di->args_stride ? di->args_stride : 12u;
                ind_cnt = di->args_max ? di->args_max : 1u;
                gx = gy = gz = 0u;
                groups = 0ull;
                int have_nz = 0;
                for (uint32_t ia = 0u; ia < ind_cnt; ia++) {
                  uint32_t g[3] = {0u, 0u, 0u};
                  if (readGuestBytes(r->mem, di->args_va + (uint64_t)ia * rec_bytes, g, 12u)) {
                    uint64_t gg = (uint64_t)g[0] * (uint64_t)g[1] * (uint64_t)g[2];
                    groups += gg;
                    if (!have_nz && gg > 0ull) {
                      gx = g[0]; gy = g[1]; gz = g[2];
                      have_nz = 1;
                    }
                  }
                }
              }
              const FcapPipelineRec *cp = findCapPipe(r->cap, orig_di->pipeline);
              uint32_t wgx = cp ? cp->guest_group[0] : 0u;
              uint32_t wgy = cp ? cp->guest_group[1] : 0u;
              uint32_t wgz = cp ? cp->guest_group[2] : 0u;
              const ExecBind *eb = (orig_di->bind < orig->nbinds) ? &orig->binds[orig_di->bind] : NULL;
              uint64_t vheap = eb ? eb->view_heap : 0ull;
              uint64_t sheap = eb ? eb->sampler_heap : 0ull;
              uint32_t nviews = eb ? eb->nviews : 0u;
              uint32_t nsamps = eb ? eb->nsamplers : 0u;
              uint32_t nuser = eb ? eb->compute.user_words : 0u;
              char oids[64];
              fcapOpIdFormat(&oid, oids, sizeof(oids));
              char lsha[17] = "0000000000000000";
              char rsha[17] = "0000000000000000";
              uint32_t key32 = cp ? cp->key32 : 0u;
              if (cp) {
                for (int bi = 0; bi < 8; bi++) {
                  snprintf(lsha + bi * 2, 3, "%02x", cp->stage[2].lib_sha256.b[bi]);
                  snprintf(rsha + bi * 2, 3, "%02x", cp->stage[2].rdna_sha256.b[bi]);
                }
              }
              fprintf(r->dispatch_manifest_fp,
                      "%s\t%u\t%08x\t0x%x\t%d\t%u\t%u\t%u\t%u\t%llu\t%u\t%u\t%u\t0x%llx\t0x%llx\t0x%llx\t%u\t%u\t%u\t",
                      oids, orig_di->pipeline, key32, orig_di->flags, is_ind, ind_cnt,
                      gx, gy, gz, (unsigned long long)groups,
                      wgx, wgy, wgz, (unsigned long long)di->args_va,
                      (unsigned long long)vheap, (unsigned long long)sheap,
                      nviews, nsamps, nuser);
              if (eb && nuser > 0u && orig->upload &&
                  (uint64_t)eb->compute.user_at + (uint64_t)nuser * 4ull <= orig->upload_bytes) {
                const uint8_t *upb = orig->upload + eb->compute.user_at;
                for (uint32_t ui = 0u; ui < nuser; ui++) {
                  uint32_t uw = 0u;
                  memcpy(&uw, upb + (size_t)ui * 4u, 4u);
                  fprintf(r->dispatch_manifest_fp, "%08x", uw);
                }
              } else {
                fputc('-', r->dispatch_manifest_fp);
              }
              fprintf(r->dispatch_manifest_fp, "\t%s\t%s\t%s\n",
                      lsha, rsha, (cp && cp->stage[2].name[0]) ? cp->stage[2].name : "-");
            }
          }
        }

        // Execute slice [op_i, chunk_end) and wait idle.
        ExecStream sub_s = fcapStreamView(remapped);
        sub_s.flags &= ~(uint32_t)EXEC_TIMES;
        sub_s.ops = remapped->ops + op_i;
        sub_s.nops = chunk_end - op_i;
        ExecRefusal ref = {0};
        if (execCheckWith(r->exec, &sub_s, &ref, 1u) > 0u) {
          r->run.meta.dropped_ops++;
          snprintf(why, 320, "execCheckWith refused item %u op %u: %s", ii, op_i + ref.op, ref.what);
          goto diag_fail;
        }
        uint64_t sub_no = execSubmit(r->exec, it->id.queue, &sub_s);
        if (!sub_no || !execWaitIdleNoFault(r->exec, 30000000000ull)) {
          if (sub_no) quiesceOrDestroyExec(r);
          r->run.meta.not_idle = 1u;
          snprintf(why, 320, "not idle or fault at item %u op %u..%u", ii, op_i, chunk_end - 1u);
          goto diag_fail;
        }
        if (execIsDead(r->exec) || atomic_load_explicit(&g_faults, memory_order_acquire) > 0u) {
          r->run.meta.device_error++;
          snprintf(why, 320, "device fault at item %u op %u: %s", ii, op_i, g_first_fault);
          goto diag_fail;
        }

        // Post-op: read back & hash every output produced by this op/group.
        FcapOpId last_oid = it->id;
        last_oid.op_ord = chunk_end - 1u;

        if (kind == EXEC_OP_PASS) {
          const ExecPass *orig_p = &orig->passes[remapped->ops[op_i].at];
          uint32_t layers = orig_p->layers ? orig_p->layers : 1u;
          for (int slot = 0; slot < 8; slot++) {
            const ExecTarget *t = &orig_p->color[slot];
            if (!t->texture) continue;
            if (t->discard_after) { r->discarded_targets++; continue; }
            char sub[64];
            snprintf(sub, sizeof(sub), "slot%d", slot);
            hashTextureSlice(r, &last_oid, FCAP_OUT_COLOR, t->texture, sub,
                             t->level, t->slice, layers, 0u, 1, sub);
          }
          if (orig_p->depth.texture) {
            if (orig_p->depth.discard_after) {
              r->discarded_targets++;
            } else {
              hashTextureSlice(r, &last_oid, FCAP_OUT_DEPTH, orig_p->depth.texture, "slot8",
                               orig_p->depth.level, orig_p->depth.slice, layers, 0u, 1, "depth");
            }
          }
          if (orig_p->stencil.texture) {
            if (orig_p->stencil.discard_after) {
              r->discarded_targets++;
            } else {
              hashTextureSlice(r, &last_oid, FCAP_OUT_DEPTH, orig_p->stencil.texture, "slot9",
                               orig_p->stencil.level, orig_p->stencil.slice, layers, 2u, 0, NULL);
            }
          }
          hashDirtyUavTextures(r, &last_oid);
          scanDirtyWritablePages(r, &last_oid);
        } else if (kind == EXEC_OP_DISPATCH) {
          hashDirtyUavTextures(r, &last_oid);
          scanDirtyWritablePages(r, &last_oid);
        } else if (kind == EXEC_OP_COPY) {
          const ExecCopy *cp = &orig->copies[remapped->ops[op_i].at];
          if (cp->kind == EXEC_COPY_MEMORY || cp->kind == EXEC_COPY_FROM_TEXTURE ||
              cp->kind == EXEC_COPY_FILL) {
            hashGuestBuffer(r, &last_oid, FCAP_OUT_BUF, "buf",
                            cp->to_va, cp->bytes, "copy", "copy_dst");
            resyncPageCrcsForRange(r, cp->to_va, cp->bytes);
          } else if (cp->to_texture) {
            char sub[64];
            snprintf(sub, sizeof(sub), "l%u:s%u:p%u", cp->to_level, cp->to_slice, cp->plane);
            hashTextureSlice(r, &last_oid, FCAP_OUT_TEX_UAV, cp->to_texture, sub,
                             cp->to_level, cp->to_slice, 1u, cp->plane, 0, NULL);
          }
        } else if (kind == EXEC_OP_CLEAR) {
          const ExecClear *cl = &orig->clears[remapped->ops[op_i].at];
          if (cl->to_va && cl->bytes) {
            hashGuestBuffer(r, &last_oid, FCAP_OUT_BUF, "buf",
                            cl->to_va, cl->bytes, "clear", "clear_buf");
            resyncPageCrcsForRange(r, cl->to_va, cl->bytes);
          } else if (cl->texture) {
            char sub[64];
            snprintf(sub, sizeof(sub), "l%u:s%u:p%u", cl->level, cl->slice, cl->plane);
            hashTextureSlice(r, &last_oid, FCAP_OUT_TEX_UAV, cl->texture, sub,
                             cl->level, cl->slice, 1u, cl->plane, 0, NULL);
          }
        } else if (kind == EXEC_OP_LABEL) {
          const ExecLabel *lb = &orig->labels[remapped->ops[op_i].at];
          if (lb->clock) {
            recordClockMask(r, lb->va, lb->bytes);
            resyncPageCrcsForRange(r, lb->va, lb->bytes);
          } else {
            hashGuestBuffer(r, &last_oid, FCAP_OUT_LABEL, "label",
                            lb->va, lb->bytes, lb->bytes == 8u ? "u64" : "u32", "label_write");
            resyncPageCrcsForRange(r, lb->va, lb->bytes);
          }
        } else if (kind == EXEC_OP_RESOLVE) {
          const ExecResolve *rv = &orig->resolves[remapped->ops[op_i].at];
          hashGuestBuffer(r, &last_oid, FCAP_OUT_BUF, "buf",
                          rv->to_va, (uint64_t)rv->count * 8u, "resolve", "query_resolve");
          resyncPageCrcsForRange(r, rv->to_va, (uint64_t)rv->count * 8u);
        } else if (kind == EXEC_OP_MAP) {
          const ExecMap *em = &orig->maps[remapped->ops[op_i].at];
          if (em->first_page <= orig->npage_list && em->pages <= orig->npage_list - em->first_page) {
            for (uint32_t p = 0; p < em->pages; p++) {
              uint32_t cap_pg = orig->page_list[em->first_page + p];
              if (cap_pg == MEM_NONE) continue;
              int32_t idx = phashFind(r, cap_pg);
              if (idx >= 0 && r->upages[idx].canonical_va == 0u) {
                r->upages[idx].canonical_va = em->va + (uint64_t)p * MEM_PAGE;
              }
            }
          }
        } else if (kind == EXEC_OP_BUILD_AS && remapped->ops[op_i].at < orig->nbuild_as) {
          const ExecBuildAS *ba = &orig->build_as[remapped->ops[op_i].at];
          char rname[64];
          snprintf(rname, sizeof(rname), "as:0x%llx", (unsigned long long)ba->dst_va);
          appendOut(r, &last_oid, FCAP_OUT_BUF, rname, "build_as",
                    FCAP_OUT_UNCHECKED, 0u, NULL, "opaque_metal_as_build");
        } else if (kind == EXEC_OP_COPY_AS && remapped->ops[op_i].at < orig->ncopy_as) {
          const ExecCopyAS *ca = &orig->copy_as[remapped->ops[op_i].at];
          char rname[64];
          snprintf(rname, sizeof(rname), "as:0x%llx", (unsigned long long)ca->dst_va);
          appendOut(r, &last_oid, FCAP_OUT_BUF, rname, "copy_as",
                    FCAP_OUT_UNCHECKED, 0u, NULL, "opaque_metal_as_copy");
        }

        if (has_stop && stop_id->queue == it->id.queue &&
            stop_id->submission == it->id.submission &&
            stop_id->list_ord == it->id.list_ord &&
            stop_id->op_ord >= op_i && stop_id->op_ord < chunk_end) {
          stop_matched = 1;
          stopped = 1;
        }
        next_op[ii] = chunk_end;
        if (next_op[ii] >= remapped->nops) {
          freeStreamData(remapped);
          remapped_init[ii] = 0u;
          item_done[ii] = 1u;
          remaining--;
        }
        break;
      }

      default:
        r->run.meta.unsupported_records++;
        snprintf(why, 320, "unsupported item kind %u at index %u", (unsigned)it->kind, ii);
        goto diag_fail;
    }
  }

  if (has_stop && !stop_matched) {
    char sid_s[64];
    fcapOpIdFormat(stop_id, sid_s, sizeof(sid_s));
    snprintf(why, 320, "--stop-after %s did not match any operation in capture", sid_s);
    goto diag_fail;
  }

  if (!execWaitIdleNoFault(r->exec, 120000000000ull)) {
    r->run.meta.not_idle = 1u;
    snprintf(why, 320, "executor not idle at frame end");
    goto diag_fail;
  }

  for (uint32_t i = 0; i < nitems; i++) if (remapped_init[i]) freeStreamData(&remapped_arr[i]);
  free(remapped_arr); free(remapped_init); free(item_done); free(next_op); free(sim_fences);
  return 1;

diag_fail:
  quiesceOrDestroyExec(r);
  for (uint32_t i = 0; i < nitems; i++) if (remapped_init[i]) freeStreamData(&remapped_arr[i]);
  free(remapped_arr); free(remapped_init); free(item_done); free(next_op); free(sim_fences);
  return 0;
}

// Overlapped --perf timing mode

static int cmpDouble(const void *a, const void *b) {
  double x = *(const double *)a, y = *(const double *)b;
  return (x > y) - (x < y);
}

static double pctSorted(const double *sorted, uint32_t n, double p) {
  if (!n) return 0.0;
  if (n == 1u) return sorted[0];
  double pos = (p / 100.0) * (double)(n - 1u);
  uint32_t lo = (uint32_t)pos;
  uint32_t hi = (lo + 1u < n) ? (lo + 1u) : (n - 1u);
  double frac = pos - (double)lo;
  return sorted[lo] * (1.0 - frac) + sorted[hi] * frac;
}

static void writeJsonEscaped(FILE *f, const char *s) {
  fputc('"', f);
  for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
    unsigned char c = *p;
    if (c == '"' || c == '\\') { fputc('\\', f); fputc(c, f); }
    else if (c == '\b') fputs("\\b", f);
    else if (c == '\f') fputs("\\f", f);
    else if (c == '\n') fputs("\\n", f);
    else if (c == '\r') fputs("\\r", f);
    else if (c == '\t') fputs("\\t", f);
    else if (c < 0x20u) fprintf(f, "\\u%04x", (unsigned)c);
    else fputc(c, f);
  }
  fputc('"', f);
}

typedef struct {
  char id[64];
  char kind[24];
  char shader_key[16];
  double ms;
  uint32_t disps;
  uint32_t tg;
} PerfPassRow;

typedef struct {
  char key[16];
  char kind[24];
  double ms;
  uint32_t disps;
  uint32_t tg;
} PerfShaderRow;

typedef struct {
  int valid;
  double *rep_ms;
  double *rep_union_ms;
  double *rep_span_ms;
  double *rep_commit_ms;
  double *rep_exec_cpu_ms;
  uint32_t repeats;
  double med_ms;
  double p90_ms;
  double med_union_ms;
  double p90_union_ms;
  double med_span_ms;
  double p90_span_ms;
  double med_commit_ms;
  double p90_commit_ms;
  double med_exec_cpu_ms;
  double p90_exec_cpu_ms;
  double exec_us_per_op;
  uint32_t exec_ops;
  int can_opt;
  int pass_prof_mode;
  double wall_ms;
  PerfPassRow *passes;
  uint32_t npasses;
  PerfShaderRow *shaders;
  uint32_t nshaders;
  int has_pass_prof;
  ExecPassProfSnapshot pp;
} PerfReport;

static void perfReportFree(PerfReport *pr) {
  if (!pr) return;
  free(pr->rep_ms);
  free(pr->rep_union_ms);
  free(pr->rep_span_ms);
  free(pr->rep_commit_ms);
  free(pr->rep_exec_cpu_ms);
  free(pr->passes);
  free(pr->shaders);
  execFreePassProf(&pr->pp);
  memset(pr, 0, sizeof(*pr));
}

static uint32_t findCapPipeByLive(const ReplayCtx *r, uint32_t live_pipe) {
  if (!r || !r->cap || !r->hmap || !live_pipe) return 0u;
  for (uint32_t i = 0; i < r->cap->npipes; i++) {
    uint32_t ch = r->cap->pipes[i].handle;
    if (ch < r->hmap_len && r->hmap[ch] == live_pipe) return ch;
  }
  return 0u;
}

typedef struct { double s, e; } ReplayTimeSpan;
static int cmpReplayTimeSpan(const void *a, const void *b) {
  double sa = ((const ReplayTimeSpan *)a)->s, sb = ((const ReplayTimeSpan *)b)->s;
  return (sa < sb) ? -1 : (sa > sb) ? 1 : 0;
}
static int computeExecTimeUnionAndSpanMs(const ExecTime *times, uint32_t n,
                                         double *out_union_ms, double *out_span_ms, char why[320]) {
  *out_union_ms = 0.0;
  *out_span_ms = 0.0;
  if (!times || !n) return 1;
  ReplayTimeSpan *sp = (ReplayTimeSpan *)malloc((size_t)n * sizeof(*sp));
  if (!sp) {
    snprintf(why, 320, "oom allocating %u timestamp spans for gpu_union_ms", n);
    return 0;
  }
  uint32_t m = 0u;
  for (uint32_t i = 0; i < n; i++) {
    if (!isfinite(times[i].begin) || !isfinite(times[i].end)) {
      free(sp);
      snprintf(why, 320, "non-finite GPU timestamp at ExecTime[%u] (begin=%g end=%g)", i, times[i].begin, times[i].end);
      return 0;
    }
    if (times[i].begin > 0.0 && times[i].end > times[i].begin) {
      sp[m++] = (ReplayTimeSpan){times[i].begin, times[i].end};
    }
  }
  if (!m) { free(sp); return 1; }
  qsort(sp, m, sizeof(*sp), cmpReplayTimeSpan);
  double min_s = sp[0].s, max_e = sp[0].e;
  double cs = sp[0].s, ce = sp[0].e, u = 0.0;
  for (uint32_t i = 1; i < m; i++) {
    if (sp[i].e > max_e) max_e = sp[i].e;
    if (sp[i].s <= ce) {
      if (sp[i].e > ce) ce = sp[i].e;
    } else {
      u += (ce - cs);
      cs = sp[i].s;
      ce = sp[i].e;
    }
  }
  u += (ce - cs);
  free(sp);
  double u_ms = u * 1e3;
  double s_ms = (max_e > min_s) ? ((max_e - min_s) * 1e3) : 0.0;
  if (!isfinite(u_ms) || !isfinite(s_ms)) {
    snprintf(why, 320, "non-finite gpu_union_ms/gpu_span_ms");
    return 0;
  }
  *out_union_ms = u_ms;
  *out_span_ms = s_ms;
  return 1;
}

static const char *replayPassProfKindName(uint8_t k) {
  static const char *const kNames[] = {
    "render", "clear", "compute", "jobs", "blit", "clamp", "rt", "mfx", "present"
  };
  return (k < (sizeof(kNames) / sizeof(kNames[0]))) ? kNames[k] : "unknown";
}

static const char *replayPassProfModeName(int m) {
  return (m == EXEC_PASS_PROF_PIPE) ? "pipe" : (m == EXEC_PASS_PROF_BARRIER) ? "barrier" : "enc";
}

static const FcapPipelineRec *findCapPipe(const LoadedCapture *c, uint32_t h) {
  for (uint32_t i = 0; i < c->npipes; i++) if (c->pipes[i].handle == h) return &c->pipes[i];
  return NULL;
}

static int capCheckPerfRepeatMsaa(const LoadedCapture *cap, char why[320]) {
  return fcapCheckPerfRepeatMsaa(cap->texs, cap->ntexs,
                                 cap->views, cap->nviews,
                                 cap->vrows, cap->nvrows,
                                 cap->items, cap->nitems,
                                 cap->unchecked, cap->nunchecked, why);
}

static int restoreTexturesForRepeat(ReplayCtx *r, char why[320]) {
  const LoadedCapture *cap = r->cap;
  for (uint32_t i = 0; i < cap->ntexs; i++) {
    const FcapTextureRec *t = &cap->texs[i];
    if (t->flags & FCAP_TEX_FLAG_LAZY) {
      ExecHandle lh = mapHandle(r, t->handle);
      if (!lh) { snprintf(why, 320, "repeat restore: unmapped lazy tex %u", t->handle); return 0; }
      if (!execTextureIsLazy(lh)) {
        if (!execTextureDematerializeEx(r->exec, lh, EXEC_DEMAT_ALLOW_WRITTEN | EXEC_DEMAT_ALLOW_UAV_ROWS) ||
            !execTextureIsLazy(lh)) {
          snprintf(why, 320,
                   "repeat restore: cannot reset lazy texture %u between --perf repeats (use --repeats 1)",
                   t->handle);
          return 0;
        }
      }
      continue;
    }
  }
  if (!capCheckPerfRepeatMsaa(cap, why)) return 0;
  execResetScalers();
  return uploadSubresourcesFiltered(r, 1, why);
}

static int writePerfJsonAtomic(const char *out_dir, const PerfReport *pr,
                               const char *frame_name, const char *git_sha,
                               int dirty_flag, const char *machine_fp,
                               uint32_t gpu_errors, char why[320]) {
  char perf_path[PATH_MAX], tmp_path[PATH_MAX];
  snprintf(perf_path, sizeof(perf_path), "%s/perf.json", out_dir);
  FILE *pf = openAtomicTempFile(perf_path, tmp_path, why);
  if (!pf) return 0;

  int werr = 0;
  werr |= (fprintf(pf, "{\n  \"git\": ") < 0);
  writeJsonEscaped(pf, git_sha && git_sha[0] ? git_sha : "unknown");
  werr |= (fprintf(pf, ",\n  \"dirty\": %s,\n  \"fingerprint\": ", dirty_flag ? "true" : "false") < 0);
  writeJsonEscaped(pf, machine_fp && machine_fp[0] ? machine_fp : "unknown");
  werr |= (fprintf(pf, ",\n  \"fidelity\": \"exact\",\n  \"granularity\": \"Relaxed\",\n  \"isolate_mode\": false,\n  \"can_opt\": %s,\n  \"pass_prof\": ",
                   pr->can_opt ? "true" : "false") < 0);
  if (pr->pass_prof_mode > 0) writeJsonEscaped(pf, replayPassProfModeName(pr->pass_prof_mode));
  else werr |= (fputs("null", pf) < 0);
  werr |= (fputs(",\n", pf) < 0);
  werr |= (fprintf(pf, "  \"gpu_errors\": %u,\n  \"gpu_events\": 0,\n  \"frames\": {\n    ", gpu_errors) < 0);
  writeJsonEscaped(pf, frame_name && frame_name[0] ? frame_name : "frame");
  werr |= (fprintf(pf, ": {\n      \"repeats_ms\": [") < 0);
  for (uint32_t i = 0; i < pr->repeats; i++) {
    werr |= (fprintf(pf, "%s%.6f", i ? ", " : "", pr->rep_ms[i]) < 0);
  }
  werr |= (fprintf(pf, "],\n      \"gpu_median_ms\": %.6f,\n      \"gpu_p90_ms\": %.6f,\n",
                   pr->med_ms, pr->p90_ms) < 0);
  werr |= (fprintf(pf, "      \"gpu_union_repeats_ms\": [") < 0);
  for (uint32_t i = 0; i < pr->repeats; i++) {
    werr |= (fprintf(pf, "%s%.6f", i ? ", " : "", pr->rep_union_ms ? pr->rep_union_ms[i] : 0.0) < 0);
  }
  werr |= (fprintf(pf, "],\n      \"gpu_union_ms\": %.6f,\n      \"gpu_union_p90_ms\": %.6f,\n",
                   pr->med_union_ms, pr->p90_union_ms) < 0);
  werr |= (fprintf(pf, "      \"gpu_span_repeats_ms\": [") < 0);
  for (uint32_t i = 0; i < pr->repeats; i++) {
    werr |= (fprintf(pf, "%s%.6f", i ? ", " : "", pr->rep_span_ms ? pr->rep_span_ms[i] : 0.0) < 0);
  }
  werr |= (fprintf(pf, "],\n      \"gpu_span_ms\": %.6f,\n      \"gpu_span_p90_ms\": %.6f,\n",
                   pr->med_span_ms, pr->p90_span_ms) < 0);
  werr |= (fprintf(pf, "      \"commit_gpu_repeats_ms\": [") < 0);
  for (uint32_t i = 0; i < pr->repeats; i++) {
    werr |= (fprintf(pf, "%s%.6f", i ? ", " : "", pr->rep_commit_ms ? pr->rep_commit_ms[i] : 0.0) < 0);
  }
  werr |= (fprintf(pf, "],\n      \"commit_gpu_ms\": %.6f,\n      \"commit_gpu_p90_ms\": %.6f,\n",
                   pr->med_commit_ms, pr->p90_commit_ms) < 0);
  werr |= (fprintf(pf, "      \"exec_cpu_repeats_ms\": [") < 0);
  for (uint32_t i = 0; i < pr->repeats; i++) {
    werr |= (fprintf(pf, "%s%.6f", i ? ", " : "", pr->rep_exec_cpu_ms ? pr->rep_exec_cpu_ms[i] : 0.0) < 0);
  }
  werr |= (fprintf(pf, "],\n      \"granularity\": \"Relaxed\",\n") < 0);
  werr |= (fprintf(pf, "      \"passes\": [") < 0);
  for (uint32_t t = 0; t < pr->npasses; t++) {
    const PerfPassRow *p = &pr->passes[t];
    werr |= (fprintf(pf, "%s{\"id\": ", t ? ", " : "") < 0);
    writeJsonEscaped(pf, p->id);
    werr |= (fprintf(pf, ", \"kind\": ") < 0);
    writeJsonEscaped(pf, p->kind);
    if (p->shader_key[0]) {
      werr |= (fprintf(pf, ", \"shader_key\": ") < 0);
      writeJsonEscaped(pf, p->shader_key);
    }
    werr |= (fprintf(pf, ", \"ms\": %.6f, \"disps\": %u, \"tg\": %u}", p->ms, p->disps, p->tg) < 0);
  }
  werr |= (fprintf(pf, "],\n      \"shaders\": [") < 0);
  for (uint32_t s = 0; s < pr->nshaders; s++) {
    const PerfShaderRow *sr = &pr->shaders[s];
    werr |= (fprintf(pf, "%s{\"key\": ", s ? ", " : "") < 0);
    writeJsonEscaped(pf, sr->key);
    werr |= (fprintf(pf, ", \"kind\": ") < 0);
    writeJsonEscaped(pf, sr->kind);
    werr |= (fprintf(pf, ", \"ms\": %.6f, \"disps\": %u, \"tg\": %u}", sr->ms, sr->disps, sr->tg) < 0);
  }
  werr |= (fprintf(pf, "],\n      \"cpu\": {\"wall_ms\": %.3f, \"exec_cpu_ms\": %.6f, \"exec_cpu_p90_ms\": %.6f, \"exec_us_per_op\": %.6f, \"exec_ops\": %u}\n    }\n  }\n}\n",
                   pr->wall_ms, pr->med_exec_cpu_ms, pr->p90_exec_cpu_ms, pr->exec_us_per_op, pr->exec_ops) < 0);
  if (werr || ferror(pf)) {
    abortAtomicTempFile(&pf, tmp_path);
    snprintf(why, 320, "failed writing %s", perf_path);
    return 0;
  }
  return commitAtomicTempFile(&pf, tmp_path, perf_path, why);
}

static int writePassProfJsonAtomic(const ReplayCtx *r, const char *out_dir, const ExecPassProfSnapshot *pp,
                                   const char *frame_name, const char *git_sha, int dirty_flag,
                                   const char *machine_fp, int can_opt, int max_barriers, char why[320]) {
  char pp_path[PATH_MAX], tmp_path[PATH_MAX];
  snprintf(pp_path, sizeof(pp_path), "%s/pass_prof.json", out_dir);
  FILE *pf = openAtomicTempFile(pp_path, tmp_path, why);
  if (!pf) return 0;

  double denom = (pp->ugpu_ms > 1e-6) ? pp->ugpu_ms : ((pp->seg_ugpu_ms > 1e-6) ? pp->seg_ugpu_ms : pp->sum_seg_ms);
  int werr = 0;
  werr |= (fprintf(pf, "{\n  \"git\": ") < 0);
  writeJsonEscaped(pf, git_sha && git_sha[0] ? git_sha : "unknown");
  werr |= (fprintf(pf, ",\n  \"dirty\": %s,\n  \"fingerprint\": ", dirty_flag ? "true" : "false") < 0);
  writeJsonEscaped(pf, machine_fp && machine_fp[0] ? machine_fp : "unknown");
  werr |= (fprintf(pf, ",\n  \"frame\": ") < 0);
  writeJsonEscaped(pf, frame_name && frame_name[0] ? frame_name : "frame");
  werr |= (fprintf(pf, ",\n  \"mode\": ") < 0);
  writeJsonEscaped(pf, replayPassProfModeName(pp->mode));
  werr |= (fprintf(pf, ",\n  \"can_opt\": %s,\n  \"max_barriers\": %s,\n",
                   can_opt ? "true" : "false", max_barriers ? "true" : "false") < 0);
  werr |= (fprintf(pf, "  \"summary\": {\n"
                       "    \"tickets\": %u, \"segs\": %u, \"drop_segs\": %u, \"drop_splits\": %u,\n"
                       "    \"drop_buckets\": %u, \"drop_spans\": %u, \"drop_seg_records\": %u, \"complete\": true,\n"
                       "    \"ugpu_ms\": %.6f, \"span_ms\": %.6f, \"sum_ticket_ms\": %.6f, \"sum_seg_ms\": %.6f, \"seg_ugpu_ms\": %.6f\n"
                       "  },\n  \"buckets\": [",
                   pp->tickets, pp->segs, pp->drop_segs, pp->drop_splits,
                   pp->drop_buckets, pp->drop_spans, pp->drop_seg_records,
                   pp->ugpu_ms, pp->span_ms, pp->sum_ticket_ms, pp->sum_seg_ms, pp->seg_ugpu_ms) < 0);
  for (uint32_t i = 0; i < pp->nbuckets; i++) {
    const ExecPassProfBucket *b = &pp->buckets[i];
    double pct = denom > 1e-6 ? (100.0 * b->total_ms / denom) : 0.0;
    uint32_t cap_pipe = b->is_mixed ? 0u : findCapPipeByLive(r, b->pipe);
    werr |= (fprintf(pf, "%s\n    {\"rank\": %u, \"scope\": ", i ? "," : "", i + 1u) < 0);
    writeJsonEscaped(pf, b->is_mixed ? "encoder_mixed" : "pipeline");
    werr |= (fputs(", \"kind\": ", pf) < 0);
    writeJsonEscaped(pf, replayPassProfKindName(b->kind));
    werr |= (fprintf(pf, ", \"key32\": \"%08x\", \"pipe\": %u, \"cap_pipe\": %u, \"ms\": %.6f, \"pct\": %.3f, "
                         "\"calls\": %u, \"disps\": %u, \"ind\": %u, \"mesh\": %u, \"barriers\": %u, "
                         "\"total_tg\": %llu, \"max_g\": [%u, %u, %u], \"max_tg\": %u, \"tgm\": %u, "
                         "\"res\": [%u, %u], \"mixed_segs\": %u}",
                     b->key32, b->pipe, cap_pipe, b->total_ms, pct,
                     b->calls, b->disps, b->ind, (unsigned)b->mesh, b->bars,
                     (unsigned long long)b->total_tg, b->max_g[0], b->max_g[1], b->max_g[2],
                     b->max_tg, b->tgm, (unsigned)b->res_w, (unsigned)b->res_h, b->mixed_segs) < 0);
  }
  werr |= (fprintf(pf, "\n  ],\n  \"segments\": [") < 0);
  for (uint32_t i = 0; i < pp->nseg_list; i++) {
    const ExecPassProfSeg *s = &pp->seg_list[i];
    uint32_t cap_pipe = findCapPipeByLive(r, s->pipe);
    werr |= (fprintf(pf, "%s\n    {\"ticket\": %llu, \"hw\": %u, \"idx\": %u, \"kind\": ",
                     i ? "," : "", (unsigned long long)s->ticket, (unsigned)s->hw, s->seg_idx) < 0);
    writeJsonEscaped(pf, replayPassProfKindName(s->kind));
    werr |= (fprintf(pf, ", \"ms\": %.6f, \"t0\": %.6f, \"t1\": %.6f, \"valid\": %s, "
                         "\"first_op\": %u, \"ops\": %u, \"pipe\": %u, \"cap_pipe\": %u, "
                         "\"key32\": \"%08x\", \"alt_key32\": \"%08x\", \"count\": %u, \"ind\": %u, "
                         "\"mesh\": %u, \"barriers\": %u, \"total_tg\": %llu, \"max_g\": [%u, %u, %u], "
                         "\"res\": [%u, %u], \"rt\": ",
                     s->ms, s->t0, s->t1, s->valid ? "true" : "false",
                     s->first_op, s->ops, s->pipe, cap_pipe,
                     s->key32, s->alt_key32, s->count, s->ind_count,
                     (unsigned)s->mesh, s->barriers, (unsigned long long)s->total_tg,
                     s->max_g[0], s->max_g[1], s->max_g[2], (unsigned)s->res_w, (unsigned)s->res_h) < 0);
    writeJsonEscaped(pf, s->rt);
    werr |= (fprintf(pf, ", \"npipes\": %u, \"npipes_sat\": %s, \"kmask\": %u, \"bar_pre\": %s}",
                     (unsigned)s->npipes, s->npipes_sat ? "true" : "false",
                     (unsigned)s->kmask, s->bar_pre ? "true" : "false") < 0);
  }
  werr |= (fprintf(pf, "\n  ]\n}\n") < 0);
  if (werr || ferror(pf)) {
    abortAtomicTempFile(&pf, tmp_path);
    snprintf(why, 320, "failed writing %s", pp_path);
    return 0;
  }
  return commitAtomicTempFile(&pf, tmp_path, pp_path, why);
}

// The live XN_OBS_CAP_TIMESTAMPS observer, and replay_plan.json, written atomically

typedef struct {
  uint64_t ticket;
  uint32_t npasses;
  uint8_t  seen;
  uint8_t  ended;
  uint8_t  completed;
} ReplayObsTicketRec;

typedef struct {
  _Atomic uint64_t ticket_begin;
  _Atomic uint64_t ticket_end;
  _Atomic uint64_t ticket_completed;
  _Atomic uint64_t ticket_aborted;
  _Atomic uint64_t pass_begin;
  _Atomic uint64_t pass_end;
  _Atomic uint64_t pass_times_total;
  _Atomic uint64_t pass_times_valid;
  _Atomic uint64_t pass_times_dropped;
  _Atomic uint64_t pass_times_unclassified;
  _Atomic uint64_t pass_time_bad_order;
  _Atomic uint64_t pass_nesting_err;
  _Atomic uint64_t pass_index_err;
  _Atomic uint64_t ticket_match_err;
  // Single-thread encode-side nesting tracker (exec worker thread only)
  int in_ticket;
  uint64_t cur_ticket;
  int in_pass;
  uint32_t open_pass_idx;
  uint32_t expected_next_pass;
  // Combined plan digest + O(1) direct-indexed per-ticket record table (shared between encode & async completion threads)
  pthread_mutex_t hash_mu;
  uint64_t obs_plan_hash;
  uint64_t obs_plan_tickets;
  uint64_t base_ticket;
  int has_base_ticket;
  ReplayObsTicketRec *tickets;
  uint32_t ntickets;
  uint32_t cap_tickets;
} ReplayObsTsCtx;

static ReplayObsTicketRec *replayObsFindTicketLocked(ReplayObsTsCtx *o, uint64_t ticket) {
  if (!o->has_base_ticket || ticket < o->base_ticket) return NULL;
  uint64_t idx = ticket - o->base_ticket;
  if (idx >= (uint64_t)o->ntickets) return NULL;
  ReplayObsTicketRec *rec = &o->tickets[idx];
  return (rec->seen && rec->ticket == ticket) ? rec : NULL;
}

static void replayObsTicketBegin(void *ctx, const XnObsTicketBegin *e) {
  ReplayObsTsCtx *o = (ReplayObsTsCtx *)ctx;
  atomic_fetch_add_explicit(&o->ticket_begin, 1u, memory_order_relaxed);
  if (!e || o->in_ticket || o->in_pass) {
    atomic_fetch_add_explicit(&o->pass_nesting_err, 1u, memory_order_relaxed);
  }
  o->in_ticket = 1;
  o->cur_ticket = e ? e->ticket : 0u;
  o->in_pass = 0;
  o->open_pass_idx = 0u;
  o->expected_next_pass = 0u;
  if (e) {
    pthread_mutex_lock(&o->hash_mu);
    if (!o->has_base_ticket) {
      o->base_ticket = e->ticket;
      o->has_base_ticket = 1;
    }
    if (e->ticket < o->base_ticket ||
        (e->ticket - o->base_ticket) >= (uint64_t)UINT32_MAX ||
        (size_t)(e->ticket - o->base_ticket) >= SIZE_MAX / sizeof(*o->tickets)) {
      atomic_fetch_add_explicit(&o->ticket_match_err, 1u, memory_order_relaxed);
    } else {
      uint32_t idx = (uint32_t)(e->ticket - o->base_ticket);
      if (idx >= o->cap_tickets) {
        size_t need = (size_t)idx + 1u;
        size_t max_elems = SIZE_MAX / sizeof(*o->tickets);
        if (max_elems > (size_t)UINT32_MAX) max_elems = (size_t)UINT32_MAX;
        size_t ncap = o->cap_tickets ? (size_t)o->cap_tickets : 64u;
        while (ncap < need) {
          if (ncap > max_elems / 2u) { ncap = need; break; }
          ncap *= 2u;
        }
        if (ncap > max_elems) {
          atomic_fetch_add_explicit(&o->ticket_match_err, 1u, memory_order_relaxed);
          pthread_mutex_unlock(&o->hash_mu);
          return;
        }
        ReplayObsTicketRec *nt = (ReplayObsTicketRec *)realloc(o->tickets, ncap * sizeof(*nt));
        if (!nt) {
          atomic_fetch_add_explicit(&o->ticket_match_err, 1u, memory_order_relaxed);
          pthread_mutex_unlock(&o->hash_mu);
          return;
        }
        memset(nt + o->cap_tickets, 0, (ncap - (size_t)o->cap_tickets) * sizeof(*nt));
        o->tickets = nt;
        o->cap_tickets = (uint32_t)ncap;
      }
      if (idx >= o->ntickets) o->ntickets = idx + 1u;
      ReplayObsTicketRec *rec = &o->tickets[idx];
      if (rec->seen) {
        atomic_fetch_add_explicit(&o->ticket_match_err, 1u, memory_order_relaxed);
      } else {
        *rec = (ReplayObsTicketRec){
          .ticket = e->ticket,
          .npasses = 0u,
          .seen = 1u,
          .ended = 0u,
          .completed = 0u,
        };
      }
    }
    pthread_mutex_unlock(&o->hash_mu);
  } else {
    atomic_fetch_add_explicit(&o->ticket_match_err, 1u, memory_order_relaxed);
  }
}

static void replayObsPassBegin(void *ctx, const XnObsPassBegin *e) {
  ReplayObsTsCtx *o = (ReplayObsTsCtx *)ctx;
  atomic_fetch_add_explicit(&o->pass_begin, 1u, memory_order_relaxed);
  if (!o->in_ticket || o->in_pass || !e || e->pass_index != o->expected_next_pass) {
    atomic_fetch_add_explicit(&o->pass_nesting_err, 1u, memory_order_relaxed);
  }
  if (!e || e->ticket != o->cur_ticket) {
    atomic_fetch_add_explicit(&o->ticket_match_err, 1u, memory_order_relaxed);
  }
  o->in_pass = 1;
  o->open_pass_idx = e ? e->pass_index : 0u;
}

static void replayObsPassEnd(void *ctx, const XnObsPassEnd *e) {
  ReplayObsTsCtx *o = (ReplayObsTsCtx *)ctx;
  atomic_fetch_add_explicit(&o->pass_end, 1u, memory_order_relaxed);
  if (!o->in_ticket || !o->in_pass || !e || e->pass_index != o->open_pass_idx) {
    atomic_fetch_add_explicit(&o->pass_nesting_err, 1u, memory_order_relaxed);
  }
  if (!e || e->ticket != o->cur_ticket) {
    atomic_fetch_add_explicit(&o->ticket_match_err, 1u, memory_order_relaxed);
  }
  o->in_pass = 0;
  o->expected_next_pass++;
}

static void replayObsTicketEnd(void *ctx, const XnObsTicketEnd *e) {
  ReplayObsTsCtx *o = (ReplayObsTsCtx *)ctx;
  atomic_fetch_add_explicit(&o->ticket_end, 1u, memory_order_relaxed);
  if (!o->in_ticket || o->in_pass || !e || e->npasses != o->expected_next_pass) {
    atomic_fetch_add_explicit(&o->pass_nesting_err, 1u, memory_order_relaxed);
  }
  if (!e || e->ticket != o->cur_ticket) {
    atomic_fetch_add_explicit(&o->ticket_match_err, 1u, memory_order_relaxed);
  }
  o->in_ticket = 0;
  if (e) {
    pthread_mutex_lock(&o->hash_mu);
    o->obs_plan_hash = xnPlanDigestCombine(o->obs_plan_hash, e->plan_hash);
    o->obs_plan_tickets++;
    ReplayObsTicketRec *rec = replayObsFindTicketLocked(o, e->ticket);
    if (!rec || rec->ended) {
      atomic_fetch_add_explicit(&o->ticket_match_err, 1u, memory_order_relaxed);
    } else {
      rec->npasses = e->npasses;
      rec->ended = 1u;
    }
    pthread_mutex_unlock(&o->hash_mu);
  }
}

static void replayObsTicketCompleted(void *ctx, const XnObsTicketDone *e) {
  ReplayObsTsCtx *o = (ReplayObsTsCtx *)ctx;
  atomic_fetch_add_explicit(&o->ticket_completed, 1u, memory_order_relaxed);
  if (!e) {
    atomic_fetch_add_explicit(&o->ticket_match_err, 1u, memory_order_relaxed);
    return;
  }
  int is_aborted = (e->flags & (XN_OBS_DONE_FAILED | XN_OBS_DONE_ABORTED)) != 0u;
  if (is_aborted) {
    atomic_fetch_add_explicit(&o->ticket_aborted, 1u, memory_order_relaxed);
  }
  uint32_t exp_npasses = e->npasses;
  pthread_mutex_lock(&o->hash_mu);
  ReplayObsTicketRec *rec = replayObsFindTicketLocked(o, e->ticket);
  if (!rec || rec->completed) {
    atomic_fetch_add_explicit(&o->ticket_match_err, 1u, memory_order_relaxed);
  } else {
    rec->completed = 1u;
    if (!is_aborted) {
      if (!rec->ended || rec->npasses != e->npasses) {
        atomic_fetch_add_explicit(&o->ticket_match_err, 1u, memory_order_relaxed);
      } else {
        exp_npasses = rec->npasses;
      }
    }
  }
  pthread_mutex_unlock(&o->hash_mu);

  if (is_aborted) return;

  if (e->npass_times != exp_npasses) {
    atomic_fetch_add_explicit(&o->pass_index_err, 1u, memory_order_relaxed);
  }
  uint64_t seen_stk[16];
  size_t nwords = ((size_t)exp_npasses + 63u) / 64u;
  uint64_t *seen = NULL;
  int seen_heap = 0;
  if (nwords > 0u) {
    if (nwords <= 16u) {
      memset(seen_stk, 0, nwords * sizeof(uint64_t));
      seen = seen_stk;
    } else {
      seen = (uint64_t *)calloc(nwords, sizeof(uint64_t));
      seen_heap = (seen != NULL);
      if (!seen) atomic_fetch_add_explicit(&o->pass_index_err, 1u, memory_order_relaxed);
    }
  }

  for (uint32_t i = 0u; i < e->npass_times; i++) {
    const XnObsPassTime *pt = xnObsPassTimeAt(e, i);
    atomic_fetch_add_explicit(&o->pass_times_total, 1u, memory_order_relaxed);
    if (!pt) {
      atomic_fetch_add_explicit(&o->pass_time_bad_order, 1u, memory_order_relaxed);
      continue;
    }
    if (pt->pass_index >= exp_npasses) {
      atomic_fetch_add_explicit(&o->pass_index_err, 1u, memory_order_relaxed);
    } else if (seen) {
      uint64_t bit = 1ull << (pt->pass_index & 63u);
      if (seen[pt->pass_index >> 6] & bit) {
        atomic_fetch_add_explicit(&o->pass_index_err, 1u, memory_order_relaxed);
      } else {
        seen[pt->pass_index >> 6] |= bit;
      }
    }
    int is_valid = (pt->flags & XN_OBS_TIME_VALID) != 0u;
    int is_dropped = (pt->flags & XN_OBS_TIME_DROPPED) != 0u;
    if (is_valid && !is_dropped) {
      if (isfinite(pt->start_s) && isfinite(pt->end_s) &&
          pt->end_s >= pt->start_s && pt->gpu_ns != UINT64_MAX) {
        atomic_fetch_add_explicit(&o->pass_times_valid, 1u, memory_order_relaxed);
      } else {
        atomic_fetch_add_explicit(&o->pass_time_bad_order, 1u, memory_order_relaxed);
      }
    } else if (is_dropped && !is_valid) {
      atomic_fetch_add_explicit(&o->pass_times_dropped, 1u, memory_order_relaxed);
    } else {
      // Neither VALID nor DROPPED (flags==0) or mutually-exclusive flags both set.
      atomic_fetch_add_explicit(&o->pass_times_unclassified, 1u, memory_order_relaxed);
    }
  }
  if (seen) {
    for (uint32_t p = 0u; p < exp_npasses; p++) {
      if ((seen[p >> 6] & (1ull << (p & 63u))) == 0ull) {
        atomic_fetch_add_explicit(&o->pass_index_err, 1u, memory_order_relaxed);
      }
    }
    if (seen_heap) free(seen);
  }
}

static int writeReplayPlanJsonAtomic(const char *out_dir, uint64_t plan_hash, uint64_t plan_tickets,
                                     const ExecCounts *cnt, int perf_mode, int obs_timestamps,
                                     const ReplayObsTsCtx *obs, const char *frame_name,
                                     const char *git_sha, int dirty_flag, const char *machine_fp,
                                     char why[320]) {
  char plan_path[PATH_MAX], tmp_path[PATH_MAX];
  snprintf(plan_path, sizeof(plan_path), "%s/replay_plan.json", out_dir);
  FILE *pf = openAtomicTempFile(plan_path, tmp_path, why);
  if (!pf) return 0;

  int werr = 0;
  werr |= (fprintf(pf, "{\n  \"plan_hash_version\": %u,\n  \"plan_hash\": \"%016llx\",\n  \"plan_hash_u64\": %llu,\n  \"plan_tickets\": %llu,\n",
                   (unsigned)XN_PLAN_DIGEST_VERSION, (unsigned long long)plan_hash,
                   (unsigned long long)plan_hash, (unsigned long long)plan_tickets) < 0);
  werr |= (fprintf(pf, "  \"mode\": \"%s\",\n  \"obs_timestamps\": %s,\n  \"frame\": ",
                   perf_mode ? "perf" : "diagnosis", obs_timestamps ? "true" : "false") < 0);
  writeJsonEscaped(pf, frame_name && frame_name[0] ? frame_name : "frame");
  werr |= (fputs(",\n  \"git\": ", pf) < 0);
  writeJsonEscaped(pf, git_sha && git_sha[0] ? git_sha : "unknown");
  werr |= (fprintf(pf, ",\n  \"dirty\": %s,\n  \"fingerprint\": ", dirty_flag ? "true" : "false") < 0);
  writeJsonEscaped(pf, machine_fp && machine_fp[0] ? machine_fp : "unknown");
  // Structural ExecCounts only (explicitly excluding non-deterministic timing commit_gpu_ns).
  werr |= (fprintf(pf, ",\n  \"exec_counts\": {\n"
                       "    \"tickets\": %llu, \"encoders\": %llu,\n"
                       "    \"draws\": %llu, \"dispatches\": %llu,\n"
                       "    \"barriers\": %llu, \"converts\": %llu, \"waits_held\": %llu,\n"
                       "    \"records_over_limit\": %llu, \"descriptor_faults\": %llu, \"dropped_times\": %llu\n  }",
                   (unsigned long long)cnt->tickets, (unsigned long long)cnt->encoders,
                   (unsigned long long)cnt->draws, (unsigned long long)cnt->dispatches,
                   (unsigned long long)cnt->barriers, (unsigned long long)cnt->converts,
                   (unsigned long long)cnt->waits_held, (unsigned long long)cnt->records_over_limit,
                   (unsigned long long)cnt->descriptor_faults,
                   (unsigned long long)cnt->dropped_times) < 0);
  if (obs_timestamps && obs) {
    uint64_t o_tb = atomic_load_explicit(&obs->ticket_begin, memory_order_relaxed);
    uint64_t o_te = atomic_load_explicit(&obs->ticket_end, memory_order_relaxed);
    uint64_t o_tc = atomic_load_explicit(&obs->ticket_completed, memory_order_relaxed);
    uint64_t o_ab = atomic_load_explicit(&obs->ticket_aborted, memory_order_relaxed);
    uint64_t o_pb = atomic_load_explicit(&obs->pass_begin, memory_order_relaxed);
    uint64_t o_pe = atomic_load_explicit(&obs->pass_end, memory_order_relaxed);
    uint64_t o_pt = atomic_load_explicit(&obs->pass_times_total, memory_order_relaxed);
    uint64_t o_pv = atomic_load_explicit(&obs->pass_times_valid, memory_order_relaxed);
    uint64_t o_pd = atomic_load_explicit(&obs->pass_times_dropped, memory_order_relaxed);
    uint64_t o_pu = atomic_load_explicit(&obs->pass_times_unclassified, memory_order_relaxed);
    uint64_t o_bo = atomic_load_explicit(&obs->pass_time_bad_order, memory_order_relaxed);
    uint64_t o_ne = atomic_load_explicit(&obs->pass_nesting_err, memory_order_relaxed);
    uint64_t o_pi = atomic_load_explicit(&obs->pass_index_err, memory_order_relaxed);
    uint64_t o_tm = atomic_load_explicit(&obs->ticket_match_err, memory_order_relaxed);
    int ph_match = (obs->obs_plan_hash == plan_hash && obs->obs_plan_tickets == plan_tickets);
    werr |= (fprintf(pf, ",\n  \"observer\": {\n"
                         "    \"ticket_begin\": %llu, \"ticket_end\": %llu, \"ticket_completed\": %llu, \"ticket_aborted\": %llu,\n"
                         "    \"pass_begin\": %llu, \"pass_end\": %llu,\n"
                         "    \"pass_times_total\": %llu, \"pass_times_valid\": %llu, \"pass_times_dropped\": %llu,\n"
                         "    \"pass_times_unclassified\": %llu, \"pass_time_bad_order\": %llu,\n"
                         "    \"pass_nesting_err\": %llu, \"pass_index_err\": %llu, \"ticket_match_err\": %llu,\n"
                         "    \"obs_plan_hash\": \"%016llx\", \"obs_plan_tickets\": %llu, \"plan_hash_match\": %s\n  }",
                     (unsigned long long)o_tb, (unsigned long long)o_te,
                     (unsigned long long)o_tc, (unsigned long long)o_ab,
                     (unsigned long long)o_pb, (unsigned long long)o_pe,
                     (unsigned long long)o_pt, (unsigned long long)o_pv,
                     (unsigned long long)o_pd, (unsigned long long)o_pu,
                     (unsigned long long)o_bo, (unsigned long long)o_ne,
                     (unsigned long long)o_pi, (unsigned long long)o_tm,
                     (unsigned long long)obs->obs_plan_hash,
                     (unsigned long long)obs->obs_plan_tickets, ph_match ? "true" : "false") < 0);
  }
  werr |= (fputs("\n}\n", pf) < 0);
  if (werr || ferror(pf)) {
    abortAtomicTempFile(&pf, tmp_path);
    snprintf(why, 320, "failed writing %s", plan_path);
    return 0;
  }
  return commitAtomicTempFile(&pf, tmp_path, plan_path, why);
}

typedef struct {
  uint32_t live_queue;
  uint64_t live_sub;
  uint32_t cap_item_idx;
} PerfSubmitMap;

typedef struct {
  pthread_mutex_t mu;
  pthread_cond_t cv;
  uint64_t committed[FCAP_QUEUE_LANE + 1u];
} PerfConvSync;

typedef struct {
  PerfConvSync *sync;
  uint32_t q;
} PerfConvQueueCtx;

typedef struct {
  uint32_t q;
  uint32_t item_idx;
  uint64_t seq;
} PerfConvItem;

typedef struct {
  uint64_t fence_id;
  uint64_t val;
} PerfFenceState;

typedef struct {
  uint32_t q;
  uint64_t fence_id;
  uint64_t init_cell;
  uint64_t val;
} PerfPendingSignal;

typedef struct {
  PerfFenceState *fences;
  uint32_t nfences, cap_fences;
  PerfFenceState *q_waits[FCAP_QUEUE_LANE + 1u];
  uint32_t nq_waits[FCAP_QUEUE_LANE + 1u], cap_q_waits[FCAP_QUEUE_LANE + 1u];
  PerfPendingSignal *pending_sigs;
  uint32_t npending_sigs, cap_pending_sigs;
  uint8_t q_label_wait[FCAP_QUEUE_LANE + 1u];
} PerfWaitTracker;

static void perfWaitTrackerFree(PerfWaitTracker *wt) {
  free(wt->fences);
  wt->fences = NULL; wt->nfences = wt->cap_fences = 0u;
  free(wt->pending_sigs);
  wt->pending_sigs = NULL; wt->npending_sigs = wt->cap_pending_sigs = 0u;
  for (uint32_t q = 0; q <= FCAP_QUEUE_LANE; q++) {
    free(wt->q_waits[q]);
    wt->q_waits[q] = NULL; wt->nq_waits[q] = wt->cap_q_waits[q] = 0u;
    wt->q_label_wait[q] = 0u;
  }
}

static void perfWaitTrackerReset(PerfWaitTracker *wt) {
  wt->nfences = 0u;
  wt->npending_sigs = 0u;
  for (uint32_t q = 0; q <= FCAP_QUEUE_LANE; q++) {
    wt->nq_waits[q] = 0u;
    wt->q_label_wait[q] = 0u;
  }
}

static uint64_t perfWaitFenceVal(PerfWaitTracker *wt, uint64_t fid, uint64_t init_cell) {
  for (uint32_t i = 0; i < wt->nfences; i++) {
    if (wt->fences[i].fence_id == fid) return wt->fences[i].val;
  }
  if (wt->nfences == wt->cap_fences) {
    uint32_t nc = wt->cap_fences ? wt->cap_fences * 2u : 32u;
    PerfFenceState *nf = (PerfFenceState *)realloc(wt->fences, (size_t)nc * sizeof(*nf));
    if (!nf) abort();
    wt->fences = nf; wt->cap_fences = nc;
  }
  wt->fences[wt->nfences++] = (PerfFenceState){fid, init_cell};
  return init_cell;
}

static int perfQueueIsHeld(const PerfWaitTracker *wt, uint32_t q);

// Returns 0 if applying `val` would LOWER the fence below its current modeled value.
static int perfWaitApplySignal(PerfWaitTracker *wt, uint64_t fid, uint64_t init_cell, uint64_t val) {
  (void)perfWaitFenceVal(wt, fid, init_cell);
  for (uint32_t i = 0; i < wt->nfences; i++) {
    if (wt->fences[i].fence_id == fid) {
      if (val < wt->fences[i].val) return 0;
      wt->fences[i].val = val;
      break;
    }
  }
  return 1;
}

// Returns 0 if a signal would LOWER a fence below its modeled value at the point it applies:
// Exec lets a queued signal lower a cell, but this tracker models fences as monotonic, so overlapped
// --perf fails closed on that pattern instead of mis-classifying held queues.
static int perfWaitNoteSignal(PerfWaitTracker *wt, uint32_t sig_q, uint64_t fid, uint64_t init_cell, uint64_t val) {
  if (val < perfWaitFenceVal(wt, fid, init_cell)) return 0;
  if (sig_q < FCAP_QUEUE_MAPS && perfQueueIsHeld(wt, sig_q)) {
    // Deferred lowering signals on a held queue (e.g. behind WAIT_LABEL) are rejected too.
    for (uint32_t i = 0; i < wt->npending_sigs; i++) {
      if (wt->pending_sigs[i].q == sig_q && wt->pending_sigs[i].fence_id == fid && val < wt->pending_sigs[i].val) {
        return 0;
      }
    }
    if (wt->npending_sigs == wt->cap_pending_sigs) {
      uint32_t nc = wt->cap_pending_sigs ? wt->cap_pending_sigs * 2u : 16u;
      PerfPendingSignal *ns = (PerfPendingSignal *)realloc(wt->pending_sigs, (size_t)nc * sizeof(*ns));
      if (!ns) abort();
      wt->pending_sigs = ns; wt->cap_pending_sigs = nc;
    }
    wt->pending_sigs[wt->npending_sigs++] = (PerfPendingSignal){sig_q, fid, init_cell, val};
    return 1;
  }
  if (!perfWaitApplySignal(wt, fid, init_cell, val)) return 0;
  // Propagate any deferred signals on queues unblocked by this signal.
  int progress = 1;
  while (progress) {
    progress = 0;
    uint32_t out = 0u;
    for (uint32_t i = 0; i < wt->npending_sigs; i++) {
      PerfPendingSignal ps = wt->pending_sigs[i];
      if (!perfQueueIsHeld(wt, ps.q)) {
        if (!perfWaitApplySignal(wt, ps.fence_id, ps.init_cell, ps.val)) return 0;
        progress = 1;
      } else {
        wt->pending_sigs[out++] = ps;
      }
    }
    wt->npending_sigs = out;
  }
  return 1;
}

static void perfWaitNoteWait(PerfWaitTracker *wt, uint32_t q, uint64_t fid, uint64_t init_cell, uint64_t val) {
  if (q > FCAP_QUEUE_LANE) return;
  if (perfWaitFenceVal(wt, fid, init_cell) >= val) return;
  if (wt->nq_waits[q] == wt->cap_q_waits[q]) {
    uint32_t nc = wt->cap_q_waits[q] ? wt->cap_q_waits[q] * 2u : 16u;
    PerfFenceState *nw = (PerfFenceState *)realloc(wt->q_waits[q], (size_t)nc * sizeof(*nw));
    if (!nw) abort();
    wt->q_waits[q] = nw; wt->cap_q_waits[q] = nc;
  }
  wt->q_waits[q][wt->nq_waits[q]++] = (PerfFenceState){fid, val};
}

static int perfQueueIsHeld(const PerfWaitTracker *wt, uint32_t q) {
  if (q >= FCAP_QUEUE_MAPS) return 0;
  if (wt->q_label_wait[q]) return 1;
  for (uint32_t i = 0; i < wt->nq_waits[q]; i++) {
    uint64_t fid = wt->q_waits[q][i].fence_id;
    uint64_t need = wt->q_waits[q][i].val;
    uint64_t cur = 0u;
    for (uint32_t k = 0; k < wt->nfences; k++) {
      if (wt->fences[k].fence_id == fid) { cur = wt->fences[k].val; break; }
    }
    if (cur < need) return 1;
  }
  return 0;
}

static void perfConvOnCommit(void *ctx, uint64_t ticket) {
  (void)ticket;
  PerfConvQueueCtx *qc = (PerfConvQueueCtx *)ctx;
  PerfConvSync *s = qc->sync;
  pthread_mutex_lock(&s->mu);
  if (qc->q <= FCAP_QUEUE_LANE) s->committed[qc->q]++;
  pthread_cond_broadcast(&s->cv);
  pthread_mutex_unlock(&s->mu);
}

static uint64_t perfConvReadCommitted(PerfConvSync *s, uint32_t q) {
  pthread_mutex_lock(&s->mu);
  uint64_t v = (q <= FCAP_QUEUE_LANE) ? s->committed[q] : 0u;
  pthread_mutex_unlock(&s->mu);
  return v;
}

static int perfConvWaitQueueCommitted(PerfConvSync *s, uint32_t q, uint64_t target, Exec *e, uint64_t timeout_ns) {
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  uint64_t end_ns = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec + timeout_ns;
  struct timespec dl = {.tv_sec = (time_t)(end_ns / 1000000000ull), .tv_nsec = (long)(end_ns % 1000000000ull)};
  pthread_mutex_lock(&s->mu);
  int ok = 1;
  while (s->committed[q] < target) {
    int rc = pthread_cond_timedwait(&s->cv, &s->mu, &dl);
    if (rc == ETIMEDOUT) { ok = 0; break; }
  }
  pthread_mutex_unlock(&s->mu);
  if (e && execIsDead(e)) return 0;
  return ok;
}

static int perfMapOverlapsConvJobs(const ExecStream *ms, const FcapItemRec *conv_it) {
  if (!ms || !ms->nmaps || !conv_it || conv_it->kind != FCAP_ITEM_CONVERT) return 0;
  for (uint32_t mi = 0; mi < ms->nmaps; mi++) {
    uint64_t m_va = ms->maps[mi].va;
    uint64_t m_bytes = (uint64_t)ms->maps[mi].pages * 65536ull;
    if (!m_bytes) continue;
    uint64_t m_end = (m_bytes > UINT64_MAX - m_va) ? UINT64_MAX : m_va + m_bytes;
    for (uint32_t ji = 0; ji < conv_it->u.convert.njobs; ji++) {
      uint64_t j_va = conv_it->u.convert.jobs[ji].va;
      uint64_t j_bytes = conv_it->u.convert.jobs[ji].bytes;
      if (!j_va || !j_bytes) continue;
      uint64_t j_end = (j_bytes > UINT64_MAX - j_va) ? UINT64_MAX : j_va + j_bytes;
      if (m_va < j_end && j_va < m_end) return 1;
    }
  }
  return 0;
}

static int perfSyncConvsBeforeMap(ReplayCtx *r, const LoadedCapture *cap, PerfConvSync *conv_sync,
                                  const uint64_t conv_submitted[FCAP_QUEUE_LANE + 1u],
                                  const PerfConvItem *conv_items, uint32_t nconv_items,
                                  const PerfWaitTracker *wt, uint32_t map_queue,
                                  const ExecStream *map_stream, uint32_t map_item_idx, char why[320]) {
  // Wait for all runnable conversions (MAINT + every currently unheld title queue), and fail
  // closed if another queue's MAP overlaps a still-held queue's pending conversion (preventing
  // map-only leapfrog corruption while never deadlocking on disjoint MAPs before later SIGNALs).
  for (uint32_t cq = 0; cq <= FCAP_QUEUE_LANE; cq++) {
    if (conv_submitted[cq] == 0u) continue;
    if (cq < FCAP_QUEUE_MAPS && perfQueueIsHeld(wt, cq)) {
      if (cq == map_queue) continue; // same-queue FIFO already orders CONVERT before MAP
      uint64_t done = perfConvReadCommitted(conv_sync, cq);
      if (done < conv_submitted[cq]) {
        for (uint32_t k = 0; k < nconv_items; k++) {
          if (conv_items[k].q != cq || conv_items[k].seq <= done) continue;
          if (perfMapOverlapsConvJobs(map_stream, &cap->items[conv_items[k].item_idx])) {
            r->run.meta.unsupported_records++;
            snprintf(why, 320,
                     "overlapped --perf: MAP item %u on queue %u overlaps pending wait-gated CONVERT item %u on queue %u (use diagnosis mode)",
                     map_item_idx, map_queue, conv_items[k].item_idx, cq);
            return 0;
          }
        }
      }
      continue;
    }
    if (!perfConvWaitQueueCommitted(conv_sync, cq, conv_submitted[cq], r->exec, 30000000000ull)) {
      r->run.meta.not_idle = 1u;
      snprintf(why, 320, "overlapped CONVERT on queue %u timed out before MAP item %u", cq, map_item_idx);
      return 0;
    }
  }
  return 1;
}

static int runPerfMode(ReplayCtx *r, uint32_t repeats, int pass_prof_mode, int can_opt,
                       PerfReport *out_report, char why[320]) {
  const LoadedCapture *cap = r->cap;
  memset(out_report, 0, sizeof(*out_report));
  g_phase = "perf";
  if (repeats == 0u) repeats = 20u;
  if ((repeats > 1u || pass_prof_mode > 0) && !capCheckPerfRepeatMsaa(cap, why)) return 0;

  double *rep_ms = (double *)calloc(repeats, sizeof(double));
  double *rep_union_ms = (double *)calloc(repeats, sizeof(double));
  double *rep_span_ms = (double *)calloc(repeats, sizeof(double));
  double *rep_commit_ms = (double *)calloc(repeats, sizeof(double));
  double *rep_exec_cpu_ms = (double *)calloc(repeats, sizeof(double));
  if (!rep_ms || !rep_union_ms || !rep_span_ms || !rep_commit_ms || !rep_exec_cpu_ms) {
    free(rep_ms); free(rep_union_ms); free(rep_span_ms); free(rep_commit_ms); free(rep_exec_cpu_ms);
    snprintf(why, 320, "oom repeats");
    return 0;
  }
  int pp_armed = 0;
  int has_pp_snap = 0;
  ExecPassProfSnapshot pp_snap;
  memset(&pp_snap, 0, sizeof(pp_snap));

  // Pre-remap all SUBMIT and MAP streams once into heap-stable ExecStream structs:
  // execSubmit() retains the ExecStream* pointer asynchronously until execWaitIdleNoFault().
  FcapStreamData *remapped = (FcapStreamData *)calloc(cap->nitems + 1u, sizeof(FcapStreamData));
  ExecStream *perf_streams = (ExecStream *)calloc(cap->nitems + 1u, sizeof(ExecStream));
  ExecOp **map_ops_arr = (ExecOp **)calloc(cap->nitems + 1u, sizeof(ExecOp *));
  uint32_t **map_pl_arr = (uint32_t **)calloc(cap->nitems + 1u, sizeof(uint32_t *));
  PerfSubmitMap *sub_map = (PerfSubmitMap *)calloc(cap->nitems + 1u, sizeof(PerfSubmitMap));
  ExecTime *last_times = NULL;
  uint32_t max_times = 4096u;
  uint32_t nlast_times = 0u;
  uint32_t nsub_map = 0u;
  uint32_t total_est_ops = 0u;
  PerfConvSync conv_sync = {.mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER};
  PerfConvQueueCtx conv_qctx[FCAP_QUEUE_LANE + 1u];
  uint64_t conv_submitted[FCAP_QUEUE_LANE + 1u];
  memset(conv_submitted, 0, sizeof(conv_submitted));
  for (uint32_t q = 0; q <= FCAP_QUEUE_LANE; q++) conv_qctx[q] = (PerfConvQueueCtx){&conv_sync, q};
  PerfConvItem *conv_items = (PerfConvItem *)calloc(cap->nitems + 1u, sizeof(PerfConvItem));
  uint32_t nconv_items = 0u;
  PerfWaitTracker wait_tracker;
  memset(&wait_tracker, 0, sizeof(wait_tracker));

  if (!remapped || !perf_streams || !map_ops_arr || !map_pl_arr || !sub_map || !conv_items) {
    free(remapped); free(perf_streams); free(map_ops_arr); free(map_pl_arr); free(sub_map); free(conv_items);
    free(rep_ms); free(rep_union_ms); free(rep_span_ms); free(rep_commit_ms); free(rep_exec_cpu_ms);
    snprintf(why, 320, "oom remapped streams");
    return 0;
  }
  for (uint32_t ii = 0; ii < cap->nitems; ii++) {
    const FcapItemRec *it = &cap->items[ii];
    if (it->kind == FCAP_ITEM_SUBMIT) {
      if (!remapStream(r, &it->u.submit, &remapped[ii], why)) goto perf_fail;
      perf_streams[ii] = fcapStreamView(&remapped[ii]);
      perf_streams[ii].flags |= EXEC_TIMES;
      total_est_ops += remapped[ii].nops;
    } else if (it->kind == FCAP_ITEM_MAP && it->u.map_op.nmaps > 0u) {
      ExecOp *ops = (ExecOp *)malloc((size_t)it->u.map_op.nmaps * sizeof(ExecOp));
      uint32_t *pl = (uint32_t *)malloc((size_t)(it->u.map_op.npage_list ? it->u.map_op.npage_list : 1u) * sizeof(uint32_t));
      if (!ops || !pl) {
        free(ops); free(pl);
        snprintf(why, 320, "oom map_op stream");
        goto perf_fail;
      }
      for (uint32_t m = 0; m < it->u.map_op.nmaps; m++) ops[m] = (ExecOp){EXEC_OP_MAP, m};
      for (uint32_t p = 0; p < it->u.map_op.npage_list; p++) {
        uint32_t cap_pg = it->u.map_op.page_list[p];
        if (cap_pg == MEM_NONE) {
          pl[p] = MEM_NONE;
        } else {
          int32_t idx = phashFind(r, cap_pg);
          if (idx < 0) {
            free(ops); free(pl);
            r->run.meta.unknown_objects++;
            snprintf(why, 320, "overlapped MAP item %u unknown phys_id %u", ii, cap_pg);
            goto perf_fail;
          }
          pl[p] = r->upages[idx].live_phys;
        }
      }
      map_ops_arr[ii] = ops;
      map_pl_arr[ii] = pl;
      perf_streams[ii] = (ExecStream){
        .version = EXEC_VERSION, .nops = it->u.map_op.nmaps, .ops = ops,
        .nmaps = it->u.map_op.nmaps, .maps = it->u.map_op.maps,
        .npage_list = it->u.map_op.npage_list, .page_list = pl,
      };
      total_est_ops += it->u.map_op.nmaps;
    } else if (it->kind == FCAP_ITEM_PRESENT_PLANES) {
      if (it->u.present_planes.p2_flags & ~(uint32_t)EXEC_PRESENT2_DO_NOT_WAIT) {
        r->run.meta.unsupported_records++;
        snprintf(why, 320, "overlapped PRESENT_PLANES item %u unknown p2_flags 0x%x",
                 ii, it->u.present_planes.p2_flags);
        goto perf_fail;
      }
    }
  }

  if (total_est_ops > 2048u) {
    uint64_t want = (uint64_t)total_est_ops * 2u;
    max_times = (want > 65536u) ? 65536u : (uint32_t)want;
  }
  last_times = (ExecTime *)calloc(max_times, sizeof(ExecTime));
  if (!last_times) { snprintf(why, 320, "oom ExecTime buffer (%u)", max_times); goto perf_fail; }

  if (can_opt) execSetTimedCanOpt(r->exec, 1);

  double wall_start = nowSec();
  double wall_ms = 0.0;
  uint64_t drops_start = execPresent2Dropped(r->exec);

  // Run `repeats` unprofiled repeats for pure perf.json timing stats, followed by one
  // separate unrecorded trailing pass when --pass-prof is requested (verified by final hashes).
  uint32_t total_passes = repeats + (pass_prof_mode > 0 ? 1u : 0u);
  for (uint32_t rep = 0; rep < total_passes; rep++) {
    int is_pp_pass = (pass_prof_mode > 0 && rep == repeats);
    if (rep == 0u) {
      execResetScalers();
    } else {
      if (!restoreInitialPages(r, why)) goto perf_fail;
      if (!restoreTexturesForRepeat(r, why)) goto perf_fail;
      resetFencesCells(cap);
    }
    ExecTime drop[64];
    (void)execTimes(r->exec, drop, 64u);
    if (is_pp_pass) {
      execSetPassProf(r->exec, pass_prof_mode);
      pp_armed = 1;
    }
    uint32_t cur_arm = 0u;
    uint32_t swapped_disps = 0u;
    if (r->variant_dir && r->nvariants > 0u) {
      const char *seq = (r->variant_seq && r->variant_seq[0]) ? r->variant_seq : "01";
      int a = parseVariantArmChar(seq[rep % strlen(seq)]);
      if (a < 0 || a >= 16) {
        snprintf(why, 320, "invalid --variant-seq char '%c'", seq[rep % strlen(seq)]);
        goto perf_fail;
      }
      cur_arm = (uint32_t)a;
      for (uint32_t ii = 0u; ii < cap->nitems; ii++) {
        const FcapItemRec *it = &cap->items[ii];
        if (it->kind != FCAP_ITEM_SUBMIT) continue;
        for (uint32_t j = 0u; j < remapped[ii].ndispatches; j++) {
          uint32_t cid = it->u.submit.dispatches[j].pipeline;
          for (uint32_t vi = 0u; vi < r->nvariants; vi++) {
            if (r->variants[vi].cap_pipe == cid) {
              ExecHandle vh = r->variants[vi].handles[cur_arm];
              remapped[ii].dispatches[j].pipeline = vh ? vh : r->variants[vi].handles[0];
              if (vh && cur_arm != 0u) swapped_disps++;
              break;
            }
          }
        }
      }
    }
    ExecCounts cnt_before = execCount(r->exec);
    uint64_t gpu_ns_before = cnt_before.commit_gpu_ns;
    uint64_t dropped_times_before = cnt_before.dropped_times;
    uint64_t exec_cpu_before = execCpuNs(r->exec);
    perfWaitTrackerReset(&wait_tracker);
    nconv_items = 0u;
    if (!is_pp_pass) nsub_map = 0u;
    int submitted_gpu_work = 0;
    uint64_t presents_before = 0u, presents_submitted = 0u;
    pthread_mutex_lock(&r->present_mu);
    presents_before = r->present_calls;
    pthread_mutex_unlock(&r->present_mu);

    // Submit all items overlapped — zero drains or readbacks inside the frame.
    for (uint32_t ii = 0; ii < cap->nitems; ii++) {
      const FcapItemRec *it = &cap->items[ii];
      switch (it->kind) {
        case FCAP_ITEM_CONVERT: {
          if (it->u.convert.njobs > 0u) {
            if (!validateConvertJobs(cap, it->u.convert.jobs, it->u.convert.njobs, ii, why)) {
              r->run.meta.unsupported_records++;
              goto perf_fail;
            }
            GpuConvertJob *jobs = (GpuConvertJob *)malloc((size_t)it->u.convert.njobs * sizeof(*jobs));
            if (!jobs) { snprintf(why, 320, "oom"); goto perf_fail; }
            memcpy(jobs, it->u.convert.jobs, (size_t)it->u.convert.njobs * sizeof(*jobs));
            for (uint32_t j = 0; j < it->u.convert.njobs; j++) {
              jobs[j].texture = mapHandle(r, jobs[j].texture);
              if (!jobs[j].texture) {
                free(jobs);
                snprintf(why, 320, "overlapped CONVERT item %u unmapped texture", ii);
                goto perf_fail;
              }
            }
            // Route title-queue CONVERTs onto their own queue FIFO and MAINT/MAPS CONVERTs onto MAINT,
            // tracking per-queue commit completion for exact pre-MAP ordering.
            uint32_t cq = (it->id.queue < FCAP_QUEUE_MAPS) ? it->id.queue : FCAP_QUEUE_LANE;
            conv_submitted[cq]++;
            conv_items[nconv_items++] = (PerfConvItem){cq, ii, conv_submitted[cq]};
            if (it->id.queue < FCAP_QUEUE_MAPS) {
              execConvertAsyncOnQueue(r->exec, it->id.queue, jobs, it->u.convert.njobs, perfConvOnCommit, &conv_qctx[cq]);
            } else {
              execConvertAsync(r->exec, jobs, it->u.convert.njobs, perfConvOnCommit, &conv_qctx[cq]);
            }
            free(jobs);
            submitted_gpu_work = 1;
          }
          break;
        }
        case FCAP_ITEM_SIGNAL:
        case FCAP_ITEM_WAIT: {
          ExecFence *f = acquireFence(r->exec, it->u.fence.fence_id, it->u.fence.initial_cell);
          if (!f) { snprintf(why, 320, "execFence failed"); goto perf_fail; }
          if (it->kind == FCAP_ITEM_SIGNAL) {
            if (!perfWaitNoteSignal(&wait_tracker, it->id.queue, it->u.fence.fence_id, it->u.fence.initial_cell, it->u.fence.value)) {
              r->run.meta.unsupported_records++;
              snprintf(why, 320,
                       "overlapped --perf does not support SIGNAL item %u lowering fence %llu to %llu (use diagnosis mode)",
                       ii, (unsigned long long)it->u.fence.fence_id, (unsigned long long)it->u.fence.value);
              goto perf_fail;
            }
            if (it->id.queue == FCAP_QUEUE_LANE) execSignalMaint(r->exec, f, it->u.fence.value);
            else execSignal(r->exec, it->id.queue, f, it->u.fence.value);
          } else {
            perfWaitNoteWait(&wait_tracker, it->id.queue, it->u.fence.fence_id, it->u.fence.initial_cell, it->u.fence.value);
            execWait(r->exec, it->id.queue, f, it->u.fence.value);
          }
          break;
        }
        case FCAP_ITEM_WAIT_LABEL:
          if (it->id.queue <= FCAP_QUEUE_LANE) wait_tracker.q_label_wait[it->id.queue] = 1u;
          execWaitLabelPred(r->exec, it->id.queue, it->u.wait_label.va, it->u.wait_label.bytes,
                            it->u.wait_label.mask, (ExecCmp)it->u.wait_label.cmp, it->u.wait_label.value);
          break;
        case FCAP_ITEM_MAP: {
          if (it->u.map_op.nmaps > 0u) {
            if (!perfSyncConvsBeforeMap(r, cap, &conv_sync, conv_submitted, conv_items, nconv_items,
                                        &wait_tracker, it->id.queue, &perf_streams[ii], ii, why)) {
              goto perf_fail;
            }
            uint64_t lsub = execSubmit(r->exec, it->id.queue, &perf_streams[ii]);
            if (!lsub) {
              snprintf(why, 320, "overlapped MAP execSubmit failed at item %u", ii);
              goto perf_fail;
            }
            if (!is_pp_pass) sub_map[nsub_map++] = (PerfSubmitMap){it->id.queue, lsub, ii};
          }
          break;
        }
        case FCAP_ITEM_SUBMIT: {
          if (perf_streams[ii].nmaps > 0u &&
              !perfSyncConvsBeforeMap(r, cap, &conv_sync, conv_submitted, conv_items, nconv_items,
                                      &wait_tracker, it->id.queue, &perf_streams[ii], ii, why)) {
            goto perf_fail;
          }
          uint64_t lsub = execSubmit(r->exec, it->id.queue, &perf_streams[ii]);
          if (!lsub) {
            snprintf(why, 320, "overlapped execSubmit failed at item %u", ii);
            goto perf_fail;
          }
          if (!is_pp_pass) sub_map[nsub_map++] = (PerfSubmitMap){it->id.queue, lsub, ii};
          if (perf_streams[ii].nops > 0u) submitted_gpu_work = 1;
          break;
        }
        case FCAP_ITEM_PRESENT:
          break;
        case FCAP_ITEM_PRESENT_PLANES: {
          ExecHandle lp0 = it->u.present_planes.plane0 ? mapHandle(r, it->u.present_planes.plane0) : 0u;
          ExecHandle lp1 = it->u.present_planes.plane1 ? mapHandle(r, it->u.present_planes.plane1) : 0u;
          if (lp0 || lp1) {
            pthread_mutex_lock(&r->present_mu);
            r->want_present_tex = 0;
            pthread_mutex_unlock(&r->present_mu);
            execPresentPlanesEx(r->exec, it->id.queue, lp0, lp1,
                                it->u.present_planes.frame_no, it->u.present_planes.p2_flags);
            presents_submitted++;
          }
          break;
        }
        default:
          r->run.meta.unsupported_records++;
          snprintf(why, 320, "unsupported item kind %u", (unsigned)it->kind);
          goto perf_fail;
      }
    }

    if (!execWaitIdleNoFault(r->exec, 120000000000ull)) {
      r->run.meta.not_idle = 1u;
      snprintf(why, 320, "overlapped repeat %u not idle or GPU fault", rep);
      goto perf_fail;
    }
    if (presents_submitted > 0u) {
      (void)waitPresentCalls(r, presents_before + presents_submitted, 5000u);
    }
    uint64_t exec_cpu_after = execCpuNs(r->exec);
    if (!is_pp_pass) {
      rep_exec_cpu_ms[rep] = (exec_cpu_after >= exec_cpu_before)
                           ? ((double)(exec_cpu_after - exec_cpu_before) / 1e6) : 0.0;
    }
    if (pp_armed) {
      has_pp_snap = execTakePassProf(r->exec, &pp_snap);
      pp_armed = 0;
    }
    if (execIsDead(r->exec) || atomic_load_explicit(&g_faults, memory_order_acquire) > 0u) {
      r->run.meta.device_error++;
      snprintf(why, 320, "overlapped repeat %u GPU fault: %s", rep, g_first_fault);
      goto perf_fail;
    }
    uint64_t drops_now = execPresent2Dropped(r->exec);
    if (drops_now > drops_start) {
      r->run.meta.dropped_ops += (uint32_t)(drops_now - drops_start);
      snprintf(why, 320, "overlapped repeat %u dropped %llu PRESENT_PLANES call(s)",
               rep, (unsigned long long)(drops_now - drops_start));
      goto perf_fail;
    }

    if (is_pp_pass) {
      // Drain trailing pass ExecTimes without clobbering last_times from the clean repeat.
      ExecTime pp_drop[64];
      (void)execTimes(r->exec, pp_drop, 64u);
      if (!has_pp_snap) {
        snprintf(why, 320, "pass_prof requested (mode=%s) but no snapshot was captured",
                 replayPassProfModeName(pass_prof_mode));
        goto perf_fail;
      }
      if (pp_snap.drop_segs || pp_snap.drop_splits || pp_snap.drop_buckets ||
          pp_snap.drop_spans || pp_snap.drop_seg_records || pp_snap.alloc_failed) {
        snprintf(why, 320,
                 "pass_prof incomplete/truncated: drop_segs=%u drop_splits=%u drop_buckets=%u drop_spans=%u drop_seg_records=%u alloc_failed=%u",
                 pp_snap.drop_segs, pp_snap.drop_splits, pp_snap.drop_buckets,
                 pp_snap.drop_spans, pp_snap.drop_seg_records, pp_snap.alloc_failed);
        goto perf_fail;
      }
      continue;
    }

    ExecCounts cnt_after = execCount(r->exec);
    uint64_t gpu_ns_after = cnt_after.commit_gpu_ns;
    if (cnt_after.dropped_times > dropped_times_before) {
      r->run.meta.dropped_ops += (uint32_t)(cnt_after.dropped_times - dropped_times_before);
      snprintf(why, 320,
               "overlapped repeat %u dropped %llu GPU timestamp slot(s) prior to execTimes (refusing partial GPU sum)",
               rep, (unsigned long long)(cnt_after.dropped_times - dropped_times_before));
      goto perf_fail;
    }
    uint32_t avail = execTimes(r->exec, last_times, max_times);
    if (avail > max_times) {
      snprintf(why, 320, "execTimes truncated in repeat %u (%u available > %u buffer)",
               rep, avail, max_times);
      goto perf_fail;
    }
    nlast_times = avail;
    const char *log_tim = getenv("XNATIVE_REPLAY_LOG_TIM");
    if (log_tim && log_tim[0] && log_tim[0] != '0') {
      for (uint32_t ti = 0; ti < avail; ti++) {
        const ExecTime *et = &last_times[ti];
        for (uint32_t sm = 0; sm < nsub_map; sm++) {
          if (sub_map[sm].live_queue == et->queue && sub_map[sm].live_sub == et->submission) {
            const FcapItemRec *ci = &cap->items[sub_map[sm].cap_item_idx];
            fprintf(stderr, "TIM %u %u %llu %u %u %u %.9f %.9f\n", rep, ci->id.queue,
                    (unsigned long long)ci->id.submission, ci->id.list_ord, et->first_op, et->ops,
                    et->begin, et->end);
            break;
          }
        }
      }
    }
    double sum_ms = 0.0;
    for (uint32_t t = 0; t < nlast_times; t++) {
      if (last_times[t].end > last_times[t].begin) {
        sum_ms += (last_times[t].end - last_times[t].begin) * 1e3;
      }
    }
    if (sum_ms <= 0.0 && gpu_ns_after > gpu_ns_before) {
      sum_ms = (double)(gpu_ns_after - gpu_ns_before) / 1e6;
    }
    if (sum_ms <= 0.0 && submitted_gpu_work) {
      snprintf(why, 320,
               "overlapped repeat %u produced 0.0 ms GPU timestamps (refusing to report CPU wall time as GPU time)",
               rep);
      goto perf_fail;
    }
    rep_ms[rep] = sum_ms;
    if (!computeExecTimeUnionAndSpanMs(last_times, nlast_times, &rep_union_ms[rep], &rep_span_ms[rep], why)) {
      goto perf_fail;
    }
    rep_commit_ms[rep] = (gpu_ns_after >= gpu_ns_before) ? ((double)(gpu_ns_after - gpu_ns_before) / 1e6) : 0.0;
    if (r->variant_dir) {
      fprintf(stderr,
              "REP %u arm=%u swapped=%u union=%.4f span=%.4f sum=%.4f commit=%.4f bar=%llu enc=%llu draws=%llu disps=%llu\n",
              rep, cur_arm, swapped_disps, rep_union_ms[rep], rep_span_ms[rep], rep_ms[rep], rep_commit_ms[rep],
              (unsigned long long)(cnt_after.barriers - cnt_before.barriers),
              (unsigned long long)(cnt_after.encoders - cnt_before.encoders),
              (unsigned long long)(cnt_after.draws - cnt_before.draws),
              (unsigned long long)(cnt_after.dispatches - cnt_before.dispatches));
      if (r->nvariants > 0u && nlast_times > 0u) {
        double sw_sub_ms = 0.0;
        fprintf(stderr, "REPSUB %u arm=%u", rep, cur_arm);
        for (uint32_t t = 0; t < nlast_times; t++) {
          const ExecTime *et = &last_times[t];
          double dt = (et->end > et->begin) ? (et->end - et->begin) * 1e3 : 0.0;
          const FcapItemRec *cap_it = NULL;
          for (uint32_t sm = 0; sm < nsub_map; sm++) {
            if (sub_map[sm].live_queue == et->queue && sub_map[sm].live_sub == et->submission) {
              cap_it = &cap->items[sub_map[sm].cap_item_idx];
              break;
            }
          }
          if (!cap_it || cap_it->kind != FCAP_ITEM_SUBMIT) continue;
          const FcapStreamData *sd = &cap_it->u.submit;
          uint32_t end_op = et->first_op + et->ops;
          if (end_op > sd->nops) end_op = sd->nops;
          int has_sw = 0;
          for (uint32_t k = et->first_op; k < end_op && !has_sw; k++) {
            if (sd->ops[k].op != EXEC_OP_DISPATCH || sd->ops[k].at >= sd->ndispatches) continue;
            uint32_t ph = sd->dispatches[sd->ops[k].at].pipeline;
            for (uint32_t vi = 0; vi < r->nvariants; vi++) {
              if (r->variants[vi].cap_pipe == ph) { has_sw = 1; break; }
            }
          }
          if (has_sw) {
            sw_sub_ms += dt;
            fprintf(stderr, " q%u:s%llu:o%u=%.4f", cap_it->id.queue,
                    (unsigned long long)cap_it->id.submission, et->first_op, dt);
          }
        }
        fprintf(stderr, " SW_TOTAL=%.4f\n", sw_sub_ms);
      }
    }
    // Freeze wall_ms after the `repeats` clean measured repeats complete (before any trailing --pass-prof pass).
    if (rep + 1u == repeats) {
      wall_ms = (nowSec() - wall_start) * 1e3;
    }
  }
  if (can_opt) execSetTimedCanOpt(r->exec, 0);

  // Hash final present outputs (and any live attachment anchors) after last repeat.
  for (uint32_t ii = 0; ii < cap->nitems; ii++) {
    const FcapItemRec *it = &cap->items[ii];
    if (it->kind == FCAP_ITEM_PRESENT) {
      hashTextureRect(r, &it->id, FCAP_OUT_PRESENT, it->u.present.image_handle,
                      "present", it->u.present.src, 1, "present");
    } else if (it->kind == FCAP_ITEM_PRESENT_PLANES) {
      if (it->u.present_planes.plane0) {
        hashTextureSlice(r, &it->id, FCAP_OUT_PRESENT, it->u.present_planes.plane0,
                         "present", 0u, 0u, 1u, 0u, 1, "present");
      }
      if (it->u.present_planes.plane1) {
        const char *sub = it->u.present_planes.plane0 ? "plane1" : "present";
        hashTextureSlice(r, &it->id, FCAP_OUT_PRESENT, it->u.present_planes.plane1,
                         sub, 0u, 0u, 1u, 0u, 1, sub);
      }
    }
  }
  for (uint32_t ai = 0; ai < cap->nanchors; ai++) {
    const FcapAnchorRec *a = &cap->anchors[ai];
    if (a->kind != FCAP_ANCHOR_ATTACHMENT) continue;
    FcapOutKind ak = (a->slot == 8 || a->slot == 9) ? FCAP_OUT_DEPTH : FCAP_OUT_COLOR;
    char sub[32];
    snprintf(sub, sizeof(sub), "slot%d", a->slot);
    uint32_t plane = (a->slot == 9) ? 2u : 0u;
    uint32_t a_level = 0u, a_slice = 0u, a_layers = 1u;
    for (uint32_t ii = 0; ii < cap->nitems; ii++) {
      const FcapItemRec *it = &cap->items[ii];
      if (it->kind != FCAP_ITEM_SUBMIT) continue;
      if (it->id.queue != a->op_id.queue || it->id.submission != a->op_id.submission ||
          it->id.list_ord != a->op_id.list_ord) continue;
      const FcapStreamData *sd = &it->u.submit;
      if (a->op_id.op_ord < sd->nops && sd->ops[a->op_id.op_ord].op == EXEC_OP_PASS &&
          sd->ops[a->op_id.op_ord].at < sd->npasses) {
        const ExecPass *p = &sd->passes[sd->ops[a->op_id.op_ord].at];
        const ExecTarget *t = (a->slot >= 0 && a->slot < 8) ? &p->color[a->slot]
                            : (a->slot == 8 ? &p->depth : (a->slot == 9 ? &p->stencil : NULL));
        if (t && t->texture == a->resource_id) {
          a_level = t->level;
          a_slice = t->slice;
          a_layers = p->layers ? p->layers : 1u;
        }
      }
      break;
    }
    hashTextureSlice(r, &a->op_id, ak, a->resource_id, sub, a_level, a_slice, a_layers, plane, 0, NULL);
  }

  // Build stable capture-keyed pass rows & isolated per-shader GPU rows.
  PerfPassRow *passes = nlast_times ? (PerfPassRow *)calloc(nlast_times, sizeof(PerfPassRow)) : NULL;
  PerfShaderRow *shaders = nlast_times ? (PerfShaderRow *)calloc(nlast_times, sizeof(PerfShaderRow)) : NULL;
  if (nlast_times && (!passes || !shaders)) {
    free(passes); free(shaders);
    snprintf(why, 320, "oom perf pass/shader rows");
    goto perf_fail;
  }
  uint32_t nshaders = 0u;
  for (uint32_t t = 0; t < nlast_times; t++) {
    const ExecTime *et = &last_times[t];
    PerfPassRow *pr = &passes[t];
    double dt = (et->end > et->begin) ? (et->end - et->begin) * 1e3 : 0.0;
    pr->ms = dt;
    pr->disps = et->ops;
    snprintf(pr->kind, sizeof(pr->kind), "submit");

    // Map executor submission back to exact capture FcapOpId and stream ops.
    const FcapItemRec *cap_it = NULL;
    for (uint32_t sm = 0; sm < nsub_map; sm++) {
      if (sub_map[sm].live_queue == et->queue && sub_map[sm].live_sub == et->submission) {
        cap_it = &cap->items[sub_map[sm].cap_item_idx];
        break;
      }
    }
    if (cap_it) {
      FcapOpId oid = cap_it->id;
      oid.op_ord = et->first_op;
      fcapOpIdFormat(&oid, pr->id, sizeof(pr->id));
    } else {
      snprintf(pr->id, sizeof(pr->id), "q%u:s%llu:l0:o%u",
               et->queue, (unsigned long long)et->submission, et->first_op);
    }

    if (cap_it && cap_it->kind == FCAP_ITEM_SUBMIT) {
      const FcapStreamData *sd = &cap_it->u.submit;
      uint32_t end_op = et->first_op + et->ops;
      if (end_op > sd->nops) end_op = sd->nops;
      uint32_t single_pipe = 0u;
      int pipe_mixed = 0;
      uint32_t n_disps = 0u, n_draws = 0u, max_tg = 0u;
      int saw_pass = 0, saw_disp = 0, saw_copy = 0, saw_clear = 0;
      for (uint32_t k = et->first_op; k < end_op; k++) {
        ExecOp op = sd->ops[k];
        if (op.op == EXEC_OP_PASS && op.at < sd->npasses) {
          saw_pass = 1;
          const ExecPass *p = &sd->passes[op.at];
          for (uint32_t d = 0; d < p->draws && (p->first_draw + d) < sd->ndraws; d++) {
            n_draws++;
            uint32_t ph = sd->draws[p->first_draw + d].pipeline;
            if (ph) {
              if (!single_pipe) single_pipe = ph;
              else if (single_pipe != ph) pipe_mixed = 1;
            }
          }
        } else if (op.op == EXEC_OP_DISPATCH && op.at < sd->ndispatches) {
          saw_disp = 1;
          n_disps++;
          uint32_t ph = sd->dispatches[op.at].pipeline;
          if (ph) {
            if (!single_pipe) single_pipe = ph;
            else if (single_pipe != ph) pipe_mixed = 1;
            const FcapPipelineRec *pipe = findCapPipe(cap, ph);
            if (pipe) {
              uint32_t tg = pipe->group[0] * pipe->group[1] * pipe->group[2];
              if (tg > max_tg) max_tg = tg;
            }
          }
        } else if (op.op == EXEC_OP_COPY) saw_copy = 1;
        else if (op.op == EXEC_OP_CLEAR) saw_clear = 1;
      }
      if (saw_pass && !saw_disp) snprintf(pr->kind, sizeof(pr->kind), "render");
      else if (saw_disp && !saw_pass) snprintf(pr->kind, sizeof(pr->kind), "compute");
      else if (saw_copy && !saw_pass && !saw_disp) snprintf(pr->kind, sizeof(pr->kind), "copy");
      else if (saw_clear && !saw_pass && !saw_disp) snprintf(pr->kind, sizeof(pr->kind), "clear");
      pr->disps = n_disps + n_draws;
      pr->tg = max_tg;
      if (single_pipe && !pipe_mixed) {
        const FcapPipelineRec *pipe = findCapPipe(cap, single_pipe);
        if (pipe) {
          snprintf(pr->shader_key, sizeof(pr->shader_key), "%08x", pipe->key32);
          // Aggregate isolated single-pipeline GPU time into per-shader table.
          int found_s = -1;
          for (uint32_t si = 0; si < nshaders; si++) {
            if (strcmp(shaders[si].key, pr->shader_key) == 0 &&
                strcmp(shaders[si].kind, pr->kind) == 0) {
              found_s = (int)si;
              break;
            }
          }
          if (found_s >= 0) {
            shaders[found_s].ms += pr->ms;
            shaders[found_s].disps += pr->disps;
            if (pr->tg > shaders[found_s].tg) shaders[found_s].tg = pr->tg;
          } else {
            PerfShaderRow *sr = &shaders[nshaders++];
            snprintf(sr->key, sizeof(sr->key), "%s", pr->shader_key);
            snprintf(sr->kind, sizeof(sr->kind), "%s", pr->kind);
            sr->ms = pr->ms;
            sr->disps = pr->disps;
            sr->tg = pr->tg;
          }
        }
      }
    }
  }

  double *sorted_ms = (double *)malloc(repeats * sizeof(double));
  if (!sorted_ms) { free(passes); free(shaders); snprintf(why, 320, "oom sorted_ms"); goto perf_fail; }
  memcpy(sorted_ms, rep_ms, repeats * sizeof(double));
  qsort(sorted_ms, repeats, sizeof(double), cmpDouble);
  out_report->valid         = 1;
  out_report->rep_ms        = rep_ms;
  out_report->rep_union_ms  = rep_union_ms;
  out_report->rep_span_ms   = rep_span_ms;
  out_report->rep_commit_ms = rep_commit_ms;
  out_report->rep_exec_cpu_ms = rep_exec_cpu_ms;
  out_report->repeats       = repeats;
  out_report->med_ms        = pctSorted(sorted_ms, repeats, 50.0);
  out_report->p90_ms        = pctSorted(sorted_ms, repeats, 90.0);
  memcpy(sorted_ms, rep_union_ms, repeats * sizeof(double));
  qsort(sorted_ms, repeats, sizeof(double), cmpDouble);
  out_report->med_union_ms  = pctSorted(sorted_ms, repeats, 50.0);
  out_report->p90_union_ms  = pctSorted(sorted_ms, repeats, 90.0);
  memcpy(sorted_ms, rep_span_ms, repeats * sizeof(double));
  qsort(sorted_ms, repeats, sizeof(double), cmpDouble);
  out_report->med_span_ms   = pctSorted(sorted_ms, repeats, 50.0);
  out_report->p90_span_ms   = pctSorted(sorted_ms, repeats, 90.0);
  memcpy(sorted_ms, rep_commit_ms, repeats * sizeof(double));
  qsort(sorted_ms, repeats, sizeof(double), cmpDouble);
  out_report->med_commit_ms = pctSorted(sorted_ms, repeats, 50.0);
  out_report->p90_commit_ms = pctSorted(sorted_ms, repeats, 90.0);
  memcpy(sorted_ms, rep_exec_cpu_ms, repeats * sizeof(double));
  qsort(sorted_ms, repeats, sizeof(double), cmpDouble);
  out_report->med_exec_cpu_ms = pctSorted(sorted_ms, repeats, 50.0);
  out_report->p90_exec_cpu_ms = pctSorted(sorted_ms, repeats, 90.0);
  out_report->exec_ops        = total_est_ops;
  out_report->exec_us_per_op  = total_est_ops ? (out_report->med_exec_cpu_ms * 1000.0 / (double)total_est_ops) : 0.0;
  out_report->can_opt         = can_opt;
  out_report->pass_prof_mode  = pass_prof_mode;
  out_report->wall_ms         = wall_ms;
  out_report->passes          = passes;
  out_report->npasses         = nlast_times;
  out_report->shaders         = shaders;
  out_report->nshaders        = nshaders;
  out_report->has_pass_prof   = has_pp_snap;
  out_report->pp              = pp_snap;
  free(sorted_ms);

  for (uint32_t cq = 0; cq <= FCAP_QUEUE_LANE; cq++) {
    if (conv_submitted[cq] > 0u) (void)perfConvWaitQueueCommitted(&conv_sync, cq, conv_submitted[cq], r->exec, 5000000000ull);
  }
  pthread_mutex_destroy(&conv_sync.mu);
  pthread_cond_destroy(&conv_sync.cv);
  perfWaitTrackerFree(&wait_tracker);
  for (uint32_t k = 0; k < cap->nitems; k++) {
    if (cap->items[k].kind == FCAP_ITEM_SUBMIT) freeStreamData(&remapped[k]);
    free(map_ops_arr[k]);
    free(map_pl_arr[k]);
  }
  free(last_times); free(sub_map); free(remapped); free(perf_streams); free(map_ops_arr); free(map_pl_arr); free(conv_items);
  return 1;

perf_fail:
  // Never call unbounded drain-based setters on failure; quiesceOrDestroyExec
  // uses a bounded 2 s quiesce timeout before tearing down exec safely.
  (void)pp_armed;
  execFreePassProf(&pp_snap);
  quiesceOrDestroyExec(r);
  pthread_mutex_destroy(&conv_sync.mu);
  pthread_cond_destroy(&conv_sync.cv);
  perfWaitTrackerFree(&wait_tracker);
  for (uint32_t k = 0; k < cap->nitems; k++) {
    if (cap->items[k].kind == FCAP_ITEM_SUBMIT) freeStreamData(&remapped[k]);
    free(map_ops_arr[k]);
    free(map_pl_arr[k]);
  }
  free(conv_items);
  free(last_times); free(sub_map); free(remapped); free(perf_streams); free(map_ops_arr); free(map_pl_arr);
  free(rep_ms); free(rep_union_ms); free(rep_span_ms); free(rep_commit_ms); free(rep_exec_cpu_ms);
  return 0;
}

// Synthetic captures, CPU only: a normal one and one with an out-of-bounds access for --validate

static const char kSynthMsl[] =
  "#include <metal_stdlib>\n"
  "using namespace metal;\n"
  "struct gpuEnv { ulong user, window, views, samplers; uint nviews, nsamplers; ulong fault; "
  "uint addr_hi[2]; ulong scratch; uint dispatch[3], tag; uint group_base[3], pad1; };\n"
  "static inline ulong host(ulong t, constant gpuEnv &e) { t &= 0xfffffffffful; return t + ((constant ulong *)e.window)[uint(t >> 30)]; }\n"
  "kernel void xn_fcap_synth(constant gpuEnv &env [[buffer(0)]], uint tid [[thread_position_in_grid]]) {\n"
  "  device const uint *u = (device const uint *)env.user;\n"
  "  ulong src = ulong(u[0]) | (ulong(u[1]) << 32), dst = ulong(u[2]) | (ulong(u[3]) << 32);\n"
  "  uint v = *(device const uint *)host(src + 4ul * tid, env);\n"
  "  *(device uint *)host(dst + 4ul * tid, env) = (v * 2654435761u) ^ tid ^ u[4];\n"
  "}\n";

// Shader with a planted out-of-bounds access: performs a runtime-indexed
// out-of-bounds threadgroup store+load across a threadgroup_barrier (idx = u[4] + (lid & 3) >= 16,
// preventing LLVM store-to-load elimination) caught deterministically by Metal Shader Validation
// (MTLShaderValidationEnabled), while harmless inside tile SRAM when unvalidated.
static const char kSynthOobMsl[] =
  "#include <metal_stdlib>\n"
  "using namespace metal;\n"
  "struct gpuEnv { ulong user, window, views, samplers; uint nviews, nsamplers; ulong fault; "
  "uint addr_hi[2]; ulong scratch; uint dispatch[3], tag; uint group_base[3], pad1; };\n"
  "static inline ulong host(ulong t, constant gpuEnv &e) { t &= 0xfffffffffful; return t + ((constant ulong *)e.window)[uint(t >> 30)]; }\n"
  "kernel void xn_fcap_synth_oob(constant gpuEnv &env [[buffer(0)]],\n"
  "                              uint tid [[thread_position_in_grid]],\n"
  "                              uint lid [[thread_index_in_threadgroup]]) {\n"
  "  threadgroup uint tg[16];\n"
  "  device const uint *u = (device const uint *)env.user;\n"
  "  ulong dst = ulong(u[2]) | (ulong(u[3]) << 32);\n"
  "  uint base = u[4];\n"
  "  tg[base + (lid & 3u)] = tid ^ 0x55aa1234u;\n"
  "  threadgroup_barrier(mem_flags::mem_threadgroup);\n"
  "  uint v = tg[base + ((lid + 1u) & 3u)];\n"
  "  *(device uint *)host(dst + 4ul * tid, env) = v;\n"
  "}\n";

typedef struct {
  uint8_t src_page[MEM_PAGE];
  uint8_t dst_page_pre[MEM_PAGE];
  uint8_t dst_page_post[MEM_PAGE];
  uint8_t tex_pre[64 * 64 * 4];
  const void *lib_bytes;
  size_t lib_len;
  ExecOp ops[2];
  ExecDispatch disp;
  ExecCopy copy_to_tex;
  ExecBind bind;
  uint32_t user_words[5];
  ExecStream stream;
  uint64_t src_va, dst_va;
  int is_oob;
  int post_phase;
} SynthMock;

static void smLimits(void *ctx, uint32_t *q, uint32_t *vr, uint32_t *sr) {
  (void)ctx; *q = 1u; *vr = 1024u; *sr = XN_RAW_SAMPLER_ROWS;
}
static uint32_t smMaxHandles(void *ctx) { (void)ctx; return 2u; }
static ExecQueueType smQType(void *ctx, uint32_t q) { (void)ctx; (void)q; return EXEC_QUEUE_DIRECT; }
static void smWalk(void *ctx, ExecCaptureQueuedFn fn, void *cb) {
  SynthMock *s = (SynthMock *)ctx;
  ExecCaptureQueued q1;
  memset(&q1, 0, sizeof(q1));
  q1.kind = EXEC_CAP_Q_SUBMIT; q1.queue = 0u; q1.arrival = 1u; q1.number = 1u; q1.stream = &s->stream;
  fn(cb, &q1);
  ExecCaptureQueued q2;
  memset(&q2, 0, sizeof(q2));
  q2.kind = EXEC_CAP_Q_PRESENT2; q2.queue = 0u; q2.arrival = 2u;
  q2.plane0 = 2u; q2.plane1 = 0u; q2.frame_no = s->is_oob ? 99999u : 1u; q2.p2_flags = 0u;
  fn(cb, &q2);
}
static uint32_t smRows(void *ctx, ExecRowSnapshot *out, uint32_t max) { (void)ctx; (void)out; (void)max; return 0u; }
static uint32_t smSamplers(void *ctx, ExecSamplerSnapshot *out, uint32_t max) { (void)ctx; (void)out; (void)max; return 0u; }
static int smTex(void *ctx, ExecHandle h, ExecTexSnapshot *out) {
  (void)ctx;
  if (h != 2u) return 0;
  *out = (ExecTexSnapshot){
    .handle = 2u, .format = 70u, .type = 2u, .width = 64u, .height = 64u, .depth = 1u,
    .levels = 1u, .slices = 1u, .samples = 1u, .usage = 3u,
  };
  return 1;
}
static uint32_t smFmtBytes(void *ctx, uint32_t fmt, uint32_t plane, uint32_t *blk) {
  (void)ctx; (void)plane; *blk = 1u; return (fmt == 70u) ? 4u : 0u;
}
static int smPipe(void *ctx, ExecHandle h, ExecPipelineSnapshot *out) {
  SynthMock *s = (SynthMock *)ctx;
  if (h != 1u) return 0;
  memset(out, 0, sizeof(*out));
  void *cp = malloc(s->lib_len);
  if (!cp) return 0;
  memcpy(cp, s->lib_bytes, s->lib_len);
  out->desc.compute_lib = cp;
  out->desc.compute_bytes = s->lib_len;
  out->desc.simd = 32u;
  out->desc.group[0] = 64u; out->desc.group[1] = 1u; out->desc.group[2] = 1u;
  out->desc.guest_group[0] = 64u; out->desc.guest_group[1] = 1u; out->desc.guest_group[2] = 1u;
  FcapHash kh;
  sha256Hw(s->lib_bytes, s->lib_len, &kh);
  memcpy(out->desc.key, kh.b, 32u);
  out->key32 = s->is_oob ? 0x51a700b1u : 0x51a70001u;
  return 1;
}
static void smFreePipe(void *ctx, ExecPipelineSnapshot *snap) {
  (void)ctx;
  free((void *)snap->desc.compute_lib);
  memset(snap, 0, sizeof(*snap));
}
static int smReadTex(void *ctx, ExecHandle h, uint32_t lv, uint32_t sl, uint32_t pl,
                     const uint32_t reg[6], void *out, size_t bytes) {
  SynthMock *s = (SynthMock *)ctx;
  (void)lv; (void)sl; (void)pl; (void)reg;
  if (h != 2u || bytes != sizeof(s->tex_pre)) return 0;
  if (s->post_phase && !s->is_oob) memcpy(out, s->dst_page_post, bytes);
  else memcpy(out, s->tex_pre, bytes);
  return 1;
}
static uint32_t smGpuPage(void *ctx, uint64_t va) {
  SynthMock *s = (SynthMock *)ctx;
  if (va == s->src_va) return 10u;
  if (va == s->dst_va) return 11u;
  return MEM_NONE;
}
static const void *smPageBytes(void *ctx, uint32_t pid) {
  SynthMock *s = (SynthMock *)ctx;
  if (pid == 10u) return s->src_page;
  if (pid == 11u) return s->dst_page_pre;
  return NULL;
}

static int makeSyntheticCapture(const char *dir, int is_oob) {
  char why[320] = {0};
  const char *src = is_oob ? kSynthOobMsl : kSynthMsl;
  NSData *lib = compileMslText([NSData dataWithBytes:src length:strlen(src)],
                               @"-O2", is_oob ? "synth_oob" : "synth", why);
  if (!lib) {
    fprintf(stderr, "xn_replay --make-synthetic%s FAIL: %s\n", is_oob ? "-oob" : "", why);
    return 1;
  }
  SynthMock *s = (SynthMock *)calloc(1u, sizeof(*s));
  if (!s) return 1;
  s->lib_bytes = lib.bytes;
  s->lib_len = lib.length;
  s->is_oob = is_oob;
  s->src_va = MEM_LO + 0x100000ull;
  s->dst_va = MEM_LO + 0x110000ull;

  uint32_t seed = 0x1234567u;
  uint32_t *src_u = (uint32_t *)(void *)s->src_page;
  uint32_t *pre_u = (uint32_t *)(void *)s->dst_page_pre;
  uint32_t *post_u = (uint32_t *)(void *)s->dst_page_post;
  s->user_words[0] = (uint32_t)s->src_va;
  s->user_words[1] = (uint32_t)(s->src_va >> 32);
  s->user_words[2] = (uint32_t)s->dst_va;
  s->user_words[3] = (uint32_t)(s->dst_va >> 32);
  s->user_words[4] = is_oob ? 20u : 0x5eed1234u;
  for (uint32_t i = 0; i < MEM_PAGE / 4u; i++) {
    seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5;
    src_u[i] = seed;
    pre_u[i] = 0xa5a5a5a5u;
    post_u[i] = (src_u[i] * 2654435761u) ^ i ^ s->user_words[4];
  }
  for (size_t i = 0; i < sizeof(s->tex_pre); i++) s->tex_pre[i] = (uint8_t)((i * 37u + 11u) & 0xffu);

  s->ops[0] = (ExecOp){EXEC_OP_DISPATCH, 0u};
  s->ops[1] = (ExecOp){EXEC_OP_COPY, 0u};
  s->bind.compute.user_at = 0u;
  s->bind.compute.user_words = 5u;
  s->disp.pipeline = 1u;
  s->disp.bind = 0u;
  s->disp.count[0] = is_oob ? 1u : (MEM_PAGE / (4u * 64u));
  s->disp.count[1] = 1u;
  s->disp.count[2] = 1u;
  s->copy_to_tex = (ExecCopy){
    .kind = EXEC_COPY_TO_TEXTURE, .to_texture = 2u, .to_level = 0u, .to_slice = 0u, .plane = 0u,
    .from_va = s->dst_va, .bytes = sizeof(s->tex_pre), .row_bytes = 64u * 4u,
    .size = {64u, 64u, 1u},
  };
  s->stream = (ExecStream){
    .version = EXEC_VERSION, .nops = is_oob ? 1u : 2u, .ops = s->ops,
    .ndispatches = 1u, .dispatches = &s->disp,
    .ncopies = is_oob ? 0u : 1u, .copies = is_oob ? NULL : &s->copy_to_tex,
    .nbinds = 1u, .binds = &s->bind,
    .upload = (const uint8_t *)s->user_words, .upload_bytes = sizeof(s->user_words),
  };

  ExecCaptureProvider prov = {
    .ctx = s, .get_limits = smLimits, .max_handles = smMaxHandles, .queue_type = smQType,
    .walk_queued = smWalk, .get_rows = smRows, .get_samplers = smSamplers, .get_tex = smTex,
    .format_bytes = smFmtBytes, .get_pipe = smPipe, .free_pipe = smFreePipe,
    .read_tex_plane = smReadTex, .gpu_page_at = smGpuPage, .page_bytes = smPageBytes,
    .va_lo = s->src_va, .va_hi = s->dst_va + MEM_PAGE,
  };
  ExecCaptureConfig cfg = {
    .dir = dir, .frame_number = is_oob ? 99999u : 1u,
    .build_fingerprint = "synthetic", .machine_fingerprint = "synthetic",
    .max_attachment_anchors = 0u, .record_anchors = is_oob ? 0 : 1, .quiesce_memory = 0,
  };
  FcapErr err;
  ExecCaptureSession *sess = execCaptureBegin(&prov, &cfg, &err);
  if (!sess) {
    fprintf(stderr, "xn_replay --make-synthetic FAIL: %s\n", err.what);
    free(s);
    return 1;
  }
  s->post_phase = 1; // execCaptureFinish reads CPU-computed post-dispatch expected pixels for present anchor.
  ExecCaptureStats stats;
  FcapEndRec end;
  FcapStatus st = execCaptureFinish(sess, is_oob ? 0 : 1, &stats, &end, &err);
  free(s);
  if (st != FCAP_OK) {
    fprintf(stderr, "xn_replay --make-synthetic finish FAIL: %s\n", err.what);
    return 1;
  }
  printf("synthetic%s v2 capture written to %s (items=%u pages=%llu anchors=%u)\n",
         is_oob ? "-oob" : "", dir, stats.items, (unsigned long long)stats.unique_pages, stats.anchors);
  return 0;
}

// The --neg suite: 7 required negative controls

static int runNegSuite(const char *r26_path) {
  int pass = 0, total = 7;
  FcapRun base;
  fcapRunInit(&base);
  snprintf(base.meta.fingerprint, sizeof(base.meta.fingerprint), "neg-fp");
  uint8_t att[67];
  for (size_t i = 0; i < sizeof(att); i++) att[i] = (uint8_t)(i * 7u + 3u);
  uint8_t uav[35];
  for (size_t i = 0; i < sizeof(uav); i++) uav[i] = (uint8_t)(i * 11u + 5u);

  FcapHash h_att, h_uav;
  fcapHashBytes(att, sizeof(att), &h_att);
  fcapHashBytes(uav, sizeof(uav), &h_uav);
  FcapOutRec r0 = {.op_id = {0, 1, 0, 0}, .kind = FCAP_OUT_COLOR, .status = FCAP_OUT_OK, .bytes = sizeof(att), .sha256 = h_att};
  snprintf(r0.resource, sizeof(r0.resource), "tex:10"); snprintf(r0.sub, sizeof(r0.sub), "slot0");
  FcapOutRec r1 = {.op_id = {0, 1, 0, 1}, .kind = FCAP_OUT_TEX_UAV, .status = FCAP_OUT_OK, .bytes = sizeof(uav), .sha256 = h_uav};
  snprintf(r1.resource, sizeof(r1.resource), "tex:11"); snprintf(r1.sub, sizeof(r1.sub), "l0:s0:p0");
  FcapOutRec r2 = {.op_id = {0, 2, 0, 0}, .kind = FCAP_OUT_COLOR, .status = FCAP_OUT_OK, .bytes = sizeof(att), .sha256 = h_att};
  snprintf(r2.resource, sizeof(r2.resource), "tex:12"); snprintf(r2.sub, sizeof(r2.sub), "slot0");
  FcapErr err;
  fcapRunAppend(&base, &r0, &err);
  fcapRunAppend(&base, &r1, &err);
  fcapRunAppend(&base, &r2, &err);

  // 1. Trailing byte of an attachment changed.
  {
    FcapRun cand; fcapRunInit(&cand); cand.meta = base.meta;
    uint8_t mut[sizeof(att)]; memcpy(mut, att, sizeof(att)); mut[sizeof(att) - 1u] ^= 1u;
    FcapOutRec m0 = r0; fcapHashBytes(mut, sizeof(mut), &m0.sha256);
    fcapRunAppend(&cand, &m0, &err); fcapRunAppend(&cand, &r1, &err); fcapRunAppend(&cand, &r2, &err);
    FcapCmpReport rep;
    FcapCmpReason cr = fcapCompareRuns(&base, &cand, NULL, 0u, &rep);
    if (cr == FCAP_CMP_HASH_MISMATCH && rep.has_first_op_id && fcapOpIdEqual(&rep.first_op_id, &r0.op_id)) {
      char oid[48];
      fcapOpIdFormat(&rep.first_op_id, oid, sizeof(oid));
      printf("[PASS] neg 1/7 trailing_byte_mutated -> %s op=%s\n", fcapCmpReasonName(cr), oid); pass++;
    } else fprintf(stderr, "[FAIL] neg 1/7 got %s\n", fcapCmpReasonName(cr));
    fcapRunFree(&cand);
  }
  // 2. One compute write dropped.
  {
    FcapRun cand; fcapRunInit(&cand); cand.meta = base.meta;
    fcapRunAppend(&cand, &r0, &err); fcapRunAppend(&cand, &r2, &err);
    FcapCmpReport rep;
    FcapCmpReason cr = fcapCompareRuns(&base, &cand, NULL, 0u, &rep);
    if (cr == FCAP_CMP_MISSING_ID && rep.has_first_op_id && fcapOpIdEqual(&rep.first_op_id, &r1.op_id)) {
      char oid[48];
      fcapOpIdFormat(&rep.first_op_id, oid, sizeof(oid));
      printf("[PASS] neg 2/7 dropped_compute_write -> %s op=%s\n", fcapCmpReasonName(cr), oid); pass++;
    } else fprintf(stderr, "[FAIL] neg 2/7 got %s\n", fcapCmpReasonName(cr));
    fcapRunFree(&cand);
  }
  // 3. Two operation IDs swapped.
  {
    FcapRun cand; fcapRunInit(&cand); cand.meta = base.meta;
    fcapRunAppend(&cand, &r1, &err); fcapRunAppend(&cand, &r0, &err); fcapRunAppend(&cand, &r2, &err);
    FcapCmpReport rep;
    FcapCmpReason cr = fcapCompareRuns(&base, &cand, NULL, 0u, &rep);
    if (cr == FCAP_CMP_REORDERED_ID && rep.has_first_op_id && fcapOpIdEqual(&rep.first_op_id, &r0.op_id)) {
      char oid[48];
      fcapOpIdFormat(&rep.first_op_id, oid, sizeof(oid));
      printf("[PASS] neg 3/7 swapped_op_ids -> %s op=%s\n", fcapCmpReasonName(cr), oid); pass++;
    } else fprintf(stderr, "[FAIL] neg 3/7 got %s\n", fcapCmpReasonName(cr));
    fcapRunFree(&cand);
  }
  // 4. One pass missing.
  {
    FcapRun cand; fcapRunInit(&cand); cand.meta = base.meta;
    fcapRunAppend(&cand, &r0, &err); fcapRunAppend(&cand, &r1, &err);
    FcapCmpReport rep;
    FcapCmpReason cr = fcapCompareRuns(&base, &cand, NULL, 0u, &rep);
    if (cr == FCAP_CMP_MISSING_ID && rep.has_first_op_id && fcapOpIdEqual(&rep.first_op_id, &r2.op_id)) {
      char oid[48];
      fcapOpIdFormat(&rep.first_op_id, oid, sizeof(oid));
      printf("[PASS] neg 4/7 missing_pass -> %s op=%s\n", fcapCmpReasonName(cr), oid); pass++;
    } else fprintf(stderr, "[FAIL] neg 4/7 got %s\n", fcapCmpReasonName(cr));
    fcapRunFree(&cand);
  }
  // 5. One extra pass.
  {
    FcapRun cand; fcapRunInit(&cand); cand.meta = base.meta;
    FcapOutRec r3 = r2; r3.op_id.submission = 3u;
    fcapRunAppend(&cand, &r0, &err); fcapRunAppend(&cand, &r1, &err);
    fcapRunAppend(&cand, &r2, &err); fcapRunAppend(&cand, &r3, &err);
    FcapCmpReport rep;
    FcapCmpReason cr = fcapCompareRuns(&base, &cand, NULL, 0u, &rep);
    if (cr == FCAP_CMP_EXTRA_ID && rep.has_first_op_id && fcapOpIdEqual(&rep.first_op_id, &r3.op_id)) {
      char oid[48];
      fcapOpIdFormat(&rep.first_op_id, oid, sizeof(oid));
      printf("[PASS] neg 5/7 extra_pass -> %s op=%s\n", fcapCmpReasonName(cr), oid); pass++;
    } else fprintf(stderr, "[FAIL] neg 5/7 got %s\n", fcapCmpReasonName(cr));
    fcapRunFree(&cand);
  }
  // 6. Truncated capture.
  {
    char tmpl[] = "/tmp/xn_replay_neg_trunc_XXXXXX";
    char *td = mkdtemp(tmpl);
    if (td) {
      FcapHeader hdr;
      fcapHeaderInitDefault(&hdr, 1u, 1024u, XN_RAW_SAMPLER_ROWS, 1u, "neg", "neg");
      FcapWriter *w = fcapWriterOpen(td, &hdr, &err);
      if (w) {
        FcapQueueTypeRec qt = {0u, EXEC_QUEUE_DIRECT};
        fcapWriteQueueType(w, &qt, &err);
        fcapWriterClose(w, NULL, &err);
        char fp[PATH_MAX]; snprintf(fp, sizeof(fp), "%s/fcap.bin", td);
        struct stat st;
        if (stat(fp, &st) == 0 && st.st_size > 20) (void)truncate(fp, st.st_size - 16);
        FcapStatus vst = fcapVerifyDir(td, NULL, NULL, &err);
        if (vst == FCAP_E_TRUNCATED) {
          printf("[PASS] neg 6/7 truncated_capture -> %s\n", fcapStatusName(vst)); pass++;
        } else fprintf(stderr, "[FAIL] neg 6/7 expected TRUNCATED got %s\n", fcapStatusName(vst));
      }
      const char *rm[] = {"fcap.bin", "pages.bin", "textures.bin", "blobs.bin", "SHA256SUMS"};
      for (size_t i = 0; i < 5u; i++) {
        char p[PATH_MAX]; snprintf(p, sizeof(p), "%s/%s", td, rm[i]); unlink(p);
      }
      rmdir(td);
    }
  }
  // 7. Device-loss log through the parser.
  {
    FcapCmpReport rep;
    FcapCmpReason cr;
    if (r26_path && r26_path[0]) {
      cr = fcapScanLogFile(r26_path, &rep);
    } else {
      const char *syn = "[LOST] EXEC FAULT [device-lost] MTLCommandBufferStatusError\n";
      cr = fcapScanLog(syn, strlen(syn), &rep);
    }
    if (cr == FCAP_CMP_LOG_ERROR) {
      printf("[PASS] neg 7/7 device_loss_log -> %s (%s)\n", fcapCmpReasonName(cr), rep.detail); pass++;
    } else fprintf(stderr, "[FAIL] neg 7/7 got %s\n", fcapCmpReasonName(cr));
  }

  fcapRunFree(&base);
  printf("xn_replay --neg: %d/%d negative controls caught\n", pass, total);
  return (pass == total) ? 0 : 1;
}


// Strict CLI parsing helpers (exit 2 on malformed args)

static int parseU32CliArg(const char *s, uint32_t min_val, uint32_t max_val, uint32_t *out) {
  if (!s || !s[0] || isspace((unsigned char)s[0]) || s[0] == '-' || s[0] == '+') return 0;
  errno = 0;
  char *end = NULL;
  unsigned long long v = strtoull(s, &end, 0);
  if (errno != 0 || !end || *end != '\0' || v < (unsigned long long)min_val || v > (unsigned long long)max_val) {
    return 0;
  }
  *out = (uint32_t)v;
  return 1;
}

static int parseDirtyCliArg(const char *s, int *out) {
  if (!s) return 0;
  if (strcmp(s, "0") == 0) { *out = 0; return 1; }
  if (strcmp(s, "1") == 0) { *out = 1; return 1; }
  return 0;
}

static int parsePixelCliArg(const char *s, uint32_t *ox, uint32_t *oy) {
  if (!s) return 0;
  const char *comma = strchr(s, ',');
  if (!comma || comma == s || !comma[1] || strchr(comma + 1, ',') != NULL) return 0;
  char xs[32];
  size_t xl = (size_t)(comma - s);
  if (xl >= sizeof(xs)) return 0;
  memcpy(xs, s, xl);
  xs[xl] = '\0';
  return parseU32CliArg(xs, 0u, UINT32_MAX, ox) && parseU32CliArg(comma + 1, 0u, UINT32_MAX, oy);
}

static int mapUncheckedKindStrict(const char *k, FcapOutKind *out) {
  if (!k || !k[0] || !out) return 0;
  if (fcapOutKindParse(k, out)) return 1;
  if (strcmp(k, "tex") == 0) { *out = FCAP_OUT_TEX_UAV; return 1; }
  if (strcmp(k, "present") == 0) { *out = FCAP_OUT_PRESENT; return 1; }
  if (strcmp(k, "buf") == 0) { *out = FCAP_OUT_BUF; return 1; }
  return 0;
}

static int pathsAliasFile(const char *a, const char *b) {
  if (!a || !b) return 0;
  if (strcmp(a, b) == 0) return 1;
  struct stat sa, sb;
  if (stat(a, &sa) == 0 && stat(b, &sb) == 0 && sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino) {
    return 1;
  }
  char ra[PATH_MAX], rb[PATH_MAX];
  if (realpath(a, ra) != NULL && realpath(b, rb) != NULL && strcmp(ra, rb) == 0) return 1;
  // Also handle when b does not yet exist: canonicalize parent dir + basename.
  const char *bsl = strrchr(b, '/');
  char bdir[PATH_MAX], bpar[PATH_MAX], bfull[PATH_MAX];
  const char *bname = bsl ? bsl + 1 : b;
  if (!bsl) snprintf(bdir, sizeof(bdir), ".");
  else if (bsl == b) snprintf(bdir, sizeof(bdir), "/");
  else {
    size_t dl = (size_t)(bsl - b);
    if (dl >= sizeof(bdir)) return 0;
    memcpy(bdir, b, dl);
    bdir[dl] = '\0';
  }
  if (realpath(a, ra) != NULL && realpath(bdir, bpar) != NULL) {
    snprintf(bfull, sizeof(bfull), "%s/%s", bpar, bname);
    if (strcmp(ra, bfull) == 0) return 1;
  }
  return 0;
}

static void usage(void) {
  fprintf(stderr,
    "usage:\n"
    "  xn_replay --check-dir <capture_dir>\n"
    "  xn_replay --compare <ref.tsv> <cand.tsv> [--unstable <file>] [--overlap]\n"
    "  xn_replay --scan-log <log_file>\n"
    "  xn_replay --neg [<device-loss.log>]\n"
    "  xn_replay --make-synthetic <out_dir>\n"
    "  xn_replay --make-synthetic-oob <out_dir>\n"
    "  xn_replay <capture_dir> <out_dir> [--cache DIR] [--validate] [--against REF]\n"
    "            [--unstable FILE] [--stop-after OPID] [--max-barriers] [--pixel X,Y]\n"
    "            [--msl FILE --pipe ID [--stage compute|geometry|pixel]]... [--metal-flags FLAGS] [--jobs N]\n"
    "            [--png] [--obs-timestamps] [--dispatch-manifest FILE]\n"
    "            [--perf [--repeats N] [--pass-prof enc|barrier|pipe] [--can-opt] [--variant-dir DIR [--variant-seq SEQ]]]\n"
    "            [--frame-name NAME] [--git-sha SHA] [--dirty 0|1] [--machine-fp FP] [--timeout SEC]\n");
}

int main(int argc, char **argv) { @autoreleasepool {
  if (argc < 2) { usage(); return 2; }

  // CPU-only submodes (zero Metal device opened, no GPU lease required).
  if (strcmp(argv[1], "--check-dir") == 0) {
    if (argc != 3) { usage(); return 2; }
    FcapHeader hdr; FcapEndRec end; FcapErr err;
    FcapStatus st = fcapVerifyDir(argv[2], &hdr, &end, &err);
    if (st != FCAP_OK) {
      fprintf(stderr, "xn_replay --check-dir FAIL [%s]: %s\n", fcapStatusName(st), err.what);
      return 1;
    }
    uint32_t nunchecked = 0u;
    uint32_t nunchecked_msaa = 0u;
    FcapUncheckedRec *unch_all = NULL;
    uint32_t cap_unch_all = 0u;
    FcapTextureRec *cd_texs = NULL;
    uint32_t ncd_texs = 0u, cap_cd_texs = 0u;
    FcapTexViewRec *cd_views = NULL;
    uint32_t ncd_views = 0u, cap_cd_views = 0u;
    FcapReader *rd = fcapReaderOpen(argv[2], &err);
    if (!rd) {
      fprintf(stderr, "xn_replay --check-dir FAIL [%s]: %s\n", fcapStatusName(err.status), err.what);
      return 1;
    }
    int cd_oom = 0;
    for (;;) {
      uint32_t rt = 0; uint8_t *pl = NULL; size_t pn = 0; int eof = 0;
      FcapStatus rst = fcapReaderNextRaw(rd, &rt, &pl, &pn, &eof, &err);
      if (rst != FCAP_OK) {
        free(pl);
        fcapReaderClose(rd);
        free(unch_all); free(cd_texs); free(cd_views);
        fprintf(stderr, "xn_replay --check-dir FAIL [%s]: %s\n", fcapStatusName(rst), err.what);
        return 1;
      }
      if (eof) { free(pl); break; }
      if (rt == FCAP_REC_TEXTURE) {
        FcapTextureRec tr;
        FcapStatus tst = fcapDecodeTexture(pl, pn, &tr, &err);
        if (tst != FCAP_OK) {
          free(pl); fcapReaderClose(rd); free(unch_all); free(cd_texs); free(cd_views);
          fprintf(stderr, "xn_replay --check-dir FAIL [%s]: %s\n", fcapStatusName(tst), err.what);
          return 1;
        }
        if (ncd_texs == cap_cd_texs) {
          if (cap_cd_texs > UINT32_MAX / 2u) { free(pl); cd_oom = 1; break; }
          uint32_t nc = cap_cd_texs ? cap_cd_texs * 2u : 64u;
          FcapTextureRec *nt = (FcapTextureRec *)realloc(cd_texs, (size_t)nc * sizeof(*nt));
          if (!nt) { free(pl); cd_oom = 1; break; }
          cd_texs = nt; cap_cd_texs = nc;
        }
        cd_texs[ncd_texs++] = tr;
      } else if (rt == FCAP_REC_TEX_VIEW) {
        FcapTexViewRec vr;
        FcapStatus vst = fcapDecodeTexView(pl, pn, &vr, &err);
        if (vst != FCAP_OK) {
          free(pl); fcapReaderClose(rd); free(unch_all); free(cd_texs); free(cd_views);
          fprintf(stderr, "xn_replay --check-dir FAIL [%s]: %s\n", fcapStatusName(vst), err.what);
          return 1;
        }
        if (ncd_views == cap_cd_views) {
          if (cap_cd_views > UINT32_MAX / 2u) { free(pl); cd_oom = 1; break; }
          uint32_t nc = cap_cd_views ? cap_cd_views * 2u : 64u;
          FcapTexViewRec *nv = (FcapTexViewRec *)realloc(cd_views, (size_t)nc * sizeof(*nv));
          if (!nv) { free(pl); cd_oom = 1; break; }
          cd_views = nv; cap_cd_views = nc;
        }
        cd_views[ncd_views++] = vr;
      } else if (rt == FCAP_REC_UNCHECKED) {
        FcapUncheckedRec ur;
        FcapStatus ust = fcapDecodeUnchecked(pl, pn, &ur, &err);
        if (ust != FCAP_OK) {
          free(pl);
          fcapReaderClose(rd);
          free(unch_all); free(cd_texs); free(cd_views);
          fprintf(stderr, "xn_replay --check-dir FAIL [%s]: %s\n", fcapStatusName(ust), err.what);
          return 1;
        }
        FcapOutKind ukind = FCAP_OUT_LABEL;
        if (!mapUncheckedKindStrict(ur.resource_kind, &ukind) ||
            !ur.resource_id[0] || !ur.sub_id[0]) {
          free(pl);
          fcapReaderClose(rd);
          free(unch_all); free(cd_texs); free(cd_views);
          fprintf(stderr, "xn_replay --check-dir FAIL [SYNTAX]: invalid unchecked record (kind='%s' res='%s' sub='%s')\n",
                  ur.resource_kind, ur.resource_id, ur.sub_id);
          return 1;
        }
        if (nunchecked == cap_unch_all) {
          if (cap_unch_all > UINT32_MAX / 2u) { free(pl); cd_oom = 1; break; }
          uint32_t nc = cap_unch_all ? cap_unch_all * 2u : 32u;
          FcapUncheckedRec *nu = (FcapUncheckedRec *)realloc(unch_all, (size_t)nc * sizeof(*nu));
          if (!nu) { free(pl); cd_oom = 1; break; }
          unch_all = nu; cap_unch_all = nc;
        }
        unch_all[nunchecked++] = ur;
      }
      free(pl);
    }
    fcapReaderClose(rd);
    if (cd_oom) {
      free(unch_all); free(cd_texs); free(cd_views);
      fprintf(stderr, "xn_replay --check-dir FAIL [NOMEM]: out of memory collecting capture manifest\n");
      return 1;
    }
    for (uint32_t ui = 0; ui < nunchecked; ui++) {
      if (fcapValidateCaptureUncheckedMsaa(&unch_all[ui], cd_texs, ncd_texs, cd_views, ncd_views)) {
        nunchecked_msaa++;
      }
    }
    uint32_t nunch_saved = (nunchecked < 32u) ? nunchecked : 32u;
    char unch_oids[32][64];
    for (uint32_t ui = 0; ui < nunch_saved; ui++) {
      if (!fcapOpIdFormat(&unch_all[ui].op_id, unch_oids[ui], sizeof(unch_oids[ui]))) {
        free(unch_all); free(cd_texs); free(cd_views);
        fprintf(stderr, "xn_replay --check-dir FAIL [SYNTAX]: failed to format unchecked op_id #%u\n", ui);
        return 1;
      }
    }
    printf("{\"status\":\"OK\",\"format_version\":%u,\"frame_number\":%llu,\"queues\":%u,"
           "\"view_rows\":%u,\"sampler_rows\":%u,\"raw_sampler_rows\":%u,"
           "\"total_records\":%llu,\"unchecked_records\":%u,\"unchecked_msaa\":%u,"
           "\"unchecked_reasons_truncated\":%s,"
           "\"pages_bytes\":%llu,\"textures_bytes\":%llu,\"blobs_bytes\":%llu,"
           "\"build_fingerprint\":",
           hdr.format_version, (unsigned long long)hdr.frame_number, hdr.queues,
           hdr.view_rows, hdr.sampler_rows, hdr.abi_raw_sampler_rows,
           (unsigned long long)end.total_records, nunchecked, nunchecked_msaa,
           (nunchecked > nunch_saved) ? "true" : "false",
           (unsigned long long)end.pages_bytes,
           (unsigned long long)end.textures_bytes, (unsigned long long)end.blobs_bytes);
    writeJsonEscaped(stdout, hdr.build_fingerprint);
    fputs(",\"machine_fingerprint\":", stdout);
    writeJsonEscaped(stdout, hdr.machine_fingerprint);
    fputs(",\"unchecked_reasons\":[", stdout);
    for (uint32_t ui = 0; ui < nunch_saved; ui++) {
      if (ui) fputc(',', stdout);
      fputs("{\"op_id\":", stdout); writeJsonEscaped(stdout, unch_oids[ui]);
      fputs(",\"kind\":", stdout); writeJsonEscaped(stdout, unch_all[ui].resource_kind);
      fputs(",\"resource\":", stdout); writeJsonEscaped(stdout, unch_all[ui].resource_id);
      fputs(",\"sub\":", stdout); writeJsonEscaped(stdout, unch_all[ui].sub_id);
      fputs(",\"reason\":", stdout); writeJsonEscaped(stdout, unch_all[ui].reason);
      fputc('}', stdout);
    }
    fputs("]}\n", stdout);
    free(unch_all); free(cd_texs); free(cd_views);
    return 0;
  }
  if (strcmp(argv[1], "--compare") == 0) {
    if (argc < 4) { usage(); return 2; }
    const char *ref_p = argv[2], *cand_p = argv[3], *unst = NULL;
    uint32_t cflags = 0;
    for (int i = 4; i < argc; i++) {
      if (strcmp(argv[i], "--unstable") == 0 && i + 1 < argc) unst = argv[++i];
      else if (strcmp(argv[i], "--overlap") == 0) cflags |= FCAP_CMP_FLAG_ALLOW_CROSS_QUEUE_REORDER;
      else { usage(); return 2; }
    }
    FcapCmpReport rep;
    FcapCmpReason cr = fcapCompareFiles(ref_p, cand_p, unst, cflags, &rep);
    char oid[64] = "-";
    if (rep.has_first_op_id) fcapOpIdFormat(&rep.first_op_id, oid, sizeof(oid));
    printf("xn_replay --compare: %s checked=%u waived=%u diffs=%u first_op=%s detail=%s\n",
           fcapCmpReasonName(cr), rep.checked_count, rep.waived_count, rep.diff_count, oid, rep.detail);
    return (cr == FCAP_CMP_PASS) ? 0 : 1;
  }
  if (strcmp(argv[1], "--scan-log") == 0) {
    if (argc != 3) { usage(); return 2; }
    FcapCmpReport rep;
    FcapCmpReason cr = fcapScanLogFile(argv[2], &rep);
    printf("xn_replay --scan-log: %s %s\n", fcapCmpReasonName(cr), rep.detail);
    return (cr == FCAP_CMP_PASS) ? 0 : 1;
  }
  if (strcmp(argv[1], "--neg") == 0) {
    if (argc > 3) { usage(); return 2; }
    const char *r26 = (argc == 3) ? argv[2] : NULL;
    return runNegSuite(r26);
  }
  if (strcmp(argv[1], "--make-synthetic") == 0) {
    if (argc != 3) { usage(); return 2; }
    return makeSyntheticCapture(argv[2], 0);
  }
  if (strcmp(argv[1], "--make-synthetic-oob") == 0) {
    if (argc != 3) { usage(); return 2; }
    return makeSyntheticCapture(argv[2], 1);
  }

  // GPU replay mode.
  if (argc < 3) { usage(); return 2; }
  const char *cap_dir = argv[1];
  const char *out_dir = argv[2];
  const char *cache_root = NULL;
  const char *against_arg = NULL;
  const char *unstable_path = NULL;
  const char *metal_flags = NULL;
  const char *variant_dir = NULL;
  const char *variant_seq = NULL;
  const char *dispatch_manifest_path = NULL;
  const char *frame_name = NULL;
  const char *git_sha = NULL;
  const char *machine_fp = NULL;
  int dirty_flag = 1; // fail-closed unless caller explicitly asserts --dirty 0
  int validate_mode = 0, val_env_ready = 0, max_barriers = 0, dump_png = 0, perf_mode = 0;
  int pass_prof_mode = EXEC_PASS_PROF_OFF, can_opt = 0, obs_timestamps = 0;
  uint32_t repeats = 20u;
  uint32_t timeout_sec = 0u;
  uint32_t compile_jobs = 2u;
  int has_stop = 0; FcapOpId stop_id; memset(&stop_id, 0, sizeof(stop_id));
  int have_pixel = 0; uint32_t pixel_x = 0, pixel_y = 0;
  MslSwapSpec swap_specs[MAX_MSL_SWAPS];
  uint32_t nswap_specs = 0u;
  const char *pend_msl = NULL;
  int pend_has_pipe = 0; uint32_t pend_pipe = 0u;
  int pend_stage = -1; // -1 = unset (defaults to compute=2)

  for (int i = 3; i < argc; i++) {
    const char *a = argv[i];
    const char *v = (i + 1 < argc) ? argv[i + 1] : NULL;
    if (strcmp(a, "--cache") == 0 && v) { cache_root = argv[++i]; }
    else if (strcmp(a, "--validate") == 0) { validate_mode = 1; }
    else if (strcmp(a, "--_val-env-ready") == 0) { val_env_ready = 1; }
    else if (strcmp(a, "--against") == 0 && v) { against_arg = argv[++i]; }
    else if (strcmp(a, "--unstable") == 0 && v) { unstable_path = argv[++i]; }
    else if (strcmp(a, "--max-barriers") == 0) { max_barriers = 1; }
    else if (strcmp(a, "--png") == 0) { dump_png = 1; }
    else if (strcmp(a, "--obs-timestamps") == 0) { obs_timestamps = 1; }
    else if (strcmp(a, "--perf") == 0) { perf_mode = 1; }
    else if (strcmp(a, "--can-opt") == 0) { can_opt = 1; }
    else if (strcmp(a, "--pass-prof") == 0 && v) {
      const char *pm = argv[++i];
      if (strcmp(pm, "enc") == 0) pass_prof_mode = EXEC_PASS_PROF_ENC;
      else if (strcmp(pm, "barrier") == 0) pass_prof_mode = EXEC_PASS_PROF_BARRIER;
      else if (strcmp(pm, "pipe") == 0) pass_prof_mode = EXEC_PASS_PROF_PIPE;
      else {
        fprintf(stderr, "xn_replay: invalid --pass-prof '%s' (expected enc|barrier|pipe)\n", pm);
        return 2;
      }
    }
    else if (strcmp(a, "--repeats") == 0 && v) {
      if (!parseU32CliArg(argv[++i], 1u, 10000u, &repeats)) {
        fprintf(stderr, "xn_replay: invalid --repeats '%s'\n", argv[i]);
        return 2;
      }
    } else if (strcmp(a, "--frame-name") == 0 && v) { frame_name = argv[++i]; }
    else if (strcmp(a, "--git-sha") == 0 && v) { git_sha = argv[++i]; }
    else if (strcmp(a, "--dirty") == 0 && v) {
      if (!parseDirtyCliArg(argv[++i], &dirty_flag)) {
        fprintf(stderr, "xn_replay: invalid --dirty '%s' (expected 0 or 1)\n", argv[i]);
        return 2;
      }
    } else if (strcmp(a, "--machine-fp") == 0 && v) { machine_fp = argv[++i]; }
    else if (strcmp(a, "--timeout") == 0 && v) {
      if (!parseU32CliArg(argv[++i], 1u, 86400u, &timeout_sec)) {
        fprintf(stderr, "xn_replay: invalid --timeout '%s'\n", argv[i]);
        return 2;
      }
    } else if (strcmp(a, "--jobs") == 0 && v) {
      if (!parseU32CliArg(argv[++i], 1u, 4u, &compile_jobs)) {
        fprintf(stderr, "xn_replay: invalid --jobs '%s' (expected 1..4)\n", argv[i]);
        return 2;
      }
    } else if (strcmp(a, "--msl") == 0 && v) {
      if (pend_msl) {
        if (!pend_has_pipe) {
          fprintf(stderr, "xn_replay: --msl '%s' requires a matching --pipe <cap_handle>\n", pend_msl);
          return 2;
        }
        if (nswap_specs >= MAX_MSL_SWAPS) {
          fprintf(stderr, "xn_replay: too many --msl overrides (max %u)\n", (unsigned)MAX_MSL_SWAPS);
          return 2;
        }
        swap_specs[nswap_specs++] = (MslSwapSpec){pend_msl, pend_pipe, pend_stage >= 0 ? pend_stage : 2};
        pend_msl = NULL; pend_has_pipe = 0; pend_pipe = 0u; pend_stage = -1;
      }
      pend_msl = argv[++i];
    } else if (strcmp(a, "--metal-flags") == 0 && v) {
      if (metal_flags) {
        fprintf(stderr, "xn_replay: duplicate --metal-flags\n");
        return 2;
      }
      metal_flags = argv[++i];
    } else if (strcmp(a, "--pipe") == 0 && v) {
      uint32_t parsed_pipe = 0u;
      if (!parseU32CliArg(argv[++i], 1u, UINT32_MAX, &parsed_pipe)) {
        fprintf(stderr, "xn_replay: invalid --pipe '%s'\n", argv[i]);
        return 2;
      }
      if (pend_has_pipe) {
        if (!pend_msl) {
          fprintf(stderr, "xn_replay: --pipe %u requires a matching --msl <path>\n", pend_pipe);
          return 2;
        }
        if (nswap_specs >= MAX_MSL_SWAPS) {
          fprintf(stderr, "xn_replay: too many --msl overrides (max %u)\n", (unsigned)MAX_MSL_SWAPS);
          return 2;
        }
        swap_specs[nswap_specs++] = (MslSwapSpec){pend_msl, pend_pipe, pend_stage >= 0 ? pend_stage : 2};
        pend_msl = NULL; pend_has_pipe = 0; pend_pipe = 0u; pend_stage = -1;
      }
      pend_pipe = parsed_pipe;
      pend_has_pipe = 1;
    } else if (strcmp(a, "--stage") == 0 && v) {
      const char *sv = argv[++i];
      int parsed_stage = -1;
      if (strcmp(sv, "geometry") == 0) parsed_stage = 0;
      else if (strcmp(sv, "pixel") == 0) parsed_stage = 1;
      else if (strcmp(sv, "compute") == 0) parsed_stage = 2;
      else { fprintf(stderr, "xn_replay: invalid --stage '%s'\n", sv); return 2; }
      if (pend_stage >= 0) {
        fprintf(stderr, "xn_replay: duplicate --stage for the same --msl override\n");
        return 2;
      }
      pend_stage = parsed_stage;
    } else if (strcmp(a, "--stop-after") == 0 && v) {
      if (!fcapOpIdParse(argv[++i], &stop_id)) {
        fprintf(stderr, "xn_replay: invalid --stop-after op_id '%s'\n", argv[i]);
        return 2;
      }
      has_stop = 1;
    } else if (strcmp(a, "--pixel") == 0 && v) {
      if (!parsePixelCliArg(argv[++i], &pixel_x, &pixel_y)) {
        fprintf(stderr, "xn_replay: invalid --pixel '%s' (expected X,Y)\n", argv[i]);
        return 2;
      }
      have_pixel = 1;
    } else if (strcmp(a, "--variant-dir") == 0 && v) {
      variant_dir = argv[++i];
    } else if (strcmp(a, "--variant-seq") == 0 && v) {
      variant_seq = argv[++i];
    } else if (strcmp(a, "--dispatch-manifest") == 0 && v) {
      dispatch_manifest_path = argv[++i];
    } else {
      fprintf(stderr, "xn_replay: unknown or incomplete argument '%s'\n", a);
      usage();
      return 2;
    }
  }

  if (pend_msl || pend_has_pipe || pend_stage >= 0) {
    if (!pend_msl || !pend_has_pipe) {
      fprintf(stderr, "xn_replay: --msl and --pipe must be provided together (and --stage requires both)\n");
      return 2;
    }
    if (nswap_specs >= MAX_MSL_SWAPS) {
      fprintf(stderr, "xn_replay: too many --msl overrides (max %u)\n", (unsigned)MAX_MSL_SWAPS);
      return 2;
    }
    swap_specs[nswap_specs++] = (MslSwapSpec){pend_msl, pend_pipe, pend_stage >= 0 ? pend_stage : 2};
  }
  if (metal_flags && nswap_specs == 0u) {
    fprintf(stderr, "xn_replay: --metal-flags requires --msl and --pipe\n");
    return 2;
  }
  for (uint32_t si = 0; si < nswap_specs; si++) {
    for (uint32_t sj = si + 1u; sj < nswap_specs; sj++) {
      if (swap_specs[si].pipe_handle == swap_specs[sj].pipe_handle &&
          swap_specs[si].stage == swap_specs[sj].stage) {
        fprintf(stderr, "xn_replay: duplicate --msl override for pipe %u stage %d\n",
                swap_specs[si].pipe_handle, swap_specs[si].stage);
        return 2;
      }
    }
  }

  if (perf_mode && has_stop) {
    fprintf(stderr, "xn_replay: --perf cannot be combined with --stop-after (use diagnosis mode)\n");
    return 2;
  }
  if ((pass_prof_mode != EXEC_PASS_PROF_OFF || can_opt) && !perf_mode) {
    fprintf(stderr, "xn_replay: --pass-prof and --can-opt require --perf\n");
    return 2;
  }
  if (variant_seq && !variant_dir) {
    fprintf(stderr, "xn_replay: --variant-seq requires --variant-dir\n");
    return 2;
  }
  if (variant_seq) {
    if (!variant_seq[0]) {
      fprintf(stderr, "xn_replay: --variant-seq must be non-empty\n");
      return 2;
    }
    for (const char *p = variant_seq; *p; p++) {
      if (parseVariantArmChar(*p) < 0) {
        fprintf(stderr, "xn_replay: invalid --variant-seq char '%c' (expected 0-9, a-f)\n", *p);
        return 2;
      }
    }
  }
  if (dispatch_manifest_path && perf_mode) {
    fprintf(stderr, "xn_replay: --dispatch-manifest requires diagnosis mode (cannot combine with --perf)\n");
    return 2;
  }
  if (obs_timestamps && pass_prof_mode != EXEC_PASS_PROF_OFF) {
    fprintf(stderr, "xn_replay: --obs-timestamps cannot be combined with --pass-prof\n");
    return 2;
  }
  if (obs_timestamps) {
    const char *env_pp = getenv("XNATIVE_PASS_PROF");
    if (env_pp && env_pp[0] && strcmp(env_pp, "0") != 0 && strcmp(env_pp, "off") != 0) {
      fprintf(stderr, "xn_replay: --obs-timestamps cannot be combined with XNATIVE_PASS_PROF=%s\n", env_pp);
      return 2;
    }
  }

  // 1. Resolve and validate the cache path and out_dir isolation before creating out_dir or touching Metal.
  char archive_dir[PATH_MAX];
  char why[320] = {0};
  if (!resolveCacheArchiveDir(cache_root, out_dir, validate_mode, nswap_specs > 0u, archive_dir, why)) {
    fprintf(stderr, "xn_replay FAIL [cache-isolation]: %s\n", why);
    return 1;
  }

  // 1b. If caller passed --_val-env-ready under --validate, always verify all required Metal
  // validation env vars are actually active (blocks --_val-env-ready bypass).
  if (validate_mode && val_env_ready) {
    if (!verifyValidateEnvsActive(why)) {
      fprintf(stderr, "xn_replay FAIL [validate-env]: %s\n", why);
      return 1;
    }
  }

  // 1c. Standalone GPU admission guard: fail closed unless XN_GPU_LEASE_HELD=1 and lock file held.
  if (!checkGpuLeaseHeld(why)) {
    fprintf(stderr, "xn_replay FAIL [gpu-lease]: %s\n", why);
    return 1;
  }

  // 2. Load & verify v2 capture before creating out_dir or opening Metal (fail closed on format-1/ABI/corrupt).
  LoadedCapture cap;
  FcapErr ferr;
  FcapStatus fst = loadCapture(cap_dir, &cap, &ferr);
  if (fst != FCAP_OK) {
    fprintf(stderr, "xn_replay FAIL [capture %s]: %s\n", fcapStatusName(fst), ferr.what);
    return 1;
  }

  // 2b. Under --validate, activate Apple's Metal API + Shader Validation runtime layers before
  // dyld/Metal device init. MTL_SHADER_VALIDATION_DEFAULT_STATE=none ensures only pipelines
  // explicitly compiled with cache.m's MTLShaderValidationEnabled are instrumented.
  if (validate_mode && !val_env_ready) {
    loadedCaptureFree(&cap);
    for (size_t i = 0; i < sizeof(kValidateEnvs) / sizeof(kValidateEnvs[0]); i++) {
      if (setenv(kValidateEnvs[i].key, kValidateEnvs[i].val, 1) != 0) {
        fprintf(stderr, "xn_replay FAIL [validate-reexec]: setenv(%s) failed: %s\n",
                kValidateEnvs[i].key, strerror(errno));
        return 1;
      }
    }
    char exe_buf[PATH_MAX];
    uint32_t exe_sz = (uint32_t)sizeof(exe_buf);
    const char *exec_path = (_NSGetExecutablePath(exe_buf, &exe_sz) == 0) ? exe_buf : argv[0];
    char **nargv = (char **)calloc((size_t)argc + 2u, sizeof(char *));
    if (!nargv) {
      fprintf(stderr, "xn_replay FAIL [validate-reexec]: oom\n");
      return 1;
    }
    for (int i = 0; i < argc; i++) nargv[i] = argv[i];
    nargv[argc] = (char *)"--_val-env-ready";
    nargv[argc + 1] = NULL;
    execv(exec_path, nargv);
    fprintf(stderr, "xn_replay FAIL [validate-reexec]: execv(%s) failed: %s\n", exec_path, strerror(errno));
    free(nargv);
    return 1;
  }

  // 3. Optional --msl compilation before starting ValStderrWatcher or creating out_dir/Metal device.
  // Deduplicate identical (MSL bytes, flags) inputs, cache compiled metallibs under
  // <cache_root>/replay_metallib (when non-validate --cache is set), and compile in parallel up to compile_jobs.
  NSMutableArray<NSData *> *sw_lib_owners = [NSMutableArray array];
  MslSwap swaps[MAX_MSL_SWAPS];
  memset(swaps, 0, sizeof(swaps));
  uint32_t nswaps = 0u;
  if (nswap_specs > 0u) {
    char ml_cache_dir[PATH_MAX] = {0};
    if (!validate_mode && cache_root && cache_root[0]) {
      size_t n = strlen(cache_root);
      while (n > 1u && cache_root[n - 1u] == '/') n--;
      int mwr = snprintf(ml_cache_dir, sizeof(ml_cache_dir), "%.*s/replay_metallib", (int)n, cache_root);
      if (mwr <= 0 || (size_t)mwr >= sizeof(ml_cache_dir)) ml_cache_dir[0] = '\0';
    }
    NSString *fl = metal_flags ? @(metal_flags) : @"-O1 -fno-fast-math -ffp-contract=off";
    NSMutableArray<NSData *> *u_srcs = [NSMutableArray array];
    NSMutableArray<NSString *> *u_flags = [NSMutableArray array];
    NSMutableArray<NSString *> *u_tags = [NSMutableArray array];
    NSMutableArray<NSString *> *u_paths = [NSMutableArray array];
    NSMutableDictionary<NSData *, NSNumber *> *dedup = [NSMutableDictionary dictionary];
    uint32_t spec_to_uniq[MAX_MSL_SWAPS];
    uint32_t spec_wave_split[MAX_MSL_SWAPS];
    memset(spec_wave_split, 0, sizeof(spec_wave_split));
    for (uint32_t si = 0; si < nswap_specs; si++) {
      const MslSwapSpec *sp = &swap_specs[si];
      NSData *src = [NSData dataWithContentsOfFile:@(sp->msl_path)];
      if (!src || src.length == 0) {
        fprintf(stderr, "xn_replay FAIL: cannot read --msl %s\n", sp->msl_path);
        loadedCaptureFree(&cap);
        return 1;
      }
      if (sp->stage == 2) {
        const char *tag = "/* XN_WAVE_SPLIT=";
        const char *hit_ws = (const char *)memmem(src.bytes, src.length, tag, 17);
        if (hit_ws) {
          const char *pws = hit_ws + 17;
          const char *end_ws = (const char *)src.bytes + src.length;
          uint32_t vws = 0u;
          while (pws < end_ws && *pws >= '0' && *pws <= '9') { vws = vws * 10u + (uint32_t)(*pws - '0'); pws++; }
          if (vws > 1u && vws <= 16u) spec_wave_split[si] = vws;
        }
      }
      NSString *eff_fl = fl;
      if (metal_flags && strcmp(metal_flags, "prod") == 0) {
        int giant = (src.length >= 8u * 1024u * 1024u);
        int big = (src.length >= 1024u * 1024u);
        eff_fl = giant ? @"-Oz -fmetal-math-mode=relaxed"
                       : big ? @"-Os -fmetal-math-mode=relaxed"
                             : @"-O2 -fmetal-math-mode=relaxed";
      }
      CC_SHA256_CTX dh;
      CC_SHA256_Init(&dh);
      NSData *fd = [eff_fl dataUsingEncoding:NSUTF8StringEncoding];
      if (fd.length > 0) CC_SHA256_Update(&dh, fd.bytes, (CC_LONG)fd.length);
      uint8_t sep = 0;
      CC_SHA256_Update(&dh, &sep, 1);
      CC_SHA256_Update(&dh, src.bytes, (CC_LONG)src.length);
      uint8_t dig[32];
      CC_SHA256_Final(dig, &dh);
      NSData *dk = [NSData dataWithBytes:dig length:32];
      NSNumber *prev = dedup[dk];
      if (prev) {
        spec_to_uniq[si] = prev.unsignedIntValue;
      } else {
        uint32_t uid = (uint32_t)u_srcs.count;
        dedup[dk] = @(uid);
        spec_to_uniq[si] = uid;
        [u_srcs addObject:src];
        [u_flags addObject:eff_fl];
        [u_tags addObject:[NSString stringWithFormat:@"swap_%u_%u_%d", si, sp->pipe_handle, sp->stage]];
        [u_paths addObject:@(sp->msl_path)];
      }
    }
    uint32_t nuniq = (uint32_t)u_srcs.count;
    NSMutableArray *u_libs = [NSMutableArray arrayWithCapacity:nuniq];
    for (uint32_t ui = 0; ui < nuniq; ui++) [u_libs addObject:[NSNull null]];
    char u_whys[MAX_MSL_SWAPS][320];
    memset(u_whys, 0, sizeof(u_whys));
    int u_hits[MAX_MSL_SWAPS];
    memset(u_hits, 0, sizeof(u_hits));
    uint32_t njobs = compile_jobs < 1u ? 1u : (compile_jobs > 4u ? 4u : compile_jobs);
    if (njobs > nuniq) njobs = nuniq;
    dispatch_semaphore_t sem = dispatch_semaphore_create((long)njobs);
    dispatch_group_t grp = dispatch_group_create();
    dispatch_queue_t q = dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
    const char *cdir_arg = ml_cache_dir[0] ? ml_cache_dir : NULL;
    char (*whys_p)[320] = u_whys;
    int *hits_p = u_hits;
    for (uint32_t ui = 0; ui < nuniq; ui++) {
      dispatch_semaphore_wait(sem, DISPATCH_TIME_FOREVER);
      dispatch_group_async(grp, q, ^{
        @autoreleasepool {
          int dhit = 0;
          NSData *lib = compileMslTextCached(u_srcs[ui], u_flags[ui], u_tags[ui].UTF8String,
                                             cdir_arg, &dhit, whys_p[ui]);
          hits_p[ui] = dhit;
          if (lib) {
            @synchronized(u_libs) {
              u_libs[ui] = lib;
            }
          }
        }
        dispatch_semaphore_signal(sem);
      });
    }
    dispatch_group_wait(grp, DISPATCH_TIME_FOREVER);
    uint32_t disk_hits = 0u;
    for (uint32_t ui = 0; ui < nuniq; ui++) {
      if (u_libs[ui] == [NSNull null]) {
        fprintf(stderr, "xn_replay FAIL [--msl compile %s]: %s\n", u_paths[ui].UTF8String, u_whys[ui]);
        loadedCaptureFree(&cap);
        return 1;
      }
      if (u_hits[ui]) disk_hits++;
      [sw_lib_owners addObject:(NSData *)u_libs[ui]];
    }
    fprintf(stderr, "xn_replay: --msl compiled %u swaps (%u unique: %u disk_hits, %u compiled, jobs=%u)\n",
            nswap_specs, nuniq, disk_hits, nuniq - disk_hits, njobs);
    for (uint32_t si = 0; si < nswap_specs; si++) {
      const MslSwapSpec *sp = &swap_specs[si];
      NSData *lib = (NSData *)u_libs[spec_to_uniq[si]];
      swaps[nswaps].active = 1;
      swaps[nswaps].matched = 0;
      swaps[nswaps].pipe_handle = sp->pipe_handle;
      swaps[nswaps].stage = sp->stage;
      swaps[nswaps].wave_split = spec_wave_split[si];
      swaps[nswaps].lib_bytes = lib.bytes;
      swaps[nswaps].lib_len = lib.length;
      if (sp->msl_path) {
        char bpath[PATH_MAX];
        size_t mlen = strlen(sp->msl_path);
        ExecBindSlot *bs = NULL;
        uint32_t bns = 0u;
        uint64_t bh = 0ull;
        if (mlen > 6u && strcmp(sp->msl_path + mlen - 6u, ".metal") == 0) {
          snprintf(bpath, sizeof(bpath), "%.*s.bplan", (int)(mlen - 6u), sp->msl_path);
          (void)loadBplanSidecar(bpath, &bs, &bns, &bh);
        }
        if (!bs) {
          snprintf(bpath, sizeof(bpath), "%s.bplan", sp->msl_path);
          (void)loadBplanSidecar(bpath, &bs, &bns, &bh);
        }
        swaps[nswaps].bind_slots = bs;
        swaps[nswaps].nbind_slots = bns;
        swaps[nswaps].bind_plan_hash = bh;
      }
      nswaps++;
    }
  }

  // 3b. Load --unstable and --against baseline before creating/writing anything in out_dir
  // (and fail closed if --against aliases <out_dir>/hashes.tsv).
  FcapUnstableList ul;
  fcapUnstableInit(&ul);
  if (unstable_path) {
    FcapErr uerr;
    if (fcapUnstableReadFile(unstable_path, &ul, &uerr) != FCAP_OK) {
      fprintf(stderr, "xn_replay FAIL [unstable]: %s\n", uerr.what);
      fcapUnstableFree(&ul);
      loadedCaptureFree(&cap);
      return 1;
    }
  }

  char tsv_path[PATH_MAX];
  snprintf(tsv_path, sizeof(tsv_path), "%s/hashes.tsv", out_dir);
  FcapRun ref_run;
  fcapRunInit(&ref_run);
  int have_ref_run = 0;
  if (against_arg) {
    char ref_tsv[PATH_MAX];
    struct stat st;
    if (stat(against_arg, &st) == 0 && S_ISDIR(st.st_mode)) {
      snprintf(ref_tsv, sizeof(ref_tsv), "%s/hashes.tsv", against_arg);
    } else {
      snprintf(ref_tsv, sizeof(ref_tsv), "%s", against_arg);
    }
    if (pathsAliasFile(ref_tsv, tsv_path)) {
      fprintf(stderr, "xn_replay FAIL [compare]: --against baseline '%s' aliases output '%s'\n",
              ref_tsv, tsv_path);
      fcapUnstableFree(&ul);
      loadedCaptureFree(&cap);
      return 1;
    }
    FcapErr rerr;
    if (fcapRunReadTsv(ref_tsv, &ref_run, &rerr) != FCAP_OK) {
      fprintf(stderr, "xn_replay FAIL [compare]: cannot read baseline '%s': %s\n", ref_tsv, rerr.what);
      fcapRunFree(&ref_run);
      fcapUnstableFree(&ul);
      loadedCaptureFree(&cap);
      return 1;
    }
    have_ref_run = 1;
  }

  if (!ensureDir(out_dir)) {
    fprintf(stderr, "xn_replay: cannot create output directory %s\n", out_dir);
    fcapRunFree(&ref_run);
    fcapUnstableFree(&ul);
    loadedCaptureFree(&cap);
    return 1;
  }
  // Remove any stale replay_plan.json / pass_prof.json in a reused output dir before running.
  {
    const char *stale_names[2] = { "replay_plan.json", (pass_prof_mode != EXEC_PASS_PROF_OFF) ? "pass_prof.json" : NULL };
    for (int si = 0; si < 2; si++) {
      if (!stale_names[si]) continue;
      char stale_p[PATH_MAX];
      snprintf(stale_p, sizeof(stale_p), "%s/%s", out_dir, stale_names[si]);
      struct stat pst;
      if (lstat(stale_p, &pst) == 0) {
        if (!S_ISREG(pst.st_mode)) {
          fprintf(stderr, "xn_replay FAIL [out_dir]: refusing non-regular existing %s\n", stale_p);
          fcapRunFree(&ref_run);
          fcapUnstableFree(&ul);
          loadedCaptureFree(&cap);
          return 1;
        }
        if (unlink(stale_p) != 0 && errno != ENOENT) {
          fprintf(stderr, "xn_replay FAIL [out_dir]: cannot unlink stale %s: %s\n", stale_p, strerror(errno));
          fcapRunFree(&ref_run);
          fcapUnstableFree(&ul);
          loadedCaptureFree(&cap);
          return 1;
        }
      }
    }
  }

  signal(SIGALRM, watchdogHandler);
  alarm(timeout_sec ? timeout_sec : (perf_mode ? 900u : 300u));

  // 4. Start validation stderr watcher (kept active through execDestroy), then open Metal 4 device.
  ValStderrWatcher val_watch;
  memset(&val_watch, 0, sizeof(val_watch));
  if (validate_mode) {
    if (!startValStderrWatcher(&val_watch)) {
      fprintf(stderr, "xn_replay FAIL [validate-stderr]: failed starting stderr watcher\n");
      fcapRunFree(&ref_run);
      fcapUnstableFree(&ul);
      loadedCaptureFree(&cap);
      alarm(0);
      return 1;
    }
  }

  // Re-verify GPU lease right before opening Metal device (defense in depth).
  if (!checkGpuLeaseHeld(why)) {
    stopValStderrWatcher(&val_watch);
    fprintf(stderr, "xn_replay FAIL [gpu-lease]: %s\n", why);
    fcapRunFree(&ref_run);
    fcapUnstableFree(&ul);
    loadedCaptureFree(&cap);
    alarm(0);
    return 1;
  }

  id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
  if (!dev || ![dev supportsFamily:MTLGPUFamilyMetal4]) {
    stopValStderrWatcher(&val_watch);
    fprintf(stderr, "xn_replay FAIL: Metal 4 device required\n");
    fcapRunFree(&ref_run);
    fcapUnstableFree(&ul);
    loadedCaptureFree(&cap);
    alarm(0);
    return 1;
  }
  char default_fp[96];
  if (!machine_fp || !machine_fp[0]) {
    NSOperatingSystemVersion ov = [[NSProcessInfo processInfo] operatingSystemVersion];
    snprintf(default_fp, sizeof(default_fp), "macOS-%ld.%ld.%ld|%s",
             (long)ov.majorVersion, (long)ov.minorVersion, (long)ov.patchVersion,
             dev.name.UTF8String ? dev.name.UTF8String : "gpu");
    machine_fp = default_fp;
  }
  if (!frame_name || !frame_name[0]) {
    const char *sl = strrchr(cap_dir, '/');
    frame_name = (sl && sl[1]) ? (sl + 1) : cap_dir;
  }

  ReplayCtx r = {0};
  r.cap = &cap;
  r.dev = dev;
  r.readback_q = [dev newCommandQueue];
  r.out_dir = out_dir;
  r.dump_png = dump_png;
  r.have_pixel = have_pixel;
  r.pixel_x = pixel_x;
  r.pixel_y = pixel_y;
  r.variant_dir = variant_dir;
  r.variant_seq = variant_seq;
  pthread_mutex_init(&r.present_mu, NULL);
  pthread_cond_init(&r.present_cv, NULL);
  r.present_sync_init = 1;
  fcapRunInit(&r.run);
  snprintf(r.run.meta.fingerprint, sizeof(r.run.meta.fingerprint), "%s", machine_fp);

  PerfReport perf_rep;
  memset(&perf_rep, 0, sizeof(perf_rep));

  ReplayObsTsCtx obs_ctx;
  memset(&obs_ctx, 0, sizeof(obs_ctx));
  pthread_mutex_init(&obs_ctx.hash_mu, NULL);
  XnObserverId obs_id = 0u;
  uint64_t plan_hash = 0ull, plan_tickets = 0ull;

  int rc = 1;
  if (!mmapReadOnly(cap_dir, "pages.bin", &r.pages_file, why) ||
      !mmapReadOnly(cap_dir, "textures.bin", &r.textures_file, why) ||
      !mmapReadOnly(cap_dir, "blobs.bin", &r.blobs_file, why)) {
    fprintf(stderr, "xn_replay FAIL [aux-mmap]: %s\n", why);
    goto cleanup;
  }

  MemErr me = MEM_OK;
  r.mem = memCreate((__bridge void *)dev, &me);
  if (!r.mem) {
    fprintf(stderr, "xn_replay FAIL [memCreate]: %s\n", memText(me));
    goto cleanup;
  }
  ExecConfig ec;
  memset(&ec, 0, sizeof(ec));
  ec.flags        = EXEC_CHECK_FATAL
                  | (perf_mode ? EXEC_TIMES : 0u)
                  | (validate_mode ? EXEC_FLAG_SHADER_VALIDATION : 0u);
  ec.queues       = cap.hdr.queues;
  ec.view_rows    = cap.hdr.view_rows;
  ec.sampler_rows = cap.hdr.sampler_rows;
  ec.ended        = onExecEnded;
  ec.fault        = onExecFault;
  ec.archive      = archive_dir;

  ExecErr ee = EXEC_OK;
  r.exec = execCreate((__bridge void *)dev, r.mem, &ec, &ee);
  if (!r.exec) {
    fprintf(stderr, "xn_replay FAIL [execCreate]: err=%d (archive=%s)\n", (int)ee, archive_dir);
    goto cleanup;
  }
  execSetPresentSink(r.exec, replayPresentSink, NULL, &r);
  execKernels(r.exec, texKernelSource());
  for (uint32_t i = 0; i < cap.nqtypes; i++) {
    execSetQueueType(r.exec, cap.qtypes[i].queue, (ExecQueueType)cap.qtypes[i].queue_type);
  }
  if (max_barriers) execSetMaxBarriers(r.exec, 1);

  if (obs_timestamps) {
    XnObserverHub *hub = execObserverHub(r.exec);
    if (!hub) {
      fprintf(stderr, "xn_replay FAIL [obs-timestamps]: execObserverHub returned NULL\n");
      goto cleanup;
    }
    XnObserver od;
    memset(&od, 0, sizeof(od));
    od.struct_size = sizeof(od);
    od.abi_version = XN_OBSERVER_ABI_VERSION;
    od.caps = XN_OBS_CAP_TIMESTAMPS;
    od.name = "xn_replay_obs_ts";
    od.ctx = &obs_ctx;
    od.ticket_begin = replayObsTicketBegin;
    od.pass_begin = replayObsPassBegin;
    od.pass_end = replayObsPassEnd;
    od.ticket_end = replayObsTicketEnd;
    od.ticket_completed = replayObsTicketCompleted;
    int oerr = 0;
    obs_id = xnObserverHubAdd(hub, &od, &oerr);
    if (!obs_id) {
      fprintf(stderr, "xn_replay FAIL [obs-timestamps]: xnObserverHubAdd failed (err=%d)\n", oerr);
      goto cleanup;
    }
  }

  if (have_pixel) {
    snprintf(r.pixel_final_path, sizeof(r.pixel_final_path), "%s/pixel_trace.tsv", out_dir);
    r.pixel_fp = openAtomicTempFile(r.pixel_final_path, r.pixel_tmp_path, why);
    if (!r.pixel_fp) {
      fprintf(stderr, "xn_replay FAIL [pixel_trace]: %s\n", why);
      goto cleanup;
    }
    if (fprintf(r.pixel_fp, "op_id\ttag\tformat\tdims\tx,y\tr\tg\tb\ta\n") < 0) {
      fprintf(stderr, "xn_replay FAIL [pixel_trace]: write header failed\n");
      goto cleanup;
    }
  }

  if (dispatch_manifest_path) {
    r.dispatch_manifest_fp = fopen(dispatch_manifest_path, "wb");
    if (!r.dispatch_manifest_fp) {
      fprintf(stderr, "xn_replay FAIL [dispatch-manifest]: cannot open '%s': %s\n",
              dispatch_manifest_path, strerror(errno));
      goto cleanup;
    }
    fprintf(r.dispatch_manifest_fp,
            "op_id\tcap_pipe\tkey32\tflags\tindirect\targs_max\tgx\tgy\tgz\tgroups\twgx\twgy\twgz\targs_va\tview_heap\tsampler_heap\tnviews\tnsamplers\tnuser\tuser_hex\tlib_sha16\trdna_sha16\tname\n");
  }

  if (!setupPages(&r, why) || !setupObjects(&r, swaps, nswaps, compile_jobs, why)) {
    fprintf(stderr, "xn_replay FAIL [%s]: %s\n", g_phase, why);
    goto cleanup;
  }

  // 5. Execute replay (Diagnosis vs Overlapped --perf).
  int run_ok = perf_mode
             ? runPerfMode(&r, repeats, pass_prof_mode, can_opt, &perf_rep, why)
             : runDiagnosis(&r, has_stop, &stop_id, why);

  // 6. Snapshot executor counters/tripwires, tear down Metal/Exec cleanly, then stop ValStderrWatcher
  // (joined after execDestroy, without any sleep).
  ExecCounts cnt;
  ExecFaultCounts efc;
  memset(&efc, 0, sizeof(efc));
  ExecTripwires tw;
  int exec_dead = 0;
  if (r.exec) {
    if (obs_id) {
      (void)xnObserverHubRemove(execObserverHub(r.exec), obs_id);
      obs_id = 0u;
    }
    plan_hash = execPlanDigest(r.exec, &plan_tickets);
    cnt = execCount(r.exec);
    efc = execFaultCounts(r.exec);
    memset(&tw, 0, sizeof(tw));
    execTripwires(r.exec, &tw);
    exec_dead = execIsDead(r.exec);
    execSetPresentSink(r.exec, NULL, NULL, NULL);
    releasePendingPresentTex(&r);
    int pages_clean_now = teardownPages(&r);
    execCacheFlush(r.exec);
    execDestroy(r.exec);
    r.exec = NULL;
    freeAllFences();
    if (r.mem && pages_clean_now) { memDestroy(r.mem); r.mem = NULL; }
  } else {
    cnt = r.saved_cnt;
    efc = r.saved_faults;
    tw = r.saved_tw;
    exec_dead = r.saved_exec_dead;
  }
  stopValStderrWatcher(&val_watch);

  // 6b. Append capture-level FCAP_REC_UNCHECKED records into r.run fail-closed:
  // never silently normalize unknown kinds to tex_uav or empty sub_id to "init", and verify
  // that any record claiming msaa_initial_contents_unsupported references a real non-lazy
  // MSAA texture (samples > 1) present in the capture.
  for (uint32_t ui = 0; ui < cap.nunchecked; ui++) {
    const FcapUncheckedRec *u = &cap.unchecked[ui];
    FcapOutKind ukind = FCAP_OUT_LABEL;
    int kind_ok = mapUncheckedKindStrict(u->resource_kind, &ukind);
    int sub_ok  = (u->sub_id[0] != '\0');
    int res_ok  = (u->resource_id[0] != '\0');
    const char *label = u->reason[0] ? u->reason : "capture_unchecked";
    if (!kind_ok || !sub_ok || !res_ok) {
      r.run.meta.unsupported_records++;
      ukind = FCAP_OUT_LABEL;
      label = "invalid_capture_unchecked_record";
    } else if (strcmp(label, "msaa_initial_contents_unsupported") == 0 &&
               !fcapValidateCaptureUncheckedMsaa(u, cap.texs, cap.ntexs, cap.views, cap.nviews)) {
      r.run.meta.unsupported_records++;
      ukind = FCAP_OUT_LABEL;
      label = "forged_msaa_unchecked";
    }
    char sub[64];
    snprintf(sub, sizeof(sub), "cap_unchecked:%s", sub_ok ? u->sub_id : "<empty>");
    appendOut(&r, &u->op_id, ukind,
              res_ok ? u->resource_id : "cap:unknown",
              sub, FCAP_OUT_UNCHECKED, 0u, NULL, label);
  }

  uint32_t faults = atomic_load_explicit(&g_faults, memory_order_acquire);
  if (efc.total > faults) faults = (uint32_t)(efc.total > UINT32_MAX ? UINT32_MAX : efc.total);
  if (efc.total > 0u) {
    fprintf(stderr,
            "[REPLAY_FAULTS] total=%llu device_lost=%llu dead_handle=%llu refused_stream=%llu "
            "ticket_order=%llu missing_signal=%llu pso_failed=%llu stream_touched=%llu "
            "records_over_limit=%llu gpu_store_unmapped=%llu descriptor=%llu "
            "dead_conv_job=%llu other=%llu dep_invalidated=%llu\n",
            (unsigned long long)efc.total, (unsigned long long)efc.device_lost,
            (unsigned long long)efc.dead_handle, (unsigned long long)efc.refused_stream,
            (unsigned long long)efc.ticket_order, (unsigned long long)efc.missing_signal,
            (unsigned long long)efc.pso_failed, (unsigned long long)efc.stream_touched,
            (unsigned long long)efc.records_over_limit, (unsigned long long)efc.gpu_store_unmapped,
            (unsigned long long)efc.descriptor, (unsigned long long)efc.dead_conv_job,
            (unsigned long long)efc.other, (unsigned long long)efc.dep_invalidated);
  }
  uint32_t failed_tk = atomic_load_explicit(&g_failed_tickets, memory_order_acquire);
  uint32_t val_faults = atomic_load_explicit(&g_val_stderr_faults, memory_order_acquire);
  if (val_faults > 0u && !g_first_fault[0]) {
    snprintf(g_first_fault, sizeof(g_first_fault), "shader-validation: %s", g_first_val_fault);
  }
  if (faults > 0u || failed_tk > 0u || val_faults > 0u || exec_dead) {
    uint32_t err_n = faults + failed_tk + val_faults;
    r.run.meta.device_error += (err_n ? err_n : 1u);
  }
  if (cnt.descriptor_faults > 0u) r.run.meta.descriptor_faults += (uint32_t)cnt.descriptor_faults;
  uint32_t tw_sum = tw.view_gen_mismatch + tw.dummy_tex_sampled + tw.view_foreign_desc + tw.uav_write_dropped;
  if (tw_sum > 0u) r.run.meta.descriptor_faults += tw_sum;

  // 6c. Fail-closed verification of the live timestamps observer: pairing, timestamps and plan digest.
  int obs_ok = 1;
  char obs_fail_detail[320] = {0};
  if (obs_timestamps && run_ok) {
    uint64_t o_tb = atomic_load_explicit(&obs_ctx.ticket_begin, memory_order_acquire);
    uint64_t o_te = atomic_load_explicit(&obs_ctx.ticket_end, memory_order_acquire);
    uint64_t o_tc = atomic_load_explicit(&obs_ctx.ticket_completed, memory_order_acquire);
    uint64_t o_ab = atomic_load_explicit(&obs_ctx.ticket_aborted, memory_order_acquire);
    uint64_t o_pb = atomic_load_explicit(&obs_ctx.pass_begin, memory_order_acquire);
    uint64_t o_pe = atomic_load_explicit(&obs_ctx.pass_end, memory_order_acquire);
    uint64_t o_pt = atomic_load_explicit(&obs_ctx.pass_times_total, memory_order_acquire);
    uint64_t o_pv = atomic_load_explicit(&obs_ctx.pass_times_valid, memory_order_acquire);
    uint64_t o_pd = atomic_load_explicit(&obs_ctx.pass_times_dropped, memory_order_acquire);
    uint64_t o_pu = atomic_load_explicit(&obs_ctx.pass_times_unclassified, memory_order_acquire);
    uint64_t o_bo = atomic_load_explicit(&obs_ctx.pass_time_bad_order, memory_order_acquire);
    uint64_t o_ne = atomic_load_explicit(&obs_ctx.pass_nesting_err, memory_order_acquire);
    uint64_t o_pi = atomic_load_explicit(&obs_ctx.pass_index_err, memory_order_acquire);
    uint64_t o_tm = atomic_load_explicit(&obs_ctx.ticket_match_err, memory_order_acquire);
    uint64_t incomplete_tk = 0u;
    pthread_mutex_lock(&obs_ctx.hash_mu);
    for (uint32_t ti = 0u; ti < obs_ctx.ntickets; ti++) {
      if (obs_ctx.tickets[ti].seen && (!obs_ctx.tickets[ti].ended || !obs_ctx.tickets[ti].completed)) incomplete_tk++;
    }
    pthread_mutex_unlock(&obs_ctx.hash_mu);
    if (o_tb == 0u || o_tb != o_te || o_tb != o_tc || o_ab != 0u || incomplete_tk != 0u ||
        o_pb == 0u || o_pb != o_pe || o_pt != o_pe || (o_pv + o_pd) != o_pt ||
        o_pu != 0u || o_ne != 0u || o_bo != 0u || o_pi != 0u || o_tm != 0u || o_pv == 0u ||
        obs_ctx.obs_plan_tickets != plan_tickets || obs_ctx.obs_plan_hash != plan_hash ||
        plan_hash == 0ull || plan_tickets == 0ull) {
      obs_ok = 0;
      snprintf(obs_fail_detail, sizeof(obs_fail_detail),
               "tb=%llu te=%llu tc=%llu ab=%llu inc=%llu pb=%llu pe=%llu pt=%llu valid=%llu drop=%llu unclass=%llu "
               "nest_err=%llu idx_err=%llu tk_err=%llu bad_ts=%llu obs_hash=%016llx(%llu) exec_hash=%016llx(%llu)",
               (unsigned long long)o_tb, (unsigned long long)o_te, (unsigned long long)o_tc,
               (unsigned long long)o_ab, (unsigned long long)incomplete_tk,
               (unsigned long long)o_pb, (unsigned long long)o_pe, (unsigned long long)o_pt,
               (unsigned long long)o_pv, (unsigned long long)o_pd, (unsigned long long)o_pu,
               (unsigned long long)o_ne, (unsigned long long)o_pi, (unsigned long long)o_tm,
               (unsigned long long)o_bo,
               (unsigned long long)obs_ctx.obs_plan_hash, (unsigned long long)obs_ctx.obs_plan_tickets,
               (unsigned long long)plan_hash, (unsigned long long)plan_tickets);
      r.run.meta.device_error++;
    }
  }

  // 7. Verify live anchors before publishing hashes.tsv (if one fails, mark meta.device_error++
  // so hashes.tsv never carries healthy runtime metadata after an anchor failure).
  int anchor_ok = 1;
  char anchor_fail_detail[320] = {0};
  if (run_ok && !has_stop && cap.nanchors > 0u &&
      r.run.meta.device_error == 0u && r.run.meta.not_idle == 0u &&
      r.run.meta.descriptor_faults == 0u && r.run.meta.dropped_ops == 0u &&
      r.run.meta.unsupported_records == 0u && r.run.meta.unknown_objects == 0u) {
    const FcapAnchorRec *to_check = cap.anchors;
    size_t ncheck = cap.nanchors;
    FcapAnchorRec *perf_ancs = NULL;
    if (perf_mode) {
      perf_ancs = (FcapAnchorRec *)malloc((size_t)cap.nanchors * sizeof(*perf_ancs));
      if (!perf_ancs) {
        anchor_ok = 0;
        snprintf(anchor_fail_detail, sizeof(anchor_fail_detail), "oom filtering anchors in --perf mode");
        r.run.meta.device_error++;
      } else {
        ncheck = 0;
        for (uint32_t i = 0; i < cap.nanchors; i++) {
          if (cap.anchors[i].kind == FCAP_ANCHOR_PRESENT ||
              cap.anchors[i].kind == FCAP_ANCHOR_ATTACHMENT) {
            perf_ancs[ncheck++] = cap.anchors[i];
          }
        }
        to_check = perf_ancs;
      }
    }
    if (anchor_ok && ncheck > 0u) {
      FcapCmpReport arep;
      FcapCmpReason acr = fcapCheckAnchors(to_check, ncheck, &r.run,
                                           unstable_path ? &ul : NULL, &arep);
      if (acr != FCAP_CMP_PASS) {
        anchor_ok = 0;
        snprintf(anchor_fail_detail, sizeof(anchor_fail_detail), "[live-anchor %s]: %s",
                 fcapCmpReasonName(acr), arep.detail);
        r.run.meta.device_error++;
      } else if (arep.waived_count > 0u) {
        printf("xn_replay: live-anchor PASS (checked=%u waived=%u)\n",
               arep.checked_count, arep.waived_count);
      }
    }
    free(perf_ancs);
  }

  // Write hashes.tsv (atomic O_NOFOLLOW; carries accurate non-zero device_error if any check failed).
  FcapErr werr;
  if (fcapRunWriteTsv(tsv_path, &r.run, &werr) != FCAP_OK) {
    fprintf(stderr, "xn_replay FAIL [write hashes.tsv]: %s\n", werr.what);
    goto cleanup;
  }

  if (!run_ok) {
    fprintf(stderr, "xn_replay FAIL [%s]: %s\n", g_phase, why);
    goto cleanup;
  }
  if (!obs_ok) {
    fprintf(stderr, "xn_replay FAIL [obs-timestamps]: %s\n", obs_fail_detail);
    goto cleanup;
  }
  if (!anchor_ok) {
    fprintf(stderr, "xn_replay FAIL %s\n", anchor_fail_detail);
    goto cleanup;
  }
  if (r.run.meta.device_error || r.run.meta.not_idle || r.run.meta.descriptor_faults ||
      r.run.meta.dropped_ops || r.run.meta.unsupported_records || r.run.meta.unknown_objects) {
    fprintf(stderr, "xn_replay FAIL [runtime]: device_error=%u not_idle=%u desc_faults=%u "
                    "tripwires=%u dropped=%u unsupported=%u unknown=%u (%s)\n",
            r.run.meta.device_error, r.run.meta.not_idle, r.run.meta.descriptor_faults,
            tw_sum, r.run.meta.dropped_ops, r.run.meta.unsupported_records,
            r.run.meta.unknown_objects, g_first_fault);
    goto cleanup;
  }

  // 8. Fail-closed --against comparison (or self-check enforcing capture-level & runtime UNCHECKED rules).
  if (have_ref_run) {
    FcapCmpReport crep;
    uint32_t cflags = perf_mode ? FCAP_CMP_FLAG_ALLOW_CROSS_QUEUE_REORDER : 0u;
    FcapCmpReason ccr = fcapCompareRuns(&ref_run, &r.run, unstable_path ? &ul : NULL, cflags, &crep);
    if (ccr != FCAP_CMP_PASS) {
      char oid[64] = "-";
      if (crep.has_first_op_id) fcapOpIdFormat(&crep.first_op_id, oid, sizeof(oid));
      fprintf(stderr, "xn_replay FAIL [compare %s] first_op=%s: %s\n",
              fcapCmpReasonName(ccr), oid, crep.detail);
      goto cleanup;
    }
    printf("xn_replay: compare PASS (checked=%u waived=%u)\n", crep.checked_count, crep.waived_count);
  } else {
    FcapCmpReport srep;
    FcapCmpReason scr = fcapCompareRuns(&r.run, &r.run, unstable_path ? &ul : NULL, 0u, &srep);
    if (scr != FCAP_CMP_PASS) {
      char oid[64] = "-";
      if (srep.has_first_op_id) fcapOpIdFormat(&srep.first_op_id, oid, sizeof(oid));
      fprintf(stderr, "xn_replay FAIL [self-check %s] first_op=%s: %s\n",
              fcapCmpReasonName(scr), oid, srep.detail);
      goto cleanup;
    }
    if (srep.waived_count > 0u) {
      printf("xn_replay: self-check PASS (checked=%u waived=%u)\n",
             srep.checked_count, srep.waived_count);
    }
  }

  // 9. Only after every verdict (runtime, tripwires, validation, live anchors, comparison) passed:
  // commit pixel_trace.tsv and publish perf.json atomically.
  if (r.pixel_fp) {
    if (!commitAtomicTempFile(&r.pixel_fp, r.pixel_tmp_path, r.pixel_final_path, why)) {
      fprintf(stderr, "xn_replay FAIL [pixel_trace]: %s\n", why);
      goto cleanup;
    }
    r.pixel_tmp_path[0] = '\0';
  }
  if (perf_mode && perf_rep.valid) {
    if (!writePerfJsonAtomic(out_dir, &perf_rep, frame_name, git_sha, dirty_flag,
                             machine_fp, 0u, why)) {
      fprintf(stderr, "xn_replay FAIL [write perf.json]: %s\n", why);
      goto cleanup;
    }
    if (pass_prof_mode != EXEC_PASS_PROF_OFF) {
      if (!perf_rep.has_pass_prof) {
        fprintf(stderr, "xn_replay FAIL [pass_prof]: requested snapshot missing\n");
        goto cleanup;
      }
      if (!writePassProfJsonAtomic(&r, out_dir, &perf_rep.pp, frame_name, git_sha, dirty_flag,
                                   machine_fp, can_opt, max_barriers, why)) {
        fprintf(stderr, "xn_replay FAIL [write pass_prof.json]: %s\n", why);
        goto cleanup;
      }
    }
  } else if (pass_prof_mode != EXEC_PASS_PROF_OFF) {
    fprintf(stderr, "xn_replay FAIL [pass_prof]: requested snapshot missing\n");
    goto cleanup;
  }

  if (!writeReplayPlanJsonAtomic(out_dir, plan_hash, plan_tickets, &cnt, perf_mode,
                                 obs_timestamps, obs_timestamps ? &obs_ctx : NULL,
                                 frame_name, git_sha, dirty_flag, machine_fp, why)) {
    fprintf(stderr, "xn_replay FAIL [write replay_plan.json]: %s\n", why);
    goto cleanup;
  }

  printf("xn_replay: PASS mode=%s validate=%d max_barriers=%d obs_ts=%d outputs=%zu anchors=%u unchecked=%u discarded=%u plan=%016llx(%llu) gpu_ms=%.2f\n",
         perf_mode ? "perf" : "diagnosis", validate_mode, max_barriers, obs_timestamps,
         r.run.count, cap.nanchors, cap.nunchecked, r.discarded_targets,
         (unsigned long long)plan_hash, (unsigned long long)plan_tickets, (double)cnt.commit_gpu_ns / 1e6);
  rc = 0;

cleanup:
  if (r.exec) {
    if (obs_id) {
      (void)xnObserverHubRemove(execObserverHub(r.exec), obs_id);
      obs_id = 0u;
    }
    execSetPresentSink(r.exec, NULL, NULL, NULL);
    releasePendingPresentTex(&r);
    int pages_clean = teardownPages(&r);
    execCacheFlush(r.exec);
    execDestroy(r.exec);
    r.exec = NULL;
    freeAllFences();
    if (r.mem && pages_clean) { memDestroy(r.mem); r.mem = NULL; }
  }
  stopValStderrWatcher(&val_watch);
  abortAtomicTempFile(&r.pixel_fp, r.pixel_tmp_path);
  releasePendingPresentTex(&r);
  if (r.present_sync_init) {
    pthread_mutex_destroy(&r.present_mu);
    pthread_cond_destroy(&r.present_cv);
    r.present_sync_init = 0;
  }
  freeAllFences();
  perfReportFree(&perf_rep);
  free(obs_ctx.tickets);
  obs_ctx.tickets = NULL;
  pthread_mutex_destroy(&obs_ctx.hash_mu);
  fcapRunFree(&ref_run);
  fcapUnstableFree(&ul);
  mmapClose(&r.pages_file);
  mmapClose(&r.textures_file);
  mmapClose(&r.blobs_file);
  if (r.dispatch_manifest_fp) {
    fclose(r.dispatch_manifest_fp);
    r.dispatch_manifest_fp = NULL;
  }
  free(r.variants);
  r.variants = NULL;
  free(r.upages);
  free(r.phash);
  free(r.dirty_changed);
  free(r.dirty_unreadable);
  free(r.dirty_new_crc);
  free(r.reserved);
  free(r.hmap);
  free(r.tex_writable);
  free(r.row_write_cap);
  free(r.clock_ranges);
  fcapRunFree(&r.run);
  loadedCaptureFree(&cap);
  alarm(0);
  return rc;
} }
