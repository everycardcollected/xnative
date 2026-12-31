// Strict fail-closed JSONL reader and atomic writer for StormTrace v1.
#define _DARWIN_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#include "storm_trace.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void set_err(char err[256], const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void set_err(char err[256], const char *fmt, ...) {
  if (!err) return;
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(err, 256, fmt, ap);
  va_end(ap);
}

const char *stormTraceStatusName(StormTraceStatus st) {
  switch (st) {
    case STORM_TRACE_OK:            return "STORM_TRACE_OK";
    case STORM_TRACE_E_IO:          return "STORM_TRACE_E_IO";
    case STORM_TRACE_E_SYNTAX:      return "STORM_TRACE_E_SYNTAX";
    case STORM_TRACE_E_MAGIC:       return "STORM_TRACE_E_MAGIC";
    case STORM_TRACE_E_VERSION:     return "STORM_TRACE_E_VERSION";
    case STORM_TRACE_E_ABI:         return "STORM_TRACE_E_ABI";
    case STORM_TRACE_E_NO_HEADER:   return "STORM_TRACE_E_NO_HEADER";
    case STORM_TRACE_E_DUP_HEADER:  return "STORM_TRACE_E_DUP_HEADER";
    case STORM_TRACE_E_UNKNOWN_OP:  return "STORM_TRACE_E_UNKNOWN_OP";
    case STORM_TRACE_E_UNKNOWN_FIELD: return "STORM_TRACE_E_UNKNOWN_FIELD";
    case STORM_TRACE_E_DUP_FIELD:   return "STORM_TRACE_E_DUP_FIELD";
    case STORM_TRACE_E_RANGE:       return "STORM_TRACE_E_RANGE";
    case STORM_TRACE_E_EMPTY:       return "STORM_TRACE_E_EMPTY";
    case STORM_TRACE_E_NOMEM:       return "STORM_TRACE_E_NOMEM";
  }
  return "STORM_TRACE_E_UNKNOWN";
}

typedef struct {
  StormOpKind kind;
  const char *name;
} OpNameMap;

static const OpNameMap kOpNames[] = {
  {STORM_OP_VA_RESERVE,      "va_reserve"},
  {STORM_OP_VA_FREE,         "va_free"},
  {STORM_OP_HEAP_CREATE,     "heap_create"},
  {STORM_OP_HEAP_RELEASE,    "heap_release"},
  {STORM_OP_DHEAP_CREATE,    "dheap_create"},
  {STORM_OP_DHEAP_RELEASE,   "dheap_release"},
  {STORM_OP_RES_CREATE,      "res_create"},
  {STORM_OP_RES_RELEASE,     "res_release"},
  {STORM_OP_RES_REVIVE,      "res_revive"},
  {STORM_OP_VIEW_CREATE,     "view_create"},
  {STORM_OP_DESC_COPY,       "desc_copy"},
  {STORM_OP_MAP_PAGES,       "map_pages"},
  {STORM_OP_SUBMIT,          "submit"},
  {STORM_OP_FENCE_CREATE,    "fence_create"},
  {STORM_OP_FENCE_RELEASE,   "fence_release"},
  {STORM_OP_FENCE_SIGNAL_GPU,"fence_signal_gpu"},
  {STORM_OP_FENCE_SIGNAL_CPU,"fence_signal_cpu"},
  {STORM_OP_FENCE_WAIT_GPU,  "fence_wait_gpu"},
  {STORM_OP_LABEL_WRITE_GPU, "label_write_gpu"},
  {STORM_OP_LABEL_WAIT_GPU,  "label_wait_gpu"},
  {STORM_OP_BATCH_BEGIN,     "batch_begin"},
  {STORM_OP_BATCH_END,       "batch_end"},
  {STORM_OP_PRESENT,         "present"},
  {STORM_OP_FRAME_PACE_WAIT, "frame_pace_wait"},
  {STORM_OP_DRAIN,           "drain"},
};

const char *stormOpKindName(StormOpKind kind) {
  for (size_t i = 0; i < sizeof(kOpNames) / sizeof(kOpNames[0]); i++) {
    if (kOpNames[i].kind == kind) return kOpNames[i].name;
  }
  return "unknown";
}

static int parse_op_kind(const char *name, StormOpKind *out) {
  for (size_t i = 0; i < sizeof(kOpNames) / sizeof(kOpNames[0]); i++) {
    if (strcmp(kOpNames[i].name, name) == 0) {
      *out = kOpNames[i].kind;
      return 1;
    }
  }
  return 0;
}

void stormTraceInit(StormTrace *tr, const StormTraceHeader *hdr) {
  memset(tr, 0, sizeof *tr);
  if (hdr) {
    tr->hdr = *hdr;
  } else {
    tr->hdr.version = STORM_TRACE_VERSION;
    tr->hdr.abi_version = STORM_TRACE_ABI_VERSION;
    tr->hdr.queues = 4;
    tr->hdr.view_rows = 256;
    tr->hdr.sampler_rows = 256;
    snprintf(tr->hdr.name, sizeof tr->hdr.name, "unnamed");
  }
}

void stormTraceFree(StormTrace *tr) {
  if (!tr) return;
  free(tr->ops);
  memset(tr, 0, sizeof *tr);
}

StormTraceStatus stormTracePush(StormTrace *tr, const StormOp *op) {
  if (!tr || !op) return STORM_TRACE_E_RANGE;
  if (tr->nops == tr->cap) {
    size_t ncap = tr->cap ? tr->cap * 2u : 64u;
    if (ncap < tr->cap || ncap > (SIZE_MAX / sizeof(StormOp))) return STORM_TRACE_E_NOMEM;
    StormOp *nb = realloc(tr->ops, ncap * sizeof(StormOp));
    if (!nb) return STORM_TRACE_E_NOMEM;
    tr->ops = nb;
    tr->cap = ncap;
  }
  tr->ops[tr->nops++] = *op;
  return STORM_TRACE_OK;
}

// JSON string writer (safe ASCII escape)
static int write_json_str(FILE *fp, const char *s) {
  if (fputc('"', fp) == EOF) return 0;
  for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
    unsigned char c = *p;
    if (c == '"' || c == '\\') {
      if (fprintf(fp, "\\%c", c) < 0) return 0;
    } else if (c < 0x20u || c >= 0x7fu) {
      if (fprintf(fp, "\\u%04x", (unsigned)c) < 0) return 0;
    } else {
      if (fputc((int)c, fp) == EOF) return 0;
    }
  }
  return fputc('"', fp) != EOF;
}

StormTraceStatus stormTraceWriteHeader(FILE *fp, const StormTraceHeader *hdr) {
  if (!fp || !hdr) return STORM_TRACE_E_RANGE;
  if (fprintf(fp, "{\"type\":\"header\",\"magic\":\"%s\",\"version\":%u,\"abi_version\":%u,"
                  "\"queues\":%u,\"view_rows\":%u,\"sampler_rows\":%u,\"name\":",
              STORM_TRACE_MAGIC, hdr->version, hdr->abi_version,
              hdr->queues, hdr->view_rows, hdr->sampler_rows) < 0) {
    return STORM_TRACE_E_IO;
  }
  if (!write_json_str(fp, hdr->name)) return STORM_TRACE_E_IO;
  if (fputs("}\n", fp) == EOF) return STORM_TRACE_E_IO;
  return ferror(fp) ? STORM_TRACE_E_IO : STORM_TRACE_OK;
}

StormTraceStatus stormTraceWriteOp(FILE *fp, const StormOp *op) {
  if (!fp || !op) return STORM_TRACE_E_RANGE;
  const char *name = stormOpKindName(op->kind);
  if (strcmp(name, "unknown") == 0) return STORM_TRACE_E_UNKNOWN_OP;

  int ok = 1;
  switch (op->kind) {
    case STORM_OP_VA_RESERVE:
      ok = fprintf(fp, "{\"type\":\"va_reserve\",\"va_slot\":%u,\"pages\":%u,\"commit\":%u}\n",
                   op->va_slot, op->width, op->flags) > 0;
      break;
    case STORM_OP_VA_FREE:
      ok = fprintf(fp, "{\"type\":\"va_free\",\"va_slot\":%u}\n", op->va_slot) > 0;
      break;
    case STORM_OP_HEAP_CREATE:
      ok = fprintf(fp, "{\"type\":\"heap_create\",\"id\":%u,\"heap_type\":%u,\"pages\":%u}\n",
                   op->id, op->sub_kind, op->width) > 0;
      break;
    case STORM_OP_HEAP_RELEASE:
      ok = fprintf(fp, "{\"type\":\"heap_release\",\"id\":%u}\n", op->id) > 0;
      break;
    case STORM_OP_DHEAP_CREATE:
      ok = fprintf(fp, "{\"type\":\"dheap_create\",\"id\":%u,\"dh_type\":%u,\"num_descs\":%u,\"shader_visible\":%u}\n",
                   op->id, op->sub_kind, op->width, op->flags) > 0;
      break;
    case STORM_OP_DHEAP_RELEASE:
      ok = fprintf(fp, "{\"type\":\"dheap_release\",\"id\":%u}\n", op->id) > 0;
      break;
    case STORM_OP_RES_CREATE:
      ok = fprintf(fp, "{\"type\":\"res_create\",\"id\":%u,\"kind\":%u,\"va_slot\":%u,\"va_off\":%u,"
                       "\"width\":%u,\"height\":%u,\"dxgi_fmt\":%u,\"flags\":%u,\"mips\":%u}\n",
                   op->id, op->sub_kind, op->va_slot, op->va_off,
                   op->width, op->height, op->dxgi_fmt, op->flags, op->mips) > 0;
      break;
    case STORM_OP_RES_RELEASE:
      ok = fprintf(fp, "{\"type\":\"res_release\",\"id\":%u}\n", op->id) > 0;
      break;
    case STORM_OP_RES_REVIVE:
      ok = fprintf(fp, "{\"type\":\"res_revive\",\"id\":%u}\n", op->id) > 0;
      break;
    case STORM_OP_VIEW_CREATE:
      ok = fprintf(fp, "{\"type\":\"view_create\",\"heap_id\":%u,\"slot\":%u,\"res_id\":%u,\"view_kind\":%u,\"dxgi_fmt\":%u}\n",
                   op->id, op->height, op->id2, op->sub_kind, op->dxgi_fmt) > 0;
      break;
    case STORM_OP_DESC_COPY:
      ok = fprintf(fp, "{\"type\":\"desc_copy\",\"dst_heap\":%u,\"dst_slot\":%u,\"src_heap\":%u,\"src_slot\":%u,\"count\":%u}\n",
                   op->id, op->height, op->id2, op->dxgi_fmt, op->width) > 0;
      break;
    case STORM_OP_MAP_PAGES:
      ok = fprintf(fp, "{\"type\":\"map_pages\",\"queue\":%u,\"va_slot\":%u,\"first_page\":%u,"
                       "\"num_pages\":%u,\"phys_base\":%u,\"unmap\":%u,\"flags\":%u}\n",
                   op->queue, op->va_slot, op->va_off, op->width, op->height,
                   op->sub_kind, op->flags) > 0;
      break;
    case STORM_OP_SUBMIT:
      ok = fprintf(fp, "{\"type\":\"submit\",\"queue\":%u,\"list_ops\":%u,\"root_heap_id\":%u,"
                       "\"root_slot_base\":%u,\"root_slot_count\":%u,\"target_res_id\":%u,"
                       "\"label_va_slot\":%u,\"label_off\":%u,\"label_val\":%llu,\"fault_inject\":%u}\n",
                   op->queue, op->width, op->id, op->dxgi_fmt, op->mips, op->id2,
                   op->aux_slot, op->aux_off, (unsigned long long)op->value, op->flags) > 0;
      break;
    case STORM_OP_FENCE_CREATE:
      ok = fprintf(fp, "{\"type\":\"fence_create\",\"id\":%u,\"initial\":%llu}\n",
                   op->id, (unsigned long long)op->value) > 0;
      break;
    case STORM_OP_FENCE_RELEASE:
      ok = fprintf(fp, "{\"type\":\"fence_release\",\"id\":%u}\n", op->id) > 0;
      break;
    case STORM_OP_FENCE_SIGNAL_GPU:
      ok = fprintf(fp, "{\"type\":\"fence_signal_gpu\",\"queue\":%u,\"id\":%u,\"value\":%llu}\n",
                   op->queue, op->id, (unsigned long long)op->value) > 0;
      break;
    case STORM_OP_FENCE_SIGNAL_CPU:
      ok = fprintf(fp, "{\"type\":\"fence_signal_cpu\",\"id\":%u,\"value\":%llu}\n",
                   op->id, (unsigned long long)op->value) > 0;
      break;
    case STORM_OP_FENCE_WAIT_GPU:
      ok = fprintf(fp, "{\"type\":\"fence_wait_gpu\",\"queue\":%u,\"id\":%u,\"value\":%llu}\n",
                   op->queue, op->id, (unsigned long long)op->value) > 0;
      break;
    case STORM_OP_LABEL_WRITE_GPU:
      ok = fprintf(fp, "{\"type\":\"label_write_gpu\",\"queue\":%u,\"va_slot\":%u,\"off\":%u,\"bytes\":%u,\"value\":%llu}\n",
                   op->queue, op->va_slot, op->va_off, op->width, (unsigned long long)op->value) > 0;
      break;
    case STORM_OP_LABEL_WAIT_GPU:
      ok = fprintf(fp, "{\"type\":\"label_wait_gpu\",\"queue\":%u,\"va_slot\":%u,\"off\":%u,\"bytes\":%u,\"cmp\":%u,\"value\":%llu}\n",
                   op->queue, op->va_slot, op->va_off, op->width, op->dxgi_fmt, (unsigned long long)op->value) > 0;
      break;
    case STORM_OP_BATCH_BEGIN:
      ok = fputs("{\"type\":\"batch_begin\"}\n", fp) != EOF;
      break;
    case STORM_OP_BATCH_END:
      ok = fputs("{\"type\":\"batch_end\"}\n", fp) != EOF;
      break;
    case STORM_OP_PRESENT:
      ok = fprintf(fp, "{\"type\":\"present\",\"queue\":%u,\"res_id\":%u,\"token\":%llu,\"flags\":%u}\n",
                   op->queue, op->id, (unsigned long long)op->value, op->flags) > 0;
      break;
    case STORM_OP_FRAME_PACE_WAIT:
      ok = fprintf(fp, "{\"type\":\"frame_pace_wait\",\"event_type\":%u,\"timeout_ms\":%llu,\"max_in_flight\":%u}\n",
                   op->sub_kind, (unsigned long long)op->value, op->height) > 0;
      break;
    case STORM_OP_DRAIN:
      ok = fputs("{\"type\":\"drain\"}\n", fp) != EOF;
      break;
  }
  return (ok && !ferror(fp)) ? STORM_TRACE_OK : STORM_TRACE_E_IO;
}

StormTraceStatus stormTraceSaveFile(const char *path, const StormTrace *tr, char err[256]) {
  if (!path || !*path || !tr) {
    set_err(err, "invalid arguments to stormTraceSaveFile");
    return STORM_TRACE_E_RANGE;
  }
  char tmpl[1024];
  int n = snprintf(tmpl, sizeof tmpl, "%s.tmp.XXXXXX", path);
  if (n < 0 || (size_t)n >= sizeof tmpl) {
    set_err(err, "path too long: %s", path);
    return STORM_TRACE_E_IO;
  }
  int fd = mkstemp(tmpl);
  if (fd < 0) {
    set_err(err, "mkstemp(%s) failed: %s", tmpl, strerror(errno));
    return STORM_TRACE_E_IO;
  }
  FILE *fp = fdopen(fd, "w");
  if (!fp) {
    int e = errno;
    close(fd);
    unlink(tmpl);
    set_err(err, "fdopen failed: %s", strerror(e));
    return STORM_TRACE_E_IO;
  }
  StormTraceStatus st = stormTraceWriteHeader(fp, &tr->hdr);
  if (st != STORM_TRACE_OK) {
    set_err(err, "write header(%s) failed: %s", tmpl, stormTraceStatusName(st));
  }
  for (size_t i = 0; st == STORM_TRACE_OK && i < tr->nops; i++) {
    st = stormTraceWriteOp(fp, &tr->ops[i]);
    if (st != STORM_TRACE_OK) {
      set_err(err, "write op %zu(%s) failed: %s", i, tmpl, stormTraceStatusName(st));
    }
  }
  if (st == STORM_TRACE_OK && (fflush(fp) != 0 || fsync(fileno(fp)) != 0)) {
    st = STORM_TRACE_E_IO;
    set_err(err, "flush/fsync(%s) failed: %s", tmpl, strerror(errno));
  }
  if (fclose(fp) != 0 && st == STORM_TRACE_OK) {
    st = STORM_TRACE_E_IO;
    set_err(err, "fclose(%s) failed: %s", tmpl, strerror(errno));
  }
  if (st != STORM_TRACE_OK) {
    unlink(tmpl);
    return st;
  }
  if (rename(tmpl, path) != 0) {
    int e = errno;
    unlink(tmpl);
    set_err(err, "rename(%s -> %s) failed: %s", tmpl, path, strerror(e));
    return STORM_TRACE_E_IO;
  }
  const char *slash = strrchr(path, '/');
  char dir[1024];
  const char *dirp = ".";
  if (slash) {
    size_t dlen = (slash == path) ? 1u : (size_t)(slash - path);
    if (dlen >= sizeof dir) {
      set_err(err, "parent dir path too long: %s", path);
      return STORM_TRACE_E_IO;
    }
    memcpy(dir, path, dlen);
    dir[dlen] = '\0';
    dirp = dir;
  }
  int dfd = open(dirp, O_RDONLY | O_DIRECTORY);
  if (dfd < 0) {
    set_err(err, "open parent dir %s failed: %s", dirp, strerror(errno));
    return STORM_TRACE_E_IO;
  }
  if (fsync(dfd) != 0) {
    int e = errno;
    close(dfd);
    set_err(err, "fsync(%s) failed: %s", dirp, strerror(e));
    return STORM_TRACE_E_IO;
  }
  close(dfd);
  return STORM_TRACE_OK;
}

// Strict flat JSON object parser (one JSONL line)
typedef struct {
  char key[32];
  int is_str;
  char sval[128];
  uint64_t uval;
} JsonField;

static void skip_ws(const char **p, const char *end) {
  while (*p < end && (**p == ' ' || **p == '\t' || **p == '\r')) (*p)++;
}

static int hex_val(char ch) {
  if (ch >= '0' && ch <= '9') return ch - '0';
  if (ch >= 'a' && ch <= 'f') return 10 + (ch - 'a');
  if (ch >= 'A' && ch <= 'F') return 10 + (ch - 'A');
  return -1;
}

static int parse_json_string(const char **p, const char *end, char *out, size_t cap) {
  if (*p >= end || **p != '"') return 0;
  (*p)++;
  size_t len = 0;
  while (*p < end && **p != '"') {
    unsigned char c = (unsigned char)**p;
    if (c < 0x20u) return 0;
    if (c == '\\') {
      (*p)++;
      if (*p >= end) return 0;
      char esc = **p;
      if (esc == '"' || esc == '\\' || esc == '/') c = (unsigned char)esc;
      else if (esc == 'n') c = '\n';
      else if (esc == 't') c = '\t';
      else if (esc == 'r') c = '\r';
      else if (esc == 'b') c = '\b';
      else if (esc == 'f') c = '\f';
      else if (esc == 'u') {
        if (end - *p < 5) return 0;
        int d0 = hex_val((*p)[1]), d1 = hex_val((*p)[2]), d2 = hex_val((*p)[3]), d3 = hex_val((*p)[4]);
        if (d0 < 0 || d1 < 0 || d2 < 0 || d3 < 0) return 0;
        unsigned cp = ((unsigned)d0 << 12) | ((unsigned)d1 << 8) | ((unsigned)d2 << 4) | (unsigned)d3;
        // Reject embedded NUL (\u0000) and non-byte codepoints (> 0xff).
        if (cp == 0u || cp > 0xffu) return 0;
        c = (unsigned char)cp;
        *p += 4;
      } else {
        return 0;
      }
    }
    if (len + 1 >= cap) return 0;
    out[len++] = (char)c;
    (*p)++;
  }
  if (*p >= end || **p != '"') return 0;
  (*p)++;
  out[len] = '\0';
  return 1;
}

static int parse_json_u64(const char **p, const char *end, uint64_t *out) {
  if (*p >= end || !isdigit((unsigned char)**p)) return 0;
  if (**p == '0' && (*p + 1) < end && isdigit((unsigned char)(*p)[1])) return 0; // no leading zeros in JSON
  uint64_t v = 0;
  while (*p < end && isdigit((unsigned char)**p)) {
    uint64_t d = (uint64_t)(**p - '0');
    if (v > (UINT64_MAX - d) / 10ull) return 0;
    v = v * 10ull + d;
    (*p)++;
  }
  // Reject fractional/exponent numbers where unsigned int is required
  if (*p < end && (**p == '.' || **p == 'e' || **p == 'E')) return 0;
  *out = v;
  return 1;
}

enum { MAX_JSON_FIELDS = 24 };

static StormTraceStatus parse_json_object(const char *line, size_t len, JsonField fields[MAX_JSON_FIELDS],
                                          size_t *out_n, uint32_t line_no, char err[256]) {
  const char *p = line;
  const char *end = line + len;
  skip_ws(&p, end);
  if (p >= end || *p != '{') {
    set_err(err, "line %u: expected '{'", line_no);
    return STORM_TRACE_E_SYNTAX;
  }
  p++;
  size_t n = 0;
  skip_ws(&p, end);
  if (p < end && *p == '}') {
    p++;
    skip_ws(&p, end);
    if (p != end) {
      set_err(err, "line %u: trailing bytes after '}'", line_no);
      return STORM_TRACE_E_SYNTAX;
    }
    *out_n = 0;
    return STORM_TRACE_OK;
  }
  for (;;) {
    skip_ws(&p, end);
    if (n >= MAX_JSON_FIELDS) {
      set_err(err, "line %u: too many fields", line_no);
      return STORM_TRACE_E_SYNTAX;
    }
    JsonField *f = &fields[n];
    memset(f, 0, sizeof *f);
    if (!parse_json_string(&p, end, f->key, sizeof f->key) || f->key[0] == '\0') {
      set_err(err, "line %u: invalid field key", line_no);
      return STORM_TRACE_E_SYNTAX;
    }
    for (size_t k = 0; k < n; k++) {
      if (strcmp(fields[k].key, f->key) == 0) {
        set_err(err, "line %u: duplicate field '%s'", line_no, f->key);
        return STORM_TRACE_E_DUP_FIELD;
      }
    }
    skip_ws(&p, end);
    if (p >= end || *p != ':') {
      set_err(err, "line %u: expected ':' after '%s'", line_no, f->key);
      return STORM_TRACE_E_SYNTAX;
    }
    p++;
    skip_ws(&p, end);
    if (p >= end) {
      set_err(err, "line %u: truncated value for '%s'", line_no, f->key);
      return STORM_TRACE_E_SYNTAX;
    }
    if (*p == '"') {
      f->is_str = 1;
      if (!parse_json_string(&p, end, f->sval, sizeof f->sval)) {
        set_err(err, "line %u: malformed string for '%s'", line_no, f->key);
        return STORM_TRACE_E_SYNTAX;
      }
    } else {
      f->is_str = 0;
      if (!parse_json_u64(&p, end, &f->uval)) {
        set_err(err, "line %u: expected unsigned integer for '%s'", line_no, f->key);
        return STORM_TRACE_E_RANGE;
      }
    }
    n++;
    skip_ws(&p, end);
    if (p >= end) {
      set_err(err, "line %u: truncated JSON object (missing '}')", line_no);
      return STORM_TRACE_E_SYNTAX;
    }
    if (*p == '}') {
      p++;
      break;
    }
    if (*p != ',') {
      set_err(err, "line %u: expected ',' or '}'", line_no);
      return STORM_TRACE_E_SYNTAX;
    }
    p++;
  }
  skip_ws(&p, end);
  if (p != end) {
    set_err(err, "line %u: trailing garbage after '}'", line_no);
    return STORM_TRACE_E_SYNTAX;
  }
  *out_n = n;
  return STORM_TRACE_OK;
}

static int take_u32(const JsonField *f, uint32_t *dst) {
  if (f->is_str || f->uval > UINT32_MAX) return 0;
  *dst = (uint32_t)f->uval;
  return 1;
}

static int take_u64(const JsonField *f, uint64_t *dst) {
  if (f->is_str) return 0;
  *dst = f->uval;
  return 1;
}

static StormTraceStatus decode_header(const JsonField *fields, size_t n, StormTraceHeader *hdr,
                                      uint32_t line_no, char err[256]) {
  memset(hdr, 0, sizeof *hdr);
  char magic[32] = "";
  uint32_t seen = 0;
  for (size_t i = 0; i < n; i++) {
    const JsonField *f = &fields[i];
    if (strcmp(f->key, "type") == 0) {
      continue;
    } else if (strcmp(f->key, "magic") == 0) {
      if (!f->is_str) { set_err(err, "line %u: magic must be string", line_no); return STORM_TRACE_E_MAGIC; }
      snprintf(magic, sizeof magic, "%s", f->sval);
      seen |= 1u << 0;
    } else if (strcmp(f->key, "version") == 0) {
      if (!take_u32(f, &hdr->version)) { set_err(err, "line %u: bad version", line_no); return STORM_TRACE_E_VERSION; }
      seen |= 1u << 1;
    } else if (strcmp(f->key, "abi_version") == 0) {
      if (!take_u32(f, &hdr->abi_version)) { set_err(err, "line %u: bad abi_version", line_no); return STORM_TRACE_E_ABI; }
      seen |= 1u << 2;
    } else if (strcmp(f->key, "queues") == 0) {
      if (!take_u32(f, &hdr->queues)) { set_err(err, "line %u: bad queues", line_no); return STORM_TRACE_E_RANGE; }
      seen |= 1u << 3;
    } else if (strcmp(f->key, "view_rows") == 0) {
      if (!take_u32(f, &hdr->view_rows)) { set_err(err, "line %u: bad view_rows", line_no); return STORM_TRACE_E_RANGE; }
      seen |= 1u << 4;
    } else if (strcmp(f->key, "sampler_rows") == 0) {
      if (!take_u32(f, &hdr->sampler_rows)) { set_err(err, "line %u: bad sampler_rows", line_no); return STORM_TRACE_E_RANGE; }
      seen |= 1u << 5;
    } else if (strcmp(f->key, "name") == 0) {
      if (!f->is_str) { set_err(err, "line %u: name must be string", line_no); return STORM_TRACE_E_SYNTAX; }
      snprintf(hdr->name, sizeof hdr->name, "%s", f->sval);
      seen |= 1u << 6;
    } else {
      set_err(err, "line %u: unknown header field '%s'", line_no, f->key);
      return STORM_TRACE_E_UNKNOWN_FIELD;
    }
  }
  if ((seen & 0x3fu) != 0x3fu) {
    set_err(err, "line %u: header missing required fields (mask=0x%x)", line_no, seen);
    return STORM_TRACE_E_NO_HEADER;
  }
  if (strcmp(magic, STORM_TRACE_MAGIC) != 0) {
    set_err(err, "line %u: bad magic '%s' (expected '%s')", line_no, magic, STORM_TRACE_MAGIC);
    return STORM_TRACE_E_MAGIC;
  }
  if (hdr->version != STORM_TRACE_VERSION) {
    set_err(err, "line %u: unsupported trace version %u (expected %u)", line_no, hdr->version, STORM_TRACE_VERSION);
    return STORM_TRACE_E_VERSION;
  }
  if (hdr->abi_version != STORM_TRACE_ABI_VERSION) {
    set_err(err, "line %u: unsupported abi_version %u (expected %u)", line_no, hdr->abi_version, STORM_TRACE_ABI_VERSION);
    return STORM_TRACE_E_ABI;
  }
  if (!hdr->queues || hdr->queues > STORM_TRACE_MAX_QUEUES ||
      hdr->view_rows < 4 || hdr->view_rows > 65536 ||
      hdr->sampler_rows < 4 || hdr->sampler_rows > 4096) {
    set_err(err, "line %u: header limits out of range (queues=%u view_rows=%u sampler_rows=%u)",
            line_no, hdr->queues, hdr->view_rows, hdr->sampler_rows);
    return STORM_TRACE_E_RANGE;
  }
  return STORM_TRACE_OK;
}

static StormTraceStatus decode_op(const StormTraceHeader *hdr, StormOpKind kind, const JsonField *fields, size_t n,
                                  StormOp *op, uint32_t line_no, char err[256]) {
  memset(op, 0, sizeof *op);
  op->kind = kind;
  op->line_no = line_no;
  uint32_t seen = 0;

  for (size_t i = 0; i < n; i++) {
    const JsonField *f = &fields[i];
    if (strcmp(f->key, "type") == 0) continue;

    int ok = 0;
    int known = 1;
    switch (kind) {
      case STORM_OP_VA_RESERVE:
        if (strcmp(f->key, "va_slot") == 0)      { ok = take_u32(f, &op->va_slot); seen |= 1u << 0; }
        else if (strcmp(f->key, "pages") == 0)   { ok = take_u32(f, &op->width);   seen |= 1u << 1; }
        else if (strcmp(f->key, "commit") == 0)  { ok = take_u32(f, &op->flags);   seen |= 1u << 2; }
        else known = 0;
        break;
      case STORM_OP_VA_FREE:
        if (strcmp(f->key, "va_slot") == 0)      { ok = take_u32(f, &op->va_slot); seen |= 1u << 0; }
        else known = 0;
        break;
      case STORM_OP_HEAP_CREATE:
        if (strcmp(f->key, "id") == 0)           { ok = take_u32(f, &op->id);       seen |= 1u << 0; }
        else if (strcmp(f->key, "heap_type") == 0){ ok = take_u32(f, &op->sub_kind); seen |= 1u << 1; }
        else if (strcmp(f->key, "pages") == 0)   { ok = take_u32(f, &op->width);    seen |= 1u << 2; }
        else known = 0;
        break;
      case STORM_OP_HEAP_RELEASE:
      case STORM_OP_DHEAP_RELEASE:
      case STORM_OP_RES_RELEASE:
      case STORM_OP_RES_REVIVE:
      case STORM_OP_FENCE_RELEASE:
        if (strcmp(f->key, "id") == 0)           { ok = take_u32(f, &op->id);       seen |= 1u << 0; }
        else known = 0;
        break;
      case STORM_OP_DHEAP_CREATE:
        if (strcmp(f->key, "id") == 0)              { ok = take_u32(f, &op->id);       seen |= 1u << 0; }
        else if (strcmp(f->key, "dh_type") == 0)    { ok = take_u32(f, &op->sub_kind); seen |= 1u << 1; }
        else if (strcmp(f->key, "num_descs") == 0)  { ok = take_u32(f, &op->width);    seen |= 1u << 2; }
        else if (strcmp(f->key, "shader_visible")==0){ ok = take_u32(f, &op->flags);   seen |= 1u << 3; }
        else known = 0;
        break;
      case STORM_OP_RES_CREATE:
        if (strcmp(f->key, "id") == 0)           { ok = take_u32(f, &op->id);       seen |= 1u << 0; }
        else if (strcmp(f->key, "kind") == 0)    { ok = take_u32(f, &op->sub_kind); seen |= 1u << 1; }
        else if (strcmp(f->key, "va_slot") == 0) { ok = take_u32(f, &op->va_slot);  seen |= 1u << 2; }
        else if (strcmp(f->key, "va_off") == 0)  { ok = take_u32(f, &op->va_off);   seen |= 1u << 3; }
        else if (strcmp(f->key, "width") == 0)   { ok = take_u32(f, &op->width);    seen |= 1u << 4; }
        else if (strcmp(f->key, "height") == 0)  { ok = take_u32(f, &op->height);   seen |= 1u << 5; }
        else if (strcmp(f->key, "dxgi_fmt") == 0){ ok = take_u32(f, &op->dxgi_fmt); seen |= 1u << 6; }
        else if (strcmp(f->key, "flags") == 0)   { ok = take_u32(f, &op->flags);    seen |= 1u << 7; }
        else if (strcmp(f->key, "mips") == 0)    { ok = take_u32(f, &op->mips);     seen |= 1u << 8; }
        else known = 0;
        break;
      case STORM_OP_VIEW_CREATE:
        if (strcmp(f->key, "heap_id") == 0)       { ok = take_u32(f, &op->id);       seen |= 1u << 0; }
        else if (strcmp(f->key, "slot") == 0)     { ok = take_u32(f, &op->height);   seen |= 1u << 1; }
        else if (strcmp(f->key, "res_id") == 0)   { ok = take_u32(f, &op->id2);      seen |= 1u << 2; }
        else if (strcmp(f->key, "view_kind") == 0){ ok = take_u32(f, &op->sub_kind); seen |= 1u << 3; }
        else if (strcmp(f->key, "dxgi_fmt") == 0) { ok = take_u32(f, &op->dxgi_fmt); seen |= 1u << 4; }
        else known = 0;
        break;
      case STORM_OP_DESC_COPY:
        if (strcmp(f->key, "dst_heap") == 0)      { ok = take_u32(f, &op->id);       seen |= 1u << 0; }
        else if (strcmp(f->key, "dst_slot") == 0) { ok = take_u32(f, &op->height);   seen |= 1u << 1; }
        else if (strcmp(f->key, "src_heap") == 0) { ok = take_u32(f, &op->id2);      seen |= 1u << 2; }
        else if (strcmp(f->key, "src_slot") == 0) { ok = take_u32(f, &op->dxgi_fmt); seen |= 1u << 3; }
        else if (strcmp(f->key, "count") == 0)    { ok = take_u32(f, &op->width);    seen |= 1u << 4; }
        else known = 0;
        break;
      case STORM_OP_MAP_PAGES:
        if (strcmp(f->key, "queue") == 0)          { ok = take_u32(f, &op->queue);    seen |= 1u << 0; }
        else if (strcmp(f->key, "va_slot") == 0)   { ok = take_u32(f, &op->va_slot);  seen |= 1u << 1; }
        else if (strcmp(f->key, "first_page") == 0){ ok = take_u32(f, &op->va_off);   seen |= 1u << 2; }
        else if (strcmp(f->key, "num_pages") == 0) { ok = take_u32(f, &op->width);    seen |= 1u << 3; }
        else if (strcmp(f->key, "phys_base") == 0) { ok = take_u32(f, &op->height);   seen |= 1u << 4; }
        else if (strcmp(f->key, "unmap") == 0)     { ok = take_u32(f, &op->sub_kind); seen |= 1u << 5; }
        else if (strcmp(f->key, "flags") == 0)     { ok = take_u32(f, &op->flags);    seen |= 1u << 6; }
        else known = 0;
        break;
      case STORM_OP_SUBMIT:
        if (strcmp(f->key, "queue") == 0)               { ok = take_u32(f, &op->queue);    seen |= 1u << 0; }
        else if (strcmp(f->key, "list_ops") == 0)       { ok = take_u32(f, &op->width);    seen |= 1u << 1; }
        else if (strcmp(f->key, "root_heap_id") == 0)   { ok = take_u32(f, &op->id);       seen |= 1u << 2; }
        else if (strcmp(f->key, "root_slot_base") == 0) { ok = take_u32(f, &op->dxgi_fmt); seen |= 1u << 3; }
        else if (strcmp(f->key, "root_slot_count") == 0){ ok = take_u32(f, &op->mips);     seen |= 1u << 4; }
        else if (strcmp(f->key, "target_res_id") == 0)  { ok = take_u32(f, &op->id2);      seen |= 1u << 5; }
        else if (strcmp(f->key, "label_va_slot") == 0)  { ok = take_u32(f, &op->aux_slot); seen |= 1u << 6; }
        else if (strcmp(f->key, "label_off") == 0)      { ok = take_u32(f, &op->aux_off);  seen |= 1u << 7; }
        else if (strcmp(f->key, "label_val") == 0)      { ok = take_u64(f, &op->value);    seen |= 1u << 8; }
        else if (strcmp(f->key, "fault_inject") == 0)   { ok = take_u32(f, &op->flags);    seen |= 1u << 9; }
        else known = 0;
        break;
      case STORM_OP_FENCE_CREATE:
        if (strcmp(f->key, "id") == 0)          { ok = take_u32(f, &op->id);    seen |= 1u << 0; }
        else if (strcmp(f->key, "initial") == 0){ ok = take_u64(f, &op->value); seen |= 1u << 1; }
        else known = 0;
        break;
      case STORM_OP_FENCE_SIGNAL_GPU:
      case STORM_OP_FENCE_WAIT_GPU:
        if (strcmp(f->key, "queue") == 0)     { ok = take_u32(f, &op->queue); seen |= 1u << 0; }
        else if (strcmp(f->key, "id") == 0)   { ok = take_u32(f, &op->id);    seen |= 1u << 1; }
        else if (strcmp(f->key, "value") == 0){ ok = take_u64(f, &op->value); seen |= 1u << 2; }
        else known = 0;
        break;
      case STORM_OP_FENCE_SIGNAL_CPU:
        if (strcmp(f->key, "id") == 0)        { ok = take_u32(f, &op->id);    seen |= 1u << 0; }
        else if (strcmp(f->key, "value") == 0){ ok = take_u64(f, &op->value); seen |= 1u << 1; }
        else known = 0;
        break;
      case STORM_OP_LABEL_WRITE_GPU:
        if (strcmp(f->key, "queue") == 0)       { ok = take_u32(f, &op->queue);   seen |= 1u << 0; }
        else if (strcmp(f->key, "va_slot") == 0){ ok = take_u32(f, &op->va_slot); seen |= 1u << 1; }
        else if (strcmp(f->key, "off") == 0)    { ok = take_u32(f, &op->va_off);  seen |= 1u << 2; }
        else if (strcmp(f->key, "bytes") == 0)  { ok = take_u32(f, &op->width);   seen |= 1u << 3; }
        else if (strcmp(f->key, "value") == 0)  { ok = take_u64(f, &op->value);   seen |= 1u << 4; }
        else known = 0;
        break;
      case STORM_OP_LABEL_WAIT_GPU:
        if (strcmp(f->key, "queue") == 0)       { ok = take_u32(f, &op->queue);    seen |= 1u << 0; }
        else if (strcmp(f->key, "va_slot") == 0){ ok = take_u32(f, &op->va_slot);  seen |= 1u << 1; }
        else if (strcmp(f->key, "off") == 0)    { ok = take_u32(f, &op->va_off);   seen |= 1u << 2; }
        else if (strcmp(f->key, "bytes") == 0)  { ok = take_u32(f, &op->width);    seen |= 1u << 3; }
        else if (strcmp(f->key, "cmp") == 0)    { ok = take_u32(f, &op->dxgi_fmt); seen |= 1u << 4; }
        else if (strcmp(f->key, "value") == 0)  { ok = take_u64(f, &op->value);    seen |= 1u << 5; }
        else known = 0;
        break;
      case STORM_OP_PRESENT:
        if (strcmp(f->key, "queue") == 0)       { ok = take_u32(f, &op->queue); seen |= 1u << 0; }
        else if (strcmp(f->key, "res_id") == 0) { ok = take_u32(f, &op->id);    seen |= 1u << 1; }
        else if (strcmp(f->key, "token") == 0)  { ok = take_u64(f, &op->value); seen |= 1u << 2; }
        else if (strcmp(f->key, "flags") == 0)  { ok = take_u32(f, &op->flags); seen |= 1u << 3; }
        else known = 0;
        break;
      case STORM_OP_FRAME_PACE_WAIT:
        if (strcmp(f->key, "event_type") == 0)       { ok = take_u32(f, &op->sub_kind); seen |= 1u << 0; }
        else if (strcmp(f->key, "timeout_ms") == 0)  { ok = take_u64(f, &op->value);    seen |= 1u << 1; }
        else if (strcmp(f->key, "max_in_flight") == 0){ ok = take_u32(f, &op->height);  seen |= 1u << 2; }
        else known = 0;
        break;
      case STORM_OP_BATCH_BEGIN:
      case STORM_OP_BATCH_END:
      case STORM_OP_DRAIN:
        known = 0;
        break;
    }
    if (!known) {
      set_err(err, "line %u: unknown field '%s' for op '%s'", line_no, f->key, stormOpKindName(kind));
      return STORM_TRACE_E_UNKNOWN_FIELD;
    }
    if (!ok) {
      set_err(err, "line %u: out-of-range or wrong type for '%s' in '%s'", line_no, f->key, stormOpKindName(kind));
      return STORM_TRACE_E_RANGE;
    }
  }

  // Validate required fields and domain ranges per op kind.
  uint32_t req_mask = 0;
  switch (kind) {
    case STORM_OP_VA_RESERVE:       req_mask = 0x03u; break; // va_slot, pages
    case STORM_OP_VA_FREE:          req_mask = 0x01u; break; // va_slot
    case STORM_OP_HEAP_CREATE:      req_mask = 0x05u; break; // id, pages
    case STORM_OP_HEAP_RELEASE:
    case STORM_OP_DHEAP_RELEASE:
    case STORM_OP_RES_RELEASE:
    case STORM_OP_RES_REVIVE:
    case STORM_OP_FENCE_RELEASE:
    case STORM_OP_FENCE_CREATE:     req_mask = 0x01u; break; // id
    case STORM_OP_DHEAP_CREATE:     req_mask = 0x05u; break; // id, num_descs
    case STORM_OP_RES_CREATE:       req_mask = 0x13u; break; // id, kind, width
    case STORM_OP_VIEW_CREATE:      req_mask = 0x0fu; break; // heap_id, slot, res_id, view_kind
    case STORM_OP_DESC_COPY:        req_mask = 0x1fu; break; // dst_heap, dst_slot, src_heap, src_slot, count
    case STORM_OP_MAP_PAGES:        req_mask = 0x0bu; break; // queue, va_slot, num_pages
    case STORM_OP_SUBMIT:           req_mask = 0x01u; break; // queue
    case STORM_OP_FENCE_SIGNAL_GPU:
    case STORM_OP_FENCE_WAIT_GPU:   req_mask = 0x07u; break; // queue, id, value
    case STORM_OP_FENCE_SIGNAL_CPU: req_mask = 0x03u; break; // id, value
    case STORM_OP_LABEL_WRITE_GPU:  req_mask = 0x1bu; break; // queue, va_slot, bytes, value
    case STORM_OP_LABEL_WAIT_GPU:   req_mask = 0x3bu; break; // queue, va_slot, bytes, cmp, value
    case STORM_OP_PRESENT:          req_mask = 0x03u; break; // queue, res_id
    case STORM_OP_FRAME_PACE_WAIT:  req_mask = 0x03u; break; // event_type, timeout_ms
    case STORM_OP_BATCH_BEGIN:
    case STORM_OP_BATCH_END:
    case STORM_OP_DRAIN:            req_mask = 0x00u; break;
  }
  if ((seen & req_mask) != req_mask) {
    set_err(err, "line %u: op '%s' missing required fields (have=0x%x want=0x%x)",
            line_no, stormOpKindName(kind), seen, req_mask);
    return STORM_TRACE_E_RANGE;
  }
  if ((kind == STORM_OP_MAP_PAGES || kind == STORM_OP_SUBMIT || kind == STORM_OP_FENCE_SIGNAL_GPU ||
       kind == STORM_OP_FENCE_WAIT_GPU || kind == STORM_OP_LABEL_WRITE_GPU || kind == STORM_OP_LABEL_WAIT_GPU ||
       kind == STORM_OP_PRESENT) && op->queue >= hdr->queues) {
    set_err(err, "line %u: queue %u >= header queues %u", line_no, op->queue, hdr->queues);
    return STORM_TRACE_E_RANGE;
  }
  if ((kind == STORM_OP_VA_RESERVE || kind == STORM_OP_HEAP_CREATE || kind == STORM_OP_DHEAP_CREATE ||
       kind == STORM_OP_DESC_COPY || kind == STORM_OP_MAP_PAGES) && op->width == 0) {
    set_err(err, "line %u: op '%s' requires positive count/pages", line_no, stormOpKindName(kind));
    return STORM_TRACE_E_RANGE;
  }
  if (kind == STORM_OP_LABEL_WRITE_GPU || kind == STORM_OP_LABEL_WAIT_GPU) {
    if (op->width != 4u && op->width != 8u) {
      set_err(err, "line %u: label bytes must be 4 or 8, got %u", line_no, op->width);
      return STORM_TRACE_E_RANGE;
    }
    if (kind == STORM_OP_LABEL_WAIT_GPU && op->dxgi_fmt > STORM_CMP_GT) {
      set_err(err, "line %u: invalid label cmp %u", line_no, op->dxgi_fmt);
      return STORM_TRACE_E_RANGE;
    }
  }
  return STORM_TRACE_OK;
}

StormTraceStatus stormTraceLoadBuf(const char *buf, size_t len, StormTrace *out, char err[256]) {
  if (!buf || !out) {
    set_err(err, "null argument to stormTraceLoadBuf");
    return STORM_TRACE_E_RANGE;
  }
  memset(out, 0, sizeof *out);
  // Reject embedded NUL bytes anywhere in the trace payload.
  if (memchr(buf, '\0', len) != NULL) {
    set_err(err, "trace contains embedded NUL byte");
    return STORM_TRACE_E_SYNTAX;
  }

  int have_header = 0;
  uint32_t line_no = 0;
  size_t pos = 0;
  while (pos < len) {
    line_no++;
    size_t start = pos;
    while (pos < len && buf[pos] != '\n') pos++;
    size_t line_len = pos - start;
    if (pos < len && buf[pos] == '\n') pos++;
    if (line_len > STORM_TRACE_MAX_LINE) {
      set_err(err, "line %u: exceeds max line length %u", line_no, STORM_TRACE_MAX_LINE);
      stormTraceFree(out);
      return STORM_TRACE_E_SYNTAX;
    }

    const char *ls = buf + start;
    const char *le = ls + line_len;
    skip_ws(&ls, le);
    if (ls == le) continue; // skip blank lines

    JsonField fields[MAX_JSON_FIELDS];
    size_t nf = 0;
    StormTraceStatus st = parse_json_object(ls, (size_t)(le - ls), fields, &nf, line_no, err);
    if (st != STORM_TRACE_OK) { stormTraceFree(out); return st; }

    const char *type_s = NULL;
    for (size_t i = 0; i < nf; i++) {
      if (strcmp(fields[i].key, "type") == 0) {
        if (!fields[i].is_str) {
          set_err(err, "line %u: 'type' must be a string", line_no);
          stormTraceFree(out);
          return STORM_TRACE_E_SYNTAX;
        }
        type_s = fields[i].sval;
        break;
      }
    }
    if (!type_s || !*type_s) {
      set_err(err, "line %u: missing 'type' field", line_no);
      stormTraceFree(out);
      return STORM_TRACE_E_SYNTAX;
    }

    if (strcmp(type_s, "header") == 0) {
      if (have_header) {
        set_err(err, "line %u: duplicate header record", line_no);
        stormTraceFree(out);
        return STORM_TRACE_E_DUP_HEADER;
      }
      st = decode_header(fields, nf, &out->hdr, line_no, err);
      if (st != STORM_TRACE_OK) { stormTraceFree(out); return st; }
      have_header = 1;
      continue;
    }

    if (!have_header) {
      set_err(err, "line %u: record '%s' before required 'header' record", line_no, type_s);
      stormTraceFree(out);
      return STORM_TRACE_E_NO_HEADER;
    }

    StormOpKind kind;
    if (!parse_op_kind(type_s, &kind)) {
      set_err(err, "line %u: unknown op type '%s'", line_no, type_s);
      stormTraceFree(out);
      return STORM_TRACE_E_UNKNOWN_OP;
    }
    StormOp op;
    st = decode_op(&out->hdr, kind, fields, nf, &op, line_no, err);
    if (st != STORM_TRACE_OK) { stormTraceFree(out); return st; }
    st = stormTracePush(out, &op);
    if (st != STORM_TRACE_OK) {
      set_err(err, "line %u: out of memory", line_no);
      stormTraceFree(out);
      return st;
    }
  }

  if (!have_header) {
    set_err(err, "empty trace: missing header");
    stormTraceFree(out);
    return STORM_TRACE_E_NO_HEADER;
  }
  if (out->nops == 0) {
    set_err(err, "trace has header but 0 operations");
    stormTraceFree(out);
    return STORM_TRACE_E_EMPTY;
  }
  return STORM_TRACE_OK;
}

StormTraceStatus stormTraceLoadFile(const char *path, StormTrace *out, char err[256]) {
  if (!path || !*path || !out) {
    set_err(err, "invalid arguments to stormTraceLoadFile");
    return STORM_TRACE_E_RANGE;
  }
  struct stat st_buf;
  if (lstat(path, &st_buf) != 0) {
    set_err(err, "cannot stat %s: %s", path, strerror(errno));
    return STORM_TRACE_E_IO;
  }
  if (!S_ISREG(st_buf.st_mode)) {
    set_err(err, "%s is not a regular file", path);
    return STORM_TRACE_E_IO;
  }
  if (st_buf.st_size < 0 || (uint64_t)st_buf.st_size > (64ull << 20)) {
    set_err(err, "%s exceeds 64 MiB limit", path);
    return STORM_TRACE_E_IO;
  }
  int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
  if (fd < 0) {
    set_err(err, "cannot open %s: %s", path, strerror(errno));
    return STORM_TRACE_E_IO;
  }
  struct stat fd_st;
  if (fstat(fd, &fd_st) != 0 || !S_ISREG(fd_st.st_mode) ||
      fd_st.st_dev != st_buf.st_dev || fd_st.st_ino != st_buf.st_ino) {
    close(fd);
    set_err(err, "%s changed or is not a regular file", path);
    return STORM_TRACE_E_IO;
  }
  if (fd_st.st_size < 0 || (uint64_t)fd_st.st_size > (64ull << 20)) {
    close(fd);
    set_err(err, "%s exceeds 64 MiB limit", path);
    return STORM_TRACE_E_IO;
  }
  size_t sz = (size_t)fd_st.st_size;
  char *buf = malloc(sz ? sz : 1u);
  if (!buf) {
    close(fd);
    set_err(err, "out of memory reading %s", path);
    return STORM_TRACE_E_NOMEM;
  }
  size_t off = 0;
  while (off < sz) {
    ssize_t r = read(fd, buf + off, sz - off);
    if (r < 0) {
      if (errno == EINTR) continue;
      int e = errno;
      free(buf);
      close(fd);
      set_err(err, "read(%s) failed: %s", path, strerror(e));
      return STORM_TRACE_E_IO;
    }
    if (r == 0) break;
    off += (size_t)r;
  }
  char extra = 0;
  ssize_t er = read(fd, &extra, 1);
  close(fd);
  if (off != sz || er > 0) {
    free(buf);
    set_err(err, "%s changed size during read", path);
    return STORM_TRACE_E_IO;
  }
  StormTraceStatus st = stormTraceLoadBuf(buf, off, out, err);
  free(buf);
  return st;
}
