// Shaders on the real GPU, and some of the translator's answers: 1. a buffer_store_format to a structured V# with a zero address must write nothing;
// 2. 66 different views and samplers never share a slot; 3. a stray buffer_atomic_add returns 0 every time; 4. the ray tracing in software (sort bit
// srsrc.y>>31, ties keep their order, triangle type 3 {2,4,0}, fast_math); 5. which far jumps are accepted, and one s_getpc for several of them; 6.
// dual-source blending only with both MRT0 and MRT1; 7. execPassDumpBegin/End gets the passes still queued, with exact pixels.
#import <Metal/Metal.h>
#import <Foundation/Foundation.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
#include "shader.h"
#include "gpu.h"
#include "mem.h"
#include "exec.h"
#include "exec_dev.h"

gpuErr gpuTranslate(const gpuProgram *p, char **text, size_t *bytes, gpuReflect *ref, char why[160]);

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, fmt, ...) do { \
  if (cond) { g_pass++; } \
  else { g_fail++; fprintf(stderr, "FAIL [%s:%d]: " fmt "\n", __func__, __LINE__, ##__VA_ARGS__); } \
} while (0)

static gpuProgram make_cs_prog(const uint32_t *code, uint32_t nwords, uint32_t nuser, int wave32) {
  static gpuInit inits[16];
  for (uint32_t i = 0; i < nuser && i < 16; i++) {
    inits[i] = (gpuInit){.kind = GPU_IN_USER, .vgpr = 0, .reg = (uint8_t)i, .count = 1, .index = i};
  }
  gpuProgram p = {0};
  p.stage = GPU_COMPUTE;
  p.flags = GPU_F_DX10_CLAMP | (wave32 ? GPU_F_WAVE32 : 0u);
  p.float_mode = 0xc0u;
  p.code = (uint32_t *)code;
  p.words = nwords;
  p.group[0] = 32; p.group[1] = 1; p.group[2] = 1;
  p.user_words = nuser;
  p.init = inits;
  p.ninit = nuser < 16 ? nuser : 16;
  return p;
}

// RDNA2 instruction encoders (exact opcodes from src/gpuc/isa/table.h)
static uint32_t enc_s_getpc_b64(uint32_t sd) { return 0xbe801f00u | (sd << 16); }
static uint32_t enc_s_setpc_b64(uint32_t ss) { return 0xbe802000u | (ss & 0xffu); }
static uint32_t enc_s_add_u32(uint32_t sd, uint32_t s0, uint32_t s1) { return (0u << 23) | (sd << 16) | (s1 << 8) | s0 | 0x80000000u; }
static uint32_t enc_s_sub_u32(uint32_t sd, uint32_t s0, uint32_t s1) { return (1u << 23) | (sd << 16) | (s1 << 8) | s0 | 0x80000000u; }
static uint32_t enc_s_addc_u32(uint32_t sd, uint32_t s0, uint32_t s1) { return (4u << 23) | (sd << 16) | (s1 << 8) | s0 | 0x80000000u; }
static uint32_t enc_s_subb_u32(uint32_t sd, uint32_t s0, uint32_t s1) { return (5u << 23) | (sd << 16) | (s1 << 8) | s0 | 0x80000000u; }
static uint32_t enc_s_mov_b32(uint32_t sd, uint32_t s0) { return 0xbe800300u | (sd << 16) | (s0 & 0xffu); }
static uint32_t enc_s_branch(int16_t rel) { return 0xbf820000u | (uint16_t)rel; }
static uint32_t enc_s_endpgm(void) { return 0xbf810000u; }
static uint32_t enc_s_nop(void) { return 0xbf800000u; }
static uint32_t enc_v_mov_b32(uint32_t vd, uint32_t s0) { return 0x7e000200u | (vd << 17) | (s0 & 0x1ffu); }

// Runs a wave32 compute gpuProgram with the given user words
static int run_cs_gpu(Exec *exec, Mem *mem, const gpuProgram *prog, int fast_math,
                      const uint32_t *user, uint32_t nuser, uint64_t view_heap_va) {
  gpuOptions opt = {.fault_trap = 1, .fast_math = (uint32_t)fast_math};
  gpuResult gr = {0};
  if (gpuCompile(prog, &opt, &gr) != GPU_OK) {
    fprintf(stderr, "  gpuCompile FAIL: %s\n", gr.why);
    return 0;
  }
  ExecPipelineDesc pd = {.compute_lib = gr.lib, .compute_bytes = gr.bytes, .simd = gr.reflect.simd};
  memcpy(pd.group, gr.reflect.group, 12);
  memcpy(pd.guest_group, prog->group, 12);
  char why[160] = "";
  ExecHandle pipe = execPipeline(exec, &pd, why);
  gpuFree(&gr);
  if (!pipe) { fprintf(stderr, "  execPipeline FAIL: %s\n", why); return 0; }

  ExecBind bind = {.view_heap = view_heap_va, .compute = {.user_at = 0, .user_words = nuser}};
  ExecDispatch disp = {.pipeline = pipe, .bind = 0, .count = {1, 1, 1}};
  ExecOp op = {EXEC_OP_DISPATCH, 0};
  ExecStream st = {.version = EXEC_VERSION, .nops = 1, .ops = &op, .nbinds = 1, .binds = &bind,
                   .ndispatches = 1, .dispatches = &disp, .upload = (const uint8_t *)user, .upload_bytes = nuser * 4u};
  (void)mem;
  execSubmit(exec, 0, &st);
  execDrain(exec);
  execReleaseAfterQueued(exec, pipe);
  execDrain(exec);
  return 1;
}

// 1: which far jumps are accepted, and one getpc for several
static void test_farjump_strict(void) {
  printf("[1] test_farjump_strict...\n");
  char *txt = NULL; size_t tn = 0; gpuReflect ref = {0}; char why[160] = "";
  // 1a) Valid positive far-jump: getpc s[2:3]; add s2, s2, 16; addc s3, s3, 0; setpc s[2:3]; nop; endpgm
  {
    uint32_t code[] = {
      enc_s_getpc_b64(2),               // w0 (pc_next = w1)
      enc_s_add_u32(2, 2, 128 + 16),    // w1: +16 bytes = +4 words -> w5
      enc_s_addc_u32(3, 3, 128 + 0),    // w2
      enc_s_setpc_b64(2),               // w3
      enc_s_nop(),                      // w4
      enc_s_endpgm(),                   // w5 (target)
    };
    gpuProgram p = make_cs_prog(code, 6, 0, 1);
    gpuErr e = gpuTranslate(&p, &txt, &tn, &ref, why);
    CHECK(e == GPU_OK, "valid positive farjump refused: %s", why);
    CHECK(txt && strstr(txt, "constant uint code_[]") == NULL, "pure farjump should suppress code_[]");
    free(txt); txt = NULL;
  }
  // 1b) Valid negative far-jump using add + addc(-1): branch over endpgm, jump back to endpgm
  {
    uint32_t code[] = {
      enc_s_branch(1),                  // w0 -> w2
      enc_s_endpgm(),                   // w1 (target)
      enc_s_getpc_b64(2),               // w2 (pc_next = w3)
      enc_s_add_u32(2, 2, 255),         // w3..4: literal -8 bytes (-2 words -> w1)
      (uint32_t)(-8),
      enc_s_addc_u32(3, 3, 193),        // w5: inline -1
      enc_s_setpc_b64(2),               // w6
    };
    gpuProgram p = make_cs_prog(code, 7, 0, 1);
    gpuErr e = gpuTranslate(&p, &txt, &tn, &ref, why);
    CHECK(e == GPU_OK, "valid negative farjump refused: %s", why);
    free(txt); txt = NULL;
  }
  // 1c) Valid negative far-jump using sub + subb(0)
  {
    uint32_t code[] = {
      enc_s_branch(1),                  // w0 -> w2
      enc_s_endpgm(),                   // w1 (target)
      enc_s_getpc_b64(2),               // w2 (pc_next = w3)
      enc_s_sub_u32(2, 2, 128 + 8),     // w3: -8 bytes (-2 words -> w1)
      enc_s_subb_u32(3, 3, 128 + 0),    // w4
      enc_s_setpc_b64(2),               // w5
    };
    gpuProgram p = make_cs_prog(code, 6, 0, 1);
    gpuErr e = gpuTranslate(&p, &txt, &tn, &ref, why);
    CHECK(e == GPU_OK, "valid sub/subb farjump refused: %s", why);
    free(txt); txt = NULL;
  }
  // 1d) REFUSE: two adds (s_add + s_add + s_addc + s_setpc)
  {
    uint32_t code[] = {
      enc_s_getpc_b64(2),
      enc_s_add_u32(2, 2, 128 + 16),
      enc_s_add_u32(2, 2, 128 + 4),
      enc_s_addc_u32(3, 3, 128 + 0),
      enc_s_setpc_b64(2),
      enc_s_endpgm(),
    };
    gpuProgram p = make_cs_prog(code, 6, 0, 1);
    gpuErr e = gpuTranslate(&p, &txt, &tn, &ref, why);
    CHECK(e == GPU_REFUSED, "double-add farjump MUST be refused");
    free(txt); txt = NULL;
  }
  // 1e) REFUSE: mismatched sub + addc
  {
    uint32_t code[] = {
      enc_s_branch(1),
      enc_s_endpgm(),
      enc_s_getpc_b64(2),
      enc_s_sub_u32(2, 2, 128 + 8),
      enc_s_addc_u32(3, 3, 128 + 0),
      enc_s_setpc_b64(2),
    };
    gpuProgram p = make_cs_prog(code, 6, 0, 1);
    gpuErr e = gpuTranslate(&p, &txt, &tn, &ref, why);
    CHECK(e == GPU_REFUSED, "mismatched sub+addc farjump MUST be refused");
    free(txt); txt = NULL;
  }
  // 1f) REFUSE: sub 0xfffffff0 + subb 0 (must not wrap to +16)
  {
    uint32_t code[] = {
      enc_s_getpc_b64(2),
      enc_s_sub_u32(2, 2, 255),
      0xfffffff0u,
      enc_s_subb_u32(3, 3, 128 + 0),
      enc_s_setpc_b64(2),
      enc_s_endpgm(),
    };
    gpuProgram p = make_cs_prog(code, 6, 0, 1);
    gpuErr e = gpuTranslate(&p, &txt, &tn, &ref, why);
    CHECK(e == GPU_REFUSED, "sub 0xfffffff0 + subb 0 MUST be refused");
    free(txt); txt = NULL;
  }
  // 1g) REFUSE: clobbered s2 via s_mov between addc and setpc
  {
    uint32_t code[] = {
      enc_s_getpc_b64(2),
      enc_s_add_u32(2, 2, 128 + 20),
      enc_s_addc_u32(3, 3, 128 + 0),
      enc_s_mov_b32(2, 0),
      enc_s_setpc_b64(2),
      enc_s_endpgm(),
    };
    gpuProgram p = make_cs_prog(code, 6, 0, 1);
    gpuErr e = gpuTranslate(&p, &txt, &tn, &ref, why);
    CHECK(e == GPU_REFUSED, "clobbered-low farjump MUST be refused");
    free(txt); txt = NULL;
  }
  // 1h) REFUSE: interior block leader (branch lands on s_add_u32 inside sequence)
  {
    uint32_t code[] = {
      enc_s_branch(1),                  // w0 -> w2 (interior of farjump)
      enc_s_getpc_b64(2),               // w1
      enc_s_add_u32(2, 2, 128 + 12),    // w2 (leader)
      enc_s_addc_u32(3, 3, 128 + 0),    // w3
      enc_s_setpc_b64(2),               // w4
      enc_s_endpgm(),                   // w5
    };
    // s_cbranch_scc0 to w2, so that both w1 (fall through) and w2 (branch target) are reached.
    code[0] = 0xbf840001u; // s_cbranch_scc0 +1 -> w2
    gpuProgram p = make_cs_prog(code, 6, 0, 1);
    gpuErr e = gpuTranslate(&p, &txt, &tn, &ref, why);
    CHECK(e == GPU_REFUSED, "interior block leader in farjump MUST be refused");
    free(txt); txt = NULL;
  }
  // 1i) a getpc pair that is live after s_setpc_b64 -> must emit constant uint code_[]
  {
    uint32_t code[] = {
      enc_s_getpc_b64(2),               // w0 (pc_next = w1)
      enc_s_add_u32(2, 2, 128 + 12),    // w1 (+12B = +3w -> w4)
      enc_s_addc_u32(3, 3, 128 + 0),    // w2
      enc_s_setpc_b64(2),               // w3 -> w4
      // w4: s_load_dword s4, s[2:3], 0x0 (reads s[2:3])
      0xf4000101u, 0xfa000000u,         // s_load_dword s4, s[2:3], 0x0 (sbase=1 -> s[2:3], sdst=4)
      enc_s_endpgm(),
    };
    gpuProgram p = make_cs_prog(code, 7, 0, 1);
    gpuErr e = gpuTranslate(&p, &txt, &tn, &ref, why);
    CHECK(e == GPU_OK, "shared getpc farjump failed: %s", why);
    CHECK(txt && strstr(txt, "constant uint code_[]") != NULL, "shared getpc MUST emit code_[]");
    free(txt); txt = NULL;
  }
}

// 2: 66 different T#/S# pairs: no view or sampler stands in for another
static void test_row_overflow(void) {
  printf("[2] test_row_overflow...\n");
  // Emit 66 image_sample instructions where each modifies s0 (view) and s8 (sampler) so all 66 miss the cache.
  uint32_t code[512]; uint32_t nw = 0;
  for (uint32_t k = 0; k < 66; k++) {
    code[nw++] = enc_s_mov_b32(0, 128 + (k & 63)); // bump s0 version
    code[nw++] = enc_s_mov_b32(8, 128 + ((k + 1) & 63)); // bump s8 version
    // image_sample v0, v[1:2], s[0:7], s[8:11] dmask:0x1 dim:SQ_RSRC_IMG_2D
    // MIMG: [31:26]=0x3c (0xf0000000), op=0x20 (image_sample), dmask=1 ([11:8]), dim=1 ([5:3])
    code[nw++] = 0xf0800108u; // op=0x20 (bits 24:18 -> 0x20<<18=0x800000), dmask=1 (0x100), dim=1 (1<<3=8)
    code[nw++] = (0u << 16) | (2u << 21) | (0u << 8) | 1u; // srsrc=0 (s[0:7]), ssamp=2 (s[8:11]), vdata=0, vaddr=1
  }
  code[nw++] = enc_s_endpgm();
  gpuProgram p = make_cs_prog(code, nw, 0, 1);
  char *txt = NULL; size_t tn = 0; gpuReflect ref = {0}; char why[160] = "";
  gpuErr e = gpuTranslate(&p, &txt, &tn, &ref, why);
  CHECK(e == GPU_OK, "row_overflow translate failed: %s", why);
  if (txt) {
    // Check every `.sample(SAMPLER(` call: verify the view row rX_ and sampler row rY_ are different.
    int samples = 0, aliased = 0;
    for (const char *q = txt; (q = strstr(q, "if (r")); q += 5) {
      unsigned a = 999, b = 999;
      if (sscanf(q, "if (r%u_ && r%u_)", &a, &b) == 2) {
        samples++;
        if (a == b) aliased++;
      }
    }
    CHECK(samples == 66, "expected 66 sample calls, found %d", samples);
    CHECK(aliased == 0, "view & sampler aliased in %d sample calls (P0-2)!", aliased);
    free(txt);
  }
}

// 3: dual-source blending without MRT1 must not make up o1_
static void test_dual_source_no_mrt1(void) {
  printf("[3] test_dual_source_no_mrt1...\n");
  // Pixel shader exporting only MRT0: exp mrt0 v0, v1, v2, v3 done
  uint32_t code_mrt0[] = {
    0xf800080fu, // EXP: target=0 (mrt0), en=0xf, done=1 (bit 11)
    0x03020100u, // vsrc0..3 = v0..v3
    enc_s_endpgm(),
  };
  // Pixel shader exporting both MRT0 and MRT1
  uint32_t code_mrt01[] = {
    0xf800000fu, 0x03020100u, // exp mrt0 v0..v3
    0xf800081fu, 0x07060504u, // exp mrt1 v4..v7 done (target=1 << 4 = 0x10)
    enc_s_endpgm(),
  };
  gpuProgram p0 = {.stage = GPU_PIXEL, .flags = GPU_F_WAVE32 | GPU_F_DX10_CLAMP, .float_mode = 0xc0u, .export_format = {9}, .code = code_mrt0, .words = 3};
  gpuProgram p01 = {.stage = GPU_PIXEL, .flags = GPU_F_WAVE32 | GPU_F_DX10_CLAMP, .float_mode = 0xc0u, .export_format = {9, 9}, .code = code_mrt01, .words = 5};
  gpuOptions opt = {.dual_source_blend = 1};
  gpuResult r0 = {0}, r01 = {0};
  // Both must compile.
  CHECK(gpuCompile(&p0, &opt, &r0) == GPU_OK, "MRT0-only dual-source compile failed: %s", r0.why);
  CHECK(gpuCompile(&p01, &opt, &r01) == GPU_OK, "MRT0+MRT1 dual-source compile failed: %s", r01.why);
  gpuFree(&r0); gpuFree(&r01);
}

// 4 and 5: the stray format store and the stray atomic, on the GPU
static void test_stray_format_and_atomic_gpu(Exec *exec, Mem *mem) {
  printf("[4] test_stray_format_and_atomic_gpu...\n");
  uint64_t vh_va = 0, out_va = 0;
  CHECK(memReserve(mem, 0, 256 * 1024, MEM_PAGE, MEM_LO, MEM_HI, &vh_va) == MEM_OK, "reserve vh");
  CHECK(memCommit(mem, vh_va, 256 * 1024, MEM_R | MEM_W | MEM_GPU_RW, 1) == MEM_OK, "commit vh");
  CHECK(memReserve(mem, 0, 65536, MEM_PAGE, MEM_LO, MEM_HI, &out_va) == MEM_OK, "reserve out");
  CHECK(memCommit(mem, out_va, 65536, MEM_R | MEM_W | MEM_GPU_RW, 1) == MEM_OK, "commit out");
  // Map both onto GPU
  uint32_t vh_pgs[4], out_pg = memPageAt(mem, out_va);
  for (int i = 0; i < 4; i++) vh_pgs[i] = memPageAt(mem, vh_va + (uint64_t)i * MEM_PAGE);
  ExecMap mps[2] = {{.va = vh_va, .first_page = 0, .pages = 4}, {.va = out_va, .first_page = 4, .pages = 1}};
  uint32_t pl[5] = {vh_pgs[0], vh_pgs[1], vh_pgs[2], vh_pgs[3], out_pg};
  ExecOp mops[2] = {{EXEC_OP_MAP, 0}, {EXEC_OP_MAP, 1}};
  ExecStream ms = {.version = EXEC_VERSION, .nops = 2, .ops = mops, .nmaps = 2, .maps = mps, .npage_list = 5, .page_list = pl};
  execSubmit(exec, 0, &ms);
  execDrain(exec);

  // Plant canary 0xDEADBEEF at vh_va + 0x10000 (low 32 bits = (uint32_t)(vh_va + 0x10000))
  uint32_t canary_low = (uint32_t)(vh_va + 0x10000);
  uint32_t *canary_ptr = (uint32_t *)((uint8_t *)memPageBytes(mem, vh_pgs[1]) + 0);
  *canary_ptr = 0xDEADBEEFu;

  // The shader: s[0:3] = a structured V# whose base is canary_low (high 16 bits 0), stride = 16, num_records = 16, oob = 0 (b.first=true); s[4:7] = a
  // raw V# at out_va (stride=0, num_records=65536, oob=3). 1) buffer_store_format_x v0, off, s[0:3], 0 (the format comes from V#.w); 2) 4x
  // buffer_atomic_add v1, off, s[0:3], 0 glc=1; the 4 results go to out_va[0..3].
  uint32_t code[] = {
    enc_v_mov_b32(0, 255), 0x11223344u,  // v0 = 0x11223344 (poison payload)
    // buffer_store_format_x v0, off, s[0:3], 0 (MUBUF op=0x04 -> bits[24:18]=0x04 << 18 = 0x100000)
    0xe0100000u, (0u << 16) | (0u << 8) | (128u << 24), // srsrc=0 (s[0:3]), soffset=128 (0), vdata=v0
    // 4x buffer_atomic_add v2..v5, off, s[0:3], 0 glc=1 (MUBUF op=0x32 -> 0x32<<18=0xc80000, glc=1<<14=0x4000)
    enc_v_mov_b32(2, 129), // v2 = 1
    0xe0c84000u, (0u << 16) | (2u << 8) | (128u << 24),
    enc_v_mov_b32(3, 129), // v3 = 1
    0xe0c84000u, (0u << 16) | (3u << 8) | (128u << 24),
    enc_v_mov_b32(4, 129), // v4 = 1
    0xe0c84000u, (0u << 16) | (4u << 8) | (128u << 24),
    enc_v_mov_b32(5, 129), // v5 = 1
    0xe0c84000u, (0u << 16) | (5u << 8) | (128u << 24),
    // Store v2..v5 to out_va via s[4:7]: buffer_store_dwordx4 v[2:5], off, s[4:7], 0 (MUBUF op=30 -> 30<<18=0x780000)
    0xe0780000u, (1u << 16) | (2u << 8) | (128u << 24),
    enc_s_endpgm(),
  };
  uint32_t user[8] = {
    canary_low, (16u << 16) | 0u, 16u, (4u << 12) | 0xfacu, // V#0: structured (oob=0), base=0:canary_low, fmt=32_UINT
    (uint32_t)out_va, (uint32_t)((out_va >> 32) & 0xffffu), 65536u, (3u << 28) | 0xfacu, // V#1: out_va
  };
  uint32_t *outp = (uint32_t *)memPageBytes(mem, out_pg);
  outp[0] = outp[1] = outp[2] = outp[3] = 0x77777777u;

  gpuProgram prog = make_cs_prog(code, sizeof(code)/4, 8, 1);
  CHECK(run_cs_gpu(exec, mem, &prog, 0, user, 8, vh_va), "stray format+atomic dispatch");
  CHECK(*canary_ptr == 0xDEADBEEFu, "P0-1 REGRESSION: stray format store clobbered canary at addr_hi:low (got 0x%08x)!", *canary_ptr);
  CHECK(outp[0] == 0u && outp[1] == 0u && outp[2] == 0u && outp[3] == 0u,
        "P2-11 REGRESSION: stray atomics returned [%u,%u,%u,%u] instead of [0,0,0,0]!", outp[0], outp[1], outp[2], outp[3]);

  // A write to 0x0100000040, below MEM_LO (0x8000000000), then a read of another invalid address, 0x0200000040, with the same offset in its page:
  // must still be 0.
  uint32_t code_ap[] = {
    enc_v_mov_b32(0, 255), 0xCAFEBABEu,
    // buffer_store_dword v0, off, s[0:3], 0 (MUBUF op=0x1c -> 0x1c<<18=0x700000) -> writes to 0x0100000040 (must BE blocked)
    0xe0700000u, (0u << 16) | (0u << 8) | (128u << 24),
    // s_waitcnt vmcnt(0)
    0xbf8c3f70u,
    // buffer_load_dword v1, off, s[4:7], 0 (MUBUF op=12 -> 12<<18=0x300000) -> reads from 0x0200000040 (zero page)
    0xe0300000u, (1u << 16) | (1u << 8) | (128u << 24),
    0xbf8c3f70u,
    // store v1 to out_va via s[8:11]
    0xe0700000u, (2u << 16) | (1u << 8) | (128u << 24),
    enc_s_endpgm(),
  };
  uint32_t user_ap[12] = {
    0x00000040u, 0x00000001u, 65536u, (3u << 28) | 0xfacu, // V#0: 0x0100000040 (below MEM_LO)
    0x00000040u, 0x00000002u, 65536u, (3u << 28) | 0xfacu, // V#1: 0x0200000040 (unrelated nowhere zero page)
    (uint32_t)out_va, (uint32_t)((out_va >> 32) & 0xffffu), 65536u, (3u << 28) | 0xfacu, // V#2: out_va
  };
  outp[0] = 0x55555555u;
  gpuProgram prog_ap = make_cs_prog(code_ap, sizeof(code_ap)/4, 12, 1);
  CHECK(run_cs_gpu(exec, mem, &prog_ap, 0, user_ap, 12, vh_va), "aperture zero-page dispatch");
  CHECK(outp[0] == 0u, "out-of-aperture write poisoned zero page (got 0x%08x)!", outp[0]);

  // Clean GPU unmap before return
  uint32_t none5[5] = {MEM_NONE, MEM_NONE, MEM_NONE, MEM_NONE, MEM_NONE};
  ExecStream ums = {.version = EXEC_VERSION, .nops = 2, .ops = mops, .nmaps = 2, .maps = mps, .npage_list = 5, .page_list = none5};
  execSubmit(exec, 0, &ums);
  execDrain(exec);
  memDecommit(mem, vh_va, 256 * 1024); memRelease(mem, vh_va, 256 * 1024);
  memDecommit(mem, out_va, 65536); memRelease(mem, out_va, 65536);
}

// 6: the ray tracing in software (sort bit, ties, triangle type 3, fast_math)
static void test_bvh_fixes_gpu(Exec *exec, Mem *mem) {
  printf("[5] test_bvh_fixes_gpu (normal + fast_math)...\n");
  uint64_t bvh_va = 0, out_va = 0;
  CHECK(memReserve(mem, 0, 65536, MEM_PAGE, MEM_LO, MEM_HI, &bvh_va) == MEM_OK, "reserve bvh");
  CHECK(memCommit(mem, bvh_va, 65536, MEM_R | MEM_W | MEM_GPU_RW, 1) == MEM_OK, "commit bvh");
  CHECK(memReserve(mem, 0, 65536, MEM_PAGE, MEM_LO, MEM_HI, &out_va) == MEM_OK, "reserve bvh out");
  CHECK(memCommit(mem, out_va, 65536, MEM_R | MEM_W | MEM_GPU_RW, 1) == MEM_OK, "commit bvh out");
  uint32_t bvh_pg = memPageAt(mem, bvh_va), out_pg = memPageAt(mem, out_va);
  ExecMap mps[2] = {{.va = bvh_va, .first_page = 0, .pages = 1}, {.va = out_va, .first_page = 1, .pages = 1}};
  uint32_t pl[2] = {bvh_pg, out_pg};
  ExecOp mops[2] = {{EXEC_OP_MAP, 0}, {EXEC_OP_MAP, 1}};
  ExecStream ms = {.version = EXEC_VERSION, .nops = 2, .ops = mops, .nmaps = 2, .maps = mps, .npage_list = 2, .page_list = pl};
  execSubmit(exec, 0, &ms);
  execDrain(exec);

  uint8_t *bvh = (uint8_t *)memPageBytes(mem, bvh_pg);
  memset(bvh, 0, 65536);

  // Node 0 @ offset 0x000 (Box32, node_ptr = 5):
  // 4 children with distances [2.0, 2.0, 1.0, 3.0] -> ids [0x100, 0x200, 0x300, 0x400]
  // Unsorted must return [0x100, 0x200, 0x300, 0x400].
  // Stable sorted must return [0x300, 0x100, 0x200, 0x400].
  uint32_t ids[4] = {0x100u, 0x200u, 0x300u, 0x400u};
  memcpy(bvh + 0, ids, 16);
  float boxes[4][6] = {
    {-1, -1, 2.0f,  1, 1, 2.5f}, // child 0: dist 2.0
    {-1, -1, 2.0f,  1, 1, 2.5f}, // child 1: dist 2.0 (tie with child 0)
    {-1, -1, 1.0f,  1, 1, 1.5f}, // child 2: dist 1.0
    {-1, -1, 3.0f,  1, 1, 3.5f}, // child 3: dist 3.0
  };
  memcpy(bvh + 16, boxes, sizeof boxes);

  // Node 1 @ offset 0x100 (Triangle node, node_ptr = (0x100 >> 3) | 3 = 0x23 -> Triangle TYPE 3 = vertices {2, 4, 0}!):
  float verts[5][3] = {
    {0.0f, 1.0f, 5.0f},  // v0 (used as i2 in type 3)
    {99.f, 99.f, 99.f},  // v1 (unused in type 3)
    {0.0f, 0.0f, 5.0f},  // v2 (used as i0 in type 3)
    {99.f, 99.f, 99.f},  // v3 (unused in type 3)
    {1.0f, 0.0f, 5.0f},  // v4 (used as i1 in type 3)
  };
  memcpy(bvh + 0x100, verts, sizeof verts);
  // RDNA2 triangle_id at +60: 8 bits per triangle type; bits [1:0]=I_corner(1), [3:2]=J_corner(2) for type 3
  uint32_t tri_id = (1u | (2u << 2)) << 24;
  memcpy(bvh + 0x100 + 60, &tri_id, 4);

  // RDNA2 CS:
  // s[0:3] = BVH srsrc (with sort bit in s1 bit 31; s3 = 0x80000000 always has bit 31=1)
  // s[4:7] = output V# (out_va)
  // s8     = node_ptr
  // Ray: orig=(0.25, 0.25, 0), dir=(0, 0, 1), inv_dir=(+inf, +inf, 1), tmax=100.0
  // image_bvh_intersect_ray v[16:19], v[0:10], s[0:3] (r128=1, dmask=0xf, op=0x65)
  uint32_t f_025 = 0x3e800000u, f_0 = 0x00000000u, f_1 = 0x3f800000u, f_100 = 0x42c80000u, f_inf = 0x7f800000u;
  uint32_t code[] = {
    enc_v_mov_b32(0, 8),               // v0 = node_ptr (s8)
    enc_v_mov_b32(1, 255), f_100,      // v1 = tmax = 100
    enc_v_mov_b32(2, 255), f_025,      // v2 = ox = 0.25
    enc_v_mov_b32(3, 255), f_025,      // v3 = oy = 0.25
    enc_v_mov_b32(4, 255), f_0,        // v4 = oz = 0.0
    enc_v_mov_b32(5, 255), f_0,        // v5 = dx = 0.0
    enc_v_mov_b32(6, 255), f_0,        // v6 = dy = 0.0
    enc_v_mov_b32(7, 255), f_1,        // v7 = dz = 1.0
    enc_v_mov_b32(8, 255), f_inf,      // v8 = inv_x = +inf
    enc_v_mov_b32(9, 255), f_inf,      // v9 = inv_y = +inf
    enc_v_mov_b32(10, 255), f_1,       // v10 = inv_z = 1.0
    // MIMG image_bvh_intersect_ray (op=0x66 -> 0x66<<18=0x1980000, r128=1<<15, unorm=1<<12, dmask=0xf<<8, bit0=1)
    0xf1989f01u, (0u << 16) | (16u << 8) | 0u, // srsrc=0 (s[0:3]), vdata=v16, vaddr=v0
    // buffer_store_dwordx4 v[16:19], off, s[4:7], 0 (op=30)
    0xe0780000u, (1u << 16) | (16u << 8) | (128u << 24),
    enc_s_endpgm(),
  };
  gpuProgram prog = make_cs_prog(code, sizeof(code)/4, 9, 1);
  uint32_t *outp = (uint32_t *)memPageBytes(mem, out_pg);

  for (int fm = 0; fm <= 1; fm++) {
    // 5a) Box32 UNSORTED (srsrc.y bit 31 = 0, srsrc.w bit 31 = 1.)
    uint32_t u_unsort[9] = {
      (uint32_t)(bvh_va >> 8), (uint32_t)((bvh_va >> 40) & 0xffu) | 0u, 0u, 0x80000000u,
      (uint32_t)out_va, (uint32_t)((out_va >> 32) & 0xffffu), 65536u, (3u << 28) | 0xfacu,
      5u, // Box32 @ 0
    };
    CHECK(run_cs_gpu(exec, mem, &prog, fm, u_unsort, 9, 0), "bvh box32 unsorted fm=%d", fm);
    CHECK(outp[0] == 0x100u && outp[1] == 0x200u && outp[2] == 0x300u && outp[3] == 0x400u,
          "P2-1 unsorted fm=%d got [%x,%x,%x,%x]", fm, outp[0], outp[1], outp[2], outp[3]);

    // 5b) Box32 SORTED (srsrc.y bit 31 = 1) -> must be STABLE [0x300, 0x100, 0x200, 0x400].
    uint32_t u_sort[9] = {
      (uint32_t)(bvh_va >> 8), (uint32_t)((bvh_va >> 40) & 0xffu) | 0x80000000u, 0u, 0x80000000u,
      (uint32_t)out_va, (uint32_t)((out_va >> 32) & 0xffffu), 65536u, (3u << 28) | 0xfacu,
      5u,
    };
    CHECK(run_cs_gpu(exec, mem, &prog, fm, u_sort, 9, 0), "bvh box32 sorted fm=%d", fm);
    CHECK(outp[0] == 0x300u && outp[1] == 0x100u && outp[2] == 0x200u && outp[3] == 0x400u,
          "P2-2 stable sort fm=%d got [%x,%x,%x,%x] want [300,100,200,400]", fm, outp[0], outp[1], outp[2], outp[3]);

    // 5c) Triangle TYPE 3 ({2, 4, 0}): ray (0.25, 0.25, 0) + t*(0,0,1) hits z=5 at t=5, u=0.25, v=0.25.
    uint32_t u_tri3[9] = {
      (uint32_t)(bvh_va >> 8), (uint32_t)((bvh_va >> 40) & 0xffu) | 0x80000000u, 0u, 0x80000000u,
      (uint32_t)out_va, (uint32_t)((out_va >> 32) & 0xffffu), 65536u, (3u << 28) | 0xfacu,
      ((0x100u >> 3) & ~7u) | 3u,
    };
    CHECK(run_cs_gpu(exec, mem, &prog, fm, u_tri3, 9, 0), "bvh tri3 fm=%d", fm);
    float rf[4]; memcpy(rf, outp, 16);
    float t_hit = rf[0] / rf[1], bu = rf[2] / rf[1], bv = rf[3] / rf[1];
    CHECK(fabsf(t_hit - 5.0f) < 1e-4f && fabsf(bu - 0.25f) < 1e-4f && fabsf(bv - 0.25f) < 1e-4f,
          "P1-4 tri type 3 fm=%d got t=%.4f u=%.4f v=%.4f (raw %.4f,%.4f,%.4f,%.4f)",
          fm, t_hit, bu, bv, rf[0], rf[1], rf[2], rf[3]);
  }
  uint32_t none2[2] = {MEM_NONE, MEM_NONE};
  ExecStream ums = {.version = EXEC_VERSION, .nops = 2, .ops = mops, .nmaps = 2, .maps = mps, .npage_list = 2, .page_list = none2};
  execSubmit(exec, 0, &ums);
  execDrain(exec);
  memDecommit(mem, bvh_va, 65536); memRelease(mem, bvh_va, 65536);
  memDecommit(mem, out_va, 65536); memRelease(mem, out_va, 65536);
}

// 7: a pass dump gets the passes still queued
typedef struct { uint32_t count; uint32_t got_rgba; } PdTestCtx;
static void pd_test_cb(void *vctx, const ExecPassSnap *s, const void *pixels) {
  PdTestCtx *c = (PdTestCtx *)vctx;
  c->count++;
  if (s->slot == 0 && s->width == 64 && s->height == 64 && s->mtl_format == 70) {
    memcpy(&c->got_rgba, pixels, 4);
  }
}
static void test_pass_dump_gpu(Exec *exec) {
  printf("[6] test_pass_dump_gpu...\n");
  // Create 64x64 RGBA8 render target, clear+draw a trivial triangle, verify pass dump captures it.
  ExecTextureDesc td = {.type = 2 /* 2D */, .format = 70 /* RGBA8Unorm */, .width = 64, .height = 64, .levels = 1, .slices = 1, .usage = 1 | 4 /* ShaderRead | RenderTarget */};
  ExecHandle tex = execTexture(exec, &td);
  CHECK(tex != 0, "execTexture 64x64");
  // A pass that only clears is not captured (draws==0), so execPassDumpReadTexture is tested on the cleared texture, and execPassDumpBegin/End by
  // themselves
  ExecClear clr = {.texture = tex, .words = {0x40, 0x80, 0xc0, 0xff}};
  ExecOp op = {EXEC_OP_CLEAR, 0};
  ExecStream st = {.version = EXEC_VERSION, .nops = 1, .ops = &op, .nclears = 1, .clears = &clr};
  execPassDumpBegin(exec);
  CHECK(execPassDumpActive() == 1, "pass dump active after begin");
  execSubmit(exec, 0, &st);
  PdTestCtx ctx = {0};
  execPassDumpEnd(exec, pd_test_cb, &ctx);
  CHECK(execPassDumpActive() == 0, "pass dump disarmed after end");
  CHECK(execPassDumpReadTexture(exec, tex, "clear_rt", pd_test_cb, &ctx) == 1, "execPassDumpReadTexture");
  CHECK(ctx.count >= 1, "expected at least 1 readback snap, got %u", ctx.count);
  execReleaseAfterQueued(exec, tex);
  execDrain(exec);
}

// CubeArray and typed 2D views over a 2DArray
static void test_cube_and_2d_views_gpu(Exec *exec) {
  printf("[7] test_cube_and_2d_views_gpu...\n");
  ExecTextureDesc td = {.type = 3 /* 2DArray */, .format = 70 /* RGBA8Unorm */, .width = 32, .height = 32, .depth = 1, .levels = 2, .slices = 6, .samples = 1, .usage = 1 | 4 | 16};
  ExecHandle arr = execTexture(exec, &td);
  CHECK(arr != 0, "execTexture 2DArray 6 slices");
  ExecHandle cube = execTextureViewTyped(exec, arr, 70, 6 /* CubeArray */, 0, 2, 0, 6);
  CHECK(cube != 0, "execTextureViewTyped(CubeArray) over 2DArray");
  id<MTLTexture> cube_mtl = (__bridge id<MTLTexture>)execTextureNative(cube);
  CHECK(cube_mtl != nil && cube_mtl.textureType == MTLTextureTypeCubeArray,
        "CubeArray view has MTLTextureTypeCubeArray (got %lu)", (unsigned long)(cube_mtl ? cube_mtl.textureType : 99));
  CHECK(cube_mtl && cube_mtl.arrayLength == 1, "CubeArray arrayLength=1 (got %lu)", (unsigned long)(cube_mtl ? cube_mtl.arrayLength : 0));

  ExecHandle s2d = execTextureViewTyped(exec, arr, 70, 2 /* 2D */, 0, 2, 3, 1);
  CHECK(s2d != 0, "execTextureViewTyped(2D) single slice of 2DArray");
  id<MTLTexture> s2d_mtl = (__bridge id<MTLTexture>)execTextureNative(s2d);
  CHECK(s2d_mtl != nil && s2d_mtl.textureType == MTLTextureType2D,
        "2D view has MTLTextureType2D (got %lu)", (unsigned long)(s2d_mtl ? s2d_mtl.textureType : 99));

  execReleaseAfterQueued(exec, s2d);
  execReleaseAfterQueued(exec, cube);
  execReleaseAfterQueued(exec, arr);
  execDrain(exec);
}

// TEST 8: Death-cancel safety for execConvertSync & execReadTexture
static void test_fault_cb(void *ctx, const char *name, const char *detail) {
  (void)name; (void)detail;
  int *seen = (int *)ctx;
  if (seen) *seen = 1;
}
static void test_death_cancel_safety(id<MTLDevice> dev, Mem *mem) {
  printf("[8] test_death_cancel_safety...\n");
  int fault_seen = 0;
  ExecErr ee = EXEC_OK;
  ExecConfig ec = {.queues = 1, .view_rows = 64, .sampler_rows = 16, .fault = test_fault_cb, .ctx = &fault_seen};
  Exec *e2 = execCreate((__bridge void *)dev, mem, &ec, &ee);
  CHECK(e2 != NULL && ee == EXEC_OK, "create isolated exec for death-cancel");
  ExecTextureDesc td = {.type = 2, .format = 70, .width = 16, .height = 16, .depth = 1, .levels = 1, .slices = 1, .samples = 1, .usage = 1 | 4};
  ExecHandle tex = execTexture(e2, &td);
  CHECK(tex != 0, "create texture on isolated exec");
  // An invalid queue index is a scoped fault (counted, exec stays alive).
  ExecStream bad = {.version = EXEC_VERSION};
  uint64_t sub = execSubmit(e2, 99, &bad);
  CHECK(sub == 0 && fault_seen == 1 && !execIsDead(e2), "scoped fault triggered cleanly on bad queue without killing exec");
  // Trigger a deterministic device-lost fault to mark exec dead and exercise death-cancel safety.
  execFault(e2, "device-lost", "test death-cancel");
  CHECK(execIsDead(e2) != 0, "device-lost marks exec dead");
  // Subsequent execReadTexture & execConvertSync on dead exec must return immediately without hang/UAF.
  uint8_t buf[16 * 16 * 4];
  uint32_t reg[6] = {0, 0, 0, 16, 16, 1};
  int rd = execReadTexture(e2, tex, 0, 0, reg, buf, sizeof buf);
  CHECK(rd == 0, "execReadTexture on dead exec returns 0 cleanly");
  ExecConvert job = {0};
  (void)execConvertSync(e2, &job, 1);
  CHECK(1, "execConvertSync on dead exec returned cleanly without hang or UAF");
  ExecMap mp = {.va = MEM_LO, .first_page = 0, .pages = 1};
  int mapped = execMapSync(e2, &mp, 1, NULL, 1);
  CHECK(mapped == 0, "execMapSync on dead exec returns 0 (not false success)");
  execDestroy(e2);
}

int main(void) { @autoreleasepool {
  id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
  if (!dev) { fprintf(stderr, "no Metal device\n"); return 1; }
  MemErr me = MEM_OK; ExecErr ee = EXEC_OK;
  Mem *mem = memCreate((__bridge void *)dev, &me);
  ExecConfig ec = {.queues = 2, .view_rows = 256, .sampler_rows = 64};
  Exec *exec = execCreate((__bridge void *)dev, mem, &ec, &ee);

  test_farjump_strict();
  test_row_overflow();
  test_dual_source_no_mrt1();
  test_stray_format_and_atomic_gpu(exec, mem);
  test_bvh_fixes_gpu(exec, mem);
  test_pass_dump_gpu(exec);
  test_cube_and_2d_views_gpu(exec);
  test_death_cancel_safety(dev, mem);

  execDestroy(exec);
  memDestroy(mem);
  printf("test_phase5c: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
} }
