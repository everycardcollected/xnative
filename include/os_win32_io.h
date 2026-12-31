// Win32 file I/O, UTF-16 paths, handle table, threads, synchronization, WaitForMultipleObjects over mixed handles, and the thread pool.
#ifndef OS_WIN32_IO_H
#define OS_WIN32_IO_H

#include <stdint.h>
#include <stddef.h>
#include <pthread.h>
#include "os_pe.h"
#include "os_eh.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef uint64_t OS_HANDLE;
typedef uint32_t OS_DWORD;
typedef int32_t  OS_BOOL;
typedef uint16_t OS_WCHAR;

#define OS_INVALID_HANDLE_VALUE     ((OS_HANDLE)(~(uint64_t)0))
#define OS_CURRENT_THREAD_HANDLE    ((OS_HANDLE)(~(uint64_t)1))
#define OS_INFINITE                 0xFFFFFFFFu

// Win32 Error Codes
#define OS_ERROR_SUCCESS            0u
#define OS_ERROR_FILE_NOT_FOUND     2u
#define OS_ERROR_PATH_NOT_FOUND     3u
#define OS_ERROR_TOO_MANY_OPEN_FILES 4u
#define OS_ERROR_ACCESS_DENIED      5u
#define OS_ERROR_INVALID_HANDLE     6u
#define OS_ERROR_NOT_ENOUGH_MEMORY  8u
#define OS_ERROR_NOT_SAME_DEVICE    17u
#define OS_ERROR_NO_MORE_FILES      18u
#define OS_ERROR_GEN_FAILURE        31u
#define OS_ERROR_NOT_SUPPORTED      50u
#define OS_ERROR_FILE_EXISTS        80u
#define OS_ERROR_INVALID_PARAMETER  87u
#define OS_ERROR_DISK_FULL          112u
#define OS_ERROR_INSUFFICIENT_BUFFER 122u
#define OS_ERROR_DIR_NOT_EMPTY      145u
#define OS_ERROR_ALREADY_EXISTS     183u
#define OS_ERROR_FILENAME_EXCED_RANGE 206u
#define OS_ERROR_FILE_TOO_LARGE     223u
#define OS_ERROR_NOT_OWNER          288u
#define OS_ERROR_TOO_MANY_POSTS     298u
#define OS_ERROR_OPERATION_ABORTED  995u
#define OS_ERROR_IO_INCOMPLETE      996u
#define OS_ERROR_IO_PENDING         997u
#define OS_ERROR_IO_DEVICE          1117u
#define OS_ERROR_INVALID_NAME       123u

// Access Rights
#define OS_GENERIC_READ             0x80000000u
#define OS_GENERIC_WRITE            0x40000000u
#define OS_GENERIC_ALL              0x10000000u

// Share Mode
#define OS_FILE_SHARE_READ          0x00000001u

// Creation Disposition
#define OS_CREATE_NEW               1u
#define OS_CREATE_ALWAYS            2u
#define OS_OPEN_EXISTING            3u
#define OS_OPEN_ALWAYS              4u
#define OS_TRUNCATE_EXISTING        5u

// File Attributes & Flags
#define OS_FILE_ATTRIBUTE_READONLY  0x00000001u
#define OS_FILE_ATTRIBUTE_DIRECTORY 0x00000010u
#define OS_FILE_ATTRIBUTE_ARCHIVE   0x00000020u
#define OS_FILE_ATTRIBUTE_NORMAL    0x00000080u
#define OS_INVALID_FILE_ATTRIBUTES  0xFFFFFFFFu

#define OS_FILE_FLAG_DELETE_ON_CLOSE 0x04000000u
#define OS_FILE_FLAG_OVERLAPPED      0x40000000u

// Seek Origin
#define OS_FILE_BEGIN               0u
#define OS_FILE_CURRENT             1u
#define OS_FILE_END                 2u

// MoveFileEx flags
#define OS_MOVEFILE_REPLACE_EXISTING 0x00000001u

// Wait Return Values
#define OS_WAIT_OBJECT_0            0x00000000u
#define OS_WAIT_ABANDONED_0         0x00000080u
#define OS_WAIT_TIMEOUT             0x00000102u
#define OS_WAIT_FAILED              0xFFFFFFFFu
#define OS_MAXIMUM_WAIT_OBJECTS     64u

// Thread Creation Flags & Priorities
#define OS_CREATE_SUSPENDED         0x00000004u
#define OS_STACK_SIZE_IS_ALL        0x00010000u   // STACK_SIZE_PARAM_IS_A_RESERVATION
#define OS_THREAD_PRIORITY_NORMAL       (0)
#define OS_THREAD_PRIORITY_ABOVE_NORMAL (1)

typedef struct {
  OS_DWORD dwLowDateTime;
  OS_DWORD dwHighDateTime;
} OsFileTime;

typedef struct {
  uint64_t Internal;       // 0x103 = STATUS_PENDING, 0 = STATUS_SUCCESS, else error
  uint64_t InternalHigh;   // Bytes transferred
  uint32_t Offset;
  uint32_t OffsetHigh;
  OS_HANDLE hEvent;
} OsOverlapped;

typedef struct {
  OS_DWORD dwSize;
  OS_DWORD dwFileAttributes;
  OS_DWORD dwFileFlags;
  OS_DWORD dwSecurityQosFlags;
  void *lpSecurityAttributes;
  OS_HANDLE hTemplateFile;
} OsCreateFile2Params;

typedef struct {
  OS_DWORD dwFileAttributes;
  OsFileTime ftCreationTime;
  OsFileTime ftLastAccessTime;
  OsFileTime ftLastWriteTime;
  OS_DWORD nFileSizeHigh;
  OS_DWORD nFileSizeLow;
} OsWin32FileAttrData;

#define OS_MAX_PATH 260

typedef struct {
  OS_DWORD dwFileAttributes;
  OsFileTime ftCreationTime;
  OsFileTime ftLastAccessTime;
  OsFileTime ftLastWriteTime;
  OS_DWORD nFileSizeHigh;
  OS_DWORD nFileSizeLow;
  OS_DWORD dwReserved0;
  OS_DWORD dwReserved1;
  OS_WCHAR cFileName[OS_MAX_PATH];
  OS_WCHAR cAlternateFileName[14];
} OsWin32FindDataW;

typedef struct {
  uint64_t Mask;
  uint16_t Group;
  uint16_t Reserved[3];
} OsGroupAffinity;

typedef struct {
  uint16_t Group;
  uint8_t Number;
  uint8_t Reserved;
} OsProcessorNumber;

typedef struct OsWin32Runtime OsWin32Runtime;

typedef struct {
  const char *drive_g_root; // Host directory for G:\ (game root)
  const char *drive_t_root; // Host directory for T:\ (temp/scratch)
  const char *drive_d_root; // Host directory for D:\ (DLC/data)
  const char *drive_c_root; // Optional host directory for C:\ (system)
  OsSpace *space;           // Optional address space (for CreateThread TEB/TLS)
  OsTlsRegistry *tls_reg;   // Optional dynamic TLS registry
  uint32_t io_workers;      // Async OVERLAPPED I/O worker count (default 2)
  uint32_t tp_workers;      // Default threadpool worker count (default 4)
} OsWin32Config;

OsWin32Runtime *osWin32Create(const OsWin32Config *cfg);
void osWin32Destroy(OsWin32Runtime *rt);

OS_DWORD osGetLastError(void);
void osSetLastError(OS_DWORD err);

int osMultiByteToWideChar(uint32_t codepage, uint32_t flags, const char *src, int src_len,
                          OS_WCHAR *dst, int dst_len);
int osWideCharToMultiByte(uint32_t codepage, uint32_t flags, const OS_WCHAR *src, int src_len,
                          char *dst, int dst_len);
int osWcsCmp(const OS_WCHAR *a, const OS_WCHAR *b);

// Resolve a Win32/console UTF-16 path (G:\, T:\, D:\, \\?\G:\, / vs \, case-insensitive) into a POSIX path below the drive's host directory. Returns
// 1 on success, 0 on error (setting LastError). A path that would leave that directory always fails with OS_ERROR_ACCESS_DENIED.
int osVfsResolveW(OsWin32Runtime *rt, const OS_WCHAR *win_path, int must_exist,
                  char *host_out, size_t host_cap);
int osVfsResolveA(OsWin32Runtime *rt, const char *win_path, int must_exist,
                  char *host_out, size_t host_cap);

OS_BOOL osCloseHandle(OsWin32Runtime *rt, OS_HANDLE h);

OS_HANDLE osCreateFileW(OsWin32Runtime *rt, const OS_WCHAR *filename, OS_DWORD access,
                        OS_DWORD share_mode, void *sec_attr, OS_DWORD disposition,
                        OS_DWORD flags_and_attrs, OS_HANDLE template_file);
OS_HANDLE osCreateFileA(OsWin32Runtime *rt, const char *filename, OS_DWORD access,
                        OS_DWORD share_mode, void *sec_attr, OS_DWORD disposition,
                        OS_DWORD flags_and_attrs, OS_HANDLE template_file);
OS_HANDLE osCreateFile2(OsWin32Runtime *rt, const OS_WCHAR *filename, OS_DWORD access,
                        OS_DWORD share_mode, OS_DWORD disposition,
                        const OsCreateFile2Params *params);

OS_BOOL osReadFile(OsWin32Runtime *rt, OS_HANDLE hFile, void *buf, OS_DWORD nbytes,
                   OS_DWORD *nread, OsOverlapped *ov);
OS_BOOL osWriteFile(OsWin32Runtime *rt, OS_HANDLE hFile, const void *buf, OS_DWORD nbytes,
                    OS_DWORD *nwritten, OsOverlapped *ov);
OS_BOOL osGetOverlappedResult(OsWin32Runtime *rt, OS_HANDLE hFile, OsOverlapped *ov,
                              OS_DWORD *transferred, OS_BOOL wait);

OS_DWORD osSetFilePointer(OsWin32Runtime *rt, OS_HANDLE hFile, int32_t dist_low,
                          int32_t *dist_high, OS_DWORD move_method);
OS_BOOL osSetFilePointerEx(OsWin32Runtime *rt, OS_HANDLE hFile, int64_t dist,
                           int64_t *new_pos, OS_DWORD move_method);
OS_BOOL osGetFileSizeEx(OsWin32Runtime *rt, OS_HANDLE hFile, int64_t *size_out);
OS_BOOL osSetEndOfFile(OsWin32Runtime *rt, OS_HANDLE hFile);
OS_BOOL osFlushFileBuffers(OsWin32Runtime *rt, OS_HANDLE hFile);


OS_DWORD osGetFileAttributesW(OsWin32Runtime *rt, const OS_WCHAR *path);
OS_DWORD osGetFileAttributesA(OsWin32Runtime *rt, const char *path);
OS_BOOL osGetFileAttributesExW(OsWin32Runtime *rt, const OS_WCHAR *path,
                               int info_level, OsWin32FileAttrData *out);
OS_BOOL osSetFileAttributesW(OsWin32Runtime *rt, const OS_WCHAR *path, OS_DWORD attrs);

OS_BOOL osGetFileTime(OsWin32Runtime *rt, OS_HANDLE hFile, OsFileTime *created,
                      OsFileTime *accessed, OsFileTime *written);
OS_BOOL osSetFileTime(OsWin32Runtime *rt, OS_HANDLE hFile, const OsFileTime *created,
                      const OsFileTime *accessed, const OsFileTime *written);

OS_HANDLE osFindFirstFileW(OsWin32Runtime *rt, const OS_WCHAR *pattern, OsWin32FindDataW *data);
OS_BOOL osFindNextFileW(OsWin32Runtime *rt, OS_HANDLE hFind, OsWin32FindDataW *data);
OS_BOOL osFindClose(OsWin32Runtime *rt, OS_HANDLE hFind);

OS_BOOL osCreateDirectoryW(OsWin32Runtime *rt, const OS_WCHAR *path, void *sec_attr);
OS_BOOL osRemoveDirectoryW(OsWin32Runtime *rt, const OS_WCHAR *path);
OS_BOOL osDeleteFileW(OsWin32Runtime *rt, const OS_WCHAR *path);
OS_BOOL osMoveFileExW(OsWin32Runtime *rt, const OS_WCHAR *existing, const OS_WCHAR *new_name, OS_DWORD flags);
OS_BOOL osGetDiskFreeSpaceExW(OsWin32Runtime *rt, const OS_WCHAR *dir,
                              uint64_t *avail, uint64_t *total, uint64_t *total_free);

typedef OS_DWORD (*OsThreadStartFn)(void *param);

OS_HANDLE osWin32CreateThread(OsWin32Runtime *rt, void *sec_attr, size_t stack_size,
                              OsThreadStartFn start_fn, void *param,
                              OS_DWORD creation_flags, OS_DWORD *tid_out);
OS_HANDLE osOpenThread(OsWin32Runtime *rt, OS_DWORD access, OS_BOOL inherit, OS_DWORD tid);
OS_DWORD osSuspendThread(OsWin32Runtime *rt, OS_HANDLE hThread);
OS_DWORD osResumeThread(OsWin32Runtime *rt, OS_HANDLE hThread);
OS_DWORD osGetCurrentThreadId(void);
void osGetCurrentThreadStackLimits(uint64_t *low_limit, uint64_t *high_limit);
OS_BOOL osSetThreadPriority(OsWin32Runtime *rt, OS_HANDLE hThread, int priority);
int osGetThreadPriority(OsWin32Runtime *rt, OS_HANDLE hThread);
uint64_t osSetThreadAffinityMask(OsWin32Runtime *rt, OS_HANDLE hThread, uint64_t mask);
OS_BOOL osGetThreadGroupAffinity(OsWin32Runtime *rt, OS_HANDLE hThread, OsGroupAffinity *affinity);
OS_BOOL osSetThreadGroupAffinity(OsWin32Runtime *rt, OS_HANDLE hThread,
                                 const OsGroupAffinity *affinity, OsGroupAffinity *prev);
OS_BOOL osSetThreadIdealProcessorEx(OsWin32Runtime *rt, OS_HANDLE hThread,
                                    const OsProcessorNumber *ideal, OsProcessorNumber *prev);
OS_BOOL osSetProcessPriorityBoost(OS_HANDLE hProc, OS_BOOL disable_boost);

// Get current thread's guest OsTlsThreadState (if space/tls_reg attached).
OsTlsThreadState *osWin32CurrentThreadTls(void);



OS_HANDLE osCreateEventW(OsWin32Runtime *rt, void *sec_attr, OS_BOOL manual_reset,
                         OS_BOOL initial_state, const OS_WCHAR *name);
OS_HANDLE osCreateEventA(OsWin32Runtime *rt, void *sec_attr, OS_BOOL manual_reset,
                         OS_BOOL initial_state, const char *name);
OS_BOOL osSetEvent(OsWin32Runtime *rt, OS_HANDLE hEvent);
OS_BOOL osResetEvent(OsWin32Runtime *rt, OS_HANDLE hEvent);
// For hang reports: describe kernel object `h` into buf (always NUL-terminated when cap > 0). Events report signaled/manual, set count, ms since the
// last osSetEvent and the setter (dladdr symbol+offset); set_n == 0 means the producer never ran. Never blocks on a busy wait lock (racy read, marked
// "busy"). Returns bytes written.
int osDescribeHandle(OsWin32Runtime *rt, OS_HANDLE h, char *buf, size_t cap);

// Events under the lock ([EV_LOCK]): waits for two or more handles, events such a wait has moved to the lock, and what the waits lost before the setter served them: sets that met
// an event whose last set had not been looked at yet, and resets that did.
typedef struct { uint64_t multi, events, merged, cut; } OsEventLockCounts;
OsEventLockCounts osEventLockCounts(void);

OS_HANDLE osCreateMutexW(OsWin32Runtime *rt, void *sec_attr, OS_BOOL initial_owner, const OS_WCHAR *name);
OS_HANDLE osCreateMutexA(OsWin32Runtime *rt, void *sec_attr, OS_BOOL initial_owner, const char *name);
OS_BOOL osReleaseMutex(OsWin32Runtime *rt, OS_HANDLE hMutex);

OS_HANDLE osCreateSemaphoreW(OsWin32Runtime *rt, void *sec_attr, int32_t initial_count,
                             int32_t max_count, const OS_WCHAR *name);
OS_HANDLE osCreateSemaphoreExW(OsWin32Runtime *rt, void *sec_attr, int32_t initial_count,
                               int32_t max_count, const OS_WCHAR *name, OS_DWORD flags, OS_DWORD access);
OS_BOOL osReleaseSemaphore(OsWin32Runtime *rt, OS_HANDLE hSem, int32_t release_count, int32_t *prev_count);

OS_HANDLE osCreateWaitableTimerW(OsWin32Runtime *rt, void *sec_attr, OS_BOOL manual_reset, const OS_WCHAR *name);
OS_BOOL osSetWaitableTimer(OsWin32Runtime *rt, OS_HANDLE hTimer, int64_t due_time_100ns, int32_t period_ms);

OS_DWORD osWaitForSingleObject(OsWin32Runtime *rt, OS_HANDLE handle, OS_DWORD ms);
OS_DWORD osWaitForSingleObjectEx(OsWin32Runtime *rt, OS_HANDLE handle, OS_DWORD ms, OS_BOOL alertable);
OS_DWORD osWaitForMultipleObjects(OsWin32Runtime *rt, OS_DWORD count, const OS_HANDLE *handles,
                                  OS_BOOL wait_all, OS_DWORD ms);
OS_DWORD osWaitForMultipleObjectsEx(OsWin32Runtime *rt, OS_DWORD count, const OS_HANDLE *handles,
                                    OS_BOOL wait_all, OS_DWORD ms, OS_BOOL alertable);

typedef struct OsTpPool OsTpPool;
typedef struct OsTpWork OsTpWork;
typedef struct OsTpWait OsTpWait;
typedef struct OsTpTimer OsTpTimer;
typedef struct OsTpCallbackInstance OsTpCallbackInstance;

typedef void (*OsTpWorkCallback)(OsTpCallbackInstance *inst, void *ctx, OsTpWork *work);
typedef void (*OsTpWaitCallback)(OsTpCallbackInstance *inst, void *ctx, OsTpWait *wait, OS_DWORD wait_result);
typedef void (*OsTpTimerCallback)(OsTpCallbackInstance *inst, void *ctx, OsTpTimer *timer);

OsTpPool *osCreateThreadpool(OsWin32Runtime *rt, void *reserved);
void osCloseThreadpool(OsTpPool *pool);

OsTpWork *osCreateThreadpoolWork(OsWin32Runtime *rt, OsTpWorkCallback cb, void *ctx);
void osSubmitThreadpoolWork(OsTpWork *work);
void osWaitForThreadpoolWorkCallbacks(OsTpWork *work, OS_BOOL cancel_pending);
// Close does not wait, as on Windows: a callback may close its own object. The object goes after its last callback, and free_ctx(ctx) with it (NULL: nothing to free).
void osCloseThreadpoolWorkCtx(OsTpWork *work, void (*free_ctx)(void *ctx));

OsTpWait *osCreateThreadpoolWait(OsWin32Runtime *rt, OsTpWaitCallback cb, void *ctx);
void osSetThreadpoolWait(OsTpWait *wait, OS_HANDLE handle, const OsFileTime *timeout);
void osWaitForThreadpoolWaitCallbacks(OsTpWait *wait, OS_BOOL cancel_pending);
void osCloseThreadpoolWait(OsTpWait *wait);

OsTpTimer *osCreateThreadpoolTimer(OsWin32Runtime *rt, OsTpTimerCallback cb, void *ctx);
void osSetThreadpoolTimer(OsTpTimer *timer, const OsFileTime *due_time, OS_DWORD period_ms,
                          OS_DWORD window_ms);
void osWaitForThreadpoolTimerCallbacks(OsTpTimer *timer, OS_BOOL cancel_pending);
void osCloseThreadpoolTimerCtx(OsTpTimer *timer, void (*free_ctx)(void *ctx));

OS_BOOL osCallbackMayRunLong(OsTpCallbackInstance *inst);
void osDisassociateCurrentThreadFromCallback(OsTpCallbackInstance *inst);

// [TP]: work and timer objects and simple callbacks made, their callbacks run, objects closed by their own callback, workers added because all stood still while a job waited, and how long
// jobs have waited like that.
typedef struct { uint64_t made, run, self_close, grown, all_busy_ms; } OsTpCounts;
OsTpCounts osThreadpoolCounts(void);

void osGetSystemTimeAsFileTime(OsFileTime *ft);

#ifdef __cplusplus
}
#endif

#endif
