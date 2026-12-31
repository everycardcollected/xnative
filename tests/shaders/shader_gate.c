// Compares the text, refusals, statistics and library builds of a shader corpus with stored results. CPU only, no Metal framework. Exit codes: 0
// pass; 1 fail (text differs, other refusals, translation or compile failure, more than 1% longer text, too many compiles); 2 usage, I/O, symlink or
// FIFO, corrupt worklist, digest mismatch, a cache path that is the real cache, or an internal error.
#include "shader.h"
#include "gpu.h"
#include "xn_repo_paths.h"

#include <CommonCrypto/CommonDigest.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SG_WORKLIST_MAGIC    0x31574E58u // 'XNW1'
#define SG_WORKLIST_MAX_BLOB (16u << 20)
#define SG_MAX_GOLDEN_BYTES  (32u << 20)
#define SG_CHUNK_BYTES       (1u << 20)

// Exact binary layout matching XnWorkItemHdr in src/gfx/gfx_internal.h (496 bytes).
typedef struct {
  const void *geometry_lib, *pixel_lib, *compute_lib;
  size_t geometry_bytes, pixel_bytes, compute_bytes;
  uint8_t key[32];
  uint32_t simd, group[3], mesh;
  uint32_t targets;
  uint32_t format[8], depth_format, samples;
  uint8_t blend[8][8], depth[8], stencil_front[4], stencil_back[4];
  uint32_t write_mask[8];
  uint32_t strip_cut;
} SgPipeDescV1;

typedef struct {
  uint32_t magic;
  uint32_t kind; // 0=VS+PS, 1=MS+PS, 2=CS
  uint32_t um, sm;
  uint32_t want_rect;
  uint32_t has_vfetch_map;
  uint8_t  vfetch_slot[32], vfetch_instanced[32];
  uint32_t vfetch_step[32];
  SgPipeDescV1 desc;
  uint32_t blob_len[3];
} SgWorkItemHdr;

_Static_assert(sizeof(SgWorkItemHdr) == 496, "SgWorkItemHdr size mismatch with XnWorkItemHdr");
_Static_assert(offsetof(SgWorkItemHdr, blob_len) == 480, "SgWorkItemHdr blob_len offset mismatch");

// Defined in src/gpuc/shader_bridge.c (libxnative_shader.a).
extern void shaderBuildGpuOptions(const ShaderCompileOpts *opts, gpuOptions *gopt);

static double now_sec(void) {
  return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9;
}

static void hex_encode32(char out[65], const uint8_t dig[32]) {
  static const char H[] = "0123456789abcdef";
  for (int i = 0; i < 32; i++) {
    out[2 * i]     = H[dig[i] >> 4];
    out[2 * i + 1] = H[dig[i] & 15];
  }
  out[64] = '\0';
}

static int is_hex64(const char *s) {
  if (!s || strlen(s) != 64) return 0;
  for (int i = 0; i < 64; i++) {
    char c = s[i];
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return 0;
  }
  return 1;
}

static void lower_hex64(char out[65], const char *in) {
  for (int i = 0; i < 64; i++) {
    char c = in[i];
    if (c >= 'A' && c <= 'F') c = (char)(c - 'A' + 'a');
    out[i] = c;
  }
  out[64] = '\0';
}

static const char *stage_name(ShaderStage st) {
  switch (st) {
    case SHADER_STAGE_COMPUTE: return "cs";
    case SHADER_STAGE_VERTEX:  return "vs";
    case SHADER_STAGE_PIXEL:   return "ps";
    case SHADER_STAGE_MESH:    return "ms";
    default:                   return "unknown";
  }
}

static int parse_stage_name(const char *s, ShaderStage *out) {
  if (strcmp(s, "cs") == 0) { *out = SHADER_STAGE_COMPUTE; return 1; }
  if (strcmp(s, "vs") == 0) { *out = SHADER_STAGE_VERTEX;  return 1; }
  if (strcmp(s, "ps") == 0) { *out = SHADER_STAGE_PIXEL;   return 1; }
  if (strcmp(s, "ms") == 0) { *out = SHADER_STAGE_MESH;    return 1; }
  return 0;
}

static void sanitize_reason(char out[192], const char *in) {
  if (!in || !*in) {
    snprintf(out, 192, "unknown");
    return;
  }
  size_t o = 0;
  int prev_sp = 1;
  for (const char *p = in; *p && o + 1 < 192; p++) {
    unsigned char ch = (unsigned char)*p;
    if (ch == '\t' || ch == '\r' || ch == '\n' || ch == ' ') {
      if (!prev_sp) {
        out[o++] = ' ';
        prev_sp = 1;
      }
    } else if (ch >= 0x20 && ch < 0x7f) {
      out[o++] = (char)ch;
      prev_sp = 0;
    }
  }
  while (o > 0 && out[o - 1] == ' ') o--;
  out[o] = '\0';
  if (o == 0) snprintf(out, 192, "unknown");
}

static void sha256_update_chunked(CC_SHA256_CTX *ctx, const void *buf, size_t len) {
  const uint8_t *p = (const uint8_t *)buf;
  while (len > 0) {
    size_t n = len > (size_t)0x40000000u ? (size_t)0x40000000u : len;
    CC_SHA256_Update(ctx, p, (CC_LONG)n);
    p += n;
    len -= n;
  }
}

static void sha256_bytes(const void *buf, size_t len, uint8_t out[32]) {
  CC_SHA256_CTX ctx;
  CC_SHA256_Init(&ctx);
  if (buf && len) sha256_update_chunked(&ctx, buf, len);
  CC_SHA256_Final(out, &ctx);
}

// Strict safe file I/O (O_NOFOLLOW | O_NONBLOCK | S_ISREG, atomic writes + fsync)

static int open_regular_readonly(const char *path, struct stat *out_st) {
  struct stat lst;
  if (lstat(path, &lst) != 0) return -1;
  if (!S_ISREG(lst.st_mode)) {
    errno = EFTYPE;
    return -1;
  }
  int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) return -1;
  struct stat fst;
  if (fstat(fd, &fst) != 0 || !S_ISREG(fst.st_mode) ||
      fst.st_dev != lst.st_dev || fst.st_ino != lst.st_ino) {
    close(fd);
    errno = EFTYPE;
    return -1;
  }
  if (out_st) *out_st = fst;
  return fd;
}

static int read_exact_fd(int fd, uint8_t *buf, size_t len) {
  size_t off = 0;
  while (off < len) {
    size_t want = len - off;
    if (want > SG_CHUNK_BYTES) want = SG_CHUNK_BYTES;
    ssize_t r = read(fd, buf + off, want);
    if (r < 0) {
      if (errno == EINTR) continue;
      return 0;
    }
    if (r == 0) return 0;
    off += (size_t)r;
  }
  return 1;
}

static int read_regular_file(const char *path, size_t max_bytes, uint8_t **out_buf, size_t *out_len) {
  *out_buf = NULL;
  *out_len = 0;
  struct stat st;
  int fd = open_regular_readonly(path, &st);
  if (fd < 0) return 0;
  if (st.st_size < 0 || (uint64_t)st.st_size > (uint64_t)max_bytes) {
    close(fd);
    errno = EFBIG;
    return 0;
  }
  size_t sz = (size_t)st.st_size;
  uint8_t *buf = malloc(sz + 1);
  if (!buf) {
    close(fd);
    errno = ENOMEM;
    return 0;
  }
  if (sz > 0 && !read_exact_fd(fd, buf, sz)) {
    free(buf);
    close(fd);
    return 0;
  }
  buf[sz] = '\0';
  close(fd);
  *out_buf = buf;
  *out_len = sz;
  return 1;
}

static int write_exact_fd(int fd, const uint8_t *buf, size_t len) {
  size_t off = 0;
  while (off < len) {
    size_t want = len - off;
    if (want > SG_CHUNK_BYTES) want = SG_CHUNK_BYTES;
    ssize_t w = write(fd, buf + off, want);
    if (w < 0) {
      if (errno == EINTR) continue;
      return 0;
    }
    if (w == 0) return 0;
    off += (size_t)w;
  }
  return 1;
}

static int mkdir_p(const char *dir) {
  if (!dir || !*dir) return 0;
  char tmp[PATH_MAX];
  int n = snprintf(tmp, sizeof tmp, "%s", dir);
  if (n <= 0 || (size_t)n >= sizeof tmp) return 0;
  for (char *p = tmp + 1; *p; p++) {
    if (*p == '/') {
      *p = '\0';
      if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return 0;
      *p = '/';
    }
  }
  if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return 0;
  struct stat st;
  return stat(tmp, &st) == 0 && S_ISDIR(st.st_mode);
}

static int fsync_parent_dir(const char *path) {
  char dir[PATH_MAX];
  const char *sl = strrchr(path, '/');
  if (!sl) {
    snprintf(dir, sizeof dir, ".");
  } else if (sl == path) {
    snprintf(dir, sizeof dir, "/");
  } else {
    size_t dl = (size_t)(sl - path);
    if (dl >= sizeof dir) return 0;
    memcpy(dir, path, dl);
    dir[dl] = '\0';
  }
  int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (dfd < 0) return 0;
  int rc = fsync(dfd);
  close(dfd);
  return rc == 0;
}

static int write_file_atomic(const char *path, const void *data, size_t len) {
  struct stat lst;
  if (lstat(path, &lst) == 0 && !S_ISREG(lst.st_mode)) {
    errno = EFTYPE;
    return 0;
  }
  char tmp[PATH_MAX];
  static _Atomic uint32_t tmp_seq = 0;
  uint32_t seq = atomic_fetch_add(&tmp_seq, 1);
  int n = snprintf(tmp, sizeof tmp, "%s.tmp.%d.%u", path, (int)getpid(), seq);
  if (n <= 0 || (size_t)n >= sizeof tmp) {
    errno = ENAMETOOLONG;
    return 0;
  }
  int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
  if (fd < 0) return 0;
  int ok = 1;
  if (len > 0 && !write_exact_fd(fd, (const uint8_t *)data, len)) ok = 0;
  if (ok && fchmod(fd, 0644) != 0) ok = 0;
  if (ok && fsync(fd) != 0) ok = 0;
  if (close(fd) != 0) ok = 0;
  if (!ok) {
    unlink(tmp);
    return 0;
  }
  if (rename(tmp, path) != 0) {
    unlink(tmp);
    return 0;
  }
  (void)fsync_parent_dir(path);
  return 1;
}

// Keeps the real cache untouched

static int path_is_same_or_under(const char *cand, const char *base) {
  if (!cand || !*cand || !base || !*base) return 0;
  size_t bl = strlen(base);
  while (bl > 1 && base[bl - 1] == '/') bl--;
  if (strncasecmp(cand, base, bl) != 0) return 0;
  return cand[bl] == '\0' || cand[bl] == '/';
}

static int reject_symlink_dir(const char *path) {
  if (!path || !*path) { errno = EINVAL; return 0; }
  // Reject raw ".." components.
  for (const char *p = path; *p; ) {
    while (*p == '/') p++;
    if (!*p) break;
    const char *s = p;
    while (*p && *p != '/') p++;
    size_t clen = (size_t)(p - s);
    if (clen == 2 && s[0] == '.' && s[1] == '.') { errno = EINVAL; return 0; }
  }
  char buf[PATH_MAX];
  const char *p = path;
  if (path[0] == '/') {
    if (strncmp(path, "/tmp/", 5) == 0 || strcmp(path, "/tmp") == 0 ||
        strncmp(path, "/var/", 5) == 0 || strcmp(path, "/var") == 0) {
      int n = snprintf(buf, sizeof buf, "/private%s", path);
      if (n <= 0 || (size_t)n >= sizeof buf) { errno = ENAMETOOLONG; return 0; }
      p = buf;
    }
  }
  char cur[PATH_MAX];
  size_t cl = 0;
  if (p[0] == '/') { cur[cl++] = '/'; cur[cl] = '\0'; p++; }
  while (*p) {
    while (*p == '/') p++;
    if (!*p) break;
    const char *s = p;
    while (*p && *p != '/') p++;
    size_t slen = (size_t)(p - s);
    if (slen == 1 && s[0] == '.') continue;
    if (cl > 0 && cur[cl - 1] != '/') {
      if (cl + 1 >= sizeof cur) { errno = ENAMETOOLONG; return 0; }
      cur[cl++] = '/';
    }
    if (cl + slen >= sizeof cur) { errno = ENAMETOOLONG; return 0; }
    memcpy(cur + cl, s, slen);
    cl += slen;
    cur[cl] = '\0';
    struct stat lst;
    if (lstat(cur, &lst) == 0) {
      if (S_ISLNK(lst.st_mode) || !S_ISDIR(lst.st_mode)) {
        errno = EFTYPE;
        return 0;
      }
    } else if (errno == ENOENT) {
      break;
    } else {
      return 0;
    }
  }
  return 1;
}

static int resolve_deepest_ancestor(const char *path, char out[PATH_MAX]) {
  if (!path || path[0] != '/') return 0;
  char norm[PATH_MAX];
  size_t nl = 0;
  for (const char *p = path; *p; p++) {
    if (*p == '/' && nl > 0 && norm[nl - 1] == '/') continue;
    if (nl + 1 >= sizeof norm) return 0;
    norm[nl++] = *p;
  }
  while (nl > 1 && norm[nl - 1] == '/') nl--;
  norm[nl] = '\0';

  char anc[PATH_MAX];
  memcpy(anc, norm, nl + 1);
  size_t split = nl;
  for (;;) {
    struct stat st;
    if (lstat(anc, &st) == 0) {
      char real_anc[PATH_MAX];
      if (!realpath(anc, real_anc)) return 0;
      const char *suffix = norm + split;
      while (*suffix == '/') suffix++;
      if (!*suffix) {
        int rn = snprintf(out, PATH_MAX, "%s", real_anc);
        return rn > 0 && (size_t)rn < PATH_MAX;
      }
      int rn = (strcmp(real_anc, "/") == 0)
        ? snprintf(out, PATH_MAX, "/%s", suffix)
        : snprintf(out, PATH_MAX, "%s/%s", real_anc, suffix);
      return rn > 0 && (size_t)rn < PATH_MAX;
    }
    if (errno != ENOENT && errno != ENOTDIR) return 0;
    if (split <= 1) return 0;
    while (split > 1 && anc[split - 1] != '/') split--;
    if (split > 1) split--;
    anc[split] = '\0';
  }
}

static int validate_cache_dir(const char *cdir, int allow_prod_cache) {
  if (!cdir || cdir[0] != '/') return 0;
  for (const char *p = cdir; *p; ) {
    while (*p == '/') p++;
    if (!*p) break;
    const char *s = p;
    while (*p && *p != '/') p++;
    size_t clen = (size_t)(p - s);
    if ((clen == 1 && s[0] == '.') || (clen == 2 && s[0] == '.' && s[1] == '.')) return 0;
  }
  if (allow_prod_cache) return 1;
  char prod[PATH_MAX];
  if (!xnRepoPath(prod, sizeof prod, "caches/xnative")) return 0;
  char real_prod[PATH_MAX], real_cand[PATH_MAX];
  if (!resolve_deepest_ancestor(prod, real_prod)) return 0;
  if (!resolve_deepest_ancestor(cdir, real_cand)) return 0;
  if (path_is_same_or_under(real_cand, real_prod)) return 0;
  return 1;
}

// Growable string buffer for atomic text outputs

typedef struct {
  char *data;
  size_t len;
  size_t cap;
  int oom;
} StrBuf;

static void sb_append(StrBuf *sb, const char *s, size_t n) {
  if (sb->oom || n == 0) return;
  if (sb->len + n + 1 > sb->cap) {
    size_t nc = sb->cap ? sb->cap * 2 : 4096;
    while (nc < sb->len + n + 1) nc *= 2;
    char *nd = realloc(sb->data, nc);
    if (!nd) { sb->oom = 1; return; }
    sb->data = nd;
    sb->cap = nc;
  }
  memcpy(sb->data + sb->len, s, n);
  sb->len += n;
  sb->data[sb->len] = '\0';
}

static void sb_puts(StrBuf *sb, const char *s) {
  sb_append(sb, s, strlen(s));
}

static void sb_json_str(StrBuf *sb, const char *s) {
  sb_puts(sb, "\"");
  for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
    char esc[8];
    if (*p == '"') sb_puts(sb, "\\\"");
    else if (*p == '\\') sb_puts(sb, "\\\\");
    else if (*p == '\n') sb_puts(sb, "\\n");
    else if (*p == '\r') sb_puts(sb, "\\r");
    else if (*p == '\t') sb_puts(sb, "\\t");
    else if (*p < 0x20) {
      snprintf(esc, sizeof esc, "\\u%04x", *p);
      sb_puts(sb, esc);
    } else {
      char c = (char)*p;
      sb_append(sb, &c, 1);
    }
  }
  sb_puts(sb, "\"");
}

// Blob deduplication store

typedef struct {
  uint8_t *bytes;
  uint32_t len;
  uint8_t sha256[32];
  char sha_hex[65];
} BlobEntry;

typedef struct {
  BlobEntry *entries;
  uint32_t count;
  uint32_t cap;
  uint32_t *ht; // 1-based indices into entries
  uint32_t ht_cap;
} BlobPool;

static uint32_t hash_sha32(const uint8_t sha[32]) {
  uint32_t h;
  memcpy(&h, sha, 4);
  return h;
}

static int blob_pool_grow_ht(BlobPool *bp, uint32_t new_cap) {
  uint32_t *nht = calloc(new_cap, sizeof(uint32_t));
  if (!nht) return 0;
  uint32_t mask = new_cap - 1;
  for (uint32_t i = 0; i < bp->count; i++) {
    uint32_t slot = hash_sha32(bp->entries[i].sha256) & mask;
    while (nht[slot]) slot = (slot + 1) & mask;
    nht[slot] = i + 1;
  }
  free(bp->ht);
  bp->ht = nht;
  bp->ht_cap = new_cap;
  return 1;
}

// Takes ownership of `bytes` if newly inserted; frees `bytes` if duplicate.
// Returns index >= 0, or -1 on OOM.
static int32_t blob_pool_intern(BlobPool *bp, uint8_t *bytes, uint32_t len) {
  uint8_t sha[32];
  sha256_bytes(bytes, len, sha);
  if (bp->ht_cap == 0) {
    if (!blob_pool_grow_ht(bp, 1024)) { free(bytes); return -1; }
  } else if ((bp->count + 1) * 2 > bp->ht_cap) {
    if (!blob_pool_grow_ht(bp, bp->ht_cap * 2)) { free(bytes); return -1; }
  }
  uint32_t mask = bp->ht_cap - 1;
  uint32_t slot = hash_sha32(sha) & mask;
  while (bp->ht[slot]) {
    uint32_t idx = bp->ht[slot] - 1;
    if (bp->entries[idx].len == len && memcmp(bp->entries[idx].sha256, sha, 32) == 0) {
      free(bytes);
      return (int32_t)idx;
    }
    slot = (slot + 1) & mask;
  }
  if (bp->count == bp->cap) {
    uint32_t nc = bp->cap ? bp->cap * 2 : 512;
    BlobEntry *ne = realloc(bp->entries, nc * sizeof(BlobEntry));
    if (!ne) { free(bytes); return -1; }
    bp->entries = ne;
    bp->cap = nc;
  }
  uint32_t idx = bp->count++;
  bp->entries[idx].bytes = bytes;
  bp->entries[idx].len = len;
  memcpy(bp->entries[idx].sha256, sha, 32);
  hex_encode32(bp->entries[idx].sha_hex, sha);
  bp->ht[slot] = idx + 1;
  return (int32_t)idx;
}

static void blob_pool_free(BlobPool *bp) {
  for (uint32_t i = 0; i < bp->count; i++) free(bp->entries[i].bytes);
  free(bp->entries);
  free(bp->ht);
  memset(bp, 0, sizeof *bp);
}

// Pipeline items & unique stage tasks

typedef struct {
  SgWorkItemHdr h;
  int32_t blob_idx[3]; // -1 if absent
  int32_t ps_task_idx; // -1 if absent
} PipeItem;

typedef enum {
  TASK_STATUS_PENDING = 0,
  TASK_STATUS_OK      = 1,
  TASK_STATUS_REFUSED = 2,
  TASK_STATUS_FAILED  = 3,
} TaskStatus;

typedef struct {
  char stage_key[65];
  uint8_t stage_key_bin[32];
  ShaderStage stage;
  ShaderCompileOpts opt;
  int32_t blob_idx;

  // Translation outputs
  TaskStatus status;
  char msl_sha_hex[65];
  size_t msl_bytes;
  gpuReflect reflect;
  double translate_sec;
  char reason[192];

  // Gate comparison flags
  int is_changed;
  int is_added;
  int need_compile;

  // Optional --compile outputs
  int compiled;
  int compile_failed;
  size_t air_bytes;
  size_t metallib_bytes;
  double compile_sec;
  char compile_err[192];
} StageTask;

typedef struct {
  StageTask *tasks;
  uint32_t count;
  uint32_t cap;
  uint32_t *ht; // 1-based indices into tasks
  uint32_t ht_cap;
} TaskSet;

static void compute_stage_key(uint8_t out_bin[32], char out_hex[65],
                              ShaderStage stage, const ShaderCompileOpts *opt,
                              const uint8_t blob_sha256[32], size_t blob_len) {
  static const char tag[] = "xnative.stage_key.v1";
  CC_SHA256_CTX s;
  CC_SHA256_Init(&s);
  CC_SHA256_Update(&s, tag, (CC_LONG)sizeof tag);
  uint32_t fields[9] = {
    (uint32_t)stage,
    opt->flags,
    opt->target_uint_mask,
    opt->target_sint_mask,
    opt->extra_attr_mask,
    opt->extra_attr_l_mask,
    opt->extra_attr_h_mask,
    opt->has_vfetch_map,
    0u,
  };
  CC_SHA256_Update(&s, fields, (CC_LONG)sizeof fields);
  CC_SHA256_Update(&s, &opt->attr_width_a, (CC_LONG)sizeof opt->attr_width_a);
  CC_SHA256_Update(&s, opt->vfetch_slot, (CC_LONG)sizeof opt->vfetch_slot);
  CC_SHA256_Update(&s, opt->vfetch_instanced, (CC_LONG)sizeof opt->vfetch_instanced);
  CC_SHA256_Update(&s, opt->vfetch_step, (CC_LONG)sizeof opt->vfetch_step);
  uint64_t blen = (uint64_t)blob_len;
  CC_SHA256_Update(&s, &blen, (CC_LONG)sizeof blen);
  CC_SHA256_Update(&s, blob_sha256, 32);
  CC_SHA256_Final(out_bin, &s);
  hex_encode32(out_hex, out_bin);
}

static int task_set_grow_ht(TaskSet *ts, uint32_t new_cap) {
  uint32_t *nht = calloc(new_cap, sizeof(uint32_t));
  if (!nht) return 0;
  uint32_t mask = new_cap - 1;
  for (uint32_t i = 0; i < ts->count; i++) {
    uint32_t slot = hash_sha32(ts->tasks[i].stage_key_bin) & mask;
    while (nht[slot]) slot = (slot + 1) & mask;
    nht[slot] = i + 1;
  }
  free(ts->ht);
  ts->ht = nht;
  ts->ht_cap = new_cap;
  return 1;
}

static int32_t task_set_intern(TaskSet *ts, ShaderStage stage, const ShaderCompileOpts *opt,
                               int32_t blob_idx, const BlobPool *bp) {
  uint8_t key_bin[32];
  char key_hex[65];
  compute_stage_key(key_bin, key_hex, stage, opt,
                    bp->entries[blob_idx].sha256, bp->entries[blob_idx].len);
  if (ts->ht_cap == 0) {
    if (!task_set_grow_ht(ts, 1024)) return -1;
  } else if ((ts->count + 1) * 2 > ts->ht_cap) {
    if (!task_set_grow_ht(ts, ts->ht_cap * 2)) return -1;
  }
  uint32_t mask = ts->ht_cap - 1;
  uint32_t slot = hash_sha32(key_bin) & mask;
  while (ts->ht[slot]) {
    uint32_t idx = ts->ht[slot] - 1;
    if (memcmp(ts->tasks[idx].stage_key_bin, key_bin, 32) == 0) {
      return (int32_t)idx;
    }
    slot = (slot + 1) & mask;
  }
  if (ts->count == ts->cap) {
    uint32_t nc = ts->cap ? ts->cap * 2 : 1024;
    StageTask *nt = realloc(ts->tasks, nc * sizeof(StageTask));
    if (!nt) return -1;
    ts->tasks = nt;
    ts->cap = nc;
  }
  uint32_t idx = ts->count++;
  StageTask *t = &ts->tasks[idx];
  memset(t, 0, sizeof *t);
  memcpy(t->stage_key, key_hex, 65);
  memcpy(t->stage_key_bin, key_bin, 32);
  t->stage = stage;
  t->opt = *opt;
  t->blob_idx = blob_idx;
  t->status = TASK_STATUS_PENDING;
  ts->ht[slot] = idx + 1;
  return (int32_t)idx;
}

static void task_set_free(TaskSet *ts) {
  free(ts->tasks);
  free(ts->ht);
  memset(ts, 0, sizeof *ts);
}

static int is_dual_source_blend(const SgPipeDescV1 *e) {
  if (!e->targets || !e->blend[0][0]) return 0;
  const uint32_t slots[4] = {1, 2, 4, 5};
  for (int k = 0; k < 4; k++) {
    uint8_t bf = e->blend[0][slots[k]];
    if (bf >= 15 && bf <= 18) return 1;
  }
  return 0;
}

// Translates one stage to MSL exactly as the game does

static ShaderStage gpu_stage_to_shader_stage(gpuStage s) {
  switch (s) {
    case GPU_COMPUTE: return SHADER_STAGE_COMPUTE;
    case GPU_VERTEX:  return SHADER_STAGE_VERTEX;
    case GPU_PIXEL:   return SHADER_STAGE_PIXEL;
    case GPU_MESH:    return SHADER_STAGE_MESH;
    default:          return SHADER_STAGE_UNKNOWN;
  }
}

// Translates a single StageTask into MSL text (exact parity with shaderCompile + gpuCompile prefix).
// If `out_msl` is non-NULL, caller takes ownership of `*out_msl` on TASK_STATUS_OK.
static TaskStatus translate_one_stage(const BlobEntry *blob, ShaderStage want,
                                      const ShaderCompileOpts *opt_in,
                                      char **out_msl, size_t *out_msl_len,
                                      gpuReflect *out_reflect, char out_reason[192]) {
  if (out_msl) *out_msl = NULL;
  if (out_msl_len) *out_msl_len = 0;
  if (out_reflect) memset(out_reflect, 0, sizeof *out_reflect);
  out_reason[0] = '\0';

  ShaderCompileOpts opt = *opt_in;
  for (int attempt = 0; attempt < 2; attempt++) {
    gpuProgram prog = {0};
    char why[160] = {0};
    gpuErr oe = gpuOpen(blob->bytes, blob->len, &prog, why);
    if (oe != GPU_OK) {
      sanitize_reason(out_reason, why[0] ? why : "gpuOpen failed");
      return (oe == GPU_REFUSED && !strstr(out_reason, "host-limit:")) ? TASK_STATUS_REFUSED : TASK_STATUS_FAILED;
    }
    ShaderStage actual = gpu_stage_to_shader_stage(prog.stage);
    if (actual != want) {
      gpuClose(&prog);
      snprintf(out_reason, 192, "shader stage mismatch (got %d, want %d)", (int)actual, (int)want);
      return TASK_STATUS_FAILED;
    }
    if ((opt.flags & SHADER_OPT_RECT) && prog.stage == GPU_VERTEX) {
      prog.flags |= GPU_F_RECT;
    }
    if ((opt.flags & SHADER_OPT_CONSERVATIVE) && (prog.stage == GPU_VERTEX || prog.stage == GPU_MESH)) prog.flags |= GPU_F_CONSERVATIVE;
    gpuOptions gopt;
    shaderBuildGpuOptions(&opt, &gopt);
    char *text = NULL;
    size_t n = 0;
    gpuReflect refl = {0};
    gpuErr ce = gpuTranslateOpts(&prog, &gopt, &text, &n, &refl, why);
    gpuClose(&prog);

    if (ce != GPU_OK) {
      free(text);
      // Exact parity with wlCompileStage: retry VS without SHADER_OPT_RECT if RECT failed.
      if (attempt == 0 && (opt.flags & SHADER_OPT_RECT) && want == SHADER_STAGE_VERTEX) {
        opt.flags &= ~SHADER_OPT_RECT;
        continue;
      }
      sanitize_reason(out_reason, why[0] ? why : "gpuTranslateOpts failed");
      return (ce == GPU_REFUSED && !strstr(out_reason, "host-limit:")) ? TASK_STATUS_REFUSED : TASK_STATUS_FAILED;
    }

    // Exact parity with gpuCompile() in src/gpuc/compile/compile.c:2330-2340.
    char def[128] = {0};
    if (gopt.fault_trap)    strcat(def, "#define XN_FAULT_TRAP 1\n");
    if (gopt.fast_math)     strcat(def, "#define XN_FAST_MATH 1\n");
    if (gopt.gpu_tripwires) strcat(def, "#define XN_GPU_TRIPWIRES 1\n");
    size_t dn = strlen(def);
    if (dn > 0) {
      char *t2 = malloc(dn + n + 1);
      if (!t2) {
        free(text);
        snprintf(out_reason, 192, "host-limit: out of memory prepending MSL defines");
        return TASK_STATUS_FAILED;
      }
      memcpy(t2, def, dn);
      memcpy(t2 + dn, text, n + 1);
      free(text);
      text = t2;
      n += dn;
    }

    if (out_reflect) *out_reflect = refl;
    if (out_msl_len) *out_msl_len = n;
    if (out_msl) *out_msl = text;
    else free(text);
    return TASK_STATUS_OK;
  }
  snprintf(out_reason, 192, "internal: exhausted translation attempts");
  return TASK_STATUS_FAILED;
}

// Multi-process LPT translation pool (fork + poll; avoids XNU vm_map_lock contention)

typedef struct {
  uint32_t task_idx;
  uint32_t blob_len;
} LptOrderItem;

static int cmp_lpt_desc(const void *a, const void *b) {
  const LptOrderItem *la = (const LptOrderItem *)a;
  const LptOrderItem *lb = (const LptOrderItem *)b;
  if (lb->blob_len != la->blob_len) return (lb->blob_len > la->blob_len) ? 1 : -1;
  return (la->task_idx > lb->task_idx) ? 1 : (la->task_idx < lb->task_idx ? -1 : 0);
}

typedef struct {
  uint32_t task_idx;
  int32_t  status;
  char     msl_sha_hex[65];
  size_t   msl_bytes;
  gpuReflect reflect;
  double   translate_sec;
  char     reason[192];
} TranslateReply;

static void translate_task_into_reply(const StageTask *t, const BlobEntry *b, uint32_t task_idx, TranslateReply *rep) {
  memset(rep, 0, sizeof *rep);
  rep->task_idx = task_idx;
  double t0 = now_sec();
  char *msl = NULL;
  size_t msl_len = 0;
  TaskStatus st = translate_one_stage(b, t->stage, &t->opt, &msl, &msl_len, &rep->reflect, rep->reason);
  rep->translate_sec = now_sec() - t0;
  rep->status = (int32_t)st;
  if (st == TASK_STATUS_OK && msl) {
    uint8_t dig[32];
    sha256_bytes(msl, msl_len, dig);
    hex_encode32(rep->msl_sha_hex, dig);
    rep->msl_bytes = msl_len;
  }
  free(msl);
}

static void apply_translate_reply(StageTask *t, const TranslateReply *rep) {
  t->status = (TaskStatus)rep->status;
  memcpy(t->msl_sha_hex, rep->msl_sha_hex, sizeof t->msl_sha_hex);
  t->msl_bytes = rep->msl_bytes;
  t->reflect = rep->reflect;
  t->translate_sec = rep->translate_sec;
  memcpy(t->reason, rep->reason, sizeof t->reason);
}

static int run_translate_range(TaskSet *ts, const BlobPool *bp, uint32_t start_idx, uint32_t end_idx, uint32_t jobs) {
  if (start_idx >= end_idx) return 1;
  uint32_t count = end_idx - start_idx;
  uint32_t nj = jobs;
  if (nj < 1) nj = 1;
  if (nj > count) nj = count;

  if (nj == 1) {
    for (uint32_t idx = start_idx; idx < end_idx; idx++) {
      TranslateReply rep;
      translate_task_into_reply(&ts->tasks[idx], &bp->entries[ts->tasks[idx].blob_idx], idx, &rep);
      apply_translate_reply(&ts->tasks[idx], &rep);
    }
    return 1;
  }

  // LPT (longest processing time first, approximated by blob_len desc) round-robin assignment across workers.
  LptOrderItem *order = malloc(count * sizeof(LptOrderItem));
  pid_t *pids = calloc(nj, sizeof(pid_t));
  int *rfds = malloc(nj * sizeof(int));
  struct pollfd *pfds = calloc(nj, sizeof(struct pollfd));
  uint8_t *rx_buf = calloc((size_t)nj * sizeof(TranslateReply), 1);
  size_t *rx_have = calloc(nj, sizeof(size_t));
  if (!order || !pids || !rfds || !pfds || !rx_buf || !rx_have) {
    free(order); free(pids); free(rfds); free(pfds); free(rx_buf); free(rx_have);
    return 0;
  }
  for (uint32_t i = 0; i < count; i++) {
    uint32_t ti = start_idx + i;
    order[i].task_idx = ti;
    order[i].blob_len = bp->entries[ts->tasks[ti].blob_idx].len;
  }
  qsort(order, count, sizeof(LptOrderItem), cmp_lpt_desc);
  for (uint32_t w = 0; w < nj; w++) rfds[w] = -1;

  fflush(stdout);
  fflush(stderr);

  uint32_t forked = 0;
  int fork_err = 0;
  for (uint32_t w = 0; w < nj; w++) {
    int pfd[2];
    if (pipe(pfd) != 0) { fork_err = 1; break; }
    (void)fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
    pid_t pid = fork();
    if (pid < 0) {
      close(pfd[0]);
      close(pfd[1]);
      fork_err = 1;
      break;
    }
    if (pid == 0) {
      // Child worker: close parent read-ends and translate our LPT shard.
      close(pfd[0]);
      for (uint32_t prev = 0; prev < w; prev++) {
        if (rfds[prev] >= 0) close(rfds[prev]);
      }
      for (uint32_t k = w; k < count; k += nj) {
        uint32_t ti = order[k].task_idx;
        TranslateReply rep;
        translate_task_into_reply(&ts->tasks[ti], &bp->entries[ts->tasks[ti].blob_idx], ti, &rep);
        if (!write_exact_fd(pfd[1], (const uint8_t *)&rep, sizeof rep)) {
          close(pfd[1]);
          _exit(2);
        }
      }
      close(pfd[1]);
      _exit(0);
    }
    close(pfd[1]);
    pids[w] = pid;
    rfds[w] = pfd[0];
    forked++;
  }

  uint32_t received = 0;
  int io_err = fork_err;
  uint32_t open_cnt = forked;
  while (open_cnt > 0) {
    uint32_t nfds = 0;
    for (uint32_t w = 0; w < forked; w++) {
      if (rfds[w] >= 0) {
        pfds[nfds].fd = rfds[w];
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;
      }
    }
    int pr = poll(pfds, nfds, -1);
    if (pr < 0) {
      if (errno == EINTR) continue;
      io_err = 1;
      break;
    }
    for (uint32_t pi = 0; pi < nfds; pi++) {
      if (!(pfds[pi].revents & (POLLIN | POLLHUP | POLLERR))) continue;
      uint32_t w = 0;
      while (w < forked && rfds[w] != pfds[pi].fd) w++;
      if (w >= forked) continue;
      uint8_t *slot = rx_buf + (size_t)w * sizeof(TranslateReply);
      ssize_t r = read(rfds[w], slot + rx_have[w], sizeof(TranslateReply) - rx_have[w]);
      if (r < 0) {
        if (errno == EINTR) continue;
        io_err = 1;
        close(rfds[w]);
        rfds[w] = -1;
        open_cnt--;
      } else if (r == 0) {
        if (rx_have[w] != 0) io_err = 1;
        close(rfds[w]);
        rfds[w] = -1;
        open_cnt--;
      } else {
        rx_have[w] += (size_t)r;
        if (rx_have[w] == sizeof(TranslateReply)) {
          TranslateReply rep;
          memcpy(&rep, slot, sizeof rep);
          rx_have[w] = 0;
          if (rep.task_idx < start_idx || rep.task_idx >= end_idx) {
            io_err = 1;
          } else {
            apply_translate_reply(&ts->tasks[rep.task_idx], &rep);
            received++;
          }
        }
      }
    }
  }

  for (uint32_t w = 0; w < forked; w++) {
    if (rfds[w] >= 0) close(rfds[w]);
    int st = 0;
    while (waitpid(pids[w], &st, 0) < 0) {
      if (errno != EINTR) { io_err = 1; break; }
    }
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) io_err = 1;
  }

  free(order);
  free(pids);
  free(rfds);
  free(pfds);
  free(rx_buf);
  free(rx_have);
  return (!io_err && received == count) ? 1 : 0;
}

static size_t extract_air_bytes(const uint8_t *lib, size_t lib_len) {
  if (!lib || lib_len < 88 || memcmp(lib, "MTLB", 4) != 0) return lib_len;
  uint64_t hdr_size = 0, bitcode_off = 0, bitcode_sz = 0;
  memcpy(&hdr_size, lib + 16, sizeof hdr_size);
  memcpy(&bitcode_off, lib + 72, sizeof bitcode_off);
  memcpy(&bitcode_sz, lib + 80, sizeof bitcode_sz);
  if (hdr_size == (uint64_t)lib_len && bitcode_off <= hdr_size && bitcode_sz <= hdr_size - bitcode_off && bitcode_sz > 0) {
    return (size_t)bitcode_sz;
  }
  return lib_len;
}

typedef struct {
  StageTask *tasks;
  const BlobPool *bp;
  const uint32_t *compile_indices;
  uint32_t compile_count;
  _Atomic uint32_t next;
} CompilePoolCtx;

static void *compile_worker(void *arg) {
  CompilePoolCtx *ctx = (CompilePoolCtx *)arg;
  for (;;) {
    uint32_t pos = atomic_fetch_add(&ctx->next, 1);
    if (pos >= ctx->compile_count) break;
    StageTask *t = &ctx->tasks[ctx->compile_indices[pos]];
    const BlobEntry *b = &ctx->bp->entries[t->blob_idx];
    double t0 = now_sec();
    char *msl = NULL;
    size_t msl_len = 0;
    char trea[192] = "";
    TaskStatus st = translate_one_stage(b, t->stage, &t->opt, &msl, &msl_len, NULL, trea);
    if (st != TASK_STATUS_OK || !msl) {
      t->compiled = 1;
      t->compile_failed = 1;
      t->compile_sec = now_sec() - t0;
      snprintf(t->compile_err, sizeof t->compile_err, "re-translate failed: %s", trea);
      free(msl);
      continue;
    }
    XnShaderFingerprint fp;
    shaderFingerprintFromFlags(t->opt.flags, NULL, NULL, &fp);
    int preserve_inv = (t->stage == SHADER_STAGE_VERTEX || t->stage == SHADER_STAGE_MESH);
    uint8_t *lib = NULL;
    size_t lib_len = 0;
    char why[160] = "";
    int ok = shaderCompileMetalWithFingerprint(msl, msl_len, &fp, preserve_inv, &lib, &lib_len, why);
    t->compile_sec = now_sec() - t0;
    t->compiled = 1;
    if (ok && lib && lib_len >= 4) {
      t->compile_failed = 0;
      t->metallib_bytes = lib_len;
      t->air_bytes = extract_air_bytes(lib, lib_len);
    } else {
      t->compile_failed = 1;
      sanitize_reason(t->compile_err, why[0] ? why : "metal compile failed");
    }
    free(lib);
    free(msl);
  }
  return NULL;
}

static int run_compile_pool(StageTask *tasks, const BlobPool *bp,
                            const uint32_t *indices, uint32_t count, uint32_t jobs) {
  if (count == 0) return 1;
  uint32_t nj = jobs;
  if (nj < 1) nj = 1;
  if (nj > count) nj = count;
  CompilePoolCtx ctx = {
    .tasks = tasks,
    .bp = bp,
    .compile_indices = indices,
    .compile_count = count,
  };
  atomic_init(&ctx.next, 0);
  if (nj == 1) {
    compile_worker(&ctx);
    return 1;
  }
  pthread_t *th = calloc(nj, sizeof(pthread_t));
  if (!th) return 0;
  uint32_t started = 0;
  for (uint32_t i = 0; i < nj; i++) {
    if (pthread_create(&th[i], NULL, compile_worker, &ctx) == 0) started++;
    else break;
  }
  if (started == 0) {
    free(th);
    compile_worker(&ctx);
    return 1;
  }
  for (uint32_t i = 0; i < started; i++) pthread_join(th[i], NULL);
  free(th);
  return 1;
}

// Golden table structures & strict parsers

typedef struct {
  char stage_key[65];
  ShaderStage stage;
  char msl_sha_hex[65];
  size_t msl_bytes;
} GoldenMslRow;

typedef struct {
  char stage_key[65];
  ShaderStage stage;
  char reason[192];
} GoldenRejectRow;

static int cmp_task_key(const void *a, const void *b) {
  const StageTask *ta = (const StageTask *)a;
  const StageTask *tb = (const StageTask *)b;
  return strcmp(ta->stage_key, tb->stage_key);
}

static int cmp_golden_msl(const void *a, const void *b) {
  return strcmp(((const GoldenMslRow *)a)->stage_key, ((const GoldenMslRow *)b)->stage_key);
}

static int cmp_golden_reject(const void *a, const void *b) {
  const GoldenRejectRow *ra = (const GoldenRejectRow *)a;
  const GoldenRejectRow *rb = (const GoldenRejectRow *)b;
  int c = strcmp(ra->stage_key, rb->stage_key);
  if (c != 0) return c;
  return (int)ra->stage - (int)rb->stage;
}

static int parse_golden_msl(const char *path, GoldenMslRow **out_rows, size_t *out_count, uint64_t *out_total_bytes) {
  *out_rows = NULL;
  *out_count = 0;
  *out_total_bytes = 0;
  uint8_t *buf = NULL;
  size_t len = 0;
  if (!read_regular_file(path, SG_MAX_GOLDEN_BYTES, &buf, &len)) {
    fprintf(stderr, "shader_gate: cannot read golden msl.sha '%s': %s\n", path, strerror(errno));
    return 0;
  }
  GoldenMslRow *rows = NULL;
  size_t count = 0, cap = 0;
  uint64_t total = 0;
  char *cur = (char *)buf;
  size_t line_no = 0;
  while (*cur) {
    line_no++;
    char *nl = strchr(cur, '\n');
    if (nl) *nl = '\0';
    size_t l = strlen(cur);
    if (l > 0 && cur[l - 1] == '\r') cur[--l] = '\0';
    if (l == 0 || cur[0] == '#') {
      if (!nl) break;
      cur = nl + 1;
      continue;
    }
    char *t1 = strchr(cur, '\t');
    char *t2 = t1 ? strchr(t1 + 1, '\t') : NULL;
    char *t3 = t2 ? strchr(t2 + 1, '\t') : NULL;
    char *t4 = t3 ? strchr(t3 + 1, '\t') : NULL;
    if (!t1 || !t2 || !t3 || t4) {
      fprintf(stderr, "shader_gate: malformed golden msl.sha line %zu in '%s'\n", line_no, path);
      free(rows); free(buf); return 0;
    }
    *t1 = *t2 = *t3 = '\0';
    const char *k = cur, *st_s = t1 + 1, *msl_h = t2 + 1, *bytes_s = t3 + 1;
    ShaderStage st;
    if (!is_hex64(k) || !parse_stage_name(st_s, &st) || !is_hex64(msl_h) || !*bytes_s) {
      fprintf(stderr, "shader_gate: invalid fields in golden msl.sha line %zu\n", line_no);
      free(rows); free(buf); return 0;
    }
    if (bytes_s[0] < '0' || bytes_s[0] > '9') {
      fprintf(stderr, "shader_gate: invalid byte count in golden msl.sha line %zu\n", line_no);
      free(rows); free(buf); return 0;
    }
    char *endp = NULL;
    errno = 0;
    unsigned long long bval = strtoull(bytes_s, &endp, 10);
    if (errno != 0 || !endp || *endp != '\0') {
      fprintf(stderr, "shader_gate: invalid byte count in golden msl.sha line %zu\n", line_no);
      free(rows); free(buf); return 0;
    }
    if (count == cap) {
      size_t nc = cap ? cap * 2 : 1024;
      GoldenMslRow *nr = realloc(rows, nc * sizeof(GoldenMslRow));
      if (!nr) { free(rows); free(buf); return 0; }
      rows = nr;
      cap = nc;
    }
    lower_hex64(rows[count].stage_key, k);
    rows[count].stage = st;
    lower_hex64(rows[count].msl_sha_hex, msl_h);
    rows[count].msl_bytes = (size_t)bval;
    total += (uint64_t)bval;
    count++;
    if (!nl) break;
    cur = nl + 1;
  }
  free(buf);
  qsort(rows, count, sizeof(GoldenMslRow), cmp_golden_msl);
  for (size_t i = 1; i < count; i++) {
    if (strcmp(rows[i - 1].stage_key, rows[i].stage_key) == 0) {
      fprintf(stderr, "shader_gate: duplicate stage_key %s in golden msl.sha\n", rows[i].stage_key);
      free(rows);
      return 0;
    }
  }
  *out_rows = rows;
  *out_count = count;
  *out_total_bytes = total;
  return 1;
}

static int parse_golden_rejects(const char *path, GoldenRejectRow **out_rows, size_t *out_count) {
  *out_rows = NULL;
  *out_count = 0;
  uint8_t *buf = NULL;
  size_t len = 0;
  if (!read_regular_file(path, SG_MAX_GOLDEN_BYTES, &buf, &len)) {
    fprintf(stderr, "shader_gate: cannot read golden rejects.txt '%s': %s\n", path, strerror(errno));
    return 0;
  }
  GoldenRejectRow *rows = NULL;
  size_t count = 0, cap = 0;
  char *cur = (char *)buf;
  size_t line_no = 0;
  while (*cur) {
    line_no++;
    char *nl = strchr(cur, '\n');
    if (nl) *nl = '\0';
    size_t l = strlen(cur);
    if (l > 0 && cur[l - 1] == '\r') cur[--l] = '\0';
    if (l == 0 || cur[0] == '#') {
      if (!nl) break;
      cur = nl + 1;
      continue;
    }
    char *t1 = strchr(cur, '\t');
    char *t2 = t1 ? strchr(t1 + 1, '\t') : NULL;
    char *t3 = t2 ? strchr(t2 + 1, '\t') : NULL;
    if (!t1 || !t2 || t3) {
      fprintf(stderr, "shader_gate: malformed golden rejects.txt line %zu in '%s'\n", line_no, path);
      free(rows); free(buf); return 0;
    }
    *t1 = *t2 = '\0';
    const char *k = cur, *st_s = t1 + 1, *rea = t2 + 1;
    ShaderStage st;
    if (!is_hex64(k) || !parse_stage_name(st_s, &st) || !*rea) {
      fprintf(stderr, "shader_gate: invalid fields in golden rejects.txt line %zu\n", line_no);
      free(rows); free(buf); return 0;
    }
    if (count == cap) {
      size_t nc = cap ? cap * 2 : 64;
      GoldenRejectRow *nr = realloc(rows, nc * sizeof(GoldenRejectRow));
      if (!nr) { free(rows); free(buf); return 0; }
      rows = nr;
      cap = nc;
    }
    lower_hex64(rows[count].stage_key, k);
    rows[count].stage = st;
    sanitize_reason(rows[count].reason, rea);
    count++;
    if (!nl) break;
    cur = nl + 1;
  }
  free(buf);
  qsort(rows, count, sizeof(GoldenRejectRow), cmp_golden_reject);
  for (size_t i = 1; i < count; i++) {
    if (strcmp(rows[i - 1].stage_key, rows[i].stage_key) == 0 &&
        rows[i - 1].stage == rows[i].stage) {
      fprintf(stderr, "shader_gate: duplicate key %s in golden rejects.txt\n", rows[i].stage_key);
      free(rows);
      return 0;
    }
  }
  *out_rows = rows;
  *out_count = count;
  return 1;
}

static int parse_expected_sha256(const char *arg, char out_hex[65]) {
  if (is_hex64(arg)) {
    lower_hex64(out_hex, arg);
    return 1;
  }
  uint8_t *buf = NULL;
  size_t len = 0;
  if (!read_regular_file(arg, 65536, &buf, &len)) {
    fprintf(stderr, "shader_gate: cannot read --corpus-sha256 file '%s': %s\n", arg, strerror(errno));
    return 0;
  }
  char *cur = (char *)buf;
  int found = 0;
  while (*cur) {
    char *nl = strchr(cur, '\n');
    if (nl) *nl = '\0';
    while (*cur == ' ' || *cur == '\t') cur++;
    if (*cur && *cur != '#') {
      char tok[65];
      size_t k = 0;
      while (cur[k] && cur[k] != ' ' && cur[k] != '\t' && cur[k] != '\r' && k < 64) {
        tok[k] = cur[k];
        k++;
      }
      tok[k] = '\0';
      if (k == 64 && is_hex64(tok)) {
        lower_hex64(out_hex, tok);
        found = 1;
        break;
      }
    }
    if (!nl) break;
    cur = nl + 1;
  }
  free(buf);
  if (!found) {
    fprintf(stderr, "shader_gate: no valid 64-hex SHA-256 found in '%s'\n", arg);
    return 0;
  }
  return 1;
}

static void usage(const char *argv0) {
  fprintf(stderr,
          "usage: %s --corpus <path.xnw> [--corpus-sha256 <hex|file>] [--golden-dir <dir>]\n"
          "          [--out-dir <dir>] [--text] [--compile] [--compile-all] [--max-compile <N>]\n"
          "          [--stats] [--max-growth-pct <F>] [--cache-dir <dir>] [--allow-prod-cache]\n"
          "          [--jobs <N>] [--no-golden-check] [--bless-out <dir>] [--conservative]\n",
          argv0);
}

int main(int argc, char **argv) {
  const char *corpus_path = NULL;
  const char *corpus_sha_arg = NULL;
  const char *golden_dir = "tests/golden/shaders";
  const char *out_dir = NULL;
  const char *cache_dir = NULL;
  const char *bless_out = NULL;
  int mode_text = 0;
  int mode_compile = 0;
  int compile_all = 0;
  int mode_stats = 0;
  int no_golden_check = 0;
  int conservative = 0;   // every vertex shader as SHADER_OPT_CONSERVATIVE; against the usual goldens these are the "added" ones
  int allow_prod_cache = 0;
  uint32_t max_compile = 32;
  uint32_t jobs = 4;
  double max_growth_pct = 1.0;

  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--corpus") == 0 && i + 1 < argc) {
      corpus_path = argv[++i];
    } else if (strcmp(argv[i], "--corpus-sha256") == 0 && i + 1 < argc) {
      corpus_sha_arg = argv[++i];
    } else if (strcmp(argv[i], "--golden-dir") == 0 && i + 1 < argc) {
      golden_dir = argv[++i];
    } else if (strcmp(argv[i], "--out-dir") == 0 && i + 1 < argc) {
      out_dir = argv[++i];
    } else if (strcmp(argv[i], "--cache-dir") == 0 && i + 1 < argc) {
      cache_dir = argv[++i];
    } else if (strcmp(argv[i], "--bless-out") == 0 && i + 1 < argc) {
      bless_out = argv[++i];
    } else if (strcmp(argv[i], "--text") == 0) {
      mode_text = 1;
    } else if (strcmp(argv[i], "--compile") == 0) {
      mode_compile = 1;
    } else if (strcmp(argv[i], "--compile-all") == 0) {
      mode_compile = 1;
      compile_all = 1;
    } else if (strcmp(argv[i], "--stats") == 0) {
      mode_stats = 1;
    } else if (strcmp(argv[i], "--no-golden-check") == 0) {
      no_golden_check = 1;
    } else if (strcmp(argv[i], "--conservative") == 0) {
      conservative = 1;
    } else if (strcmp(argv[i], "--allow-prod-cache") == 0) {
      allow_prod_cache = 1;
    } else if (strcmp(argv[i], "--max-compile") == 0 && i + 1 < argc) {
      const char *val_s = argv[++i];
      char *ep = NULL;
      errno = 0;
      unsigned long v = (val_s[0] >= '0' && val_s[0] <= '9') ? strtoul(val_s, &ep, 10) : 0ul;
      if (val_s[0] < '0' || val_s[0] > '9' || errno != 0 || !ep || *ep != '\0' || v > 1000000ul) {
        fprintf(stderr, "shader_gate: invalid --max-compile\n");
        return 2;
      }
      max_compile = (uint32_t)v;
    } else if (strcmp(argv[i], "--jobs") == 0 && i + 1 < argc) {
      const char *val_s = argv[++i];
      char *ep = NULL;
      errno = 0;
      unsigned long v = (val_s[0] >= '0' && val_s[0] <= '9') ? strtoul(val_s, &ep, 10) : 0ul;
      if (val_s[0] < '0' || val_s[0] > '9' || errno != 0 || !ep || *ep != '\0' || v < 1 || v > 16) {
        fprintf(stderr, "shader_gate: --jobs must be in [1, 16]\n");
        return 2;
      }
      jobs = (uint32_t)v;
    } else if (strcmp(argv[i], "--max-growth-pct") == 0 && i + 1 < argc) {
      char *ep = NULL;
      errno = 0;
      double v = strtod(argv[++i], &ep);
      if (errno != 0 || !ep || *ep != '\0' || !isfinite(v) || v < 0.0 || v > 1000.0) {
        fprintf(stderr, "shader_gate: invalid --max-growth-pct\n");
        return 2;
      }
      max_growth_pct = v;
    } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
      usage(argv[0]);
      return 0;
    } else {
      fprintf(stderr, "shader_gate: unknown or incomplete argument: %s\n", argv[i]);
      usage(argv[0]);
      return 2;
    }
  }

  if (!corpus_path || !*corpus_path) {
    fprintf(stderr, "shader_gate: --corpus is required\n");
    usage(argv[0]);
    return 2;
  }
  if (!mode_text && !mode_compile && !mode_stats) {
    mode_text = 1;
  }

  // The cache path is checked before any Metal compiler starts.
  if (mode_compile) {
    if (!cache_dir || !reject_symlink_dir(cache_dir) || !validate_cache_dir(cache_dir, allow_prod_cache)) {
      fprintf(stderr, "shader_gate: refusing --compile with missing, relative, symlink, or production --cache-dir '%s'\n",
              cache_dir ? cache_dir : "(unset)");
      return 2;
    }
    if (!mkdir_p(cache_dir)) {
      fprintf(stderr, "shader_gate: cannot create --cache-dir '%s': %s\n", cache_dir, strerror(errno));
      return 2;
    }
    if (setenv("XNATIVE_CACHE_DIR", cache_dir, 1) != 0) {
      fprintf(stderr, "shader_gate: setenv XNATIVE_CACHE_DIR failed\n");
      return 2;
    }
  }

  char expected_sha[65] = "";
  if (corpus_sha_arg) {
    if (!parse_expected_sha256(corpus_sha_arg, expected_sha)) return 2;
  }

  if (!no_golden_check && !reject_symlink_dir(golden_dir)) {
    fprintf(stderr, "shader_gate: refusing non-directory or symlink --golden-dir '%s'\n", golden_dir);
    return 2;
  }
  if (out_dir && (!reject_symlink_dir(out_dir) || !mkdir_p(out_dir))) {
    fprintf(stderr, "shader_gate: cannot create or refusing symlink --out-dir '%s': %s\n", out_dir, strerror(errno));
    return 2;
  }
  if (bless_out && (!reject_symlink_dir(bless_out) || !mkdir_p(bless_out))) {
    fprintf(stderr, "shader_gate: cannot create or refusing symlink --bless-out '%s': %s\n", bless_out, strerror(errno));
    return 2;
  }

  double t_total0 = now_sec();

  // Step 1: Load, validate, and SHA-256 verify corpus.xnw
  struct stat corpus_st;
  int cfd = open_regular_readonly(corpus_path, &corpus_st);
  if (cfd < 0) {
    fprintf(stderr, "shader_gate: refusing or cannot open corpus '%s': %s\n", corpus_path, strerror(errno));
    return 2;
  }
  if (corpus_st.st_size == 0) {
    close(cfd);
    fprintf(stderr, "shader_gate: empty corpus file '%s'\n", corpus_path);
    return 2;
  }

  CC_SHA256_CTX corpus_sha_ctx;
  CC_SHA256_Init(&corpus_sha_ctx);
  uint64_t corpus_bytes = 0;

  BlobPool bp = {0};
  PipeItem *pipes = NULL;
  uint32_t pipe_count = 0, pipe_cap = 0;
  int parse_rc = 0;

  for (;;) {
    SgWorkItemHdr h;
    size_t got = 0;
    while (got < sizeof h) {
      ssize_t r = read(cfd, ((uint8_t *)&h) + got, sizeof h - got);
      if (r < 0) {
        if (errno == EINTR) continue;
        fprintf(stderr, "shader_gate: read error on '%s': %s\n", corpus_path, strerror(errno));
        parse_rc = 2;
        break;
      }
      if (r == 0) break;
      got += (size_t)r;
    }
    if (parse_rc != 0) break;
    if (got == 0) break; // clean EOF
    if (got != sizeof h) {
      fprintf(stderr, "shader_gate: truncated header at record %u (%zu/%zu bytes)\n", pipe_count, got, sizeof h);
      parse_rc = 2;
      break;
    }
    if (h.magic != SG_WORKLIST_MAGIC || h.kind > 2u ||
        ((h.kind == 1u) != (h.desc.mesh != 0u)) ||
        h.blob_len[0] > SG_WORKLIST_MAX_BLOB ||
        h.blob_len[1] > SG_WORKLIST_MAX_BLOB ||
        h.blob_len[2] > SG_WORKLIST_MAX_BLOB) {
      fprintf(stderr, "shader_gate: corrupt record header at record %u (magic=0x%08x kind=%u mesh=%u)\n",
              pipe_count, h.magic, h.kind, h.desc.mesh);
      parse_rc = 2;
      break;
    }
    if (h.kind == 2u) {
      if (h.blob_len[0] != 0u || h.blob_len[1] != 0u || h.blob_len[2] == 0u) {
        fprintf(stderr, "shader_gate: invalid compute blobs at record %u\n", pipe_count);
        parse_rc = 2;
        break;
      }
    } else {
      if (h.blob_len[0] == 0u || h.blob_len[2] != 0u) {
        fprintf(stderr, "shader_gate: invalid graphics/mesh blobs at record %u\n", pipe_count);
        parse_rc = 2;
        break;
      }
    }
    CC_SHA256_Update(&corpus_sha_ctx, &h, (CC_LONG)sizeof h);
    corpus_bytes += sizeof h;

    int32_t bidx[3] = {-1, -1, -1};
    for (int s = 0; s < 3; s++) {
      if (h.blob_len[s] == 0) continue;
      uint8_t *buf = malloc(h.blob_len[s]);
      if (!buf) {
        fprintf(stderr, "shader_gate: out of memory reading record %u blob %d\n", pipe_count, s);
        parse_rc = 2;
        break;
      }
      if (!read_exact_fd(cfd, buf, h.blob_len[s])) {
        free(buf);
        fprintf(stderr, "shader_gate: truncated blob at record %u stage %d\n", pipe_count, s);
        parse_rc = 2;
        break;
      }
      sha256_update_chunked(&corpus_sha_ctx, buf, h.blob_len[s]);
      corpus_bytes += h.blob_len[s];
      bidx[s] = blob_pool_intern(&bp, buf, h.blob_len[s]);
      if (bidx[s] < 0) {
        fprintf(stderr, "shader_gate: out of memory interning blob at record %u\n", pipe_count);
        parse_rc = 2;
        break;
      }
    }
    if (parse_rc != 0) break;

    if (pipe_count == pipe_cap) {
      uint32_t nc = pipe_cap ? pipe_cap * 2 : 1024;
      PipeItem *np = realloc(pipes, nc * sizeof(PipeItem));
      if (!np) {
        fprintf(stderr, "shader_gate: out of memory growing pipeline list\n");
        parse_rc = 2;
        break;
      }
      pipes = np;
      pipe_cap = nc;
    }
    pipes[pipe_count].h = h;
    pipes[pipe_count].blob_idx[0] = bidx[0];
    pipes[pipe_count].blob_idx[1] = bidx[1];
    pipes[pipe_count].blob_idx[2] = bidx[2];
    pipes[pipe_count].ps_task_idx = -1;
    pipe_count++;
  }
  close(cfd);

  if (parse_rc != 0 || pipe_count == 0) {
    if (parse_rc == 0) fprintf(stderr, "shader_gate: corpus contains 0 pipeline records\n");
    free(pipes);
    blob_pool_free(&bp);
    return 2;
  }

  uint8_t corpus_dig[32];
  CC_SHA256_Final(corpus_dig, &corpus_sha_ctx);
  char corpus_sha_hex[65];
  hex_encode32(corpus_sha_hex, corpus_dig);

  if (expected_sha[0] && strcmp(expected_sha, corpus_sha_hex) != 0) {
    fprintf(stderr, "shader_gate: corpus SHA-256 mismatch: expected=%s actual=%s\n",
            expected_sha, corpus_sha_hex);
    free(pipes);
    blob_pool_free(&bp);
    return 2;
  }

  // The game's settings, always the same, whatever the environment says.
  const uint32_t base_flags = SHADER_OPT_ENGINE_ABI | SHADER_OPT_FAST_MATH | SHADER_OPT_ENV_RESOLVED;

  // Step 2: Pass 1 (unique CS & PS stage tasks)
  TaskSet ts = {0};
  for (uint32_t i = 0; i < pipe_count; i++) {
    PipeItem *pi = &pipes[i];
    if (pi->h.kind == 2u) {
      ShaderCompileOpts opt = {0};
      opt.flags = base_flags;
      if (task_set_intern(&ts, SHADER_STAGE_COMPUTE, &opt, pi->blob_idx[2], &bp) < 0) {
        fprintf(stderr, "shader_gate: out of memory interning CS task\n");
        task_set_free(&ts); free(pipes); blob_pool_free(&bp); return 2;
      }
    } else if (pi->blob_idx[1] >= 0) {
      uint32_t dsb = is_dual_source_blend(&pi->h.desc) ? SHADER_OPT_DUAL_SOURCE_BLEND : 0u;
      ShaderCompileOpts popt = {0};
      popt.flags = base_flags | SHADER_OPT_COMPACT_ATTRS | dsb;
      popt.target_uint_mask = pi->h.um;
      popt.target_sint_mask = pi->h.sm;
      int32_t tidx = task_set_intern(&ts, SHADER_STAGE_PIXEL, &popt, pi->blob_idx[1], &bp);
      if (tidx < 0) {
        fprintf(stderr, "shader_gate: out of memory interning PS task\n");
        task_set_free(&ts); free(pipes); blob_pool_free(&bp); return 2;
      }
      pi->ps_task_idx = tidx;
    }
  }
  uint32_t pass1_end = ts.count;
  if (!run_translate_range(&ts, &bp, 0, pass1_end, jobs)) {
    task_set_free(&ts); free(pipes); blob_pool_free(&bp); return 2;
  }

  // Step 3: Pass 2 (unique VS & MS stage tasks using reflected PS attr masks)
  for (uint32_t i = 0; i < pipe_count; i++) {
    PipeItem *pi = &pipes[i];
    if (pi->h.kind == 2u) continue;
    // Match wlWorker: if PS exists and was refused/failed, skip paired VS/MS for that pipeline.
    if (pi->ps_task_idx >= 0 && ts.tasks[pi->ps_task_idx].status != TASK_STATUS_OK) continue;

    ShaderCompileOpts vopt = {0};
    vopt.flags = base_flags | SHADER_OPT_COMPACT_ATTRS |
                 (pi->h.want_rect == 2u && pi->h.kind < 2u ? SHADER_OPT_CONSERVATIVE : pi->h.kind || !pi->h.want_rect ? 0u : SHADER_OPT_RECT);
    if (conservative && (pi->h.kind == 1u || (pi->h.kind == 0u && !pi->h.want_rect))) vopt.flags |= SHADER_OPT_CONSERVATIVE;
    if (pi->h.kind == 0u && pi->h.has_vfetch_map) {
      vopt.has_vfetch_map = 1;
      memcpy(vopt.vfetch_slot, pi->h.vfetch_slot, sizeof vopt.vfetch_slot);
      memcpy(vopt.vfetch_instanced, pi->h.vfetch_instanced, sizeof vopt.vfetch_instanced);
      memcpy(vopt.vfetch_step, pi->h.vfetch_step, sizeof vopt.vfetch_step);
    }
    if (pi->ps_task_idx >= 0) {
      const gpuReflect *pr = &ts.tasks[pi->ps_task_idx].reflect;
      vopt.extra_attr_mask   = pr->attr_read_a;
      vopt.extra_attr_l_mask = pr->attr_read_l;
      vopt.extra_attr_h_mask = pr->attr_read_h;
      vopt.attr_width_a      = pr->attr_width_a;
    }
    ShaderStage vst = (pi->h.kind == 1u) ? SHADER_STAGE_MESH : SHADER_STAGE_VERTEX;
    if (task_set_intern(&ts, vst, &vopt, pi->blob_idx[0], &bp) < 0) {
      fprintf(stderr, "shader_gate: out of memory interning VS/MS task\n");
      task_set_free(&ts); free(pipes); blob_pool_free(&bp); return 2;
    }
  }
  if (!run_translate_range(&ts, &bp, pass1_end, ts.count, jobs)) {
    task_set_free(&ts); free(pipes); blob_pool_free(&bp); return 2;
  }
  double translate_wall_sec = now_sec() - t_total0;

  // Sort deterministically by stage_key.
  qsort(ts.tasks, ts.count, sizeof(StageTask), cmp_task_key);

  // Step 4: Tally translation results
  uint32_t n_ok = 0, n_refused = 0, n_failed = 0;
  uint64_t total_msl_bytes = 0;
  for (uint32_t i = 0; i < ts.count; i++) {
    if (ts.tasks[i].status == TASK_STATUS_OK) {
      n_ok++;
      total_msl_bytes += ts.tasks[i].msl_bytes;
    } else if (ts.tasks[i].status == TASK_STATUS_REFUSED) {
      n_refused++;
    } else {
      n_failed++;
    }
  }

  // Step 5: Compare against goldens (msl.sha & rejects.txt)
  GoldenMslRow *g_msl = NULL;
  size_t g_msl_count = 0;
  uint64_t g_total_msl_bytes = 0;
  GoldenRejectRow *g_rej = NULL;
  size_t g_rej_count = 0;

  uint32_t n_changed = 0, n_added = 0, n_removed = 0;
  uint32_t n_rej_added = 0, n_rej_removed = 0, n_rej_changed = 0;
  double growth_pct = 0.0;
  int growth_exceeded = 0;
  StrBuf changed_sb = {0};

  if (!no_golden_check) {
    char msl_path[PATH_MAX], rej_path[PATH_MAX];
    snprintf(msl_path, sizeof msl_path, "%s/msl.sha", golden_dir);
    snprintf(rej_path, sizeof rej_path, "%s/rejects.txt", golden_dir);
    if (!parse_golden_msl(msl_path, &g_msl, &g_msl_count, &g_total_msl_bytes) ||
        !parse_golden_rejects(rej_path, &g_rej, &g_rej_count)) {
      free(g_msl); free(g_rej);
      task_set_free(&ts); free(pipes); blob_pool_free(&bp);
      return 2;
    }

    // Two-pointer merge over sorted current OK tasks vs sorted golden msl.sha.
    size_t gi = 0;
    for (uint32_t ti = 0; ti < ts.count; ti++) {
      StageTask *t = &ts.tasks[ti];
      if (t->status != TASK_STATUS_OK) continue;
      while (gi < g_msl_count && strcmp(g_msl[gi].stage_key, t->stage_key) < 0) {
        char line[256];
        snprintf(line, sizeof line, "removed\t%s\t%s\t%s\n",
                 g_msl[gi].stage_key, stage_name(g_msl[gi].stage), g_msl[gi].msl_sha_hex);
        sb_puts(&changed_sb, line);
        n_removed++;
        gi++;
      }
      if (gi < g_msl_count && strcmp(g_msl[gi].stage_key, t->stage_key) == 0) {
        if (strcmp(g_msl[gi].msl_sha_hex, t->msl_sha_hex) != 0 || g_msl[gi].stage != t->stage) {
          t->is_changed = 1;
          n_changed++;
          char line[320];
          snprintf(line, sizeof line, "changed\t%s\t%s\t%s->%s\n",
                   t->stage_key, stage_name(t->stage), g_msl[gi].msl_sha_hex, t->msl_sha_hex);
          sb_puts(&changed_sb, line);
        }
        gi++;
      } else {
        t->is_added = 1;
        n_added++;
        char line[256];
        snprintf(line, sizeof line, "added\t%s\t%s\t%s\n",
                 t->stage_key, stage_name(t->stage), t->msl_sha_hex);
        sb_puts(&changed_sb, line);
      }
    }
    while (gi < g_msl_count) {
      char line[256];
      snprintf(line, sizeof line, "removed\t%s\t%s\t%s\n",
               g_msl[gi].stage_key, stage_name(g_msl[gi].stage), g_msl[gi].msl_sha_hex);
      sb_puts(&changed_sb, line);
      n_removed++;
      gi++;
    }

    // Two-pointer merge over sorted current REFUSED tasks vs sorted golden rejects.txt.
    size_t ri = 0;
    for (uint32_t ti = 0; ti < ts.count; ti++) {
      StageTask *t = &ts.tasks[ti];
      if (t->status != TASK_STATUS_REFUSED) continue;
      while (ri < g_rej_count &&
             (strcmp(g_rej[ri].stage_key, t->stage_key) < 0 ||
              (strcmp(g_rej[ri].stage_key, t->stage_key) == 0 && g_rej[ri].stage < t->stage))) {
        char line[384];
        snprintf(line, sizeof line, "refusal_removed\t%s\t%s\t%s\n",
                 g_rej[ri].stage_key, stage_name(g_rej[ri].stage), g_rej[ri].reason);
        sb_puts(&changed_sb, line);
        n_rej_removed++;
        ri++;
      }
      if (ri < g_rej_count &&
          strcmp(g_rej[ri].stage_key, t->stage_key) == 0 &&
          g_rej[ri].stage == t->stage) {
        if (strcmp(g_rej[ri].reason, t->reason) != 0) {
          char line[512];
          snprintf(line, sizeof line, "refusal_changed\t%s\t%s\t%s -> %s\n",
                   t->stage_key, stage_name(t->stage), g_rej[ri].reason, t->reason);
          sb_puts(&changed_sb, line);
          n_rej_changed++;
        }
        ri++;
      } else {
        char line[384];
        snprintf(line, sizeof line, "refusal_added\t%s\t%s\t%s\n",
                 t->stage_key, stage_name(t->stage), t->reason);
        sb_puts(&changed_sb, line);
        n_rej_added++;
      }
    }
    while (ri < g_rej_count) {
      char line[384];
      snprintf(line, sizeof line, "refusal_removed\t%s\t%s\t%s\n",
               g_rej[ri].stage_key, stage_name(g_rej[ri].stage), g_rej[ri].reason);
      sb_puts(&changed_sb, line);
      n_rej_removed++;
      ri++;
    }

    if (g_total_msl_bytes > 0) {
      growth_pct = 100.0 * ((double)total_msl_bytes - (double)g_total_msl_bytes) / (double)g_total_msl_bytes;
      if (growth_pct > max_growth_pct + 1e-9) {
        growth_exceeded = 1;
      }
    } else if (total_msl_bytes > 0) {
      growth_pct = 100.0;
      growth_exceeded = 1;
    }
  }

  // Step 6: Optional CPU-only `metal` CLI metallib compilation (--compile)
  uint32_t compile_candidates = 0;
  uint32_t compile_selected = 0;
  uint32_t compile_ok = 0;
  uint32_t compile_failed = 0;
  int compile_truncated = 0;
  uint64_t total_air_bytes = 0;
  uint64_t total_metallib_bytes = 0;
  double compile_wall_sec = 0.0;

  if (mode_compile) {
    uint32_t *cidx = malloc((ts.count ? ts.count : 1) * sizeof(uint32_t));
    if (!cidx) {
      free(changed_sb.data); free(g_msl); free(g_rej);
      task_set_free(&ts); free(pipes); blob_pool_free(&bp);
      return 2;
    }
    for (uint32_t i = 0; i < ts.count; i++) {
      StageTask *t = &ts.tasks[i];
      if (t->status != TASK_STATUS_OK) continue;
      int want = compile_all || no_golden_check || t->is_changed || t->is_added;
      if (!want) continue;
      compile_candidates++;
      if (!compile_all && max_compile > 0 && compile_selected >= max_compile) {
        compile_truncated = 1;
        continue;
      }
      t->need_compile = 1;
      cidx[compile_selected++] = i;
    }
    double ct0 = now_sec();
    if (!run_compile_pool(ts.tasks, &bp, cidx, compile_selected, jobs)) {
      free(cidx); free(changed_sb.data); free(g_msl); free(g_rej);
      task_set_free(&ts); free(pipes); blob_pool_free(&bp);
      return 2;
    }
    compile_wall_sec = now_sec() - ct0;
    for (uint32_t k = 0; k < compile_selected; k++) {
      StageTask *t = &ts.tasks[cidx[k]];
      if (t->compile_failed) compile_failed++;
      else {
        compile_ok++;
        total_air_bytes += t->air_bytes;
        total_metallib_bytes += t->metallib_bytes;
      }
    }
    free(cidx);
  }

  // Step 7: Build canonical msl.sha, rejects.txt, shaders.tsv
  StrBuf msl_sb = {0}, rej_sb = {0}, tsv_sb = {0};
  sb_puts(&msl_sb, "# schema: xnative.shader_msl_sha/1\n");
  sb_puts(&msl_sb, "# stage_key\tstage\tmsl_sha256\tmsl_bytes\n");
  sb_puts(&rej_sb, "# schema: xnative.shader_rejects/1\n");
  sb_puts(&rej_sb, "# stage_key\tstage\treason\n");
  sb_puts(&tsv_sb, "stage_key\tblob_sha256\tstage\tstatus\tmsl_bytes\tair_bytes\tmetallib_bytes\ttranslate_sec\tcompile_sec\tchanged\treason\n");

  for (uint32_t i = 0; i < ts.count; i++) {
    const StageTask *t = &ts.tasks[i];
    const BlobEntry *b = &bp.entries[t->blob_idx];
    const char *st_s = stage_name(t->stage);
    if (t->status == TASK_STATUS_OK) {
      char line[256];
      snprintf(line, sizeof line, "%s\t%s\t%s\t%zu\n", t->stage_key, st_s, t->msl_sha_hex, t->msl_bytes);
      sb_puts(&msl_sb, line);
    } else if (t->status == TASK_STATUS_REFUSED) {
      char line[384];
      snprintf(line, sizeof line, "%s\t%s\t%s\n", t->stage_key, st_s, t->reason);
      sb_puts(&rej_sb, line);
    }
    const char *status_s = (t->status == TASK_STATUS_OK) ? (t->compile_failed ? "compile_failed" : "ok")
                         : (t->status == TASK_STATUS_REFUSED) ? "refused" : "failed";
    const char *chg_s = t->is_changed ? "changed" : t->is_added ? "added" : "same";
    const char *rea_s = t->compile_failed ? t->compile_err : t->reason;
    char tline[640];
    snprintf(tline, sizeof tline, "%s\t%s\t%s\t%s\t%zu\t%zu\t%zu\t%.6f\t%.6f\t%s\t%s\n",
             t->stage_key, b->sha_hex, st_s, status_s,
             t->msl_bytes, t->air_bytes, t->metallib_bytes,
             t->translate_sec, t->compile_sec, chg_s, rea_s[0] ? rea_s : "-");
    sb_puts(&tsv_sb, tline);
  }

  if (msl_sb.oom || rej_sb.oom || tsv_sb.oom || changed_sb.oom) {
    fprintf(stderr, "shader_gate: out of memory building output buffers\n");
    free(msl_sb.data); free(rej_sb.data); free(tsv_sb.data); free(changed_sb.data);
    free(g_msl); free(g_rej); task_set_free(&ts); free(pipes); blob_pool_free(&bp);
    return 2;
  }

  // Step 8: Compute overall verdict
  int text_fail = (!no_golden_check) && (n_changed > 0 || n_added > 0 || n_removed > 0);
  int rejects_fail = (!no_golden_check) && (n_rej_added > 0 || n_rej_removed > 0 || n_rej_changed > 0);
  int translate_fail = (n_failed > 0);
  int compile_gate_fail = mode_compile && (compile_failed > 0 || compile_truncated);
  int growth_fail = (!no_golden_check) && growth_exceeded;
  int gate_failed = (text_fail || rejects_fail || translate_fail || compile_gate_fail || growth_fail);

  double total_wall_sec = now_sec() - t_total0;

  XnShaderFingerprint fp;
  shaderFingerprintFromFlags(base_flags, NULL, mode_compile ? NULL : "", &fp);
  char fp_hex[65];
  shaderFingerprintHex(&fp, fp_hex);

  // Step 9: Write outputs atomically
  if (bless_out) {
    if (translate_fail || compile_failed > 0) {
      fprintf(stderr, "shader_gate: refusing --bless-out when translate_fail=%d or compile_failed=%u\n",
              translate_fail, compile_failed);
      free(msl_sb.data); free(rej_sb.data); free(tsv_sb.data); free(changed_sb.data);
      free(g_msl); free(g_rej); task_set_free(&ts); free(pipes); blob_pool_free(&bp);
      return 1;
    }
    char bm[PATH_MAX], br[PATH_MAX];
    snprintf(bm, sizeof bm, "%s/msl.sha", bless_out);
    snprintf(br, sizeof br, "%s/rejects.txt", bless_out);
    if (!write_file_atomic(bm, msl_sb.data ? msl_sb.data : "", msl_sb.len) ||
        !write_file_atomic(br, rej_sb.data ? rej_sb.data : "", rej_sb.len)) {
      fprintf(stderr, "shader_gate: failed writing blessed goldens into '%s': %s\n", bless_out, strerror(errno));
      free(msl_sb.data); free(rej_sb.data); free(tsv_sb.data); free(changed_sb.data);
      free(g_msl); free(g_rej); task_set_free(&ts); free(pipes); blob_pool_free(&bp);
      return 2;
    }
  }

  if (out_dir) {
    char p_chg[PATH_MAX], p_tsv[PATH_MAX], p_msl[PATH_MAX], p_rej[PATH_MAX], p_sum[PATH_MAX];
    snprintf(p_chg, sizeof p_chg, "%s/changed.txt", out_dir);
    snprintf(p_tsv, sizeof p_tsv, "%s/shaders.tsv", out_dir);
    snprintf(p_msl, sizeof p_msl, "%s/msl.sha.new", out_dir);
    snprintf(p_rej, sizeof p_rej, "%s/rejects.txt.new", out_dir);
    snprintf(p_sum, sizeof p_sum, "%s/summary.json", out_dir);

    StrBuf sum_sb = {0};
    char num[256];
    sb_puts(&sum_sb, "{\n");
    sb_puts(&sum_sb, "  \"schema\": \"xnative.shader_gate.summary/1\",\n");
    sb_puts(&sum_sb, "  \"corpus_path\": "); sb_json_str(&sum_sb, corpus_path); sb_puts(&sum_sb, ",\n");
    sb_puts(&sum_sb, "  \"corpus_sha256\": "); sb_json_str(&sum_sb, corpus_sha_hex); sb_puts(&sum_sb, ",\n");
    snprintf(num, sizeof num, "  \"corpus_bytes\": %llu,\n", (unsigned long long)corpus_bytes); sb_puts(&sum_sb, num);
    snprintf(num, sizeof num, "  \"pipelines\": %u,\n", pipe_count); sb_puts(&sum_sb, num);
    snprintf(num, sizeof num, "  \"unique_blobs\": %u,\n", bp.count); sb_puts(&sum_sb, num);
    snprintf(num, sizeof num, "  \"unique_stages\": %u,\n", ts.count); sb_puts(&sum_sb, num);
    sb_puts(&sum_sb, "  \"gpuc_build_id\": "); sb_json_str(&sum_sb, shaderGpucBuildId()); sb_puts(&sum_sb, ",\n");
    sb_puts(&sum_sb, "  \"fingerprint_hex\": "); sb_json_str(&sum_sb, fp_hex); sb_puts(&sum_sb, ",\n");
    snprintf(num, sizeof num, "  \"jobs\": %u,\n", jobs); sb_puts(&sum_sb, num);
    snprintf(num, sizeof num, "  \"no_golden_check\": %s,\n", no_golden_check ? "true" : "false"); sb_puts(&sum_sb, num);
    snprintf(num, sizeof num, "  \"mode_text\": %s,\n", mode_text ? "true" : "false"); sb_puts(&sum_sb, num);
    snprintf(num, sizeof num, "  \"mode_compile\": %s,\n", mode_compile ? "true" : "false"); sb_puts(&sum_sb, num);
    snprintf(num, sizeof num, "  \"compile_all\": %s,\n", compile_all ? "true" : "false"); sb_puts(&sum_sb, num);
    snprintf(num, sizeof num, "  \"mode_stats\": %s,\n", mode_stats ? "true" : "false"); sb_puts(&sum_sb, num);
    snprintf(num, sizeof num, "  \"stages_ok\": %u,\n", n_ok); sb_puts(&sum_sb, num);
    snprintf(num, sizeof num, "  \"stages_refused\": %u,\n", n_refused); sb_puts(&sum_sb, num);
    snprintf(num, sizeof num, "  \"stages_failed\": %u,\n", n_failed); sb_puts(&sum_sb, num);
    snprintf(num, sizeof num, "  \"golden_msl_count\": %zu,\n", g_msl_count); sb_puts(&sum_sb, num);
    snprintf(num, sizeof num, "  \"golden_rejects_count\": %zu,\n", g_rej_count); sb_puts(&sum_sb, num);
    snprintf(num, sizeof num, "  \"changed\": %u,\n", n_changed); sb_puts(&sum_sb, num);
    snprintf(num, sizeof num, "  \"added\": %u,\n", n_added); sb_puts(&sum_sb, num);
    snprintf(num, sizeof num, "  \"removed\": %u,\n", n_removed); sb_puts(&sum_sb, num);
    snprintf(num, sizeof num, "  \"refusal_added\": %u,\n", n_rej_added); sb_puts(&sum_sb, num);
    snprintf(num, sizeof num, "  \"refusal_removed\": %u,\n", n_rej_removed); sb_puts(&sum_sb, num);
    snprintf(num, sizeof num, "  \"refusal_changed\": %u,\n", n_rej_changed); sb_puts(&sum_sb, num);
    snprintf(num, sizeof num, "  \"total_msl_bytes\": %llu,\n", (unsigned long long)total_msl_bytes); sb_puts(&sum_sb, num);
    snprintf(num, sizeof num, "  \"golden_total_msl_bytes\": %llu,\n", (unsigned long long)g_total_msl_bytes); sb_puts(&sum_sb, num);
    snprintf(num, sizeof num, "  \"msl_growth_pct\": %.6f,\n", growth_pct); sb_puts(&sum_sb, num);
    snprintf(num, sizeof num, "  \"max_growth_pct\": %.6f,\n", max_growth_pct); sb_puts(&sum_sb, num);
    snprintf(num, sizeof num, "  \"growth_exceeded\": %s,\n", growth_exceeded ? "true" : "false"); sb_puts(&sum_sb, num);
    snprintf(num, sizeof num, "  \"compile_candidates\": %u,\n", compile_candidates); sb_puts(&sum_sb, num);
    snprintf(num, sizeof num, "  \"compile_selected\": %u,\n", compile_selected); sb_puts(&sum_sb, num);
    snprintf(num, sizeof num, "  \"compile_ok\": %u,\n", compile_ok); sb_puts(&sum_sb, num);
    snprintf(num, sizeof num, "  \"compile_failed\": %u,\n", compile_failed); sb_puts(&sum_sb, num);
    snprintf(num, sizeof num, "  \"compile_max\": %u,\n", max_compile); sb_puts(&sum_sb, num);
    snprintf(num, sizeof num, "  \"compile_truncated\": %s,\n", compile_truncated ? "true" : "false"); sb_puts(&sum_sb, num);
    snprintf(num, sizeof num, "  \"total_air_bytes\": %llu,\n", (unsigned long long)total_air_bytes); sb_puts(&sum_sb, num);
    snprintf(num, sizeof num, "  \"total_metallib_bytes\": %llu,\n", (unsigned long long)total_metallib_bytes); sb_puts(&sum_sb, num);
    snprintf(num, sizeof num, "  \"translate_sec\": %.3f,\n", translate_wall_sec); sb_puts(&sum_sb, num);
    snprintf(num, sizeof num, "  \"compile_sec\": %.3f,\n", compile_wall_sec); sb_puts(&sum_sb, num);
    snprintf(num, sizeof num, "  \"elapsed_sec\": %.3f,\n", total_wall_sec); sb_puts(&sum_sb, num);
    snprintf(num, sizeof num, "  \"verdict\": \"%s\"\n", gate_failed ? "fail" : "pass"); sb_puts(&sum_sb, num);
    sb_puts(&sum_sb, "}\n");

    if (sum_sb.oom ||
        !write_file_atomic(p_chg, changed_sb.data ? changed_sb.data : "", changed_sb.len) ||
        !write_file_atomic(p_tsv, tsv_sb.data ? tsv_sb.data : "", tsv_sb.len) ||
        !write_file_atomic(p_msl, msl_sb.data ? msl_sb.data : "", msl_sb.len) ||
        !write_file_atomic(p_rej, rej_sb.data ? rej_sb.data : "", rej_sb.len) ||
        !write_file_atomic(p_sum, sum_sb.data ? sum_sb.data : "", sum_sb.len)) {
      fprintf(stderr, "shader_gate: failed writing outputs into '%s': %s\n", out_dir, strerror(errno));
      free(sum_sb.data); free(msl_sb.data); free(rej_sb.data); free(tsv_sb.data); free(changed_sb.data);
      free(g_msl); free(g_rej); task_set_free(&ts); free(pipes); blob_pool_free(&bp);
      return 2;
    }
    free(sum_sb.data);
  }

  printf("shader_gate: %s pipes=%u blobs=%u stages=%u (ok=%u refused=%u failed=%u) "
         "diff=(changed=%u added=%u removed=%u rej_add=%u rej_rem=%u rej_chg=%u) "
         "msl_bytes=%llu growth=%+.3f%% (limit=+%.2f%%) "
         "compile=(sel=%u/%u ok=%u fail=%u trunc=%d air=%llu lib=%llu) "
         "wall=%.2fs (translate=%.2fs compile=%.2fs)\n",
         gate_failed ? "FAIL" : "PASS",
         pipe_count, bp.count, ts.count, n_ok, n_refused, n_failed,
         n_changed, n_added, n_removed, n_rej_added, n_rej_removed, n_rej_changed,
         (unsigned long long)total_msl_bytes, growth_pct, max_growth_pct,
         compile_selected, compile_candidates, compile_ok, compile_failed, compile_truncated,
         (unsigned long long)total_air_bytes, (unsigned long long)total_metallib_bytes,
         total_wall_sec, translate_wall_sec, compile_wall_sec);

  free(msl_sb.data);
  free(rej_sb.data);
  free(tsv_sb.data);
  free(changed_sb.data);
  free(g_msl);
  free(g_rej);
  task_set_free(&ts);
  free(pipes);
  blob_pool_free(&bp);
  return gate_failed ? 1 : 0;
}
