// x86-64 to arm64 ahead-of-time block translator for Apple Silicon. Written from public ISA manuals only.
// Guest addresses are host addresses.
#ifndef CPU_AOT_H
#define CPU_AOT_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    CPU_OK = 0,
    CPU_ERR_UNKNOWN_OP,      /* undecodable or unimplemented: err.rip + err.bytes name it */
    CPU_ERR_TRUNCATED,       /* instruction runs past the end of the registered code range */
    CPU_ERR_BAD_LOCK,        /* LOCK on a non-lockable instruction (#UD) */
    CPU_ERR_JIT_FULL,        /* code cache exhausted */
    CPU_ERR_MISALIGNED,      /* CMPXCHG16B operand not 16-byte aligned (#GP), or split-lock */
    CPU_ERR_DIVIDE,          /* #DE */
    CPU_ERR_BAD_RIP,         /* control transfer outside every registered code range */
    CPU_ERR_TRAP,            /* INT3 / INT n / UD2: err.aux = vector (3, n, 6) */
    CPU_ERR_PRIV,            /* unsupported trap or direction flag */
    CPU_ERR_NOMEM,
    CPU_ERR_INTERNAL,
    CPU_ERR_ACCESS,          /* memory fault the fault callback attributed to the title: rip exact, aux = address */
    CPU_ERR_ORDER            /* the system refused the processor's own x86 order (CPU_TSO_HW, ask_order): nothing ran */
} cpu_status;

typedef struct {
    cpu_status status;
    uint64_t rip;            /* exact guest RIP of the offending instruction */
    uint8_t bytes[15];
    uint8_t nbytes;
    uint64_t aux;
    char msg[160];
} cpu_error;

/* HW: plain loads and stores, for threads on which the processor itself keeps x86's order (macOS 27, thread_set_x86_64_compat; granted only
 * to a program signed for it). LOCK operations, fences and the barriers around our own copies stay as in ELIDED. One mode for a
 * translator's whole life: every thread asks once, before its first translated instruction, and is not let in if it is refused. */
typedef enum { CPU_TSO_NONE = 0, CPU_TSO_ELIDED = 1, CPU_TSO_STRICT = 2, CPU_TSO_HW = 3 } cpu_tso_mode;

/* Who catches split accesses and memory faults: a Mach EXC_BAD_ACCESS server thread (falls back to SIGNAL if the kernel refuses),
 * a SIGBUS/SIGSEGV handler, or the embedder, which calls cpu_aot_fault() from its own multiplexer. Process-wide: first creator wins. */
typedef enum { CPU_FAULT_MACH = 0, CPU_FAULT_SIGNAL = 1, CPU_FAULT_EMBEDDER = 2 } cpu_fault_mode;

typedef struct {
    size_t cache_size;         /* total code memory over all slabs; 0 = 64 MiB */
    size_t slab_size;          /* 0 = 96 MiB, clamped to [64 KiB, 120 MiB] (B imm26 reach inside a slab). Slabs are mapped on demand. */
    cpu_fault_mode fault_mode;
    cpu_tso_mode tso;
    bool ask_order;            /* threads ask for the processor's order although the code keeps it itself (to price the switch); HW implies it */
    bool tso_rcpc;             /* LDAPR instead of LDAR for loads (sound for MOV) */
    bool tso_split_vec;        /* 16/32-byte vector accesses as ordered 8-byte LDAR/STLR halves: full TSO order without DMB,
                                  but not 16-byte single-copy atomic (the DMB form is, for aligned operands, via LSE2) */
    bool no_abi;               /* do not assume flags / YMM-high are dead across CALL/RET (Win64 ABI) */
    bool lazy_unknown;         /* unknown opcodes trap when reached instead of failing the compile */
    /* Optional MAP_JIT path for repeatedly faulting 64-bit release stores.
     * On the guest thread, attempt exactly one checked store without touching
     * faultable guest VAs. False means no effect, retry via the normal access.
     * Callback and context must remain valid until the translator is destroyed. */
    bool (*try_store64)(void *ctx, uint64_t addr, uint64_t value);
    void *store_ctx;
    // Same lifetime and context. For a hot scalar instruction the embedder may call perform(arg, alias) exactly once while it owns that access.
    // Return false without calling perform to use the normal fault path. addr is naturally aligned except for a plain load or store (never an
    // atomic): perform then copies bytewise and needs no alignment.
    bool (*try_scalar)(void *ctx, uint64_t addr, unsigned bytes, bool write,
                       void (*perform)(void *arg, void *alias), void *arg);
    /* Optional checked byte store for a protected page, on the fault
     * server or a promoted site. False leaves the instruction pending. */
    bool (*try_store8)(void *ctx, uint64_t addr, uint8_t value);
} cpu_config;

enum { CPU_RAX, CPU_RCX, CPU_RDX, CPU_RBX, CPU_RSP, CPU_RBP, CPU_RSI, CPU_RDI,
       CPU_R8, CPU_R9, CPU_R10, CPU_R11, CPU_R12, CPU_R13, CPU_R14, CPU_R15 };
enum { CPU_CF = 1, CPU_PF = 4, CPU_ZF = 0x40, CPU_SF = 0x80, CPU_OF = 0x800 };

typedef union { float f[8]; double d[4]; uint8_t u8[32]; uint16_t u16[16]; uint32_t u32[8]; uint64_t u64[4]; } cpu_ymm;

typedef struct cpu_aot cpu_aot;
typedef struct cpu_ctx cpu_ctx;

cpu_aot *cpu_aot_create(const cpu_config *cfg, cpu_error *err);
/* The processor's own x86 order, for the calling thread and its life. False: refused. Asked of the system once per thread. */
bool cpu_order_ask(void);
/* Would it be granted? Leaves the calling thread as it was. */
bool cpu_order_available(void);
unsigned cpu_order_threads(void);                 /* threads it was granted to */
void cpu_order_test(int (*set)(int on));          /* tests: stands in for the system's call; before any thread asks. NULL: the system's */
void cpu_aot_destroy(cpu_aot *a);
/* Register an executable guest range [base, base+size). `pdata` is optional: PE
 * RUNTIME_FUNCTION triples {begin,end,unwind} relative to image_base, sorted. */
cpu_status cpu_aot_add_code(cpu_aot *a, uint64_t base, size_t size, uint64_t image_base, const uint32_t *pdata, size_t npdata);
// Read-only image bytes: loads from here never need ordering.
cpu_status cpu_aot_add_rodata(cpu_aot *a, uint64_t base, size_t size);
/* AOT-compile the region containing guest entry `rip`. */
cpu_status cpu_aot_compile(cpu_aot *a, uint64_t rip, cpu_error *err);
/* Resolve every pending direct exit whose target is now compiled. Returns number patched. */
size_t cpu_aot_link(cpu_aot *a);

typedef struct {
    uint64_t regions, blocks, guest_insns, guest_bytes, host_bytes;
    uint64_t compile_ns;
    uint64_t chained, dispatches;
    uint64_t mem_total, mem_elided;   /* guest memory operands; unordered by proof */
    uint64_t align_patches, align_emulated;
    uint64_t align_kind[3][4];        /* align_patches by kind (loads, stores, stores of half a vector) and log2 of the size */
    uint64_t slabs, veneers, cross_slab, veneer_full; /* veneer_full: links left on the (slower, correct) link stub */
    uint64_t pcmap_bytes, thunks;
    uint64_t fault_repatched;         /* permission faults whose site was backpatched (to a B) since the fault: retried, never decoded */
    uint64_t fault_undecoded;         /* permission faults in translated code whose instruction did not decode (f->undecoded) */
    uint64_t bp_promoted;             /* alignment split stubs whose site became a scalar stub (by-hand faults off Mach) */
    uint64_t scalar_promoted;         /* all sites that became a scalar stub (bp_promoted included) */
    uint64_t scalar_stub_failed;      /* promotion attempts that built no stub (slow pool full or site changed); retried */
    uint64_t piece_exits;             /* direct exits into another .pdata piece of a function, not translated yet: flags and upper halves kept */
    bool piece_tail;                  /* XNATIVE_PIECE_TAIL=1: they are counted, but treated as tail calls */
} cpu_stats;
void cpu_aot_stats(const cpu_aot *a, cpu_stats *out);
/* Exact guest RIP of the instruction whose host code contains pc (hot code and split-access stubs); false for anything else. */
bool cpu_aot_host_to_guest_rip(cpu_aot *a, const void *pc, uint64_t *rip);

typedef enum {
    CPU_FAULT_RETRY = 0,    /* memory is fixed up: run the instruction again */
    CPU_FAULT_BY_HAND,      /* perform the access through f->hand (a host alias of f->addr) and continue */
    CPU_FAULT_TITLE,        /* guest exception: leave guest code, cpu_call/cpu_resume return CPU_ERR_ACCESS with guest state in the context */
    CPU_FAULT_NOT_OURS      /* next handler */
} cpu_fault_action;
enum { CPU_ACCESS_R = 1, CPU_ACCESS_W = 2 };
typedef struct cpu_fault {
    cpu_aot *aot; cpu_ctx *ctx;
    uint64_t host_pc, guest_rip, addr;  /* addr: first byte of the access when in_jit, else the faulting address */
    uint64_t fault_addr;                /* byte the hardware reported */
    uint32_t bytes, access;             /* from the host instruction; 0 when it is not in translated code */
    bool in_jit;                        /* false: in a CRT thunk or runtime helper; guest_rip is that thunk / instruction */
    bool can_raise;                     /* CPU_FAULT_TITLE is possible here (not inside an embedder callback) */
    bool undecoded;                     /* in_jit, but the host instruction did not decode: bytes/access unknown, CPU_FAULT_BY_HAND
                                         * cannot be served; answer RETRY (after granting enough for any access) or TITLE. The 3rd
                                         * undecoded fault in a row of one context at one host pc and 4 KiB unit (no other fault
                                         * between) is fatal (logged with the word): a retry that cannot succeed. */
    uint64_t gpr[16];                   /* guest registers at the fault (in_jit only) */
    uint32_t thread;                    /* Mach port name of the faulting thread */
    void *hand;                         /* out, CPU_FAULT_BY_HAND */
    void (*done)(void *user, struct cpu_fault *f); /* out, optional: called on the same thread once the by-hand access is over (memFaultDone) */
} cpu_fault;
/* Runs on one of CPU_FAULT_SERVERS server threads (SIGNAL mode: on the faulting thread). cpu_aot holds no lock across it, and it may block on
 * other guest threads, which can fault meanwhile, as long as fewer than CPU_FAULT_SERVERS callbacks block at once. It must not touch memory that can fault. */
enum { CPU_FAULT_SERVERS = 8 };
typedef cpu_fault_action (*cpu_fault_cb)(void *user, cpu_fault *f);
void cpu_aot_set_fault_cb(cpu_aot *a, cpu_fault_cb cb, void *user);
/* Embedder multiplexer hook: `thread` is suspended in an exception. True = state updated, resume it. */
bool cpu_aot_fault(uint32_t thread, int64_t code, uint64_t addr);
cpu_fault_mode cpu_aot_fault_mode_active(void);

// Calls reaching guest_rip run host code.
typedef enum {
    CPU_THUNK_GENERIC = 0,
    CPU_THUNK_F1 = 5,     /* float (*)(float):          XMM0 -> XMM0 (upper 96 bits zeroed) */
    CPU_THUNK_F2,     /* float (*)(float, float):   XMM0, XMM1 -> XMM0 (upper 96 bits zeroed) */
    CPU_THUNK_D1,     /* double (*)(double):        XMM0 -> XMM0 (upper 64 bits zeroed) */
    CPU_THUNK_D2,     /* double (*)(double, double): XMM0, XMM1 -> XMM0 (upper 64 bits zeroed) */
    CPU_THUNK_FAST3   /* uint64_t (*)(rcx, rdx, r8, user, ctx) -> RAX (leaf C fast-call) */
} cpu_thunk_kind;
typedef void (*cpu_host_fn2)(cpu_ctx *ctx, void *user);
cpu_status cpu_aot_add_thunk2(cpu_aot *a, uint64_t guest_rip, cpu_host_fn2 fn, void *user);
typedef float (*cpu_f1_fn)(float);
typedef float (*cpu_f2_fn)(float, float);
typedef double (*cpu_d1_fn)(double);
typedef double (*cpu_d2_fn)(double, double);
typedef uint64_t (*cpu_fast3_fn)(uint64_t rcx, uint64_t rdx, uint64_t r8, void *user, cpu_ctx *ctx);
cpu_status cpu_aot_add_thunk_f1(cpu_aot *a, uint64_t guest_rip, cpu_f1_fn fn);
cpu_status cpu_aot_add_thunk_f2(cpu_aot *a, uint64_t guest_rip, cpu_f2_fn fn);
cpu_status cpu_aot_add_thunk_d1(cpu_aot *a, uint64_t guest_rip, cpu_d1_fn fn);
cpu_status cpu_aot_add_thunk_d2(cpu_aot *a, uint64_t guest_rip, cpu_d2_fn fn);
cpu_status cpu_aot_add_thunk_fast3(cpu_aot *a, uint64_t guest_rip, cpu_fast3_fn fn, void *user);

cpu_ctx *cpu_ctx_create(cpu_aot *a);
void cpu_ctx_destroy(cpu_ctx *c);
void cpu_ctx_flush(cpu_ctx *c);
uint64_t *cpu_ctx_gpr(cpu_ctx *c);          /* 16 entries, CPU_RAX.. order */
void *cpu_ctx_xmm(cpu_ctx *c);              /* 16 contiguous 16-byte XMM0..XMM15 low halves */
void cpu_ctx_get_ymm(const cpu_ctx *c, unsigned i, cpu_ymm *out);
void cpu_ctx_set_ymm(cpu_ctx *c, unsigned i, const cpu_ymm *in);
uint32_t cpu_ctx_flags(const cpu_ctx *c);   /* CF|PF|ZF|SF|OF */
void cpu_ctx_set_flags(cpu_ctx *c, uint32_t f);
void cpu_ctx_set_gs(cpu_ctx *c, uint64_t base);
void cpu_ctx_set_mxcsr(cpu_ctx *c, uint32_t mxcsr);

/* Call guest code at rip: pushes a magic return address on the guest stack and
 * runs until it is popped. Re-entrant from generic thunks. */
cpu_status cpu_call(cpu_ctx *c, uint64_t rip, cpu_error *err);
/* Continue guest code at rip with the registers in the context, pushing nothing: resume after CPU_ERR_ACCESS once the
 * embedder has unwound to a handler. The frame of the original cpu_call is still on the guest stack. */
cpu_status cpu_resume(cpu_ctx *c, uint64_t rip, cpu_error *err);

const char *cpu_status_name(cpu_status s);

#ifdef __cplusplus
}
#endif
#endif
