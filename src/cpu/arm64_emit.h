/* Minimal arm64 (Armv8.5-A + AFP/LSE/LRCPC2) encoder. */
#ifndef ARM64_EMIT_H
#define ARM64_EMIT_H
#include <stdbool.h>
#include <stdint.h>

typedef struct { uint32_t *p, *start, *end; bool full; } asmb;
static inline void em(asmb *a, uint32_t w) { if (a->p < a->end) *a->p++ = w; else a->full = true; }

enum { A_EQ, A_NE, A_CS, A_CC, A_MI, A_PL, A_VS, A_VC, A_HI, A_LS, A_GE, A_LT, A_GT, A_LE };
enum { XZR = 31 };
enum { SH_LSL, SH_LSR, SH_ASR };
/* data-processing (shifted register) bases, 32-bit; sf in bit 31 */
enum { I_ADD = 0x0B000000, I_ADDS = 0x2B000000, I_SUB = 0x4B000000, I_SUBS = 0x6B000000, I_AND = 0x0A000000, I_BIC = 0x0A200000,
       I_ORR = 0x2A000000, I_ORN = 0x2A200000, I_EOR = 0x4A000000, I_ANDS = 0x6A000000, I_BICS = 0x6A200000,
       I_ADCS = 0x3A000000, I_SBCS = 0x7A000000, I_LSLV = 0x1AC02000, I_LSRV = 0x1AC02400, I_ASRV = 0x1AC02800, I_RORV = 0x1AC02C00,
       I_UDIV = 0x1AC00800, I_SDIV = 0x1AC00C00 };

#define SF(x) ((uint32_t)(x) << 31)
void a_rrr(asmb *a, uint32_t base, int x64, int d, int n, int m);
void a_rrr_sh(asmb *a, uint32_t base, int x64, int d, int n, int m, int sh, int amt);
bool a_addsub_imm_ok(uint64_t v);
void a_addsub_imm(asmb *a, int x64, bool sub, bool s, int d, int n, uint32_t imm); /* imm: 12 bit or 12<<12 */
bool a_logimm(uint64_t v, int x64, uint32_t *enc);                    /* N:immr:imms field, shifted into place */
void a_and_imm(asmb *a, int x64, uint32_t base, int d, int n, uint32_t enc); /* base: 0x12000000 AND,32.. ORR,52.. EOR,72.. ANDS */
void a_movi(asmb *a, int d, uint64_t v);
void a_movi32(asmb *a, int d, uint32_t v);
void a_mov(asmb *a, int x64, int d, int m);
void a_mov_sp(asmb *a, int d, int n);
void a_bfm(asmb *a, int x64, uint32_t base, int d, int n, int immr, int imms); /* base: 0x13 SBFM,0x33 BFM,0x53 UBFM */
void a_ubfx(asmb *a, int x64, int d, int n, int lsb, int w);
void a_sbfx(asmb *a, int x64, int d, int n, int lsb, int w);
void a_bfi(asmb *a, int x64, int d, int n, int lsb, int w);
void a_lsl_i(asmb *a, int x64, int d, int n, int s);
void a_lsr_i(asmb *a, int x64, int d, int n, int s);
void a_asr_i(asmb *a, int x64, int d, int n, int s);
void a_extr(asmb *a, int x64, int d, int n, int m, int lsb);
void a_csel(asmb *a, int x64, int d, int n, int m, int cc);
void a_cset(asmb *a, int d, int cc);
void a_csetm(asmb *a, int x64, int d, int cc);
void a_rmif(asmb *a, int n, int ror, int mask);
void a_ldst(asmb *a, int size, bool load, int t, int n, int64_t off, int tmp); /* integer, zero-extending; any offset via tmp */
void a_ldst_q(asmb *a, int size, bool load, int vt, int n, int64_t off, int tmp); /* SIMD 1/2/4/8/16 bytes */
void a_madd(asmb *a, int x64, int d, int n, int m, int ra);
void a_cbz(asmb *a, int x64, bool nz, int t, int off_insns);
void a_tbz(asmb *a, bool nz, int t, int bit, int off_insns);
void a_bcc(asmb *a, int cc, int off_insns);
void a_b(asmb *a, int off_insns);

#define A_CFINV 0xD500401Fu
#define A_AXFLAG 0xD500405Fu
#define A_NOP 0xD503201Fu
#define A_DMB_ISH 0xD5033BBFu
#define A_DMB_ISHLD 0xD50339BFu
#define A_DMB_ISHST 0xD5033ABFu
#define A_ISB 0xD5033FDFu
#define A_MRS_NZCV(t) (0xD53B4200u | (t))
#define A_MSR_NZCV(t) (0xD51B4200u | (t))
#define A_MRS_FPCR(t) (0xD53B4400u | (t))
#define A_MSR_FPCR(t) (0xD51B4400u | (t))
#define A_BR(n) (0xD61F0000u | ((n) << 5))
#define A_BLR(n) (0xD63F0000u | ((n) << 5))
#define A_RET(n) (0xD65F0000u | ((n) << 5))
#define A_CLZ(sf, d, n) (0x5AC01000u | SF(sf) | ((n) << 5) | (d))
#define A_RBIT(sf, d, n) (0x5AC00000u | SF(sf) | ((n) << 5) | (d))

/* vector: three-same / two-reg helper */
static inline uint32_t v3(uint32_t base, int d, int n, int m) { return base | (uint32_t)(m << 16 | n << 5 | d); }
static inline uint32_t v2(uint32_t base, int d, int n) { return base | (uint32_t)(n << 5 | d); }
#define V_MOV(d, n) v3(0x4EA01C00u, d, n, n)
#define V_AND(d, n, m) v3(0x4E201C00u, d, n, m)
#define V_BIC(d, n, m) v3(0x4E601C00u, d, n, m)
#define V_ORR(d, n, m) v3(0x4EA01C00u, d, n, m)
#define V_EOR(d, n, m) v3(0x6E201C00u, d, n, m)
#define V_BSL(d, n, m) v3(0x6E601C00u, d, n, m)
#define V_NOT(d, n) v2(0x6E205800u, d, n)
#define V_ZERO(d) (0x6F00E400u | (uint32_t)(d))
#define V_FNEG(dbl, d, n) v2(0x6EA0F800u | ((uint32_t)(dbl) << 22), d, n)
/* element moves; es = log2 element size */
static inline uint32_t v_imm5(int es, int i) { return (uint32_t)((i << 1 | 1) << es); }
static inline uint32_t v_dup(int es, int d, int n, int i) { return 0x4E000400u | v_imm5(es, i) << 16 | (uint32_t)(n << 5 | d); }
static inline uint32_t v_dup_g(int es, int d, int n) { return 0x4E000C00u | (uint32_t)(1 << es) << 16 | (uint32_t)(n << 5 | d); }
static inline uint32_t v_ins(int es, int d, int di, int n, int si) { return 0x6E000400u | v_imm5(es, di) << 16 | (uint32_t)(si << es) << 11 | (uint32_t)(n << 5 | d); }
static inline uint32_t v_ins_g(int es, int d, int di, int n) { return 0x4E001C00u | v_imm5(es, di) << 16 | (uint32_t)(n << 5 | d); }
static inline uint32_t v_umov(int es, int d, int n, int i) { return 0x0E003C00u | (es == 3 ? 0x40000000u : 0) | v_imm5(es, i) << 16 | (uint32_t)(n << 5 | d); }
static inline uint32_t v_ext(int d, int n, int m, int i) { return 0x6E000000u | (uint32_t)(m << 16 | i << 11 | n << 5 | d); }
/* shift-immediate: immh:immb computed by caller */
static inline uint32_t v_shl(int es, int d, int n, int s) { return 0x4F005400u | (uint32_t)((8 << es) + s) << 16 | (uint32_t)(n << 5 | d); }
static inline uint32_t v_ushr(int es, int d, int n, int s) { return 0x6F000400u | (uint32_t)((16 << es) - s) << 16 | (uint32_t)(n << 5 | d); }
static inline uint32_t v_sshr(int es, int d, int n, int s) { return 0x4F000400u | (uint32_t)((16 << es) - s) << 16 | (uint32_t)(n << 5 | d); }
static inline uint32_t v_fmov_wv(int d, int n) { return 0x1E260000u | (uint32_t)(n << 5 | d); }
static inline uint32_t v_fmov_xv(int d, int n) { return 0x9E660000u | (uint32_t)(n << 5 | d); }
static inline uint32_t v_fmov_vw(int d, int n) { return 0x1E270000u | (uint32_t)(n << 5 | d); }
static inline uint32_t v_fmov_vx(int d, int n) { return 0x9E670000u | (uint32_t)(n << 5 | d); }
#endif
