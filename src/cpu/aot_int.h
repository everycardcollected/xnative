/* Definitions shared by the translator's files. */
#ifndef AOT_INT_H
#define AOT_INT_H
#include "arm64_emit.h"
#include "cpu_aot.h"
#include "x86_dec.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>

/* fixed register map
 * rcx x0  rdx x1  r8 x2  r9 x3  rax x4  r10 x5  r11 x6   (Win64 volatile; args line up with AAPCS64)
 * rbx x19 rbp x20 rsi x21 rdi x22 r12 x23 r13 x24 r14 x25 r15 x26  (nonvolatile in both ABIs)
 * rsp x27, ctx x28, shadow return stack x29, PF source byte x7, x8-x17/x30 scratch, x18 untouched
 * XMMn -> Vn;  YMMn[255:128] -> V(16+n) for n<=9, ctx memory for n>=10;  V26-V31 scratch
 * NZCV holds guest flags; canonical polarity at block boundaries: C = !CF (x86 SUB/CMP shape). */
extern const uint8_t G2H[16];
enum { R_CTX = 28, R_SHADOW = 29, R_PF = 7, R_SP = 27, HI_PINNED = 10, VT0 = 26 };
#define MAGIC_RET 0x00007FFFDEAD0000ull

enum { SCALAR_PAGE_BITS = 16, SCALAR_HOT_SHIFT = 3, SCALAR_SETS = 512, SCALAR_WAYS = 4 };
struct cpu_ctx {
    _Alignas(16) uint8_t v[32][16]; /* [0..15] XMM, [16..31] YMM high halves; first so STP reaches every half */
    uint64_t gpr[16];
    _Alignas(16) uint8_t xscr[16];
    uint64_t nzcv, pf, rip, fpcr_guest, fpcr_host, shadow;
    uint64_t jcache, gs_base;
    uint64_t status, err_rip, err_aux;
    uint64_t ea;
    uint64_t host_sp;                /* host SP inside enter(): where a faulting leaf helper is cut off */
    cpu_aot *aot;
    uint32_t mxcsr;
    uint32_t host_busy;              /* >0: embedder callback or compiler on the stack; it cannot be cut off */
    uint64_t ud_pc, ud_unit; uint32_t ud_n; /* fault_core: undecoded faults in a row at one host pc and 4 KiB unit (the livelock bound) */
    _Atomic uint32_t tid;            /* Mach thread running this context */
    _Atomic uint64_t dispatches;     /* per-context jcache misses, folded on destroy/stats */
    struct cpu_ctx *next;
    uint8_t *shadow_mem;
    cpu_error err;
    /* fault_core: by-hand fault counts toward scalar-stub promotion, SCALAR_SETS x SCALAR_WAYS set associative on the
     * host site (direct mapped, two hot sites of one loop could reset each other for ever).
     * Last: emitted code addresses no field after it (CTX immediates stay small). */
    struct { uint64_t pc, page; unsigned hits; } scalar_fault[SCALAR_SETS][SCALAR_WAYS];
};
#define CTX(f) ((int)offsetof(struct cpu_ctx, f))
#define JC_BITS_DEFAULT 16
typedef struct { uint64_t rip; const void *host; } jc_ent;
static inline size_t jc_hash(uint64_t r, uint8_t bits) { return (size_t)((r ^ (r >> 4) ^ (r >> 18)) & ((1u << bits) - 1)); }

typedef struct { uint64_t rip; uint32_t *host; uint16_t hi_live; uint8_t fl_live; } blk_ent;
typedef struct ht_tbl { struct ht_tbl *prev; size_t cap; blk_ent ent[]; } ht_tbl;
typedef struct { uint64_t lo, hi, image_base; const uint32_t *pdata; size_t npdata; } code_range;
typedef struct { uint64_t rip; uint32_t *site; } pend_ent;

typedef struct { uint32_t *host; uint32_t words; const uint8_t *map; } reg_ent;       /* one region's hot code and its encoded host->guest map */
typedef struct {
    uint64_t rip;
    cpu_thunk_kind kind;
    cpu_host_fn2 fn2;
    void *user;
    union {
        cpu_f1_fn f1;
        cpu_f2_fn f2;
        cpu_d1_fn d1;
        cpu_d2_fn d2;
        cpu_fast3_fn fast3;
    } leaf;
} thunk;
typedef struct blob { struct blob *next; size_t n, cap; uint8_t b[]; } blob;
/* Code out of line for one access: the repair of an ordered access that crossed 16 bytes, or (scalar) a stub that asks the embedder first.
 * at, words: where it lies, in words from slow_lo. site: the word that branches to it. orig: the instruction that stood there. */
typedef struct { uint32_t at, words; uint32_t *site; uint32_t orig; bool scalar; } rep_ent;
typedef struct slab {
    uint32_t *base, *cur, *limit, *stubs_end;   /* [base,cur) code, limit: end of region space */
    uint32_t *ven_lo, *ven_cur, *ven_end;       /* veneer pool; reserved at creation because links into later slabs arrive after this one is full */
    uint32_t *slow_lo, *slow_cur, *slow_end;    /* split-access stubs */
    size_t len;
    uint32_t *s_exit_ok, *s_exit_err, *s_abort, *s_dispatch, *s_dispatch_miss, *s_link, *s_spill, *s_thunk;
    reg_ent *reg; size_t nreg, reg_cap;
    rep_ent *rep; size_t nrep, rep_cap;         /* what lies in [slow_lo, slow_cur), in address order; pmu */
    uint32_t *vh; size_t vh_cap;                /* veneer hash: index + 1 */
} slab;
enum { MAX_SLABS = 4096 };
/* Locks. mu: compiler, block table, configuration. Its holder may read guest code bytes and therefore may itself fault.
 * pmu: code patching, veneers, split stubs, host->guest map. Its holder touches only runtime memory and never faults, so the
 * fault server can always take it. Order: mu before pmu. */
struct cpu_aot {
    cpu_config cfg;
    slab *cs;                                   /* slab being filled */
    uint32_t *s_exit_ok, *s_exit_err, *s_dispatch, *s_dispatch_miss, *s_link, *s_spill, *s_thunk; /* stubs of cs, in B range of everything emitted there */
    void (*enter)(cpu_ctx *, const void *);
    pthread_mutex_t mu, pmu;
    slab *_Atomic slabs[MAX_SLABS]; _Atomic unsigned nslabs;
    size_t mapped;
    ht_tbl *_Atomic ht_cur; ht_tbl *ht_retired; size_t ht_n;
    code_range *ranges; size_t nranges, cap_ranges; bool ranges_overlap;
    struct { uint64_t lo, hi; } *ro; size_t nro, cap_ro;
    thunk **thunks; size_t nthunks, cap_thunks;
    pend_ent *pend; size_t npend, pend_cap;
    /* Saturating hints only. Collisions can cause extra checked attempts. */
    _Atomic uint8_t scalar_heat[2][1u << SCALAR_PAGE_BITS];
    blob *blobs;
    struct comp *comp;
    cpu_stats st;
    cpu_fault_cb fault_cb; void *fault_user;
    bool piece_tail;    /* XNATIVE_PIECE_TAIL=1: a jump into the next piece of a function counts as a tail call */
    uint8_t rdtsc_mode; /* 0=helper, 1=1GHz cntvct, 2=24MHz cntvct */
    struct cpu_aot *next;
};

/* flag bits for liveness */
enum { FL_C = 1, FL_P = 2, FL_Z = 4, FL_S = 8, FL_O = 16, FL_ALL = 31, FL_NZCV = 29 };
typedef enum { FK_SUB, FK_ADD, FK_LOGIC } fkind; /* C=!CF; C=CF; C=CF=0,V=OF=0 */

typedef struct {
    uint64_t rip, end;
    uint32_t first, n;              /* into order[] */
    uint32_t *host;
    uint64_t succ[2]; int nsucc; int32_t si[2];
    uint8_t fl_in, fl_out; uint16_t hi_in, hi_out;
} block;
typedef struct { uint32_t *site; int32_t blk; uint8_t kind; } fixup;          /* kind 0=B/BL 1=B.cond/CBZ */
typedef struct { uint32_t *site; uint8_t kind; uint16_t status; uint64_t rip, aux; } coldex;
typedef struct { uint32_t *site; uint64_t rip; uint8_t kind; } extex;         /* 0=B 1=cond 2=BL */
typedef struct { uint32_t *site; uint8_t b[16]; } litref;

typedef struct comp {
    cpu_aot *a;
    asmb as;
    x86_insn *in; uint32_t nin, cap;
    uint8_t *elide;                 /* per insn: explicit operand provably private */
    uint8_t *fl_after; uint16_t *hi_after;
    uint32_t *order;
    block *b; uint32_t nb, bcap;
    uint32_t *rmap; uint32_t rmap_cap;
    uint64_t *work; uint32_t nwork, work_cap;
    fixup *fx; uint32_t nfx, fxcap;
    coldex *cx; uint32_t ncx, cxcap;
    extex *ex; uint32_t nex, excap;
    litref *lit; uint32_t nlit, litcap;
    uint64_t fn_lo, fn_hi; bool fn_known;
    bool frame_private;
    /* per-insn emission state */
    const x86_insn *cur;
    uint8_t live; uint16_t hi_live;
    fkind fk; bool pf_bit;
    uint16_t known; uint64_t kval[16];
    uint16_t hi_zero;
    uint64_t rip_base; bool rip_base_ok;
    int vt;                         /* next scratch V */
    bool cur_elide, bad;            /* bad: form not supported */
    cpu_error *err;
    uint64_t st_mem, st_elided;
    pend_ent *pm; uint32_t npm, pmcap;  /* host start of every instruction, in emission order */
    uint32_t *hot_end;
} comp;

/* region */
cpu_status region_compile(comp *c, uint64_t rip, cpu_error *err);
void op_flags(const x86_insn *in, bool no_abi, uint8_t *use, uint8_t *def);
/* lowering; return false if form unsupported */
bool lower_int(comp *c, const x86_insn *in);
bool lower_vec(comp *c, const x86_insn *in);
bool op_is_vec(unsigned op);
/* shared helpers (aot_gpr.c) */
int addr_ea(comp *c, const x86_insn *in);
void load_int(comp *c, const x86_insn *in, int size, int dst);
void store_int(comp *c, const x86_insn *in, int size, int src);
void load_v(comp *c, const x86_insn *in, int size, int v);       /* 1..16 bytes */
void load_v32(comp *c, const x86_insn *in, int lo, int hi);
void store_v(comp *c, const x86_insn *in, int size, int v);
void store_v32(comp *c, const x86_insn *in, int lo, int hi);
bool mem_ordered(comp *c);
/* The code itself keeps x86's order (not: nobody does, or the processor does). */
static inline bool soft_order(const cpu_aot *a) { return a->cfg.tso == CPU_TSO_ELIDED || a->cfg.tso == CPU_TSO_STRICT; }
void set_canon(comp *c);
int cond_of(comp *c, unsigned cc);
void pf_to_reg(comp *c, int d);              /* d = 1 if odd parity (PF=0) */
void cold_exit(comp *c, uint32_t *site, int kind, cpu_status st, uint64_t rip, uint64_t aux);
void call_spill(comp *c, cpu_status (*fn)(cpu_ctx *, uint64_t), uint64_t arg);
void emit_lit(comp *c, int v, const uint8_t b[16]);
void wr_gpr(comp *c, const x86_operand *o, int reg);
#define EM(w) em(&c->as, (w))
static inline int H(unsigned g) { return G2H[g]; }

/* runtime helpers called through the spill stub */
cpu_status h_cpuid(cpu_ctx *, uint64_t), h_rdtsc(cpu_ctx *, uint64_t), h_xgetbv(cpu_ctx *, uint64_t), h_ldmxcsr(cpu_ctx *, uint64_t),
    h_stmxcsr(cpu_ctx *, uint64_t), h_div128(cpu_ctx *, uint64_t), h_pushf(cpu_ctx *, uint64_t), h_popf(cpu_ctx *, uint64_t),
    h_string(cpu_ctx *, uint64_t), h_maskmov(cpu_ctx *, uint64_t), h_pcmpstr(cpu_ctx *, uint64_t);
blk_ent *ht_find(cpu_aot *a, uint64_t rip);
bool ht_put(cpu_aot *a, uint64_t rip, uint32_t *host, uint8_t fl, uint16_t hi);
const code_range *range_of(const cpu_aot *a, uint64_t rip);
/* slabs, veneers, host->guest map (aot_slab.c) */
slab *slab_new(cpu_aot *a);                     /* mu held, JIT writable: map the next slab and make it current */
slab *slab_of(const cpu_aot *a, const void *p); /* lock free */
const uint32_t *reach(cpu_aot *a, uint32_t *site, const uint32_t *to);  /* B/BL-reachable address for `to`: itself or a veneer; NULL = pool full. pmu held */
bool map_add(cpu_aot *a, slab *s, uint32_t *host, uint32_t words, const pend_ent *pm, uint32_t n); /* mu held */
bool map_find(cpu_aot *a, const uint32_t *pc, uint64_t *rip);           /* takes pmu */
const rep_ent *rep_find(const slab *s, const uint32_t *pc);             /* pmu held; NULL: pc is not in code out of line */
bool rep_room(slab *s, uint32_t words);                                 /* pmu held: room for one more of at most that many words */
void rep_note(slab *s, uint32_t *at, uint32_t words, uint32_t *site, uint32_t orig, bool scalar); /* pmu held, after rep_room */
void build_stubs(cpu_aot *a, slab *s);
void jit_write(bool on);
bool ro_contains(const cpu_aot *a, uint64_t lo, uint64_t n);
/* faults (aot_fault.c) */
extern pthread_mutex_t g_list_mu;
extern cpu_aot *g_list;
extern cpu_ctx *g_ctx_list;
void fault_install(cpu_fault_mode m);           /* g_list_mu held */
bool comp_grow(void **p, uint32_t *cap, uint32_t need, size_t esz);
#endif
