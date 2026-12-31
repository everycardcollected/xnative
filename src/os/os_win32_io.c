// Win32 file I/O, UTF-16 path virtualization, the handle table, and the kqueue worker pool for OVERLAPPED async I/O.

#define _DARWIN_C_SOURCE 1
#include "os_win32_internal.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/event.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static _Thread_local OS_DWORD tls_last_error = OS_ERROR_SUCCESS;

OS_DWORD osGetLastError(void) { return tls_last_error; }
void osSetLastError(OS_DWORD err) { tls_last_error = err; }

static OS_DWORD errno_to_win32(int e) {
  switch (e) {
    case 0: return OS_ERROR_SUCCESS;
    case ENOENT: return OS_ERROR_FILE_NOT_FOUND;
    case ENOTDIR: return OS_ERROR_PATH_NOT_FOUND;
    case EACCES:
    case EPERM: return OS_ERROR_ACCESS_DENIED;
    case EEXIST: return OS_ERROR_FILE_EXISTS;
    case EMFILE:
    case ENFILE: return OS_ERROR_TOO_MANY_OPEN_FILES;
    case ENOMEM: return OS_ERROR_NOT_ENOUGH_MEMORY;
    case EBADF: return OS_ERROR_INVALID_HANDLE;
    case ENOTEMPTY: return OS_ERROR_DIR_NOT_EMPTY;
    case EINVAL: return OS_ERROR_INVALID_PARAMETER;
    case ENOTSUP: return OS_ERROR_NOT_SUPPORTED;
    case EISDIR:
    case EROFS: return OS_ERROR_ACCESS_DENIED;
    case ENOSPC:
    case EDQUOT: return OS_ERROR_DISK_FULL;
    case EFBIG: return OS_ERROR_FILE_TOO_LARGE;
    case ENAMETOOLONG: return OS_ERROR_FILENAME_EXCED_RANGE;
    case EXDEV: return OS_ERROR_NOT_SAME_DEVICE;
    case EIO: return OS_ERROR_IO_DEVICE;
    default: return OS_ERROR_GEN_FAILURE;
  }
}

// FILETIME / POSIX timespec conversion
// Windows FILETIME epoch: Jan 1, 1601; Unix epoch: Jan 1, 1970 (11644473600 seconds difference).
#define OS_FILETIME_UNIX_DIFF_100NS 116444736000000000ull

static OsFileTime timespec_to_filetime(struct timespec ts) {
  uint64_t ticks = OS_FILETIME_UNIX_DIFF_100NS +
                   (uint64_t)ts.tv_sec * 10000000ull +
                   (uint64_t)(ts.tv_nsec / 100);
  OsFileTime ft;
  ft.dwLowDateTime = (OS_DWORD)(ticks & 0xFFFFFFFFu);
  ft.dwHighDateTime = (OS_DWORD)(ticks >> 32);
  return ft;
}

static struct timespec filetime_to_timespec(const OsFileTime *ft) {
  uint64_t ticks = ((uint64_t)ft->dwHighDateTime << 32) | ft->dwLowDateTime;
  struct timespec ts = {0, 0};
  if (ticks >= OS_FILETIME_UNIX_DIFF_100NS) {
    uint64_t rel = ticks - OS_FILETIME_UNIX_DIFF_100NS;
    ts.tv_sec = (time_t)(rel / 10000000ull);
    ts.tv_nsec = (long)((rel % 10000000ull) * 100ull);
  }
  return ts;
}

static OS_DWORD stat_to_win_attrs(const struct stat *st) {
  OS_DWORD a = 0;
  if (S_ISDIR(st->st_mode)) a |= OS_FILE_ATTRIBUTE_DIRECTORY;
  else a |= OS_FILE_ATTRIBUTE_ARCHIVE;
  if ((st->st_mode & 0222) == 0) a |= OS_FILE_ATTRIBUTE_READONLY;
  return a ? a : OS_FILE_ATTRIBUTE_NORMAL;
}

// UTF-16 <-> UTF-8 Conversion
int osMultiByteToWideChar(uint32_t codepage, uint32_t flags, const char *src, int src_len,
                          OS_WCHAR *dst, int dst_len) {
  (void)codepage;
  (void)flags;
  if (!src) { osSetLastError(OS_ERROR_INVALID_PARAMETER); return 0; }
  size_t slen = (src_len < 0) ? (strlen(src) + 1) : (size_t)src_len;
  int out = 0;
  size_t i = 0;
  while (i < slen) {
    uint8_t c = (uint8_t)src[i];
    uint32_t cp = 0;
    if (c < 0x80u) {
      cp = c;
      i += 1;
    } else if ((c & 0xE0u) == 0xC0u && i + 1 < slen) {
      cp = ((uint32_t)(c & 0x1Fu) << 6) | (uint32_t)((uint8_t)src[i + 1] & 0x3Fu);
      i += 2;
    } else if ((c & 0xF0u) == 0xE0u && i + 2 < slen) {
      cp = ((uint32_t)(c & 0x0Fu) << 12) |
           ((uint32_t)((uint8_t)src[i + 1] & 0x3Fu) << 6) |
           (uint32_t)((uint8_t)src[i + 2] & 0x3Fu);
      i += 3;
    } else if ((c & 0xF8u) == 0xF0u && i + 3 < slen) {
      cp = ((uint32_t)(c & 0x07u) << 18) |
           ((uint32_t)((uint8_t)src[i + 1] & 0x3Fu) << 12) |
           ((uint32_t)((uint8_t)src[i + 2] & 0x3Fu) << 6) |
           (uint32_t)((uint8_t)src[i + 3] & 0x3Fu);
      i += 4;
    } else {
      cp = 0xFFFDu;
      i += 1;
    }

    if (cp <= 0xFFFFu) {
      if (dst_len > 0) {
        if (out >= dst_len) { osSetLastError(OS_ERROR_INSUFFICIENT_BUFFER); return 0; }
        dst[out] = (OS_WCHAR)cp;
      }
      out += 1;
    } else {
      cp -= 0x10000u;
      if (dst_len > 0) {
        if (out + 1 >= dst_len) { osSetLastError(OS_ERROR_INSUFFICIENT_BUFFER); return 0; }
        dst[out] = (OS_WCHAR)(0xD800u + (cp >> 10));
        dst[out + 1] = (OS_WCHAR)(0xDC00u + (cp & 0x3FFu));
      }
      out += 2;
    }
  }
  return out;
}

int osWideCharToMultiByte(uint32_t codepage, uint32_t flags, const OS_WCHAR *src, int src_len,
                          char *dst, int dst_len) {
  (void)codepage;
  (void)flags;
  if (!src) { osSetLastError(OS_ERROR_INVALID_PARAMETER); return 0; }
  size_t slen = 0;
  if (src_len < 0) {
    while (src[slen] != 0) slen++;
    slen++; // Include NUL
  } else {
    slen = (size_t)src_len;
  }

  int out = 0;
  size_t i = 0;
  while (i < slen) {
    uint32_t cp = src[i++];
    if (cp >= 0xD800u && cp <= 0xDBFFu && i < slen && src[i] >= 0xDC00u && src[i] <= 0xDFFFu) {
      uint32_t lo = src[i++];
      cp = 0x10000u + (((cp - 0xD800u) << 10) | (lo - 0xDC00u));
    }
    uint8_t tmp[4];
    int n = 0;
    if (cp < 0x80u) {
      tmp[0] = (uint8_t)cp; n = 1;
    } else if (cp < 0x800u) {
      tmp[0] = (uint8_t)(0xC0u | (cp >> 6));
      tmp[1] = (uint8_t)(0x80u | (cp & 0x3Fu));
      n = 2;
    } else if (cp < 0x10000u) {
      tmp[0] = (uint8_t)(0xE0u | (cp >> 12));
      tmp[1] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
      tmp[2] = (uint8_t)(0x80u | (cp & 0x3Fu));
      n = 3;
    } else {
      tmp[0] = (uint8_t)(0xF0u | (cp >> 18));
      tmp[1] = (uint8_t)(0x80u | ((cp >> 12) & 0x3Fu));
      tmp[2] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
      tmp[3] = (uint8_t)(0x80u | (cp & 0x3Fu));
      n = 4;
    }
    if (dst_len > 0) {
      if (out + n > dst_len) { osSetLastError(OS_ERROR_INSUFFICIENT_BUFFER); return 0; }
      memcpy(dst + out, tmp, (size_t)n);
    }
    out += n;
  }
  return out;
}

int osWcsCmp(const OS_WCHAR *a, const OS_WCHAR *b) {
  if (!a || !b) return (a == b) ? 0 : (a ? 1 : -1);
  while (*a && *a == *b) { a++; b++; }
  return (int)*a - (int)*b;
}

// UTF-16 Path Virtualization (console G:\, T:\, D:\, C:\, \\?\G:\, case-insensitive, sandboxed)
static const char *vfs_drive_root(const OsWin32Runtime *rt, char letter) {
  char u = (char)toupper((unsigned char)letter);
  switch (u) {
    case 'G': return rt->drive_g[0] ? rt->drive_g : NULL;
    case 'T': return rt->drive_t[0] ? rt->drive_t : NULL;
    case 'D': return rt->drive_d[0] ? rt->drive_d : NULL;
    case 'C': return rt->drive_c[0] ? rt->drive_c : NULL;
    default:  return NULL;
  }
}

int osVfsResolveA(OsWin32Runtime *rt, const char *utf8_path, int must_exist,
                  char *host_out, size_t host_cap) {
  if (!rt || !utf8_path || !host_out || host_cap < 4) {
    osSetLastError(OS_ERROR_INVALID_PARAMETER);
    return 0;
  }

  const char *p = utf8_path;
  // Strip extended-length prefix \\?\ or \\.\ (or //?/ or //./)
  if ((p[0] == '\\' || p[0] == '/') && (p[1] == '\\' || p[1] == '/') &&
      (p[2] == '?' || p[2] == '.') && (p[3] == '\\' || p[3] == '/')) {
    p += 4;
  }

  char drive = 'G'; // Default drive for relative paths
  if (isalpha((unsigned char)p[0]) && p[1] == ':') {
    drive = p[0];
    p += 2;
  } else if (p[0] == '\\' || p[0] == '/') {
    // Reject UNC or root-escape paths without mapped drive
    if (p[1] == '\\' || p[1] == '/') {
      osSetLastError(OS_ERROR_ACCESS_DENIED);
      return 0;
    }
  }

  const char *root = vfs_drive_root(rt, drive);
  if (!root) {
    osSetLastError(OS_ERROR_PATH_NOT_FOUND);
    return 0;
  }

  // Split the path into normalized components; going above the root is refused.
  char comps[64][256];
  size_t ncomps = 0;

  while (*p) {
    while (*p == '\\' || *p == '/') p++;
    if (!*p) break;
    const char *start = p;
    while (*p && *p != '\\' && *p != '/') p++;
    size_t clen = (size_t)(p - start);
    if (clen == 0 || (clen == 1 && start[0] == '.')) continue;
    if (clen == 2 && start[0] == '.' && start[1] == '.') {
      if (ncomps == 0) {
        // tries to leave the sandbox root (e.g. G:\..\..\etc\passwd)
        osSetLastError(OS_ERROR_ACCESS_DENIED);
        return 0;
      }
      ncomps--;
      continue;
    }
    if (clen >= sizeof(comps[0]) || ncomps >= 64) {
      osSetLastError(OS_ERROR_INVALID_NAME);
      return 0;
    }
    memcpy(comps[ncomps], start, clen);
    comps[ncomps][clen] = '\0';
    ncomps++;
  }

  // Walk component by component from `root` with case-insensitive fallback on host FS.
  char cur[OS_WIN32_PATH_MAX];
  if (strlen(root) >= sizeof(cur)) {
    osSetLastError(OS_ERROR_INVALID_NAME);
    return 0;
  }
  strcpy(cur, root);

  for (size_t i = 0; i < ncomps; i++) {
    char candidate[OS_WIN32_PATH_MAX];
    int n = snprintf(candidate, sizeof(candidate), "%s/%s", cur, comps[i]);
    if (n < 0 || (size_t)n >= sizeof(candidate)) {
      osSetLastError(OS_ERROR_INVALID_NAME);
      return 0;
    }

    struct stat st;
    if (lstat(candidate, &st) == 0) {
      // Security check: if symlink, ensure realpath stays inside sandbox `root`.
      if (S_ISLNK(st.st_mode)) {
        char rp[PATH_MAX];
        if (!realpath(candidate, rp) || strncmp(rp, root, strlen(root)) != 0) {
          osSetLastError(OS_ERROR_ACCESS_DENIED);
          return 0;
        }
      }
      strcpy(cur, candidate);
      continue;
    }

    // Exact match failed -> case-insensitive scan of directory `cur`.
    DIR *dir = opendir(cur);
    int matched = 0;
    if (dir) {
      struct dirent *de;
      while ((de = readdir(dir)) != NULL) {
        if (strcasecmp(de->d_name, comps[i]) == 0) {
          n = snprintf(candidate, sizeof(candidate), "%s/%s", cur, de->d_name);
          if (n > 0 && (size_t)n < sizeof(candidate)) {
            if (lstat(candidate, &st) == 0 && S_ISLNK(st.st_mode)) {
              char rp[PATH_MAX];
              if (!realpath(candidate, rp) || strncmp(rp, root, strlen(root)) != 0) {
                closedir(dir);
                osSetLastError(OS_ERROR_ACCESS_DENIED);
                return 0;
              }
            }
            strcpy(cur, candidate);
            matched = 1;
          }
          break;
        }
      }
      closedir(dir);
    }

    if (!matched) {
      if (i + 1 < ncomps) {
        // Intermediate directory missing
        osSetLastError(OS_ERROR_PATH_NOT_FOUND);
        return 0;
      }
      if (must_exist) {
        osSetLastError(OS_ERROR_FILE_NOT_FOUND);
        return 0;
      }
      // Creating a new leaf file/dir in an existing parent directory.
      n = snprintf(candidate, sizeof(candidate), "%s/%s", cur, comps[i]);
      if (n < 0 || (size_t)n >= sizeof(candidate)) {
        osSetLastError(OS_ERROR_INVALID_NAME);
        return 0;
      }
      strcpy(cur, candidate);
    }
  }

  // Final sandbox prefix check.
  size_t rlen = strlen(root);
  if (strncmp(cur, root, rlen) != 0 || (cur[rlen] != '\0' && cur[rlen] != '/')) {
    osSetLastError(OS_ERROR_ACCESS_DENIED);
    return 0;
  }

  if (strlen(cur) + 1 > host_cap) {
    osSetLastError(OS_ERROR_INSUFFICIENT_BUFFER);
    return 0;
  }
  strcpy(host_out, cur);
  return 1;
}

int osVfsResolveW(OsWin32Runtime *rt, const OS_WCHAR *win_path, int must_exist,
                  char *host_out, size_t host_cap) {
  if (!win_path) { osSetLastError(OS_ERROR_INVALID_PARAMETER); return 0; }
  char utf8[OS_WIN32_PATH_MAX];
  int n = osWideCharToMultiByte(65001, 0, win_path, -1, utf8, (int)sizeof(utf8));
  if (n <= 0) return 0;
  return osVfsResolveA(rt, utf8, must_exist, host_out, host_cap);
}

// Unified Refcounted Handle Table
OS_HANDLE osHandleAlloc(OsWin32Runtime *rt, OsKernelObj *obj) {
  if (!rt || !obj) return OS_INVALID_HANDLE_VALUE;
  pthread_mutex_lock(&rt->handle_lock);
  for (uint32_t k = 0; k < OS_WIN32_MAX_HANDLES; k++) {
    uint32_t idx = (rt->next_slot_hint + k) % OS_WIN32_MAX_HANDLES;
    if (rt->handles[idx].obj == NULL) {
      uint32_t gen = rt->handles[idx].gen;
      if (gen == 0 || gen >= 0xFFFEu) gen = 1;
      rt->handles[idx].gen = gen;
      rt->handles[idx].obj = obj;
      rt->next_slot_hint = (idx + 1u) % OS_WIN32_MAX_HANDLES;
      OS_HANDLE h = ((uint64_t)gen << 16) | (uint64_t)(idx + 1u);
      pthread_mutex_unlock(&rt->handle_lock);
      return h;
    }
  }
  pthread_mutex_unlock(&rt->handle_lock);
  osSetLastError(OS_ERROR_TOO_MANY_OPEN_FILES);
  return OS_INVALID_HANDLE_VALUE;
}

OsKernelObj *osHandleAcquire(OsWin32Runtime *rt, OS_HANDLE h, OsHandleType req_type) {
  if (!rt || h == 0 || h == OS_INVALID_HANDLE_VALUE || h == OS_CURRENT_THREAD_HANDLE) {
    osSetLastError(OS_ERROR_INVALID_HANDLE);
    return NULL;
  }
  uint32_t idx_plus_1 = (uint32_t)(h & 0xFFFFu);
  uint32_t gen = (uint32_t)((h >> 16) & 0xFFFFu);
  if (idx_plus_1 == 0 || idx_plus_1 > OS_WIN32_MAX_HANDLES || (h >> 32) != 0) {
    osSetLastError(OS_ERROR_INVALID_HANDLE);
    return NULL;
  }
  uint32_t idx = idx_plus_1 - 1u;
  pthread_mutex_lock(&rt->handle_lock);
  OsHandleSlot *slot = &rt->handles[idx];
  OsKernelObj *obj = slot->obj;
  if (!obj || slot->gen != gen || (req_type != OS_HT_NONE && obj->type != req_type)) {
    pthread_mutex_unlock(&rt->handle_lock);
    osSetLastError(OS_ERROR_INVALID_HANDLE);
    return NULL;
  }
  obj->refcount++;
  pthread_mutex_unlock(&rt->handle_lock);
  return obj;
}

int osObjTryRetain(OsWin32Runtime *rt, OsKernelObj *obj) {
  if (!rt || !obj) return 0;
  pthread_mutex_lock(&rt->handle_lock);
  const int alive = obj->refcount > 0;
  if (alive) obj->refcount++;
  pthread_mutex_unlock(&rt->handle_lock);
  return alive;
}

void osObjRelease(OsWin32Runtime *rt, OsKernelObj *obj) {
  if (!rt || !obj) return;
  int do_free = 0;
  pthread_mutex_lock(&rt->handle_lock);
  if (obj->refcount > 0) {
    obj->refcount--;
    if (obj->refcount == 0) do_free = 1;
  }
  pthread_mutex_unlock(&rt->handle_lock);
  if (do_free && obj->destroy) {
    obj->destroy(rt, obj);
  }
}

OS_BOOL osCloseHandle(OsWin32Runtime *rt, OS_HANDLE h) {
  if (!rt || h == 0 || h == OS_INVALID_HANDLE_VALUE) {
    osSetLastError(OS_ERROR_INVALID_HANDLE);
    return 0;
  }
  uint32_t idx_plus_1 = (uint32_t)(h & 0xFFFFu);
  uint32_t gen = (uint32_t)((h >> 16) & 0xFFFFu);
  if (idx_plus_1 == 0 || idx_plus_1 > OS_WIN32_MAX_HANDLES || (h >> 32) != 0) {
    osSetLastError(OS_ERROR_INVALID_HANDLE);
    return 0;
  }
  uint32_t idx = idx_plus_1 - 1u;

  pthread_mutex_lock(&rt->handle_lock);
  OsHandleSlot *slot = &rt->handles[idx];
  OsKernelObj *obj = slot->obj;
  if (!obj || slot->gen != gen) {
    pthread_mutex_unlock(&rt->handle_lock);
    osSetLastError(OS_ERROR_INVALID_HANDLE);
    return 0;
  }
  slot->obj = NULL;
  slot->gen = (slot->gen >= 0xFFFEu) ? 1u : (slot->gen + 1u);
  int do_free = 0;
  if (obj->refcount > 0) {
    obj->refcount--;
    if (obj->refcount == 0) do_free = 1;
  }
  pthread_mutex_unlock(&rt->handle_lock);

  if (do_free && obj->destroy) {
    obj->destroy(rt, obj);
  }
  return 1;
}

// Async OVERLAPPED I/O kqueue Worker Pool
struct OsAsyncIoReq {
  OsFileObj *file; // Holds 1 ref until complete
  int is_write;
  void *buf;
  OS_DWORD nbytes;
  uint64_t offset;
  OsOverlapped *ov;
  OS_HANDLE event_handle;
  int cancelled;
  struct OsAsyncIoReq *next;
};

#define OS_AIO_WAKE_IDENT 0x41494F31u
#define OS_AIO_QUIT_IDENT 0x41494F51u

static void aio_wake(OsWin32Runtime *rt) {
  if (rt->aio_kq < 0) return;
  struct kevent ev;
  EV_SET(&ev, OS_AIO_WAKE_IDENT, EVFILT_USER, 0, NOTE_TRIGGER, 0, NULL);
  (void)kevent(rt->aio_kq, &ev, 1, NULL, 0, NULL);
}

static void aio_signal_quit(OsWin32Runtime *rt) {
  if (rt->aio_kq < 0) return;
  struct kevent ev;
  EV_SET(&ev, OS_AIO_QUIT_IDENT, EVFILT_USER, 0, NOTE_TRIGGER, 0, NULL);
  (void)kevent(rt->aio_kq, &ev, 1, NULL, 0, NULL);
}

static void aio_complete(OsWin32Runtime *rt, OsAsyncIoReq *req, uint64_t status, uint64_t xfer) {
  pthread_mutex_lock(&rt->aio_lock);
  req->ov->InternalHigh = xfer;
  req->ov->Internal = status;
  pthread_cond_broadcast(&rt->aio_done_cond);
  pthread_mutex_unlock(&rt->aio_lock);

  // Signal the file object & optional hEvent.
  pthread_mutex_lock(&rt->wait_lock);
  osWaitStampLocked(&req->file->base);
  req->file->io_signaled = 1;
  osWaitWakeAllLocked(&req->file->base);
  pthread_mutex_unlock(&rt->wait_lock);

  if (req->event_handle != 0 && req->event_handle != OS_INVALID_HANDLE_VALUE) {
    (void)osSetEvent(rt, req->event_handle);
  }
  osObjRelease(rt, &req->file->base);
  free(req);
}

static void *aio_worker_main(void *arg) {
  OsWin32Runtime *rt = (OsWin32Runtime *)arg;
  for (;;) {
    OsAsyncIoReq *req = NULL;
    pthread_mutex_lock(&rt->aio_lock);
    while (!rt->aio_head && !rt->aio_shutdown) {
      pthread_mutex_unlock(&rt->aio_lock);
      struct kevent out;
      (void)kevent(rt->aio_kq, NULL, 0, &out, 1, NULL);
      pthread_mutex_lock(&rt->aio_lock);
    }
    if (rt->aio_head) {
      req = rt->aio_head;
      rt->aio_head = req->next;
      if (!rt->aio_head) rt->aio_tail = NULL;
      else aio_wake(rt);
    } else if (rt->aio_shutdown) {
      pthread_mutex_unlock(&rt->aio_lock);
      break;
    }
    int is_cancelled = req->cancelled;
    pthread_mutex_unlock(&rt->aio_lock);

    if (is_cancelled) {
      aio_complete(rt, req, OS_STATUS_CANCELLED, 0);
      continue;
    }

    ssize_t n = 0;
    if (req->is_write) {
      n = pwrite(req->file->fd, req->buf, req->nbytes, (off_t)req->offset);
    } else {
      n = pread(req->file->fd, req->buf, req->nbytes, (off_t)req->offset);
    }
    if (n < 0) {
      aio_complete(rt, req, 0xC0070000ull | (uint64_t)errno_to_win32(errno)   /* a Win32 error inside a status */, 0);
    } else {
      aio_complete(rt, req, 0 /* STATUS_SUCCESS */, (uint64_t)n);
    }
  }
  return NULL;
}

static void aio_init(OsWin32Runtime *rt, uint32_t nworkers) {
  if (nworkers == 0) nworkers = 2;
  rt->aio_kq = kqueue();
  if (rt->aio_kq >= 0) {
    struct kevent ev[2];
    EV_SET(&ev[0], OS_AIO_WAKE_IDENT, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, NULL);
    EV_SET(&ev[1], OS_AIO_QUIT_IDENT, EVFILT_USER, EV_ADD | EV_ENABLE, 0, 0, NULL);
    (void)kevent(rt->aio_kq, ev, 2, NULL, 0, NULL);
  }
  pthread_mutex_init(&rt->aio_lock, NULL);
  pthread_cond_init(&rt->aio_done_cond, NULL);
  rt->aio_nworkers = nworkers;
  rt->aio_workers = (pthread_t *)calloc(nworkers, sizeof(pthread_t));
  for (uint32_t i = 0; i < nworkers; i++) {
    pthread_create(&rt->aio_workers[i], NULL, aio_worker_main, rt);
  }
}

static void aio_shutdown(OsWin32Runtime *rt) {
  pthread_mutex_lock(&rt->aio_lock);
  rt->aio_shutdown = 1;
  pthread_mutex_unlock(&rt->aio_lock);

  // Level-triggered QUIT ident wakes every worker reliably with zero coalescing loss.
  aio_signal_quit(rt);
  for (uint32_t i = 0; i < rt->aio_nworkers; i++) {
    pthread_join(rt->aio_workers[i], NULL);
  }
  free(rt->aio_workers);
  rt->aio_workers = NULL;
  if (rt->aio_kq >= 0) {
    close(rt->aio_kq);
    rt->aio_kq = -1;
  }
  pthread_cond_destroy(&rt->aio_done_cond);
  pthread_mutex_destroy(&rt->aio_lock);
}

// Runtime Creation / Teardown
static void canonicalize_root(const char *src, char *dst, size_t cap) {
  dst[0] = '\0';
  if (!src || !src[0]) return;
  char rp[PATH_MAX];
  if (realpath(src, rp) && strlen(rp) < cap) {
    strcpy(dst, rp);
  } else if (strlen(src) < cap) {
    strcpy(dst, src);
  }
  size_t len = strlen(dst);
  while (len > 1 && dst[len - 1] == '/') dst[--len] = '\0';
}

OsWin32Runtime *osWin32Create(const OsWin32Config *cfg) {
  OsWin32Runtime *rt = (OsWin32Runtime *)calloc(1, sizeof(*rt));
  if (!rt) return NULL;
  rt->aio_kq = -1;

  if (cfg) {
    canonicalize_root(cfg->drive_g_root, rt->drive_g, sizeof(rt->drive_g));
    canonicalize_root(cfg->drive_t_root, rt->drive_t, sizeof(rt->drive_t));
    canonicalize_root(cfg->drive_d_root, rt->drive_d, sizeof(rt->drive_d));
    canonicalize_root(cfg->drive_c_root, rt->drive_c, sizeof(rt->drive_c));
    rt->space = cfg->space;
    rt->tls_reg = cfg->tls_reg;
    rt->default_tp_workers = cfg->tp_workers ? cfg->tp_workers : 4u;
  } else {
    rt->default_tp_workers = 4u;
  }

  pthread_mutex_init(&rt->space_lock, NULL);
  pthread_mutex_init(&rt->handle_lock, NULL);
  pthread_mutex_init(&rt->wait_lock, NULL);
  pthread_cond_init(&rt->timer_cond, NULL);
  pthread_mutex_init(&rt->thread_list_lock, NULL);
  pthread_cond_init(&rt->live_threads_cv, NULL);
  rt->next_tid = 1000u;

  aio_init(rt, cfg ? cfg->io_workers : 2u);
  osWin32ThreadSubsystemInit(rt);
  return rt;
}

void osWin32Destroy(OsWin32Runtime *rt) {
  if (!rt) return;

  // Shutdown async I/O workers first (draining any pending OVERLAPPED jobs).
  aio_shutdown(rt);

  // Shutdown threadpool & timer thread.
  osWin32ThreadSubsystemShutdown(rt);

  // Close any remaining open handles cleanly.
  for (uint32_t i = 0; i < OS_WIN32_MAX_HANDLES; i++) {
    OsKernelObj *obj = NULL;
    pthread_mutex_lock(&rt->handle_lock);
    obj = rt->handles[i].obj;
    rt->handles[i].obj = NULL;
    pthread_mutex_unlock(&rt->handle_lock);
    if (obj) osObjRelease(rt, obj);
  }

  pthread_cond_destroy(&rt->live_threads_cv);
  pthread_mutex_destroy(&rt->thread_list_lock);
  pthread_cond_destroy(&rt->timer_cond);
  pthread_mutex_destroy(&rt->wait_lock);
  pthread_mutex_destroy(&rt->handle_lock);
  pthread_mutex_destroy(&rt->space_lock);
  free(rt);
}

// File Object Lifecycle & Win32 File APIs
static void file_destroy(OsWin32Runtime *rt, OsKernelObj *kobj) {
  (void)rt;
  OsFileObj *f = (OsFileObj *)kobj;
  if (f->fd >= 0) close(f->fd);
  if (f->delete_on_close && f->host_path[0]) unlink(f->host_path);
  pthread_mutex_destroy(&f->io_lock);
  free(f);
}

static OS_HANDLE create_file_common(OsWin32Runtime *rt, const char *utf8_path, OS_DWORD access,
                                    OS_DWORD share_mode, OS_DWORD disposition, OS_DWORD flags_and_attrs) {
  (void)share_mode;
  if (!rt || !utf8_path) {
    osSetLastError(OS_ERROR_INVALID_PARAMETER);
    return OS_INVALID_HANDLE_VALUE;
  }

  int must_exist = (disposition == OS_OPEN_EXISTING || disposition == OS_TRUNCATE_EXISTING);
  char host_path[OS_WIN32_PATH_MAX];
  if (!osVfsResolveA(rt, utf8_path, must_exist, host_path, sizeof(host_path))) {
    return OS_INVALID_HANDLE_VALUE;
  }

  struct stat pre_st;
  int existed = (stat(host_path, &pre_st) == 0);

  int oflags = 0;
  int want_r = (access & (OS_GENERIC_READ | OS_GENERIC_ALL)) != 0;
  int want_w = (access & (OS_GENERIC_WRITE | OS_GENERIC_ALL)) != 0;
  if (want_r && want_w) oflags = O_RDWR;
  else if (want_w) oflags = O_WRONLY;
  else oflags = O_RDONLY;

  switch (disposition) {
    case OS_CREATE_NEW:
      oflags |= O_CREAT | O_EXCL;
      break;
    case OS_CREATE_ALWAYS:
      oflags |= O_CREAT | O_TRUNC;
      break;
    case OS_OPEN_EXISTING:
      break;
    case OS_OPEN_ALWAYS:
      oflags |= O_CREAT;
      break;
    case OS_TRUNCATE_EXISTING:
      oflags |= O_TRUNC;
      break;
    default:
      osSetLastError(OS_ERROR_INVALID_PARAMETER);
      return OS_INVALID_HANDLE_VALUE;
  }

  int fd = open(host_path, oflags, 0644);
  if (fd < 0) {
    osSetLastError(errno_to_win32(errno));
    return OS_INVALID_HANDLE_VALUE;
  }

  OsFileObj *f = (OsFileObj *)calloc(1, sizeof(*f));
  if (!f) {
    close(fd);
    osSetLastError(OS_ERROR_NOT_ENOUGH_MEMORY);
    return OS_INVALID_HANDLE_VALUE;
  }
  f->base.type = OS_HT_FILE;
  f->base.refcount = 1;
  f->base.destroy = file_destroy;
  f->fd = fd;
  f->access = access;
  f->flags = flags_and_attrs;
  f->delete_on_close = (flags_and_attrs & OS_FILE_FLAG_DELETE_ON_CLOSE) != 0;
  f->overlapped_mode = (flags_and_attrs & OS_FILE_FLAG_OVERLAPPED) != 0;
  f->io_signaled = 1;
  pthread_mutex_init(&f->io_lock, NULL);
  snprintf(f->host_path, sizeof(f->host_path), "%s", host_path);
  snprintf(f->win_path, sizeof(f->win_path), "%s", utf8_path);

  OS_HANDLE h = osHandleAlloc(rt, &f->base);
  if (h == OS_INVALID_HANDLE_VALUE) {
    file_destroy(rt, &f->base);
    return OS_INVALID_HANDLE_VALUE;
  }

  if (existed && (disposition == OS_CREATE_ALWAYS || disposition == OS_OPEN_ALWAYS)) {
    osSetLastError(OS_ERROR_ALREADY_EXISTS);
  } else {
    osSetLastError(OS_ERROR_SUCCESS);
  }
  return h;
}

OS_HANDLE osCreateFileW(OsWin32Runtime *rt, const OS_WCHAR *filename, OS_DWORD access,
                        OS_DWORD share_mode, void *sec_attr, OS_DWORD disposition,
                        OS_DWORD flags_and_attrs, OS_HANDLE template_file) {
  (void)sec_attr;
  (void)template_file;
  if (!filename) { osSetLastError(OS_ERROR_INVALID_PARAMETER); return OS_INVALID_HANDLE_VALUE; }
  char utf8[OS_WIN32_PATH_MAX];
  if (osWideCharToMultiByte(65001, 0, filename, -1, utf8, (int)sizeof(utf8)) <= 0) {
    return OS_INVALID_HANDLE_VALUE;
  }
  return create_file_common(rt, utf8, access, share_mode, disposition, flags_and_attrs);
}

OS_HANDLE osCreateFileA(OsWin32Runtime *rt, const char *filename, OS_DWORD access,
                        OS_DWORD share_mode, void *sec_attr, OS_DWORD disposition,
                        OS_DWORD flags_and_attrs, OS_HANDLE template_file) {
  (void)sec_attr;
  (void)template_file;
  return create_file_common(rt, filename, access, share_mode, disposition, flags_and_attrs);
}

OS_HANDLE osCreateFile2(OsWin32Runtime *rt, const OS_WCHAR *filename, OS_DWORD access,
                        OS_DWORD share_mode, OS_DWORD disposition,
                        const OsCreateFile2Params *params) {
  OS_DWORD flags = 0;
  if (params) flags = params->dwFileAttributes | params->dwFileFlags;
  return osCreateFileW(rt, filename, access, share_mode, NULL, disposition, flags, 0);
}

static OS_BOOL file_rw_common(OsWin32Runtime *rt, OS_HANDLE hFile, void *buf, OS_DWORD nbytes,
                              OS_DWORD *nxfer, OsOverlapped *ov, int is_write) {
  if (nxfer) *nxfer = 0;
  OsFileObj *f = (OsFileObj *)osHandleAcquire(rt, hFile, OS_HT_FILE);
  if (!f) return 0;

  // Async OVERLAPPED path
  if (f->overlapped_mode && ov != NULL) {
    uint64_t off = ((uint64_t)ov->OffsetHigh << 32) | (uint64_t)ov->Offset;
    if (ov->hEvent != 0 && ov->hEvent != OS_INVALID_HANDLE_VALUE) {
      (void)osResetEvent(rt, ov->hEvent);
    }
    pthread_mutex_lock(&rt->wait_lock);
    f->io_signaled = 0;
    pthread_mutex_unlock(&rt->wait_lock);

    OsAsyncIoReq *req = (OsAsyncIoReq *)calloc(1, sizeof(*req));
    if (!req) {
      osObjRelease(rt, &f->base);
      osSetLastError(OS_ERROR_NOT_ENOUGH_MEMORY);
      return 0;
    }
    req->file = f; // our reference goes to the async request
    req->is_write = is_write;
    req->buf = buf;
    req->nbytes = nbytes;
    req->offset = off;
    req->ov = ov;
    req->event_handle = ov->hEvent;

    pthread_mutex_lock(&rt->aio_lock);
    ov->Internal = OS_STATUS_PENDING;
    ov->InternalHigh = 0;
    if (rt->aio_tail) rt->aio_tail->next = req;
    else rt->aio_head = req;
    rt->aio_tail = req;
    pthread_mutex_unlock(&rt->aio_lock);

    aio_wake(rt);
    osSetLastError(OS_ERROR_IO_PENDING);
    return 0;
  }

  // Synchronous path (supports explicit offset in `ov` if provided even without FILE_FLAG_OVERLAPPED)
  pthread_mutex_lock(&f->io_lock);
  uint64_t off = ov ? (((uint64_t)ov->OffsetHigh << 32) | (uint64_t)ov->Offset) : f->pos;
  ssize_t n = is_write ? pwrite(f->fd, buf, nbytes, (off_t)off) : pread(f->fd, buf, nbytes, (off_t)off);
  int saved_errno = errno;
  if (n >= 0) {
    f->pos = off + (uint64_t)n;
    if (ov) {
      ov->Internal = 0;
      ov->InternalHigh = (uint64_t)n;
    }
  }
  pthread_mutex_unlock(&f->io_lock);

  osObjRelease(rt, &f->base);
  if (n < 0) {
    osSetLastError(errno_to_win32(saved_errno));
    return 0;
  }
  if (nxfer) *nxfer = (OS_DWORD)n;
  osSetLastError(OS_ERROR_SUCCESS);
  return 1;
}

OS_BOOL osReadFile(OsWin32Runtime *rt, OS_HANDLE hFile, void *buf, OS_DWORD nbytes,
                   OS_DWORD *nread, OsOverlapped *ov) {
  return file_rw_common(rt, hFile, buf, nbytes, nread, ov, 0);
}

OS_BOOL osWriteFile(OsWin32Runtime *rt, OS_HANDLE hFile, const void *buf, OS_DWORD nbytes,
                    OS_DWORD *nwritten, OsOverlapped *ov) {
  return file_rw_common(rt, hFile, (void *)buf, nbytes, nwritten, ov, 1);
}

OS_BOOL osGetOverlappedResult(OsWin32Runtime *rt, OS_HANDLE hFile, OsOverlapped *ov,
                              OS_DWORD *transferred, OS_BOOL wait) {
  if (!rt || !ov || !transferred) {
    osSetLastError(OS_ERROR_INVALID_PARAMETER);
    return 0;
  }
  OsFileObj *f = (OsFileObj *)osHandleAcquire(rt, hFile, OS_HT_FILE);
  if (!f) return 0;

  pthread_mutex_lock(&rt->aio_lock);
  while (ov->Internal == OS_STATUS_PENDING) {
    if (!wait) {
      pthread_mutex_unlock(&rt->aio_lock);
      osObjRelease(rt, &f->base);
      osSetLastError(OS_ERROR_IO_INCOMPLETE);
      return 0;
    }
    pthread_cond_wait(&rt->aio_done_cond, &rt->aio_lock);
  }
  uint64_t st = ov->Internal;
  uint64_t xfer = ov->InternalHigh;
  pthread_mutex_unlock(&rt->aio_lock);

  osObjRelease(rt, &f->base);
  *transferred = (OS_DWORD)xfer;
  if (st == 0) {
    osSetLastError(OS_ERROR_SUCCESS);
    return 1;
  }
  if (st == OS_STATUS_CANCELLED) {
    osSetLastError(OS_ERROR_OPERATION_ABORTED);
  } else {
    osSetLastError((OS_DWORD)(st & 0xFFFFu));
  }
  return 0;
}

OS_BOOL osSetFilePointerEx(OsWin32Runtime *rt, OS_HANDLE hFile, int64_t dist,
                           int64_t *new_pos, OS_DWORD move_method) {
  OsFileObj *f = (OsFileObj *)osHandleAcquire(rt, hFile, OS_HT_FILE);
  if (!f) return 0;

  pthread_mutex_lock(&f->io_lock);
  int64_t target = 0;
  if (move_method == OS_FILE_BEGIN) {
    target = dist;
  } else if (move_method == OS_FILE_CURRENT) {
    target = (int64_t)f->pos + dist;
  } else if (move_method == OS_FILE_END) {
    struct stat st;
    if (fstat(f->fd, &st) != 0) {
      int e = errno;
      pthread_mutex_unlock(&f->io_lock);
      osObjRelease(rt, &f->base);
      osSetLastError(errno_to_win32(e));
      return 0;
    }
    target = (int64_t)st.st_size + dist;
  } else {
    pthread_mutex_unlock(&f->io_lock);
    osObjRelease(rt, &f->base);
    osSetLastError(OS_ERROR_INVALID_PARAMETER);
    return 0;
  }
  if (target < 0) {
    pthread_mutex_unlock(&f->io_lock);
    osObjRelease(rt, &f->base);
    osSetLastError(OS_ERROR_INVALID_PARAMETER);
    return 0;
  }
  f->pos = (uint64_t)target;
  if (new_pos) *new_pos = target;
  pthread_mutex_unlock(&f->io_lock);

  osObjRelease(rt, &f->base);
  osSetLastError(OS_ERROR_SUCCESS);
  return 1;
}

OS_DWORD osSetFilePointer(OsWin32Runtime *rt, OS_HANDLE hFile, int32_t dist_low,
                          int32_t *dist_high, OS_DWORD move_method) {
  int64_t dist = dist_high ? (((int64_t)*dist_high << 32) | (uint32_t)dist_low) : (int64_t)dist_low;
  int64_t np = 0;
  if (!osSetFilePointerEx(rt, hFile, dist, &np, move_method)) {
    return 0xFFFFFFFFu;
  }
  if (dist_high) *dist_high = (int32_t)(np >> 32);
  return (OS_DWORD)(np & 0xFFFFFFFFu);
}

OS_BOOL osGetFileSizeEx(OsWin32Runtime *rt, OS_HANDLE hFile, int64_t *size_out) {
  if (!size_out) { osSetLastError(OS_ERROR_INVALID_PARAMETER); return 0; }
  OsFileObj *f = (OsFileObj *)osHandleAcquire(rt, hFile, OS_HT_FILE);
  if (!f) return 0;
  struct stat st;
  int rc = fstat(f->fd, &st);
  int e = errno;
  osObjRelease(rt, &f->base);
  if (rc != 0) {
    osSetLastError(errno_to_win32(e));
    return 0;
  }
  *size_out = (int64_t)st.st_size;
  return 1;
}

OS_BOOL osSetEndOfFile(OsWin32Runtime *rt, OS_HANDLE hFile) {
  OsFileObj *f = (OsFileObj *)osHandleAcquire(rt, hFile, OS_HT_FILE);
  if (!f) return 0;
  pthread_mutex_lock(&f->io_lock);
  int rc = ftruncate(f->fd, (off_t)f->pos);
  int e = errno;
  pthread_mutex_unlock(&f->io_lock);
  osObjRelease(rt, &f->base);
  if (rc != 0) {
    osSetLastError(errno_to_win32(e));
    return 0;
  }
  return 1;
}

OS_BOOL osFlushFileBuffers(OsWin32Runtime *rt, OS_HANDLE hFile) {
  OsFileObj *f = (OsFileObj *)osHandleAcquire(rt, hFile, OS_HT_FILE);
  if (!f) return 0;
  int rc = fsync(f->fd);
  int e = errno;
  osObjRelease(rt, &f->base);
  if (rc != 0) {
    osSetLastError(errno_to_win32(e));
    return 0;
  }
  return 1;
}

OS_DWORD osGetFileAttributesW(OsWin32Runtime *rt, const OS_WCHAR *path) {
  char host[OS_WIN32_PATH_MAX];
  if (!osVfsResolveW(rt, path, 1, host, sizeof(host))) return OS_INVALID_FILE_ATTRIBUTES;
  struct stat st;
  if (stat(host, &st) != 0) {
    osSetLastError(errno_to_win32(errno));
    return OS_INVALID_FILE_ATTRIBUTES;
  }
  return stat_to_win_attrs(&st);
}

OS_DWORD osGetFileAttributesA(OsWin32Runtime *rt, const char *path) {
  char host[OS_WIN32_PATH_MAX];
  if (!osVfsResolveA(rt, path, 1, host, sizeof(host))) return OS_INVALID_FILE_ATTRIBUTES;
  struct stat st;
  if (stat(host, &st) != 0) {
    osSetLastError(errno_to_win32(errno));
    return OS_INVALID_FILE_ATTRIBUTES;
  }
  return stat_to_win_attrs(&st);
}

OS_BOOL osGetFileAttributesExW(OsWin32Runtime *rt, const OS_WCHAR *path,
                               int info_level, OsWin32FileAttrData *out) {
  (void)info_level;
  if (!out) { osSetLastError(OS_ERROR_INVALID_PARAMETER); return 0; }
  char host[OS_WIN32_PATH_MAX];
  if (!osVfsResolveW(rt, path, 1, host, sizeof(host))) return 0;
  struct stat st;
  if (stat(host, &st) != 0) {
    osSetLastError(errno_to_win32(errno));
    return 0;
  }
  out->dwFileAttributes = stat_to_win_attrs(&st);
  out->ftCreationTime = timespec_to_filetime(st.st_birthtimespec);
  out->ftLastAccessTime = timespec_to_filetime(st.st_atimespec);
  out->ftLastWriteTime = timespec_to_filetime(st.st_mtimespec);
  out->nFileSizeLow = (OS_DWORD)((uint64_t)st.st_size & 0xFFFFFFFFu);
  out->nFileSizeHigh = (OS_DWORD)((uint64_t)st.st_size >> 32);
  return 1;
}

OS_BOOL osSetFileAttributesW(OsWin32Runtime *rt, const OS_WCHAR *path, OS_DWORD attrs) {
  char host[OS_WIN32_PATH_MAX];
  if (!osVfsResolveW(rt, path, 1, host, sizeof(host))) return 0;
  struct stat st;
  if (stat(host, &st) != 0) { osSetLastError(errno_to_win32(errno)); return 0; }
  mode_t m = st.st_mode & 0777;
  if (attrs & OS_FILE_ATTRIBUTE_READONLY) m &= ~(mode_t)0222;
  else m |= 0200;
  if (chmod(host, m) != 0) { osSetLastError(errno_to_win32(errno)); return 0; }
  return 1;
}

OS_BOOL osGetFileTime(OsWin32Runtime *rt, OS_HANDLE hFile, OsFileTime *created,
                      OsFileTime *accessed, OsFileTime *written) {
  OsFileObj *f = (OsFileObj *)osHandleAcquire(rt, hFile, OS_HT_FILE);
  if (!f) return 0;
  struct stat st;
  int rc = fstat(f->fd, &st);
  int e = errno;
  osObjRelease(rt, &f->base);
  if (rc != 0) { osSetLastError(errno_to_win32(e)); return 0; }
  if (created) *created = timespec_to_filetime(st.st_birthtimespec);
  if (accessed) *accessed = timespec_to_filetime(st.st_atimespec);
  if (written) *written = timespec_to_filetime(st.st_mtimespec);
  return 1;
}

OS_BOOL osSetFileTime(OsWin32Runtime *rt, OS_HANDLE hFile, const OsFileTime *created,
                      const OsFileTime *accessed, const OsFileTime *written) {
  (void)created;
  OsFileObj *f = (OsFileObj *)osHandleAcquire(rt, hFile, OS_HT_FILE);
  if (!f) return 0;
  struct timespec times[2];
  times[0].tv_sec = 0; times[0].tv_nsec = UTIME_OMIT;
  times[1].tv_sec = 0; times[1].tv_nsec = UTIME_OMIT;
  if (accessed) times[0] = filetime_to_timespec(accessed);
  if (written) times[1] = filetime_to_timespec(written);
  int rc = futimens(f->fd, times);
  int e = errno;
  osObjRelease(rt, &f->base);
  if (rc != 0) { osSetLastError(errno_to_win32(e)); return 0; }
  return 1;
}

// Directory Enumeration (FindFirstFileW / FindNextFileW / FindClose)
static int wildcard_match_ci(const char *pat, const char *str) {
  while (*pat) {
    if (*pat == '*') {
      pat++;
      if (!*pat) return 1;
      while (*str) {
        if (wildcard_match_ci(pat, str)) return 1;
        str++;
      }
      return 0;
    }
    if (*pat == '?') {
      if (!*str) return 0;
      pat++;
      str++;
      continue;
    }
    if (tolower((unsigned char)*pat) != tolower((unsigned char)*str)) return 0;
    pat++;
    str++;
  }
  return *str == '\0';
}

static void find_destroy(OsWin32Runtime *rt, OsKernelObj *kobj) {
  (void)rt;
  OsFindObj *fo = (OsFindObj *)kobj;
  for (size_t i = 0; i < fo->count; i++) free(fo->entries[i]);
  free(fo->entries);
  free(fo);
}

static void fill_find_data(const char *dir_host, const char *name, OsWin32FindDataW *out) {
  memset(out, 0, sizeof(*out));
  char full[OS_WIN32_PATH_MAX];
  snprintf(full, sizeof(full), "%s/%s", dir_host, name);
  struct stat st;
  if (stat(full, &st) == 0) {
    out->dwFileAttributes = stat_to_win_attrs(&st);
    out->ftCreationTime = timespec_to_filetime(st.st_birthtimespec);
    out->ftLastAccessTime = timespec_to_filetime(st.st_atimespec);
    out->ftLastWriteTime = timespec_to_filetime(st.st_mtimespec);
    out->nFileSizeLow = (OS_DWORD)((uint64_t)st.st_size & 0xFFFFFFFFu);
    out->nFileSizeHigh = (OS_DWORD)((uint64_t)st.st_size >> 32);
  }
  osMultiByteToWideChar(65001, 0, name, -1, out->cFileName, OS_MAX_PATH);
}

OS_HANDLE osFindFirstFileW(OsWin32Runtime *rt, const OS_WCHAR *pattern, OsWin32FindDataW *data) {
  if (!rt || !pattern || !data) {
    osSetLastError(OS_ERROR_INVALID_PARAMETER);
    return OS_INVALID_HANDLE_VALUE;
  }
  char utf8[OS_WIN32_PATH_MAX];
  if (osWideCharToMultiByte(65001, 0, pattern, -1, utf8, (int)sizeof(utf8)) <= 0) {
    return OS_INVALID_HANDLE_VALUE;
  }

  // Split directory portion and wildcard pattern.
  char *last_sep = NULL;
  for (char *p = utf8; *p; p++) {
    if (*p == '\\' || *p == '/') last_sep = p;
  }
  char dir_win[OS_WIN32_PATH_MAX];
  const char *pat = utf8;
  if (last_sep) {
    size_t dlen = (size_t)(last_sep - utf8);
    if (dlen >= sizeof(dir_win)) {
      osSetLastError(OS_ERROR_INVALID_NAME);
      return OS_INVALID_HANDLE_VALUE;
    }
    memcpy(dir_win, utf8, dlen);
    dir_win[dlen] = '\0';
    // Keep trailing backslash for bare drive "G:"
    if (dlen == 2 && dir_win[1] == ':') {
      dir_win[2] = '\\';
      dir_win[3] = '\0';
    }
    pat = last_sep + 1;
  } else {
    strcpy(dir_win, "G:\\");
  }

  char dir_host[OS_WIN32_PATH_MAX];
  if (!osVfsResolveA(rt, dir_win, 1, dir_host, sizeof(dir_host))) {
    return OS_INVALID_HANDLE_VALUE;
  }

  DIR *d = opendir(dir_host);
  if (!d) {
    osSetLastError(errno_to_win32(errno));
    return OS_INVALID_HANDLE_VALUE;
  }

  OsFindObj *fo = (OsFindObj *)calloc(1, sizeof(*fo));
  if (!fo) {
    closedir(d);
    osSetLastError(OS_ERROR_NOT_ENOUGH_MEMORY);
    return OS_INVALID_HANDLE_VALUE;
  }
  fo->base.type = OS_HT_FIND;
  fo->base.refcount = 1;
  fo->base.destroy = find_destroy;
  snprintf(fo->dir_host, sizeof(fo->dir_host), "%s", dir_host);

  size_t cap = 0;
  struct dirent *de;
  while ((de = readdir(d)) != NULL) {
    if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
    if (!wildcard_match_ci(pat, de->d_name)) continue;
    if (fo->count == cap) {
      size_t nc = cap ? cap * 2 : 16;
      char **ne = (char **)realloc(fo->entries, nc * sizeof(char *));
      if (!ne) break;
      fo->entries = ne;
      cap = nc;
    }
    fo->entries[fo->count] = strdup(de->d_name);
    if (fo->entries[fo->count]) fo->count++;
  }
  closedir(d);

  if (fo->count == 0) {
    find_destroy(rt, &fo->base);
    osSetLastError(OS_ERROR_FILE_NOT_FOUND);
    return OS_INVALID_HANDLE_VALUE;
  }

  fill_find_data(fo->dir_host, fo->entries[0], data);
  fo->index = 1;

  OS_HANDLE h = osHandleAlloc(rt, &fo->base);
  if (h == OS_INVALID_HANDLE_VALUE) {
    find_destroy(rt, &fo->base);
    return OS_INVALID_HANDLE_VALUE;
  }
  osSetLastError(OS_ERROR_SUCCESS);
  return h;
}

OS_BOOL osFindNextFileW(OsWin32Runtime *rt, OS_HANDLE hFind, OsWin32FindDataW *data) {
  if (!data) { osSetLastError(OS_ERROR_INVALID_PARAMETER); return 0; }
  OsFindObj *fo = (OsFindObj *)osHandleAcquire(rt, hFind, OS_HT_FIND);
  if (!fo) return 0;
  if (fo->index >= fo->count) {
    osObjRelease(rt, &fo->base);
    osSetLastError(OS_ERROR_NO_MORE_FILES);
    return 0;
  }
  fill_find_data(fo->dir_host, fo->entries[fo->index++], data);
  osObjRelease(rt, &fo->base);
  osSetLastError(OS_ERROR_SUCCESS);
  return 1;
}

OS_BOOL osFindClose(OsWin32Runtime *rt, OS_HANDLE hFind) {
  return osCloseHandle(rt, hFind);
}

OS_BOOL osCreateDirectoryW(OsWin32Runtime *rt, const OS_WCHAR *path, void *sec_attr) {
  (void)sec_attr;
  char host[OS_WIN32_PATH_MAX];
  if (!osVfsResolveW(rt, path, 0, host, sizeof(host))) return 0;
  if (mkdir(host, 0755) != 0) {
    osSetLastError(errno == EEXIST ? OS_ERROR_ALREADY_EXISTS : errno_to_win32(errno));
    return 0;
  }
  osSetLastError(OS_ERROR_SUCCESS);
  return 1;
}

OS_BOOL osRemoveDirectoryW(OsWin32Runtime *rt, const OS_WCHAR *path) {
  char host[OS_WIN32_PATH_MAX];
  if (!osVfsResolveW(rt, path, 1, host, sizeof(host))) return 0;
  if (rmdir(host) != 0) {
    osSetLastError(errno_to_win32(errno));
    return 0;
  }
  osSetLastError(OS_ERROR_SUCCESS);
  return 1;
}

OS_BOOL osDeleteFileW(OsWin32Runtime *rt, const OS_WCHAR *path) {
  char host[OS_WIN32_PATH_MAX];
  if (!osVfsResolveW(rt, path, 1, host, sizeof(host))) return 0;
  if (unlink(host) != 0) {
    osSetLastError(errno_to_win32(errno));
    return 0;
  }
  osSetLastError(OS_ERROR_SUCCESS);
  return 1;
}

OS_BOOL osMoveFileExW(OsWin32Runtime *rt, const OS_WCHAR *existing, const OS_WCHAR *new_name, OS_DWORD flags) {
  char src[OS_WIN32_PATH_MAX], dst[OS_WIN32_PATH_MAX];
  if (!osVfsResolveW(rt, existing, 1, src, sizeof(src))) return 0;
  if (!osVfsResolveW(rt, new_name, 0, dst, sizeof(dst))) return 0;
  if (!(flags & OS_MOVEFILE_REPLACE_EXISTING)) {
    struct stat st;
    if (stat(dst, &st) == 0) {
      osSetLastError(OS_ERROR_ALREADY_EXISTS);
      return 0;
    }
  }
  if (rename(src, dst) != 0) {
    osSetLastError(errno_to_win32(errno));
    return 0;
  }
  osSetLastError(OS_ERROR_SUCCESS);
  return 1;
}

OS_BOOL osGetDiskFreeSpaceExW(OsWin32Runtime *rt, const OS_WCHAR *dir,
                              uint64_t *avail, uint64_t *total, uint64_t *total_free) {
  char host[OS_WIN32_PATH_MAX];
  if (dir) {
    if (!osVfsResolveW(rt, dir, 1, host, sizeof(host))) return 0;
  } else {
    snprintf(host, sizeof(host), "%s", rt->drive_g[0] ? rt->drive_g : ".");
  }
  struct statfs sfs;
  if (statfs(host, &sfs) != 0) {
    osSetLastError(errno_to_win32(errno));
    return 0;
  }
  uint64_t bs = (uint64_t)sfs.f_bsize;
  if (avail) *avail = (uint64_t)sfs.f_bavail * bs;
  if (total) *total = (uint64_t)sfs.f_blocks * bs;
  if (total_free) *total_free = (uint64_t)sfs.f_bfree * bs;
  return 1;
}

