// DirectStorage (xcrdapi.dll): COM ABI and async I/O engine, from the public DirectStorage specification (Win64 COM vtable order).
#ifndef XNATIVE_DSTORAGE_H
#define XNATIVE_DSTORAGE_H

#include "xnative_com.h"

#ifdef __cplusplus
extern "C" {
#endif

// Public DirectStorage IIDs
extern const GUID IID_IDStorageFactory;
extern const GUID IID_IDStorageFile;
extern const GUID IID_IDStorageQueue;
extern const GUID IID_IDStorageQueue1;
extern const GUID IID_IDStorageStatusArray;

// Public DirectStorage Constants & Enums
enum {
  DSTORAGE_MIN_QUEUE_CAPACITY = 0x80,
  DSTORAGE_MAX_QUEUE_CAPACITY = 0x2000,
  DSTORAGE_DEFAULT_STAGING_BUFFER_SIZE = 32u * 1024u * 1024u
};

typedef enum DSTORAGE_PRIORITY {
  DSTORAGE_PRIORITY_LOW      = -1,
  DSTORAGE_PRIORITY_NORMAL   = 0,
  DSTORAGE_PRIORITY_HIGH     = 1,
  DSTORAGE_PRIORITY_REALTIME = 2,
  DSTORAGE_PRIORITY_FIRST    = -1,
  DSTORAGE_PRIORITY_LAST     = 2,
  DSTORAGE_PRIORITY_COUNT    = 4
} DSTORAGE_PRIORITY;

typedef uint64_t DSTORAGE_REQUEST_SOURCE_TYPE;
enum {
  DSTORAGE_REQUEST_SOURCE_FILE   = 0,
  DSTORAGE_REQUEST_SOURCE_MEMORY = 1
};

typedef uint64_t DSTORAGE_REQUEST_DESTINATION_TYPE;
enum {
  DSTORAGE_REQUEST_DESTINATION_MEMORY               = 0,
  DSTORAGE_REQUEST_DESTINATION_BUFFER               = 1,
  DSTORAGE_REQUEST_DESTINATION_TEXTURE_REGION       = 2,
  DSTORAGE_REQUEST_DESTINATION_MULTIPLE_SUBRESOURCES = 3,
  DSTORAGE_REQUEST_DESTINATION_TILES                = 4,
  DSTORAGE_REQUEST_DESTINATION_PHYSICAL_PAGES       = 5
};

typedef uint8_t DSTORAGE_COMPRESSION_FORMAT;
enum {
  DSTORAGE_COMPRESSION_FORMAT_NONE     = 0,
  DSTORAGE_COMPRESSION_FORMAT_GDEFLATE = 1,
  // Built-in zlib codec (macOS -lz); custom codecs may use >= 0x80 or override any ID.
  DSTORAGE_COMPRESSION_FORMAT_ZLIB     = 2,
  DSTORAGE_COMPRESSION_FORMAT_CUSTOM_0 = 0x80
};

typedef enum DSTORAGE_COMMAND_TYPE {
  DSTORAGE_COMMAND_TYPE_NONE    = -1,
  DSTORAGE_COMMAND_TYPE_REQUEST = 0,
  DSTORAGE_COMMAND_TYPE_STATUS  = 1,
  DSTORAGE_COMMAND_TYPE_SIGNAL  = 2,
  DSTORAGE_COMMAND_TYPE_EVENT   = 3
} DSTORAGE_COMMAND_TYPE;

enum {
  DSTORAGE_DEBUG_NONE                  = 0x00,
  DSTORAGE_DEBUG_SHOW_ERRORS           = 0x01,
  DSTORAGE_DEBUG_BREAK_ON_ERROR        = 0x02,
  DSTORAGE_DEBUG_RECORD_OBJECT_NAMES   = 0x04
};

// DirectStorage HRESULTs (facility 0x8924 / public DirectStorage error space)
#define E_DSTORAGE_INVALIDQUEUEDEPTH     ((HRESULT)0x89240005u)
#define E_DSTORAGE_INVALIDPRIORITY       ((HRESULT)0x89240009u)
#define E_DSTORAGE_INVALIDBCPACKMODE     ((HRESULT)0x8924000Au)
#define E_DSTORAGE_DECOMPRESSION_ERROR   ((HRESULT)0x89240030u)
#define E_DSTORAGE_ZLIB_BADHEADER        ((HRESULT)0x89240031u)
#define E_DSTORAGE_ZLIB_BADDATA          ((HRESULT)0x89240032u)
#define E_DSTORAGE_REQUEST_CANCELLED     ((HRESULT)0x89240036u)

// Forward Declarations
typedef struct IDStorageFactory IDStorageFactory;
typedef struct IDStorageFile IDStorageFile;
typedef struct IDStorageQueue IDStorageQueue;
typedef struct IDStorageStatusArray IDStorageStatusArray;

// Public Structs
typedef struct DSTORAGE_FILETIME {
  DWORD dwLowDateTime;
  DWORD dwHighDateTime;
} DSTORAGE_FILETIME;

typedef struct DSTORAGE_BY_HANDLE_FILE_INFORMATION {
  DWORD dwFileAttributes;
  DSTORAGE_FILETIME ftCreationTime;
  DSTORAGE_FILETIME ftLastAccessTime;
  DSTORAGE_FILETIME ftLastWriteTime;
  DWORD dwVolumeSerialNumber;
  DWORD nFileSizeHigh;
  DWORD nFileSizeLow;
  DWORD nNumberOfLinks;
  DWORD nFileIndexHigh;
  DWORD nFileIndexLow;
} DSTORAGE_BY_HANDLE_FILE_INFORMATION;

_Static_assert(sizeof(DSTORAGE_BY_HANDLE_FILE_INFORMATION) == 52, "BY_HANDLE_FILE_INFORMATION");

typedef struct DSTORAGE_QUEUE_DESC {
  DSTORAGE_REQUEST_SOURCE_TYPE SourceType;
  UINT16 Capacity;
  int8_t Priority;
  const char *Name;
  void *Device; // ID3D12Device *
} DSTORAGE_QUEUE_DESC;

typedef struct DSTORAGE_QUEUE_INFO {
  DSTORAGE_QUEUE_DESC Desc;
  UINT16 EmptySlotCount;
  UINT16 RequestCountUntilAutoSubmit;
} DSTORAGE_QUEUE_INFO;

typedef struct DSTORAGE_REQUEST_OPTIONS {
  UINT64 CompressionFormat : 8;
  UINT64 SourceType        : 1;
  UINT64 DestinationType   : 7;
  UINT64 Reserved          : 48;
} DSTORAGE_REQUEST_OPTIONS;

_Static_assert(sizeof(DSTORAGE_REQUEST_OPTIONS) == 8, "DSTORAGE_REQUEST_OPTIONS");

typedef struct DSTORAGE_SOURCE_FILE {
  IDStorageFile *Source;
  UINT64 Offset;
  UINT32 Size;
} DSTORAGE_SOURCE_FILE;

typedef struct DSTORAGE_SOURCE_MEMORY {
  const void *Source;
  UINT32 Size;
} DSTORAGE_SOURCE_MEMORY;

typedef union DSTORAGE_SOURCE {
  DSTORAGE_SOURCE_MEMORY Memory;
  DSTORAGE_SOURCE_FILE File;
} DSTORAGE_SOURCE;

typedef struct DSTORAGE_DESTINATION_MEMORY {
  void *Buffer;       // Host pointer (or guest VA when mem_host_begin callback is configured)
  UINT32 Size;
} DSTORAGE_DESTINATION_MEMORY;

typedef struct DSTORAGE_DESTINATION_BUFFER {
  void *Resource;     // ID3D12Resource * (or guest buffer handle)
  UINT64 Offset;
  UINT32 Size;
} DSTORAGE_DESTINATION_BUFFER;

typedef union DSTORAGE_DESTINATION {
  DSTORAGE_DESTINATION_MEMORY Memory;
  DSTORAGE_DESTINATION_BUFFER Buffer;
} DSTORAGE_DESTINATION;

typedef struct DSTORAGE_REQUEST {
  DSTORAGE_REQUEST_OPTIONS Options;
  DSTORAGE_SOURCE Source;
  DSTORAGE_DESTINATION Destination;
  UINT32 UncompressedSize;
  UINT64 CancellationTag;
  const char *Name;
} DSTORAGE_REQUEST;

typedef struct DSTORAGE_ERROR_PARAMETERS_REQUEST {
  WCHAR Filename[260];
  char RequestName[64];
  DSTORAGE_REQUEST Request;
} DSTORAGE_ERROR_PARAMETERS_REQUEST;

typedef struct DSTORAGE_ERROR_PARAMETERS_STATUS {
  IDStorageStatusArray *StatusArray;
  UINT32 Index;
} DSTORAGE_ERROR_PARAMETERS_STATUS;

typedef struct DSTORAGE_ERROR_PARAMETERS_SIGNAL {
  void *Fence;
  UINT64 Value;
} DSTORAGE_ERROR_PARAMETERS_SIGNAL;

typedef struct DSTORAGE_ERROR_PARAMETERS_EVENT {
  HANDLE Handle;
} DSTORAGE_ERROR_PARAMETERS_EVENT;

typedef struct DSTORAGE_ERROR_FIRST_FAILURE {
  HRESULT HResult;
  DSTORAGE_COMMAND_TYPE CommandType;
  union {
    DSTORAGE_ERROR_PARAMETERS_REQUEST Request;
    DSTORAGE_ERROR_PARAMETERS_STATUS Status;
    DSTORAGE_ERROR_PARAMETERS_SIGNAL Signal;
    DSTORAGE_ERROR_PARAMETERS_EVENT Event;
  };
} DSTORAGE_ERROR_FIRST_FAILURE;

typedef struct DSTORAGE_ERROR_RECORD {
  UINT32 FailureCount;
  DSTORAGE_ERROR_FIRST_FAILURE FirstFailure;
} DSTORAGE_ERROR_RECORD;

typedef struct DSTORAGE_CONFIGURATION {
  UINT32 NumSubmitThreads;
  INT NumBuiltInCpuDecompressionThreads;
  int32_t ForceMappingLayer;
  int32_t DisableBypassIO;
  int32_t DisableTelemetry;
  int32_t DisableGpuDecompressionMetacommand;
  int32_t DisableGpuDecompression;
} DSTORAGE_CONFIGURATION;

// COM Vtables (Public Win64 DirectStorage Slot Order)
typedef struct IDStorageFileVtbl {
  XN_VT_UNKNOWN
  XN_M0(void, Close)
  XN_M(HRESULT, GetFileInformation, DSTORAGE_BY_HANDLE_FILE_INFORMATION *)
} IDStorageFileVtbl;

struct IDStorageFile {
  const IDStorageFileVtbl *v;
};

XN_VT_SLOT(IDStorageFileVtbl, Close, 3);
XN_VT_SLOT(IDStorageFileVtbl, GetFileInformation, 4);

typedef struct IDStorageStatusArrayVtbl {
  XN_VT_UNKNOWN
  XN_M(uint8_t, IsComplete, UINT32)
  XN_M(HRESULT, GetHResult, UINT32)
} IDStorageStatusArrayVtbl;

struct IDStorageStatusArray {
  const IDStorageStatusArrayVtbl *v;
};

XN_VT_SLOT(IDStorageStatusArrayVtbl, IsComplete, 3);
XN_VT_SLOT(IDStorageStatusArrayVtbl, GetHResult, 4);

typedef struct IDStorageQueueVtbl {
  XN_VT_UNKNOWN
  XN_M(void, EnqueueRequest, const DSTORAGE_REQUEST *)
  XN_M(void, EnqueueStatus, IDStorageStatusArray *, UINT32)
  XN_M(void, EnqueueSignal, void *, UINT64)
  XN_M0(void, Submit)
  XN_M(void, CancelRequestsWithTag, UINT64, UINT64)
  XN_M0(void, Close)
  XN_M0(HANDLE, GetErrorEvent)
  XN_M(void, RetrieveErrorRecord, DSTORAGE_ERROR_RECORD *)
  XN_M(void, Query, DSTORAGE_QUEUE_INFO *)
  // IDStorageQueue1 extension slot
  XN_M(void, EnqueueSetEvent, HANDLE)
} IDStorageQueueVtbl;

struct IDStorageQueue {
  const IDStorageQueueVtbl *v;
};

XN_VT_SLOT(IDStorageQueueVtbl, EnqueueRequest, 3);
XN_VT_SLOT(IDStorageQueueVtbl, EnqueueStatus, 4);
XN_VT_SLOT(IDStorageQueueVtbl, EnqueueSignal, 5);
XN_VT_SLOT(IDStorageQueueVtbl, Submit, 6);
XN_VT_SLOT(IDStorageQueueVtbl, CancelRequestsWithTag, 7);
XN_VT_SLOT(IDStorageQueueVtbl, Close, 8);
XN_VT_SLOT(IDStorageQueueVtbl, GetErrorEvent, 9);
XN_VT_SLOT(IDStorageQueueVtbl, RetrieveErrorRecord, 10);
XN_VT_SLOT(IDStorageQueueVtbl, Query, 11);
XN_VT_SLOT(IDStorageQueueVtbl, EnqueueSetEvent, 12);

typedef struct IDStorageFactoryVtbl {
  XN_VT_UNKNOWN
  XN_M(HRESULT, CreateQueue, const DSTORAGE_QUEUE_DESC *, REFIID, void **)
  XN_M(HRESULT, OpenFile, const WCHAR *, REFIID, void **)
  XN_M(HRESULT, CreateStatusArray, UINT32, const char *, REFIID, void **)
  XN_M(void, SetDebugFlags, UINT32)
  XN_M(HRESULT, SetStagingBufferSize, UINT32)
} IDStorageFactoryVtbl;

struct IDStorageFactory {
  const IDStorageFactoryVtbl *v;
};

XN_VT_SLOT(IDStorageFactoryVtbl, CreateQueue, 3);
XN_VT_SLOT(IDStorageFactoryVtbl, OpenFile, 4);
XN_VT_SLOT(IDStorageFactoryVtbl, CreateStatusArray, 5);
XN_VT_SLOT(IDStorageFactoryVtbl, SetDebugFlags, 6);
XN_VT_SLOT(IDStorageFactoryVtbl, SetStagingBufferSize, 7);

// Host integration hooks (memHostBegin/End, fence, event, VFS, decompression). Access flags as in mem.h (MEM_R=1, MEM_W=2).
enum {
  XN_DS_MEM_R = 1u,
  XN_DS_MEM_W = 2u
};

typedef struct XnDStorageHostOps {
  void *ctx;
  // Translate guest UTF-16LE path to host POSIX path. Returns 0 on success, -1 on error.
  // If NULL, guest UTF-16LE path is converted to UTF-8 and joined with root_dir (if set).
  int (*resolve_path)(void *ctx, const WCHAR *guest_path, char *out_path, size_t out_cap);
  // Guest memory bracket (mirrors mem.h memHostBegin / memHostEnd).
  // When non-NULL, DSTORAGE_DESTINATION_MEMORY.Buffer and DSTORAGE_SOURCE_MEMORY.Source
  // are interpreted as guest virtual addresses (uint64_t) bracketed via these hooks.
  void *(*mem_host_begin)(void *ctx, uint64_t va, uint64_t bytes, uint32_t access, uint64_t *bad);
  void (*mem_host_end)(void *ctx, uint64_t va, uint64_t bytes);
  // Fence signaling callback invoked in strict FIFO completion order.
  HRESULT (*signal_fence)(void *ctx, void *fence, uint64_t value);
  // Event signaling callback for EnqueueSetEvent and queue error event.
  void (*set_event)(void *ctx, HANDLE event);
  // Pluggable decompression callback (GDEFLATE / custom formats).
  // Return S_OK on success, E_NOTIMPL to fall back (built-in NONE/ZLIB) or fail explicitly.
  HRESULT (*decompress)(void *ctx, DSTORAGE_COMPRESSION_FORMAT format,
                        const void *src, size_t src_bytes,
                        void *dst, size_t dst_bytes,
                        size_t *out_bytes);
  const char *root_dir;
  uint32_t worker_threads; // 0 => default (4)
  // A console physical PFN (64 KiB page) to a writable host pointer (for DESTINATION_PHYSICAL_PAGES), held until phys_page_end:
  // no memMark/texSync race while it is written. A host without the two refuses such requests.
  void *(*phys_page_begin)(void *ctx, uint64_t pfn, uint32_t offset, uint32_t bytes);
  void (*phys_page_end)(void *ctx, uint64_t pfn);
  // Optional: a STATUS or EVENT command is retiring after >= 1 REQUEST retired since the previous call: every earlier REQUEST's destination writes
  // are complete (strict FIFO), and the guest cannot yet observe it (called off the queue lock, strictly BEFORE the STATUS entry is published / the
  // event is set). Hosts use it as a producer boundary (early read-only texture uploads). `reqs` = REQUESTs retired since the previous call.
  void (*on_batch_complete)(void *ctx, uint32_t reqs);
} XnDStorageHostOps;

// Create a separate factory with these host callbacks.
HRESULT xnativeDStorageCreateFactory(const XnDStorageHostOps *ops, REFIID riid, void **ppv);

// Public xcrdapi.dll entry points (matching census imports.tsv: XCRDAPI.dll!DStorageGetFactory).
HRESULT DStorageSetConfiguration(const DSTORAGE_CONFIGURATION *configuration);
HRESULT DStorageGetFactory(REFIID riid, void **ppv);

// Helper: configure default host ops used by singleton DStorageGetFactory().
void xnativeDStorageSetDefaultHostOps(const XnDStorageHostOps *ops);
void xnativeDStorageClearDefaultHostOps(void *ctx);

#ifdef __cplusplus
}
#endif

#endif
