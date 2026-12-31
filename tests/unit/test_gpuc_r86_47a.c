// Single instructions of the shader translator on small RDNA2 programs, CPU only (Metal text is checked as text, Apple's converter runs in process).
// Every case goes through the first and the second generator (XNATIVE_GPUC2=0; =1 with XNATIVE_GPUC2_STRICT=1) and the converter (gpuCompileMscOnly);
// --dump DIR writes each text. lds_d16: ds_write_b16_d16_hi / ds_write_b8_d16_hi and the low forms at 512 516 518 520 of a 522-byte LDS, under
// v_cmpx, and ds_read_*_d16[_hi]. pk_inline: v_pk_add_u16 / v_pk_sub_i16 / v_pk_lshlrev_b16 with inline constants 128..208. get_lod_2da:
// image_get_lod on a 2D array (dim 5). tg64_b0: a wave64 shader where ANY(vcc) ends block 0 and BALLOT64(vcc) is in a block below. interp_f16:
// v_interp_p1ll_f16, a loop, v_interp_p2_f16, and two cases where a register between them is read or overwritten. Exit: 0 pass, 1 fail, 2 usage.
#include "gpu.h"
#include "shader.h"
#include "xn_prod_defaults.h"
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void shaderBuildGpuOptions(const ShaderCompileOpts *opts, gpuOptions *gopt);
extern gpuErr gpuCompileMscOnly(const gpuProgram *p, const gpuOptions *o, gpuResult *r);

static int g_fail, g_checks;
static const char *g_dump;

static void check(int ok, const char *fmt, ...) {
  g_checks++;
  if (ok) return;
  g_fail++;
  va_list ap; va_start(ap, fmt);
  fprintf(stderr, "FAIL ");
  vfprintf(stderr, fmt, ap);
  fprintf(stderr, "\n");
  va_end(ap);
}

// encoders (GFX10)
#define SOP1(op, dst, s0)     ((0x17du << 23) | ((uint32_t)(dst) << 16) | ((uint32_t)(op) << 8) | (uint32_t)(s0))
#define SOP2(op, dst, s0, s1) ((2u << 30) | ((uint32_t)(op) << 23) | ((uint32_t)(dst) << 16) | ((uint32_t)(s1) << 8) | (uint32_t)(s0))
#define SOPC(op, s0, s1)      ((0x17eu << 23) | ((uint32_t)(op) << 16) | ((uint32_t)(s1) << 8) | (uint32_t)(s0))
#define SOPP(op, simm)        ((0x17fu << 23) | ((uint32_t)(op) << 16) | ((uint32_t)(simm) & 0xffffu))
#define VOP1(op, dst, s0)     ((0x3fu << 25) | ((uint32_t)(dst) << 17) | ((uint32_t)(op) << 9) | (uint32_t)(s0))
#define VOPC(op, s0, v1)      ((0x3eu << 25) | ((uint32_t)(op) << 17) | ((uint32_t)(v1) << 9) | (uint32_t)(s0))
#define DS0(op, off)          ((0x36u << 26) | ((uint32_t)(op) << 18) | ((uint32_t)(off) & 0xffffu))
#define DS1(addr, d0, vdst)   ((uint32_t)(addr) | ((uint32_t)(d0) << 8) | ((uint32_t)(vdst) << 24))
#define VOP3P0(op, dst)       ((0x198u << 23) | ((uint32_t)(op) << 16) | (uint32_t)(dst))
#define VOP3P1(s0, s1, hi)    ((uint32_t)(s0) | ((uint32_t)(s1) << 9) | ((uint32_t)(hi) << 27))
#define VOP3_0(op, dst)       ((0x35u << 26) | ((uint32_t)(op) << 16) | (uint32_t)(dst))
#define VOP3_1(s0, s1, s2)    ((uint32_t)(s0) | ((uint32_t)(s1) << 9) | ((uint32_t)(s2) << 18))
#define GSTORE0               0xdc708000u                                      // global_store_dword v[a:a+1], vD, off
#define GSTORE1(addr, data)   (0x007d0000u | ((uint32_t)(data) << 8) | (uint32_t)(addr))
#define ENDPGM                SOPP(1, 0)
enum { O_DS_WRITE_B8 = 30, O_DS_WRITE_B16 = 31, O_DS_WRITE_B8_D16_HI = 160, O_DS_WRITE_B16_D16_HI = 161,
       O_DS_READ_U8_D16 = 162, O_DS_READ_U8_D16_HI = 163, O_DS_READ_I8_D16 = 164, O_DS_READ_I8_D16_HI = 165,
       O_DS_READ_U16_D16 = 166, O_DS_READ_U16_D16_HI = 167 };

// Every instruction decodes to the mnemonic the case means (guards the encoders above).
static void expectNames(const char *cs, const uint32_t *code, uint32_t words, const char *const *names) {
  uint32_t w = 0, k = 0;
  for (; w < words && names[k]; k++) {
    char nm[48];
    uint32_t n = gpuDecode(code + w, words - w, nm);
    check(n && !strcmp(nm, names[k]), "%s: word %u decodes to '%s', want '%s'", cs, w, n ? nm : "?", names[k]);
    if (!n) return;
    w += n;
  }
  check(w == words && !names[k], "%s: %u of %u words decoded against %u names", cs, w, words, k);
}

// the three routes
typedef struct { gpuErr rc; char why[160]; char *text; size_t n; } Route;

static void opts(const gpuProgram *p, gpuOptions *g) {
  ShaderCompileOpts o; memset(&o, 0, sizeof o);
  o.flags = shaderResolveFlags(SHADER_OPT_ENGINE_ABI | shaderEnvFlags() | SHADER_OPT_NATIVE_BIND);
  if (p->stage == GPU_PIXEL) { o.flags |= SHADER_OPT_COMPACT_ATTRS | SHADER_OPT_PS_RT_MASK; o.ps_rt_chan_mask = 0xf; }
  shaderBuildGpuOptions(&o, g);
}
static void dumpText(const char *cs, const char *route, const char *text, size_t n) {
  if (!g_dump || !text) return;
  char path[512]; snprintf(path, sizeof path, "%s/%s.%s.txt", g_dump, cs, route);
  FILE *f = fopen(path, "w");
  if (f) { fwrite(text, 1, n, f); fclose(f); }
}
static Route msl(const char *cs, const gpuProgram *p, int gpuc2) {
  Route r; memset(&r, 0, sizeof r);
  setenv("XNATIVE_GPUC2", gpuc2 ? "1" : "0", 1);
  if (gpuc2) setenv("XNATIVE_GPUC2_STRICT", "1", 1); else unsetenv("XNATIVE_GPUC2_STRICT");
  gpuOptions g; opts(p, &g);
  gpuReflect rf; memset(&rf, 0, sizeof rf);
  r.rc = gpuTranslateOpts(p, &g, &r.text, &r.n, &rf, r.why);
  unsetenv("XNATIVE_GPUC2_STRICT");
  setenv("XNATIVE_GPUC2", "1", 1);
  if (r.rc == GPU_OK) dumpText(cs, gpuc2 ? "gpuc2" : "gpuc1", r.text, r.n);
  return r;
}
static Route msc(const char *cs, const gpuProgram *p) {
  Route r; memset(&r, 0, sizeof r);
  setenv("XNATIVE_GPUC2", "1", 1);
  gpuOptions g; opts(p, &g);
  gpuResult gr; memset(&gr, 0, sizeof gr);
  r.rc = gpuCompileMscOnly(p, &g, &gr);
  snprintf(r.why, sizeof r.why, "%s", gr.why);
  r.n = gr.bytes;
  gpuFree(&gr);
  (void)cs;
  return r;
}
static void freeRoute(Route *r) { free(r->text); r->text = NULL; }

// All three routes compile (MSC: unless msc_ok == 0, in which case it must refuse with a non-empty reason).
static void allRoutes(const char *cs, const gpuProgram *p, int msc_ok, Route *g1, Route *g2) {
  *g1 = msl(cs, p, 0);
  check(g1->rc == GPU_OK, "%s: gpuc1 MSL refused: %s", cs, g1->why);
  *g2 = msl(cs, p, 1);
  check(g2->rc == GPU_OK, "%s: gpuc2 MSL (strict) refused: %s", cs, g2->why);
  Route m = msc(cs, p);
  if (msc_ok) check(m.rc == GPU_OK && m.n > 0, "%s: MSC refused: %s", cs, m.why);
  else check(m.rc != GPU_OK && m.why[0], "%s: MSC should refuse with a reason (rc %d, why '%s')", cs, (int)m.rc, m.why);
}

// In the entry point's body only (the prelude's macros and helpers mention most types and intrinsics).
static int body(const Route *r, const char *s) {
  if (!r->text) return 0;
  const char *b = strstr(r->text, "void main0(");
  if (!b) b = strstr(r->text, "main0(");
  return b && strstr(b, s) != NULL;
}

// lds_d16 How the bytes must come out: a d16_hi store writes (data >> 16), narrowed to the store's width, at the same byte address; the neighbours
// keep their bytes; lanes outside EXEC write nothing.
static void modelStore(uint8_t *lds, uint32_t addr, uint32_t data, int bytes, int hi, int exec) {
  if (!exec) return;
  uint32_t v = hi ? data >> 16 : data;
  for (int k = 0; k < bytes; k++) lds[addr + (uint32_t)k] = (uint8_t)(v >> (8 * k));
}
static uint16_t modelReadD16(const uint8_t *lds, uint32_t addr, int bytes, int sign, uint32_t *dst, int hi) {
  uint32_t x = bytes == 2 ? (uint32_t)lds[addr] | ((uint32_t)lds[addr + 1] << 8) : lds[addr];
  if (bytes == 1 && sign) x = (uint32_t)(int32_t)(int8_t)x;
  x &= 0xffffu;
  *dst = hi ? (*dst & 0xffffu) | (x << 16) : (*dst & 0xffff0000u) | x;
  return (uint16_t)x;
}
static void caseLdsModel(void) {
  uint8_t lds[524];   // 522 bytes = 131 words (+2 guard bytes past the end)
  memset(lds, 0xa5, sizeof lds);
  const uint32_t data = 0xbeef1234u;
  for (int lane = 0; lane < 2; lane++) {   // lane 1 is outside EXEC
    modelStore(lds, 512, data, 2, 1, lane == 0);
    modelStore(lds, 516, data, 2, 0, lane == 0);
    modelStore(lds, 518, data, 1, 1, lane == 0);
    modelStore(lds, 520, data, 1, 0, lane == 0);
  }
  static const uint8_t want[12] = { 0xef, 0xbe, 0xa5, 0xa5, 0x34, 0x12, 0xef, 0xa5, 0x34, 0xa5, 0xa5, 0xa5 };
  check(!memcmp(lds + 512, want, sizeof want), "lds_d16 model: bytes 512..523 wrong");
  check(lds[514] == 0xa5 && lds[515] == 0xa5, "lds_d16 model: untouched offset 514 changed");
  check(lds[519] == 0xa5 && lds[521] == 0xa5, "lds_d16 model: neighbouring byte of a b8 store changed");
  uint32_t d = 0x11112222u;
  modelReadD16(lds, 512, 2, 0, &d, 1);
  check(d == 0xbeef2222u, "lds_d16 model: read_u16_d16_hi gives %08x", d);
  modelReadD16(lds, 518, 1, 1, &d, 0);
  check(d == 0xbeefffefu, "lds_d16 model: read_i8_d16 gives %08x", d);
  modelReadD16(lds, 520, 1, 0, &d, 1);
  check(d == 0x0034ffefu, "lds_d16 model: read_u8_d16_hi gives %08x", d);
}
static void caseLds(void) {
  caseLdsModel();
  const uint32_t code[] = {
    VOP1(1, 2, 128),                                    // v_mov_b32 v2, 0
    VOP1(1, 1, 255), 0xbeef1234u,                       // v_mov_b32 v1, 0xbeef1234
    VOP1(1, 3, 255), 0x11112222u,                       // v_mov_b32 v3, 0x11112222
    VOPC(0xd2, 128, 0),                                 // v_cmpx_eq_u32 0, v0 (lane 0 only)
    DS0(O_DS_WRITE_B16_D16_HI, 512), DS1(2, 1, 0),      // ds_write_b16_d16_hi v2, v1 offset:512
    DS0(O_DS_WRITE_B16, 516), DS1(2, 1, 0),             // ds_write_b16 v2, v1 offset:516
    DS0(O_DS_WRITE_B8_D16_HI, 518), DS1(2, 1, 0),       // ds_write_b8_d16_hi v2, v1 offset:518
    DS0(O_DS_WRITE_B8, 520), DS1(2, 1, 0),              // ds_write_b8 v2, v1 offset:520
    SOPP(12, 0xfe),                                     // s_waitcnt lgkmcnt(0)  (0xbf8cc07f-ish)
    DS0(O_DS_READ_U16_D16_HI, 512), DS1(2, 0, 3),       // ds_read_u16_d16_hi v3, v2 offset:512
    DS0(O_DS_READ_I8_D16, 518), DS1(2, 0, 3),           // ds_read_i8_d16 v3, v2 offset:518
    DS0(O_DS_READ_U8_D16_HI, 520), DS1(2, 0, 3),        // ds_read_u8_d16_hi v3, v2 offset:520
    SOPP(12, 0xfe),
    GSTORE0, GSTORE1(4, 3),                             // global_store_dword v[4:5], v3, off
    ENDPGM,
  };
  static const char *const names[] = { "v_mov_b32_e32", "v_mov_b32_e32", "v_mov_b32_e32", "v_cmpx_eq_u32_e32",
    "ds_write_b16_d16_hi", "ds_write_b16", "ds_write_b8_d16_hi", "ds_write_b8", "s_waitcnt",
    "ds_read_u16_d16_hi", "ds_read_i8_d16", "ds_read_u8_d16_hi", "s_waitcnt", "global_store_dword", "s_endpgm", NULL };
  const uint32_t words = (uint32_t)(sizeof code / 4u);
  expectNames("lds_d16", code, words, names);
  gpuInit init[2] = { {GPU_IN_USER, 0, 0, 2, 0}, {GPU_IN_LOCAL_ID, 1, 0, 1, 0} };
  gpuProgram p = { .stage = GPU_COMPUTE, .code = code, .words = words, .flags = GPU_F_WAVE32 | GPU_F_DX10_CLAMP,
                   .float_mode = 0xc0, .sgprs = 16, .vgprs = 8, .group = {32, 1, 1}, .lds_bytes = 522,
                   .init = init, .ninit = 2, .user_words = 2 };
  Route g1, g2;
  allRoutes("lds_d16", &p, 1, &g1, &g2);
  // The hi stores take the data's upper half, once: (v1 >> 16) feeds the narrow-store mask.
  check(body(&g1, ">> 16"), "lds_d16: gpuc1 MSL has no >> 16 for the d16_hi stores");
  check(body(&g2, ">> 16"), "lds_d16: gpuc2 MSL has no >> 16 for the d16_hi stores");
  freeRoute(&g1); freeRoute(&g2);
}

// pk_inline
static void casePk(void) {
  const uint32_t code[] = {
    VOP1(1, 1, 255), 0x00050003u,                       // v_mov_b32 v1, 0x00050003
    VOP3P0(0x0a, 3), VOP3P1(256 + 1, 193, 3),           // v_pk_add_u16 v3, v1, -1 (op_sel_hi 1,1: 0xffff in both halves)
    VOP3P0(0x0a, 4), VOP3P1(256 + 1, 192, 3),           // v_pk_add_u16 v4, v1, 64
    VOP3P0(0x03, 5), VOP3P1(256 + 1, 208, 3),           // v_pk_sub_i16 v5, v1, -16
    VOP3P0(0x04, 6), VOP3P1(129 + 16, 256 + 1, 3),      // v_pk_lshlrev_b16 v6, 17, v1 (shift amounts & 15 = 1)
    GSTORE0, GSTORE1(8, 3), GSTORE0, GSTORE1(8, 4), GSTORE0, GSTORE1(8, 5), GSTORE0, GSTORE1(8, 6),
    ENDPGM,
  };
  static const char *const names[] = { "v_mov_b32_e32", "v_pk_add_u16", "v_pk_add_u16", "v_pk_sub_i16",
    "v_pk_lshlrev_b16", "global_store_dword", "global_store_dword", "global_store_dword", "global_store_dword",
    "s_endpgm", NULL };
  const uint32_t words = (uint32_t)(sizeof code / 4u);
  expectNames("pk_inline", code, words, names);
  gpuInit init[2] = { {GPU_IN_USER, 0, 0, 2, 0}, {GPU_IN_LOCAL_ID, 1, 0, 1, 0} };
  gpuProgram p = { .stage = GPU_COMPUTE, .code = code, .words = words, .flags = GPU_F_WAVE32 | GPU_F_DX10_CLAMP,
                   .float_mode = 0xc0, .sgprs = 16, .vgprs = 12, .group = {32, 1, 1},
                   .init = init, .ninit = 2, .user_words = 2 };
  Route g1, g2;
  allRoutes("pk_inline", &p, 1, &g1, &g2);
  // The full 32-bit value of the inline constant, then op_sel / op_sel_hi pick halves: -1 -> 0xffffffff, -16 ->
  // 0xfffffff0, 64 -> 0x40 (upper half 0 with op_sel_hi 1), 17 -> 0x11.
  check(body(&g1, "0xffffffffu") && body(&g1, "0xfffffff0u") && body(&g1, "0x40u") && body(&g1, "0x11u"),
        "pk_inline: gpuc1 MSL lacks a 32-bit inline constant (0xffffffff / 0xfffffff0 / 0x40 / 0x11)");
  check(body(&g2, "(as_type<ushort2>(0xffffffffu))") && body(&g2, "(as_type<ushort2>(0xfffffff0u))") &&
        body(&g2, "(as_type<ushort2>(0x40u))") && body(&g2, "((as_type<ushort2>(0x11u)) & ushort2(15u))"),
        "pk_inline: gpuc2 MSL does not take both halves of the 32-bit inline constant (shift amounts & 15)");
  freeRoute(&g1); freeRoute(&g2);
}

// get_lod_2da
static void caseGetLod(void) {
  const uint32_t code[] = {
    0xf1800328u, 0x00400400u,                           // image_get_lod v[4:5], v[0:1], s[0:7], s[8:11] dmask:0x3 dim:2D_ARRAY
    SOPP(12, 0x3f70),                                   // s_waitcnt vmcnt(0)
    0xf800180fu, 0x05040504u,                           // exp mrt0 v4, v5, v4, v5 done vm
    ENDPGM,
  };
  static const char *const names[] = { "image_get_lod", "s_waitcnt", "exp", "s_endpgm", NULL };
  const uint32_t words = (uint32_t)(sizeof code / 4u);
  expectNames("get_lod_2da", code, words, names);
  gpuInit init[2] = { {GPU_IN_USER, 0, 0, 12, 0}, {GPU_IN_BARY, 1, 0, 2, 1} };
  gpuProgram p = { .stage = GPU_PIXEL, .code = code, .words = words, .flags = GPU_F_DX10_CLAMP,
                   .float_mode = 0xc0, .sgprs = 16, .vgprs = 8, .init = init, .ninit = 2, .user_words = 12,
                   .export_format = {9} };
  Route g1 = msl("get_lod_2da", &p, 0);
  check(g1.rc == GPU_OK, "get_lod_2da: gpuc1 MSL refused: %s", g1.why);
  check(body(&g1, "texture2d_array<float> t = ") && !body(&g1, "texture2d<float> t = "),
        "get_lod_2da: gpuc1 MSL does not view the T# as texture2d_array<float>");
  check(body(&g1, "t.calculate_clamped_lod(s, p)") && body(&g1, "t.calculate_unclamped_lod(s, p)") && body(&g1, "float2 p = float2("),
        "get_lod_2da: gpuc1 MSL lacks the float2 clamped / unclamped LOD pair");
  Route g2 = msl("get_lod_2da", &p, 1);
  check(g2.rc == GPU_OK, "get_lod_2da: gpuc2 MSL (strict) refused: %s", g2.why);
  // The descriptor-table branch (user-SGPR T#); the native-bind branch builds the same `lt` (emit2.c get_lod).
  check(body(&g2, "texture2d_array<float> &_lt = ") && !body(&g2, "texture2d<float> &_lt = ") && body(&g2, "float2 _lp = float2("),
        "get_lod_2da: gpuc2 MSL does not view the T# as texture2d_array<float> with float2 coordinates");
  check(body(&g2, "calculate_clamped_lod") && body(&g2, "calculate_unclamped_lod"),
        "get_lod_2da: gpuc2 MSL lacks the clamped / unclamped LOD pair");
  Route m = msc("get_lod_2da", &p);
  check(m.rc == GPU_OK || m.why[0], "get_lod_2da: MSC refused without a reason");
  freeRoute(&g1); freeRoute(&g2);
}

// tg64_b0 tg64 (>= 56 VGPRs and a divergent v_readfirstlane), ANY(vcc) ends block 0 (s_cbranch_vccz), BALLOT64(vcc) (an s_mov_b64 of vcc that a VALU
// reads) in a block `hops` below; hops 0: BALLOT64(vcc) first and the ANY after it in block 0. The optimizer moves the BALLOT over the ANY and needs
// a 64-bit zero in block 0 before both, or its own check refuses the program ("uses later intra-block def").
static void caseTg64(int hops) {
  uint32_t code[96];
  uint32_t n = 0;
  for (uint32_t vr = 1; vr <= 56; vr++) code[n++] = VOP1(1, vr, 128 + 1);   // v_mov_b32 v[vr], 1
  code[n++] = VOP1(2, 2, 256 + 0);                                          // v_readfirstlane_b32 s2, v0 (divergent)
  code[n++] = VOPC(0xc1, 128 + 16, 0);                                      // v_cmp_lt_u32 vcc, 16, v0
  if (hops == 0) {   // Step B: BALLOT64(vcc) first, then ANY(vcc) in the same block 0 becomes (ballot != 0)
    code[n++] = SOP1(4, 6, 106);                                            // s_mov_b64 s[6:7], vcc
    code[n++] = SOPP(6, 2);                                                 // s_cbranch_vccz +2
    code[n++] = VOP1(1, 57, 6);                                             // v_mov_b32 v57, s6
    code[n++] = VOP1(1, 58, 7);                                             // v_mov_b32 v58, s7
  } else {
  code[n++] = SOPP(6, (uint32_t)(hops == 1 ? 3 : 5));                       // s_cbranch_vccz +k (ANY(vcc))
  if (hops == 2) {
    code[n++] = SOPC(6, 2, 128);                                            // s_cmp_eq_u32 s2, 0 ... (s_cmp_lg op 7: any)
    code[n++] = SOPP(5, 0);                                                 // s_cbranch_scc1 +0 (one more block)
  }
  code[n++] = SOP1(4, 6, 106);                                              // s_mov_b64 s[6:7], vcc (BALLOT64)
  code[n++] = VOP1(1, 57, 6);                                               // v_mov_b32 v57, s6
  code[n++] = VOP1(1, 58, 7);                                               // v_mov_b32 v58, s7
  }
  code[n++] = GSTORE0; code[n++] = GSTORE1(1, 57);                          // global_store_dword v[1:2], v57, off
  code[n++] = GSTORE0; code[n++] = GSTORE1(1, 58);
  code[n++] = ENDPGM;
  char cs[32]; snprintf(cs, sizeof cs, "tg64_b0_hops%d", hops);
  gpuInit init[2] = { {GPU_IN_USER, 0, 0, 2, 0}, {GPU_IN_LOCAL_ID, 1, 0, 1, 0} };
  gpuProgram p = { .stage = GPU_COMPUTE, .code = code, .words = n, .flags = GPU_F_DX10_CLAMP, .float_mode = 0xc0,
                   .sgprs = 16, .vgprs = 64, .group = {64, 1, 1}, .init = init, .ninit = 2, .user_words = 2 };
  Route g2 = msl(cs, &p, 1);
  check(g2.rc == GPU_OK, "%s: gpuc2 MSL (strict) refused: %s", cs, g2.why);
  check(!strstr(g2.why, "verify"), "%s: post-opt verifier: %s", cs, g2.why);
  // BALLOT64 was moved into block 0: the branch tests (ballot != 0) and there is no second exchange. (hops 2: the moved BALLOT64 joins the
  // readfirstlane's exchange)
  check(body(&g2, "!= 0x0ul") && !body(&g2, "ANY("), "%s: Step A did not merge ANY into BALLOT64", cs);
  Route m = msc(cs, &p);
  check(m.rc == GPU_OK || (m.why[0] && !strstr(m.why, "verify")), "%s: MSC: %s", cs, m.why[0] ? m.why : "refused without a reason");
  freeRoute(&g2);
}

// interp_f16 A uniform loop of 3 rounds first (the barycentric VGPRs reach P1 and P2 through loop PHIs that are not complete while the block is
// built), then P1 (I of persp-centre bary, v0) into v2 and P2 (J, v1; src2 v2) into v3. variant 0: the pair -> the second generator takes it; 1: v2
// (P1's f32 partial) read after P2 -> taken with v2's previous value, and refused with XNATIVE_INTERP_F16_STRICT=1; 2: v1 (J) overwritten inside the
// loop -> every route refuses.
static void caseInterp(int variant) {
  uint32_t code[48];
  uint32_t n = 0;
  code[n++] = SOP1(3, 1, 128 + 3);                                          // s_mov_b32 s1, 3
  code[n++] = SOP2(1, 1, 1, 128 + 1);                                       // loop: s_sub_u32 s1, s1, 1
  if (variant == 2) code[n++] = VOP1(1, 1, 128 + 2);                        //       v_mov_b32 v1, 2
  code[n++] = SOPC(7, 1, 128);                                              //       s_cmp_lg_u32 s1, 0
  code[n++] = SOPP(5, (uint32_t)(variant == 2 ? -4 : -3));                  //       s_cbranch_scc1 loop
  code[n++] = SOP1(3, 124, 0);                                              // s_mov_b32 m0, s0
  code[n++] = VOP3_0(0x342, 2); code[n++] = VOP3_1(0, 256 + 0, 0);          // v_interp_p1ll_f16 v2, v0, attr0.x
  code[n++] = VOP3_0(0x35a, 3); code[n++] = VOP3_1(0, 256 + 1, 256 + 2);    // v_interp_p2_f16 v3, v1, attr0.x, v2
  code[n++] = VOP1(11, 4, 256 + 3);                                         // v_cvt_f32_f16 v4, v3
  code[n++] = VOP1(1, 5, 256 + (variant == 1 ? 2 : 4));                     // v_mov_b32 v5, v4 (variant 1: v2)
  code[n++] = 0xf800180fu; code[n++] = 0x05040504u;                         // exp mrt0 v4, v5, v4, v5 done vm
  code[n++] = ENDPGM;
  char cs[32]; snprintf(cs, sizeof cs, "interp_f16_v%d", variant);
  static const char *const names0[] = { "s_mov_b32", "s_sub_u32", "s_cmp_lg_u32", "s_cbranch_scc1", "s_mov_b32",
    "v_interp_p1ll_f16", "v_interp_p2_f16", "v_cvt_f32_f16_e32", "v_mov_b32_e32", "exp", "s_endpgm", NULL };
  if (variant != 2) expectNames(cs, code, n, names0);
  gpuInit init[3] = { {GPU_IN_USER, 0, 0, 2, 0}, {GPU_IN_PRIM_MASK, 0, 2, 1, 0}, {GPU_IN_BARY, 1, 0, 2, 1} };
  gpuProgram p = { .stage = GPU_PIXEL, .code = code, .words = n, .flags = GPU_F_DX10_CLAMP, .float_mode = 0xc0,
                   .sgprs = 16, .vgprs = 8, .init = init, .ninit = 3, .user_words = 2, .export_format = {9}, .nattr = 1 };
  Route g1 = msl(cs, &p, 0);
  Route g2 = msl(cs, &p, 1);
  if (variant == 2) {
    check(g1.rc != GPU_OK && g2.rc != GPU_OK, "%s: an overwritten J VGPR must be refused (gpuc1 rc %d, gpuc2 rc %d '%s')",
          cs, (int)g1.rc, (int)g2.rc, g2.why);
  } else {
    check(g1.rc == GPU_OK, "%s: gpuc1 MSL refused: %s", cs, g1.why);
    if (variant == 0) {
      check(g2.rc == GPU_OK, "%s: gpuc2 MSL (strict) refused: %s", cs, g2.why);
      // P2 reads the half-precision attribute directly (no P1 token, no 0 in its place) and keeps v3's upper half.
      check(body(&g2, "& 0xffff0000u) | uint(as_type<ushort>(in_.a0l.x))"), "%s: gpuc2 P2 does not keep the destination's other half", cs);
    } else {
      // P1 writes nothing (no route computes its f32 partial): the program is taken and v5 is v2's previous value. XNATIVE_INTERP_F16_STRICT=1
      // refuses it and names the reader.
      check(g2.rc == GPU_OK, "%s: gpuc2 MSL (strict) refused: %s", cs, g2.why);
      setenv("XNATIVE_INTERP_F16_STRICT", "1", 1);
      Route g3 = msl(cs, &p, 1);
      unsetenv("XNATIVE_INTERP_F16_STRICT");
      check(g3.rc != GPU_OK && strstr(g3.why, "interp_f16 p1 result read (exp at 0x002c"),
            "%s: the audit should refuse with 'interp_f16 p1 result read (exp at 0x002c ...)', got rc %d '%s'",
            cs, (int)g3.rc, g3.why);
      freeRoute(&g3);
    }
  }
  freeRoute(&g1); freeRoute(&g2);
}

int main(int argc, char **argv) {
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--dump") && i + 1 < argc) g_dump = argv[++i];
    else { fprintf(stderr, "usage: %s [--dump DIR]\n", argv[0]); return 2; }
  }
  static const char *const kClear[] = { "XNATIVE_GPUC2_STRICT", "XNATIVE_INTERP_F16_STRICT", "XNATIVE_ATOM64_GLC_APPROX", "XNATIVE_MSC_EXCLUDE",
                                        "XNATIVE_TG64", "XNATIVE_FORCE_DUAL", "XNATIVE_DUMP_MSL", "GPUC_LOOK" };
  for (size_t i = 0; i < sizeof kClear / sizeof *kClear; i++) unsetenv(kClear[i]);
  xnApplyProdDefaults();
  setenv("GPU_METAL", "/usr/bin/false", 1);   // never reach the metal toolchain
  caseLds();
  casePk();
  caseGetLod();
  caseTg64(0);
  caseTg64(1);
  caseTg64(2);
  caseInterp(0);
  caseInterp(1);
  caseInterp(2);
  printf("gpuc_r86_47a: %d/%d checks passed%s\n", g_checks - g_fail, g_checks, g_fail ? " (FAILURES)" : "");
  return g_fail ? 1 : 0;
}
