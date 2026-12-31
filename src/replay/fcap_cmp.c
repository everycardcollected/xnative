// fcap_cmp.c: compares the output hashes of two runs, reads the unstable.txt allowlist, checks live anchors and scans replay/exec logs
// (fcap_cmp.h).
#define _DARWIN_C_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "fcap_cmp.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static FcapStatus setErr(FcapErr *err, FcapStatus st, const char *fmt, ...) {
  if (err) {
    err->status = st;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err->what, sizeof(err->what), fmt, ap);
    va_end(ap);
  }
  return st;
}

static FcapCmpReason failReport(FcapCmpReport *rep, FcapCmpReason reason,
                                const FcapOpId *op_id, const char *fmt, ...) {
  if (rep) {
    rep->reason = reason;
    if (op_id) {
      rep->has_first_op_id = 1;
      rep->first_op_id = *op_id;
    } else {
      rep->has_first_op_id = 0;
      memset(&rep->first_op_id, 0, sizeof(rep->first_op_id));
    }
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(rep->detail, sizeof(rep->detail), fmt, ap);
    va_end(ap);
  }
  return reason;
}

const char *fcapOutKindName(FcapOutKind k) {
  switch (k) {
    case FCAP_OUT_COLOR:    return "color";
    case FCAP_OUT_DEPTH:    return "depth";
    case FCAP_OUT_TEX_UAV:  return "tex_uav";
    case FCAP_OUT_BUF:      return "buf";
    case FCAP_OUT_INDIRECT: return "indirect";
    case FCAP_OUT_PRESENT:  return "present";
    case FCAP_OUT_LABEL:    return "label";
    default:                return "unknown";
  }
}

int fcapOutKindParse(const char *s, FcapOutKind *out) {
  if (!s || !out) return 0;
  if (strcmp(s, "color") == 0)         { *out = FCAP_OUT_COLOR;    return 1; }
  if (strcmp(s, "depth") == 0)         { *out = FCAP_OUT_DEPTH;    return 1; }
  if (strcmp(s, "tex_uav") == 0)       { *out = FCAP_OUT_TEX_UAV;  return 1; }
  if (strcmp(s, "buf") == 0)           { *out = FCAP_OUT_BUF;      return 1; }
  if (strcmp(s, "indirect") == 0)      { *out = FCAP_OUT_INDIRECT; return 1; }
  if (strcmp(s, "present") == 0)       { *out = FCAP_OUT_PRESENT;  return 1; }
  if (strcmp(s, "label") == 0)         { *out = FCAP_OUT_LABEL;    return 1; }
  return 0;
}

const char *fcapOutStatusName(FcapOutStatus s) {
  switch (s) {
    case FCAP_OUT_OK:        return "ok";
    case FCAP_OUT_UNCHECKED: return "unchecked";
    default:                 return "unknown";
  }
}

int fcapOutStatusParse(const char *s, FcapOutStatus *out) {
  if (!s || !out) return 0;
  if (strcmp(s, "ok") == 0)        { *out = FCAP_OUT_OK;        return 1; }
  if (strcmp(s, "unchecked") == 0) { *out = FCAP_OUT_UNCHECKED; return 1; }
  return 0;
}

const char *fcapCmpReasonName(FcapCmpReason r) {
  switch (r) {
    case FCAP_CMP_PASS:                return "PASS";
    case FCAP_CMP_RUNTIME_ERROR:       return "RUNTIME_ERROR";
    case FCAP_CMP_SYNTAX:              return "SYNTAX";
    case FCAP_CMP_MISSING_ID:          return "MISSING_ID";
    case FCAP_CMP_EXTRA_ID:            return "EXTRA_ID";
    case FCAP_CMP_COUNT_MISMATCH:      return "COUNT_MISMATCH";
    case FCAP_CMP_REORDERED_ID:        return "REORDERED_ID";
    case FCAP_CMP_COVERAGE_REGRESSION: return "COVERAGE_REGRESSION";
    case FCAP_CMP_UNCHECKED_WRITE:     return "UNCHECKED_WRITE";
    case FCAP_CMP_SIZE_MISMATCH:       return "SIZE_MISMATCH";
    case FCAP_CMP_HASH_MISMATCH:       return "HASH_MISMATCH";
    case FCAP_CMP_ANCHOR_MISMATCH:     return "ANCHOR_MISMATCH";
    case FCAP_CMP_LOG_ERROR:           return "LOG_ERROR";
    default:                           return "UNKNOWN";
  }
}

static int checkTsvToken(const char *s, size_t cap, int allow_empty) {
  const char *nul = (const char *)memchr(s, '\0', cap);
  if (!nul) return 0;
  size_t len = (size_t)(nul - s);
  if (len == 0) return allow_empty;
  for (size_t i = 0; i < len; i++) {
    unsigned char c = (unsigned char)s[i];
    if (c < 0x20u || c > 0x7eu) return 0; // rejects \t, \r, \n, NUL, controls
  }
  return 1;
}

static int parseU64Strict(const char *s, uint64_t max_val, uint64_t *out) {
  if (!s || *s < '0' || *s > '9') return 0;
  uint64_t v = 0;
  while (*s) {
    if (*s < '0' || *s > '9') return 0;
    uint64_t d = (uint64_t)(*s - '0');
    if (v > (max_val - d) / 10u) return 0;
    v = v * 10u + d;
    s++;
  }
  *out = v;
  return 1;
}

static int parseU32Strict(const char *s, uint32_t *out) {
  uint64_t v = 0;
  if (!parseU64Strict(s, UINT32_MAX, &v)) return 0;
  *out = (uint32_t)v;
  return 1;
}

void fcapRunInit(FcapRun *run) {
  if (!run) return;
  memset(run, 0, sizeof(*run));
}

void fcapRunFree(FcapRun *run) {
  if (!run) return;
  free(run->recs);
  memset(run, 0, sizeof(*run));
}

static FcapStatus validateOutRec(const FcapOutRec *rec, FcapErr *err) {
  if (!rec) return setErr(err, FCAP_E_BAD_ARG, "null FcapOutRec");
  if (rec->kind < FCAP_OUT_COLOR || rec->kind > FCAP_OUT_LABEL) {
    return setErr(err, FCAP_E_SYNTAX, "invalid FcapOutKind %d", (int)rec->kind);
  }
  if (rec->status != FCAP_OUT_OK && rec->status != FCAP_OUT_UNCHECKED) {
    return setErr(err, FCAP_E_SYNTAX, "invalid FcapOutStatus %d", (int)rec->status);
  }
  if (!checkTsvToken(rec->resource, sizeof(rec->resource), 0)) {
    return setErr(err, FCAP_E_SYNTAX, "invalid resource field");
  }
  if (!checkTsvToken(rec->sub, sizeof(rec->sub), 0)) {
    return setErr(err, FCAP_E_SYNTAX, "invalid sub field");
  }
  if (!checkTsvToken(rec->label, sizeof(rec->label), 1)) {
    return setErr(err, FCAP_E_SYNTAX, "invalid label field");
  }
  return FCAP_OK;
}

FcapStatus fcapRunAppend(FcapRun *run, const FcapOutRec *rec, FcapErr *err) {
  if (!run || !rec) return setErr(err, FCAP_E_BAD_ARG, "null arg to fcapRunAppend");
  FcapStatus st = validateOutRec(rec, err);
  if (st != FCAP_OK) return st;
  if (run->count == run->cap) {
    size_t ncap = run->cap ? run->cap * 2u : 64u;
    if (ncap < run->cap || ncap > SIZE_MAX / sizeof(FcapOutRec)) {
      return setErr(err, FCAP_E_NOMEM, "run capacity overflow");
    }
    FcapOutRec *nr = (FcapOutRec *)realloc(run->recs, ncap * sizeof(FcapOutRec));
    if (!nr) return setErr(err, FCAP_E_NOMEM, "out of memory growing FcapRun");
    run->recs = nr;
    run->cap = ncap;
  }
  run->recs[run->count++] = *rec;
  return FCAP_OK;
}

// Keys, shared by writer, parser and comparator.

static _Atomic uint64_t g_tsv_tmp_nonce = 0;

static int cmpOpId(const FcapOpId *a, const FcapOpId *b) {
  if (a->queue != b->queue) return a->queue < b->queue ? -1 : 1;
  if (a->submission != b->submission) return a->submission < b->submission ? -1 : 1;
  if (a->list_ord != b->list_ord) return a->list_ord < b->list_ord ? -1 : 1;
  if (a->op_ord != b->op_ord) return a->op_ord < b->op_ord ? -1 : 1;
  return 0;
}

static int cmpOutKey(const FcapOutRec *a, const FcapOutRec *b) {
  int c = cmpOpId(&a->op_id, &b->op_id);
  if (c != 0) return c;
  if (a->kind != b->kind) return a->kind < b->kind ? -1 : 1;
  c = strcmp(a->resource, b->resource);
  if (c != 0) return c;
  return strcmp(a->sub, b->sub);
}

typedef struct {
  const FcapOutRec *rec;
  size_t orig_idx;
} KeyRef;

static int cmpKeyRef(const void *pa, const void *pb) {
  const KeyRef *a = (const KeyRef *)pa;
  const KeyRef *b = (const KeyRef *)pb;
  int c = cmpOutKey(a->rec, b->rec);
  if (c != 0) return c;
  return a->orig_idx < b->orig_idx ? -1 : (a->orig_idx > b->orig_idx ? 1 : 0);
}

static FcapStatus checkRunUniqueKeys(const FcapRun *run, FcapErr *err) {
  if (!run || run->count < 2) return FCAP_OK;
  KeyRef *kr = (KeyRef *)malloc(run->count * sizeof(KeyRef));
  if (!kr) return setErr(err, FCAP_E_NOMEM, "oom checking duplicate keys");
  for (size_t i = 0; i < run->count; i++) {
    kr[i].rec = &run->recs[i];
    kr[i].orig_idx = i;
  }
  qsort(kr, run->count, sizeof(KeyRef), cmpKeyRef);
  FcapStatus st = FCAP_OK;
  for (size_t i = 1; i < run->count; i++) {
    if (cmpOutKey(kr[i - 1].rec, kr[i].rec) == 0) {
      char oid[64];
      fcapOpIdFormat(&kr[i].rec->op_id, oid, sizeof(oid));
      st = setErr(err, FCAP_E_SYNTAX, "duplicate output key: %s %s %s %s",
                  oid, fcapOutKindName(kr[i].rec->kind), kr[i].rec->resource, kr[i].rec->sub);
      break;
    }
  }
  free(kr);
  return st;
}

static FcapStatus fsyncParentDir(const char *path, FcapErr *err) {
  char dir[PATH_MAX];
  const char *slash = strrchr(path, '/');
  if (!slash) {
    snprintf(dir, sizeof(dir), ".");
  } else if (slash == path) {
    snprintf(dir, sizeof(dir), "/");
  } else {
    size_t dlen = (size_t)(slash - path);
    if (dlen >= sizeof(dir)) return setErr(err, FCAP_E_BAD_ARG, "parent dir path too long");
    memcpy(dir, path, dlen);
    dir[dlen] = '\0';
  }
  int dfd = open(dir, O_RDONLY);
  if (dfd < 0) return setErr(err, FCAP_E_IO, "open parent dir %s: %s", dir, strerror(errno));
  int ferr = 0;
  while (fsync(dfd) != 0) {
    if (errno == EINTR) continue;
    ferr = errno;
    break;
  }
  int cerr = (close(dfd) != 0) ? errno : 0;
  if (ferr != 0) return setErr(err, FCAP_E_IO, "fsync parent dir %s: %s", dir, strerror(ferr));
  if (cerr != 0) return setErr(err, FCAP_E_IO, "close parent dir %s: %s", dir, strerror(cerr));
  return FCAP_OK;
}

FcapStatus fcapRunWriteTsv(const char *path, const FcapRun *run, FcapErr *err) {
  if (!path || !path[0] || !run) return setErr(err, FCAP_E_BAD_ARG, "null arg to fcapRunWriteTsv");
  if (!checkTsvToken(run->meta.fingerprint, sizeof(run->meta.fingerprint), 1)) {
    return setErr(err, FCAP_E_SYNTAX, "invalid meta.fingerprint");
  }
  // Validate every row (incl. NUL-termination of resource/sub) before checkRunUniqueKeys calls strcmp.
  for (size_t i = 0; i < run->count; i++) {
    FcapStatus vst = validateOutRec(&run->recs[i], err);
    if (vst != FCAP_OK) return vst;
  }
  FcapStatus ust = checkRunUniqueKeys(run, err);
  if (ust != FCAP_OK) return ust;

  uint64_t nonce = atomic_fetch_add_explicit(&g_tsv_tmp_nonce, 1u, memory_order_relaxed) + 1u;
  char tmp[PATH_MAX];
  int tn = snprintf(tmp, sizeof(tmp), "%s.tmp.%ld.%llu",
                    path, (long)getpid(), (unsigned long long)nonce);
  if (tn <= 0 || (size_t)tn >= sizeof(tmp)) {
    return setErr(err, FCAP_E_BAD_ARG, "path too long for %s", path);
  }
  struct stat dst_st;
  if (lstat(path, &dst_st) == 0 && S_ISLNK(dst_st.st_mode)) {
    return setErr(err, FCAP_E_IO, "refusing to overwrite symlink %s", path);
  }
  int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0644);
  if (fd < 0) return setErr(err, FCAP_E_IO, "open %s: %s", tmp, strerror(errno));
  FILE *fp = fdopen(fd, "w");
  if (!fp) {
    int e = errno;
    close(fd);
    unlink(tmp);
    return setErr(err, FCAP_E_IO, "fdopen %s: %s", tmp, strerror(e));
  }

  int werr = 0;
  werr |= (fprintf(fp, "# fcap_hashes version=1\n") < 0);
  werr |= (fprintf(fp, "# meta fingerprint=%s\n",
                   run->meta.fingerprint[0] ? run->meta.fingerprint : "unknown") < 0);
  werr |= (fprintf(fp, "# meta device_error=%u\n", run->meta.device_error) < 0);
  werr |= (fprintf(fp, "# meta not_idle=%u\n", run->meta.not_idle) < 0);
  werr |= (fprintf(fp, "# meta descriptor_faults=%u\n", run->meta.descriptor_faults) < 0);
  werr |= (fprintf(fp, "# meta dropped_ops=%u\n", run->meta.dropped_ops) < 0);
  werr |= (fprintf(fp, "# meta unsupported_records=%u\n", run->meta.unsupported_records) < 0);
  werr |= (fprintf(fp, "# meta unknown_objects=%u\n", run->meta.unknown_objects) < 0);
  werr |= (fprintf(fp, "# columns op_id\tkind\tresource\tsub\tstatus\tbytes\tsha256\tlabel\n") < 0);

  for (size_t i = 0; i < run->count && !werr; i++) {
    const FcapOutRec *r = &run->recs[i];
    FcapStatus vst = validateOutRec(r, err);
    if (vst != FCAP_OK) {
      fclose(fp);
      unlink(tmp);
      return vst;
    }
    char oid[64], hex[65];
    if (!fcapOpIdFormat(&r->op_id, oid, sizeof(oid))) {
      fclose(fp);
      unlink(tmp);
      return setErr(err, FCAP_E_SYNTAX, "failed formatting op_id");
    }
    fcapHashHex(&r->sha256, hex);
    werr |= (fprintf(fp, "%s\t%s\t%s\t%s\t%s\t%llu\t%s\t%s\n",
                     oid, fcapOutKindName(r->kind), r->resource, r->sub,
                     fcapOutStatusName(r->status), (unsigned long long)r->bytes,
                     hex, r->label) < 0);
  }

  if (fflush(fp) != 0 || ferror(fp)) werr = 1;
  if (!werr) {
    while (fsync(fileno(fp)) != 0) {
      if (errno == EINTR) continue;
      werr = 1;
      break;
    }
  }
  if (fclose(fp) != 0) werr = 1;
  if (werr) {
    unlink(tmp);
    return setErr(err, FCAP_E_IO, "write/fsync %s failed", tmp);
  }
  if (lstat(path, &dst_st) == 0 && S_ISLNK(dst_st.st_mode)) {
    unlink(tmp);
    return setErr(err, FCAP_E_IO, "refusing to rename over symlink %s", path);
  }
  if (rename(tmp, path) != 0) {
    unlink(tmp);
    return setErr(err, FCAP_E_IO, "rename %s -> %s: %s", tmp, path, strerror(errno));
  }
  return fsyncParentDir(path, err);
}

static int splitTabs(char *line, char **cols, int max_cols) {
  int n = 0;
  char *p = line;
  while (n < max_cols) {
    cols[n++] = p;
    char *tab = strchr(p, '\t');
    if (!tab) break;
    *tab = '\0';
    p = tab + 1;
    if (n == max_cols) return -1; // too many columns
  }
  return n;
}

static FcapStatus readWholeFile(const char *path, char **out_buf, size_t *out_len, FcapErr *err) {
  *out_buf = NULL;
  *out_len = 0;
  struct stat lst;
  if (lstat(path, &lst) != 0) return setErr(err, FCAP_E_IO, "lstat %s: %s", path, strerror(errno));
  if (!S_ISREG(lst.st_mode)) {
    return setErr(err, FCAP_E_IO, "%s is not a regular file", path);
  }
  int fd = open(path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW);
  if (fd < 0) return setErr(err, FCAP_E_IO, "open %s: %s", path, strerror(errno));
  struct stat st;
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
      st.st_dev != lst.st_dev || st.st_ino != lst.st_ino) {
    setErr(err, FCAP_E_IO, "%s is not a regular file", path);
    close(fd);
    return FCAP_E_IO;
  }
  if (st.st_size < 0 || (uint64_t)st.st_size > 128u * 1024u * 1024u) {
    setErr(err, FCAP_E_SYNTAX, "%s size %lld out of range", path, (long long)st.st_size);
    close(fd);
    return FCAP_E_SYNTAX;
  }
  size_t sz = (size_t)st.st_size;
  char *buf = (char *)malloc(sz + 1u);
  if (!buf) {
    close(fd);
    return setErr(err, FCAP_E_NOMEM, "out of memory reading %s", path);
  }
  size_t got = 0;
  while (got < sz) {
    ssize_t r = read(fd, buf + got, sz - got);
    if (r < 0) {
      if (errno == EINTR) continue;
      setErr(err, FCAP_E_IO, "read %s: %s", path, strerror(errno));
      free(buf);
      close(fd);
      return FCAP_E_IO;
    }
    if (r == 0) break;
    got += (size_t)r;
  }
  close(fd);
  buf[got] = '\0';
  *out_buf = buf;
  *out_len = got;
  return FCAP_OK;
}

FcapStatus fcapRunParseTsv(const char *text, size_t len, FcapRun *out, FcapErr *err) {
  if (!text || !out) return setErr(err, FCAP_E_BAD_ARG, "null arg to fcapRunParseTsv");
  fcapRunInit(out);
  if (memchr(text, '\0', len) != NULL) {
    return setErr(err, FCAP_E_SYNTAX, "embedded NUL byte in hashes.tsv");
  }

  int saw_version = 0;
  int saw_columns = 0;
  unsigned seen_meta_mask = 0;
  size_t pos = 0;
  size_t lineno = 0;
  char *line_buf = NULL;
  size_t line_cap = 0;
  FcapStatus st = FCAP_OK;

  while (pos < len) {
    lineno++;
    size_t start = pos;
    while (pos < len && text[pos] != '\n') pos++;
    size_t l = pos - start;
    if (pos < len && text[pos] == '\n') pos++;
    if (l > 0 && text[start + l - 1] == '\r') l--;
    if (l == 0) {
      st = setErr(err, FCAP_E_SYNTAX, "hashes.tsv line %zu: unexpected blank line", lineno);
      break;
    }

    if (l + 1 > line_cap) {
      size_t ncap = l + 64u;
      char *nb = (char *)realloc(line_buf, ncap);
      if (!nb) { st = setErr(err, FCAP_E_NOMEM, "oom parsing TSV"); break; }
      line_buf = nb;
      line_cap = ncap;
    }
    memcpy(line_buf, text + start, l);
    line_buf[l] = '\0';

    if (line_buf[0] == '#') {
      if (strcmp(line_buf, "# fcap_hashes version=1") == 0) {
        if (saw_version || seen_meta_mask != 0 || saw_columns || out->count > 0) {
          st = setErr(err, FCAP_E_SYNTAX, "duplicate or misplaced hashes.tsv version header at line %zu", lineno);
          break;
        }
        saw_version = 1;
      } else if (strncmp(line_buf, "# fcap_hashes version=", 22) == 0) {
        st = setErr(err, FCAP_E_VERSION, "unsupported hashes.tsv header at line %zu: %s", lineno, line_buf);
        break;
      } else if (strncmp(line_buf, "# meta ", 7) == 0) {
        if (!saw_version) {
          st = setErr(err, FCAP_E_SYNTAX, "# meta before '# fcap_hashes version=1' at line %zu", lineno);
          break;
        }
        if (out->count > 0 || saw_columns) {
          st = setErr(err, FCAP_E_SYNTAX, "misplaced # meta after columns/data at line %zu", lineno);
          break;
        }
        const char *kv = line_buf + 7;
        const char *eq = strchr(kv, '=');
        if (!eq) {
          st = setErr(err, FCAP_E_SYNTAX, "malformed # meta at line %zu", lineno);
          break;
        }
        size_t klen = (size_t)(eq - kv);
        const char *val = eq + 1;
        unsigned bit = 0;
        if (klen == 11 && memcmp(kv, "fingerprint", 11) == 0) {
          bit = 1u << 0;
          if (seen_meta_mask & bit) {
            st = setErr(err, FCAP_E_SYNTAX, "duplicate # meta fingerprint at line %zu", lineno);
            break;
          }
          if (strlen(val) >= sizeof(out->meta.fingerprint) ||
              !checkTsvToken(val, strlen(val) + 1, 1)) {
            st = setErr(err, FCAP_E_SYNTAX, "invalid meta fingerprint at line %zu", lineno);
            break;
          }
          snprintf(out->meta.fingerprint, sizeof(out->meta.fingerprint), "%s", val);
        } else if (klen == 12 && memcmp(kv, "device_error", 12) == 0) {
          bit = 1u << 1;
          if ((seen_meta_mask & bit) || !parseU32Strict(val, &out->meta.device_error)) {
            st = setErr(err, FCAP_E_SYNTAX, "duplicate or invalid meta device_error at line %zu", lineno);
            break;
          }
        } else if (klen == 8 && memcmp(kv, "not_idle", 8) == 0) {
          bit = 1u << 2;
          if ((seen_meta_mask & bit) || !parseU32Strict(val, &out->meta.not_idle)) {
            st = setErr(err, FCAP_E_SYNTAX, "duplicate or invalid meta not_idle at line %zu", lineno);
            break;
          }
        } else if (klen == 17 && memcmp(kv, "descriptor_faults", 17) == 0) {
          bit = 1u << 3;
          if ((seen_meta_mask & bit) || !parseU32Strict(val, &out->meta.descriptor_faults)) {
            st = setErr(err, FCAP_E_SYNTAX, "duplicate or invalid meta descriptor_faults at line %zu", lineno);
            break;
          }
        } else if (klen == 11 && memcmp(kv, "dropped_ops", 11) == 0) {
          bit = 1u << 4;
          if ((seen_meta_mask & bit) || !parseU32Strict(val, &out->meta.dropped_ops)) {
            st = setErr(err, FCAP_E_SYNTAX, "duplicate or invalid meta dropped_ops at line %zu", lineno);
            break;
          }
        } else if (klen == 19 && memcmp(kv, "unsupported_records", 19) == 0) {
          bit = 1u << 5;
          if ((seen_meta_mask & bit) || !parseU32Strict(val, &out->meta.unsupported_records)) {
            st = setErr(err, FCAP_E_SYNTAX, "duplicate or invalid meta unsupported_records at line %zu", lineno);
            break;
          }
        } else if (klen == 15 && memcmp(kv, "unknown_objects", 15) == 0) {
          bit = 1u << 6;
          if ((seen_meta_mask & bit) || !parseU32Strict(val, &out->meta.unknown_objects)) {
            st = setErr(err, FCAP_E_SYNTAX, "duplicate or invalid meta unknown_objects at line %zu", lineno);
            break;
          }
        } else {
          st = setErr(err, FCAP_E_UNSUPPORTED, "unknown # meta key at line %zu", lineno);
          break;
        }
        seen_meta_mask |= bit;
      } else if (strcmp(line_buf, "# columns op_id\tkind\tresource\tsub\tstatus\tbytes\tsha256\tlabel") == 0) {
        if (!saw_version || saw_columns || out->count > 0) {
          st = setErr(err, FCAP_E_SYNTAX, "duplicate or misplaced # columns header at line %zu", lineno);
          break;
        }
        saw_columns = 1;
      } else {
        st = setErr(err, FCAP_E_SYNTAX, "unknown directive/comment line at line %zu", lineno);
        break;
      }
      continue;
    }

    if (!saw_version) {
      st = setErr(err, FCAP_E_SYNTAX, "hashes.tsv missing '# fcap_hashes version=1' header before line %zu", lineno);
      break;
    }
    if (seen_meta_mask != 0x7fu) {
      st = setErr(err, FCAP_E_SYNTAX,
                  "hashes.tsv incomplete # meta block before data line %zu (mask=0x%x, expected 0x7f)",
                  lineno, seen_meta_mask);
      break;
    }

    char *cols[8];
    int nc = splitTabs(line_buf, cols, 8);
    if (nc != 8) {
      st = setErr(err, FCAP_E_SYNTAX, "hashes.tsv line %zu: expected 8 tab-separated columns", lineno);
      break;
    }

    FcapOutRec rec;
    memset(&rec, 0, sizeof(rec));
    if (!fcapOpIdParse(cols[0], &rec.op_id)) {
      st = setErr(err, FCAP_E_SYNTAX, "hashes.tsv line %zu: invalid op_id '%s'", lineno, cols[0]);
      break;
    }
    if (!fcapOutKindParse(cols[1], &rec.kind)) {
      st = setErr(err, FCAP_E_SYNTAX, "hashes.tsv line %zu: invalid kind '%s'", lineno, cols[1]);
      break;
    }
    if (strlen(cols[2]) == 0 || strlen(cols[2]) >= sizeof(rec.resource)) {
      st = setErr(err, FCAP_E_SYNTAX, "hashes.tsv line %zu: invalid resource", lineno);
      break;
    }
    snprintf(rec.resource, sizeof(rec.resource), "%s", cols[2]);
    if (strlen(cols[3]) == 0 || strlen(cols[3]) >= sizeof(rec.sub)) {
      st = setErr(err, FCAP_E_SYNTAX, "hashes.tsv line %zu: invalid sub", lineno);
      break;
    }
    snprintf(rec.sub, sizeof(rec.sub), "%s", cols[3]);
    if (!fcapOutStatusParse(cols[4], &rec.status)) {
      st = setErr(err, FCAP_E_SYNTAX, "hashes.tsv line %zu: invalid status '%s'", lineno, cols[4]);
      break;
    }
    if (!parseU64Strict(cols[5], UINT64_MAX, &rec.bytes)) {
      st = setErr(err, FCAP_E_SYNTAX, "hashes.tsv line %zu: invalid bytes '%s'", lineno, cols[5]);
      break;
    }
    if (!fcapHashParseHex(cols[6], strlen(cols[6]), &rec.sha256)) {
      st = setErr(err, FCAP_E_SYNTAX, "hashes.tsv line %zu: invalid sha256", lineno);
      break;
    }
    if (strlen(cols[7]) >= sizeof(rec.label)) {
      st = setErr(err, FCAP_E_SYNTAX, "hashes.tsv line %zu: label too long", lineno);
      break;
    }
    snprintf(rec.label, sizeof(rec.label), "%s", cols[7]);

    st = fcapRunAppend(out, &rec, err);
    if (st != FCAP_OK) break;
  }

  free(line_buf);
  if (st == FCAP_OK && !saw_version) {
    st = setErr(err, FCAP_E_SYNTAX, "hashes.tsv missing '# fcap_hashes version=1' header");
  }
  if (st == FCAP_OK && seen_meta_mask != 0x7fu) {
    st = setErr(err, FCAP_E_SYNTAX, "hashes.tsv missing required # meta keys (mask=0x%x, expected 0x7f)",
                seen_meta_mask);
  }
  if (st == FCAP_OK) {
    st = checkRunUniqueKeys(out, err);
  }
  if (st != FCAP_OK) fcapRunFree(out);
  return st;
}

FcapStatus fcapRunReadTsv(const char *path, FcapRun *out, FcapErr *err) {
  if (!path || !out) return setErr(err, FCAP_E_BAD_ARG, "null arg to fcapRunReadTsv");
  char *buf = NULL;
  size_t len = 0;
  FcapStatus st = readWholeFile(path, &buf, &len, err);
  if (st != FCAP_OK) return st;
  st = fcapRunParseTsv(buf, len, out, err);
  free(buf);
  return st;
}

void fcapUnstableInit(FcapUnstableList *list) {
  if (!list) return;
  memset(list, 0, sizeof(*list));
}

void fcapUnstableFree(FcapUnstableList *list) {
  if (!list) return;
  free(list->entries);
  memset(list, 0, sizeof(*list));
}

static int isBlankOrWhitespace(const char *s) {
  while (*s) {
    if (!isspace((unsigned char)*s)) return 0;
    s++;
  }
  return 1;
}

FcapStatus fcapUnstableParse(const char *text, size_t len, FcapUnstableList *out, FcapErr *err) {
  if (!text || !out) return setErr(err, FCAP_E_BAD_ARG, "null arg to fcapUnstableParse");
  fcapUnstableInit(out);
  if (memchr(text, '\0', len) != NULL) {
    return setErr(err, FCAP_E_SYNTAX, "embedded NUL byte in unstable.txt");
  }

  size_t pos = 0;
  size_t lineno = 0;
  char *line_buf = NULL;
  size_t line_cap = 0;
  FcapStatus st = FCAP_OK;

  while (pos < len) {
    lineno++;
    size_t start = pos;
    while (pos < len && text[pos] != '\n') pos++;
    size_t l = pos - start;
    if (pos < len && text[pos] == '\n') pos++;
    if (l > 0 && text[start + l - 1] == '\r') l--;
    if (l == 0) continue;

    if (l + 1 > line_cap) {
      size_t ncap = l + 64u;
      char *nb = (char *)realloc(line_buf, ncap);
      if (!nb) { st = setErr(err, FCAP_E_NOMEM, "oom parsing unstable.txt"); break; }
      line_buf = nb;
      line_cap = ncap;
    }
    memcpy(line_buf, text + start, l);
    line_buf[l] = '\0';

    if (line_buf[0] == '#' || isBlankOrWhitespace(line_buf)) continue;

    char *cols[6];
    int nc = splitTabs(line_buf, cols, 6);
    if (nc != 6) {
      st = setErr(err, FCAP_E_SYNTAX,
                  "unstable.txt line %zu: expected 6 columns (op_id, kind, resource, sub, tolerance, reason)",
                  lineno);
      break;
    }

    FcapUnstableEntry e;
    memset(&e, 0, sizeof(e));
    if (!fcapOpIdParse(cols[0], &e.op_id)) {
      st = setErr(err, FCAP_E_SYNTAX, "unstable.txt line %zu: invalid op_id '%s' (wildcards forbidden)",
                  lineno, cols[0]);
      break;
    }
    if (!fcapOutKindParse(cols[1], &e.kind)) {
      st = setErr(err, FCAP_E_SYNTAX, "unstable.txt line %zu: invalid kind '%s'", lineno, cols[1]);
      break;
    }
    if (strlen(cols[2]) == 0 || strlen(cols[2]) >= sizeof(e.resource) ||
        !checkTsvToken(cols[2], strlen(cols[2]) + 1, 0) ||
        strchr(cols[2], '*') != NULL || strchr(cols[2], '?') != NULL) {
      st = setErr(err, FCAP_E_SYNTAX, "unstable.txt line %zu: invalid resource (wildcards forbidden)", lineno);
      break;
    }
    snprintf(e.resource, sizeof(e.resource), "%s", cols[2]);
    if (strlen(cols[3]) == 0 || strlen(cols[3]) >= sizeof(e.sub) ||
        !checkTsvToken(cols[3], strlen(cols[3]) + 1, 0) ||
        strchr(cols[3], '*') != NULL || strchr(cols[3], '?') != NULL) {
      st = setErr(err, FCAP_E_SYNTAX, "unstable.txt line %zu: invalid sub (wildcards forbidden)", lineno);
      break;
    }
    snprintf(e.sub, sizeof(e.sub), "%s", cols[3]);
    if (strcmp(cols[4], "ignore") == 0) {
      e.tolerance = FCAP_TOL_IGNORE;
    } else if (strcmp(cols[4], "unchecked") == 0) {
      e.tolerance = FCAP_TOL_UNCHECKED;
    } else {
      st = setErr(err, FCAP_E_SYNTAX, "unstable.txt line %zu: unknown tolerance '%s'", lineno, cols[4]);
      break;
    }
    if (strcmp(cols[2], "dirty_pages") == 0) {
      if (e.kind != FCAP_OUT_BUF || strcmp(cols[3], "page") != 0 ||
          e.tolerance != FCAP_TOL_IGNORE) {
        st = setErr(err, FCAP_E_SYNTAX,
                    "unstable.txt line %zu: 'dirty_pages' requires kind=buf, sub=page, tolerance=ignore",
                    lineno);
        break;
      }
    }
    if (isBlankOrWhitespace(cols[5]) || strlen(cols[5]) >= sizeof(e.reason) ||
        !checkTsvToken(cols[5], strlen(cols[5]) + 1, 0)) {
      st = setErr(err, FCAP_E_SYNTAX, "unstable.txt line %zu: non-empty reason required", lineno);
      break;
    }
    snprintf(e.reason, sizeof(e.reason), "%s", cols[5]);

    for (size_t k = 0; k < out->count; k++) {
      const FcapUnstableEntry *prev = &out->entries[k];
      if (fcapOpIdEqual(&prev->op_id, &e.op_id) && prev->kind == e.kind &&
          strcmp(prev->resource, e.resource) == 0 && strcmp(prev->sub, e.sub) == 0) {
        st = setErr(err, FCAP_E_SYNTAX, "unstable.txt line %zu: duplicate allowlist key", lineno);
        break;
      }
    }
    if (st != FCAP_OK) break;

    if (out->count == out->cap) {
      size_t ncap = out->cap ? out->cap * 2u : 16u;
      FcapUnstableEntry *ne = (FcapUnstableEntry *)realloc(out->entries, ncap * sizeof(*ne));
      if (!ne) { st = setErr(err, FCAP_E_NOMEM, "oom growing unstable list"); break; }
      out->entries = ne;
      out->cap = ncap;
    }
    out->entries[out->count++] = e;
  }

  free(line_buf);
  if (st != FCAP_OK) fcapUnstableFree(out);
  return st;
}

FcapStatus fcapUnstableReadFile(const char *path, FcapUnstableList *out, FcapErr *err) {
  if (!path || !out) return setErr(err, FCAP_E_BAD_ARG, "null arg to fcapUnstableReadFile");
  char *buf = NULL;
  size_t len = 0;
  FcapStatus st = readWholeFile(path, &buf, &len, err);
  if (st != FCAP_OK) return st;
  st = fcapUnstableParse(buf, len, out, err);
  free(buf);
  return st;
}

static const FcapUnstableEntry *findUnstable(const FcapUnstableList *list,
                                             const FcapOpId *op_id, FcapOutKind kind,
                                             const char *resource, const char *sub,
                                             FcapTolerance tol) {
  if (!list) return NULL;
  for (size_t i = 0; i < list->count; i++) {
    const FcapUnstableEntry *e = &list->entries[i];
    if (e->tolerance == tol &&
        fcapOpIdEqual(&e->op_id, op_id) &&
        e->kind == kind &&
        strcmp(e->resource, resource) == 0 &&
        strcmp(e->sub, sub) == 0) {
      return e;
    }
  }
  return NULL;
}

static int isStrictHexU64PageAligned(const char *s) {
  if (!s || !*s || s[0] == '0') return 0;
  uint64_t v = 0u;
  for (const char *p = s; *p; p++) {
    unsigned d = 0u;
    if (*p >= '0' && *p <= '9') d = (unsigned)(*p - '0');
    else if (*p >= 'a' && *p <= 'f') d = 10u + (unsigned)(*p - 'a');
    else return 0;
    if (v > (UINT64_MAX - d) / 16u) return 0;
    v = v * 16u + d;
  }
  return v != 0u && (v & ((uint64_t)MEM_PAGE - 1u)) == 0u;
}

// Matches only replay.m scanDirtyWritablePages() OK 64 KiB dirty_page rows. Never matches UNCHECKED rows (e.g. unreadable_page /
// oom_dirty_scan), copy_dst, non-page-size buffers, or non-buf records.
static int isDirtyPageRecord(const FcapOutRec *rec) {
  if (!rec) return 0;
  if (rec->kind != FCAP_OUT_BUF) return 0;
  if (rec->status != FCAP_OUT_OK) return 0;
  if (rec->bytes != (uint64_t)MEM_PAGE) return 0;
  if (strcmp(rec->sub, "page") != 0) return 0;
  if (strcmp(rec->label, "dirty_page") != 0) return 0;
  if (strncmp(rec->resource, "buf:0x", 6) == 0) {
    return isStrictHexU64PageAligned(rec->resource + 6);
  }
  if (strncmp(rec->resource, "buf:phys", 8) == 0) {
    uint32_t pid = 0u;
    return parseU32Strict(rec->resource + 8, &pid);
  }
  return 0;
}

static int hasDirtyPagesWaiver(const FcapUnstableList *list, const FcapOutRec *rec) {
  if (!list || !isDirtyPageRecord(rec)) return 0;
  return findUnstable(list, &rec->op_id, FCAP_OUT_BUF, "dirty_pages", "page",
                      FCAP_TOL_IGNORE) != NULL;
}

typedef struct {
  uint32_t queue;
  size_t ref_idx;
  size_t cand_idx;
} QueueOrderItem;

static int cmpQueueOrder(const void *pa, const void *pb) {
  const QueueOrderItem *a = (const QueueOrderItem *)pa;
  const QueueOrderItem *b = (const QueueOrderItem *)pb;
  if (a->queue != b->queue) return a->queue < b->queue ? -1 : 1;
  return a->ref_idx < b->ref_idx ? -1 : (a->ref_idx > b->ref_idx ? 1 : 0);
}

static int checkMetaHealthy(const FcapRunMeta *m, const char *side, FcapCmpReport *rep) {
  if (m->device_error || m->not_idle || m->descriptor_faults ||
      m->dropped_ops || m->unsupported_records || m->unknown_objects) {
    failReport(rep, FCAP_CMP_RUNTIME_ERROR, NULL,
               "%s run had runtime errors: device_error=%u not_idle=%u descriptor_faults=%u "
               "dropped_ops=%u unsupported_records=%u unknown_objects=%u",
               side, m->device_error, m->not_idle, m->descriptor_faults,
               m->dropped_ops, m->unsupported_records, m->unknown_objects);
    return 0;
  }
  return 1;
}

static int isStrictSubLsp(const char *s) {
  // Exact "l<u32>:s<u32>:p<u32>", as in replay.m texture UAV / copy / clear subkeys.
  if (!s || s[0] != 'l') return 0;
  const char *p = s + 1;
  uint32_t v = 0u;
  char tok[16];
  const char *c1 = strchr(p, ':');
  if (!c1 || c1 == p || c1[1] != 's') return 0;
  size_t l1 = (size_t)(c1 - p);
  if (l1 >= sizeof(tok)) return 0;
  memcpy(tok, p, l1);
  tok[l1] = '\0';
  if (!parseU32Strict(tok, &v)) return 0;
  p = c1 + 2;
  const char *c2 = strchr(p, ':');
  if (!c2 || c2 == p || c2[1] != 'p') return 0;
  size_t l2 = (size_t)(c2 - p);
  if (l2 >= sizeof(tok)) return 0;
  memcpy(tok, p, l2);
  tok[l2] = '\0';
  if (!parseU32Strict(tok, &v)) return 0;
  return parseU32Strict(c2 + 2, &v);
}

// An MSAA output that cannot be compared is listed as unchecked. Allowed only when both reference and candidate record status=UNCHECKED
// with zero bytes/hash and the same documented MSAA reason on a valid texture key. Never waives OK -> UNCHECKED (handled earlier), other
// reasons, or forged keys.
static int isDocumentedMsaaUnchecked(const FcapOutRec *rr, const FcapOutRec *cr) {
  static const FcapHash kZeroHash = {{0}};
  if (rr->status != FCAP_OUT_UNCHECKED || cr->status != FCAP_OUT_UNCHECKED) return 0;
  if (rr->bytes != 0u || cr->bytes != 0u) return 0;
  if (!fcapHashEqual(&rr->sha256, &kZeroHash) || !fcapHashEqual(&cr->sha256, &kZeroHash)) return 0;
  if (strcmp(rr->label, cr->label) != 0) return 0;
  if (strncmp(rr->resource, "tex:", 4) != 0) return 0;
  uint32_t tex_h = 0u;
  if (!parseU32Strict(rr->resource + 4, &tex_h) || tex_h == 0u) return 0;
  if (strcmp(rr->label, "msaa_initial_contents_unsupported") == 0) {
    return rr->op_id.queue == 0u && rr->op_id.submission == 0u &&
           rr->op_id.list_ord == 0u && rr->op_id.op_ord == 0u &&
           rr->kind == FCAP_OUT_TEX_UAV &&
           strcmp(rr->sub, "cap_unchecked:init") == 0;
  }
  if (strcmp(rr->label, "msaa_samples_gt_1") == 0) {
    // Runtime MSAA outputs come from real queued items (never q0:s0:l0:o0) and match replay.m's (queue, kind, sub) keys
    // (FCAP_QUEUE_LANE=16 is CONVERT-only).
    if (rr->op_id.queue > FCAP_QUEUE_LANE) return 0;
    if (rr->op_id.submission == 0u && rr->op_id.list_ord == 0u) return 0;
    switch (rr->kind) {
      case FCAP_OUT_COLOR:
        return rr->op_id.queue < FCAP_QUEUE_LANE &&
               rr->sub[0] == 's' && rr->sub[1] == 'l' && rr->sub[2] == 'o' &&
               rr->sub[3] == 't' && rr->sub[4] >= '0' && rr->sub[4] <= '7' &&
               rr->sub[5] == '\0';
      case FCAP_OUT_DEPTH:
        return rr->op_id.queue < FCAP_QUEUE_LANE &&
               (strcmp(rr->sub, "slot8") == 0 || strcmp(rr->sub, "slot9") == 0);
      case FCAP_OUT_TEX_UAV: {
        uint32_t cv = 0u;
        if (strncmp(rr->sub, "conv", 4) == 0 && parseU32Strict(rr->sub + 4, &cv)) {
          return 1;
        }
        return rr->op_id.queue < FCAP_QUEUE_LANE && isStrictSubLsp(rr->sub);
      }
      case FCAP_OUT_PRESENT:
        return rr->op_id.queue < FCAP_QUEUE_LANE &&
               (strcmp(rr->sub, "present") == 0 || strcmp(rr->sub, "plane1") == 0);
      default:
        return 0;
    }
  }
  return 0;
}

FcapCmpReason fcapCompareRuns(const FcapRun *ref, const FcapRun *cand,
                              const FcapUnstableList *unstable, uint32_t flags,
                              FcapCmpReport *out_report) {
  FcapCmpReport local;
  FcapCmpReport *rep = out_report ? out_report : &local;
  memset(rep, 0, sizeof(*rep));

  if (!ref || !cand) {
    return failReport(rep, FCAP_CMP_SYNTAX, NULL, "null reference or candidate run");
  }
  if ((flags & ~FCAP_CMP_FLAG_ALLOW_CROSS_QUEUE_REORDER) != 0) {
    return failReport(rep, FCAP_CMP_SYNTAX, NULL, "unknown fcapCompareRuns flags 0x%x", flags);
  }
  if (!checkMetaHealthy(&ref->meta, "reference", rep)) return rep->reason;
  if (!checkMetaHealthy(&cand->meta, "candidate", rep)) return rep->reason;

  if (ref->count == 0) {
    return failReport(rep, FCAP_CMP_SYNTAX, NULL, "reference run has 0 output records (fail-closed)");
  }
  if (cand->count == 0) {
    return failReport(rep, FCAP_CMP_SYNTAX, NULL, "candidate run has 0 output records (fail-closed)");
  }
  FcapErr verr;
  memset(&verr, 0, sizeof(verr));
  for (size_t i = 0; i < ref->count; i++) {
    if (validateOutRec(&ref->recs[i], &verr) != FCAP_OK) {
      return failReport(rep, FCAP_CMP_SYNTAX, NULL, "invalid reference record[%zu]: %s", i, verr.what);
    }
  }
  for (size_t i = 0; i < cand->count; i++) {
    if (validateOutRec(&cand->recs[i], &verr) != FCAP_OK) {
      return failReport(rep, FCAP_CMP_SYNTAX, NULL, "invalid candidate record[%zu]: %s", i, verr.what);
    }
  }

  KeyRef *rk = (KeyRef *)malloc(ref->count * sizeof(KeyRef));
  KeyRef *ck = (KeyRef *)malloc(cand->count * sizeof(KeyRef));
  size_t *cand_pos_for_ref = (size_t *)malloc(ref->count * sizeof(size_t));
  size_t *ref_pos_for_cand = (size_t *)malloc(cand->count * sizeof(size_t));
  uint8_t *cand_waived_extra = (uint8_t *)calloc(cand->count, 1u);
  if (!rk || !ck || !cand_pos_for_ref || !ref_pos_for_cand || !cand_waived_extra) {
    free(rk);
    free(ck);
    free(cand_pos_for_ref);
    free(ref_pos_for_cand);
    free(cand_waived_extra);
    return failReport(rep, FCAP_CMP_SYNTAX, NULL, "out of memory comparing runs");
  }

  for (size_t i = 0; i < ref->count; i++) {
    rk[i].rec = &ref->recs[i];
    rk[i].orig_idx = i;
    cand_pos_for_ref[i] = SIZE_MAX;
  }
  for (size_t i = 0; i < cand->count; i++) {
    ck[i].rec = &cand->recs[i];
    ck[i].orig_idx = i;
    ref_pos_for_cand[i] = SIZE_MAX;
  }

  qsort(rk, ref->count, sizeof(KeyRef), cmpKeyRef);
  qsort(ck, cand->count, sizeof(KeyRef), cmpKeyRef);

  // Reject duplicate keys in either run.
  for (size_t i = 1; i < ref->count; i++) {
    if (cmpOutKey(rk[i - 1].rec, rk[i].rec) == 0) {
      char oid[64];
      fcapOpIdFormat(&rk[i].rec->op_id, oid, sizeof(oid));
      failReport(rep, FCAP_CMP_SYNTAX, &rk[i].rec->op_id,
                 "duplicate key in reference run: %s %s %s %s",
                 oid, fcapOutKindName(rk[i].rec->kind), rk[i].rec->resource, rk[i].rec->sub);
      free(rk); free(ck); free(cand_pos_for_ref); free(ref_pos_for_cand); free(cand_waived_extra);
      return rep->reason;
    }
  }
  for (size_t i = 1; i < cand->count; i++) {
    if (cmpOutKey(ck[i - 1].rec, ck[i].rec) == 0) {
      char oid[64];
      fcapOpIdFormat(&ck[i].rec->op_id, oid, sizeof(oid));
      failReport(rep, FCAP_CMP_SYNTAX, &ck[i].rec->op_id,
                 "duplicate key in candidate run: %s %s %s %s",
                 oid, fcapOutKindName(ck[i].rec->kind), ck[i].rec->resource, ck[i].rec->sub);
      free(rk); free(ck); free(cand_pos_for_ref); free(ref_pos_for_cand); free(cand_waived_extra);
      return rep->reason;
    }
  }

  // Merge join to find missing, extra, coverage regressions, unchecked, size diffs, hash diffs.
  size_t first_missing_ri   = SIZE_MAX;
  size_t first_extra_ci     = SIZE_MAX;
  size_t first_covreg_ri    = SIZE_MAX;
  size_t first_unchecked_ri = SIZE_MAX;
  size_t first_size_ri      = SIZE_MAX;
  size_t first_diff_ri      = SIZE_MAX;
  size_t ref_waived_set     = 0;
  size_t cand_waived_set    = 0;

  size_t i = 0, j = 0;
  while (i < ref->count || j < cand->count) {
    // Once one list has ended, the rest of the other is missing or extra.
    const int c = i == ref->count ? 1 : j == cand->count ? -1 : cmpOutKey(rk[i].rec, ck[j].rec);
    if (c < 0) {
      if (hasDirtyPagesWaiver(unstable, rk[i].rec)) {
        rep->waived_count++;
        ref_waived_set++;
      } else {
        rep->missing_count++;
        if (rk[i].orig_idx < first_missing_ri) first_missing_ri = rk[i].orig_idx;
      }
      i++;
    } else if (c > 0) {
      if (hasDirtyPagesWaiver(unstable, ck[j].rec)) {
        rep->waived_count++;
        cand_waived_set++;
        cand_waived_extra[ck[j].orig_idx] = 1u;
      } else {
        rep->extra_count++;
        if (ck[j].orig_idx < first_extra_ci) first_extra_ci = ck[j].orig_idx;
      }
      j++;
    } else {
      const FcapOutRec *rr = rk[i].rec;
      const FcapOutRec *cr = ck[j].rec;
      size_t ri = rk[i].orig_idx;
      size_t ci = ck[j].orig_idx;
      cand_pos_for_ref[ri] = ci;
      ref_pos_for_cand[ci] = ri;

      if (rr->status == FCAP_OUT_OK && cr->status == FCAP_OUT_UNCHECKED) {
        rep->coverage_reg_count++;
        if (ri < first_covreg_ri) first_covreg_ri = ri;
      } else if (rr->status == FCAP_OUT_UNCHECKED || cr->status == FCAP_OUT_UNCHECKED) {
        if (isDocumentedMsaaUnchecked(rr, cr)) {
          rep->waived_count++;
        } else if (findUnstable(unstable, &rr->op_id, rr->kind, rr->resource, rr->sub, FCAP_TOL_UNCHECKED)) {
          if (rr->bytes != cr->bytes) {
            rep->size_mismatch_count++;
            if (ri < first_size_ri) first_size_ri = ri;
          } else {
            rep->waived_count++;
          }
        } else {
          rep->unchecked_count++;
          if (ri < first_unchecked_ri) first_unchecked_ri = ri;
        }
      } else {
        if (rr->bytes != cr->bytes) {
          rep->size_mismatch_count++;
          if (ri < first_size_ri) first_size_ri = ri;
        } else if (!fcapHashEqual(&rr->sha256, &cr->sha256)) {
          if (findUnstable(unstable, &rr->op_id, rr->kind, rr->resource, rr->sub, FCAP_TOL_IGNORE) ||
              (hasDirtyPagesWaiver(unstable, rr) && isDirtyPageRecord(cr))) {
            rep->waived_count++;
          } else {
            rep->diff_count++;
            if (ri < first_diff_ri) first_diff_ri = ri;
          }
        } else {
          rep->checked_count++;
        }
      }
      i++;
      j++;
    }
  }

  // Check ordering among matched records (and op_id slot placement for waived dirty_pages).
  size_t first_reorder_ri = SIZE_MAX;
  size_t first_reorder_ci = SIZE_MAX;
  if (flags & FCAP_CMP_FLAG_ALLOW_CROSS_QUEUE_REORDER) {
    size_t matched = 0;
    for (size_t r = 0; r < ref->count; r++) {
      if (cand_pos_for_ref[r] != SIZE_MAX) matched++;
    }
    if (matched > 1) {
      QueueOrderItem *qo = (QueueOrderItem *)malloc(matched * sizeof(*qo));
      if (!qo) {
        free(rk); free(ck); free(cand_pos_for_ref); free(ref_pos_for_cand); free(cand_waived_extra);
        return failReport(rep, FCAP_CMP_SYNTAX, NULL, "out of memory checking per-queue order");
      }
      size_t k = 0;
      for (size_t r = 0; r < ref->count; r++) {
        if (cand_pos_for_ref[r] != SIZE_MAX) {
          qo[k].queue = ref->recs[r].op_id.queue;
          qo[k].ref_idx = r;
          qo[k].cand_idx = cand_pos_for_ref[r];
          k++;
        }
      }
      qsort(qo, matched, sizeof(*qo), cmpQueueOrder);
      size_t max_cand = qo[0].cand_idx;
      for (size_t m = 1; m < matched; m++) {
        if (qo[m].queue != qo[m - 1].queue) {
          max_cand = qo[m].cand_idx;
        } else if (qo[m].cand_idx <= max_cand) {
          rep->reordered_count++;
          if (qo[m].ref_idx < first_reorder_ri) {
            first_reorder_ri = qo[m].ref_idx;
            first_reorder_ci = qo[m].cand_idx;
          }
        } else {
          max_cand = qo[m].cand_idx;
        }
      }
      free(qo);
    }
  } else if (rep->missing_count == 0 && rep->extra_count == 0) {
    if (ref_waived_set == 0 && cand_waived_set == 0) {
      for (size_t r = 0; r < ref->count; r++) {
        if (cand_pos_for_ref[r] != r) {
          rep->reordered_count++;
          if (r < first_reorder_ri) {
            first_reorder_ri = r;
            first_reorder_ci = cand_pos_for_ref[r];
          }
        }
      }
    } else {
      int have_prev = 0;
      size_t prev_cand = 0;
      for (size_t r = 0; r < ref->count; r++) {
        if (cand_pos_for_ref[r] == SIZE_MAX) continue;
        if (have_prev && cand_pos_for_ref[r] <= prev_cand) {
          rep->reordered_count++;
          if (r < first_reorder_ri) {
            first_reorder_ri = r;
            first_reorder_ci = cand_pos_for_ref[r];
          }
        } else {
          prev_cand = cand_pos_for_ref[r];
          have_prev = 1;
        }
      }
      // Also ensure waived-extra dirty_page rows for an op_id stay within that op_id's
      // reference position bracket (catching reordered disjoint-page ops).
      if (rep->reordered_count == 0 && cand_waived_set > 0) {
        size_t prev_matched_ref = SIZE_MAX;
        for (size_t ci = 0; ci < cand->count; ci++) {
          if (ref_pos_for_cand[ci] != SIZE_MAX) {
            prev_matched_ref = ref_pos_for_cand[ci];
            continue;
          }
          if (!cand_waived_extra[ci]) continue;
          const FcapOpId *oid = &cand->recs[ci].op_id;
          size_t op_ref_first = SIZE_MAX, op_ref_last = 0;
          for (size_t r = 0; r < ref->count; r++) {
            if (fcapOpIdEqual(&ref->recs[r].op_id, oid)) {
              if (op_ref_first == SIZE_MAX) op_ref_first = r;
              op_ref_last = r;
            }
          }
          if (op_ref_first == SIZE_MAX) continue;
          size_t next_matched_ref = SIZE_MAX;
          for (size_t cj = ci + 1; cj < cand->count; cj++) {
            if (ref_pos_for_cand[cj] != SIZE_MAX) {
              next_matched_ref = ref_pos_for_cand[cj];
              break;
            }
          }
          if ((prev_matched_ref != SIZE_MAX && prev_matched_ref > op_ref_last) ||
              (next_matched_ref != SIZE_MAX && next_matched_ref < op_ref_first)) {
            rep->reordered_count++;
            if (op_ref_first < first_reorder_ri) {
              first_reorder_ri = op_ref_first;
              first_reorder_ci = ci;
            }
          }
        }
      }
    }
  }

  // Report the highest-priority failure with the first op_id it concerns.
  char oid[64], h1[65], h2[65];
  if (rep->missing_count > 0) {
    const FcapOutRec *r = &ref->recs[first_missing_ri];
    fcapOpIdFormat(&r->op_id, oid, sizeof(oid));
    failReport(rep, FCAP_CMP_MISSING_ID, &r->op_id,
               "missing %u output(s); first missing: %s %s %s %s",
               rep->missing_count, oid, fcapOutKindName(r->kind), r->resource, r->sub);
  } else if (rep->extra_count > 0) {
    const FcapOutRec *c = &cand->recs[first_extra_ci];
    fcapOpIdFormat(&c->op_id, oid, sizeof(oid));
    failReport(rep, FCAP_CMP_EXTRA_ID, &c->op_id,
               "extra %u output(s); first extra: %s %s %s %s",
               rep->extra_count, oid, fcapOutKindName(c->kind), c->resource, c->sub);
  } else if ((ref->count - ref_waived_set) != (cand->count - cand_waived_set)) {
    failReport(rep, FCAP_CMP_COUNT_MISMATCH, NULL,
               "output count mismatch: ref=%zu cand=%zu", ref->count, cand->count);
  } else if (rep->reordered_count > 0) {
    const FcapOutRec *r = &ref->recs[first_reorder_ri];
    fcapOpIdFormat(&r->op_id, oid, sizeof(oid));
    failReport(rep, FCAP_CMP_REORDERED_ID, &r->op_id,
               "reordered %u output(s); first out-of-order: %s %s %s %s (ref_idx=%zu cand_idx=%zu)",
               rep->reordered_count, oid, fcapOutKindName(r->kind), r->resource, r->sub,
               first_reorder_ri, first_reorder_ci);
  } else if (rep->coverage_reg_count > 0) {
    const FcapOutRec *r = &ref->recs[first_covreg_ri];
    fcapOpIdFormat(&r->op_id, oid, sizeof(oid));
    failReport(rep, FCAP_CMP_COVERAGE_REGRESSION, &r->op_id,
               "coverage regression (%u): ok -> unchecked at %s %s %s %s",
               rep->coverage_reg_count, oid, fcapOutKindName(r->kind), r->resource, r->sub);
  } else if (rep->unchecked_count > 0) {
    const FcapOutRec *r = &ref->recs[first_unchecked_ri];
    fcapOpIdFormat(&r->op_id, oid, sizeof(oid));
    failReport(rep, FCAP_CMP_UNCHECKED_WRITE, &r->op_id,
               "unwaived unchecked write (%u): first at %s %s %s %s (not listed in unstable.txt)",
               rep->unchecked_count, oid, fcapOutKindName(r->kind), r->resource, r->sub);
  } else if (rep->size_mismatch_count > 0) {
    const FcapOutRec *r = &ref->recs[first_size_ri];
    const FcapOutRec *c = &cand->recs[cand_pos_for_ref[first_size_ri]];
    fcapOpIdFormat(&r->op_id, oid, sizeof(oid));
    failReport(rep, FCAP_CMP_SIZE_MISMATCH, &r->op_id,
               "byte-size mismatch (%u): first at %s %s %s %s (ref=%llu cand=%llu)",
               rep->size_mismatch_count, oid, fcapOutKindName(r->kind), r->resource, r->sub,
               (unsigned long long)r->bytes, (unsigned long long)c->bytes);
  } else if (rep->diff_count > 0) {
    const FcapOutRec *r = &ref->recs[first_diff_ri];
    const FcapOutRec *c = &cand->recs[cand_pos_for_ref[first_diff_ri]];
    fcapOpIdFormat(&r->op_id, oid, sizeof(oid));
    fcapHashHex(&r->sha256, h1);
    fcapHashHex(&c->sha256, h2);
    failReport(rep, FCAP_CMP_HASH_MISMATCH, &r->op_id,
               "hash mismatch (%u): first at %s %s %s %s (bytes=%llu ref=%.16s.. cand=%.16s..)",
               rep->diff_count, oid, fcapOutKindName(r->kind), r->resource, r->sub,
               (unsigned long long)r->bytes, h1, h2);
  } else {
    rep->reason = FCAP_CMP_PASS;
    snprintf(rep->detail, sizeof(rep->detail),
             "PASS: %u outputs matched, %u explicitly waived",
             rep->checked_count, rep->waived_count);
  }

  free(rk);
  free(ck);
  free(cand_pos_for_ref);
  free(ref_pos_for_cand);
  free(cand_waived_extra);
  return rep->reason;
}

FcapCmpReason fcapCompareFiles(const char *ref_tsv, const char *cand_tsv,
                               const char *unstable_path, uint32_t flags,
                               FcapCmpReport *out_report) {
  FcapCmpReport local;
  FcapCmpReport *rep = out_report ? out_report : &local;
  memset(rep, 0, sizeof(*rep));

  FcapRun ref, cand;
  fcapRunInit(&ref);
  fcapRunInit(&cand);
  FcapUnstableList ul;
  fcapUnstableInit(&ul);
  FcapErr err;
  memset(&err, 0, sizeof(err));

  if (fcapRunReadTsv(ref_tsv, &ref, &err) != FCAP_OK) {
    failReport(rep, FCAP_CMP_SYNTAX, NULL, "reading ref '%s': %s", ref_tsv ? ref_tsv : "", err.what);
    goto done;
  }
  if (fcapRunReadTsv(cand_tsv, &cand, &err) != FCAP_OK) {
    failReport(rep, FCAP_CMP_SYNTAX, NULL, "reading cand '%s': %s", cand_tsv ? cand_tsv : "", err.what);
    goto done;
  }
  if (unstable_path && unstable_path[0]) {
    if (fcapUnstableReadFile(unstable_path, &ul, &err) != FCAP_OK) {
      failReport(rep, FCAP_CMP_SYNTAX, NULL, "reading unstable '%s': %s", unstable_path, err.what);
      goto done;
    }
  }
  fcapCompareRuns(&ref, &cand, unstable_path ? &ul : NULL, flags, rep);

done:
  fcapUnstableFree(&ul);
  fcapRunFree(&cand);
  fcapRunFree(&ref);
  return rep->reason;
}

void fcapAnchorToOutKey(const FcapAnchorRec *a, FcapOutKind *out_kind,
                        char out_resource[64], char out_sub[64]) {
  if (!a) return;
  if (a->kind == FCAP_ANCHOR_PRESENT) {
    if (out_kind) *out_kind = FCAP_OUT_PRESENT;
    if (out_resource) snprintf(out_resource, 64, "tex:%u", a->resource_id);
    if (out_sub) snprintf(out_sub, 64, "%s", (a->slot == -2) ? "plane1" : "present");
  } else if (a->kind == FCAP_ANCHOR_ATTACHMENT) {
    if (out_kind) *out_kind = (a->slot == 8 || a->slot == 9) ? FCAP_OUT_DEPTH : FCAP_OUT_COLOR;
    if (out_resource) snprintf(out_resource, 64, "tex:%u", a->resource_id);
    if (out_sub) snprintf(out_sub, 64, "slot%d", a->slot);
  } else {
    if (out_kind) *out_kind = FCAP_OUT_BUF;
    if (out_resource) snprintf(out_resource, 64, "buf:%u", a->resource_id);
    if (out_sub) snprintf(out_sub, 64, "%s", a->name[0] ? a->name : "whole");
  }
}

FcapCmpReason fcapCheckAnchors(const FcapAnchorRec *anchors, size_t nanchors,
                               const FcapRun *run, const FcapUnstableList *unstable,
                               FcapCmpReport *out_report) {
  FcapCmpReport local;
  FcapCmpReport *rep = out_report ? out_report : &local;
  memset(rep, 0, sizeof(*rep));

  if (!run || (nanchors > 0 && !anchors)) {
    return failReport(rep, FCAP_CMP_SYNTAX, NULL, "null args to fcapCheckAnchors");
  }
  if (!checkMetaHealthy(&run->meta, "replay", rep)) return rep->reason;
  if (nanchors == 0) {
    return failReport(rep, FCAP_CMP_ANCHOR_MISMATCH, NULL,
                      "0 live anchors provided (fail-closed)");
  }

  for (size_t i = 0; i < nanchors; i++) {
    const FcapAnchorRec *a = &anchors[i];
    FcapOutKind kind = FCAP_OUT_PRESENT;
    char res[64], sub[64], oid[64];
    fcapAnchorToOutKey(a, &kind, res, sub);
    fcapOpIdFormat(&a->op_id, oid, sizeof(oid));

    // Reject duplicate anchor keys in the anchor list itself.
    for (size_t p = 0; p < i; p++) {
      FcapOutKind pkind = FCAP_OUT_PRESENT;
      char pres[64], psub[64];
      fcapAnchorToOutKey(&anchors[p], &pkind, pres, psub);
      if (fcapOpIdEqual(&anchors[p].op_id, &a->op_id) && pkind == kind &&
          strcmp(pres, res) == 0 && strcmp(psub, sub) == 0) {
        return failReport(rep, FCAP_CMP_SYNTAX, &a->op_id,
                          "duplicate live anchor key: %s %s %s %s",
                          oid, fcapOutKindName(kind), res, sub);
      }
    }

    const FcapOutRec *found = NULL;
    size_t match_count = 0;
    for (size_t j = 0; j < run->count; j++) {
      const FcapOutRec *r = &run->recs[j];
      if (fcapOpIdEqual(&r->op_id, &a->op_id) &&
          r->kind == kind &&
          strcmp(r->resource, res) == 0 &&
          strcmp(r->sub, sub) == 0) {
        if (!found) found = r;
        match_count++;
      }
    }
    if (match_count > 1) {
      return failReport(rep, FCAP_CMP_SYNTAX, &a->op_id,
                        "duplicate replay records (%zu) for live anchor '%s': %s %s %s %s",
                        match_count, a->name, oid, fcapOutKindName(kind), res, sub);
    }
    if (!found) {
      rep->missing_count++;
      return failReport(rep, FCAP_CMP_ANCHOR_MISMATCH, &a->op_id,
                        "live anchor '%s' missing in replay: %s %s %s %s",
                        a->name, oid, fcapOutKindName(kind), res, sub);
    }
    if (found->status != FCAP_OUT_OK) {
      rep->unchecked_count++;
      return failReport(rep, FCAP_CMP_ANCHOR_MISMATCH, &a->op_id,
                        "live anchor '%s' is unchecked in replay: %s %s %s %s",
                        a->name, oid, fcapOutKindName(kind), res, sub);
    }
    if (found->bytes != a->bytes) {
      rep->size_mismatch_count++;
      return failReport(rep, FCAP_CMP_ANCHOR_MISMATCH, &a->op_id,
                        "live anchor '%s' byte mismatch at %s: live=%llu replay=%llu",
                        a->name, oid, (unsigned long long)a->bytes, (unsigned long long)found->bytes);
    }
    if (!fcapHashEqual(&found->sha256, &a->sha256)) {
      if (findUnstable(unstable, &a->op_id, kind, res, sub, FCAP_TOL_IGNORE)) {
        rep->waived_count++;
        continue;
      }
      char h1[65], h2[65];
      fcapHashHex(&a->sha256, h1);
      fcapHashHex(&found->sha256, h2);
      rep->diff_count++;
      return failReport(rep, FCAP_CMP_ANCHOR_MISMATCH, &a->op_id,
                        "live anchor '%s' hash mismatch at %s (live=%.16s.. replay=%.16s..)",
                        a->name, oid, h1, h2);
    }
    rep->checked_count++;
  }

  rep->reason = FCAP_CMP_PASS;
  if (rep->waived_count > 0u) {
    snprintf(rep->detail, sizeof(rep->detail),
             "PASS: %u live anchor(s) matched, %u explicitly waived",
             rep->checked_count, rep->waived_count);
  } else {
    snprintf(rep->detail, sizeof(rep->detail),
             "PASS: %u live anchor(s) matched", rep->checked_count);
  }
  return FCAP_CMP_PASS;
}

// The log scanner.

static int hasNonZeroCountBeforeToken(const char *line, const char *token, uint64_t *out) {
  const char *scan = line;
  const char *hit = NULL;
  while ((hit = strstr(scan, token)) != NULL) {
    scan = hit + 1;
    if (hit == line) continue;
    const char *p = hit;
    while (p > line && p[-1] == ' ') p--;
    const char *end = p;
    while (p > line && p[-1] >= '0' && p[-1] <= '9') p--;
    if (p == end) continue;
    if (p > line && (isalnum((unsigned char)p[-1]) || p[-1] == '_')) continue;
    uint64_t v = 0;
    int ok = 1;
    for (const char *q = p; q < end; q++) {
      uint64_t d = (uint64_t)(*q - '0');
      if (v > (UINT64_MAX - d) / 10u) { ok = 0; break; }
      v = v * 10u + d;
    }
    if (ok && v > 0) {
      *out = v;
      return 1;
    }
  }
  return 0;
}

FcapCmpReason fcapScanLog(const char *log_text, size_t len, FcapCmpReport *out_report) {
  FcapCmpReport local;
  FcapCmpReport *rep = out_report ? out_report : &local;
  memset(rep, 0, sizeof(*rep));

  if (!log_text) return failReport(rep, FCAP_CMP_SYNTAX, NULL, "null log_text");
  if (len == 0)  return failReport(rep, FCAP_CMP_SYNTAX, NULL, "empty replay/exec log (fail-closed)");

  static const char *const FATAL_PATTERNS[] = {
      "GPU ERROR",
      "FAULT device-lost",
      "device lost",
      "replay: FAULT",
      "EXEC FAULT [",
      "GFX FAULT [",
      "[EXEC FAULT",
      "[GFX FAULT",
      "[RED] exec: foreign-descriptor",
      "[RED] exec: stale-descriptor",
      "[exec] dropped stream",
      "[LOST] ticket",
      "GPU work failed",
      "MTL4CommandQueueErrorDomain",
      "MTLCommandBufferError",
      "IOGPUCommandQueueErrorDomain",
      "kIOGPUCommandBufferCallbackError",
      "NOT IDLE",
      ": not idle",
      "conversion of memory that is not mapped",
      "MTLShaderValidation",
      "Shader validation",
      "address space fault",
  };

  size_t pos = 0;
  size_t lineno = 0;
  char *line_buf = NULL;
  size_t line_cap = 0;

  while (pos < len) {
    lineno++;
    size_t start = pos;
    while (pos < len && log_text[pos] != '\n') pos++;
    size_t l = pos - start;
    if (pos < len && log_text[pos] == '\n') pos++;
    if (l > 0 && log_text[start + l - 1] == '\r') l--;

    if (l + 1 > line_cap) {
      size_t ncap = l + 64u;
      char *nb = (char *)realloc(line_buf, ncap);
      if (!nb) {
        free(line_buf);
        return failReport(rep, FCAP_CMP_SYNTAX, NULL, "oom scanning log");
      }
      line_buf = nb;
      line_cap = ncap;
    }
    memcpy(line_buf, log_text + start, l);
    for (size_t k = 0; k < l; k++) {
      if (line_buf[k] == '\0') line_buf[k] = ' ';
    }
    line_buf[l] = '\0';

    for (size_t p = 0; p < sizeof(FATAL_PATTERNS) / sizeof(FATAL_PATTERNS[0]); p++) {
      if (strstr(line_buf, FATAL_PATTERNS[p]) != NULL) {
        failReport(rep, FCAP_CMP_LOG_ERROR, NULL,
                   "log line %zu matched fatal '%s': %.160s", lineno, FATAL_PATTERNS[p], line_buf);
        free(line_buf);
        return FCAP_CMP_LOG_ERROR;
      }
    }

    if (strstr(line_buf, "exec: tickets ") != NULL && strstr(line_buf, ", dead") != NULL) {
      failReport(rep, FCAP_CMP_LOG_ERROR, NULL,
                 "log line %zu reports dead executor: %.160s", lineno, line_buf);
      free(line_buf);
      return FCAP_CMP_LOG_ERROR;
    }

    uint64_t cnt = 0;
    if (hasNonZeroCountBeforeToken(line_buf, "descriptor faults", &cnt)) {
      failReport(rep, FCAP_CMP_LOG_ERROR, NULL,
                 "log line %zu reports %llu descriptor faults", lineno, (unsigned long long)cnt);
      free(line_buf);
      return FCAP_CMP_LOG_ERROR;
    }
    if (hasNonZeroCountBeforeToken(line_buf, "unknown objects", &cnt)) {
      failReport(rep, FCAP_CMP_LOG_ERROR, NULL,
                 "log line %zu reports %llu unknown objects", lineno, (unsigned long long)cnt);
      free(line_buf);
      return FCAP_CMP_LOG_ERROR;
    }
    if (hasNonZeroCountBeforeToken(line_buf, "without pipeline", &cnt)) {
      failReport(rep, FCAP_CMP_LOG_ERROR, NULL,
                 "log line %zu reports %llu draws/dispatches without pipeline",
                 lineno, (unsigned long long)cnt);
      free(line_buf);
      return FCAP_CMP_LOG_ERROR;
    }
  }

  free(line_buf);
  rep->reason = FCAP_CMP_PASS;
  snprintf(rep->detail, sizeof(rep->detail), "PASS: scanned %zu log lines, 0 GPU/replay errors", lineno);
  return FCAP_CMP_PASS;
}

FcapCmpReason fcapScanLogFile(const char *path, FcapCmpReport *out_report) {
  FcapCmpReport local;
  FcapCmpReport *rep = out_report ? out_report : &local;
  memset(rep, 0, sizeof(*rep));
  if (!path || !path[0]) return failReport(rep, FCAP_CMP_SYNTAX, NULL, "null log path");

  char *buf = NULL;
  size_t len = 0;
  FcapErr err;
  memset(&err, 0, sizeof(err));
  if (readWholeFile(path, &buf, &len, &err) != FCAP_OK) {
    return failReport(rep, FCAP_CMP_SYNTAX, NULL, "cannot read log '%s': %s", path, err.what);
  }
  FcapCmpReason r = fcapScanLog(buf, len, rep);
  free(buf);
  return r;
}
