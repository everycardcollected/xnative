// DirectStorage (xcrdapi.dll) async I/O engine: Win64 COM vtables, worker threads, memHostBegin/memHostEnd guest brackets, built-in NONE + ZLIB (-lz)
// decompression and a codec hook, strict FIFO retirement for EnqueueSignal / EnqueueSetEvent / EnqueueStatus, and DSTORAGE_ERROR_RECORD reporting.

#include "xnative_dstorage.h"
#include "xn_prof.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

#define XN_E_PENDING ((HRESULT)0x8000000Au)

// Public DirectStorage IIDs
const GUID IID_IDStorageFactory = {
  0x6924ea0cu, 0xc3cdu, 0x4826u, {0xb1u, 0x0au, 0xf6u, 0x4fu, 0x4eu, 0xd9u, 0x27u, 0xc1u}
};
const GUID IID_IDStorageFile = {
  0x5de95e7bu, 0x955au, 0x4868u, {0xa7u, 0x3cu, 0x24u, 0x3bu, 0x29u, 0xf4u, 0xb8u, 0xdau}
};
const GUID IID_IDStorageQueue = {
  0xcfdbd83fu, 0x9e06u, 0x4fdau, {0x8eu, 0xa5u, 0x69u, 0x04u, 0x21u, 0x37u, 0xf4u, 0x9bu}
};
const GUID IID_IDStorageQueue1 = {
  0xdd2f482cu, 0x5effu, 0x41e8u, {0x9cu, 0x9eu, 0xd2u, 0x37u, 0x4bu, 0x27u, 0x81u, 0x28u}
};
const GUID IID_IDStorageStatusArray = {
  0x82397587u, 0x7cd5u, 0x453bu, {0xa0u, 0x2eu, 0x31u, 0x37u, 0x9bu, 0xd6u, 0x46u, 0x56u}
};

// Default global configuration
static pthread_mutex_t g_ds_cfg_mu = PTHREAD_MUTEX_INITIALIZER;
static DSTORAGE_CONFIGURATION g_ds_cfg = { 0, 0, 0, 0, 0, 0, 0 };
static XnDStorageHostOps g_ds_default_ops = { 0 };
static int g_ds_default_ops_set = 0;

// Helpers
static void wchar_to_utf8(const WCHAR *wsrc, char *dst, size_t cap) {
  if (!dst || cap == 0) return;
  size_t out = 0;
  if (wsrc) {
    for (size_t i = 0; wsrc[i] != 0 && out + 4 < cap; i++) {
      uint16_t ch = wsrc[i];
      if (ch == '\\') ch = '/';
      if (ch < 0x80u) {
        dst[out++] = (char)ch;
      } else if (ch < 0x800u) {
        dst[out++] = (char)(0xC0u | (ch >> 6));
        dst[out++] = (char)(0x80u | (ch & 0x3Fu));
      } else {
        dst[out++] = (char)(0xE0u | (ch >> 12));
        dst[out++] = (char)(0x80u | ((ch >> 6) & 0x3Fu));
        dst[out++] = (char)(0x80u | (ch & 0x3Fu));
      }
    }
  }
  dst[out] = '\0';
}

static void copy_wstr_bounded(WCHAR *dst, size_t dst_cap, const WCHAR *src) {
  if (!dst || dst_cap == 0) return;
  size_t i = 0;
  if (src) {
    for (; i + 1 < dst_cap && src[i] != 0; i++) {
      dst[i] = src[i];
    }
  }
  dst[i] = 0;
}

static void copy_cstr_bounded(char *dst, size_t dst_cap, const char *src) {
  if (!dst || dst_cap == 0) return;
  if (!src) {
    dst[0] = '\0';
    return;
  }
  size_t len = strlen(src);
  if (len >= dst_cap) len = dst_cap - 1;
  memcpy(dst, src, len);
  dst[len] = '\0';
}

static HRESULT errno_to_hr(int err) {
  switch (err) {
    case ENOENT: return XN_HRESULT_FROM_WIN32(XN_ERROR_FILE_NOT_FOUND);
    case EACCES:
    case EPERM:  return XN_HRESULT_FROM_WIN32(XN_ERROR_ACCESS_DENIED);
    case ENOMEM: return E_OUTOFMEMORY;
    case EINVAL: return E_INVALIDARG;
    default:     return E_FAIL;
  }
}

// IDStorageFile
typedef struct DsFile {
  const IDStorageFileVtbl *v;
  _Atomic ULONG refcnt;
  int fd;
  _Atomic int closed;
  WCHAR filename[260];
} DsFile;

static HRESULT ds_file_qi(void *This, REFIID riid, void **ppv) {
  if (!ppv) return E_POINTER;
  *ppv = NULL;
  if (!riid) return E_INVALIDARG;
  if (xnGuidEqual(riid, &XN_IID_IUnknown) || xnGuidEqual(riid, &IID_IDStorageFile)) {
    DsFile *f = (DsFile *)This;
    atomic_fetch_add_explicit(&f->refcnt, 1u, memory_order_relaxed);
    *ppv = f;
    return S_OK;
  }
  return E_NOINTERFACE;
}

static ULONG ds_file_addref(void *This) {
  DsFile *f = (DsFile *)This;
  return atomic_fetch_add_explicit(&f->refcnt, 1u, memory_order_relaxed) + 1u;
}

static ULONG ds_file_release(void *This) {
  DsFile *f = (DsFile *)This;
  ULONG prev = atomic_fetch_sub_explicit(&f->refcnt, 1u, memory_order_acq_rel);
  if (prev == 1u) {
    if (f->fd >= 0) {
      close(f->fd);
      f->fd = -1;
    }
    free(f);
    return 0u;
  }
  return prev - 1u;
}

static void ds_file_close(void *This) {
  DsFile *f = (DsFile *)This;
  atomic_store_explicit(&f->closed, 1, memory_order_release);
}

static HRESULT ds_file_get_info(void *This, DSTORAGE_BY_HANDLE_FILE_INFORMATION *info) {
  DsFile *f = (DsFile *)This;
  if (!info) return E_POINTER;
  memset(info, 0, sizeof(*info));
  if (atomic_load_explicit(&f->closed, memory_order_acquire) || f->fd < 0) {
    return E_HANDLE;
  }
  struct stat st;
  if (fstat(f->fd, &st) != 0) {
    return errno_to_hr(errno);
  }
  uint64_t sz = (st.st_size > 0) ? (uint64_t)st.st_size : 0u;
  info->dwFileAttributes = 0x80u; // FILE_ATTRIBUTE_NORMAL
  info->nFileSizeLow = (DWORD)(sz & 0xFFFFFFFFu);
  info->nFileSizeHigh = (DWORD)(sz >> 32);
  info->nNumberOfLinks = (DWORD)st.st_nlink;
  info->nFileIndexLow = (DWORD)(st.st_ino & 0xFFFFFFFFu);
  info->nFileIndexHigh = (DWORD)((uint64_t)st.st_ino >> 32);
  return S_OK;
}

static const IDStorageFileVtbl g_ds_file_vtbl = {
  .QueryInterface = ds_file_qi,
  .AddRef = ds_file_addref,
  .Release = ds_file_release,
  .Close = ds_file_close,
  .GetFileInformation = ds_file_get_info
};

// IDStorageStatusArray
typedef struct DsStatusEntry {
  _Atomic uint8_t complete;
  _Atomic HRESULT hr;
} DsStatusEntry;

typedef struct DsStatusArray {
  const IDStorageStatusArrayVtbl *v;
  _Atomic ULONG refcnt;
  UINT32 capacity;
  char name[64];
  DsStatusEntry *entries;
} DsStatusArray;

static HRESULT ds_status_qi(void *This, REFIID riid, void **ppv) {
  if (!ppv) return E_POINTER;
  *ppv = NULL;
  if (!riid) return E_INVALIDARG;
  if (xnGuidEqual(riid, &XN_IID_IUnknown) || xnGuidEqual(riid, &IID_IDStorageStatusArray)) {
    DsStatusArray *s = (DsStatusArray *)This;
    atomic_fetch_add_explicit(&s->refcnt, 1u, memory_order_relaxed);
    *ppv = s;
    return S_OK;
  }
  return E_NOINTERFACE;
}

static ULONG ds_status_addref(void *This) {
  DsStatusArray *s = (DsStatusArray *)This;
  return atomic_fetch_add_explicit(&s->refcnt, 1u, memory_order_relaxed) + 1u;
}

static ULONG ds_status_release(void *This) {
  DsStatusArray *s = (DsStatusArray *)This;
  ULONG prev = atomic_fetch_sub_explicit(&s->refcnt, 1u, memory_order_acq_rel);
  if (prev == 1u) {
    free(s->entries);
    free(s);
    return 0u;
  }
  return prev - 1u;
}

static uint8_t ds_status_is_complete(void *This, UINT32 index) {
  DsStatusArray *s = (DsStatusArray *)This;
  if (index >= s->capacity) return 0u;
  return atomic_load_explicit(&s->entries[index].complete, memory_order_acquire);
}

static HRESULT ds_status_get_hr(void *This, UINT32 index) {
  DsStatusArray *s = (DsStatusArray *)This;
  if (index >= s->capacity) return E_INVALIDARG;
  if (!atomic_load_explicit(&s->entries[index].complete, memory_order_acquire)) {
    return XN_E_PENDING;
  }
  return atomic_load_explicit(&s->entries[index].hr, memory_order_acquire);
}

static const IDStorageStatusArrayVtbl g_ds_status_vtbl = {
  .QueryInterface = ds_status_qi,
  .AddRef = ds_status_addref,
  .Release = ds_status_release,
  .IsComplete = ds_status_is_complete,
  .GetHResult = ds_status_get_hr
};

// IDStorageQueue
typedef enum DsCmdState {
  DS_CMD_STAGED = 0,
  DS_CMD_QUEUED = 1,
  DS_CMD_RUNNING = 2,
  DS_CMD_DONE = 3
} DsCmdState;

typedef struct DsCmd {
  struct DsCmd *next;
  DSTORAGE_COMMAND_TYPE type;
  DsCmdState state;
  int cancelled;
  HRESULT hr;
  // Owned payload copies so caller stack structs don't need to outlive Enqueue*
  DSTORAGE_REQUEST req;
  char req_name[64];
  DsFile *file_ref;            // AddRef'd for FILE source requests
  DsStatusArray *status_ref;   // AddRef'd for STATUS commands
  UINT32 status_index;
  void *fence;
  UINT64 fence_value;
  HANDLE event_handle;
  uint32_t *fill_pages;        // g_xn_stall_on or g_xn_tm_again: the physical pages this REQUEST writes
  uint32_t n_fill, fill_off, fill_len;
} DsCmd;

typedef struct DsQueue {
  const IDStorageQueueVtbl *v;
  _Atomic ULONG refcnt;
  DSTORAGE_QUEUE_DESC desc;
  char name[64];
  XnDStorageHostOps ops;

  pthread_mutex_t mu;
  pthread_cond_t cv_work;
  pthread_cond_t cv_idle;

  // Staged commands (not yet submitted)
  DsCmd *staged_head;
  DsCmd *staged_tail;
  uint32_t staged_count;

  // Submitted commands in strict FIFO submission order
  DsCmd *submitted_head;
  DsCmd *submitted_tail;
  uint32_t submitted_count;
  uint32_t active_workers;
  int retiring;
  int closing;
  int shutdown;

  // REQUESTs retired since the last ops.on_batch_complete (guarded by mu).
  uint32_t reqs_since_flush;

  // Error tracking & batch status
  DSTORAGE_ERROR_RECORD error_record;
  HRESULT batch_hr;
  int error_event_sentinel;
  HANDLE error_event;

  // Worker pool
  uint32_t num_workers;
  pthread_t *workers;
} DsQueue;

static void ds_fill_end(DsCmd *c);
static void ds_cmd_destroy(DsCmd *cmd) {
  if (!cmd) return;
  if (cmd->file_ref) {
    cmd->file_ref->v->Release(cmd->file_ref);
    cmd->file_ref = NULL;
  }
  if (cmd->status_ref) {
    cmd->status_ref->v->Release(cmd->status_ref);
    cmd->status_ref = NULL;
  }
  ds_fill_end(cmd);
  free(cmd);
}

// The streaming census (xn_prof.h, XNATIVE_STALL_XRAY=1). Counts only; nothing here changes a request. Weak: a unit test that links this file without
// xn_prof.c has the census off.
__attribute__((weak)) bool g_xn_stall_on = false;
__attribute__((weak)) bool g_xn_tm_again = false;
__attribute__((weak)) void xnFillPend(uint32_t page, uint32_t off, uint32_t len, int delta) { (void)page; (void)off; (void)len; (void)delta; }
__attribute__((weak)) void xnDsNote(int phys, uint64_t key, uint64_t bytes) { (void)phys; (void)key; (void)bytes; }
static uint64_t ds_req_bytes(const DSTORAGE_REQUEST *r) {
  return r->UncompressedSize ? r->UncompressedSize
         : (uint64_t)r->Options.SourceType == DSTORAGE_REQUEST_SOURCE_FILE ? r->Source.File.Size : r->Source.Memory.Size;
}
static void ds_fill_pages(const DsCmd *c, int delta) {
  if (!g_xn_stall_on) return;
  uint32_t off = c->fill_off, left = c->fill_len;
  for (uint32_t i = 0; i < c->n_fill && left; i++) {
    const uint32_t k = left < 65536u - off ? left : 65536u - off;
    if (c->fill_pages[i] != UINT32_MAX) xnFillPend(c->fill_pages[i], off, k, delta);
    left -= k;
    off = 0;
  }
}
// The request was just submitted: read its page list (the worker reads it again when it runs) and, for the census,
// count it pending.
static void ds_fill_begin(DsQueue *q, DsCmd *c) {
  const DSTORAGE_REQUEST *r = &c->req;
  const uint64_t len = ds_req_bytes(r);
  if (c->fill_pages || (uint64_t)r->Options.DestinationType != DSTORAGE_REQUEST_DESTINATION_PHYSICAL_PAGES || !len ||
      len > (1ull << 30) || !q->ops.mem_host_begin || !q->ops.mem_host_end) return;
  const uint64_t va = (uint64_t)(uintptr_t)r->Destination.Memory.Buffer;
  const uint32_t off = (uint32_t)(r->Options.Reserved & 0xffffull), n = (uint32_t)((off + len + 65535u) / 65536u);
  uint32_t *pg = malloc(n * sizeof *pg);
  if (!pg) return;
  for (uint32_t i = 0; i < n; i++) {
    uint64_t pfn = 0, bad = 0;
    const void *hp = q->ops.mem_host_begin(q->ops.ctx, va + i * 8ull, 8, XN_DS_MEM_R, &bad);
    if (hp) { memcpy(&pfn, hp, 8); q->ops.mem_host_end(q->ops.ctx, va + i * 8ull, 8); }
    pg[i] = (pfn & 0xfull) || pfn < 16 ? UINT32_MAX : (uint32_t)((pfn >> 4) - 1ull);   // xnative_run.m ds_phys_page_begin
  }
  c->fill_pages = pg; c->n_fill = n; c->fill_off = off; c->fill_len = (uint32_t)len;
  ds_fill_pages(c, 1);
}
static void ds_fill_end(DsCmd *c) {   // the request has ended (written, failed or cancelled)
  if (!c->fill_pages) return;
  ds_fill_pages(c, -1);
  free(c->fill_pages);
  c->fill_pages = NULL;
}
// Which bytes these pages have now (xn_tm_again.h). The file by its name: an open file's address is used again.
__attribute__((weak)) void xnTmAgainRead(uint64_t source, const uint32_t *pages, uint32_t n, uint32_t off, uint32_t len) { (void)source; (void)pages; (void)n; (void)off; (void)len; }
__attribute__((weak)) void xnTmAgainSpent(uint64_t ns) { (void)ns; }
static void ds_note_source(const DsCmd *c) {
  if (!c->fill_pages || !c->file_ref) return;
  uint64_t h = 0xcbf29ce484222325ull;
  for (int i = 0; i < 260 && c->file_ref->filename[i]; i++) h = (h ^ c->file_ref->filename[i]) * 0x100000001b3ull;
  const uint64_t v[2] = {c->req.Source.File.Offset, c->req.Source.File.Size};
  for (int i = 0; i < 2; i++) { h = (h ^ v[i]) * 0x100000001b3ull; h ^= h >> 29; }
  xnTmAgainRead(h, c->fill_pages, c->n_fill, c->fill_off, c->fill_len);
}
static void ds_census(const DsCmd *c) {
  const DSTORAGE_REQUEST *r = &c->req;
  uint64_t h = 0xcbf29ce484222325ull;
  const uint64_t v[3] = {(uint64_t)(uintptr_t)c->file_ref, r->Source.File.Offset, r->Source.File.Size};
  for (int i = 0; i < 3; i++) { h ^= v[i]; h *= 0x100000001b3ull; h ^= h >> 29; }
  xnDsNote((uint64_t)r->Options.DestinationType == DSTORAGE_REQUEST_DESTINATION_PHYSICAL_PAGES, h, ds_req_bytes(r));
}

static HRESULT ds_read_exact_fd(int fd, uint64_t offset, uint8_t *buf, size_t bytes) {
  size_t done = 0;
  while (done < bytes) {
    ssize_t n = pread(fd, buf + done, bytes - done, (off_t)(offset + done));
    if (n < 0) {
      if (errno == EINTR) continue;
      return errno_to_hr(errno);
    }
    if (n == 0) {
      // Truncated read / EOF before requested byte count
      return XN_HRESULT_FROM_WIN32(XN_ERROR_HANDLE_EOF);
    }
    done += (size_t)n;
  }
  return S_OK;
}

static HRESULT ds_decompress_zlib(const uint8_t *src, size_t src_bytes,
                                  uint8_t *dst, size_t dst_bytes,
                                  size_t *out_written) {
  for (int raw = 0; raw <= 1; raw++) {
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    zs.next_in = (Bytef *)(uintptr_t)src;
    zs.avail_in = (uInt)src_bytes;
    zs.next_out = (Bytef *)dst;
    zs.avail_out = (uInt)dst_bytes;

    int zrc = raw ? inflateInit2(&zs, -15) : inflateInit(&zs);
    if (zrc != Z_OK) {
      if (!raw) continue;
      return E_DSTORAGE_ZLIB_BADHEADER;
    }
    zrc = inflate(&zs, Z_FINISH);
    size_t produced = (size_t)zs.total_out;
    inflateEnd(&zs);

    if (zrc == Z_STREAM_END && produced <= dst_bytes) {
      if (out_written) *out_written = produced;
      return S_OK;
    }
    if (!raw && zrc == Z_DATA_ERROR) continue;
    if (zrc == Z_DATA_ERROR) return E_DSTORAGE_ZLIB_BADDATA;
    return E_DSTORAGE_DECOMPRESSION_ERROR;
  }
  return E_DSTORAGE_DECOMPRESSION_ERROR;
}

// Executes a single REQUEST off-lock. Never touches destination memory on ANY failure.
static HRESULT ds_execute_request(DsQueue *q, DsCmd *cmd) {
  if (cmd->cancelled) {
    return E_DSTORAGE_REQUEST_CANCELLED;
  }

  const DSTORAGE_REQUEST *r = &cmd->req;
  const uint8_t fmt = (uint8_t)r->Options.CompressionFormat;
  const uint64_t src_type = (uint64_t)r->Options.SourceType;
  const uint64_t dst_type = (uint64_t)r->Options.DestinationType;

  if (dst_type != DSTORAGE_REQUEST_DESTINATION_MEMORY &&
      dst_type != DSTORAGE_REQUEST_DESTINATION_PHYSICAL_PAGES) {
    return E_NOTIMPL;
  }
  if (dst_type == DSTORAGE_REQUEST_DESTINATION_PHYSICAL_PAGES && !(q->ops.phys_page_begin && q->ops.phys_page_end)) {
    return E_NOTIMPL;
  }
  if (!r->Destination.Memory.Buffer || r->Destination.Memory.Size == 0) {
    return E_INVALIDARG;
  }

  size_t src_size = 0;
  if (src_type == DSTORAGE_REQUEST_SOURCE_FILE) {
    if (!cmd->file_ref || atomic_load_explicit(&cmd->file_ref->closed, memory_order_acquire) ||
        cmd->file_ref->fd < 0) {
      return E_HANDLE;
    }
    src_size = r->Source.File.Size;
  } else if (src_type == DSTORAGE_REQUEST_SOURCE_MEMORY) {
    if (!r->Source.Memory.Source) return E_INVALIDARG;
    src_size = r->Source.Memory.Size;
  } else {
    return E_INVALIDARG;
  }

  if (src_size == 0) {
    return E_INVALIDARG;
  }

  // Validate uncompressed size & destination capacity BEFORE any I/O or destination writes.
  size_t expected_out = (r->UncompressedSize != 0) ? (size_t)r->UncompressedSize : src_size;
  if (expected_out > (size_t)r->Destination.Memory.Size) {
    return E_INVALIDARG;
  }
  if (fmt == DSTORAGE_COMPRESSION_FORMAT_NONE && src_size > expected_out) {
    return E_INVALIDARG;
  }
  if (fmt == DSTORAGE_COMPRESSION_FORMAT_NONE && dst_type == DSTORAGE_REQUEST_DESTINATION_MEMORY &&
      expected_out != src_size) {
    // Preserve exact-size contract for memory destinations when UncompressedSize is explicitly mismatched.
    return E_INVALIDARG;
  }
  // Fail fast on unsupported compression formats if no pluggable codec is provided.
  int is_zlib_then_bcpack = ((fmt & 0xf0u) == 0x90u);
  if (fmt != DSTORAGE_COMPRESSION_FORMAT_NONE &&
      fmt != DSTORAGE_COMPRESSION_FORMAT_ZLIB &&
      !q->ops.decompress) {
    return E_NOTIMPL;
  }

  // Stage source bytes into a temporary buffer so truncated reads never partially touch destination.
  uint8_t *src_buf = (uint8_t *)malloc(src_size);
  if (!src_buf) {
    return E_OUTOFMEMORY;
  }

  HRESULT hr = S_OK;
  if (src_type == DSTORAGE_REQUEST_SOURCE_FILE) {
    hr = ds_read_exact_fd(cmd->file_ref->fd, r->Source.File.Offset, src_buf, src_size);
  } else {
    if (q->ops.mem_host_begin && q->ops.mem_host_end) {
      uint64_t va = (uint64_t)(uintptr_t)r->Source.Memory.Source;
      uint64_t bad = 0;
      for (size_t at = 0, k; at < src_size; at += k) {
        k = (size_t)(65536ull - ((va + at) & 65535ull));
        if (k > src_size - at) k = src_size - at;
        void *hsrc = q->ops.mem_host_begin(q->ops.ctx, va + at, k, XN_DS_MEM_R, &bad);
        if (!hsrc) { hr = E_ACCESSDENIED; break; }
        memcpy(src_buf + at, hsrc, k);
        q->ops.mem_host_end(q->ops.ctx, va + at, k);
      }
    } else {
      memcpy(src_buf, r->Source.Memory.Source, src_size);
    }
  }

  if (XN_FAILED(hr)) {
    free(src_buf);
    return hr;
  }

  // Stage final uncompressed payload (never corrupt destination on decompression error).
  uint8_t *final_buf = src_buf;
  size_t final_len = (fmt == DSTORAGE_COMPRESSION_FORMAT_NONE) ? src_size : expected_out;
  uint8_t *decomp_buf = NULL;
  uint8_t *inter_buf = NULL;

  if (fmt != DSTORAGE_COMPRESSION_FORMAT_NONE) {
    decomp_buf = (uint8_t *)malloc(expected_out);
    if (!decomp_buf) {
      free(src_buf);
      return E_OUTOFMEMORY;
    }

    if (is_zlib_then_bcpack) {
      // Console order: inflate zlib into intermediate buffer first, then unpack BCPack.
      size_t inter_cap = (size_t)((r->Options.Reserved >> 16) & 0xffffffffull);
      if (inter_cap == 0) inter_cap = expected_out;
      inter_buf = (uint8_t *)malloc(inter_cap);
      if (!inter_buf) {
        free(decomp_buf);
        free(src_buf);
        return E_OUTOFMEMORY;
      }
      size_t inter_written = 0;
      hr = ds_decompress_zlib(src_buf, src_size, inter_buf, inter_cap, &inter_written);
      if (XN_SUCCEEDED(hr)) {
        size_t out_bytes = 0;
        hr = q->ops.decompress(q->ops.ctx, (uint8_t)(0x80u | (fmt & 0x0fu)),
                               inter_buf, inter_written, decomp_buf, expected_out, &out_bytes);
        if (XN_SUCCEEDED(hr)) {
          if (out_bytes != expected_out) hr = E_DSTORAGE_DECOMPRESSION_ERROR;
          else final_len = out_bytes;
        }
      }
      free(inter_buf);
      inter_buf = NULL;
    } else {
      int handled = 0;
      if (q->ops.decompress) {
        size_t out_bytes = 0;
        HRESULT c_hr = q->ops.decompress(q->ops.ctx, fmt, src_buf, src_size,
                                         decomp_buf, expected_out, &out_bytes);
        if (c_hr != E_NOTIMPL) {
          handled = 1;
          if (XN_FAILED(c_hr)) {
            hr = c_hr;
          } else if (out_bytes != expected_out) {
            hr = E_DSTORAGE_DECOMPRESSION_ERROR;
          } else {
            final_len = out_bytes;
          }
        }
      }

      if (!handled) {
        if (fmt == DSTORAGE_COMPRESSION_FORMAT_ZLIB) {
          size_t z_written = 0;
          hr = ds_decompress_zlib(src_buf, src_size, decomp_buf, expected_out, &z_written);
          if (XN_SUCCEEDED(hr)) final_len = z_written;
        } else {
          hr = E_NOTIMPL;
        }
      }
    }

    if (XN_FAILED(hr)) {
      static _Atomic uint32_t df_log_n = 0;
      if (atomic_fetch_add(&df_log_n, 1) < 12) {
        fprintf(stderr, "[dstorage] DECOMPRESS FAIL fmt=0x%02x dstType=%llu src=%zu dst=%zu resv=0x%llx hr=0x%08x\n",
                (unsigned)fmt, (unsigned long long)dst_type, src_size, expected_out,
                (unsigned long long)r->Options.Reserved, (unsigned)hr);
      }
      free(decomp_buf);
      free(src_buf);
      return hr;
    }
    final_buf = decomp_buf;
  }

  // Validation, I/O and decompression succeeded: commit into the guest destination.
  if (dst_type == DSTORAGE_REQUEST_DESTINATION_PHYSICAL_PAGES) {
    uint64_t pfn_array_va = (uint64_t)(uintptr_t)r->Destination.Memory.Buffer;
    size_t page_off = (size_t)(r->Options.Reserved & 0xffffull);
    size_t npages = (page_off + final_len + 65535u) / 65536u;
    uint64_t *pfns = (uint64_t *)malloc(npages * sizeof(uint64_t));
    if (!pfns) {
      hr = E_OUTOFMEMORY;
    } else {
      // Read the PFN array at execution time (title may populate it between Enqueue and Submit).
      if (q->ops.mem_host_begin && q->ops.mem_host_end) {
        uint64_t bad = 0;
        size_t total_pfn_bytes = npages * 8u;
        for (size_t at = 0, k; at < total_pfn_bytes; at += k) {
          k = (size_t)(65536ull - ((pfn_array_va + at) & 65535ull));
          if (k > total_pfn_bytes - at) k = total_pfn_bytes - at;
          void *hp = q->ops.mem_host_begin(q->ops.ctx, pfn_array_va + at, k, XN_DS_MEM_R, &bad);
          if (!hp) {
            fprintf(stderr, "[dstorage] PFN_ARRAY READ FAIL va=0x%llx npages=%zu bad=0x%llx\n",
                    (unsigned long long)pfn_array_va, npages, (unsigned long long)bad);
            hr = E_ACCESSDENIED;
            break;
          }
          memcpy((uint8_t *)pfns + at, hp, k);
          q->ops.mem_host_end(q->ops.ctx, pfn_array_va + at, k);
        }
      } else {
        memcpy(pfns, (const void *)(uintptr_t)pfn_array_va, npages * 8u);
      }
      if (XN_SUCCEEDED(hr)) {
        size_t pos = 0;
        size_t off_in_page = page_off;
        for (size_t i = 0; i < npages && pos < final_len; i++) {
          size_t chunk = 65536u - off_in_page;
          if (chunk > final_len - pos) chunk = final_len - pos;
          void *dst_ptr = q->ops.phys_page_begin(q->ops.ctx, pfns[i], (uint32_t)off_in_page, (uint32_t)chunk);
          if (!dst_ptr) {
            fprintf(stderr, "[dstorage] BAD PFN[%zu]=0x%llx (npages=%zu)\n",
                    i, (unsigned long long)pfns[i], npages);
            hr = E_INVALIDARG;
            break;
          }
          memcpy(dst_ptr, final_buf + pos, chunk);
          q->ops.phys_page_end(q->ops.ctx, pfns[i]);
          pos += chunk;
          off_in_page = 0;
        }
      }
      free(pfns);
    }
  } else if (q->ops.mem_host_begin && q->ops.mem_host_end) {
    uint64_t va = (uint64_t)(uintptr_t)r->Destination.Memory.Buffer;
    uint64_t bad = 0;
    for (size_t at = 0, k; at < final_len; at += k) {
      k = (size_t)(65536ull - ((va + at) & 65535ull));
      if (k > final_len - at) k = final_len - at;
      void *hdst = q->ops.mem_host_begin(q->ops.ctx, va + at, k, XN_DS_MEM_W, &bad);
      if (!hdst) {
        fprintf(stderr, "[dstorage] MEM_HOST_BEGIN FAIL va=0x%llx bytes=%zu bad=0x%llx\n",
                (unsigned long long)va, final_len, (unsigned long long)bad);
        hr = E_ACCESSDENIED;
        break;
      }
      memcpy(hdst, final_buf + at, k);
      q->ops.mem_host_end(q->ops.ctx, va + at, k);
    }
  } else {
    memcpy(r->Destination.Memory.Buffer, final_buf, final_len);
  }

  free(decomp_buf);
  free(src_buf);
  return hr;
}

static void ds_record_error_locked(DsQueue *q, const DsCmd *cmd, HRESULT hr,
                                   int *out_fire_event, HANDLE *out_ev) {
  *out_fire_event = 0;
  *out_ev = NULL;
  if (q->error_record.FailureCount == 0) {
    memset(&q->error_record, 0, sizeof(q->error_record));
    q->error_record.FirstFailure.HResult = hr;
    q->error_record.FirstFailure.CommandType = cmd->type;
    if (cmd->type == DSTORAGE_COMMAND_TYPE_REQUEST) {
      if (cmd->file_ref) {
        copy_wstr_bounded(q->error_record.FirstFailure.Request.Filename, 260, cmd->file_ref->filename);
      }
      copy_cstr_bounded(q->error_record.FirstFailure.Request.RequestName, 64, cmd->req_name);
      q->error_record.FirstFailure.Request.Request = cmd->req;
      q->error_record.FirstFailure.Request.Request.Name = NULL;
    } else if (cmd->type == DSTORAGE_COMMAND_TYPE_STATUS) {
      q->error_record.FirstFailure.Status.StatusArray = (IDStorageStatusArray *)cmd->status_ref;
      q->error_record.FirstFailure.Status.Index = cmd->status_index;
    } else if (cmd->type == DSTORAGE_COMMAND_TYPE_SIGNAL) {
      q->error_record.FirstFailure.Signal.Fence = cmd->fence;
      q->error_record.FirstFailure.Signal.Value = cmd->fence_value;
    } else if (cmd->type == DSTORAGE_COMMAND_TYPE_EVENT) {
      q->error_record.FirstFailure.Event.Handle = cmd->event_handle;
    }
    *out_fire_event = 1;
    *out_ev = q->error_event;
  }
  q->error_record.FailureCount++;
}

// Hold back the early uploads of a burst while more REQUESTs remain in flight in the same queue.
enum { DS_EARLY_COALESCE_REQS = 64u };
static int ds_queue_has_more_reqs_locked(const DsQueue *q) {
  for (const DsCmd *c = q->submitted_head; c; c = c->next) {
    if (c->type == DSTORAGE_COMMAND_TYPE_REQUEST) return 1;
  }
  return 0;
}

// Single-file strict FIFO retirement. Must be called with q->mu held; returns with q->mu held.
static void ds_retire_fifo_locked(DsQueue *q) {
  if (q->retiring) return;
  q->retiring = 1;

  for (;;) {
    DsCmd *head = q->submitted_head;
    if (!head) break;
    if (head->type == DSTORAGE_COMMAND_TYPE_REQUEST && head->state != DS_CMD_DONE) {
      break;
    }

    q->submitted_head = head->next;
    if (!q->submitted_head) q->submitted_tail = NULL;
    head->next = NULL;
    q->submitted_count--;

    int fire_err_ev = 0;
    HANDLE err_ev = NULL;
    HRESULT batch_to_store = S_OK;

    if (head->type == DSTORAGE_COMMAND_TYPE_REQUEST) {
      q->reqs_since_flush++;
      if (XN_FAILED(head->hr)) {
        fprintf(stderr, "[dstorage] REQ FAIL hr=0x%08x srcType=%llu fmt=%u off=0x%llx srcSz=%u dstSz=%u uncomp=%u\n",
                (unsigned)head->hr, (unsigned long long)head->req.Options.SourceType,
                (unsigned)head->req.Options.CompressionFormat,
                (unsigned long long)head->req.Source.File.Offset,
                head->req.Source.File.Size, head->req.Destination.Memory.Size,
                head->req.UncompressedSize);
        if (q->batch_hr == S_OK) q->batch_hr = head->hr;
        ds_record_error_locked(q, head, head->hr, &fire_err_ev, &err_ev);
      }
    } else if (head->type == DSTORAGE_COMMAND_TYPE_STATUS) {
      batch_to_store = q->batch_hr;
      q->batch_hr = S_OK;
    }
    // A STATUS / EVENT after retired REQUESTs is a producer boundary: the host hook runs below, off-lock and before the completion is published
    // (empty status / event polls cost nothing: reqs_since_flush == 0). While more REQUESTs remain in flight in the same queue, wait until the burst
    // drains or DS_EARLY_COALESCE_REQS is met: partial uploads in the middle of a burst would convert the same ranges again and again.
    uint32_t batch_reqs = 0;
    if ((head->type == DSTORAGE_COMMAND_TYPE_STATUS || head->type == DSTORAGE_COMMAND_TYPE_EVENT) &&
        q->reqs_since_flush && q->ops.on_batch_complete) {
      if (!ds_queue_has_more_reqs_locked(q) || q->reqs_since_flush >= DS_EARLY_COALESCE_REQS) {
        batch_reqs = q->reqs_since_flush;
        q->reqs_since_flush = 0;
      }
    }

    // Execute retirement side-effects off-lock while holding q->retiring == 1 so
    // EnqueueSignal / EnqueueSetEvent / EnqueueStatus fire in strict FIFO order without deadlocks.
    pthread_mutex_unlock(&q->mu);

    if (batch_reqs) q->ops.on_batch_complete(q->ops.ctx, batch_reqs);   // before STATUS / EVENT visibility

    if (fire_err_ev && q->ops.set_event && err_ev) {
      q->ops.set_event(q->ops.ctx, err_ev);
    }

    HRESULT side_hr = S_OK;
    if (head->type == DSTORAGE_COMMAND_TYPE_STATUS) {
      if (head->status_ref && head->status_index < head->status_ref->capacity) {
        atomic_store_explicit(&head->status_ref->entries[head->status_index].hr,
                              batch_to_store, memory_order_release);
        atomic_store_explicit(&head->status_ref->entries[head->status_index].complete,
                              1u, memory_order_release);
      } else {
        side_hr = E_INVALIDARG;
      }
    } else if (head->type == DSTORAGE_COMMAND_TYPE_SIGNAL) {
      if (q->ops.signal_fence) {
        side_hr = q->ops.signal_fence(q->ops.ctx, head->fence, head->fence_value);
      } else if (!head->fence) {
        side_hr = E_INVALIDARG;
      }
    } else if (head->type == DSTORAGE_COMMAND_TYPE_EVENT) {
      if (q->ops.set_event && head->event_handle) {
        q->ops.set_event(q->ops.ctx, head->event_handle);
      } else if (!head->event_handle) {
        side_hr = E_INVALIDARG;
      }
    }

    pthread_mutex_lock(&q->mu);
    if (XN_FAILED(side_hr)) {
      int fire2 = 0;
      HANDLE ev2 = NULL;
      ds_record_error_locked(q, head, side_hr, &fire2, &ev2);
      if (fire2 && q->ops.set_event && ev2) {
        pthread_mutex_unlock(&q->mu);
        q->ops.set_event(q->ops.ctx, ev2);
        pthread_mutex_lock(&q->mu);
      }
    }

    ds_cmd_destroy(head);
  }

  q->retiring = 0;
  if (q->submitted_count == 0 && q->active_workers == 0) {
    pthread_cond_broadcast(&q->cv_idle);
  }
}

static void *ds_worker_main(void *arg) {
  DsQueue *q = (DsQueue *)arg;
  pthread_mutex_lock(&q->mu);
  for (;;) {
    // Find the first queued REQUEST command
    DsCmd *work = NULL;
    for (DsCmd *it = q->submitted_head; it != NULL; it = it->next) {
      if (it->type == DSTORAGE_COMMAND_TYPE_REQUEST && it->state == DS_CMD_QUEUED) {
        work = it;
        work->state = DS_CMD_RUNNING;
        break;
      }
    }

    if (!work) {
      // Nothing to pick up: check if non-request head commands can retire
      if (!q->retiring && q->submitted_head &&
          (q->submitted_head->type != DSTORAGE_COMMAND_TYPE_REQUEST ||
           q->submitted_head->state == DS_CMD_DONE)) {
        ds_retire_fifo_locked(q);
        continue;
      }
      if (q->shutdown && q->submitted_count == 0) {
        break;
      }
      pthread_cond_wait(&q->cv_work, &q->mu);
      continue;
    }

    q->active_workers++;
    pthread_mutex_unlock(&q->mu);

    HRESULT hr = ds_execute_request(q, work);
    if (__builtin_expect(g_xn_tm_again, 0) && XN_SUCCEEDED(hr)) {
      const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
      ds_note_source(work);
      xnTmAgainSpent(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0);
    }
    ds_fill_end(work);
    if (__builtin_expect(g_xn_stall_on, 0) && XN_SUCCEEDED(hr)) ds_census(work);

    pthread_mutex_lock(&q->mu);
    work->hr = hr;
    work->state = DS_CMD_DONE;
    q->active_workers--;
    ds_retire_fifo_locked(q);
    if (q->shutdown && q->submitted_count == 0) {
      pthread_cond_broadcast(&q->cv_work);
    }
  }
  pthread_mutex_unlock(&q->mu);
  return NULL;
}

static void ds_enqueue_staged_locked(DsQueue *q, DsCmd *cmd) {
  cmd->next = NULL;
  if (q->staged_tail) {
    q->staged_tail->next = cmd;
  } else {
    q->staged_head = cmd;
  }
  q->staged_tail = cmd;
  q->staged_count++;
}

static HRESULT ds_queue_qi(void *This, REFIID riid, void **ppv) {
  if (!ppv) return E_POINTER;
  *ppv = NULL;
  if (!riid) return E_INVALIDARG;
  if (xnGuidEqual(riid, &XN_IID_IUnknown) ||
      xnGuidEqual(riid, &IID_IDStorageQueue) ||
      xnGuidEqual(riid, &IID_IDStorageQueue1)) {
    DsQueue *q = (DsQueue *)This;
    atomic_fetch_add_explicit(&q->refcnt, 1u, memory_order_relaxed);
    *ppv = q;
    return S_OK;
  }
  return E_NOINTERFACE;
}

static ULONG ds_queue_addref(void *This) {
  DsQueue *q = (DsQueue *)This;
  return atomic_fetch_add_explicit(&q->refcnt, 1u, memory_order_relaxed) + 1u;
}

static void ds_queue_close(void *This) {
  DsQueue *q = (DsQueue *)This;
  pthread_mutex_lock(&q->mu);
  q->closing = 1;
  // Drop any unsubmitted staged commands
  DsCmd *it = q->staged_head;
  q->staged_head = q->staged_tail = NULL;
  q->staged_count = 0;
  // Cancel any queued submitted requests not yet started
  for (DsCmd *c = q->submitted_head; c != NULL; c = c->next) {
    if (c->type == DSTORAGE_COMMAND_TYPE_REQUEST && c->state == DS_CMD_QUEUED) {
      c->cancelled = 1;
    }
  }
  pthread_cond_broadcast(&q->cv_work);
  while (q->submitted_count > 0 || q->active_workers > 0 || q->retiring) {
    pthread_cond_wait(&q->cv_idle, &q->mu);
  }
  pthread_mutex_unlock(&q->mu);

  while (it) {
    DsCmd *next = it->next;
    ds_cmd_destroy(it);
    it = next;
  }
}

static ULONG ds_queue_release(void *This) {
  DsQueue *q = (DsQueue *)This;
  ULONG prev = atomic_fetch_sub_explicit(&q->refcnt, 1u, memory_order_acq_rel);
  if (prev == 1u) {
    ds_queue_close(q);
    pthread_mutex_lock(&q->mu);
    q->shutdown = 1;
    pthread_cond_broadcast(&q->cv_work);
    pthread_mutex_unlock(&q->mu);

    for (uint32_t i = 0; i < q->num_workers; i++) {
      pthread_join(q->workers[i], NULL);
    }
    free(q->workers);
    pthread_cond_destroy(&q->cv_idle);
    pthread_cond_destroy(&q->cv_work);
    pthread_mutex_destroy(&q->mu);
    free(q);
    return 0u;
  }
  return prev - 1u;
}

static void ds_queue_enqueue_request(void *This, const DSTORAGE_REQUEST *request) {
  DsQueue *q = (DsQueue *)This;
  if (!request) return;

  DsCmd *cmd = (DsCmd *)calloc(1, sizeof(*cmd));
  if (!cmd) return;
  cmd->type = DSTORAGE_COMMAND_TYPE_REQUEST;
  cmd->state = DS_CMD_STAGED;
  cmd->req = *request;
  if (request->Name) {
    copy_cstr_bounded(cmd->req_name, sizeof(cmd->req_name), request->Name);
    cmd->req.Name = cmd->req_name;
  }
  if (request->Options.SourceType == DSTORAGE_REQUEST_SOURCE_FILE && request->Source.File.Source) {
    cmd->file_ref = (DsFile *)request->Source.File.Source;
    cmd->file_ref->v->AddRef(cmd->file_ref);
  }

  pthread_mutex_lock(&q->mu);
  if (q->closing) {
    pthread_mutex_unlock(&q->mu);
    ds_cmd_destroy(cmd);
    return;
  }
  ds_enqueue_staged_locked(q, cmd);
  pthread_mutex_unlock(&q->mu);
}

static void ds_queue_enqueue_status(void *This, IDStorageStatusArray *statusArray, UINT32 index) {
  DsQueue *q = (DsQueue *)This;
  DsCmd *cmd = (DsCmd *)calloc(1, sizeof(*cmd));
  if (!cmd) return;
  cmd->type = DSTORAGE_COMMAND_TYPE_STATUS;
  cmd->state = DS_CMD_STAGED;
  cmd->status_index = index;
  if (statusArray) {
    cmd->status_ref = (DsStatusArray *)statusArray;
    cmd->status_ref->v->AddRef(cmd->status_ref);
    if (index < cmd->status_ref->capacity) {
      atomic_store_explicit(&cmd->status_ref->entries[index].complete, 0u, memory_order_release);
      atomic_store_explicit(&cmd->status_ref->entries[index].hr, XN_E_PENDING, memory_order_release);
    }
  }

  pthread_mutex_lock(&q->mu);
  if (q->closing) {
    pthread_mutex_unlock(&q->mu);
    ds_cmd_destroy(cmd);
    return;
  }
  ds_enqueue_staged_locked(q, cmd);
  pthread_mutex_unlock(&q->mu);
}

static void ds_queue_enqueue_signal(void *This, void *fence, UINT64 value) {
  DsQueue *q = (DsQueue *)This;
  DsCmd *cmd = (DsCmd *)calloc(1, sizeof(*cmd));
  if (!cmd) return;
  cmd->type = DSTORAGE_COMMAND_TYPE_SIGNAL;
  cmd->state = DS_CMD_STAGED;
  cmd->fence = fence;
  cmd->fence_value = value;

  pthread_mutex_lock(&q->mu);
  if (q->closing) {
    pthread_mutex_unlock(&q->mu);
    ds_cmd_destroy(cmd);
    return;
  }
  ds_enqueue_staged_locked(q, cmd);
  pthread_mutex_unlock(&q->mu);
}

static void ds_queue_enqueue_set_event(void *This, HANDLE handle) {
  DsQueue *q = (DsQueue *)This;
  DsCmd *cmd = (DsCmd *)calloc(1, sizeof(*cmd));
  if (!cmd) return;
  cmd->type = DSTORAGE_COMMAND_TYPE_EVENT;
  cmd->state = DS_CMD_STAGED;
  cmd->event_handle = handle;

  pthread_mutex_lock(&q->mu);
  if (q->closing) {
    pthread_mutex_unlock(&q->mu);
    ds_cmd_destroy(cmd);
    return;
  }
  ds_enqueue_staged_locked(q, cmd);
  pthread_mutex_unlock(&q->mu);
}

static void ds_queue_submit(void *This) {
  DsQueue *q = (DsQueue *)This;
  pthread_mutex_lock(&q->mu);
  if (!q->closing && q->staged_head) {
    const uint64_t t0 = __builtin_expect(g_xn_tm_again, 0) ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
    for (DsCmd *it = q->staged_head; it != NULL; it = it->next) {
      if (__builtin_expect(g_xn_stall_on || g_xn_tm_again, 0) && it->type == DSTORAGE_COMMAND_TYPE_REQUEST) ds_fill_begin(q, it);
      it->state = (it->type == DSTORAGE_COMMAND_TYPE_REQUEST) ? DS_CMD_QUEUED : DS_CMD_DONE;
    }
    if (t0) xnTmAgainSpent(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0);
    if (q->submitted_tail) {
      q->submitted_tail->next = q->staged_head;
    } else {
      q->submitted_head = q->staged_head;
    }
    q->submitted_tail = q->staged_tail;
    q->submitted_count += q->staged_count;
    q->staged_head = q->staged_tail = NULL;
    q->staged_count = 0;
    pthread_cond_broadcast(&q->cv_work);
  }
  pthread_mutex_unlock(&q->mu);
}

static void ds_queue_cancel(void *This, UINT64 mask, UINT64 value) {
  DsQueue *q = (DsQueue *)This;
  pthread_mutex_lock(&q->mu);
  for (DsCmd *it = q->staged_head; it != NULL; it = it->next) {
    if (it->type == DSTORAGE_COMMAND_TYPE_REQUEST &&
        (it->req.CancellationTag & mask) == value) {
      it->cancelled = 1;
    }
  }
  for (DsCmd *it = q->submitted_head; it != NULL; it = it->next) {
    if (it->type == DSTORAGE_COMMAND_TYPE_REQUEST &&
        it->state == DS_CMD_QUEUED &&
        (it->req.CancellationTag & mask) == value) {
      it->cancelled = 1;
    }
  }
  pthread_mutex_unlock(&q->mu);
}

static HANDLE ds_queue_get_error_event(void *This) {
  DsQueue *q = (DsQueue *)This;
  return q->error_event;
}

static void ds_queue_retrieve_error_record(void *This, DSTORAGE_ERROR_RECORD *record) {
  DsQueue *q = (DsQueue *)This;
  if (!record) return;
  pthread_mutex_lock(&q->mu);
  *record = q->error_record;
  memset(&q->error_record, 0, sizeof(q->error_record));
  q->error_record.FirstFailure.CommandType = DSTORAGE_COMMAND_TYPE_NONE;
  pthread_mutex_unlock(&q->mu);
}

static void ds_queue_query(void *This, DSTORAGE_QUEUE_INFO *info) {
  DsQueue *q = (DsQueue *)This;
  if (!info) return;
  pthread_mutex_lock(&q->mu);
  memset(info, 0, sizeof(*info));
  info->Desc = q->desc;
  uint32_t used = q->staged_count + q->submitted_count;
  uint32_t cap = q->desc.Capacity;
  info->EmptySlotCount = (used < cap) ? (UINT16)(cap - used) : 0u;
  uint32_t auto_threshold = cap / 2u;
  info->RequestCountUntilAutoSubmit = (q->staged_count < auto_threshold)
                                          ? (UINT16)(auto_threshold - q->staged_count)
                                          : 0u;
  pthread_mutex_unlock(&q->mu);
}

static const IDStorageQueueVtbl g_ds_queue_vtbl = {
  .QueryInterface = ds_queue_qi,
  .AddRef = ds_queue_addref,
  .Release = ds_queue_release,
  .EnqueueRequest = ds_queue_enqueue_request,
  .EnqueueStatus = ds_queue_enqueue_status,
  .EnqueueSignal = ds_queue_enqueue_signal,
  .Submit = ds_queue_submit,
  .CancelRequestsWithTag = ds_queue_cancel,
  .Close = ds_queue_close,
  .GetErrorEvent = ds_queue_get_error_event,
  .RetrieveErrorRecord = ds_queue_retrieve_error_record,
  .Query = ds_queue_query,
  .EnqueueSetEvent = ds_queue_enqueue_set_event
};

// IDStorageFactory
typedef struct DsFactory {
  const IDStorageFactoryVtbl *v;
  _Atomic ULONG refcnt;
  XnDStorageHostOps ops;
  _Atomic uint32_t debug_flags;
  _Atomic uint32_t staging_bytes;
} DsFactory;

static HRESULT ds_factory_qi(void *This, REFIID riid, void **ppv) {
  if (!ppv) return E_POINTER;
  *ppv = NULL;
  if (!riid) return E_INVALIDARG;
  if (xnGuidEqual(riid, &XN_IID_IUnknown) || xnGuidEqual(riid, &IID_IDStorageFactory)) {
    DsFactory *f = (DsFactory *)This;
    atomic_fetch_add_explicit(&f->refcnt, 1u, memory_order_relaxed);
    *ppv = f;
    return S_OK;
  }
  return E_NOINTERFACE;
}

static ULONG ds_factory_addref(void *This) {
  DsFactory *f = (DsFactory *)This;
  return atomic_fetch_add_explicit(&f->refcnt, 1u, memory_order_relaxed) + 1u;
}

static ULONG ds_factory_release(void *This) {
  DsFactory *f = (DsFactory *)This;
  ULONG prev = atomic_fetch_sub_explicit(&f->refcnt, 1u, memory_order_acq_rel);
  if (prev == 1u) {
    free(f);
    return 0u;
  }
  return prev - 1u;
}

static HRESULT ds_factory_create_queue(void *This, const DSTORAGE_QUEUE_DESC *desc,
                                       REFIID riid, void **ppv) {
  DsFactory *f = (DsFactory *)This;
  if (!ppv) return E_POINTER;
  *ppv = NULL;
  if (!desc || !riid) return E_INVALIDARG;
  if (!xnGuidEqual(riid, &XN_IID_IUnknown) &&
      !xnGuidEqual(riid, &IID_IDStorageQueue) &&
      !xnGuidEqual(riid, &IID_IDStorageQueue1)) {
    return E_NOINTERFACE;
  }
  if (desc->Capacity < DSTORAGE_MIN_QUEUE_CAPACITY ||
      desc->Capacity > DSTORAGE_MAX_QUEUE_CAPACITY) {
    return E_DSTORAGE_INVALIDQUEUEDEPTH;
  }
  if (desc->Priority < DSTORAGE_PRIORITY_FIRST || desc->Priority > DSTORAGE_PRIORITY_LAST) {
    return E_DSTORAGE_INVALIDPRIORITY;
  }
  if (desc->SourceType != DSTORAGE_REQUEST_SOURCE_FILE &&
      desc->SourceType != DSTORAGE_REQUEST_SOURCE_MEMORY) {
    return E_INVALIDARG;
  }

  DsQueue *q = (DsQueue *)calloc(1, sizeof(*q));
  if (!q) return E_OUTOFMEMORY;
  q->v = &g_ds_queue_vtbl;
  atomic_init(&q->refcnt, 1u);
  q->desc = *desc;
  copy_cstr_bounded(q->name, sizeof(q->name), desc->Name);
  q->desc.Name = q->name[0] ? q->name : NULL;
  q->ops = f->ops;
  q->batch_hr = S_OK;
  q->error_record.FirstFailure.CommandType = DSTORAGE_COMMAND_TYPE_NONE;
  q->error_event = &q->error_event_sentinel;

  pthread_mutex_init(&q->mu, NULL);
  pthread_cond_init(&q->cv_work, NULL);
  pthread_cond_init(&q->cv_idle, NULL);

  uint32_t nw = f->ops.worker_threads;
  if (nw == 0) {
    pthread_mutex_lock(&g_ds_cfg_mu);
    nw = (g_ds_cfg.NumSubmitThreads > 0) ? g_ds_cfg.NumSubmitThreads : 4u;
    pthread_mutex_unlock(&g_ds_cfg_mu);
  }
  if (nw > 16u) nw = 16u;
  q->num_workers = nw;
  q->workers = (pthread_t *)calloc(nw, sizeof(pthread_t));
  if (!q->workers) {
    pthread_cond_destroy(&q->cv_idle);
    pthread_cond_destroy(&q->cv_work);
    pthread_mutex_destroy(&q->mu);
    free(q);
    return E_OUTOFMEMORY;
  }

  for (uint32_t i = 0; i < nw; i++) {
    if (pthread_create(&q->workers[i], NULL, ds_worker_main, q) != 0) {
      pthread_mutex_lock(&q->mu);
      q->shutdown = 1;
      pthread_cond_broadcast(&q->cv_work);
      pthread_mutex_unlock(&q->mu);
      for (uint32_t j = 0; j < i; j++) {
        pthread_join(q->workers[j], NULL);
      }
      free(q->workers);
      pthread_cond_destroy(&q->cv_idle);
      pthread_cond_destroy(&q->cv_work);
      pthread_mutex_destroy(&q->mu);
      free(q);
      return E_OUTOFMEMORY;
    }
  }

  *ppv = q;
  return S_OK;
}

static HRESULT ds_factory_open_file(void *This, const WCHAR *path, REFIID riid, void **ppv) {
  DsFactory *f = (DsFactory *)This;
  if (!ppv) return E_POINTER;
  *ppv = NULL;
  if (!path || !riid) return E_INVALIDARG;
  if (!xnGuidEqual(riid, &XN_IID_IUnknown) && !xnGuidEqual(riid, &IID_IDStorageFile)) {
    return E_NOINTERFACE;
  }

  char host_path[1024];
  if (f->ops.resolve_path) {
    if (f->ops.resolve_path(f->ops.ctx, path, host_path, sizeof(host_path)) != 0) {
      return XN_HRESULT_FROM_WIN32(XN_ERROR_FILE_NOT_FOUND);
    }
  } else {
    char rel[768];
    wchar_to_utf8(path, rel, sizeof(rel));
    if (f->ops.root_dir && f->ops.root_dir[0] != '\0' && rel[0] != '/') {
      snprintf(host_path, sizeof(host_path), "%s/%s", f->ops.root_dir, rel);
    } else {
      copy_cstr_bounded(host_path, sizeof(host_path), rel);
    }
  }

  int fd = open(host_path, O_RDONLY);
  if (fd < 0) {
    return errno_to_hr(errno);
  }

  DsFile *file = (DsFile *)calloc(1, sizeof(*file));
  if (!file) {
    close(fd);
    return E_OUTOFMEMORY;
  }
  file->v = &g_ds_file_vtbl;
  atomic_init(&file->refcnt, 1u);
  file->fd = fd;
  atomic_init(&file->closed, 0);
  copy_wstr_bounded(file->filename, 260, path);

  *ppv = file;
  return S_OK;
}

static HRESULT ds_factory_create_status_array(void *This, UINT32 capacity, const char *name,
                                              REFIID riid, void **ppv) {
  (void)This;
  if (!ppv) return E_POINTER;
  *ppv = NULL;
  if (capacity == 0 || !riid) return E_INVALIDARG;
  if (!xnGuidEqual(riid, &XN_IID_IUnknown) && !xnGuidEqual(riid, &IID_IDStorageStatusArray)) {
    return E_NOINTERFACE;
  }

  DsStatusArray *s = (DsStatusArray *)calloc(1, sizeof(*s));
  if (!s) return E_OUTOFMEMORY;
  s->entries = (DsStatusEntry *)calloc(capacity, sizeof(DsStatusEntry));
  if (!s->entries) {
    free(s);
    return E_OUTOFMEMORY;
  }
  s->v = &g_ds_status_vtbl;
  atomic_init(&s->refcnt, 1u);
  s->capacity = capacity;
  copy_cstr_bounded(s->name, sizeof(s->name), name);
  for (UINT32 i = 0; i < capacity; i++) {
    atomic_init(&s->entries[i].complete, 1u);
    atomic_init(&s->entries[i].hr, S_OK);
  }
  *ppv = s;
  return S_OK;
}

static void ds_factory_set_debug_flags(void *This, UINT32 flags) {
  DsFactory *f = (DsFactory *)This;
  atomic_store_explicit(&f->debug_flags, flags, memory_order_relaxed);
}

static HRESULT ds_factory_set_staging_size(void *This, UINT32 size) {
  DsFactory *f = (DsFactory *)This;
  if (size == 0) return E_INVALIDARG;
  atomic_store_explicit(&f->staging_bytes, size, memory_order_relaxed);
  return S_OK;
}

static const IDStorageFactoryVtbl g_ds_factory_vtbl = {
  .QueryInterface = ds_factory_qi,
  .AddRef = ds_factory_addref,
  .Release = ds_factory_release,
  .CreateQueue = ds_factory_create_queue,
  .OpenFile = ds_factory_open_file,
  .CreateStatusArray = ds_factory_create_status_array,
  .SetDebugFlags = ds_factory_set_debug_flags,
  .SetStagingBufferSize = ds_factory_set_staging_size
};

// Public Factory Constructors & xcrdapi.dll Entry Points
HRESULT xnativeDStorageCreateFactory(const XnDStorageHostOps *ops, REFIID riid, void **ppv) {
  if (!ppv) return E_POINTER;
  *ppv = NULL;
  if (!riid) return E_INVALIDARG;
  if (!xnGuidEqual(riid, &XN_IID_IUnknown) && !xnGuidEqual(riid, &IID_IDStorageFactory)) {
    return E_NOINTERFACE;
  }

  DsFactory *f = (DsFactory *)calloc(1, sizeof(*f));
  if (!f) return E_OUTOFMEMORY;
  f->v = &g_ds_factory_vtbl;
  atomic_init(&f->refcnt, 1u);
  if (ops) {
    f->ops = *ops;
  }
  atomic_init(&f->debug_flags, DSTORAGE_DEBUG_NONE);
  atomic_init(&f->staging_bytes, DSTORAGE_DEFAULT_STAGING_BUFFER_SIZE);

  *ppv = f;
  return S_OK;
}

void xnativeDStorageSetDefaultHostOps(const XnDStorageHostOps *ops) {
  pthread_mutex_lock(&g_ds_cfg_mu);
  if (ops) {
    g_ds_default_ops = *ops;
    g_ds_default_ops_set = 1;
  } else {
    memset(&g_ds_default_ops, 0, sizeof(g_ds_default_ops));
    g_ds_default_ops_set = 0;
  }
  pthread_mutex_unlock(&g_ds_cfg_mu);
}

void xnativeDStorageClearDefaultHostOps(void *ctx) {
  pthread_mutex_lock(&g_ds_cfg_mu);
  if (g_ds_default_ops.ctx == ctx) {
    memset(&g_ds_default_ops, 0, sizeof(g_ds_default_ops));
    g_ds_default_ops_set = 0;
  }
  pthread_mutex_unlock(&g_ds_cfg_mu);
}

HRESULT DStorageSetConfiguration(const DSTORAGE_CONFIGURATION *configuration) {
  if (!configuration) return E_INVALIDARG;
  pthread_mutex_lock(&g_ds_cfg_mu);
  g_ds_cfg = *configuration;
  pthread_mutex_unlock(&g_ds_cfg_mu);
  return S_OK;
}

HRESULT DStorageGetFactory(REFIID riid, void **ppv) {
  XnDStorageHostOps ops;
  pthread_mutex_lock(&g_ds_cfg_mu);
  int has_ops = g_ds_default_ops_set;
  ops = g_ds_default_ops;
  pthread_mutex_unlock(&g_ds_cfg_mu);
  return xnativeDStorageCreateFactory(has_ops ? &ops : NULL, riid, ppv);
}
