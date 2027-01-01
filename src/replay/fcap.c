// fcap.c: reads, writes and checks the frame-capture format (fcap.h). Pure C11 + CommonCrypto SHA-256; no raw struct dumps.
#define _DARWIN_C_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "fcap.h"
#include "fcap_msaa.h"

#include <CommonCrypto/CommonDigest.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static const uint8_t FCAP_MAGIC[8] = {'X', 'N', 'F', 'C', 'A', 'P', 0, 0};

enum {
  FCAP_MAX_HEADER_BYTES = 65536u,
  FCAP_MAX_QUERIES      = 16384u, // matches EXEC_QUERIES in src/exec/exec_dev.h
  FCAP_WIRE_OP          = 8u,
  FCAP_WIRE_PASS        = 300u,
  FCAP_WIRE_DRAW        = 84u,
  FCAP_WIRE_DISPATCH    = 48u,
  FCAP_WIRE_COPY        = 96u,
  FCAP_WIRE_CLEAR       = 52u,
  FCAP_WIRE_RECT        = 16u,
  FCAP_WIRE_BARRIER     = 8u,
  FCAP_WIRE_LABEL       = 24u,
  FCAP_WIRE_RESOLVE     = 24u,
  FCAP_WIRE_MAP         = 16u,
  FCAP_WIRE_PAGE_ID     = 4u,
  FCAP_WIRE_RASTER      = 92u,
  FCAP_WIRE_BIND        = 48u,
  FCAP_WIRE_BUILD_AS    = 48u,
  FCAP_WIRE_COPY_AS     = 24u,
  FCAP_WIRE_RT_GEOM     = 56u,
  FCAP_WIRE_CONVERT     = 64u,
  FCAP_WIRE_PAGE_ENTRY  = 16u,
};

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

const char *fcapStatusName(FcapStatus s) {
  switch (s) {
    case FCAP_OK:                   return "OK";
    case FCAP_E_IO:                 return "IO";
    case FCAP_E_OLD_FORMAT:         return "OLD_FORMAT";
    case FCAP_E_MAGIC:              return "MAGIC";
    case FCAP_E_VERSION:            return "VERSION";
    case FCAP_E_ABI_MISMATCH:       return "ABI_MISMATCH";
    case FCAP_E_UNSUPPORTED:        return "UNSUPPORTED";
    case FCAP_E_UNSUPPORTED_RECORD: return "UNSUPPORTED_RECORD";
    case FCAP_E_SYNTAX:             return "SYNTAX";
    case FCAP_E_TRUNCATED:          return "TRUNCATED";
    case FCAP_E_CHECKSUM:           return "CHECKSUM";
    case FCAP_E_NOMEM:              return "NOMEM";
    case FCAP_E_BAD_ARG:            return "BAD_ARG";
    default:                        return "UNKNOWN";
  }
}

static int addU64(uint64_t a, uint64_t b, uint64_t *out) {
  if (UINT64_MAX - a < b) return 0;
  *out = a + b;
  return 1;
}

static int mulAddU64(uint64_t acc, uint64_t count, uint64_t elem, uint64_t *out) {
  if (elem != 0 && count > UINT64_MAX / elem) return 0;
  uint64_t prod = count * elem;
  return addU64(acc, prod, out);
}

static void shaUpdateChunked(CC_SHA256_CTX *ctx, const void *data, size_t len) {
  const uint8_t *p = (const uint8_t *)data;
  while (len > 0) {
    CC_LONG chunk = len > 0x40000000u ? (CC_LONG)0x40000000u : (CC_LONG)len;
    CC_SHA256_Update(ctx, p, chunk);
    p += chunk;
    len -= chunk;
  }
}

int fcapHashIsZero(const FcapHash *h) {
  if (!h) return 1;
  uint8_t acc = 0;
  for (size_t i = 0; i < 32; i++) acc |= h->b[i];
  return acc == 0;
}

int fcapHashEqual(const FcapHash *a, const FcapHash *b) {
  if (!a || !b) return 0;
  return memcmp(a->b, b->b, 32) == 0;
}

const char *fcapHashHex(const FcapHash *h, char out[65]) {
  static const char hex[] = "0123456789abcdef";
  if (!out) return "";
  if (!h) {
    memset(out, '0', 64);
    out[64] = '\0';
    return out;
  }
  for (size_t i = 0; i < 32; i++) {
    out[i * 2]     = hex[h->b[i] >> 4];
    out[i * 2 + 1] = hex[h->b[i] & 0x0fu];
  }
  out[64] = '\0';
  return out;
}

static int hexVal(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

int fcapHashParseHex(const char *hex, size_t len, FcapHash *out) {
  if (!hex || !out || len != 64) return 0;
  for (size_t i = 0; i < 32; i++) {
    int hi = hexVal(hex[i * 2]);
    int lo = hexVal(hex[i * 2 + 1]);
    if (hi < 0 || lo < 0) return 0;
    out->b[i] = (uint8_t)((hi << 4) | lo);
  }
  return 1;
}

void fcapHashBytes(const void *data, size_t len, FcapHash *out) {
  if (!out) return;
  CC_SHA256_CTX ctx;
  CC_SHA256_Init(&ctx);
  if (data && len > 0) shaUpdateChunked(&ctx, data, len);
  CC_SHA256_Final(out->b, &ctx);
}

int fcapOpIdFormat(const FcapOpId *id, char *out, size_t cap) {
  if (!id || !out || cap == 0) return 0;
  int n = snprintf(out, cap, "q%u:s%llu:l%u:o%u",
                   id->queue, (unsigned long long)id->submission, id->list_ord, id->op_ord);
  return n > 0 && (size_t)n < cap;
}

static int parseU64Digits(const char **pp, uint64_t max_val, uint64_t *out) {
  const char *p = *pp;
  if (!p || *p < '0' || *p > '9') return 0;
  uint64_t v = 0;
  while (*p >= '0' && *p <= '9') {
    uint64_t d = (uint64_t)(*p - '0');
    if (v > (max_val - d) / 10u) return 0;
    v = v * 10u + d;
    p++;
  }
  *pp = p;
  *out = v;
  return 1;
}

int fcapOpIdParse(const char *s, FcapOpId *out) {
  if (!s || !out) return 0;
  const char *p = s;
  uint64_t q = 0, sub = 0, l = 0, o = 0;
  if (*p++ != 'q') return 0;
  if (!parseU64Digits(&p, UINT32_MAX, &q)) return 0;
  if (*p++ != ':' || *p++ != 's') return 0;
  if (!parseU64Digits(&p, UINT64_MAX, &sub)) return 0;
  if (*p++ != ':' || *p++ != 'l') return 0;
  if (!parseU64Digits(&p, UINT32_MAX, &l)) return 0;
  if (*p++ != ':' || *p++ != 'o') return 0;
  if (!parseU64Digits(&p, UINT32_MAX, &o)) return 0;
  if (*p != '\0') return 0;
  out->queue = (uint32_t)q;
  out->submission = sub;
  out->list_ord = (uint32_t)l;
  out->op_ord = (uint32_t)o;
  return 1;
}

int fcapOpIdEqual(const FcapOpId *a, const FcapOpId *b) {
  if (!a || !b) return 0;
  return a->queue == b->queue && a->submission == b->submission &&
         a->list_ord == b->list_ord && a->op_ord == b->op_ord;
}

static int checkAsciiInput(const char *s, size_t cap, size_t *out_len) {
  const char *nul = (const char *)memchr(s, '\0', cap);
  if (!nul) return 0;
  size_t len = (size_t)(nul - s);
  for (size_t i = 0; i < len; i++) {
    unsigned char c = (unsigned char)s[i];
    if (c < 0x20u || c > 0x7eu) return 0;
  }
  if (out_len) *out_len = len;
  return 1;
}

static int checkAsciiCanonical(const char *s, size_t cap) {
  size_t len = 0;
  if (!checkAsciiInput(s, cap, &len)) return 0;
  for (size_t i = len; i < cap; i++) {
    if (s[i] != '\0') return 0;
  }
  return 1;
}

static void copyAsciiSanitized(char *dst, size_t cap, const char *src) {
  memset(dst, 0, cap);
  if (!src || cap == 0) return;
  size_t n = 0;
  while (n + 1 < cap && src[n] != '\0') {
    unsigned char c = (unsigned char)src[n];
    dst[n] = (c >= 0x20u && c <= 0x7eu) ? (char)c : '_';
    n++;
  }
  dst[n] = '\0';
}

typedef struct {
  uint8_t *buf;
  size_t len;
  size_t cap;
  int oom;
} FcapEnc;

static void encInit(FcapEnc *e) {
  e->buf = NULL;
  e->len = 0;
  e->cap = 0;
  e->oom = 0;
}

static void encFree(FcapEnc *e) {
  free(e->buf);
  e->buf = NULL;
  e->len = 0;
  e->cap = 0;
  e->oom = 0;
}

static int encReserve(FcapEnc *e, size_t extra) {
  if (e->oom) return 0;
  if (extra > SIZE_MAX - e->len) {
    e->oom = 1;
    return 0;
  }
  size_t need = e->len + extra;
  if (need <= e->cap) return 1;
  size_t ncap = e->cap ? e->cap : 256u;
  while (ncap < need) {
    if (ncap > SIZE_MAX / 2u) {
      ncap = need;
      break;
    }
    ncap *= 2u;
  }
  uint8_t *nb = (uint8_t *)realloc(e->buf, ncap);
  if (!nb) {
    e->oom = 1;
    return 0;
  }
  e->buf = nb;
  e->cap = ncap;
  return 1;
}

static void putBytes(FcapEnc *e, const void *src, size_t n) {
  if (n == 0) return;
  if (!encReserve(e, n)) return;
  memcpy(e->buf + e->len, src, n);
  e->len += n;
}

static void putU8(FcapEnc *e, uint8_t v) { putBytes(e, &v, 1); }

static void putU16(FcapEnc *e, uint16_t v) {
  uint8_t b[2] = {(uint8_t)(v & 0xffu), (uint8_t)((v >> 8) & 0xffu)};
  putBytes(e, b, 2);
}

static void putU32(FcapEnc *e, uint32_t v) {
  uint8_t b[4] = {
      (uint8_t)(v & 0xffu), (uint8_t)((v >> 8) & 0xffu),
      (uint8_t)((v >> 16) & 0xffu), (uint8_t)((v >> 24) & 0xffu),
  };
  putBytes(e, b, 4);
}

static void putI32(FcapEnc *e, int32_t v) {
  uint32_t u = 0;
  memcpy(&u, &v, 4);
  putU32(e, u);
}

static void putU64(FcapEnc *e, uint64_t v) {
  uint8_t b[8] = {
      (uint8_t)(v & 0xffu),         (uint8_t)((v >> 8) & 0xffu),
      (uint8_t)((v >> 16) & 0xffu), (uint8_t)((v >> 24) & 0xffu),
      (uint8_t)((v >> 32) & 0xffu), (uint8_t)((v >> 40) & 0xffu),
      (uint8_t)((v >> 48) & 0xffu), (uint8_t)((v >> 56) & 0xffu),
  };
  putBytes(e, b, 8);
}

static void putF32(FcapEnc *e, float f) {
  uint32_t u = 0;
  memcpy(&u, &f, 4);
  putU32(e, u);
}

static FcapStatus putStrFixed(FcapEnc *e, const char *s, size_t cap, FcapErr *err, const char *field) {
  size_t len = 0;
  if (!checkAsciiInput(s, cap, &len)) {
    return setErr(err, FCAP_E_BAD_ARG, "invalid ASCII string in field %s", field);
  }
  if (!encReserve(e, cap)) {
    return setErr(err, FCAP_E_NOMEM, "out of memory encoding string field %s", field);
  }
  memset(e->buf + e->len, 0, cap);
  if (len > 0) memcpy(e->buf + e->len, s, len);
  e->len += cap;
  return FCAP_OK;
}

static void putOpId(FcapEnc *e, const FcapOpId *id) {
  putU32(e, id->queue);
  putU64(e, id->submission);
  putU32(e, id->list_ord);
  putU32(e, id->op_ord);
}

typedef struct {
  const uint8_t *buf;
  size_t len;
  size_t pos;
  int fail;
} FcapDec;

static void decInit(FcapDec *d, const uint8_t *buf, size_t len) {
  d->buf = buf;
  d->len = len;
  d->pos = 0;
  d->fail = 0;
}

static size_t decRem(const FcapDec *d) {
  return d->pos <= d->len ? (d->len - d->pos) : 0;
}

static int getBytes(FcapDec *d, void *dst, size_t n) {
  if (d->fail || decRem(d) < n) {
    d->fail = 1;
    return 0;
  }
  if (n > 0) memcpy(dst, d->buf + d->pos, n);
  d->pos += n;
  return 1;
}

static uint8_t getU8(FcapDec *d) {
  uint8_t v = 0;
  getBytes(d, &v, 1);
  return v;
}

static uint16_t getU16(FcapDec *d) {
  uint8_t b[2] = {0, 0};
  if (!getBytes(d, b, 2)) return 0;
  return (uint16_t)((uint16_t)b[0] | ((uint16_t)b[1] << 8));
}

static uint32_t getU32(FcapDec *d) {
  uint8_t b[4] = {0, 0, 0, 0};
  if (!getBytes(d, b, 4)) return 0;
  return (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
         ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

static int32_t getI32(FcapDec *d) {
  uint32_t u = getU32(d);
  int32_t v = 0;
  memcpy(&v, &u, 4);
  return v;
}

static uint64_t getU64(FcapDec *d) {
  uint8_t b[8] = {0};
  if (!getBytes(d, b, 8)) return 0;
  return (uint64_t)b[0] | ((uint64_t)b[1] << 8) |
         ((uint64_t)b[2] << 16) | ((uint64_t)b[3] << 24) |
         ((uint64_t)b[4] << 32) | ((uint64_t)b[5] << 40) |
         ((uint64_t)b[6] << 48) | ((uint64_t)b[7] << 56);
}

static float getF32(FcapDec *d) {
  uint32_t u = getU32(d);
  float f = 0.0f;
  memcpy(&f, &u, 4);
  return f;
}

static FcapStatus getStrFixed(FcapDec *d, char *out, size_t cap, FcapErr *err, const char *field) {
  if (!getBytes(d, out, cap)) {
    return setErr(err, FCAP_E_TRUNCATED, "truncated string field %s", field);
  }
  if (!checkAsciiCanonical(out, cap)) {
    return setErr(err, FCAP_E_SYNTAX, "non-canonical or invalid ASCII in field %s", field);
  }
  return FCAP_OK;
}

static void getOpId(FcapDec *d, FcapOpId *id) {
  id->queue = getU32(d);
  id->submission = getU64(d);
  id->list_ord = getU32(d);
  id->op_ord = getU32(d);
}

static FcapStatus finishDec(const FcapDec *d, const char *what, FcapErr *err) {
  if (d->fail) return setErr(err, FCAP_E_TRUNCATED, "%s: truncated payload", what);
  if (d->pos != d->len) {
    return setErr(err, FCAP_E_SYNTAX, "%s: %zu trailing bytes in payload", what, d->len - d->pos);
  }
  return FCAP_OK;
}

static int joinPath(char *out, size_t cap, const char *dir, const char *name) {
  int n = snprintf(out, cap, "%s/%s", dir, name);
  return n > 0 && (size_t)n < cap;
}

static int writeAll(int fd, const void *buf, size_t len) {
  const uint8_t *p = (const uint8_t *)buf;
  while (len > 0) {
    ssize_t w = write(fd, p, len);
    if (w < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    if (w == 0) {
      errno = EIO;
      return -1;
    }
    p += (size_t)w;
    len -= (size_t)w;
  }
  return 0;
}

// Returns bytes read (0 on clean EOF at start), or -1 on I/O error.
static ssize_t readUpTo(int fd, void *buf, size_t len) {
  uint8_t *p = (uint8_t *)buf;
  size_t total = 0;
  while (total < len) {
    ssize_t r = read(fd, p + total, len - total);
    if (r < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    if (r == 0) break;
    total += (size_t)r;
  }
  return (ssize_t)total;
}

static ssize_t preadExact(int fd, void *buf, size_t len, uint64_t off) {
  uint8_t *p = (uint8_t *)buf;
  size_t total = 0;
  while (total < len) {
    if (off > (uint64_t)INT64_MAX - total) {
      errno = EINVAL;
      return -1;
    }
    ssize_t r = pread(fd, p + total, len - total, (off_t)(off + total));
    if (r < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    if (r == 0) break;
    total += (size_t)r;
  }
  return (ssize_t)total;
}

void fcapHeaderInitDefault(FcapHeader *hdr, uint32_t queues, uint32_t view_rows,
                           uint32_t sampler_rows, uint64_t frame_number,
                           const char *build_fp, const char *machine_fp) {
  if (!hdr) return;
  memset(hdr, 0, sizeof(*hdr));
  hdr->format_version             = FCAP_FORMAT_VERSION;
  hdr->header_flags               = 0;
  hdr->abi_gpu_version            = XN_GPU_ABI_VERSION;
  hdr->abi_exec_version           = EXEC_VERSION;
  hdr->abi_raw_sampler_rows       = XN_RAW_SAMPLER_ROWS;
  hdr->abi_raw_sampler_min_cap    = XN_RAW_SAMPLER_MIN_CAP;
  hdr->abi_mem_page_bytes         = MEM_PAGE;
  hdr->abi_sizeof_gpu_env         = (uint32_t)sizeof(GpuEnv);
  hdr->abi_sizeof_gpu_view_row    = (uint32_t)sizeof(GpuViewRow);
  hdr->abi_sizeof_gpu_sampler_row = (uint32_t)sizeof(GpuSamplerRow);
  hdr->abi_sizeof_gpu_convert_job = (uint32_t)sizeof(GpuConvertJob);
  hdr->abi_sizeof_exec_stream     = (uint32_t)sizeof(ExecStream);
  hdr->queues                     = queues;
  hdr->view_rows                  = view_rows;
  hdr->sampler_rows               = sampler_rows;
  hdr->frame_number               = frame_number;
  hdr->capture_flags              = 0;
  copyAsciiSanitized(hdr->build_fingerprint, sizeof(hdr->build_fingerprint),
                     build_fp ? build_fp : "unknown");
  copyAsciiSanitized(hdr->machine_fingerprint, sizeof(hdr->machine_fingerprint),
                     machine_fp ? machine_fp : "unknown");
  hdr->rec_table_count = FCAP_REC_MAX_KNOWN;
  for (uint32_t i = 0; i < FCAP_REC_MAX_KNOWN; i++) {
    hdr->rec_table[i].rec_type    = (uint16_t)(i + 1u);
    hdr->rec_table[i].rec_flags   = 0;
    hdr->rec_table[i].rec_version = FCAP_REC_VERSION_1;
  }
}

static FcapStatus buildRecMask(const FcapHeader *hdr, uint32_t *out_mask, FcapErr *err) {
  if (hdr->rec_table_count == 0 || hdr->rec_table_count > FCAP_MAX_REC_TYPES) {
    return setErr(err, FCAP_E_SYNTAX, "invalid rec_table_count=%u", hdr->rec_table_count);
  }
  uint32_t mask = 0;
  for (uint32_t i = 0; i < hdr->rec_table_count; i++) {
    uint16_t rt = hdr->rec_table[i].rec_type;
    uint16_t rf = hdr->rec_table[i].rec_flags;
    uint32_t rv = hdr->rec_table[i].rec_version;
    if (rt == 0 || rt > FCAP_REC_MAX_KNOWN) {
      return setErr(err, FCAP_E_UNSUPPORTED_RECORD, "unknown record type %u in header table", rt);
    }
    if (rf != 0) {
      return setErr(err, FCAP_E_UNSUPPORTED_RECORD,
                    "unsupported record flags 0x%x for rec_type=%u", rf, rt);
    }
    if (rv != FCAP_REC_VERSION_1) {
      return setErr(err, FCAP_E_UNSUPPORTED_RECORD,
                    "unsupported record version %u for rec_type=%u", rv, rt);
    }
    uint32_t bit = 1u << rt;
    if (mask & bit) {
      return setErr(err, FCAP_E_SYNTAX, "duplicate rec_type=%u in header table", rt);
    }
    mask |= bit;
  }
  if (!(mask & (1u << FCAP_REC_END))) {
    return setErr(err, FCAP_E_SYNTAX, "header record table missing required FCAP_REC_END");
  }
  if (out_mask) *out_mask = mask;
  return FCAP_OK;
}

FcapStatus fcapHeaderValidate(const FcapHeader *hdr, FcapErr *err) {
  if (!hdr) return setErr(err, FCAP_E_BAD_ARG, "null header");
  if (hdr->format_version == 1u) {
    return setErr(err, FCAP_E_OLD_FORMAT,
                  "format version 1 capture is unsupported; recapture with fcap v%u",
                  FCAP_FORMAT_VERSION);
  }
  if (hdr->format_version != FCAP_FORMAT_VERSION) {
    return setErr(err, FCAP_E_VERSION, "unsupported capture format version %u (expected %u)",
                  hdr->format_version, FCAP_FORMAT_VERSION);
  }
  if (hdr->header_flags != 0) {
    return setErr(err, FCAP_E_UNSUPPORTED, "unsupported header_flags 0x%x", hdr->header_flags);
  }
  if ((hdr->capture_flags & ~FCAP_FLAG_KNOWN_MASK) != 0) {
    return setErr(err, FCAP_E_UNSUPPORTED, "unsupported capture_flags 0x%x", hdr->capture_flags);
  }
  if (hdr->abi_gpu_version != XN_GPU_ABI_VERSION) {
    return setErr(err, FCAP_E_ABI_MISMATCH, "XN_GPU_ABI_VERSION mismatch: capture=%u head=%u",
                  hdr->abi_gpu_version, (uint32_t)XN_GPU_ABI_VERSION);
  }
  if (hdr->abi_exec_version != EXEC_VERSION) {
    return setErr(err, FCAP_E_ABI_MISMATCH, "EXEC_VERSION mismatch: capture=%u head=%u",
                  hdr->abi_exec_version, (uint32_t)EXEC_VERSION);
  }
  if (hdr->abi_raw_sampler_rows != XN_RAW_SAMPLER_ROWS) {
    return setErr(err, FCAP_E_ABI_MISMATCH, "XN_RAW_SAMPLER_ROWS mismatch: capture=%u head=%u",
                  hdr->abi_raw_sampler_rows, (uint32_t)XN_RAW_SAMPLER_ROWS);
  }
  if (hdr->abi_raw_sampler_min_cap != XN_RAW_SAMPLER_MIN_CAP) {
    return setErr(err, FCAP_E_ABI_MISMATCH, "XN_RAW_SAMPLER_MIN_CAP mismatch: capture=%u head=%u",
                  hdr->abi_raw_sampler_min_cap, (uint32_t)XN_RAW_SAMPLER_MIN_CAP);
  }
  if (hdr->abi_mem_page_bytes != MEM_PAGE) {
    return setErr(err, FCAP_E_ABI_MISMATCH, "MEM_PAGE mismatch: capture=%u head=%u",
                  hdr->abi_mem_page_bytes, (uint32_t)MEM_PAGE);
  }
  if (hdr->abi_sizeof_gpu_env != (uint32_t)sizeof(GpuEnv)) {
    return setErr(err, FCAP_E_ABI_MISMATCH, "sizeof(GpuEnv) mismatch: capture=%u head=%zu",
                  hdr->abi_sizeof_gpu_env, sizeof(GpuEnv));
  }
  if (hdr->abi_sizeof_gpu_view_row != (uint32_t)sizeof(GpuViewRow)) {
    return setErr(err, FCAP_E_ABI_MISMATCH, "sizeof(GpuViewRow) mismatch: capture=%u head=%zu",
                  hdr->abi_sizeof_gpu_view_row, sizeof(GpuViewRow));
  }
  if (hdr->abi_sizeof_gpu_sampler_row != (uint32_t)sizeof(GpuSamplerRow)) {
    return setErr(err, FCAP_E_ABI_MISMATCH, "sizeof(GpuSamplerRow) mismatch: capture=%u head=%zu",
                  hdr->abi_sizeof_gpu_sampler_row, sizeof(GpuSamplerRow));
  }
  if (hdr->abi_sizeof_gpu_convert_job != (uint32_t)sizeof(GpuConvertJob)) {
    return setErr(err, FCAP_E_ABI_MISMATCH, "sizeof(GpuConvertJob) mismatch: capture=%u head=%zu",
                  hdr->abi_sizeof_gpu_convert_job, sizeof(GpuConvertJob));
  }
  if (hdr->abi_sizeof_exec_stream != (uint32_t)sizeof(ExecStream)) {
    return setErr(err, FCAP_E_ABI_MISMATCH, "sizeof(ExecStream) mismatch: capture=%u head=%zu",
                  hdr->abi_sizeof_exec_stream, sizeof(ExecStream));
  }
  if (hdr->queues == 0 || hdr->queues > FCAP_MAX_QUEUES) {
    return setErr(err, FCAP_E_SYNTAX, "invalid queues=%u (max %u)", hdr->queues, FCAP_MAX_QUEUES);
  }
  if (hdr->view_rows == 0 || hdr->view_rows > (1u << 24)) {
    return setErr(err, FCAP_E_SYNTAX, "invalid view_rows=%u", hdr->view_rows);
  }
  if (hdr->sampler_rows < XN_RAW_SAMPLER_ROWS) {
    return setErr(err, FCAP_E_ABI_MISMATCH, "sampler_rows=%u below XN_RAW_SAMPLER_ROWS=%u",
                  hdr->sampler_rows, (uint32_t)XN_RAW_SAMPLER_ROWS);
  }
  if (hdr->sampler_rows > (1u << 20)) {
    return setErr(err, FCAP_E_SYNTAX, "invalid sampler_rows=%u", hdr->sampler_rows);
  }
  if (!checkAsciiInput(hdr->build_fingerprint, sizeof(hdr->build_fingerprint), NULL)) {
    return setErr(err, FCAP_E_SYNTAX, "invalid build_fingerprint string");
  }
  if (!checkAsciiInput(hdr->machine_fingerprint, sizeof(hdr->machine_fingerprint), NULL)) {
    return setErr(err, FCAP_E_SYNTAX, "invalid machine_fingerprint string");
  }
  return buildRecMask(hdr, NULL, err);
}

static FcapStatus encodeHeader(const FcapHeader *hdr, FcapEnc *e, FcapErr *err) {
  putU32(e, hdr->format_version);
  putU32(e, hdr->header_flags);
  putU32(e, hdr->abi_gpu_version);
  putU32(e, hdr->abi_exec_version);
  putU32(e, hdr->abi_raw_sampler_rows);
  putU32(e, hdr->abi_raw_sampler_min_cap);
  putU32(e, hdr->abi_mem_page_bytes);
  putU32(e, hdr->abi_sizeof_gpu_env);
  putU32(e, hdr->abi_sizeof_gpu_view_row);
  putU32(e, hdr->abi_sizeof_gpu_sampler_row);
  putU32(e, hdr->abi_sizeof_gpu_convert_job);
  putU32(e, hdr->abi_sizeof_exec_stream);
  putU32(e, hdr->queues);
  putU32(e, hdr->view_rows);
  putU32(e, hdr->sampler_rows);
  putU64(e, hdr->frame_number);
  putU32(e, hdr->capture_flags);
  FcapStatus sst = putStrFixed(e, hdr->build_fingerprint, sizeof(hdr->build_fingerprint), err, "build_fingerprint");
  if (sst != FCAP_OK) return sst;
  sst = putStrFixed(e, hdr->machine_fingerprint, sizeof(hdr->machine_fingerprint), err, "machine_fingerprint");
  if (sst != FCAP_OK) return sst;
  putU32(e, hdr->rec_table_count);
  for (uint32_t i = 0; i < hdr->rec_table_count; i++) {
    putU16(e, hdr->rec_table[i].rec_type);
    putU16(e, hdr->rec_table[i].rec_flags);
    putU32(e, hdr->rec_table[i].rec_version);
  }
  if (e->oom) return setErr(err, FCAP_E_NOMEM, "out of memory encoding header");
  return FCAP_OK;
}

static FcapStatus decodeHeader(const uint8_t *p, size_t n, FcapHeader *out, FcapErr *err) {
  memset(out, 0, sizeof(*out));
  FcapDec d;
  decInit(&d, p, n);
  out->format_version = getU32(&d);
  if (d.fail) return setErr(err, FCAP_E_TRUNCATED, "truncated header format_version");
  if (out->format_version == 1u) {
    return setErr(err, FCAP_E_OLD_FORMAT,
                  "format version 1 capture is unsupported; recapture with fcap v%u",
                  FCAP_FORMAT_VERSION);
  }
  if (out->format_version != FCAP_FORMAT_VERSION) {
    return setErr(err, FCAP_E_VERSION, "unsupported capture format version %u (expected %u)",
                  out->format_version, FCAP_FORMAT_VERSION);
  }
  out->header_flags               = getU32(&d);
  out->abi_gpu_version            = getU32(&d);
  out->abi_exec_version           = getU32(&d);
  out->abi_raw_sampler_rows       = getU32(&d);
  out->abi_raw_sampler_min_cap    = getU32(&d);
  out->abi_mem_page_bytes         = getU32(&d);
  out->abi_sizeof_gpu_env         = getU32(&d);
  out->abi_sizeof_gpu_view_row    = getU32(&d);
  out->abi_sizeof_gpu_sampler_row = getU32(&d);
  out->abi_sizeof_gpu_convert_job = getU32(&d);
  out->abi_sizeof_exec_stream     = getU32(&d);
  out->queues                     = getU32(&d);
  out->view_rows                  = getU32(&d);
  out->sampler_rows               = getU32(&d);
  out->frame_number               = getU64(&d);
  out->capture_flags              = getU32(&d);
  if (d.fail) return setErr(err, FCAP_E_TRUNCATED, "truncated header fields");
  FcapStatus gst = getStrFixed(&d, out->build_fingerprint, sizeof(out->build_fingerprint), err, "build_fingerprint");
  if (gst != FCAP_OK) return gst;
  gst = getStrFixed(&d, out->machine_fingerprint, sizeof(out->machine_fingerprint), err, "machine_fingerprint");
  if (gst != FCAP_OK) return gst;
  out->rec_table_count = getU32(&d);
  if (d.fail) return setErr(err, FCAP_E_TRUNCATED, "truncated header rec_table_count");
  if (out->rec_table_count == 0 || out->rec_table_count > FCAP_MAX_REC_TYPES) {
    return setErr(err, FCAP_E_SYNTAX, "invalid rec_table_count=%u", out->rec_table_count);
  }
  for (uint32_t i = 0; i < out->rec_table_count; i++) {
    out->rec_table[i].rec_type    = getU16(&d);
    out->rec_table[i].rec_flags   = getU16(&d);
    out->rec_table[i].rec_version = getU32(&d);
  }
  FcapStatus st = finishDec(&d, "header", err);
  if (st != FCAP_OK) return st;
  return fcapHeaderValidate(out, err);
}

// Exec* element codecs: explicit little-endian fields.

static void putExecOp(FcapEnc *e, const ExecOp *x) {
  putU32(e, x->op);
  putU32(e, x->at);
}
static void getExecOp(FcapDec *d, ExecOp *x) {
  x->op = getU32(d);
  x->at = getU32(d);
}

static void putExecTarget(FcapEnc *e, const ExecTarget *x) {
  putU32(e, x->texture);
  putU16(e, x->level);
  putU16(e, x->slice);
  putU8(e, x->load);
  putU8(e, x->discard_after);
  putU8(e, x->read_only);
  putU8(e, x->pad);
  for (int i = 0; i < 4; i++) putF32(e, x->clear[i]);
}
static void getExecTarget(FcapDec *d, ExecTarget *x) {
  x->texture       = getU32(d);
  x->level         = getU16(d);
  x->slice         = getU16(d);
  x->load          = getU8(d);
  x->discard_after = getU8(d);
  x->read_only     = getU8(d);
  x->pad           = getU8(d);
  for (int i = 0; i < 4; i++) x->clear[i] = getF32(d);
}

static void putExecPass(FcapEnc *e, const ExecPass *x) {
  for (int i = 0; i < 8; i++) putExecTarget(e, &x->color[i]);
  putExecTarget(e, &x->depth);
  putExecTarget(e, &x->stencil);
  putU32(e, x->width);
  putU32(e, x->height);
  putU32(e, x->layers);
  putU32(e, x->first_draw);
  putU32(e, x->draws);
}
static void getExecPass(FcapDec *d, ExecPass *x) {
  for (int i = 0; i < 8; i++) getExecTarget(d, &x->color[i]);
  getExecTarget(d, &x->depth);
  getExecTarget(d, &x->stencil);
  x->width      = getU32(d);
  x->height     = getU32(d);
  x->layers     = getU32(d);
  x->first_draw = getU32(d);
  x->draws      = getU32(d);
}

static void putExecDraw(FcapEnc *e, const ExecDraw *x) {
  putU32(e, x->pipeline);
  putU32(e, x->flags);
  putU32(e, x->raster);
  putU32(e, x->bind);
  for (int i = 0; i < 3; i++) putU32(e, x->count[i]);
  putU32(e, x->instances);
  putU32(e, x->first);
  putU32(e, x->base_vertex);
  putU32(e, x->base_instance);
  putU64(e, x->index_va);
  putU32(e, x->index_bytes);
  putU32(e, x->query);
  putU64(e, x->args_va);
  putU32(e, x->args_stride);
  putU32(e, x->args_max);
  putU64(e, x->count_va);
}
static void getExecDraw(FcapDec *d, ExecDraw *x) {
  x->pipeline      = getU32(d);
  x->flags         = getU32(d);
  x->raster        = getU32(d);
  x->bind          = getU32(d);
  for (int i = 0; i < 3; i++) x->count[i] = getU32(d);
  x->instances     = getU32(d);
  x->first         = getU32(d);
  x->base_vertex   = getU32(d);
  x->base_instance = getU32(d);
  x->index_va      = getU64(d);
  x->index_bytes   = getU32(d);
  x->query         = getU32(d);
  x->args_va       = getU64(d);
  x->args_stride   = getU32(d);
  x->args_max      = getU32(d);
  x->count_va      = getU64(d);
}

static void putExecDispatch(FcapEnc *e, const ExecDispatch *x) {
  putU32(e, x->pipeline);
  putU32(e, x->flags);
  putU32(e, x->bind);
  for (int i = 0; i < 3; i++) putU32(e, x->count[i]);
  for (int i = 0; i < 2; i++) putU32(e, x->launch[i]);
  putU64(e, x->args_va);
  putU32(e, x->args_stride);
  putU32(e, x->args_max);
}
static void getExecDispatch(FcapDec *d, ExecDispatch *x) {
  x->pipeline    = getU32(d);
  x->flags       = getU32(d);
  x->bind        = getU32(d);
  for (int i = 0; i < 3; i++) x->count[i] = getU32(d);
  for (int i = 0; i < 2; i++) x->launch[i] = getU32(d);
  x->args_va     = getU64(d);
  x->args_stride = getU32(d);
  x->args_max    = getU32(d);
}

static void putExecCopy(FcapEnc *e, const ExecCopy *x) {
  putU32(e, x->kind);
  putU32(e, x->from_texture);
  putU32(e, x->to_texture);
  putU16(e, x->from_level);
  putU16(e, x->from_slice);
  putU16(e, x->to_level);
  putU16(e, x->to_slice);
  putU32(e, x->plane);
  putU32(e, x->fill);
  putU64(e, x->from_va);
  putU64(e, x->to_va);
  putU64(e, x->bytes);
  putU64(e, x->row_bytes);
  for (int i = 0; i < 3; i++) putU32(e, x->from_origin[i]);
  for (int i = 0; i < 3; i++) putU32(e, x->to_origin[i]);
  for (int i = 0; i < 3; i++) putU32(e, x->size[i]);
}
static void getExecCopy(FcapDec *d, ExecCopy *x) {
  x->kind         = getU32(d);
  x->from_texture = getU32(d);
  x->to_texture   = getU32(d);
  x->from_level   = getU16(d);
  x->from_slice   = getU16(d);
  x->to_level     = getU16(d);
  x->to_slice     = getU16(d);
  x->plane        = getU32(d);
  x->fill         = getU32(d);
  x->from_va      = getU64(d);
  x->to_va        = getU64(d);
  x->bytes        = getU64(d);
  x->row_bytes    = getU64(d);
  for (int i = 0; i < 3; i++) x->from_origin[i] = getU32(d);
  for (int i = 0; i < 3; i++) x->to_origin[i]   = getU32(d);
  for (int i = 0; i < 3; i++) x->size[i]        = getU32(d);
}

static void putExecClear(FcapEnc *e, const ExecClear *x) {
  putU32(e, x->texture);
  putU16(e, x->level);
  putU16(e, x->slice);
  putU32(e, x->plane);
  putU32(e, x->first_rect);
  putU32(e, x->rects);
  for (int i = 0; i < 4; i++) putU32(e, x->words[i]);
  putU64(e, x->to_va);
  putU64(e, x->bytes);
}
static void getExecClear(FcapDec *d, ExecClear *x) {
  x->texture    = getU32(d);
  x->level      = getU16(d);
  x->slice      = getU16(d);
  x->plane      = getU32(d);
  x->first_rect = getU32(d);
  x->rects      = getU32(d);
  for (int i = 0; i < 4; i++) x->words[i] = getU32(d);
  x->to_va      = getU64(d);
  x->bytes      = getU64(d);
}

static void putExecRect(FcapEnc *e, const ExecRect *x) {
  putI32(e, x->left);
  putI32(e, x->top);
  putI32(e, x->right);
  putI32(e, x->bottom);
}
static void getExecRect(FcapDec *d, ExecRect *x) {
  x->left   = getI32(d);
  x->top    = getI32(d);
  x->right  = getI32(d);
  x->bottom = getI32(d);
}

static void putExecBarrier(FcapEnc *e, const ExecBarrier *x) {
  // Keep the capture wire format stable. Replay has no live resource proof.
  putU32(e, x->after & (EXEC_STAGE_ALL | EXEC_BARRIER_BUFFER_ONLY));
  putU32(e, x->before);
}
static void getExecBarrier(FcapDec *d, ExecBarrier *x) {
  x->first_page = x->end_page = x->range_off = x->range_n = 0;
  x->after  = getU32(d);
  x->before = getU32(d);
}

static void putExecLabel(FcapEnc *e, const ExecLabel *x) {
  putU64(e, x->va);
  putU64(e, x->value);
  putU32(e, x->bytes);
  putU32(e, x->clock);
}
static void getExecLabel(FcapDec *d, ExecLabel *x) {
  x->va    = getU64(d);
  x->value = getU64(d);
  x->bytes = getU32(d);
  x->clock = getU32(d);
}

static void putExecResolve(FcapEnc *e, const ExecResolve *x) {
  putU32(e, x->first);
  putU32(e, x->count);
  putU64(e, x->to_va);
  putU32(e, x->binary);
  putU32(e, x->inside);
}
static void getExecResolve(FcapDec *d, ExecResolve *x) {
  x->first  = getU32(d);
  x->count  = getU32(d);
  x->to_va  = getU64(d);
  x->binary = getU32(d);
  x->inside = getU32(d);
}

static void putExecMap(FcapEnc *e, const ExecMap *x) {
  putU64(e, x->va);
  putU32(e, x->first_page);
  putU32(e, x->pages);
}
static void getExecMap(FcapDec *d, ExecMap *x) {
  x->va         = getU64(d);
  x->first_page = getU32(d);
  x->pages      = getU32(d);
}

static void putExecRaster(FcapEnc *e, const ExecRaster *x) {
  for (int i = 0; i < 6; i++) putF32(e, x->viewport[i]);
  for (int i = 0; i < 4; i++) putI32(e, x->scissor[i]);
  putF32(e, x->depth_bias);
  putF32(e, x->depth_bias_slope);
  putF32(e, x->depth_bias_clamp);
  for (int i = 0; i < 4; i++) putF32(e, x->blend[i]);
  for (int i = 0; i < 2; i++) putF32(e, x->depth_bounds[i]);
  putU32(e, x->stencil_ref_front);
  putU32(e, x->stencil_ref_back);
  putU8(e, x->cull);
  putU8(e, x->front_ccw);
  putU8(e, x->depth_clip);
  putU8(e, x->topology);
  putU16(e, x->shading_rate[0]);
  putU16(e, x->shading_rate[1]);
}
static void getExecRaster(FcapDec *d, ExecRaster *x) {
  for (int i = 0; i < 6; i++) x->viewport[i] = getF32(d);
  for (int i = 0; i < 4; i++) x->scissor[i]  = getI32(d);
  x->depth_bias        = getF32(d);
  x->depth_bias_slope  = getF32(d);
  x->depth_bias_clamp  = getF32(d);
  for (int i = 0; i < 4; i++) x->blend[i]        = getF32(d);
  for (int i = 0; i < 2; i++) x->depth_bounds[i] = getF32(d);
  x->stencil_ref_front = getU32(d);
  x->stencil_ref_back  = getU32(d);
  x->cull              = getU8(d);
  x->front_ccw         = getU8(d);
  x->depth_clip        = getU8(d);
  x->topology          = getU8(d);
  x->shading_rate[0]   = getU16(d);
  x->shading_rate[1]   = getU16(d);
}

static void putExecBind(FcapEnc *e, const ExecBind *x) {
  putU32(e, x->geometry.user_at);
  putU32(e, x->geometry.user_words);
  putU32(e, x->pixel.user_at);
  putU32(e, x->pixel.user_words);
  putU32(e, x->compute.user_at);
  putU32(e, x->compute.user_words);
  putU64(e, x->view_heap);
  putU64(e, x->sampler_heap);
  putU32(e, x->nviews);
  putU32(e, x->nsamplers);
}
static void getExecBind(FcapDec *d, ExecBind *x) {
  x->geometry.user_at    = getU32(d);
  x->geometry.user_words = getU32(d);
  x->pixel.user_at       = getU32(d);
  x->pixel.user_words    = getU32(d);
  x->compute.user_at     = getU32(d);
  x->compute.user_words  = getU32(d);
  x->view_heap           = getU64(d);
  x->sampler_heap        = getU64(d);
  x->nviews              = getU32(d);
  x->nsamplers           = getU32(d);
}

static void putExecBuildAS(FcapEnc *e, const ExecBuildAS *x) {
  putU64(e, x->dst_va);
  putU64(e, x->src_va);
  putU32(e, x->type);
  putU32(e, x->flags);
  putU64(e, x->instances_va);
  putU32(e, x->instance_count);
  putU32(e, x->is_ptr_array);
  putU32(e, x->first_geom);
  putU32(e, x->geom_count);
}
static void getExecBuildAS(FcapDec *d, ExecBuildAS *x) {
  x->dst_va         = getU64(d);
  x->src_va         = getU64(d);
  x->type           = getU32(d);
  x->flags          = getU32(d);
  x->instances_va   = getU64(d);
  x->instance_count = getU32(d);
  x->is_ptr_array   = getU32(d);
  x->first_geom     = getU32(d);
  x->geom_count     = getU32(d);
}

static void putExecCopyAS(FcapEnc *e, const ExecCopyAS *x) {
  putU64(e, x->dst_va);
  putU64(e, x->src_va);
  putU32(e, x->mode);
  putU32(e, x->pad);
}
static void getExecCopyAS(FcapDec *d, ExecCopyAS *x) {
  x->dst_va = getU64(d);
  x->src_va = getU64(d);
  x->mode   = getU32(d);
  x->pad    = getU32(d);
}

static void putExecRtGeom(FcapEnc *e, const ExecRtGeom *x) {
  putU64(e, x->vertex_va);
  putU64(e, x->vertex_stride);
  putU32(e, x->vertex_count);
  putU32(e, x->vertex_format);
  putU64(e, x->index_va);
  putU32(e, x->index_count);
  putU32(e, x->index_format);
  putU64(e, x->transform_va);
  putU32(e, x->geom_flags);
  putU32(e, x->prim_base);
}
static void getExecRtGeom(FcapDec *d, ExecRtGeom *x) {
  x->vertex_va     = getU64(d);
  x->vertex_stride = getU64(d);
  x->vertex_count  = getU32(d);
  x->vertex_format = getU32(d);
  x->index_va      = getU64(d);
  x->index_count   = getU32(d);
  x->index_format  = getU32(d);
  x->transform_va  = getU64(d);
  x->geom_flags    = getU32(d);
  x->prim_base     = getU32(d);
}

static void putConvertJob(FcapEnc *e, const GpuConvertJob *x) {
  putU32(e, x->kernel);
  putU32(e, x->texture);
  putU16(e, x->level);
  putU16(e, x->slice);
  putU16(e, x->to_title);
  putU16(e, x->src_kind);
  putU64(e, x->va);
  putU64(e, x->bytes);
  for (int i = 0; i < 8; i++) putU32(e, x->param[i]);
}
static void getConvertJob(FcapDec *d, GpuConvertJob *x) {
  x->kernel   = getU32(d);
  x->texture  = getU32(d);
  x->level    = getU16(d);
  x->slice    = getU16(d);
  x->to_title = getU16(d);
  x->src_kind = getU16(d);
  x->va       = getU64(d);
  x->bytes    = getU64(d);
  for (int i = 0; i < 8; i++) x->param[i] = getU32(d);
}

// Item lifetime and the ExecStream view.

void fcapItemFree(FcapItemRec *it) {
  if (!it) return;
  switch (it->kind) {
    case FCAP_ITEM_SUBMIT:
      free(it->u.submit.ops);
      free(it->u.submit.passes);
      free(it->u.submit.draws);
      free(it->u.submit.dispatches);
      free(it->u.submit.copies);
      free(it->u.submit.clears);
      free(it->u.submit.rects);
      free(it->u.submit.barriers);
      free(it->u.submit.labels);
      free(it->u.submit.resolves);
      free(it->u.submit.maps);
      free(it->u.submit.page_list);
      free(it->u.submit.rasters);
      free(it->u.submit.binds);
      free(it->u.submit.upload);
      free(it->u.submit.build_as);
      free(it->u.submit.copy_as);
      free(it->u.submit.rt_geoms);
      break;
    case FCAP_ITEM_CONVERT:
      free(it->u.convert.jobs);
      break;
    case FCAP_ITEM_MAP:
      free(it->u.map_op.maps);
      free(it->u.map_op.page_list);
      break;
    default:
      break;
  }
  memset(it, 0, sizeof(*it));
}

ExecStream fcapStreamView(const FcapStreamData *sd) {
  ExecStream s;
  memset(&s, 0, sizeof(s));
  s.version = EXEC_VERSION;
  if (!sd) return s;
  s.flags        = sd->flags;
  s.nops         = sd->nops;
  s.npasses      = sd->npasses;
  s.ndraws       = sd->ndraws;
  s.ndispatches  = sd->ndispatches;
  s.ncopies      = sd->ncopies;
  s.nclears      = sd->nclears;
  s.nrects       = sd->nrects;
  s.nbarriers    = sd->nbarriers;
  s.nlabels      = sd->nlabels;
  s.nresolves    = sd->nresolves;
  s.nmaps        = sd->nmaps;
  s.npage_list   = sd->npage_list;
  s.nrasters     = sd->nrasters;
  s.nbinds       = sd->nbinds;
  s.ops          = sd->ops;
  s.passes       = sd->passes;
  s.draws        = sd->draws;
  s.dispatches   = sd->dispatches;
  s.copies       = sd->copies;
  s.clears       = sd->clears;
  s.rects        = sd->rects;
  s.barriers     = sd->barriers;
  s.labels       = sd->labels;
  s.resolves     = sd->resolves;
  s.maps         = sd->maps;
  s.page_list    = sd->page_list;
  s.rasters      = sd->rasters;
  s.binds        = sd->binds;
  s.upload       = sd->upload;
  s.upload_bytes = sd->upload_bytes;
  s.nbuild_as    = sd->nbuild_as;
  s.ncopy_as     = sd->ncopy_as;
  s.nrt_geoms    = sd->nrt_geoms;
  s.build_as     = sd->build_as;
  s.copy_as      = sd->copy_as;
  s.rt_geoms     = sd->rt_geoms;
  return s;
}

FcapStatus fcapDecodeQueueType(const uint8_t *p, size_t n, FcapQueueTypeRec *out, FcapErr *err) {
  if (!out || (!p && n > 0)) return setErr(err, FCAP_E_BAD_ARG, "bad args to fcapDecodeQueueType");
  memset(out, 0, sizeof(*out));
  FcapDec d;
  decInit(&d, p, n);
  out->queue      = getU32(&d);
  out->queue_type = getU32(&d);
  FcapStatus st = finishDec(&d, "FCAP_REC_QUEUE_TYPE", err);
  if (st != FCAP_OK) return st;
  if (out->queue_type > EXEC_QUEUE_COPY) {
    return setErr(err, FCAP_E_UNSUPPORTED, "unknown ExecQueueType %u", out->queue_type);
  }
  return FCAP_OK;
}

FcapStatus fcapDecodePageRun(const uint8_t *p, size_t n, FcapPageRunRec *out, FcapErr *err) {
  if (!out || (!p && n > 0)) return setErr(err, FCAP_E_BAD_ARG, "bad args to fcapDecodePageRun");
  memset(out, 0, sizeof(*out));
  FcapDec d;
  decInit(&d, p, n);
  out->va_base = getU64(&d);
  out->count   = getU32(&d);
  if (d.fail) return setErr(err, FCAP_E_TRUNCATED, "FCAP_REC_PAGE_RUN: truncated header");
  if ((out->va_base & (uint64_t)(MEM_PAGE - 1u)) != 0) {
    return setErr(err, FCAP_E_SYNTAX, "FCAP_REC_PAGE_RUN: unaligned va_base 0x%llx",
                  (unsigned long long)out->va_base);
  }
  uint64_t va_end = 0;
  if (!mulAddU64(out->va_base, out->count, MEM_PAGE, &va_end)) {
    return setErr(err, FCAP_E_SYNTAX, "FCAP_REC_PAGE_RUN: va_base + count*MEM_PAGE overflow");
  }
  uint64_t need = 0;
  if (!mulAddU64(0, out->count, FCAP_WIRE_PAGE_ENTRY, &need) || need != decRem(&d)) {
    return setErr(err, FCAP_E_SYNTAX, "FCAP_REC_PAGE_RUN: count=%u does not match payload (%zu rem)",
                  out->count, decRem(&d));
  }
  if (out->count > 0) {
    out->entries = (FcapPageEntry *)calloc(out->count, sizeof(FcapPageEntry));
    if (!out->entries) return setErr(err, FCAP_E_NOMEM, "FCAP_REC_PAGE_RUN: out of memory");
    for (uint32_t i = 0; i < out->count; i++) {
      uint32_t phys_id     = getU32(&d);
      uint32_t is_zero     = getU32(&d);
      uint64_t data_offset = getU64(&d);
      out->entries[i].phys_id     = phys_id;
      out->entries[i].is_zero     = is_zero;
      out->entries[i].data_offset = data_offset;
      if (is_zero > 1u) {
        free(out->entries);
        memset(out, 0, sizeof(*out));
        return setErr(err, FCAP_E_SYNTAX, "FCAP_REC_PAGE_RUN: invalid is_zero=%u", is_zero);
      }
      if (is_zero == 1u && data_offset != 0) {
        free(out->entries);
        memset(out, 0, sizeof(*out));
        return setErr(err, FCAP_E_SYNTAX, "FCAP_REC_PAGE_RUN: zero page has non-zero offset");
      }
    }
  }
  FcapStatus st = finishDec(&d, "FCAP_REC_PAGE_RUN", err);
  if (st != FCAP_OK) {
    free(out->entries);
    memset(out, 0, sizeof(*out));
  }
  return st;
}

FcapStatus fcapDecodeTexture(const uint8_t *p, size_t n, FcapTextureRec *out, FcapErr *err) {
  if (!out || (!p && n > 0)) return setErr(err, FCAP_E_BAD_ARG, "bad args to fcapDecodeTexture");
  memset(out, 0, sizeof(*out));
  FcapDec d;
  decInit(&d, p, n);
  out->handle  = getU32(&d);
  out->format  = getU32(&d);
  out->type    = getU32(&d);
  out->width   = getU32(&d);
  out->height  = getU32(&d);
  out->depth   = getU32(&d);
  out->levels  = getU32(&d);
  out->slices  = getU32(&d);
  out->samples = getU32(&d);
  out->usage   = getU32(&d);
  out->flags   = getU32(&d);
  FcapStatus st = finishDec(&d, "FCAP_REC_TEXTURE", err);
  if (st != FCAP_OK) return st;
  if ((out->flags & ~FCAP_TEX_FLAG_KNOWN_MASK) != 0) {
    return setErr(err, FCAP_E_UNSUPPORTED, "FCAP_REC_TEXTURE: unknown flags 0x%x", out->flags);
  }
  return FCAP_OK;
}

FcapStatus fcapDecodeTexSub(const uint8_t *p, size_t n, FcapTexSubRec *out, FcapErr *err) {
  if (!out || (!p && n > 0)) return setErr(err, FCAP_E_BAD_ARG, "bad args to fcapDecodeTexSub");
  memset(out, 0, sizeof(*out));
  FcapDec d;
  decInit(&d, p, n);
  out->handle      = getU32(&d);
  out->level       = getU32(&d);
  out->slice       = getU32(&d);
  out->plane       = getU32(&d);
  out->width       = getU32(&d);
  out->height      = getU32(&d);
  out->depth       = getU32(&d);
  out->row_bytes   = getU64(&d);
  out->data_offset = getU64(&d);
  out->data_bytes  = getU64(&d);
  getBytes(&d, out->sha256.b, 32);
  return finishDec(&d, "FCAP_REC_TEX_SUB", err);
}

FcapStatus fcapDecodeTexView(const uint8_t *p, size_t n, FcapTexViewRec *out, FcapErr *err) {
  if (!out || (!p && n > 0)) return setErr(err, FCAP_E_BAD_ARG, "bad args to fcapDecodeTexView");
  memset(out, 0, sizeof(*out));
  FcapDec d;
  decInit(&d, p, n);
  out->handle = getU32(&d);
  out->parent = getU32(&d);
  out->format = getU32(&d);
  out->type   = getU32(&d);
  out->level  = getU32(&d);
  out->levels = getU32(&d);
  out->slice  = getU32(&d);
  out->slices = getU32(&d);
  return finishDec(&d, "FCAP_REC_TEX_VIEW", err);
}

FcapStatus fcapDecodePipeline(const uint8_t *p, size_t n, FcapPipelineRec *out, FcapErr *err) {
  if (!out || (!p && n > 0)) return setErr(err, FCAP_E_BAD_ARG, "bad args to fcapDecodePipeline");
  memset(out, 0, sizeof(*out));
  FcapDec d;
  decInit(&d, p, n);
  out->handle = getU32(&d);
  out->key32  = getU32(&d);
  getBytes(&d, out->key, 32);
  out->simd = getU32(&d);
  for (int i = 0; i < 3; i++) out->group[i]       = getU32(&d);
  for (int i = 0; i < 3; i++) out->guest_group[i] = getU32(&d);
  out->mesh    = getU32(&d);
  out->targets = getU32(&d);
  for (int i = 0; i < 8; i++) out->format[i] = getU32(&d);
  out->depth_format = getU32(&d);
  out->samples      = getU32(&d);
  getBytes(&d, out->blend, sizeof(out->blend));
  getBytes(&d, out->depth, sizeof(out->depth));
  getBytes(&d, out->stencil_front, sizeof(out->stencil_front));
  getBytes(&d, out->stencil_back, sizeof(out->stencil_back));
  for (int i = 0; i < 8; i++) out->write_mask[i] = getU32(&d);
  out->strip_cut = getU32(&d);
  for (int s = 0; s < 3; s++) {
    out->stage[s].lib_offset  = getU64(&d);
    out->stage[s].lib_bytes   = getU64(&d);
    getBytes(&d, out->stage[s].lib_sha256.b, 32);
    out->stage[s].rdna_offset = getU64(&d);
    out->stage[s].rdna_bytes  = getU64(&d);
    getBytes(&d, out->stage[s].rdna_sha256.b, 32);
    FcapStatus gst = getStrFixed(&d, out->stage[s].name, sizeof(out->stage[s].name), err, "pipeline.stage.name");
    if (gst != FCAP_OK) return gst;
  }
  FcapStatus st = finishDec(&d, "FCAP_REC_PIPELINE", err);
  if (st != FCAP_OK) return st;
  if (out->targets > 8u) {
    return setErr(err, FCAP_E_SYNTAX, "FCAP_REC_PIPELINE: targets=%u > 8", out->targets);
  }
  return FCAP_OK;
}

FcapStatus fcapDecodeViewRow(const uint8_t *p, size_t n, FcapViewRowRec *out, FcapErr *err) {
  if (!out || (!p && n > 0)) return setErr(err, FCAP_E_BAD_ARG, "bad args to fcapDecodeViewRow");
  memset(out, 0, sizeof(*out));
  FcapDec d;
  decInit(&d, p, n);
  out->row          = getU32(&d);
  out->generation   = getU32(&d);
  out->read_handle  = getU32(&d);
  out->write_handle = getU32(&d);
  out->word1        = getU32(&d);
  out->word3        = getU32(&d);
  return finishDec(&d, "FCAP_REC_VIEW_ROW", err);
}

FcapStatus fcapDecodeSamplerRow(const uint8_t *p, size_t n, FcapSamplerRowRec *out, FcapErr *err) {
  if (!out || (!p && n > 0)) return setErr(err, FCAP_E_BAD_ARG, "bad args to fcapDecodeSamplerRow");
  memset(out, 0, sizeof(*out));
  FcapDec d;
  decInit(&d, p, n);
  out->row = getU32(&d);
  for (int i = 0; i < 4; i++) out->w[i] = getU32(&d);
  return finishDec(&d, "FCAP_REC_SAMPLER_ROW", err);
}

static void *allocArray(size_t count, size_t elem_size) {
  if (count == 0) return NULL;
  return calloc(count, elem_size);
}

static int rangeInside(uint32_t first, uint32_t count, uint32_t total) {
  return first <= total && count <= total - first;
}

static int isValidItemQueue(uint32_t hdr_queues, FcapItemKind kind, uint32_t queue) {
  if (queue < hdr_queues) return 1;
  if (queue == FCAP_QUEUE_MAPS &&
      (kind == FCAP_ITEM_MAP || kind == FCAP_ITEM_SUBMIT || kind == FCAP_ITEM_CONVERT)) return 1;
  if (queue == FCAP_QUEUE_LANE && (kind == FCAP_ITEM_CONVERT || kind == FCAP_ITEM_SIGNAL)) return 1;
  return 0;
}

static FcapStatus validateStreamOps(const FcapStreamData *sd, FcapErr *err) {
  if ((sd->flags & ~(uint32_t)(EXEC_ORDER_TOTAL | EXEC_TIMES)) != 0) {
    return setErr(err, FCAP_E_UNSUPPORTED, "FCAP_ITEM_SUBMIT: unknown stream flags 0x%x", sd->flags);
  }
  for (uint32_t i = 0; i < sd->nops; i++) {
    uint32_t op = sd->ops[i].op;
    uint32_t at = sd->ops[i].at;
    switch (op) {
      case EXEC_OP_PASS:
        if (at >= sd->npasses) {
          return setErr(err, FCAP_E_SYNTAX, "FCAP_ITEM_SUBMIT: op[%u] PASS at=%u >= npasses=%u",
                        i, at, sd->npasses);
        }
        if (!rangeInside(sd->passes[at].first_draw, sd->passes[at].draws, sd->ndraws)) {
          return setErr(err, FCAP_E_SYNTAX, "FCAP_ITEM_SUBMIT: pass[%u] draw range out of bounds", at);
        }
        break;
      case EXEC_OP_DISPATCH:
        if (at >= sd->ndispatches) {
          return setErr(err, FCAP_E_SYNTAX, "FCAP_ITEM_SUBMIT: op[%u] DISPATCH at=%u >= ndispatches=%u",
                        i, at, sd->ndispatches);
        }
        break;
      case EXEC_OP_COPY:
        if (at >= sd->ncopies) {
          return setErr(err, FCAP_E_SYNTAX, "FCAP_ITEM_SUBMIT: op[%u] COPY at=%u >= ncopies=%u",
                        i, at, sd->ncopies);
        }
        break;
      case EXEC_OP_CLEAR:
        if (at >= sd->nclears) {
          return setErr(err, FCAP_E_SYNTAX, "FCAP_ITEM_SUBMIT: op[%u] CLEAR at=%u >= nclears=%u",
                        i, at, sd->nclears);
        }
        if (!rangeInside(sd->clears[at].first_rect, sd->clears[at].rects, sd->nrects)) {
          return setErr(err, FCAP_E_SYNTAX, "FCAP_ITEM_SUBMIT: clear[%u] rect range out of bounds", at);
        }
        break;
      case EXEC_OP_BARRIER:
        if (at >= sd->nbarriers) {
          return setErr(err, FCAP_E_SYNTAX, "FCAP_ITEM_SUBMIT: op[%u] BARRIER at=%u >= nbarriers=%u",
                        i, at, sd->nbarriers);
        }
        break;
      case EXEC_OP_LABEL:
        if (at >= sd->nlabels) {
          return setErr(err, FCAP_E_SYNTAX, "FCAP_ITEM_SUBMIT: op[%u] LABEL at=%u >= nlabels=%u",
                        i, at, sd->nlabels);
        }
        break;
      case EXEC_OP_RESOLVE:
        if (at >= sd->nresolves) {
          return setErr(err, FCAP_E_SYNTAX, "FCAP_ITEM_SUBMIT: op[%u] RESOLVE at=%u >= nresolves=%u",
                        i, at, sd->nresolves);
        }
        if (sd->resolves[at].count == 0 ||
            !rangeInside(sd->resolves[at].first, sd->resolves[at].count, FCAP_MAX_QUERIES)) {
          return setErr(err, FCAP_E_SYNTAX,
                        "FCAP_ITEM_SUBMIT: resolve[%u] query range [%u..+%u) out of bounds (max %u)",
                        at, sd->resolves[at].first, sd->resolves[at].count, (uint32_t)FCAP_MAX_QUERIES);
        }
        break;
      case EXEC_OP_MAP:
        if (at >= sd->nmaps) {
          return setErr(err, FCAP_E_SYNTAX, "FCAP_ITEM_SUBMIT: op[%u] MAP at=%u >= nmaps=%u",
                        i, at, sd->nmaps);
        }
        if (!rangeInside(sd->maps[at].first_page, sd->maps[at].pages, sd->npage_list)) {
          return setErr(err, FCAP_E_SYNTAX, "FCAP_ITEM_SUBMIT: map[%u] page range out of bounds", at);
        }
        break;
      case EXEC_OP_LIST:
        break;
      case EXEC_OP_QUERY_ZERO:
        if (!rangeInside(at & 0xffffu, (at >> 16) + 1u, FCAP_MAX_QUERIES))
          return setErr(err, FCAP_E_SYNTAX, "FCAP_ITEM_SUBMIT: op[%u] QUERY_ZERO range [%u..+%u) out of bounds", i, at & 0xffffu, (at >> 16) + 1u);
        break;
      case EXEC_OP_BUILD_AS:
        if (at >= sd->nbuild_as) {
          return setErr(err, FCAP_E_SYNTAX, "FCAP_ITEM_SUBMIT: op[%u] BUILD_AS at=%u >= nbuild_as=%u",
                        i, at, sd->nbuild_as);
        }
        if (sd->build_as[at].type == EXEC_RT_TYPE_BLAS &&
            !rangeInside(sd->build_as[at].first_geom, sd->build_as[at].geom_count, sd->nrt_geoms)) {
          return setErr(err, FCAP_E_SYNTAX, "FCAP_ITEM_SUBMIT: build_as[%u] geom range out of bounds", at);
        }
        break;
      case EXEC_OP_COPY_AS:
        if (at >= sd->ncopy_as) {
          return setErr(err, FCAP_E_SYNTAX, "FCAP_ITEM_SUBMIT: op[%u] COPY_AS at=%u >= ncopy_as=%u",
                        i, at, sd->ncopy_as);
        }
        break;
      default:
        return setErr(err, FCAP_E_UNSUPPORTED_RECORD, "FCAP_ITEM_SUBMIT: op[%u] unknown ExecOpKind %u",
                      i, op);
    }
  }
  return FCAP_OK;
}

static FcapStatus validateMapRanges(const ExecMap *maps, uint32_t nmaps,
                                    uint32_t npage_list, FcapErr *err) {
  for (uint32_t i = 0; i < nmaps; i++) {
    if (!rangeInside(maps[i].first_page, maps[i].pages, npage_list)) {
      return setErr(err, FCAP_E_SYNTAX, "FCAP_ITEM_MAP: map[%u] page range out of bounds", i);
    }
  }
  return FCAP_OK;
}

// Is an array of the stream missing though its count isn't zero?
static int streamArrayMissing(const FcapStreamData *sd) {
  return (sd->nops && !sd->ops) || (sd->npasses && !sd->passes) ||
         (sd->ndraws && !sd->draws) || (sd->ndispatches && !sd->dispatches) ||
         (sd->ncopies && !sd->copies) || (sd->nclears && !sd->clears) ||
         (sd->nrects && !sd->rects) || (sd->nbarriers && !sd->barriers) ||
         (sd->nlabels && !sd->labels) || (sd->nresolves && !sd->resolves) ||
         (sd->nmaps && !sd->maps) || (sd->npage_list && !sd->page_list) ||
         (sd->nrasters && !sd->rasters) || (sd->nbinds && !sd->binds) ||
         (sd->nbuild_as && !sd->build_as) || (sd->ncopy_as && !sd->copy_as) ||
         (sd->nrt_geoms && !sd->rt_geoms) || (sd->upload_bytes && !sd->upload);
}

FcapStatus fcapDecodeItem(const uint8_t *p, size_t n, FcapItemRec *out, FcapErr *err) {
  if (!out || (!p && n > 0)) return setErr(err, FCAP_E_BAD_ARG, "bad args to fcapDecodeItem");
  memset(out, 0, sizeof(*out));
  FcapDec d;
  decInit(&d, p, n);
  uint32_t kind = getU32(&d);
  getOpId(&d, &out->id);
  if (d.fail) return setErr(err, FCAP_E_TRUNCATED, "FCAP_REC_ITEM: truncated item header");
  out->kind = (FcapItemKind)kind;

  switch (kind) {
    case FCAP_ITEM_SUBMIT: {
      FcapStreamData *sd = &out->u.submit;
      sd->flags        = getU32(&d);
      sd->nops         = getU32(&d);
      sd->npasses      = getU32(&d);
      sd->ndraws       = getU32(&d);
      sd->ndispatches  = getU32(&d);
      sd->ncopies      = getU32(&d);
      sd->nclears      = getU32(&d);
      sd->nrects       = getU32(&d);
      sd->nbarriers    = getU32(&d);
      sd->nlabels      = getU32(&d);
      sd->nresolves    = getU32(&d);
      sd->nmaps        = getU32(&d);
      sd->npage_list   = getU32(&d);
      sd->nrasters     = getU32(&d);
      sd->nbinds       = getU32(&d);
      sd->nbuild_as    = getU32(&d);
      sd->ncopy_as     = getU32(&d);
      sd->nrt_geoms    = getU32(&d);
      sd->upload_bytes = getU64(&d);
      if (d.fail) return setErr(err, FCAP_E_TRUNCATED, "FCAP_ITEM_SUBMIT: truncated counts");

      uint64_t need = 0;
      int ok = 1;
      ok &= mulAddU64(need, sd->nops,        FCAP_WIRE_OP,       &need);
      ok &= mulAddU64(need, sd->npasses,     FCAP_WIRE_PASS,     &need);
      ok &= mulAddU64(need, sd->ndraws,      FCAP_WIRE_DRAW,     &need);
      ok &= mulAddU64(need, sd->ndispatches, FCAP_WIRE_DISPATCH, &need);
      ok &= mulAddU64(need, sd->ncopies,     FCAP_WIRE_COPY,     &need);
      ok &= mulAddU64(need, sd->nclears,     FCAP_WIRE_CLEAR,    &need);
      ok &= mulAddU64(need, sd->nrects,      FCAP_WIRE_RECT,     &need);
      ok &= mulAddU64(need, sd->nbarriers,   FCAP_WIRE_BARRIER,  &need);
      ok &= mulAddU64(need, sd->nlabels,     FCAP_WIRE_LABEL,    &need);
      ok &= mulAddU64(need, sd->nresolves,   FCAP_WIRE_RESOLVE,  &need);
      ok &= mulAddU64(need, sd->nmaps,       FCAP_WIRE_MAP,      &need);
      ok &= mulAddU64(need, sd->npage_list,  FCAP_WIRE_PAGE_ID,  &need);
      ok &= mulAddU64(need, sd->nrasters,    FCAP_WIRE_RASTER,   &need);
      ok &= mulAddU64(need, sd->nbinds,      FCAP_WIRE_BIND,     &need);
      ok &= mulAddU64(need, sd->nbuild_as,   FCAP_WIRE_BUILD_AS, &need);
      ok &= mulAddU64(need, sd->ncopy_as,    FCAP_WIRE_COPY_AS,  &need);
      ok &= mulAddU64(need, sd->nrt_geoms,   FCAP_WIRE_RT_GEOM,  &need);
      ok &= addU64(need, sd->upload_bytes, &need);
      if (!ok || need != (uint64_t)decRem(&d)) {
        memset(out, 0, sizeof(*out));
        return setErr(err, FCAP_E_SYNTAX,
                      "FCAP_ITEM_SUBMIT: array sizes (%llu) != remaining payload (%zu)",
                      (unsigned long long)need, decRem(&d));
      }

      sd->ops        = (ExecOp *)allocArray(sd->nops, sizeof(ExecOp));
      sd->passes     = (ExecPass *)allocArray(sd->npasses, sizeof(ExecPass));
      sd->draws      = (ExecDraw *)allocArray(sd->ndraws, sizeof(ExecDraw));
      sd->dispatches = (ExecDispatch *)allocArray(sd->ndispatches, sizeof(ExecDispatch));
      sd->copies     = (ExecCopy *)allocArray(sd->ncopies, sizeof(ExecCopy));
      sd->clears     = (ExecClear *)allocArray(sd->nclears, sizeof(ExecClear));
      sd->rects      = (ExecRect *)allocArray(sd->nrects, sizeof(ExecRect));
      sd->barriers   = (ExecBarrier *)allocArray(sd->nbarriers, sizeof(ExecBarrier));
      sd->labels     = (ExecLabel *)allocArray(sd->nlabels, sizeof(ExecLabel));
      sd->resolves   = (ExecResolve *)allocArray(sd->nresolves, sizeof(ExecResolve));
      sd->maps       = (ExecMap *)allocArray(sd->nmaps, sizeof(ExecMap));
      sd->page_list  = (uint32_t *)allocArray(sd->npage_list, sizeof(uint32_t));
      sd->rasters    = (ExecRaster *)allocArray(sd->nrasters, sizeof(ExecRaster));
      sd->binds      = (ExecBind *)allocArray(sd->nbinds, sizeof(ExecBind));
      sd->build_as   = (ExecBuildAS *)allocArray(sd->nbuild_as, sizeof(ExecBuildAS));
      sd->copy_as    = (ExecCopyAS *)allocArray(sd->ncopy_as, sizeof(ExecCopyAS));
      sd->rt_geoms   = (ExecRtGeom *)allocArray(sd->nrt_geoms, sizeof(ExecRtGeom));
      sd->upload     = (uint8_t *)allocArray((size_t)sd->upload_bytes, 1);

      if (streamArrayMissing(sd)) {
        fcapItemFree(out);
        return setErr(err, FCAP_E_NOMEM, "FCAP_ITEM_SUBMIT: out of memory");
      }

      for (uint32_t i = 0; i < sd->nops; i++)        getExecOp(&d, &sd->ops[i]);
      for (uint32_t i = 0; i < sd->npasses; i++)     getExecPass(&d, &sd->passes[i]);
      for (uint32_t i = 0; i < sd->ndraws; i++)      getExecDraw(&d, &sd->draws[i]);
      for (uint32_t i = 0; i < sd->ndispatches; i++) getExecDispatch(&d, &sd->dispatches[i]);
      for (uint32_t i = 0; i < sd->ncopies; i++)     getExecCopy(&d, &sd->copies[i]);
      for (uint32_t i = 0; i < sd->nclears; i++)     getExecClear(&d, &sd->clears[i]);
      for (uint32_t i = 0; i < sd->nrects; i++)      getExecRect(&d, &sd->rects[i]);
      for (uint32_t i = 0; i < sd->nbarriers; i++)   getExecBarrier(&d, &sd->barriers[i]);
      for (uint32_t i = 0; i < sd->nlabels; i++)     getExecLabel(&d, &sd->labels[i]);
      for (uint32_t i = 0; i < sd->nresolves; i++)   getExecResolve(&d, &sd->resolves[i]);
      for (uint32_t i = 0; i < sd->nmaps; i++)       getExecMap(&d, &sd->maps[i]);
      for (uint32_t i = 0; i < sd->npage_list; i++)  sd->page_list[i] = getU32(&d);
      for (uint32_t i = 0; i < sd->nrasters; i++)    getExecRaster(&d, &sd->rasters[i]);
      for (uint32_t i = 0; i < sd->nbinds; i++)      getExecBind(&d, &sd->binds[i]);
      for (uint32_t i = 0; i < sd->nbuild_as; i++)   getExecBuildAS(&d, &sd->build_as[i]);
      for (uint32_t i = 0; i < sd->ncopy_as; i++)    getExecCopyAS(&d, &sd->copy_as[i]);
      for (uint32_t i = 0; i < sd->nrt_geoms; i++)   getExecRtGeom(&d, &sd->rt_geoms[i]);
      if (sd->upload_bytes > 0) getBytes(&d, sd->upload, (size_t)sd->upload_bytes);
      FcapStatus ost = validateStreamOps(sd, err);
      if (ost != FCAP_OK) {
        fcapItemFree(out);
        return ost;
      }
      break;
    }
    case FCAP_ITEM_CONVERT: {
      uint32_t nj = getU32(&d);
      if (d.fail) return setErr(err, FCAP_E_TRUNCATED, "FCAP_ITEM_CONVERT: truncated njobs");
      uint64_t need = 0;
      if (!mulAddU64(0, nj, FCAP_WIRE_CONVERT, &need) || need != decRem(&d)) {
        memset(out, 0, sizeof(*out));
        return setErr(err, FCAP_E_SYNTAX, "FCAP_ITEM_CONVERT: njobs=%u != remaining %zu", nj, decRem(&d));
      }
      out->u.convert.njobs = nj;
      out->u.convert.jobs  = (GpuConvertJob *)allocArray(nj, sizeof(GpuConvertJob));
      if (nj && !out->u.convert.jobs) {
        fcapItemFree(out);
        return setErr(err, FCAP_E_NOMEM, "FCAP_ITEM_CONVERT: out of memory");
      }
      for (uint32_t i = 0; i < nj; i++) getConvertJob(&d, &out->u.convert.jobs[i]);
      break;
    }
    case FCAP_ITEM_SIGNAL:
    case FCAP_ITEM_WAIT:
      out->u.fence.fence_id     = getU64(&d);
      out->u.fence.value        = getU64(&d);
      out->u.fence.initial_cell = getU64(&d);
      break;
    case FCAP_ITEM_WAIT_LABEL:
      out->u.wait_label.va    = getU64(&d);
      out->u.wait_label.mask  = getU64(&d);
      out->u.wait_label.value = getU64(&d);
      out->u.wait_label.bytes = getU32(&d);
      out->u.wait_label.cmp   = getU32(&d);
      if (!d.fail && out->u.wait_label.bytes != 4u && out->u.wait_label.bytes != 8u) {
        memset(out, 0, sizeof(*out));
        return setErr(err, FCAP_E_SYNTAX, "FCAP_ITEM_WAIT_LABEL: invalid bytes=%u", out->u.wait_label.bytes);
      }
      if (!d.fail && out->u.wait_label.cmp > (uint32_t)EXEC_CMP_GT) {
        memset(out, 0, sizeof(*out));
        return setErr(err, FCAP_E_UNSUPPORTED, "FCAP_ITEM_WAIT_LABEL: unknown cmp=%u", out->u.wait_label.cmp);
      }
      break;
    case FCAP_ITEM_PRESENT:
      out->u.present.image_handle = getU32(&d);
      for (int i = 0; i < 4; i++) out->u.present.src[i] = getI32(&d);
      out->u.present.interval_us = getU32(&d);
      out->u.present.token       = getU64(&d);
      break;
    case FCAP_ITEM_PRESENT_PLANES:
      out->u.present_planes.plane0   = getU32(&d);
      out->u.present_planes.plane1   = getU32(&d);
      out->u.present_planes.frame_no = getU64(&d);
      if (!d.fail && decRem(&d) == 4u) {
        out->u.present_planes.p2_flags = getU32(&d);
      } else {
        out->u.present_planes.p2_flags = 0u;
      }
      if (!d.fail && (out->u.present_planes.p2_flags & ~(uint32_t)FCAP_PRESENT2_KNOWN_MASK) != 0u) {
        uint32_t bad_flags = out->u.present_planes.p2_flags;
        memset(out, 0, sizeof(*out));
        return setErr(err, FCAP_E_UNSUPPORTED,
                      "FCAP_ITEM_PRESENT_PLANES: unknown p2_flags 0x%x",
                      bad_flags);
      }
      break;
    case FCAP_ITEM_MAP: {
      uint32_t nm = getU32(&d);
      uint32_t np = getU32(&d);
      if (d.fail) return setErr(err, FCAP_E_TRUNCATED, "FCAP_ITEM_MAP: truncated counts");
      uint64_t need = 0;
      int ok = mulAddU64(0, nm, FCAP_WIRE_MAP, &need) &&
               mulAddU64(need, np, FCAP_WIRE_PAGE_ID, &need);
      if (!ok || need != decRem(&d)) {
        memset(out, 0, sizeof(*out));
        return setErr(err, FCAP_E_SYNTAX, "FCAP_ITEM_MAP: counts mismatch payload (%zu rem)", decRem(&d));
      }
      out->u.map_op.nmaps      = nm;
      out->u.map_op.npage_list = np;
      out->u.map_op.maps       = (ExecMap *)allocArray(nm, sizeof(ExecMap));
      out->u.map_op.page_list  = (uint32_t *)allocArray(np, sizeof(uint32_t));
      if ((nm && !out->u.map_op.maps) || (np && !out->u.map_op.page_list)) {
        fcapItemFree(out);
        return setErr(err, FCAP_E_NOMEM, "FCAP_ITEM_MAP: out of memory");
      }
      for (uint32_t i = 0; i < nm; i++) getExecMap(&d, &out->u.map_op.maps[i]);
      for (uint32_t i = 0; i < np; i++) out->u.map_op.page_list[i] = getU32(&d);
      FcapStatus mst = validateMapRanges(out->u.map_op.maps, nm, np, err);
      if (mst != FCAP_OK) {
        fcapItemFree(out);
        return mst;
      }
      break;
    }
    default:
      memset(out, 0, sizeof(*out));
      return setErr(err, FCAP_E_UNSUPPORTED_RECORD, "FCAP_REC_ITEM: unknown item kind %u", kind);
  }

  FcapStatus st = finishDec(&d, "FCAP_REC_ITEM", err);
  if (st != FCAP_OK) fcapItemFree(out);
  return st;
}

FcapStatus fcapDecodeAnchor(const uint8_t *p, size_t n, FcapAnchorRec *out, FcapErr *err) {
  if (!out || (!p && n > 0)) return setErr(err, FCAP_E_BAD_ARG, "bad args to fcapDecodeAnchor");
  memset(out, 0, sizeof(*out));
  FcapDec d;
  decInit(&d, p, n);
  uint32_t kind = getU32(&d);
  out->kind = (FcapAnchorKind)kind;
  getOpId(&d, &out->op_id);
  out->slot        = getI32(&d);
  out->resource_id = getU32(&d);
  out->width       = getU32(&d);
  out->height      = getU32(&d);
  out->format      = getU32(&d);
  out->bytes       = getU64(&d);
  getBytes(&d, out->sha256.b, 32);
  FcapStatus gst = getStrFixed(&d, out->name, sizeof(out->name), err, "anchor.name");
  if (gst != FCAP_OK) return gst;
  FcapStatus st = finishDec(&d, "FCAP_REC_ANCHOR", err);
  if (st != FCAP_OK) return st;
  if (kind < FCAP_ANCHOR_PRESENT || kind > FCAP_ANCHOR_BUFFER) {
    return setErr(err, FCAP_E_UNSUPPORTED, "FCAP_REC_ANCHOR: unknown anchor kind %u", kind);
  }
  return FCAP_OK;
}

FcapStatus fcapDecodeUnchecked(const uint8_t *p, size_t n, FcapUncheckedRec *out, FcapErr *err) {
  if (!out || (!p && n > 0)) return setErr(err, FCAP_E_BAD_ARG, "bad args to fcapDecodeUnchecked");
  memset(out, 0, sizeof(*out));
  FcapDec d;
  decInit(&d, p, n);
  getOpId(&d, &out->op_id);
  FcapStatus gst = getStrFixed(&d, out->resource_kind, sizeof(out->resource_kind), err, "unchecked.resource_kind");
  if (gst != FCAP_OK) return gst;
  gst = getStrFixed(&d, out->resource_id, sizeof(out->resource_id), err, "unchecked.resource_id");
  if (gst != FCAP_OK) return gst;
  gst = getStrFixed(&d, out->sub_id, sizeof(out->sub_id), err, "unchecked.sub_id");
  if (gst != FCAP_OK) return gst;
  gst = getStrFixed(&d, out->reason, sizeof(out->reason), err, "unchecked.reason");
  if (gst != FCAP_OK) return gst;
  FcapStatus st = finishDec(&d, "FCAP_REC_UNCHECKED", err);
  if (st != FCAP_OK) return st;
  if (out->reason[0] == '\0') {
    return setErr(err, FCAP_E_SYNTAX, "FCAP_REC_UNCHECKED: empty reason");
  }
  return FCAP_OK;
}

// FCAP_REC_TWIN (record version 1): fixed LE layout; the field order below is the wire order.
#define FCAP_TWIN_FIELDS(U32, U64)                                                              \
  U32(handle) U32(stencil_handle) U64(va) U64(bytes) U32(format) U32(mode) U32(dim) U32(width) \
  U32(height) U32(depth) U32(levels) U32(slices) U32(samples) U32(planes) U32(nmeta)            \
  U32(family) U32(plane0_e) U32(plane0_block) U64(plane_at[0]) U64(plane_at[1])                \
  U64(plane_bytes[0]) U64(plane_bytes[1]) U64(meta_at[0]) U64(meta_at[1]) U64(meta_bytes[0])  \
  U64(meta_bytes[1]) U32(flags) U32(usage) U32(sparse_first_tail) U32(ntex) U32(nslots)        \
  U32(parts_cpu) U32(parts_gpu) U32(parts_both) U32(parts_stale) U32(parts_meta)

static FcapStatus twinCheck(const FcapTwinRec *r, FcapErr *err) {
  if ((r->flags & ~(uint32_t)FCAP_TWIN_FLAG_KNOWN_MASK) != 0)
    return setErr(err, FCAP_E_UNSUPPORTED, "FCAP_REC_TWIN: unknown flags 0x%x", r->flags);
  if (!r->handle || !r->bytes || r->va + r->bytes < r->va || !r->planes || r->planes > 2 || r->nmeta > 2 ||
      !r->width || !r->height || !r->depth || !r->levels || r->levels > 15 || !r->slices || !r->samples)
    return setErr(err, FCAP_E_SYNTAX, "FCAP_REC_TWIN: invalid twin (handle=%u va=0x%llx bytes=%llu planes=%u nmeta=%u)",
                  r->handle, (unsigned long long)r->va, (unsigned long long)r->bytes, r->planes, r->nmeta);
  for (uint32_t i = 0; i < 2; i++) {
    if (r->plane_at[i] > r->bytes || r->plane_bytes[i] > r->bytes - r->plane_at[i] ||
        r->meta_at[i] > r->bytes || r->meta_bytes[i] > r->bytes - r->meta_at[i])
      return setErr(err, FCAP_E_SYNTAX, "FCAP_REC_TWIN: plane/meta range %u outside twin %u", i, r->handle);
  }
  return FCAP_OK;
}

FcapStatus fcapDecodeTwin(const uint8_t *p, size_t n, FcapTwinRec *out, FcapErr *err) {
  if (!out || (!p && n > 0)) return setErr(err, FCAP_E_BAD_ARG, "bad args to fcapDecodeTwin");
  memset(out, 0, sizeof(*out));
  FcapDec d;
  decInit(&d, p, n);
#define DEC32(f) out->f = getU32(&d);
#define DEC64(f) out->f = getU64(&d);
  FCAP_TWIN_FIELDS(DEC32, DEC64)
#undef DEC32
#undef DEC64
  FcapStatus st = finishDec(&d, "FCAP_REC_TWIN", err);
  if (st != FCAP_OK) return st;
  return twinCheck(out, err);
}

FcapStatus fcapDecodeEnd(const uint8_t *p, size_t n, FcapEndRec *out, FcapErr *err) {
  if (!out || (!p && n > 0)) return setErr(err, FCAP_E_BAD_ARG, "bad args to fcapDecodeEnd");
  memset(out, 0, sizeof(*out));
  FcapDec d;
  decInit(&d, p, n);
  out->total_records       = getU64(&d);
  out->total_payload_bytes = getU64(&d);
  getBytes(&d, out->stream_sha256.b, 32);
  out->pages_bytes = getU64(&d);
  getBytes(&d, out->pages_sha256.b, 32);
  out->textures_bytes = getU64(&d);
  getBytes(&d, out->textures_sha256.b, 32);
  out->blobs_bytes = getU64(&d);
  getBytes(&d, out->blobs_sha256.b, 32);
  return finishDec(&d, "FCAP_REC_END", err);
}

static _Atomic uint64_t g_fcap_tmp_nonce = 0;

struct FcapWriter {
  char dir[PATH_MAX];
  char tmp_suffix[48];
  FcapHeader hdr;
  uint32_t allowed_rec_mask;
  int fd_stream;
  int fd_pages;
  int fd_textures;
  int fd_blobs;
  int created_stream;
  int created_pages;
  int created_textures;
  int created_blobs;
  int created_sums;
  CC_SHA256_CTX sha_stream;
  CC_SHA256_CTX sha_file;
  CC_SHA256_CTX sha_pages;
  CC_SHA256_CTX sha_textures;
  CC_SHA256_CTX sha_blobs;
  uint64_t total_records;
  uint64_t total_payload_bytes;
  uint64_t pages_bytes;
  uint64_t textures_bytes;
  uint64_t blobs_bytes;
};

static int makeTmpName(const FcapWriter *w, const char *base, char out[128]) {
  int n = snprintf(out, 128, "%s%s", base, w->tmp_suffix);
  return n > 0 && n < 128;
}

static void unlinkTmp(const FcapWriter *w, const char *base, int *created_flag) {
  if (!created_flag || !*created_flag) return;
  char name[128], path[PATH_MAX];
  if (makeTmpName(w, base, name) && joinPath(path, sizeof(path), w->dir, name)) {
    unlink(path);
  }
  *created_flag = 0;
}

static int openTmpFile(const FcapWriter *w, const char *base, int *created_flag, FcapErr *err) {
  char name[128], path[PATH_MAX];
  if (!makeTmpName(w, base, name) || !joinPath(path, sizeof(path), w->dir, name)) {
    setErr(err, FCAP_E_BAD_ARG, "path too long for %s", base);
    return -1;
  }
  int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_TRUNC, 0644);
  if (fd < 0) {
    setErr(err, FCAP_E_IO, "open %s: %s", path, strerror(errno));
    return -1;
  }
  if (created_flag) *created_flag = 1;
  return fd;
}

static FcapStatus syncAndCloseFd(int *fd, const char *what, FcapErr *err) {
  if (*fd < 0) return FCAP_OK;
  int fsync_err = 0;
  while (fsync(*fd) != 0) {
    if (errno == EINTR) continue;
    fsync_err = errno;
    break;
  }
  int close_err = 0;
  if (close(*fd) != 0) close_err = errno;
  *fd = -1;
  if (fsync_err != 0) return setErr(err, FCAP_E_IO, "fsync %s: %s", what, strerror(fsync_err));
  if (close_err != 0) return setErr(err, FCAP_E_IO, "close %s: %s", what, strerror(close_err));
  return FCAP_OK;
}

static void closeWriterFds(FcapWriter *w) {
  if (w->fd_stream >= 0)   { close(w->fd_stream);   w->fd_stream = -1; }
  if (w->fd_pages >= 0)    { close(w->fd_pages);    w->fd_pages = -1; }
  if (w->fd_textures >= 0) { close(w->fd_textures); w->fd_textures = -1; }
  if (w->fd_blobs >= 0)    { close(w->fd_blobs);    w->fd_blobs = -1; }
}

static void cleanupWriterTmps(FcapWriter *w) {
  unlinkTmp(w, "fcap.bin", &w->created_stream);
  unlinkTmp(w, "pages.bin", &w->created_pages);
  unlinkTmp(w, "textures.bin", &w->created_textures);
  unlinkTmp(w, "blobs.bin", &w->created_blobs);
  unlinkTmp(w, "SHA256SUMS", &w->created_sums);
}

void fcapWriterAbort(FcapWriter *w) {
  if (!w) return;
  closeWriterFds(w);
  cleanupWriterTmps(w);
  free(w);
}

static FcapStatus writeStreamBytes(FcapWriter *w, const void *data, size_t len,
                                   int hash_into_stream, FcapErr *err) {
  if (len == 0) return FCAP_OK;
  if (writeAll(w->fd_stream, data, len) != 0) {
    return setErr(err, FCAP_E_IO, "write fcap.bin.tmp: %s", strerror(errno));
  }
  if (hash_into_stream) shaUpdateChunked(&w->sha_stream, data, len);
  shaUpdateChunked(&w->sha_file, data, len);
  return FCAP_OK;
}

static FcapStatus writeFrame(FcapWriter *w, FcapRecType rec_type, const uint8_t *payload,
                             size_t len, int is_end, FcapErr *err) {
  if (!w) return setErr(err, FCAP_E_BAD_ARG, "null writer");
  if ((uint32_t)rec_type == 0 || (uint32_t)rec_type > FCAP_REC_MAX_KNOWN ||
      !(w->allowed_rec_mask & (1u << (uint32_t)rec_type))) {
    return setErr(err, FCAP_E_UNSUPPORTED_RECORD,
                  "record type %u not declared in header table", (uint32_t)rec_type);
  }
  if (len > FCAP_MAX_PAYLOAD) {
    return setErr(err, FCAP_E_BAD_ARG, "record payload %zu exceeds max %u",
                  len, (uint32_t)FCAP_MAX_PAYLOAD);
  }
  uint8_t fh[8];
  uint32_t rt = (uint32_t)rec_type;
  uint32_t pl = (uint32_t)len;
  fh[0] = (uint8_t)(rt & 0xffu);
  fh[1] = (uint8_t)((rt >> 8) & 0xffu);
  fh[2] = (uint8_t)((rt >> 16) & 0xffu);
  fh[3] = (uint8_t)((rt >> 24) & 0xffu);
  fh[4] = (uint8_t)(pl & 0xffu);
  fh[5] = (uint8_t)((pl >> 8) & 0xffu);
  fh[6] = (uint8_t)((pl >> 16) & 0xffu);
  fh[7] = (uint8_t)((pl >> 24) & 0xffu);

  FcapStatus st = writeStreamBytes(w, fh, sizeof(fh), !is_end, err);
  if (st != FCAP_OK) return st;
  st = writeStreamBytes(w, payload, len, !is_end, err);
  if (st != FCAP_OK) return st;

  if (!is_end) {
    w->total_records++;
    if (!addU64(w->total_payload_bytes, (uint64_t)len, &w->total_payload_bytes)) {
      return setErr(err, FCAP_E_SYNTAX, "total_payload_bytes overflow");
    }
  }
  return FCAP_OK;
}

FcapWriter *fcapWriterOpen(const char *dir, const FcapHeader *hdr, FcapErr *err) {
  if (!dir || !dir[0] || !hdr) {
    setErr(err, FCAP_E_BAD_ARG, "null dir or header");
    return NULL;
  }
  if (strlen(dir) >= PATH_MAX - 96) {
    setErr(err, FCAP_E_BAD_ARG, "capture directory path too long");
    return NULL;
  }
  uint32_t mask = 0;
  if (fcapHeaderValidate(hdr, err) != FCAP_OK) return NULL;
  if (buildRecMask(hdr, &mask, err) != FCAP_OK) return NULL;

  if (mkdir(dir, 0755) != 0 && errno != EEXIST) {
    setErr(err, FCAP_E_IO, "mkdir %s: %s", dir, strerror(errno));
    return NULL;
  }
  struct stat st_dir;
  if (stat(dir, &st_dir) != 0 || !S_ISDIR(st_dir.st_mode)) {
    setErr(err, FCAP_E_IO, "%s is not a directory", dir);
    return NULL;
  }

  FcapWriter *w = (FcapWriter *)calloc(1, sizeof(*w));
  if (!w) {
    setErr(err, FCAP_E_NOMEM, "out of memory allocating FcapWriter");
    return NULL;
  }
  snprintf(w->dir, sizeof(w->dir), "%s", dir);
  uint64_t nonce = atomic_fetch_add_explicit(&g_fcap_tmp_nonce, 1u, memory_order_relaxed) + 1u;
  snprintf(w->tmp_suffix, sizeof(w->tmp_suffix), ".tmp.%ld.%llu",
           (long)getpid(), (unsigned long long)nonce);
  w->hdr = *hdr;
  w->allowed_rec_mask = mask;
  w->fd_stream = w->fd_pages = w->fd_textures = w->fd_blobs = -1;

  CC_SHA256_Init(&w->sha_stream);
  CC_SHA256_Init(&w->sha_file);
  CC_SHA256_Init(&w->sha_pages);
  CC_SHA256_Init(&w->sha_textures);
  CC_SHA256_Init(&w->sha_blobs);

  w->fd_stream   = openTmpFile(w, "fcap.bin", &w->created_stream, err);
  if (w->fd_stream < 0) goto fail;
  w->fd_pages    = openTmpFile(w, "pages.bin", &w->created_pages, err);
  if (w->fd_pages < 0) goto fail;
  w->fd_textures = openTmpFile(w, "textures.bin", &w->created_textures, err);
  if (w->fd_textures < 0) goto fail;
  w->fd_blobs    = openTmpFile(w, "blobs.bin", &w->created_blobs, err);
  if (w->fd_blobs < 0) goto fail;

  FcapEnc he;
  encInit(&he);
  if (encodeHeader(hdr, &he, err) != FCAP_OK) {
    encFree(&he);
    goto fail;
  }
  if (he.len > FCAP_MAX_HEADER_BYTES) {
    encFree(&he);
    setErr(err, FCAP_E_SYNTAX, "serialized header exceeds limit");
    goto fail;
  }
  uint8_t preamble[12];
  memcpy(preamble, FCAP_MAGIC, 8);
  uint32_t hlen = (uint32_t)he.len;
  preamble[8]  = (uint8_t)(hlen & 0xffu);
  preamble[9]  = (uint8_t)((hlen >> 8) & 0xffu);
  preamble[10] = (uint8_t)((hlen >> 16) & 0xffu);
  preamble[11] = (uint8_t)((hlen >> 24) & 0xffu);

  if (writeStreamBytes(w, preamble, sizeof(preamble), 1, err) != FCAP_OK ||
      writeStreamBytes(w, he.buf, he.len, 1, err) != FCAP_OK) {
    encFree(&he);
    goto fail;
  }
  encFree(&he);
  return w;

fail:
  fcapWriterAbort(w);
  return NULL;
}

static FcapStatus appendAux(int fd, CC_SHA256_CTX *sha, uint64_t *bytes_acc,
                            const void *data, size_t len, uint64_t *out_offset,
                            FcapHash *out_sha256, const char *what, FcapErr *err) {
  if (!data && len > 0) return setErr(err, FCAP_E_BAD_ARG, "null buffer for %s", what);
  uint64_t off = *bytes_acc;
  uint64_t next = 0;
  if (!addU64(off, (uint64_t)len, &next)) {
    return setErr(err, FCAP_E_SYNTAX, "%s byte offset overflow", what);
  }
  if (len > 0 && writeAll(fd, data, len) != 0) {
    return setErr(err, FCAP_E_IO, "write %s: %s", what, strerror(errno));
  }
  if (len > 0) shaUpdateChunked(sha, data, len);
  *bytes_acc = next;
  if (out_offset) *out_offset = off;
  if (out_sha256) fcapHashBytes(data, len, out_sha256);
  return FCAP_OK;
}

FcapStatus fcapWriterAppendPage(FcapWriter *w, const void *page_bytes,
                                uint64_t *out_offset, FcapErr *err) {
  if (!w || !page_bytes) return setErr(err, FCAP_E_BAD_ARG, "null writer or page_bytes");
  return appendAux(w->fd_pages, &w->sha_pages, &w->pages_bytes,
                   page_bytes, MEM_PAGE, out_offset, NULL, "pages.bin.tmp", err);
}

FcapStatus fcapWriterAppendTexSub(FcapWriter *w, const void *bytes, size_t len,
                                  uint64_t *out_offset, FcapHash *out_sha256, FcapErr *err) {
  if (!w) return setErr(err, FCAP_E_BAD_ARG, "null writer");
  return appendAux(w->fd_textures, &w->sha_textures, &w->textures_bytes,
                   bytes, len, out_offset, out_sha256, "textures.bin.tmp", err);
}

FcapStatus fcapWriterAppendBlob(FcapWriter *w, const void *bytes, size_t len,
                                uint64_t *out_offset, FcapHash *out_sha256, FcapErr *err) {
  if (!w) return setErr(err, FCAP_E_BAD_ARG, "null writer");
  if (len == 0) {
    if (out_offset) *out_offset = 0;
    if (out_sha256) memset(out_sha256, 0, sizeof(*out_sha256));
    return FCAP_OK;
  }
  return appendAux(w->fd_blobs, &w->sha_blobs, &w->blobs_bytes,
                   bytes, len, out_offset, out_sha256, "blobs.bin.tmp", err);
}

FcapStatus fcapWriteQueueType(FcapWriter *w, const FcapQueueTypeRec *r, FcapErr *err) {
  if (!w || !r) return setErr(err, FCAP_E_BAD_ARG, "null arg");
  if (r->queue >= w->hdr.queues) {
    return setErr(err, FCAP_E_BAD_ARG, "queue=%u >= hdr.queues=%u", r->queue, w->hdr.queues);
  }
  if (r->queue_type > EXEC_QUEUE_COPY) {
    return setErr(err, FCAP_E_UNSUPPORTED, "unknown queue_type=%u", r->queue_type);
  }
  FcapEnc e;
  encInit(&e);
  putU32(&e, r->queue);
  putU32(&e, r->queue_type);
  FcapStatus st = e.oom ? setErr(err, FCAP_E_NOMEM, "oom") :
                          writeFrame(w, FCAP_REC_QUEUE_TYPE, e.buf, e.len, 0, err);
  encFree(&e);
  return st;
}

FcapStatus fcapWritePageRun(FcapWriter *w, const FcapPageRunRec *r, FcapErr *err) {
  if (!w || !r) return setErr(err, FCAP_E_BAD_ARG, "null arg");
  if ((r->va_base & (uint64_t)(MEM_PAGE - 1u)) != 0) {
    return setErr(err, FCAP_E_BAD_ARG, "unaligned va_base 0x%llx", (unsigned long long)r->va_base);
  }
  uint64_t va_end = 0;
  if (!mulAddU64(r->va_base, r->count, MEM_PAGE, &va_end)) {
    return setErr(err, FCAP_E_BAD_ARG, "page_run va_base + count*MEM_PAGE overflow");
  }
  if (r->count > 0 && !r->entries) return setErr(err, FCAP_E_BAD_ARG, "null page entries");
  FcapEnc e;
  encInit(&e);
  putU64(&e, r->va_base);
  putU32(&e, r->count);
  for (uint32_t i = 0; i < r->count; i++) {
    if (r->entries[i].is_zero > 1u || (r->entries[i].is_zero == 1u && r->entries[i].data_offset != 0)) {
      encFree(&e);
      return setErr(err, FCAP_E_BAD_ARG, "invalid page entry[%u]", i);
    }
    putU32(&e, r->entries[i].phys_id);
    putU32(&e, r->entries[i].is_zero);
    putU64(&e, r->entries[i].data_offset);
  }
  FcapStatus st = e.oom ? setErr(err, FCAP_E_NOMEM, "oom") :
                          writeFrame(w, FCAP_REC_PAGE_RUN, e.buf, e.len, 0, err);
  encFree(&e);
  return st;
}

FcapStatus fcapWriteTexture(FcapWriter *w, const FcapTextureRec *r, FcapErr *err) {
  if (!w || !r) return setErr(err, FCAP_E_BAD_ARG, "null arg");
  if ((r->flags & ~FCAP_TEX_FLAG_KNOWN_MASK) != 0) {
    return setErr(err, FCAP_E_UNSUPPORTED, "unknown texture flags 0x%x", r->flags);
  }
  FcapEnc e;
  encInit(&e);
  putU32(&e, r->handle);
  putU32(&e, r->format);
  putU32(&e, r->type);
  putU32(&e, r->width);
  putU32(&e, r->height);
  putU32(&e, r->depth);
  putU32(&e, r->levels);
  putU32(&e, r->slices);
  putU32(&e, r->samples);
  putU32(&e, r->usage);
  putU32(&e, r->flags);
  FcapStatus st = e.oom ? setErr(err, FCAP_E_NOMEM, "oom") :
                          writeFrame(w, FCAP_REC_TEXTURE, e.buf, e.len, 0, err);
  encFree(&e);
  return st;
}

FcapStatus fcapWriteTexSub(FcapWriter *w, const FcapTexSubRec *r, FcapErr *err) {
  if (!w || !r) return setErr(err, FCAP_E_BAD_ARG, "null arg");
  FcapEnc e;
  encInit(&e);
  putU32(&e, r->handle);
  putU32(&e, r->level);
  putU32(&e, r->slice);
  putU32(&e, r->plane);
  putU32(&e, r->width);
  putU32(&e, r->height);
  putU32(&e, r->depth);
  putU64(&e, r->row_bytes);
  putU64(&e, r->data_offset);
  putU64(&e, r->data_bytes);
  putBytes(&e, r->sha256.b, 32);
  FcapStatus st = e.oom ? setErr(err, FCAP_E_NOMEM, "oom") :
                          writeFrame(w, FCAP_REC_TEX_SUB, e.buf, e.len, 0, err);
  encFree(&e);
  return st;
}

FcapStatus fcapWriteTexView(FcapWriter *w, const FcapTexViewRec *r, FcapErr *err) {
  if (!w || !r) return setErr(err, FCAP_E_BAD_ARG, "null arg");
  FcapEnc e;
  encInit(&e);
  putU32(&e, r->handle);
  putU32(&e, r->parent);
  putU32(&e, r->format);
  putU32(&e, r->type);
  putU32(&e, r->level);
  putU32(&e, r->levels);
  putU32(&e, r->slice);
  putU32(&e, r->slices);
  FcapStatus st = e.oom ? setErr(err, FCAP_E_NOMEM, "oom") :
                          writeFrame(w, FCAP_REC_TEX_VIEW, e.buf, e.len, 0, err);
  encFree(&e);
  return st;
}

FcapStatus fcapWritePipeline(FcapWriter *w, const FcapPipelineRec *r, FcapErr *err) {
  if (!w || !r) return setErr(err, FCAP_E_BAD_ARG, "null arg");
  if (r->targets > 8u) return setErr(err, FCAP_E_BAD_ARG, "pipeline targets=%u > 8", r->targets);
  FcapEnc e;
  encInit(&e);
  putU32(&e, r->handle);
  putU32(&e, r->key32);
  putBytes(&e, r->key, 32);
  putU32(&e, r->simd);
  for (int i = 0; i < 3; i++) putU32(&e, r->group[i]);
  for (int i = 0; i < 3; i++) putU32(&e, r->guest_group[i]);
  putU32(&e, r->mesh);
  putU32(&e, r->targets);
  for (int i = 0; i < 8; i++) putU32(&e, r->format[i]);
  putU32(&e, r->depth_format);
  putU32(&e, r->samples);
  putBytes(&e, r->blend, sizeof(r->blend));
  putBytes(&e, r->depth, sizeof(r->depth));
  putBytes(&e, r->stencil_front, sizeof(r->stencil_front));
  putBytes(&e, r->stencil_back, sizeof(r->stencil_back));
  for (int i = 0; i < 8; i++) putU32(&e, r->write_mask[i]);
  putU32(&e, r->strip_cut);
  for (int s = 0; s < 3; s++) {
    putU64(&e, r->stage[s].lib_offset);
    putU64(&e, r->stage[s].lib_bytes);
    putBytes(&e, r->stage[s].lib_sha256.b, 32);
    putU64(&e, r->stage[s].rdna_offset);
    putU64(&e, r->stage[s].rdna_bytes);
    putBytes(&e, r->stage[s].rdna_sha256.b, 32);
    FcapStatus sst = putStrFixed(&e, r->stage[s].name, sizeof(r->stage[s].name), err, "pipeline.stage.name");
    if (sst != FCAP_OK) {
      encFree(&e);
      return sst;
    }
  }
  FcapStatus st = e.oom ? setErr(err, FCAP_E_NOMEM, "oom") :
                          writeFrame(w, FCAP_REC_PIPELINE, e.buf, e.len, 0, err);
  encFree(&e);
  return st;
}

FcapStatus fcapWriteViewRow(FcapWriter *w, const FcapViewRowRec *r, FcapErr *err) {
  if (!w || !r) return setErr(err, FCAP_E_BAD_ARG, "null arg");
  if (r->row >= w->hdr.view_rows) {
    return setErr(err, FCAP_E_BAD_ARG, "view row=%u >= hdr.view_rows=%u", r->row, w->hdr.view_rows);
  }
  FcapEnc e;
  encInit(&e);
  putU32(&e, r->row);
  putU32(&e, r->generation);
  putU32(&e, r->read_handle);
  putU32(&e, r->write_handle);
  putU32(&e, r->word1);
  putU32(&e, r->word3);
  FcapStatus st = e.oom ? setErr(err, FCAP_E_NOMEM, "oom") :
                          writeFrame(w, FCAP_REC_VIEW_ROW, e.buf, e.len, 0, err);
  encFree(&e);
  return st;
}

FcapStatus fcapWriteSamplerRow(FcapWriter *w, const FcapSamplerRowRec *r, FcapErr *err) {
  if (!w || !r) return setErr(err, FCAP_E_BAD_ARG, "null arg");
  if (r->row >= w->hdr.sampler_rows) {
    return setErr(err, FCAP_E_BAD_ARG, "sampler row=%u >= hdr.sampler_rows=%u",
                  r->row, w->hdr.sampler_rows);
  }
  FcapEnc e;
  encInit(&e);
  putU32(&e, r->row);
  for (int i = 0; i < 4; i++) putU32(&e, r->w[i]);
  FcapStatus st = e.oom ? setErr(err, FCAP_E_NOMEM, "oom") :
                          writeFrame(w, FCAP_REC_SAMPLER_ROW, e.buf, e.len, 0, err);
  encFree(&e);
  return st;
}

FcapStatus fcapWriteItem(FcapWriter *w, const FcapItemRec *r, FcapErr *err) {
  if (!w || !r) return setErr(err, FCAP_E_BAD_ARG, "null arg");
  if (!isValidItemQueue(w->hdr.queues, r->kind, r->id.queue)) {
    return setErr(err, FCAP_E_BAD_ARG, "item queue=%u invalid for kind=%u (hdr.queues=%u)",
                  r->id.queue, (uint32_t)r->kind, w->hdr.queues);
  }
  FcapEnc e;
  encInit(&e);
  putU32(&e, (uint32_t)r->kind);
  putOpId(&e, &r->id);

  switch (r->kind) {
    case FCAP_ITEM_SUBMIT: {
      const FcapStreamData *sd = &r->u.submit;
      if (streamArrayMissing(sd)) {
        encFree(&e);
        return setErr(err, FCAP_E_BAD_ARG, "FCAP_ITEM_SUBMIT: null array pointer with non-zero count");
      }
      FcapStatus ost = validateStreamOps(sd, err);
      if (ost != FCAP_OK) {
        encFree(&e);
        return ost;
      }
      putU32(&e, sd->flags);
      putU32(&e, sd->nops);
      putU32(&e, sd->npasses);
      putU32(&e, sd->ndraws);
      putU32(&e, sd->ndispatches);
      putU32(&e, sd->ncopies);
      putU32(&e, sd->nclears);
      putU32(&e, sd->nrects);
      putU32(&e, sd->nbarriers);
      putU32(&e, sd->nlabels);
      putU32(&e, sd->nresolves);
      putU32(&e, sd->nmaps);
      putU32(&e, sd->npage_list);
      putU32(&e, sd->nrasters);
      putU32(&e, sd->nbinds);
      putU32(&e, sd->nbuild_as);
      putU32(&e, sd->ncopy_as);
      putU32(&e, sd->nrt_geoms);
      putU64(&e, sd->upload_bytes);
      for (uint32_t i = 0; i < sd->nops; i++)        putExecOp(&e, &sd->ops[i]);
      for (uint32_t i = 0; i < sd->npasses; i++)     putExecPass(&e, &sd->passes[i]);
      for (uint32_t i = 0; i < sd->ndraws; i++)      putExecDraw(&e, &sd->draws[i]);
      for (uint32_t i = 0; i < sd->ndispatches; i++) putExecDispatch(&e, &sd->dispatches[i]);
      for (uint32_t i = 0; i < sd->ncopies; i++)     putExecCopy(&e, &sd->copies[i]);
      for (uint32_t i = 0; i < sd->nclears; i++)     putExecClear(&e, &sd->clears[i]);
      for (uint32_t i = 0; i < sd->nrects; i++)      putExecRect(&e, &sd->rects[i]);
      for (uint32_t i = 0; i < sd->nbarriers; i++)   putExecBarrier(&e, &sd->barriers[i]);
      for (uint32_t i = 0; i < sd->nlabels; i++)     putExecLabel(&e, &sd->labels[i]);
      for (uint32_t i = 0; i < sd->nresolves; i++)   putExecResolve(&e, &sd->resolves[i]);
      for (uint32_t i = 0; i < sd->nmaps; i++)       putExecMap(&e, &sd->maps[i]);
      for (uint32_t i = 0; i < sd->npage_list; i++)  putU32(&e, sd->page_list[i]);
      for (uint32_t i = 0; i < sd->nrasters; i++)    putExecRaster(&e, &sd->rasters[i]);
      for (uint32_t i = 0; i < sd->nbinds; i++)      putExecBind(&e, &sd->binds[i]);
      for (uint32_t i = 0; i < sd->nbuild_as; i++)   putExecBuildAS(&e, &sd->build_as[i]);
      for (uint32_t i = 0; i < sd->ncopy_as; i++)    putExecCopyAS(&e, &sd->copy_as[i]);
      for (uint32_t i = 0; i < sd->nrt_geoms; i++)   putExecRtGeom(&e, &sd->rt_geoms[i]);
      if (sd->upload_bytes > 0) putBytes(&e, sd->upload, (size_t)sd->upload_bytes);
      break;
    }
    case FCAP_ITEM_CONVERT:
      if (r->u.convert.njobs && !r->u.convert.jobs) {
        encFree(&e);
        return setErr(err, FCAP_E_BAD_ARG, "FCAP_ITEM_CONVERT: null jobs");
      }
      putU32(&e, r->u.convert.njobs);
      for (uint32_t i = 0; i < r->u.convert.njobs; i++) putConvertJob(&e, &r->u.convert.jobs[i]);
      break;
    case FCAP_ITEM_SIGNAL:
    case FCAP_ITEM_WAIT:
      putU64(&e, r->u.fence.fence_id);
      putU64(&e, r->u.fence.value);
      putU64(&e, r->u.fence.initial_cell);
      break;
    case FCAP_ITEM_WAIT_LABEL:
      if (r->u.wait_label.bytes != 4u && r->u.wait_label.bytes != 8u) {
        encFree(&e);
        return setErr(err, FCAP_E_BAD_ARG, "FCAP_ITEM_WAIT_LABEL: invalid bytes=%u", r->u.wait_label.bytes);
      }
      if (r->u.wait_label.cmp > (uint32_t)EXEC_CMP_GT) {
        encFree(&e);
        return setErr(err, FCAP_E_UNSUPPORTED, "FCAP_ITEM_WAIT_LABEL: unknown cmp=%u", r->u.wait_label.cmp);
      }
      putU64(&e, r->u.wait_label.va);
      putU64(&e, r->u.wait_label.mask);
      putU64(&e, r->u.wait_label.value);
      putU32(&e, r->u.wait_label.bytes);
      putU32(&e, r->u.wait_label.cmp);
      break;
    case FCAP_ITEM_PRESENT:
      putU32(&e, r->u.present.image_handle);
      for (int i = 0; i < 4; i++) putI32(&e, r->u.present.src[i]);
      putU32(&e, r->u.present.interval_us);
      putU64(&e, r->u.present.token);
      break;
    case FCAP_ITEM_PRESENT_PLANES:
      if ((r->u.present_planes.p2_flags & ~(uint32_t)FCAP_PRESENT2_KNOWN_MASK) != 0u) {
        encFree(&e);
        return setErr(err, FCAP_E_UNSUPPORTED,
                      "FCAP_ITEM_PRESENT_PLANES: unknown p2_flags 0x%x",
                      r->u.present_planes.p2_flags);
      }
      putU32(&e, r->u.present_planes.plane0);
      putU32(&e, r->u.present_planes.plane1);
      putU64(&e, r->u.present_planes.frame_no);
      putU32(&e, r->u.present_planes.p2_flags);
      break;
    case FCAP_ITEM_MAP:
      if ((r->u.map_op.nmaps && !r->u.map_op.maps) ||
          (r->u.map_op.npage_list && !r->u.map_op.page_list)) {
        encFree(&e);
        return setErr(err, FCAP_E_BAD_ARG, "FCAP_ITEM_MAP: null maps/page_list");
      }
      {
        FcapStatus mst = validateMapRanges(r->u.map_op.maps, r->u.map_op.nmaps,
                                           r->u.map_op.npage_list, err);
        if (mst != FCAP_OK) {
          encFree(&e);
          return mst;
        }
      }
      putU32(&e, r->u.map_op.nmaps);
      putU32(&e, r->u.map_op.npage_list);
      for (uint32_t i = 0; i < r->u.map_op.nmaps; i++) putExecMap(&e, &r->u.map_op.maps[i]);
      for (uint32_t i = 0; i < r->u.map_op.npage_list; i++) putU32(&e, r->u.map_op.page_list[i]);
      break;
    default:
      encFree(&e);
      return setErr(err, FCAP_E_UNSUPPORTED_RECORD, "unknown item kind %u", (uint32_t)r->kind);
  }

  FcapStatus st = e.oom ? setErr(err, FCAP_E_NOMEM, "oom") :
                          writeFrame(w, FCAP_REC_ITEM, e.buf, e.len, 0, err);
  encFree(&e);
  return st;
}

FcapStatus fcapWriteAnchor(FcapWriter *w, const FcapAnchorRec *r, FcapErr *err) {
  if (!w || !r) return setErr(err, FCAP_E_BAD_ARG, "null arg");
  if (r->kind < FCAP_ANCHOR_PRESENT || r->kind > FCAP_ANCHOR_BUFFER) {
    return setErr(err, FCAP_E_UNSUPPORTED, "unknown anchor kind %u", (uint32_t)r->kind);
  }
  FcapEnc e;
  encInit(&e);
  putU32(&e, (uint32_t)r->kind);
  putOpId(&e, &r->op_id);
  putI32(&e, r->slot);
  putU32(&e, r->resource_id);
  putU32(&e, r->width);
  putU32(&e, r->height);
  putU32(&e, r->format);
  putU64(&e, r->bytes);
  putBytes(&e, r->sha256.b, 32);
  FcapStatus sst = putStrFixed(&e, r->name, sizeof(r->name), err, "anchor.name");
  if (sst != FCAP_OK) {
    encFree(&e);
    return sst;
  }
  FcapStatus st = e.oom ? setErr(err, FCAP_E_NOMEM, "oom") :
                          writeFrame(w, FCAP_REC_ANCHOR, e.buf, e.len, 0, err);
  encFree(&e);
  return st;
}

FcapStatus fcapWriteUnchecked(FcapWriter *w, const FcapUncheckedRec *r, FcapErr *err) {
  if (!w || !r) return setErr(err, FCAP_E_BAD_ARG, "null arg");
  if (r->reason[0] == '\0') return setErr(err, FCAP_E_BAD_ARG, "empty unchecked reason");
  FcapEnc e;
  encInit(&e);
  putOpId(&e, &r->op_id);
  FcapStatus sst = putStrFixed(&e, r->resource_kind, sizeof(r->resource_kind), err, "unchecked.resource_kind");
  if (sst == FCAP_OK) sst = putStrFixed(&e, r->resource_id, sizeof(r->resource_id), err, "unchecked.resource_id");
  if (sst == FCAP_OK) sst = putStrFixed(&e, r->sub_id, sizeof(r->sub_id), err, "unchecked.sub_id");
  if (sst == FCAP_OK) sst = putStrFixed(&e, r->reason, sizeof(r->reason), err, "unchecked.reason");
  if (sst != FCAP_OK) {
    encFree(&e);
    return sst;
  }
  FcapStatus st = e.oom ? setErr(err, FCAP_E_NOMEM, "oom") :
                          writeFrame(w, FCAP_REC_UNCHECKED, e.buf, e.len, 0, err);
  encFree(&e);
  return st;
}

FcapStatus fcapWriteTwin(FcapWriter *w, const FcapTwinRec *r, FcapErr *err) {
  if (!w || !r) return setErr(err, FCAP_E_BAD_ARG, "null arg");
  FcapStatus st = twinCheck(r, err);
  if (st != FCAP_OK) return st;
  FcapEnc e;
  encInit(&e);
#define ENC32(f) putU32(&e, r->f);
#define ENC64(f) putU64(&e, r->f);
  FCAP_TWIN_FIELDS(ENC32, ENC64)
#undef ENC32
#undef ENC64
  st = e.oom ? setErr(err, FCAP_E_NOMEM, "oom") : writeFrame(w, FCAP_REC_TWIN, e.buf, e.len, 0, err);
  encFree(&e);
  return st;
}

static FcapStatus renameTmpToFinal(FcapWriter *w, const char *base, int *created_flag, FcapErr *err) {
  char tname[128], a[PATH_MAX], b[PATH_MAX];
  if (!makeTmpName(w, base, tname) ||
      !joinPath(a, sizeof(a), w->dir, tname) ||
      !joinPath(b, sizeof(b), w->dir, base)) {
    return setErr(err, FCAP_E_BAD_ARG, "path too long renaming %s", base);
  }
  if (rename(a, b) != 0) {
    return setErr(err, FCAP_E_IO, "rename %s -> %s: %s", a, b, strerror(errno));
  }
  if (created_flag) *created_flag = 0;
  return FCAP_OK;
}

static FcapStatus fsyncDirPath(const char *dir, FcapErr *err) {
  int dfd = open(dir, O_RDONLY);
  if (dfd < 0) return setErr(err, FCAP_E_IO, "open dir %s for fsync: %s", dir, strerror(errno));
  int ferr = 0;
  while (fsync(dfd) != 0) {
    if (errno == EINTR) continue;
    ferr = errno;
    break;
  }
  int cerr = (close(dfd) != 0) ? errno : 0;
  if (ferr != 0) {
    return setErr(err, FCAP_E_IO, "fsync dir %s: %s", dir, strerror(ferr));
  }
  if (cerr != 0) return setErr(err, FCAP_E_IO, "close dir %s: %s", dir, strerror(cerr));
  return FCAP_OK;
}

FcapStatus fcapWriterClose(FcapWriter *w, FcapEndRec *out_end, FcapErr *err) {
  if (!w) return setErr(err, FCAP_E_BAD_ARG, "null writer");

  FcapEndRec end;
  memset(&end, 0, sizeof(end));
  end.total_records       = w->total_records;
  end.total_payload_bytes = w->total_payload_bytes;
  CC_SHA256_Final(end.stream_sha256.b, &w->sha_stream);
  end.pages_bytes = w->pages_bytes;
  CC_SHA256_Final(end.pages_sha256.b, &w->sha_pages);
  end.textures_bytes = w->textures_bytes;
  CC_SHA256_Final(end.textures_sha256.b, &w->sha_textures);
  end.blobs_bytes = w->blobs_bytes;
  CC_SHA256_Final(end.blobs_sha256.b, &w->sha_blobs);

  FcapEnc e;
  encInit(&e);
  putU64(&e, end.total_records);
  putU64(&e, end.total_payload_bytes);
  putBytes(&e, end.stream_sha256.b, 32);
  putU64(&e, end.pages_bytes);
  putBytes(&e, end.pages_sha256.b, 32);
  putU64(&e, end.textures_bytes);
  putBytes(&e, end.textures_sha256.b, 32);
  putU64(&e, end.blobs_bytes);
  putBytes(&e, end.blobs_sha256.b, 32);

  FcapStatus st = e.oom ? setErr(err, FCAP_E_NOMEM, "oom") :
                          writeFrame(w, FCAP_REC_END, e.buf, e.len, 1, err);
  encFree(&e);
  if (st != FCAP_OK) {
    fcapWriterAbort(w);
    return st;
  }

  FcapHash file_sha;
  CC_SHA256_Final(file_sha.b, &w->sha_file);

  if ((st = syncAndCloseFd(&w->fd_stream, "fcap.bin.tmp", err)) != FCAP_OK ||
      (st = syncAndCloseFd(&w->fd_pages, "pages.bin.tmp", err)) != FCAP_OK ||
      (st = syncAndCloseFd(&w->fd_textures, "textures.bin.tmp", err)) != FCAP_OK ||
      (st = syncAndCloseFd(&w->fd_blobs, "blobs.bin.tmp", err)) != FCAP_OK) {
    fcapWriterAbort(w);
    return st;
  }

  // The SHA256SUMS staging file covers all 4 capture files.
  int fd_sums = openTmpFile(w, "SHA256SUMS", &w->created_sums, err);
  if (fd_sums < 0) {
    fcapWriterAbort(w);
    return err ? err->status : FCAP_E_IO;
  }
  char h_fcap[65], h_pages[65], h_tex[65], h_blobs[65];
  char sums_buf[512];
  int sn = snprintf(sums_buf, sizeof(sums_buf),
                    "%s  fcap.bin\n%s  pages.bin\n%s  textures.bin\n%s  blobs.bin\n",
                    fcapHashHex(&file_sha, h_fcap),
                    fcapHashHex(&end.pages_sha256, h_pages),
                    fcapHashHex(&end.textures_sha256, h_tex),
                    fcapHashHex(&end.blobs_sha256, h_blobs));
  if (sn <= 0 || (size_t)sn >= sizeof(sums_buf) || writeAll(fd_sums, sums_buf, (size_t)sn) != 0) {
    close(fd_sums);
    setErr(err, FCAP_E_IO, "write SHA256SUMS staging file failed");
    fcapWriterAbort(w);
    return FCAP_E_IO;
  }
  if ((st = syncAndCloseFd(&fd_sums, "SHA256SUMS.tmp", err)) != FCAP_OK) {
    fcapWriterAbort(w);
    return st;
  }

  // Publish in this order: aux files, fcap.bin, SHA256SUMS last.
  if ((st = renameTmpToFinal(w, "pages.bin", &w->created_pages, err)) != FCAP_OK ||
      (st = renameTmpToFinal(w, "textures.bin", &w->created_textures, err)) != FCAP_OK ||
      (st = renameTmpToFinal(w, "blobs.bin", &w->created_blobs, err)) != FCAP_OK ||
      (st = renameTmpToFinal(w, "fcap.bin", &w->created_stream, err)) != FCAP_OK ||
      (st = renameTmpToFinal(w, "SHA256SUMS", &w->created_sums, err)) != FCAP_OK ||
      (st = fsyncDirPath(w->dir, err)) != FCAP_OK) {
    fcapWriterAbort(w);
    return st;
  }

  if (out_end) *out_end = end;
  free(w);
  return FCAP_OK;
}

struct FcapReader {
  char dir[PATH_MAX];
  int fd;
  FcapHeader hdr;
  uint32_t allowed_rec_mask;
  CC_SHA256_CTX sha_stream;
  uint64_t records_read;
  uint64_t payload_bytes_read;
  int seen_end;
  int want_twins;
};

static int openRegularReadOnly(const char *path, struct stat *out_st, FcapErr *err) {
  struct stat lst;
  if (lstat(path, &lst) != 0) {
    int saved = errno;
    setErr(err, FCAP_E_IO, "lstat %s: %s", path, strerror(saved));
    errno = saved;
    return -1;
  }
  if (!S_ISREG(lst.st_mode)) {
    setErr(err, FCAP_E_IO, "%s is not a regular file (symlink/FIFO/dir refused)", path);
    errno = EINVAL;
    return -1;
  }
  int fd = open(path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW);
  if (fd < 0) {
    int saved = errno;
    setErr(err, FCAP_E_IO, "open %s: %s", path, strerror(saved));
    errno = saved;
    return -1;
  }
  struct stat fst;
  if (fstat(fd, &fst) != 0 || !S_ISREG(fst.st_mode) ||
      fst.st_dev != lst.st_dev || fst.st_ino != lst.st_ino) {
    setErr(err, FCAP_E_IO, "%s is not a regular file or changed during open", path);
    close(fd);
    errno = EINVAL;
    return -1;
  }
  if (out_st) *out_st = fst;
  return fd;
}

static int fileExistsInDir(const char *dir, const char *name, struct stat *out_st) {
  char path[PATH_MAX];
  if (!joinPath(path, sizeof(path), dir, name)) return 0;
  struct stat st;
  if (stat(path, &st) != 0) return 0;
  if (out_st) *out_st = st;
  return S_ISREG(st.st_mode);
}

FcapReader *fcapReaderOpen(const char *dir, FcapErr *err) {
  if (!dir || !dir[0]) {
    setErr(err, FCAP_E_BAD_ARG, "null capture dir");
    return NULL;
  }
  if (strlen(dir) >= PATH_MAX - 32) {
    setErr(err, FCAP_E_BAD_ARG, "capture dir path too long");
    return NULL;
  }

  char path[PATH_MAX];
  if (!joinPath(path, sizeof(path), dir, "fcap.bin")) {
    setErr(err, FCAP_E_BAD_ARG, "capture dir path too long");
    return NULL;
  }

  int fd = openRegularReadOnly(path, NULL, err);
  if (fd < 0) {
    // Detect format-1 captures (info.bin).
    struct stat st_info;
    if (errno == ENOENT && fileExistsInDir(dir, "info.bin", &st_info)) {
      setErr(err, FCAP_E_OLD_FORMAT,
             "refusing legacy format-1 capture '%s' (found info.bin, size %lld; recapture with fcap v%u)",
             dir, (long long)st_info.st_size, FCAP_FORMAT_VERSION);
      return NULL;
    }
    return NULL;
  }

  uint8_t preamble[12];
  ssize_t got = readUpTo(fd, preamble, sizeof(preamble));
  if (got < 0) {
    setErr(err, FCAP_E_IO, "read %s: %s", path, strerror(errno));
    close(fd);
    return NULL;
  }
  if (got == 0) {
    setErr(err, FCAP_E_TRUNCATED, "%s is empty", path);
    close(fd);
    return NULL;
  }
  size_t mcheck = (size_t)got < 8 ? (size_t)got : 8;
  if (memcmp(preamble, FCAP_MAGIC, mcheck) != 0) {
    // Has someone renamed a 16-byte format-1 info.bin into fcap.bin?
    struct stat st_fcap;
    if (got >= 4 && fstat(fd, &st_fcap) == 0 && st_fcap.st_size == 16 &&
        preamble[0] == 1 && preamble[1] == 0 && preamble[2] == 0 && preamble[3] == 0) {
      setErr(err, FCAP_E_OLD_FORMAT, "refusing legacy format-1 binary header in %s", path);
    } else {
      setErr(err, FCAP_E_MAGIC, "%s does not begin with XNFCAP magic", path);
    }
    close(fd);
    return NULL;
  }
  if (got < 12) {
    setErr(err, FCAP_E_TRUNCATED, "%s truncated in file preamble", path);
    close(fd);
    return NULL;
  }

  uint32_t hlen = (uint32_t)preamble[8] | ((uint32_t)preamble[9] << 8) |
                  ((uint32_t)preamble[10] << 16) | ((uint32_t)preamble[11] << 24);
  if (hlen < 4u || hlen > FCAP_MAX_HEADER_BYTES) {
    setErr(err, FCAP_E_SYNTAX, "%s invalid header length %u", path, hlen);
    close(fd);
    return NULL;
  }

  uint8_t *hbuf = (uint8_t *)malloc(hlen);
  if (!hbuf) {
    setErr(err, FCAP_E_NOMEM, "out of memory reading header");
    close(fd);
    return NULL;
  }
  ssize_t hgot = readUpTo(fd, hbuf, hlen);
  if (hgot < 0) {
    setErr(err, FCAP_E_IO, "read header %s: %s", path, strerror(errno));
    free(hbuf);
    close(fd);
    return NULL;
  }
  if ((size_t)hgot != hlen) {
    setErr(err, FCAP_E_TRUNCATED, "%s truncated header (%zd/%u bytes)", path, hgot, hlen);
    free(hbuf);
    close(fd);
    return NULL;
  }

  FcapReader *r = (FcapReader *)calloc(1, sizeof(*r));
  if (!r) {
    setErr(err, FCAP_E_NOMEM, "out of memory allocating FcapReader");
    free(hbuf);
    close(fd);
    return NULL;
  }
  if (decodeHeader(hbuf, hlen, &r->hdr, err) != FCAP_OK ||
      buildRecMask(&r->hdr, &r->allowed_rec_mask, err) != FCAP_OK) {
    free(hbuf);
    free(r);
    close(fd);
    return NULL;
  }

  snprintf(r->dir, sizeof(r->dir), "%s", dir);
  r->fd = fd;
  CC_SHA256_Init(&r->sha_stream);
  shaUpdateChunked(&r->sha_stream, preamble, sizeof(preamble));
  shaUpdateChunked(&r->sha_stream, hbuf, hlen);
  free(hbuf);
  return r;
}

const FcapHeader *fcapReaderHeader(const FcapReader *r) { return r ? &r->hdr : NULL; }
void fcapReaderWantTwins(FcapReader *r, int want) { if (r) r->want_twins = want ? 1 : 0; }

void fcapReaderClose(FcapReader *r) {
  if (!r) return;
  if (r->fd >= 0) close(r->fd);
  free(r);
}

static FcapStatus readerNextOne(FcapReader *r, uint32_t *out_type, uint8_t **out_payload,
                               size_t *out_len, int *out_eof, FcapErr *err) {
  if (!r || !out_type || !out_payload || !out_len || !out_eof) {
    return setErr(err, FCAP_E_BAD_ARG, "null arg to fcapReaderNextRaw");
  }
  *out_type = 0;
  *out_payload = NULL;
  *out_len = 0;
  *out_eof = 0;

  if (r->seen_end) {
    *out_eof = 1;
    return FCAP_OK;
  }

  uint8_t fh[8];
  ssize_t got = readUpTo(r->fd, fh, sizeof(fh));
  if (got < 0) return setErr(err, FCAP_E_IO, "read record header: %s", strerror(errno));
  if (got == 0) {
    return setErr(err, FCAP_E_TRUNCATED, "unexpected EOF before FCAP_REC_END");
  }
  if (got < 8) {
    return setErr(err, FCAP_E_TRUNCATED, "truncated record header (%zd/8 bytes)", got);
  }

  uint32_t rt = (uint32_t)fh[0] | ((uint32_t)fh[1] << 8) |
                ((uint32_t)fh[2] << 16) | ((uint32_t)fh[3] << 24);
  uint32_t pl = (uint32_t)fh[4] | ((uint32_t)fh[5] << 8) |
                ((uint32_t)fh[6] << 16) | ((uint32_t)fh[7] << 24);

  if (rt == 0 || rt > FCAP_REC_MAX_KNOWN || !(r->allowed_rec_mask & (1u << rt))) {
    return setErr(err, FCAP_E_UNSUPPORTED_RECORD,
                  "unsupported or undeclared record type %u in stream", rt);
  }
  if (pl > FCAP_MAX_PAYLOAD) {
    return setErr(err, FCAP_E_SYNTAX, "record type %u payload %u exceeds cap %u",
                  rt, pl, (uint32_t)FCAP_MAX_PAYLOAD);
  }

  uint8_t *buf = NULL;
  if (pl > 0) {
    buf = (uint8_t *)malloc(pl);
    if (!buf) return setErr(err, FCAP_E_NOMEM, "out of memory reading record payload (%u bytes)", pl);
    ssize_t pgot = readUpTo(r->fd, buf, pl);
    if (pgot < 0) {
      free(buf);
      return setErr(err, FCAP_E_IO, "read record payload: %s", strerror(errno));
    }
    if ((uint32_t)pgot != pl) {
      free(buf);
      return setErr(err, FCAP_E_TRUNCATED, "truncated record type %u payload (%zd/%u bytes)",
                    rt, pgot, pl);
    }
  }

  if (rt == FCAP_REC_END) {
    FcapEndRec end;
    FcapStatus st = fcapDecodeEnd(buf, pl, &end, err);
    if (st != FCAP_OK) {
      free(buf);
      return st;
    }
    FcapHash actual_sha;
    CC_SHA256_Final(actual_sha.b, &r->sha_stream);
    if (end.total_records != r->records_read ||
        end.total_payload_bytes != r->payload_bytes_read) {
      free(buf);
      return setErr(err, FCAP_E_CHECKSUM,
                    "FCAP_REC_END count mismatch: end=(%llu recs, %llu bytes) actual=(%llu recs, %llu bytes)",
                    (unsigned long long)end.total_records,
                    (unsigned long long)end.total_payload_bytes,
                    (unsigned long long)r->records_read,
                    (unsigned long long)r->payload_bytes_read);
    }
    if (!fcapHashEqual(&end.stream_sha256, &actual_sha)) {
      free(buf);
      return setErr(err, FCAP_E_CHECKSUM, "FCAP_REC_END stream SHA-256 mismatch");
    }
    uint8_t extra = 0;
    ssize_t tr = readUpTo(r->fd, &extra, 1);
    if (tr < 0) {
      free(buf);
      return setErr(err, FCAP_E_IO, "checking EOF after FCAP_REC_END: %s", strerror(errno));
    }
    if (tr > 0) {
      free(buf);
      return setErr(err, FCAP_E_SYNTAX, "trailing bytes present after FCAP_REC_END");
    }
    r->seen_end = 1;
  } else {
    shaUpdateChunked(&r->sha_stream, fh, sizeof(fh));
    if (pl > 0) shaUpdateChunked(&r->sha_stream, buf, pl);
    r->records_read++;
    if (!addU64(r->payload_bytes_read, (uint64_t)pl, &r->payload_bytes_read)) {
      free(buf);
      return setErr(err, FCAP_E_SYNTAX, "payload_bytes_read overflow");
    }
  }

  *out_type = rt;
  *out_payload = buf;
  *out_len = pl;
  return FCAP_OK;
}

FcapStatus fcapReaderNextRaw(FcapReader *r, uint32_t *out_type, uint8_t **out_payload,
                             size_t *out_len, int *out_eof, FcapErr *err) {
  for (;;) {
    FcapStatus st = readerNextOne(r, out_type, out_payload, out_len, out_eof, err);
    if (st != FCAP_OK || *out_eof || *out_type != FCAP_REC_TWIN || r->want_twins) return st;
    // Not asked for: the record was hashed and counted; validate it, drop it, read on.
    FcapTwinRec tw;
    st = fcapDecodeTwin(*out_payload, *out_len, &tw, err);
    free(*out_payload);
    *out_payload = NULL;
    *out_len = 0;
    *out_type = 0;
    if (st != FCAP_OK) return st;
  }
}

static int isAllowedAuxName(const char *filename) {
  return filename && (strcmp(filename, "pages.bin") == 0 ||
                      strcmp(filename, "textures.bin") == 0 ||
                      strcmp(filename, "blobs.bin") == 0);
}

FcapStatus fcapReaderReadAux(const FcapReader *r, const char *filename, uint64_t offset,
                             size_t len, const FcapHash *expect_sha256, void *out_buf, FcapErr *err) {
  if (!r || !isAllowedAuxName(filename) || (len > 0 && !out_buf)) {
    return setErr(err, FCAP_E_BAD_ARG, "bad args to fcapReaderReadAux");
  }
  uint64_t end_off = 0;
  if (!addU64(offset, (uint64_t)len, &end_off)) {
    return setErr(err, FCAP_E_SYNTAX, "aux offset+len overflow");
  }

  char path[PATH_MAX];
  if (!joinPath(path, sizeof(path), r->dir, filename)) {
    return setErr(err, FCAP_E_BAD_ARG, "aux path too long");
  }
  struct stat st;
  int fd = openRegularReadOnly(path, &st, err);
  if (fd < 0) return FCAP_E_IO;
  if (st.st_size < 0 || end_off > (uint64_t)st.st_size) {
    setErr(err, FCAP_E_TRUNCATED, "%s out of bounds: need [%llu..%llu), file is %lld bytes",
           filename, (unsigned long long)offset, (unsigned long long)end_off, (long long)st.st_size);
    close(fd);
    return FCAP_E_TRUNCATED;
  }

  if (len > 0) {
    ssize_t got = preadExact(fd, out_buf, len, offset);
    if (got < 0) {
      setErr(err, FCAP_E_IO, "pread %s: %s", path, strerror(errno));
      close(fd);
      return FCAP_E_IO;
    }
    if ((size_t)got != len) {
      setErr(err, FCAP_E_TRUNCATED, "short pread %s (%zd/%zu)", filename, got, len);
      close(fd);
      return FCAP_E_TRUNCATED;
    }
  }
  close(fd);

  if (expect_sha256) {
    FcapHash actual;
    fcapHashBytes(out_buf, len, &actual);
    if (!fcapHashEqual(&actual, expect_sha256)) {
      return setErr(err, FCAP_E_CHECKSUM, "%s slice SHA-256 mismatch at offset %llu",
                    filename, (unsigned long long)offset);
    }
  }
  return FCAP_OK;
}

static FcapStatus hashFile(const char *dir, const char *name, uint64_t *out_size,
                           FcapHash *out_hash, FcapErr *err) {
  char path[PATH_MAX];
  if (!joinPath(path, sizeof(path), dir, name)) {
    return setErr(err, FCAP_E_BAD_ARG, "path too long for %s", name);
  }
  struct stat st;
  int fd = openRegularReadOnly(path, &st, err);
  if (fd < 0) return FCAP_E_IO;
  if (st.st_size < 0) {
    close(fd);
    return setErr(err, FCAP_E_IO, "negative file size for %s", path);
  }
  uint64_t fsz = (uint64_t)st.st_size;

  // mmap + MADV_SEQUENTIAL avoids read() copies on multi-GB aux files.
  if (fsz > 0u && fsz <= (uint64_t)SIZE_MAX) {
    void *mapped = mmap(NULL, (size_t)fsz, PROT_READ, MAP_PRIVATE, fd, 0);
    if (mapped != MAP_FAILED) {
      (void)madvise(mapped, (size_t)fsz, MADV_SEQUENTIAL);
      CC_SHA256_CTX ctx;
      CC_SHA256_Init(&ctx);
      shaUpdateChunked(&ctx, (const uint8_t *)mapped, (size_t)fsz);
      CC_SHA256_Final(out_hash->b, &ctx);
      munmap(mapped, (size_t)fsz);
      close(fd);
      if (out_size) *out_size = fsz;
      return FCAP_OK;
    }
  }

  CC_SHA256_CTX ctx;
  CC_SHA256_Init(&ctx);
  uint8_t buf[32768];
  uint64_t total = 0;
  for (;;) {
    ssize_t r = read(fd, buf, sizeof(buf));
    if (r < 0) {
      if (errno == EINTR) continue;
      setErr(err, FCAP_E_IO, "read %s: %s", path, strerror(errno));
      close(fd);
      return FCAP_E_IO;
    }
    if (r == 0) break;
    shaUpdateChunked(&ctx, buf, (size_t)r);
    total += (uint64_t)r;
  }
  close(fd);
  CC_SHA256_Final(out_hash->b, &ctx);
  if (out_size) *out_size = total;
  return FCAP_OK;
}

typedef struct {
  const char *dir;
  const char *name;
  uint64_t size;
  FcapHash hash;
  FcapStatus st;
  FcapErr err;
} HashFileJob;

static void *hashFileWorker(void *arg) {
  HashFileJob *j = (HashFileJob *)arg;
  j->st = hashFile(j->dir, j->name, &j->size, &j->hash, &j->err);
  return NULL;
}

static FcapStatus hashFourFilesParallel(const char *dir,
                                        uint64_t *sz_fcap, FcapHash *h_fcap,
                                        uint64_t *sz_pages, FcapHash *h_pages,
                                        uint64_t *sz_tex, FcapHash *h_tex,
                                        uint64_t *sz_blobs, FcapHash *h_blobs,
                                        FcapErr *err) {
  HashFileJob jobs[4];
  memset(jobs, 0, sizeof(jobs));
  const char *names[4] = {"fcap.bin", "pages.bin", "textures.bin", "blobs.bin"};
  for (int i = 0; i < 4; i++) {
    jobs[i].dir = dir;
    jobs[i].name = names[i];
  }
  // Workers for fcap.bin, pages.bin, blobs.bin; textures.bin (largest) on this thread.
  pthread_t thrs[4];
  int spawned[4] = {0, 0, 0, 0};
  for (int i = 0; i < 4; i++) {
    if (i == 2) continue;
    if (pthread_create(&thrs[i], NULL, hashFileWorker, &jobs[i]) == 0) {
      spawned[i] = 1;
    } else {
      hashFileWorker(&jobs[i]);
    }
  }
  hashFileWorker(&jobs[2]);
  for (int i = 0; i < 4; i++) {
    if (spawned[i]) pthread_join(thrs[i], NULL);
  }
  // Check errors in canonical order (fcap.bin, pages.bin, textures.bin, blobs.bin).
  for (int i = 0; i < 4; i++) {
    if (jobs[i].st != FCAP_OK) {
      if (err) *err = jobs[i].err;
      return jobs[i].st;
    }
  }
  *sz_fcap = jobs[0].size;  *h_fcap = jobs[0].hash;
  *sz_pages = jobs[1].size; *h_pages = jobs[1].hash;
  *sz_tex = jobs[2].size;   *h_tex = jobs[2].hash;
  *sz_blobs = jobs[3].size; *h_blobs = jobs[3].hash;
  return FCAP_OK;
}

static FcapStatus verifySha256Sums(const char *dir, const FcapHash *h_fcap,
                                   const FcapHash *h_pages, const FcapHash *h_tex,
                                   const FcapHash *h_blobs, FcapErr *err) {
  char path[PATH_MAX];
  if (!joinPath(path, sizeof(path), dir, "SHA256SUMS")) {
    return setErr(err, FCAP_E_BAD_ARG, "path too long for SHA256SUMS");
  }
  struct stat st;
  int fd = openRegularReadOnly(path, &st, err);
  if (fd < 0) return FCAP_E_IO;
  if (st.st_size <= 0 || st.st_size > 65536) {
    setErr(err, FCAP_E_SYNTAX, "SHA256SUMS size %lld out of bounds", (long long)st.st_size);
    close(fd);
    return FCAP_E_SYNTAX;
  }
  size_t sz = (size_t)st.st_size;
  char *buf = (char *)malloc(sz + 1u);
  if (!buf) {
    close(fd);
    return setErr(err, FCAP_E_NOMEM, "oom reading SHA256SUMS");
  }
  ssize_t got = readUpTo(fd, buf, sz);
  close(fd);
  if (got < 0) {
    free(buf);
    return setErr(err, FCAP_E_IO, "read %s: %s", path, strerror(errno));
  }
  if ((size_t)got != sz) {
    free(buf);
    return setErr(err, FCAP_E_TRUNCATED, "short read on SHA256SUMS (%zd/%zu)", got, sz);
  }
  if (memchr(buf, '\0', sz) != NULL) {
    free(buf);
    return setErr(err, FCAP_E_SYNTAX, "embedded NUL byte in SHA256SUMS");
  }
  buf[sz] = '\0';

  unsigned seen_mask = 0;
  size_t pos = 0;
  FcapStatus res = FCAP_OK;
  while (pos < sz) {
    size_t start = pos;
    while (pos < sz && buf[pos] != '\n') pos++;
    size_t n = pos - start;
    if (pos < sz && buf[pos] == '\n') pos++;
    if (n > 0 && buf[start + n - 1] == '\r') n--;
    if (n < 67 || buf[start + 64] != ' ' || buf[start + 65] != ' ') {
      res = setErr(err, FCAP_E_SYNTAX, "malformed line in SHA256SUMS");
      break;
    }
    FcapHash listed;
    if (!fcapHashParseHex(buf + start, 64, &listed)) {
      res = setErr(err, FCAP_E_SYNTAX, "invalid hex digest in SHA256SUMS");
      break;
    }
    size_t flen = n - 66;
    const char *fname = buf + start + 66;
    const FcapHash *expect = NULL;
    unsigned bit = 0;
    if (flen == 8 && memcmp(fname, "fcap.bin", 8) == 0)           { expect = h_fcap;  bit = 1u << 0; }
    else if (flen == 9 && memcmp(fname, "pages.bin", 9) == 0)     { expect = h_pages; bit = 1u << 1; }
    else if (flen == 12 && memcmp(fname, "textures.bin", 12) == 0){ expect = h_tex;   bit = 1u << 2; }
    else if (flen == 9 && memcmp(fname, "blobs.bin", 9) == 0)     { expect = h_blobs; bit = 1u << 3; }
    else {
      res = setErr(err, FCAP_E_SYNTAX, "unexpected file '%.*s' in SHA256SUMS", (int)flen, fname);
      break;
    }
    if (seen_mask & bit) {
      res = setErr(err, FCAP_E_SYNTAX, "duplicate entry '%.*s' in SHA256SUMS", (int)flen, fname);
      break;
    }
    seen_mask |= bit;
    if (!fcapHashEqual(&listed, expect)) {
      res = setErr(err, FCAP_E_CHECKSUM, "SHA256SUMS mismatch for %.*s", (int)flen, fname);
      break;
    }
  }
  free(buf);
  if (res != FCAP_OK) return res;
  if (seen_mask != 0x0fu) {
    return setErr(err, FCAP_E_SYNTAX, "SHA256SUMS incomplete (mask=0x%x)", seen_mask);
  }
  return FCAP_OK;
}

typedef struct {
  uint64_t offset;
  uint64_t bytes;
  FcapHash sha256;
} SliceCheck;

typedef struct {
  SliceCheck *items;
  size_t count;
  size_t cap;
} SliceCheckList;

static int sliceListPush(SliceCheckList *list, uint64_t offset, uint64_t bytes,
                         const FcapHash *sha256) {
  if (list->count == list->cap) {
    size_t ncap = list->cap ? list->cap * 2u : 32u;
    if (ncap < list->cap || ncap > SIZE_MAX / sizeof(SliceCheck)) return 0;
    SliceCheck *ni = (SliceCheck *)realloc(list->items, ncap * sizeof(SliceCheck));
    if (!ni) return 0;
    list->items = ni;
    list->cap = ncap;
  }
  list->items[list->count].offset = offset;
  list->items[list->count].bytes  = bytes;
  list->items[list->count].sha256 = *sha256;
  list->count++;
  return 1;
}

typedef struct {
  const char *filename;
  const char *path;
  int fd;
  const uint8_t *mapped;
  const SliceCheckList *list;
  _Atomic size_t next_idx;
  _Atomic size_t min_fail; // lowest failing slice index seen so far (SIZE_MAX = none)
} SliceVerifyShared;

typedef struct {
  SliceVerifyShared *shared;
  size_t fail_idx;
  FcapStatus fail_st;
  FcapErr fail_err;
} SliceVerifyWorker;

static void recordMinFail(_Atomic size_t *min_fail, size_t idx) {
  size_t cur = atomic_load_explicit(min_fail, memory_order_relaxed);
  while (idx < cur) {
    if (atomic_compare_exchange_weak_explicit(min_fail, &cur, idx,
                                              memory_order_relaxed, memory_order_relaxed)) {
      break;
    }
  }
}

static void *verifyAuxSlicesWorker(void *arg) {
  SliceVerifyWorker *w = (SliceVerifyWorker *)arg;
  SliceVerifyShared *sh = w->shared;
  const size_t total = sh->list->count;
  uint8_t buf[32768];
  for (;;) {
    size_t base = atomic_fetch_add_explicit(&sh->next_idx, 8u, memory_order_relaxed);
    if (base >= total || base >= atomic_load_explicit(&sh->min_fail, memory_order_relaxed)) break;
    size_t end = base + 8u;
    if (end > total) end = total;
    for (size_t i = base; i < end; i++) {
      if (i >= atomic_load_explicit(&sh->min_fail, memory_order_relaxed)) return NULL;
      uint64_t off = sh->list->items[i].offset;
      uint64_t rem = sh->list->items[i].bytes;
      CC_SHA256_CTX ctx;
      CC_SHA256_Init(&ctx);
      if (sh->mapped) {
        if (rem > 0u) shaUpdateChunked(&ctx, sh->mapped + off, (size_t)rem);
      } else {
        uint64_t cur = off;
        while (rem > 0u) {
          size_t chunk = rem > sizeof(buf) ? sizeof(buf) : (size_t)rem;
          ssize_t got = preadExact(sh->fd, buf, chunk, cur);
          if (got < 0) {
            w->fail_idx = i;
            w->fail_st = setErr(&w->fail_err, FCAP_E_IO, "pread %s slice[%zu]: %s",
                                sh->path, i, strerror(errno));
            recordMinFail(&sh->min_fail, i);
            return NULL;
          }
          if ((size_t)got != chunk) {
            w->fail_idx = i;
            w->fail_st = setErr(&w->fail_err, FCAP_E_TRUNCATED, "short pread %s slice[%zu]",
                                sh->filename, i);
            recordMinFail(&sh->min_fail, i);
            return NULL;
          }
          shaUpdateChunked(&ctx, buf, chunk);
          cur += chunk;
          rem -= chunk;
        }
      }
      FcapHash actual;
      CC_SHA256_Final(actual.b, &ctx);
      if (!fcapHashEqual(&actual, &sh->list->items[i].sha256)) {
        w->fail_idx = i;
        w->fail_st = setErr(&w->fail_err, FCAP_E_CHECKSUM,
                            "%s slice[%zu] SHA-256 mismatch at offset %llu",
                            sh->filename, i, (unsigned long long)off);
        recordMinFail(&sh->min_fail, i);
        return NULL;
      }
    }
  }
  return NULL;
}

static FcapStatus verifyAuxSlices(const char *dir, const char *filename, uint64_t file_size,
                                  const SliceCheckList *list, FcapErr *err) {
  if (list->count == 0) return FCAP_OK;
  // Bounds check first, so an out-of-bounds slice always fails at the lowest index.
  uint64_t total_bytes = 0;
  for (size_t i = 0; i < list->count; i++) {
    uint64_t off = list->items[i].offset;
    uint64_t rem = list->items[i].bytes;
    uint64_t end_off = 0;
    if (!addU64(off, rem, &end_off) || end_off > file_size) {
      return setErr(err, FCAP_E_TRUNCATED, "%s slice[%zu] [%llu..%llu) exceeds file size %llu",
                    filename, i, (unsigned long long)off, (unsigned long long)end_off,
                    (unsigned long long)file_size);
    }
    if (UINT64_MAX - total_bytes >= rem) total_bytes += rem;
    else total_bytes = UINT64_MAX;
  }

  char path[PATH_MAX];
  if (!joinPath(path, sizeof(path), dir, filename)) {
    return setErr(err, FCAP_E_BAD_ARG, "path too long for %s", filename);
  }
  struct stat st;
  int fd = openRegularReadOnly(path, &st, err);
  if (fd < 0) return FCAP_E_IO;
  if (st.st_size < 0 || (uint64_t)st.st_size != file_size) {
    close(fd);
    return setErr(err, FCAP_E_TRUNCATED, "%s size changed during verification (%lld != %llu)",
                  filename, (long long)st.st_size, (unsigned long long)file_size);
  }

  void *mapped = MAP_FAILED;
  if (file_size > 0u && file_size <= (uint64_t)SIZE_MAX) {
    mapped = mmap(NULL, (size_t)file_size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (mapped != MAP_FAILED) {
      (void)madvise(mapped, (size_t)file_size, MADV_SEQUENTIAL);
    }
  }

  size_t nthreads = 1u;
  if (list->count >= 16u && total_bytes >= 256u * 1024u) {
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    if (ncpu > 1) {
      nthreads = (size_t)ncpu;
      if (nthreads > 8u) nthreads = 8u;
      if (nthreads > list->count) nthreads = list->count;
    }
  }

  SliceVerifyShared sh;
  memset(&sh, 0, sizeof(sh));
  sh.filename = filename;
  sh.path = path;
  sh.fd = fd;
  sh.mapped = (mapped != MAP_FAILED) ? (const uint8_t *)mapped : NULL;
  sh.list = list;
  atomic_init(&sh.next_idx, 0u);
  atomic_init(&sh.min_fail, SIZE_MAX);

  SliceVerifyWorker workers[8];
  pthread_t thrs[8];
  int spawned[8] = {0};
  for (size_t t = 0; t < nthreads; t++) {
    memset(&workers[t], 0, sizeof(workers[t]));
    workers[t].shared = &sh;
    workers[t].fail_idx = SIZE_MAX;
    workers[t].fail_st = FCAP_OK;
  }
  for (size_t t = 1u; t < nthreads; t++) {
    if (pthread_create(&thrs[t], NULL, verifyAuxSlicesWorker, &workers[t]) == 0) {
      spawned[t] = 1;
    }
  }
  verifyAuxSlicesWorker(&workers[0]);
  for (size_t t = 1u; t < nthreads; t++) {
    if (spawned[t]) pthread_join(thrs[t], NULL);
  }

  FcapStatus res = FCAP_OK;
  size_t best_idx = SIZE_MAX;
  for (size_t t = 0; t < nthreads; t++) {
    if (workers[t].fail_st != FCAP_OK && workers[t].fail_idx < best_idx) {
      best_idx = workers[t].fail_idx;
      res = workers[t].fail_st;
      if (err) *err = workers[t].fail_err;
    }
  }

  if (mapped != MAP_FAILED) munmap(mapped, (size_t)file_size);
  close(fd);
  return res;
}

FcapStatus fcapVerifyDir(const char *dir, FcapHeader *out_hdr, FcapEndRec *out_end, FcapErr *err) {
  FcapReader *r = fcapReaderOpen(dir, err);
  if (!r) return err ? err->status : FCAP_E_IO;

  fcapReaderWantTwins(r, 1);
  const FcapHeader *hdr = fcapReaderHeader(r);
  FcapEndRec end;
  memset(&end, 0, sizeof(end));
  int have_end = 0;
  uint64_t max_pages_end = 0;
  uint64_t max_tex_end = 0;
  uint64_t max_blobs_end = 0;
  SliceCheckList tex_slices = {0};
  SliceCheckList blob_slices = {0};
  FcapStatus st = FCAP_OK;

  for (;;) {
    uint32_t rt = 0;
    uint8_t *payload = NULL;
    size_t plen = 0;
    int eof = 0;
    st = fcapReaderNextRaw(r, &rt, &payload, &plen, &eof, err);
    if (st != FCAP_OK) break;
    if (eof) break;

    switch ((FcapRecType)rt) {
      case FCAP_REC_QUEUE_TYPE: {
        FcapQueueTypeRec rec;
        st = fcapDecodeQueueType(payload, plen, &rec, err);
        if (st == FCAP_OK && rec.queue >= hdr->queues) {
          st = setErr(err, FCAP_E_SYNTAX, "queue_type queue=%u >= %u", rec.queue, hdr->queues);
        }
        break;
      }
      case FCAP_REC_PAGE_RUN: {
        FcapPageRunRec rec;
        st = fcapDecodePageRun(payload, plen, &rec, err);
        if (st == FCAP_OK) {
          for (uint32_t i = 0; i < rec.count; i++) {
            if (!rec.entries[i].is_zero) {
              uint64_t eoff = 0;
              if (!addU64(rec.entries[i].data_offset, MEM_PAGE, &eoff)) {
                st = setErr(err, FCAP_E_SYNTAX, "page data_offset overflow");
                break;
              }
              if (eoff > max_pages_end) max_pages_end = eoff;
            }
          }
          free(rec.entries);
        }
        break;
      }
      case FCAP_REC_TEXTURE: {
        FcapTextureRec rec;
        st = fcapDecodeTexture(payload, plen, &rec, err);
        break;
      }
      case FCAP_REC_TEX_SUB: {
        FcapTexSubRec rec;
        st = fcapDecodeTexSub(payload, plen, &rec, err);
        if (st == FCAP_OK) {
          uint64_t eoff = 0;
          if (!addU64(rec.data_offset, rec.data_bytes, &eoff)) {
            st = setErr(err, FCAP_E_SYNTAX, "tex_sub offset+bytes overflow");
          } else {
            if (eoff > max_tex_end) max_tex_end = eoff;
            if (!sliceListPush(&tex_slices, rec.data_offset, rec.data_bytes, &rec.sha256)) {
              st = setErr(err, FCAP_E_NOMEM, "oom tracking texture slice checks");
            }
          }
        }
        break;
      }
      case FCAP_REC_TEX_VIEW: {
        FcapTexViewRec rec;
        st = fcapDecodeTexView(payload, plen, &rec, err);
        break;
      }
      case FCAP_REC_PIPELINE: {
        FcapPipelineRec rec;
        st = fcapDecodePipeline(payload, plen, &rec, err);
        if (st == FCAP_OK) {
          for (int s = 0; s < 3; s++) {
            uint64_t eoff = 0;
            if (!addU64(rec.stage[s].lib_offset, rec.stage[s].lib_bytes, &eoff)) {
              st = setErr(err, FCAP_E_SYNTAX, "pipeline lib offset+bytes overflow");
              break;
            }
            if (eoff > max_blobs_end) max_blobs_end = eoff;
            if (rec.stage[s].lib_bytes > 0) {
              if (!sliceListPush(&blob_slices, rec.stage[s].lib_offset, rec.stage[s].lib_bytes,
                                 &rec.stage[s].lib_sha256)) {
                st = setErr(err, FCAP_E_NOMEM, "oom tracking pipeline lib checks");
                break;
              }
            } else if (rec.stage[s].lib_offset != 0 || !fcapHashIsZero(&rec.stage[s].lib_sha256)) {
              st = setErr(err, FCAP_E_SYNTAX, "pipeline stage %d empty lib has nonzero offset/hash", s);
              break;
            }
            if (!addU64(rec.stage[s].rdna_offset, rec.stage[s].rdna_bytes, &eoff)) {
              st = setErr(err, FCAP_E_SYNTAX, "pipeline rdna offset+bytes overflow");
              break;
            }
            if (eoff > max_blobs_end) max_blobs_end = eoff;
            if (rec.stage[s].rdna_bytes > 0) {
              if (!sliceListPush(&blob_slices, rec.stage[s].rdna_offset, rec.stage[s].rdna_bytes,
                                 &rec.stage[s].rdna_sha256)) {
                st = setErr(err, FCAP_E_NOMEM, "oom tracking pipeline rdna checks");
                break;
              }
            } else if (rec.stage[s].rdna_offset != 0 || !fcapHashIsZero(&rec.stage[s].rdna_sha256)) {
              st = setErr(err, FCAP_E_SYNTAX, "pipeline stage %d empty rdna has nonzero offset/hash", s);
              break;
            }
          }
        }
        break;
      }
      case FCAP_REC_VIEW_ROW: {
        FcapViewRowRec rec;
        st = fcapDecodeViewRow(payload, plen, &rec, err);
        if (st == FCAP_OK && rec.row >= hdr->view_rows) {
          st = setErr(err, FCAP_E_SYNTAX, "view row=%u >= %u", rec.row, hdr->view_rows);
        }
        break;
      }
      case FCAP_REC_SAMPLER_ROW: {
        FcapSamplerRowRec rec;
        st = fcapDecodeSamplerRow(payload, plen, &rec, err);
        if (st == FCAP_OK && rec.row >= hdr->sampler_rows) {
          st = setErr(err, FCAP_E_SYNTAX, "sampler row=%u >= %u", rec.row, hdr->sampler_rows);
        }
        break;
      }
      case FCAP_REC_ITEM: {
        FcapItemRec rec;
        st = fcapDecodeItem(payload, plen, &rec, err);
        if (st == FCAP_OK) {
          if (!isValidItemQueue(hdr->queues, rec.kind, rec.id.queue)) {
            st = setErr(err, FCAP_E_SYNTAX, "item queue=%u invalid for kind=%u (queues=%u)",
                        rec.id.queue, (uint32_t)rec.kind, hdr->queues);
          }
          fcapItemFree(&rec);
        }
        break;
      }
      case FCAP_REC_ANCHOR: {
        FcapAnchorRec rec;
        st = fcapDecodeAnchor(payload, plen, &rec, err);
        break;
      }
      case FCAP_REC_UNCHECKED: {
        FcapUncheckedRec rec;
        st = fcapDecodeUnchecked(payload, plen, &rec, err);
        break;
      }
      case FCAP_REC_TWIN: {
        FcapTwinRec rec;
        st = fcapDecodeTwin(payload, plen, &rec, err);
        break;
      }
      case FCAP_REC_END:
        st = fcapDecodeEnd(payload, plen, &end, err);
        if (st == FCAP_OK) have_end = 1;
        break;
      default:
        st = setErr(err, FCAP_E_UNSUPPORTED_RECORD, "unhandled record type %u", rt);
        break;
    }

    free(payload);
    if (st != FCAP_OK) break;
  }

  FcapHeader hdr_copy = *hdr;
  fcapReaderClose(r);

  if (st != FCAP_OK) goto out;
  if (!have_end) {
    st = setErr(err, FCAP_E_TRUNCATED, "missing FCAP_REC_END");
    goto out;
  }

  uint64_t sz_fcap = 0, sz_pages = 0, sz_tex = 0, sz_blobs = 0;
  FcapHash h_fcap, h_pages, h_tex, h_blobs;
  if ((st = hashFourFilesParallel(dir, &sz_fcap, &h_fcap, &sz_pages, &h_pages,
                                  &sz_tex, &h_tex, &sz_blobs, &h_blobs, err)) != FCAP_OK) {
    goto out;
  }

  if (sz_pages != end.pages_bytes) {
    st = setErr(err, FCAP_E_TRUNCATED, "pages.bin size mismatch: actual=%llu expected=%llu",
                (unsigned long long)sz_pages, (unsigned long long)end.pages_bytes);
    goto out;
  }
  if (!fcapHashEqual(&h_pages, &end.pages_sha256)) {
    st = setErr(err, FCAP_E_CHECKSUM, "pages.bin SHA-256 mismatch");
    goto out;
  }
  if (sz_tex != end.textures_bytes) {
    st = setErr(err, FCAP_E_TRUNCATED, "textures.bin size mismatch: actual=%llu expected=%llu",
                (unsigned long long)sz_tex, (unsigned long long)end.textures_bytes);
    goto out;
  }
  if (!fcapHashEqual(&h_tex, &end.textures_sha256)) {
    st = setErr(err, FCAP_E_CHECKSUM, "textures.bin SHA-256 mismatch");
    goto out;
  }
  if (sz_blobs != end.blobs_bytes) {
    st = setErr(err, FCAP_E_TRUNCATED, "blobs.bin size mismatch: actual=%llu expected=%llu",
                (unsigned long long)sz_blobs, (unsigned long long)end.blobs_bytes);
    goto out;
  }
  if (!fcapHashEqual(&h_blobs, &end.blobs_sha256)) {
    st = setErr(err, FCAP_E_CHECKSUM, "blobs.bin SHA-256 mismatch");
    goto out;
  }

  if (max_pages_end > sz_pages) {
    st = setErr(err, FCAP_E_TRUNCATED, "page_run references past end of pages.bin (%llu > %llu)",
                (unsigned long long)max_pages_end, (unsigned long long)sz_pages);
    goto out;
  }
  if (max_tex_end > sz_tex) {
    st = setErr(err, FCAP_E_TRUNCATED, "tex_sub references past end of textures.bin (%llu > %llu)",
                (unsigned long long)max_tex_end, (unsigned long long)sz_tex);
    goto out;
  }
  if (max_blobs_end > sz_blobs) {
    st = setErr(err, FCAP_E_TRUNCATED, "pipeline blob references past end of blobs.bin (%llu > %llu)",
                (unsigned long long)max_blobs_end, (unsigned long long)sz_blobs);
    goto out;
  }

  if ((st = verifyAuxSlices(dir, "textures.bin", sz_tex, &tex_slices, err)) != FCAP_OK) goto out;
  if ((st = verifyAuxSlices(dir, "blobs.bin", sz_blobs, &blob_slices, err)) != FCAP_OK) goto out;

  if ((st = verifySha256Sums(dir, &h_fcap, &h_pages, &h_tex, &h_blobs, err)) != FCAP_OK) goto out;

  if (out_hdr) *out_hdr = hdr_copy;
  if (out_end) *out_end = end;
  st = FCAP_OK;

out:
  free(tex_slices.items);
  free(blob_slices.items);
  return st;
}

// Can an MSAA texture's contents from before the frame be seen? Conservative.

static uint32_t msaaMipDim(uint32_t base, uint32_t lv) {
  if (!base) return 0u;
  if (lv >= 32u) return 1u;
  uint32_t d = base >> lv;
  return d ? d : 1u;
}

static int msaaSlicesMask(uint32_t eff_slice, uint32_t layers, uint32_t total_slices,
                          uint64_t *out_mask) {
  if (!out_mask || total_slices == 0u || total_slices > 64u || layers == 0u) return 0;
  if (eff_slice >= total_slices || layers > total_slices - eff_slice) return 0;
  uint64_t span = (layers == 64u) ? UINT64_MAX : ((1ull << layers) - 1ull);
  *out_mask = span << eff_slice;
  return 1;
}

// The slices of the root texture a pass draws to through target tk (a view that begins at base_lv, base_sl). 0: not one level, not one
// depth, or outside of what the mask can hold.
static int msaaTargetSlices(const FcapMsaaTexInfo *ri, const ExecTarget *tk, uint32_t base_lv, uint32_t base_sl,
                            uint32_t pass_layers, uint64_t *mask) {
  const uint32_t slices = ri->slices ? ri->slices : 1u;
  if (ri->levels > 1u || ri->depth > 1u || base_lv != 0u || tk->level != 0u) return 0;
  if (base_sl >= slices || tk->slice >= slices - base_sl) return 0;
  return msaaSlicesMask(base_sl + tk->slice, pass_layers, slices, mask);
}

static int msaaClearDepthWordValid(uint32_t w) {
  if ((w & 0x7f800000u) == 0x7f800000u) return 0; // NaN or Inf
  float dv = 0.0f;
  memcpy(&dv, &w, 4u);
  return (dv >= 0.0f && dv <= 1.0f);
}

// A subset of exec_metal.m clear_color_from_words().
static int msaaClearColorSupported(uint32_t fmt, const uint32_t w[4]) {
  int zero = ((w[0] | w[1] | w[2] | w[3]) == 0u);
  switch (fmt) {
    case 10u: case 30u: case 70u: case 80u:   // R8/RG8/RGBA8/BGRA8Unorm
    case 20u: case 60u: case 110u:            // R16/RG16/RGBA16Unorm
    case 25u: case 65u: case 115u:            // R16/RG16/RGBA16Float
    case 90u:                                 // RGB10A2Unorm
    case 13u: case 33u: case 73u:             // R8/RG8/RGBA8Uint
    case 23u: case 63u: case 113u:            // R16/RG16/RGBA16Uint
    case 53u: case 103u: case 123u:           // R32/RG32/RGBA32Uint
      return 1;
    case 55u: // R32Float
      if (((w[0] & 0x7f800000u) == 0x7f800000u || (w[0] & 0x7f800000u) == 0u) &&
          (w[0] & 0x007fffffu)) return 0;
      return 1;
    case 105u: // RG32Float
      for (int ci = 0; ci < 2; ci++) {
        if (((w[ci] & 0x7f800000u) == 0x7f800000u || (w[ci] & 0x7f800000u) == 0u) &&
            (w[ci] & 0x007fffffu)) return 0;
      }
      return 1;
    case 125u: // RGBA32Float
      for (int ci = 0; ci < 4; ci++) {
        if (((w[ci] & 0x7f800000u) == 0x7f800000u || (w[ci] & 0x7f800000u) == 0u) &&
            (w[ci] & 0x007fffffu)) return 0;
      }
      return 1;
    case 71u: case 81u: case 92u: case 93u:   // sRGB / RG11B10F / RGB9E5F
    case 12u: case 32u: case 72u:             // R8/RG8/RGBA8Snorm
    case 22u: case 62u: case 112u:            // R16/RG16/RGBA16Snorm
    case 14u: case 34u: case 74u:             // R8/RG8/RGBA8Sint
    case 24u: case 64u: case 114u:            // R16/RG16/RGBA16Sint
    case 54u: case 104u: case 124u:           // R32/RG32/RGBA32Sint
      return zero;
    default:
      return 0;
  }
}

static int msaaResolve(FcapMsaaTracker *t, uint32_t h, uint32_t *out_root,
                       FcapMsaaTexInfo *out_root_info, FcapMsaaTexInfo *out_h_info,
                       uint32_t *out_base_lv, uint32_t *out_base_sl) {
  if (!t || !t->slots || !t->lookup || h == 0u || h > t->max_handle) return 0;
  FcapMsaaTexInfo hi;
  memset(&hi, 0, sizeof(hi));
  if (!t->lookup(t->lookup_ctx, h, &hi)) return 0;
  if (hi.is_view) {
    if (!hi.parent || hi.parent == h || hi.parent > t->max_handle) return 0;
    FcapMsaaTexInfo pi;
    memset(&pi, 0, sizeof(pi));
    if (!t->lookup(t->lookup_ctx, hi.parent, &pi) || pi.is_view) {
      t->slots[hi.parent].needs_init = 1u;
      return 0;
    }
    *out_root = hi.parent;
    *out_root_info = pi;
    if (out_h_info) *out_h_info = hi;
    if (out_base_lv) *out_base_lv = hi.base_level;
    if (out_base_sl) *out_base_sl = hi.base_slice;
    return 1;
  }
  *out_root = h;
  *out_root_info = hi;
  if (out_h_info) *out_h_info = hi;
  if (out_base_lv) *out_base_lv = 0u;
  if (out_base_sl) *out_base_sl = 0u;
  return 1;
}

static void msaaTouchQueue(FcapMsaaSlot *s, uint32_t queue) {
  s->seen = 1u;
  if (s->owner_queue == UINT32_MAX) {
    s->owner_queue = queue;
  } else if (s->owner_queue != queue) {
    s->needs_init = 1u;
  }
}

static void msaaCheckReadAll(FcapMsaaTracker *t, uint32_t queue, uint32_t h) {
  if (!h) return;
  uint32_t root = 0u;
  FcapMsaaTexInfo ri;
  if (!msaaResolve(t, h, &root, &ri, NULL, NULL, NULL)) return;
  if (ri.samples <= 1u) return;
  FcapMsaaSlot *s = &t->slots[root];
  msaaTouchQueue(s, queue);
  if (s->needs_init) return;
  uint32_t rlevels = ri.levels ? ri.levels : 1u;
  uint32_t rdepth  = ri.depth ? ri.depth : 1u;
  uint32_t rslices = ri.slices ? ri.slices : 1u;
  if (rlevels != 1u || rdepth != 1u || rslices > 64u) {
    s->needs_init = 1u;
    return;
  }
  uint64_t full = (rslices == 64u) ? UINT64_MAX : ((1ull << rslices) - 1ull);
  if ((s->cleared_slices[0] & full) != full) s->needs_init = 1u;
  if (ri.format == 260u && (s->cleared_slices[1] & full) != full) s->needs_init = 1u;
}

static void msaaCheckCopyRead(FcapMsaaTracker *t, uint32_t queue, uint32_t h,
                              uint32_t rel_lv, uint32_t rel_sl, uint32_t plane) {
  if (!h) return;
  uint32_t root = 0u, base_lv = 0u, base_sl = 0u;
  FcapMsaaTexInfo ri;
  if (!msaaResolve(t, h, &root, &ri, NULL, &base_lv, &base_sl)) return;
  if (ri.samples <= 1u) return;
  FcapMsaaSlot *s = &t->slots[root];
  msaaTouchQueue(s, queue);
  if (s->needs_init) return;
  uint32_t rlevels = ri.levels ? ri.levels : 1u;
  uint32_t rdepth  = ri.depth ? ri.depth : 1u;
  uint32_t rslices = ri.slices ? ri.slices : 1u;
  if (rlevels != 1u || rdepth != 1u || rslices > 64u ||
      base_lv != 0u || rel_lv != 0u || base_sl >= rslices || rel_sl >= rslices - base_sl) {
    s->needs_init = 1u;
    return;
  }
  uint64_t sbit = 1ull << (base_sl + rel_sl);
  if (ri.format == 260u) {
    if (plane == 1u) {
      if (!(s->cleared_slices[0] & sbit)) s->needs_init = 1u;
    } else if (plane == 2u) {
      if (!(s->cleared_slices[1] & sbit)) s->needs_init = 1u;
    } else {
      if (!(s->cleared_slices[0] & sbit) || !(s->cleared_slices[1] & sbit)) s->needs_init = 1u;
    }
  } else {
    if (!(s->cleared_slices[0] & sbit)) s->needs_init = 1u;
  }
}

int fcapMsaaTrackerInit(FcapMsaaTracker *t, uint32_t max_handle,
                        FcapMsaaLookupFn lookup, void *ctx) {
  if (!t || !lookup) return 0;
  memset(t, 0, sizeof(*t));
  size_t count = (size_t)max_handle + 1u;
  if (count == 0u || count > SIZE_MAX / sizeof(FcapMsaaSlot)) return 0;
  t->slots = (FcapMsaaSlot *)calloc(count, sizeof(FcapMsaaSlot));
  if (!t->slots) return 0;
  for (size_t i = 0; i < count; i++) t->slots[i].owner_queue = UINT32_MAX;
  t->max_handle = max_handle;
  t->lookup = lookup;
  t->lookup_ctx = ctx;
  return 1;
}

void fcapMsaaTrackerFree(FcapMsaaTracker *t) {
  if (!t) return;
  free(t->slots);
  memset(t, 0, sizeof(*t));
}

void fcapMsaaNoteViewRow(FcapMsaaTracker *t, uint32_t read_handle, uint32_t write_handle) {
  uint32_t hs[2] = {read_handle, write_handle};
  for (int i = 0; i < 2; i++) {
    if (!hs[i]) continue;
    uint32_t root = 0u;
    FcapMsaaTexInfo ri;
    if (!msaaResolve(t, hs[i], &root, &ri, NULL, NULL, NULL)) continue;
    if (ri.samples <= 1u) continue;
    t->slots[root].seen = 1u;
    t->slots[root].needs_init = 1u;
  }
}

void fcapMsaaNoteConvert(FcapMsaaTracker *t, uint32_t texture_handle) {
  if (!texture_handle) return;
  uint32_t root = 0u;
  FcapMsaaTexInfo ri;
  if (!msaaResolve(t, texture_handle, &root, &ri, NULL, NULL, NULL)) return;
  if (ri.samples <= 1u) return;
  t->slots[root].seen = 1u;
  t->slots[root].needs_init = 1u;
}

void fcapMsaaNotePresent(FcapMsaaTracker *t, uint32_t queue, uint32_t texture_handle) {
  msaaCheckReadAll(t, queue, texture_handle);
}

void fcapMsaaNoteStream(FcapMsaaTracker *t, uint32_t queue, const ExecStream *s) {
  if (!t || !t->slots || !s) return;
  for (uint32_t op_i = 0; op_i < s->nops; op_i++) {
    ExecOp op = s->ops[op_i];
    if (op.op == EXEC_OP_PASS && op.at < s->npasses) {
      const ExecPass *p = &s->passes[op.at];
      // Pass dimensions as exec_metal.m computes them.
      uint32_t pass_w = p->width, pass_h = p->height, tw = UINT32_MAX, th = UINT32_MAX;
      int any_att = 0, bad_att = 0;
      for (int sl = 0; sl <= 9; sl++) {
        const ExecTarget *tk = (sl < 8) ? &p->color[sl] : (sl == 8 ? &p->depth : &p->stencil);
        if (!tk->texture) continue;
        any_att = 1;
        uint32_t r = 0u, blv = 0u;
        FcapMsaaTexInfo ri;
        if (!msaaResolve(t, tk->texture, &r, &ri, NULL, &blv, NULL)) {
          bad_att = 1;
          continue;
        }
        uint32_t lv = (tk->level <= UINT32_MAX - blv) ? (blv + tk->level) : 32u;
        uint32_t mw = msaaMipDim(ri.width, lv);
        uint32_t mh = msaaMipDim(ri.height, lv);
        if (mw < tw) tw = mw;
        if (mh < th) th = mh;
      }
      if (any_att) {
        if (bad_att) { tw = 0u; th = 0u; }
        if (!pass_w) pass_w = tw;
        if (!pass_h) pass_h = th;
      }
      uint32_t pass_layers = p->layers ? p->layers : 1u;

      // Phase A: check all reads/loads/unknowns against PRE-pass cleared_slices so two
      // attachments in the same pass targeting the same root cannot mask each other's load.
      for (int sl = 0; sl <= 9; sl++) {
        const ExecTarget *tk = (sl < 8) ? &p->color[sl] : (sl == 8 ? &p->depth : &p->stencil);
        if (!tk->texture) continue;
        uint32_t root = 0u, base_lv = 0u, base_sl = 0u;
        FcapMsaaTexInfo ri;
        if (!msaaResolve(t, tk->texture, &root, &ri, NULL, &base_lv, &base_sl)) continue;
        if (ri.samples <= 1u) continue;
        FcapMsaaSlot *slot = &t->slots[root];
        msaaTouchQueue(slot, queue);
        if (slot->needs_init) continue;

        uint32_t aspect = 0u;
        if (ri.format == 255u) { slot->needs_init = 1u; continue; }
        if (sl < 8) {
          if (ri.format == 260u) { slot->needs_init = 1u; continue; }
          aspect = 0u;
        } else if (sl == 8) {
          aspect = 0u;
        } else {
          aspect = (ri.format == 260u) ? 1u : 0u;
        }

        uint64_t smask = 0u;
        if (!msaaTargetSlices(&ri, tk, base_lv, base_sl, pass_layers, &smask)) {
          slot->needs_init = 1u;
          continue;
        }
        if (tk->read_only != 0u || tk->load == EXEC_LOAD) {
          if ((slot->cleared_slices[aspect] & smask) != smask) slot->needs_init = 1u;
        } else if (tk->load != EXEC_CLEAR && tk->load != EXEC_DISCARD) {
          slot->needs_init = 1u;
        }
      }

      // Phase B1: record full-dimension stored EXEC_CLEAR writes into cleared_slices.
      // Only EXEC_CLEAR with discard_after == 0 guarantees every pixel is overwritten and stored
      // back to RAM (EXEC_DISCARD / discard_after != 0 may leave pre-frame RAM untouched if a
      // later pass executes EXEC_LOAD, while standalone EXEC_DISCARD without later load stays 0).
      for (int sl = 0; sl <= 9; sl++) {
        const ExecTarget *tk = (sl < 8) ? &p->color[sl] : (sl == 8 ? &p->depth : &p->stencil);
        if (!tk->texture || tk->read_only != 0u || tk->discard_after != 0u) continue;
        if (tk->load != EXEC_CLEAR) continue;
        uint32_t root = 0u, base_lv = 0u, base_sl = 0u;
        FcapMsaaTexInfo ri;
        if (!msaaResolve(t, tk->texture, &root, &ri, NULL, &base_lv, &base_sl)) continue;
        if (ri.samples <= 1u) continue;
        FcapMsaaSlot *slot = &t->slots[root];
        if (slot->needs_init) continue;
        if (ri.width == 0u || ri.height == 0u || pass_w != ri.width || pass_h != ri.height) continue;
        uint64_t smask = 0u;
        if (!msaaTargetSlices(&ri, tk, base_lv, base_sl, pass_layers, &smask)) continue;
        uint32_t aspect = (sl == 9 && ri.format == 260u) ? 1u : 0u;
        slot->cleared_slices[aspect] |= smask;
      }

      // Phase B2: discard_after != 0 on any non-read-only attachment prevents RAM store (and in exec_metal.m passes_join_metal, merging
      // P1(CLEAR) + P2(LOAD, discard_after=1) sets MTLStoreActionDontCare on the whole encoder), so invalidate cleared_slices for those
      // slices/aspects so any subsequent EXEC_LOAD sets needs_init = 1.
      for (int sl = 0; sl <= 9; sl++) {
        const ExecTarget *tk = (sl < 8) ? &p->color[sl] : (sl == 8 ? &p->depth : &p->stencil);
        if (!tk->texture || tk->read_only != 0u || tk->discard_after == 0u) continue;
        uint32_t root = 0u, base_lv = 0u, base_sl = 0u;
        FcapMsaaTexInfo ri;
        if (!msaaResolve(t, tk->texture, &root, &ri, NULL, &base_lv, &base_sl)) continue;
        if (ri.samples <= 1u) continue;
        FcapMsaaSlot *slot = &t->slots[root];
        if (slot->needs_init) continue;
        uint64_t smask = 0u;
        if (!msaaTargetSlices(&ri, tk, base_lv, base_sl, pass_layers, &smask)) {
          slot->needs_init = 1u;
          continue;
        }
        uint32_t aspect = (sl == 9 && ri.format == 260u) ? 1u : 0u;
        slot->cleared_slices[aspect] &= ~smask;
      }
    } else if (op.op == EXEC_OP_COPY && op.at < s->ncopies) {
      const ExecCopy *cp = &s->copies[op.at];
      if (cp->from_texture) {
        msaaCheckCopyRead(t, queue, cp->from_texture, cp->from_level, cp->from_slice, cp->plane);
      }
      if (cp->kind == EXEC_COPY_SCALE) {
        msaaCheckReadAll(t, queue, (uint32_t)(cp->from_va & 0xffffffffu));
        msaaCheckReadAll(t, queue, (uint32_t)(cp->from_va >> 32));
        msaaCheckReadAll(t, queue, (uint32_t)(cp->to_va & 0xffffffffu));
      }
      if (cp->to_texture) {
        // Conservative: partial/blit write into uncleared MSAA preserves pre-frame pixels.
        msaaCheckReadAll(t, queue, cp->to_texture);
      }
    } else if (op.op == EXEC_OP_CLEAR && op.at < s->nclears) {
      const ExecClear *cl = &s->clears[op.at];
      if (!cl->texture) continue;
      uint32_t root = 0u, base_lv = 0u, base_sl = 0u;
      FcapMsaaTexInfo ri, hi;
      if (!msaaResolve(t, cl->texture, &root, &ri, &hi, &base_lv, &base_sl)) continue;
      if (ri.samples <= 1u) continue;
      FcapMsaaSlot *slot = &t->slots[root];
      msaaTouchQueue(slot, queue);
      if (slot->needs_init) continue;
      uint32_t rlevels = ri.levels ? ri.levels : 1u;
      uint32_t rdepth  = ri.depth ? ri.depth : 1u;
      uint32_t rslices = ri.slices ? ri.slices : 1u;
      if (cl->rects != 0u || !(ri.usage & 4u) || ri.type == 0u || hi.format != ri.format ||
          rlevels != 1u || rdepth != 1u || rslices > 64u ||
          base_lv != 0u || cl->level != 0u || base_sl >= rslices || cl->slice >= rslices - base_sl) {
        slot->needs_init = 1u;
        continue;
      }
      uint64_t sbit = 1ull << (base_sl + cl->slice);
      if (ri.format == 260u) {
        if (cl->plane == 0u) {
          if (msaaClearDepthWordValid(cl->words[0])) {
            slot->cleared_slices[0] |= sbit;
            slot->cleared_slices[1] |= sbit;
          } else {
            slot->needs_init = 1u;
          }
        } else if (cl->plane == 1u) {
          // exec_metal.m emit_pending_clear loads stencil when clearing depth only (plane==1).
          if (!(slot->cleared_slices[1] & sbit) || !msaaClearDepthWordValid(cl->words[0])) {
            slot->needs_init = 1u;
          } else {
            slot->cleared_slices[0] |= sbit;
          }
        } else if (cl->plane == 2u) {
          // exec_metal.m emit_pending_clear loads depth when clearing stencil only (plane==2).
          if (!(slot->cleared_slices[0] & sbit)) {
            slot->needs_init = 1u;
          } else {
            slot->cleared_slices[1] |= sbit;
          }
        } else {
          slot->needs_init = 1u;
        }
      } else if (ri.format == 252u) {
        if (msaaClearDepthWordValid(cl->words[0])) slot->cleared_slices[0] |= sbit;
        else slot->needs_init = 1u;
      } else if (ri.format == 250u) {
        slot->cleared_slices[0] |= sbit;
      } else {
        if (msaaClearColorSupported(ri.format, cl->words)) slot->cleared_slices[0] |= sbit;
        else slot->needs_init = 1u;
      }
    }
  }
}

int fcapMsaaNeedsInit(const FcapMsaaTracker *t, uint32_t root_handle) {
  if (!t || !t->slots || root_handle == 0u || root_handle > t->max_handle) return 1;
  return t->slots[root_handle].needs_init ? 1 : 0;
}

typedef struct {
  const FcapTextureRec **tex_by_h;
  const FcapTexViewRec **view_by_h;
  uint32_t max_h;
} CapMsaaLookupCtx;

static int capMsaaLookup(void *ctx, uint32_t handle, FcapMsaaTexInfo *out) {
  const CapMsaaLookupCtx *c = (const CapMsaaLookupCtx *)ctx;
  if (!c || handle == 0u || handle > c->max_h) return 0;
  // As replay.m setupObjects(): views installed after base textures override r->hmap[h].
  const FcapTexViewRec *v = c->view_by_h[handle];
  if (v) {
    out->parent     = v->parent;
    out->format     = v->format;
    out->type       = v->type;
    out->width      = 0u;
    out->height     = 0u;
    out->depth      = 1u;
    out->levels     = v->levels;
    out->slices     = v->slices;
    out->samples    = 1u;
    out->usage      = 0u;
    out->base_level = v->level;
    out->base_slice = v->slice;
    out->is_view    = 1u;
    return 1;
  }
  const FcapTextureRec *t = c->tex_by_h[handle];
  if (t) {
    out->parent     = 0u;
    out->format     = t->format;
    out->type       = t->type;
    out->width      = t->width;
    out->height     = t->height;
    out->depth      = t->depth;
    out->levels     = t->levels;
    out->slices     = t->slices;
    out->samples    = t->samples;
    out->usage      = t->usage;
    out->base_level = 0u;
    out->base_slice = 0u;
    out->is_view    = 0u;
    return 1;
  }
  return 0;
}

static int parseTexResHandleStrict(const char *res_id, uint32_t *out_h) {
  if (!res_id || !out_h || strncmp(res_id, "tex:", 4) != 0) return 0;
  const char *p = res_id + 4;
  if (*p < '0' || *p > '9') return 0;
  uint64_t v = 0u;
  while (*p) {
    if (*p < '0' || *p > '9') return 0;
    uint64_t d = (uint64_t)(*p - '0');
    if (v > ((uint64_t)UINT32_MAX - d) / 10u) return 0;
    v = v * 10u + d;
    p++;
  }
  if (v == 0u) return 0;
  *out_h = (uint32_t)v;
  return 1;
}

int fcapValidateCaptureUncheckedMsaa(const FcapUncheckedRec *u,
                                     const FcapTextureRec *texs, uint32_t ntexs,
                                     const FcapTexViewRec *views, uint32_t nviews) {
  if (!u) return 0;
  if (strcmp(u->reason, "msaa_initial_contents_unsupported") != 0) return 0;
  if (strcmp(u->resource_kind, "tex") != 0) return 0;
  if (strcmp(u->sub_id, "init") != 0) return 0;
  if (u->op_id.queue != 0u || u->op_id.submission != 0u ||
      u->op_id.list_ord != 0u || u->op_id.op_ord != 0u) return 0;
  uint32_t th = 0u;
  if (!parseTexResHandleStrict(u->resource_id, &th)) return 0;
  const FcapTextureRec *found = NULL;
  for (uint32_t i = 0; i < ntexs; i++) {
    if (texs[i].handle == th) found = &texs[i];
  }
  if (!found || found->samples <= 1u || (found->flags & FCAP_TEX_FLAG_LAZY)) return 0;
  // Reject if a view overrides handle th (replay.m overwrites r->hmap[th]).
  for (uint32_t i = 0; i < nviews; i++) {
    if (views[i].handle == th) return 0;
  }
  return 1;
}

typedef struct {
  uint32_t handle;
  uint32_t extra; // samples for base texture; parent for view
} HandleKey;

static int cmpHandleKey(const void *a, const void *b) {
  uint32_t ha = ((const HandleKey *)a)->handle;
  uint32_t hb = ((const HandleKey *)b)->handle;
  return (ha < hb) ? -1 : (ha > hb ? 1 : 0);
}

static const HandleKey *findHandleKey(const HandleKey *arr, uint32_t n, uint32_t h) {
  if (!arr || n == 0u) return NULL;
  HandleKey k = {.handle = h, .extra = 0u};
  return (const HandleKey *)bsearch(&k, arr, n, sizeof(HandleKey), cmpHandleKey);
}

// Validates texture and view tables in O(n log n) without an array of max_h entries, so 1x-only captures with sparse handles > 16777216u
// pass.
static int validateCapTexViewTables(const FcapTextureRec *texs, uint32_t ntexs,
                                    const FcapTexViewRec *views, uint32_t nviews,
                                    char why[320]) {
  HandleKey *tk = ntexs ? (HandleKey *)malloc((size_t)ntexs * sizeof(HandleKey)) : NULL;
  HandleKey *vk = nviews ? (HandleKey *)malloc((size_t)nviews * sizeof(HandleKey)) : NULL;
  if ((ntexs && !tk) || (nviews && !vk)) {
    free(tk); free(vk);
    if (why) snprintf(why, 320, "repeat restore: oom validating texture/view tables");
    return 0;
  }
  for (uint32_t i = 0; i < ntexs; i++) {
    if (texs[i].handle == 0u) {
      free(tk); free(vk);
      if (why) snprintf(why, 320, "repeat restore: invalid texture handle 0");
      return 0;
    }
    tk[i].handle = texs[i].handle;
    tk[i].extra  = texs[i].samples;
  }
  for (uint32_t i = 0; i < nviews; i++) {
    if (views[i].handle == 0u || views[i].parent == 0u) {
      free(tk); free(vk);
      if (why) snprintf(why, 320, "repeat restore: invalid view handle %u parent %u",
                        views[i].handle, views[i].parent);
      return 0;
    }
    vk[i].handle = views[i].handle;
    vk[i].extra  = views[i].parent;
  }
  if (ntexs > 1u) qsort(tk, ntexs, sizeof(HandleKey), cmpHandleKey);
  if (nviews > 1u) qsort(vk, nviews, sizeof(HandleKey), cmpHandleKey);
  for (uint32_t i = 1; i < ntexs; i++) {
    if (tk[i].handle == tk[i - 1u].handle) {
      uint32_t dup = tk[i].handle;
      free(tk); free(vk);
      if (why) snprintf(why, 320, "repeat restore: duplicate base texture handle %u", dup);
      return 0;
    }
  }
  for (uint32_t i = 1; i < nviews; i++) {
    if (vk[i].handle == vk[i - 1u].handle) {
      uint32_t dup = vk[i].handle;
      free(tk); free(vk);
      if (why) snprintf(why, 320, "repeat restore: duplicate view handle %u", dup);
      return 0;
    }
  }
  for (uint32_t i = 0; i < nviews; i++) {
    uint32_t vh = vk[i].handle;
    uint32_t vp = vk[i].extra;
    if (vp == vh || findHandleKey(vk, nviews, vp) != NULL || findHandleKey(tk, ntexs, vp) == NULL) {
      free(tk); free(vk);
      if (why) {
        snprintf(why, 320,
                 "repeat restore: view %u has cyclic, nested, or missing parent %u; refusing multi-repeat --perf",
                 vh, vp);
      }
      return 0;
    }
    const HandleKey *shadowed = findHandleKey(tk, ntexs, vh);
    if (shadowed) {
      free(tk); free(vk);
      if (why) {
        snprintf(why, 320,
                 "repeat restore: view %u shadows base texture handle %u; refusing multi-repeat --perf",
                 vh, vh);
      }
      return 0;
    }
  }
  free(tk);
  free(vk);
  return 1;
}

static void markMsaaWritten(const CapMsaaLookupCtx *lctx, uint8_t *msaa_written, uint32_t handle) {
  if (!lctx || !msaa_written || handle == 0u || handle > lctx->max_h) return;
  uint32_t root = handle;
  const FcapTexViewRec *v = lctx->view_by_h[handle];
  if (v) {
    if (v->parent == 0u || v->parent > lctx->max_h) return;
    root = v->parent;
  }
  const FcapTextureRec *t = lctx->tex_by_h[root];
  if (!t || t->samples <= 1u) return;
  msaa_written[root] = 1u;
}

int fcapCheckPerfRepeatMsaa(const FcapTextureRec *texs, uint32_t ntexs,
                            const FcapTexViewRec *views, uint32_t nviews,
                            const FcapViewRowRec *vrows, uint32_t nvrows,
                            const FcapItemRec *items, uint32_t nitems,
                            const FcapUncheckedRec *unchecked, uint32_t nunchecked,
                            char why[320]) {
  int need_msaa_check = 0;
  uint32_t max_h = 0u;
  for (uint32_t i = 0; i < ntexs; i++) {
    if (texs[i].handle > max_h) max_h = texs[i].handle;
    if (!(texs[i].flags & FCAP_TEX_FLAG_LAZY) && texs[i].samples > 1u) need_msaa_check = 1;
  }
  for (uint32_t i = 0; i < nviews; i++) {
    if (views[i].handle > max_h) max_h = views[i].handle;
    if (views[i].parent > max_h) max_h = views[i].parent;
  }
  if (!need_msaa_check) {
    for (uint32_t i = 0; i < nunchecked; i++) {
      if (strcmp(unchecked[i].resource_kind, "tex") == 0) {
        need_msaa_check = 1;
        break;
      }
    }
  }
  if (ntexs == 0u && nviews == 0u && !need_msaa_check) return 1;

  // Validate the tables before checking the dense MSAA tracker's ceiling: 1x-only captures with handles > 16777216u must still pass
  // multi-repeat.
  if (!validateCapTexViewTables(texs, ntexs, views, nviews, why)) return 0;
  if (!need_msaa_check) return 1;

  if (max_h == 0u || max_h > 16777216u) {
    if (why) snprintf(why, 320, "repeat restore: invalid capture handle ceiling %u", max_h);
    return 0;
  }
  size_t slots = (size_t)max_h + 1u;
  const FcapTextureRec **tex_by_h = (const FcapTextureRec **)calloc(slots, sizeof(*tex_by_h));
  const FcapTexViewRec **view_by_h = (const FcapTexViewRec **)calloc(slots, sizeof(*view_by_h));
  uint8_t *msaa_written = (uint8_t *)calloc(slots, sizeof(*msaa_written));
  if (!tex_by_h || !view_by_h || !msaa_written) {
    free(tex_by_h);
    free(view_by_h);
    free(msaa_written);
    if (why) snprintf(why, 320, "repeat restore: oom building MSAA lookup tables");
    return 0;
  }
  for (uint32_t i = 0; i < ntexs; i++) tex_by_h[texs[i].handle] = &texs[i];
  for (uint32_t i = 0; i < nviews; i++) view_by_h[views[i].handle] = &views[i];

  CapMsaaLookupCtx lctx = {.tex_by_h = tex_by_h, .view_by_h = view_by_h, .max_h = max_h};
  FcapMsaaTracker mt;
  if (!fcapMsaaTrackerInit(&mt, max_h, capMsaaLookup, &lctx)) {
    free(tex_by_h);
    free(view_by_h);
    free(msaa_written);
    if (why) snprintf(why, 320, "repeat restore: oom initializing MSAA liveness tracker");
    return 0;
  }

  // Treat all view rows (including generation == 0, which replay.m installs via execViewRow) conservatively as live shader-visible
  // bindings. Track whether any MSAA texture is ever written (UAV write_handle, render pass attachment, copy destination, clear, or
  // convert): a strictly never-written MSAA texture cannot be mutated across --perf repeats.
  for (uint32_t i = 0; i < nvrows; i++) {
    fcapMsaaNoteViewRow(&mt, vrows[i].read_handle, vrows[i].write_handle);
    if (vrows[i].write_handle) markMsaaWritten(&lctx, msaa_written, vrows[i].write_handle);
  }
  for (uint32_t i = 0; i < nitems; i++) {
    const FcapItemRec *it = &items[i];
    if (it->kind == FCAP_ITEM_SUBMIT) {
      ExecStream sv = fcapStreamView(&it->u.submit);
      fcapMsaaNoteStream(&mt, it->id.queue, &sv);
      for (uint32_t op_i = 0; op_i < sv.nops; op_i++) {
        ExecOp op = sv.ops[op_i];
        if (op.op == EXEC_OP_PASS && op.at < sv.npasses) {
          const ExecPass *p = &sv.passes[op.at];
          for (int s = 0; s < 8; s++) {
            if (p->color[s].texture) markMsaaWritten(&lctx, msaa_written, p->color[s].texture);
          }
          if (p->depth.texture) markMsaaWritten(&lctx, msaa_written, p->depth.texture);
          if (p->stencil.texture) markMsaaWritten(&lctx, msaa_written, p->stencil.texture);
        } else if (op.op == EXEC_OP_COPY && op.at < sv.ncopies) {
          const ExecCopy *c = &sv.copies[op.at];
          if (c->to_texture) markMsaaWritten(&lctx, msaa_written, c->to_texture);
        } else if (op.op == EXEC_OP_CLEAR && op.at < sv.nclears) {
          const ExecClear *cl = &sv.clears[op.at];
          if (cl->texture) markMsaaWritten(&lctx, msaa_written, cl->texture);
        }
      }
    } else if (it->kind == FCAP_ITEM_CONVERT) {
      for (uint32_t j = 0; j < it->u.convert.njobs; j++) {
        fcapMsaaNoteConvert(&mt, it->u.convert.jobs[j].texture);
        markMsaaWritten(&lctx, msaa_written, it->u.convert.jobs[j].texture);
      }
    } else if (it->kind == FCAP_ITEM_PRESENT) {
      fcapMsaaNotePresent(&mt, it->id.queue, it->u.present.image_handle);
    } else if (it->kind == FCAP_ITEM_PRESENT_PLANES) {
      if (it->u.present_planes.plane0) fcapMsaaNotePresent(&mt, it->id.queue, it->u.present_planes.plane0);
      if (it->u.present_planes.plane1) fcapMsaaNotePresent(&mt, it->id.queue, it->u.present_planes.plane1);
    }
  }

  int ok = 1;
  for (uint32_t i = 0; i < ntexs; i++) {
    const FcapTextureRec *t = &texs[i];
    if (t->flags & FCAP_TEX_FLAG_LAZY) continue;
    if (t->samples > 1u && fcapMsaaNeedsInit(&mt, t->handle) && msaa_written[t->handle]) {
      if (why) {
        snprintf(why, 320,
                 "repeat restore: MSAA texture %u may be read before clear/discard across --perf repeats (use --repeats 1)",
                 t->handle);
      }
      ok = 0;
      break;
    }
  }
  for (uint32_t i = 0; ok && i < nunchecked; i++) {
    const FcapUncheckedRec *u = &unchecked[i];
    if (strcmp(u->resource_kind, "tex") != 0) continue;
    uint32_t th = 0u;
    if (!fcapValidateCaptureUncheckedMsaa(u, texs, ntexs, views, nviews) ||
        !parseTexResHandleStrict(u->resource_id, &th) ||
        th > max_h ||
        (fcapMsaaNeedsInit(&mt, th) && msaa_written[th])) {
      if (why) {
        snprintf(why, 320,
                 "repeat restore: capture has unchecked initial texture '%s' (%s/%s); refusing multi-repeat --perf",
                 u->resource_id, u->sub_id, u->reason);
      }
      ok = 0;
      break;
    }
  }

  fcapMsaaTrackerFree(&mt);
  free(msaa_written);
  free(tex_by_h);
  free(view_by_h);
  return ok;
}
