// Win64 two-phase SEH, C++ exceptions (__C_specific_handler, __CxxFrameHandler3, __CxxFrameHandler4), VEH, the Rtl* unwind functions, and TLS growth,
// on top of os_pe.h.
#ifndef OS_EH_H
#define OS_EH_H

#include <stdint.h>
#include <stddef.h>
#include "os_pe.h"

#ifdef __cplusplus
extern "C" {
#endif

#define OS_STATUS_GUARD_PAGE_VIOLATION      0x80000001u
#define OS_STATUS_UNWIND_CONSOLIDATE        0x80000029u
#define OS_STATUS_ACCESS_VIOLATION          0xC0000005u
#define OS_EH_EXCEPTION_NUMBER              0xE06D7363u // MSVC C++ EH ('msc' | 0xE0000000)
#define OS_EH_MAGIC_NUMBER1                 0x19930520u
#define OS_EH_MAGIC_NUMBER2                 0x19930521u
#define OS_EH_MAGIC_NUMBER3                 0x19930522u

// ExceptionRecord.ExceptionFlags
#define OS_EXCEPTION_NONCONTINUABLE         0x01u
#define OS_EXCEPTION_UNWINDING              0x02u
#define OS_EXCEPTION_EXIT_UNWIND            0x04u
#define OS_EXCEPTION_TARGET_UNWIND          0x20u
#define OS_EXCEPTION_COLLIDED_UNWIND        0x40u
#define OS_EXCEPTION_UNWIND                 0x66u

// SEH Filter return values
#define OS_EXCEPTION_CONTINUE_EXECUTION     (-1)
#define OS_EXCEPTION_CONTINUE_SEARCH        (0)
#define OS_EXCEPTION_EXECUTE_HANDLER        (1)

// Handler disposition values (EXCEPTION_DISPOSITION)
typedef enum {
  OS_DISP_CONTINUE_EXECUTION = 0,
  OS_DISP_CONTINUE_SEARCH    = 1,
  OS_DISP_COLLIDED_UNWIND    = 3
} OsExceptionDisposition;

// Overall dispatch outcome
typedef enum {
  OS_EH_DISPATCH_HANDLED            = 0, // Target __except / catch selected; ctx updated to handler
  OS_EH_DISPATCH_CONTINUE_EXECUTION = 1, // Filter/VEH requested resuming execution; ctx ready
  OS_EH_DISPATCH_UNHANDLED          = 2, // No handler accepted; UnhandledExceptionFilter ran
  OS_EH_DISPATCH_ERROR              = 3  // Corrupt metadata, stack error, or noncontinuable violation
} OsEhDispatchStatus;

#define OS_EXCEPTION_MAXIMUM_PARAMETERS 15

typedef struct {
  uint32_t ExceptionCode;
  uint32_t ExceptionFlags;
  uint64_t ExceptionRecord; // Guest VA of nested record or 0
  uint64_t ExceptionAddress;
  uint32_t NumberParameters;
  uint32_t _pad;
  uint64_t ExceptionInformation[OS_EXCEPTION_MAXIMUM_PARAMETERS];
} OsExceptionRecord;

typedef struct {
  OsExceptionRecord *ExceptionRecord;
  OsX64Context *ContextRecord;
} OsExceptionPointers;

typedef struct {
  uint64_t ControlPc;
  uint64_t ImageBase;
  OsRuntimeFunction FunctionEntry;
  uint64_t EstablisherFrame;
  uint64_t TargetIp;
  OsX64Context *ContextRecord;
  uint64_t LanguageHandler;
  uint64_t HandlerData;
  uint32_t ScopeIndex;
  uint32_t Flags;
  uint64_t CatchReturnIp; // Set by C++ EH when a catch funclet completes
} OsDispatcherContext;

// Calls back into guest code.
typedef struct OsEhRuntime OsEhRuntime;

// Invokes an SEH __except filter expression at `filter_va`.
// Returns OS_EXCEPTION_EXECUTE_HANDLER (1), OS_EXCEPTION_CONTINUE_SEARCH (0),
// or OS_EXCEPTION_CONTINUE_EXECUTION (-1).
typedef int32_t (*OsEhCallFilterFn)(void *ctx, uint64_t filter_va,
                                    const OsExceptionPointers *ptrs,
                                    uint64_t establisher_frame);

// Invokes an SEH __finally termination handler at `finally_va`.
typedef void (*OsEhCallFinallyFn)(void *ctx, uint64_t finally_va,
                                  int abnormal_termination,
                                  uint64_t establisher_frame);

// Invokes a C++ destructor / unwind cleanup funclet at `action_va`.
// If `has_obj` is 1, `obj_va` is the object address (RCX); otherwise `establisher_frame` is passed.
typedef void (*OsEhCallDtorFn)(void *ctx, uint64_t action_va,
                               uint64_t obj_va, uint64_t establisher_frame, int has_obj);

// Invokes a C++ catch handler funclet at `handler_va`, returning continuation IP (or 0 to use table).
typedef uint64_t (*OsEhCallCatchFn)(void *ctx, uint64_t handler_va,
                                    uint64_t establisher_frame, uint64_t exc_obj_va);

// Invokes a Vectored Exception Handler or UnhandledExceptionFilter.
typedef int32_t (*OsEhVectoredFn)(void *ctx, OsExceptionPointers *ptrs);

// Invokes a custom guest personality routine (if handler_va is not a built-in personality).
typedef OsExceptionDisposition (*OsEhPersonalityFn)(
    OsEhRuntime *rt, OsExceptionRecord *exc_rec, uint64_t establisher_frame,
    OsX64Context *ctx, OsDispatcherContext *dc);

typedef struct {
  void *user_ctx;
  OsEhCallFilterFn call_filter;
  OsEhCallFinallyFn call_finally;
  OsEhCallDtorFn call_dtor;
  OsEhCallCatchFn call_catch;
  OsEhPersonalityFn call_custom_personality;
} OsEhCallbacks;

// FH4 (MSVC __CxxFrameHandler4), decoded.
enum {
  OS_FH4_UW_NOUW        = 0,
  OS_FH4_UW_DTOR_OBJ    = 1,
  OS_FH4_UW_DTOR_PTROBJ = 2,
  OS_FH4_UW_RVA         = 3
};

typedef struct {
  int32_t next_offset;   // Delta to outer state (nextState = curState - next_offset)
  uint8_t type;          // OS_FH4_UW_*
  int32_t action_rva;    // Destructor / funclet RVA
  uint32_t object_off;   // Establisher-frame relative offset to object (or ptr to object)
} OsFh4UnwindEntry;

typedef struct {
  uint32_t adjectives;
  int32_t disp_type;     // RVA to TypeDescriptor (0 if catch-all)
  uint32_t disp_catch_obj;
  int32_t disp_of_handler;
  uint8_t cont_count;
  uint8_t cont_is_rva;
  uint32_t cont_addr[2]; // RVA if cont_is_rva, else offset from function begin
  uint8_t has_type;
  uint8_t has_catch_obj;
} OsFh4Handler;

typedef struct {
  uint32_t try_low;
  uint32_t try_high;
  uint32_t catch_high;
  int32_t disp_handler_array;
  OsFh4Handler *handlers;
  uint32_t nhandlers;
} OsFh4TryBlock;

typedef struct {
  uint32_t rva;          // Absolute RVA (func_begin + accumulated deltas)
  int32_t state;         // State index (-1 .. N)
} OsFh4IpState;

typedef struct {
  uint8_t header;
  uint32_t bbt_flags;
  int32_t disp_unwind_map;
  int32_t disp_try_block_map;
  int32_t disp_ip_to_state_map;
  uint32_t disp_frame;
  OsFh4UnwindEntry *unwind_map;
  uint32_t nunwind;
  OsFh4TryBlock *try_blocks;
  uint32_t ntry;
  OsFh4IpState *ip_states;
  uint32_t nip_states;
} OsFh4FuncInfo;

OsEhRuntime *osEhCreate(OsSpace *space, const OsEhCallbacks *cbs);
void osEhDestroy(OsEhRuntime *rt);

// Register guest VAs that correspond to built-in Win64/MSVC personality routines:
//   __C_specific_handler, __CxxFrameHandler3, __CxxFrameHandler4.
void osEhRegisterPersonalities(OsEhRuntime *rt,
                               uint64_t va_c_specific_handler,
                               uint64_t va_cxx_frame_handler3,
                               uint64_t va_cxx_frame_handler4);

OsEhDispatchStatus osRtlUnwindEx(OsEhRuntime *rt, uint64_t target_frame, uint64_t target_ip,
                                 OsExceptionRecord *exc_rec, uint64_t return_value,
                                 OsX64Context *ctx, OsDiag *diag);

// Two-phase dispatch: VEH, SEH, UnhandledExceptionFilter; RaiseException.
OsEhDispatchStatus osEhDispatchException(OsEhRuntime *rt, OsExceptionRecord *exc_rec,
                                         OsX64Context *ctx, OsDiag *diag);

OsEhDispatchStatus osEhRaiseException(OsEhRuntime *rt, uint32_t code, uint32_t flags,
                                      uint32_t nparams, const uint64_t *params,
                                      OsX64Context *ctx, OsDiag *diag);

// Vectored Exception Handling (AddVectoredExceptionHandler / RemoveVectoredExceptionHandler)
void *osEhAddVectoredHandler(OsEhRuntime *rt, uint32_t first, OsEhVectoredFn fn, void *ctx);
uint32_t osEhRemoveVectoredHandler(OsEhRuntime *rt, void *handle);

// Unhandled Exception Filter (SetUnhandledExceptionFilter / UnhandledExceptionFilter)
int32_t osEhUnhandledExceptionFilter(OsEhRuntime *rt, OsExceptionPointers *ptrs);

OsExceptionDisposition osCSpecificHandler(OsEhRuntime *rt, OsExceptionRecord *exc_rec,
                                          uint64_t establisher_frame, OsX64Context *ctx,
                                          OsDispatcherContext *dc);

OsExceptionDisposition osCxxFrameHandler3(OsEhRuntime *rt, OsExceptionRecord *exc_rec,
                                          uint64_t establisher_frame, OsX64Context *ctx,
                                          OsDispatcherContext *dc);

OsExceptionDisposition osCxxFrameHandler4(OsEhRuntime *rt, OsExceptionRecord *exc_rec,
                                          uint64_t establisher_frame, OsX64Context *ctx,
                                          OsDispatcherContext *dc);

// [EH]: C++ exceptions thrown, those for which a catch block was found, and those of them that __CxxFrameHandler4 caught.
typedef struct { uint64_t thrown, caught, fh4; } OsEhCounts;
OsEhCounts osEhCounts(void);

// Bounds-checked FH4 decoder; tests call it directly.
int osFh4ReadUnsigned(const uint8_t *buf, size_t len, size_t *pos, uint32_t *out);
int osFh4Decode(const OsSpace *space, uint64_t image_base, uint32_t func_begin_rva,
                uint32_t func_info_rva, OsFh4FuncInfo *out, OsDiag *diag);
void osFh4Free(OsFh4FuncInfo *info);

// Bounds-checked SCOPE_TABLE validator; rejects corrupt or overflowing tables.
typedef struct {
  uint32_t begin_rva;
  uint32_t end_rva;
  uint32_t handler_rva;
  uint32_t jump_target_rva;
} OsScopeRecord;

int osSehValidateScopeTable(const OsSpace *space, uint64_t image_base, uint64_t table_va,
                            uint32_t *count_out, OsDiag *diag);

// VCRUNTIME140 C++ EH state helpers
int osEhStdTypeInfoCompare(const char *lhs, const char *rhs);

// TLS growth (src/os/os_tls_grow.c).
enum { OS_TLS_MAX_SLOTS = 1024 };

typedef struct {
  uint64_t va;
  uint64_t bytes;
} OsTlsAlloc;

typedef struct {
  OsThread base;                  // teb, initial tls_vector, reservation
  uint64_t current_vector_va;     // Current TEB+0x58 pointer (may be dynamically grown)
  uint32_t vector_cap;            // Current slot count in current_vector_va (starts at 64)
  uint64_t *slot_va;              // Host mirror of per-slot block VAs [0..vector_cap-1]
  OsTlsAlloc *allocs;             // Dynamic reservations owned by this thread (freed on destroy)
  uint32_t nallocs, alloc_cap;
  uint32_t tid;
  int active;
} OsTlsThreadState;

typedef struct OsTlsRegistry OsTlsRegistry;

OsTlsRegistry *osTlsRegistryCreate(void);
void osTlsRegistryDestroy(OsTlsRegistry *reg, OsSpace *space);

// Register a newly created OsThread with the dynamic TLS registry.
OsErr osTlsThreadRegister(OsTlsRegistry *reg, OsSpace *space, const OsThread *base_thread,
                          uint32_t tid, OsTlsThreadState **out, OsDiag *diag);

// Unregister and release dynamic TLS allocations (caller or helper releases base_thread).
OsErr osTlsThreadUnregister(OsTlsRegistry *reg, OsSpace *space, OsTlsThreadState *ts,
                            int destroy_base, OsDiag *diag);

// Dynamically assign TLS indices for any late-loaded modules (supports >64 slots if needed).
OsErr osTlsAssignLateModules(OsTlsRegistry *reg, OsSpace *space, OsDiag *diag);

// Dynamically expand a single thread's TLS pointer array and populate any missing module TLS slots
// WITHOUT invalidating or relocating existing TLS block pointers.
OsErr osTlsGrowThread(OsTlsRegistry *reg, OsSpace *space, OsTlsThreadState *ts,
                      uint32_t min_slots, OsDiag *diag);

// Grow all live registered threads after a late DLL load.
OsErr osTlsGrowAllThreads(OsTlsRegistry *reg, OsSpace *space, uint32_t min_slots, OsDiag *diag);

// Query the current guest VA of slot `tls_index` for thread `ts` (0 if unassigned).
uint64_t osTlsGetSlotVa(OsTlsRegistry *reg, const OsTlsThreadState *ts, uint32_t tls_index);

#ifdef __cplusplus
}
#endif

#endif
