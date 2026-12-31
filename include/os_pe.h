// PE32+ loader, import resolver, x64 unwinder, TLS/TEB builder. Written from the public PE/COFF and x64 ABI documents and from the game's images.
#ifndef OS_PE_H
#define OS_PE_H
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#ifdef __cplusplus
extern "C" {
#endif

// Memory adapter: the numbers and semantics of mem.h, under names that do not collide with it.
#define OS_MEM_LO   0x8000000000ull
#define OS_MEM_HI   0xff00000000ull
#define OS_MEM_PAGE 65536ull
#define OS_MEM_UNIT 4096ull
enum { OS_R = 1, OS_W = 2, OS_X = 4, OS_GUARD = 8, OS_GPU = 16 };
enum { OS_FREE, OS_RESERVED, OS_COMMITTED, OS_MAPPED };
typedef struct { uint64_t base, bytes; uint32_t rights; int state; } OsMemInfo;
typedef struct {
  void *ctx;
  int (*reserve)(void *, uint64_t va, uint64_t bytes, uint64_t align, uint64_t lo, uint64_t hi, uint64_t *out); // 0 = ok, else a MemErr
  int (*release)(void *, uint64_t va, uint64_t bytes);
  int (*commit)(void *, uint64_t va, uint64_t bytes, uint32_t rights);
  int (*protect)(void *, uint64_t va, uint64_t bytes, uint32_t rights, uint32_t *old_first);
  void *(*hostBegin)(void *, uint64_t va, uint64_t bytes, uint32_t access, uint64_t *bad); // at most one bracket per thread
  void (*hostEnd)(void *, uint64_t va, uint64_t bytes);
  void (*query)(void *, uint64_t va, OsMemInfo *);
  int (*hostRead)(void *, uint64_t va, void *dst, uint64_t bytes, uint64_t *bad);        // optional fast path (1=ok, 0=fail)
  int (*hostWrite)(void *, uint64_t va, const void *src, uint64_t bytes, uint64_t *bad); // optional fast path (1=ok, 0=fail)
} OsMemOps;

// Every failure is a code plus a filled OsDiag.
#define OS_ERRORS(X) \
  X(OK) X(ARG) X(NOMEM) X(MEM) X(PLACEMENT) \
  X(TRUNCATED) X(DOS_MAGIC) X(PE_MAGIC) X(MACHINE) X(OPT_MAGIC) X(OPT_SIZE) X(HEADER) X(ALIGNMENT) X(IMAGE_SIZE) \
  X(SECTION_BOUNDS) X(SECTION_OVERLAP) X(PROTECTION) X(DIRECTORY) \
  X(RELOC_STRIPPED) X(RELOC_BLOCK) X(RELOC_TYPE) X(RELOC_RANGE) \
  X(EXPORT_DIR) X(EXPORT_MISSING) X(FORWARDER) X(FORWARD_CYCLE) \
  X(IMPORT_DIR) X(IMPORT_SCRUBBED) X(IMPORT_UNRESOLVED) X(DELAY_ATTR) X(MODULE_DUP) X(MODULE_LIMIT) \
  X(PDATA_SIZE) X(PDATA_ORDER) X(PDATA_RANGE) \
  X(UNWIND_RANGE) X(UNWIND_VERSION) X(UNWIND_FLAGS) X(UNWIND_OPCODE) X(UNWIND_CODES) X(UNWIND_PROLOG) \
  X(UNWIND_CHAIN) X(UNWIND_FRAME) X(UNWIND_HANDLER) X(UNWIND_INDIRECT) \
  X(SEH_NO_MODULE) X(SEH_STACK) X(SEH_EPILOG) \
  X(TLS_RANGE) X(TLS_INDEX) X(TLS_CALLBACK) X(TLS_ALIGN) X(TLS_LIMIT) X(THREAD_STACK)
typedef enum {
#define X(n) OS_E_##n,
  OS_ERRORS(X)
#undef X
  OS_E_COUNT
} OsErr;
#define OS_OK OS_E_OK
typedef struct { OsErr code; uint64_t at, aux; char text[240]; } OsDiag; // at: the RVA, VA or file offset the text names
const char *osErrName(OsErr);

// Parsed image: a validated view of file bytes. The bytes are borrowed and must outlive it.
enum { OS_DIR_EXPORT = 0, OS_DIR_IMPORT = 1, OS_DIR_EXCEPTION = 3, OS_DIR_SECURITY = 4, OS_DIR_RELOC = 5, OS_DIR_TLS = 9, OS_DIR_IAT = 12, OS_DIR_DELAY = 13 };
typedef struct { uint32_t rva, size; } OsDir;
typedef struct {
  char name[9];
  uint32_t va, vsize, raw_off, raw_size, flags;
  uint32_t map_size; // 4 KiB-rounded bytes the section occupies
  uint32_t file_size; // bytes of it that come from the file
  uint32_t rights;
} OsSection;
enum { OS_MAX_SECTIONS = 96 };
typedef struct {
  const uint8_t *file;
  uint64_t file_bytes, image_base;
  uint32_t image_size, header_size, entry_rva, timestamp;
  uint16_t coff_flags, dll_flags, subsystem;
  uint32_t nsections, ndirs;
  OsDir dir[16];
  OsSection section[OS_MAX_SECTIONS];
} OsImage;
enum { OS_PARSE_ALLOW_WX = 1 }; // otherwise a writable and executable section is OS_E_PROTECTION
OsErr osPeParse(const void *file, uint64_t bytes, uint32_t flags, OsImage *, OsDiag *);
const uint8_t *osPePtr(const OsImage *, uint32_t rva, uint32_t bytes); // NULL unless all of it is file-backed in one section (or the header)
const char *osPeStr(const OsImage *, uint32_t rva);                    // NULL unless NUL-terminated inside its section
const OsSection *osPeSection(const OsImage *, uint32_t rva);

typedef struct {
  uint32_t blocks, absolute, high, low, highlow, dir64;
  uint32_t interior_absolute, interior_page; // ABSOLUTE entries that are not a block's final pad: evidence of scrubbed fixups
} OsRelocStats;
OsErr osRelocScan(const OsImage *, OsRelocStats *, OsDiag *); // validates every entry, changes nothing
int osRelocCovers(const OsImage *, uint32_t rva);              // a DIR64 fixup sits exactly here

enum { OS_MAX_TLS_CALLBACKS = 64, OS_MAX_MODULES = 64 };
typedef struct {
  int present;
  uint32_t start_rva, raw_bytes, zero_bytes, align, index_rva, ncallbacks, callback_rva[OS_MAX_TLS_CALLBACKS];
} OsTlsInfo;
OsErr osTlsParse(const OsImage *, OsTlsInfo *, OsDiag *);

typedef struct {
  char name[128];
  OsImage img;
  uint64_t base, delta, reserved_bytes; // delta = base - ImageBase (mod 2^64)
  OsRelocStats reloc;
  OsTlsInfo tls;
  uint32_t tls_index; // valid after osTlsAssign when tls.present
  int tls_assigned, bound;
} OsModule;
typedef struct { OsMemOps mem; OsModule *module[OS_MAX_MODULES]; uint32_t nmodules, ntls; uint64_t peb; } OsSpace;
void osSpaceInit(OsSpace *, const OsMemOps *);
void osSpaceDestroy(OsSpace *);
typedef struct {
  const char *name;      // NULL: the name in the export directory
  uint64_t base;         // 0: ImageBase if usable, else chosen. Nonzero: exactly here or OS_E_PLACEMENT
  uint32_t parse_flags;
  int force_relocate;    // skip ImageBase even when usable
} OsLoadOpts;
OsErr osLoad(OsSpace *, const void *file, uint64_t bytes, const OsLoadOpts *, OsModule **, OsDiag *);
OsErr osUnload(OsSpace *, OsModule *, OsDiag *);
OsModule *osFindModule(const OsSpace *, const char *name); // case-insensitive, ".dll" implied
OsModule *osModuleAt(const OsSpace *, uint64_t va);

typedef struct { uint32_t ordinal, rva; const char *forward; } OsExport; // forward: "dll.name" or "dll.#n", else NULL
OsErr osExportByName(const OsImage *, const char *name, OsExport *, OsDiag *);
OsErr osExportByOrdinal(const OsImage *, uint32_t ordinal, OsExport *, OsDiag *);
OsErr osExportCount(const OsImage *, uint32_t *functions, uint32_t *names, const char **dll, OsDiag *); // validates the whole directory
typedef struct {
  void *ctx;
  int (*resolve)(void *ctx, const char *dll, const char *name, uint32_t ordinal, uint64_t *va); // 1 = resolved. name NULL: by ordinal
} OsResolver;
// Follows forwarders through loaded modules, then `host`. *module is UINT32_MAX when the host supplied it.
OsErr osExportResolve(const OsSpace *, const OsResolver *host, const char *dll, const char *name, uint32_t ordinal, uint64_t *va, uint32_t *module, OsDiag *);

typedef enum { OS_IMPORT_DIRECTORY, OS_IMPORT_RECOVERED, OS_IMPORT_DELAY } OsImportSource;
typedef enum { OS_BY_NONE, OS_BY_MODULE, OS_BY_HOST, OS_BY_DIAGNOSTIC } OsProvider;
typedef struct {
  uint32_t module;       // index given to osImportCollect
  OsImportSource source;
  const char *dll, *name; // name NULL: by ordinal
  uint32_t ordinal, hint, iat_rva;
  OsProvider provider;
  uint32_t target_module;
  uint64_t target;
  OsErr why;
} OsImport;
typedef struct { OsImport *rows; uint32_t n, cap, unresolved, descriptors, delay_descriptors; } OsImportTable;
void osImportFree(OsImportTable *);
// Some images have their import directory pointed at a terminator put in when they were dumped. Such an image has IAT slots no descriptor accounts
// for, which is OS_E_IMPORT_SCRUBBED unless this flag asks for the descriptors before the terminator; those must then account for every slot.
enum { OS_IMPORT_RECOVER = 1 };
OsErr osImportCollect(const OsImage *, uint32_t module, uint32_t flags, OsImportTable *, OsDiag *);
typedef struct {
  uint32_t import_flags;
  OsResolver host;       // resolve NULL: none
  OsResolver diagnostic; // asked only after everything else; its answers are marked OS_BY_DIAGNOSTIC
  int bind_delay;        // resolve and bind delay imports now; otherwise their slots keep the image's own lazy thunks
} OsBindOpts;
// Resolves every import of every unbound module; writes nothing unless all resolve (OS_E_IMPORT_UNRESOLVED, rows with provider NONE).
OsErr osBind(OsSpace *, const OsBindOpts *, OsImportTable *, OsDiag *);

typedef struct { uint32_t begin, end, unwind; } OsRuntimeFunction;
enum { UWOP_PUSH_NONVOL, UWOP_ALLOC_LARGE, UWOP_ALLOC_SMALL, UWOP_SET_FPREG, UWOP_SAVE_NONVOL, UWOP_SAVE_NONVOL_FAR, UWOP_EPILOG,
       UWOP_SPARE, UWOP_SAVE_XMM128, UWOP_SAVE_XMM128_FAR, UWOP_PUSH_MACHFRAME };
enum { UNW_FLAG_EHANDLER = 1, UNW_FLAG_UHANDLER = 2, UNW_FLAG_CHAININFO = 4 };
typedef struct { uint8_t offset, op, info; uint32_t value; } OsUnwindOp; // value: bytes allocated, or a save's byte offset, or an epilog's distance from the end
typedef struct {
  uint8_t version, flags, prolog, frame_reg;
  uint32_t frame_offset, nops, handler_rva, handler_data_rva;
  OsRuntimeFunction chain;
  OsUnwindOp ops[255];
} OsUnwindInfo;
typedef struct { uint64_t lo, hi; } OsXmm;
enum { OS_RAX, OS_RCX, OS_RDX, OS_RBX, OS_RSP, OS_RBP, OS_RSI, OS_RDI };
typedef struct { uint64_t gpr[16], rip; OsXmm xmm[16]; } OsX64Context; // gpr in hardware order
typedef struct {
  uint32_t module; OsRuntimeFunction fn; uint64_t establisher;
  uint32_t flags, handler_rva, handler_data_rva;
  int leaf, epilog, machframe;
} OsUnwindResult;
OsErr osSehTable(const OsImage *, uint32_t *functions, OsDiag *);
OsErr osSehLookup(const OsImage *, uint32_t rva, OsRuntimeFunction *, int *found, OsDiag *);
OsErr osSehDecode(const OsImage *, uint32_t unwind_rva, OsUnwindInfo *, OsDiag *);
OsErr osSehUnwind(const OsSpace *, OsX64Context *, OsUnwindResult *, OsDiag *); // one frame; the context is untouched on failure

enum { OS_TEB_STACK_BASE = 0x08, OS_TEB_STACK_LIMIT = 0x10, OS_TEB_SELF = 0x30, OS_TEB_PID = 0x40, OS_TEB_TID = 0x48,
       OS_TEB_TLS = 0x58, OS_TEB_PEB = 0x60, OS_TEB_LAST_ERROR = 0x68, OS_TEB_BYTES = 0x2000, OS_PEB_IMAGE_BASE = 0x10 };
OsErr osTlsAssign(OsSpace *, OsDiag *); // indices in load order, so the title (loaded first) has index 0; writes *AddressOfIndex
OsErr osProcessInit(OsSpace *, const OsModule *title, OsDiag *); // the PEB
typedef struct { uint64_t stack_base, stack_limit, pid, tid; } OsThreadParams;
typedef struct { uint64_t teb, tls_vector, tls_block[OS_MAX_MODULES], reservation, reserved_bytes; } OsThread; // teb is the gs base
OsErr osThreadCreate(OsSpace *, const OsThreadParams *, OsThread *, OsDiag *);
OsErr osThreadDestroy(OsSpace *, OsThread *, OsDiag *);

#ifdef __cplusplus
}
#endif
#endif
