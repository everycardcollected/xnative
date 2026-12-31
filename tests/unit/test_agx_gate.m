// Checks on a real GPU for places where Apple's compiler has made wrong code, and for our noinline helpers: g_sbuf_slow and g_sload_slow with a
// thread pointer as output; arrays written in the loop over a Wave64's two halves, in all 64 lanes; g_fetchD and g_putD in Wave32 and Wave64; --neg
// plants a fault.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include "shader.h"
#include "gpu.h"
#include "mem.h"
#include "exec.h"

static void on_fault(void *ctx, const char *name, const char *detail) {
  (void)ctx;
  fprintf(stderr, "FATAL exec fault: %s: %s\n", name ? name : "?", detail ? detail : "");
  abort();
}

// Exact RDNA2 encoders
static uint32_t enc_s_getpc_b64(uint32_t sd) { return 0xbe801f00u | (sd << 16); }
static uint32_t enc_s_endpgm(void) { return 0xbf810000u; }
static uint32_t enc_v_mov_b32(uint32_t vd, uint32_t s0) { return 0x7e000200u | (vd << 17) | (s0 & 0x1ffu); }
static uint32_t enc_v_add_nc_u32(uint32_t vd, uint32_t s0, uint32_t v1) { return (37u << 25) | (vd << 17) | (v1 << 9) | (s0 & 0x1ffu); }
static uint32_t enc_v_xor_b32(uint32_t vd, uint32_t s0, uint32_t v1) { return (29u << 25) | (vd << 17) | (v1 << 9) | (s0 & 0x1ffu); }
static uint32_t enc_v_lshlrev_b32(uint32_t vd, uint32_t s0, uint32_t v1) { return (26u << 25) | (vd << 17) | (v1 << 9) | (s0 & 0x1ffu); }

// SMEM: [31:26]=0x3d (0xf4000000), op=[25:18], sdata=[12:6], sbase=[5:0] (in pairs of SGPRs); w1: soffset=[31:25], offset=[20:0]
static void enc_smem(uint32_t *out, uint32_t op, uint32_t sdata, uint32_t sbase_reg, uint32_t offset) {
  out[0] = 0xf4000000u | (op << 18) | ((sdata & 0x7fu) << 6) | ((sbase_reg >> 1) & 0x3fu);
  out[1] = (125u << 25) | (offset & 0x1fffffu); // soffset=125 (NULL=0)
}

// MUBUF: [31:26]=0x38 (0xe0000000), op=[24:18], offen=[12], offset=[11:0]; w1: soffset=[31:24], srsrc=[20:16] (in quads), vdata=[15:8], vaddr=[7:0]
static void enc_mubuf(uint32_t *out, uint32_t op, uint32_t vdata, uint32_t vaddr, uint32_t srsrc_reg, int offen, uint32_t offset) {
  out[0] = 0xe0000000u | (op << 18) | (offen ? (1u << 12) : 0u) | (offset & 0xfffu);
  out[1] = (128u << 24) | (((srsrc_reg >> 2) & 0x1fu) << 16) | ((vdata & 0xffu) << 8) | (vaddr & 0xffu); // soffset=128 (inline 0)
}

static void make_raw_vsharp(uint32_t v[4], uint64_t va, uint32_t bytes) {
  v[0] = (uint32_t)va;
  v[1] = (uint32_t)((va >> 32) & 0xffffu); // stride=0
  v[2] = bytes;
  // RDNA2 raw buffer: oob=3 (3u<<28), dst_sel=XYZW (4|5<<3|6<<6|7<<9), format=20 (32_UINT)
  v[3] = (3u << 28) | (4u | (5u << 3) | (6u << 6) | (7u << 9)) | (20u << 12);
}

static void make_fmt_vsharp_rgba32(uint32_t v[4], uint64_t va, uint32_t count) {
  v[0] = (uint32_t)va;
  v[1] = (uint32_t)((va >> 32) & 0xffffu) | (16u << 16); // stride=16
  v[2] = count;
  // RDNA2 32_32_32_32_UINT: img_fmt=75 (layout=14 128-bit, num=4 uint), oob=0 (index<count && off<stride)
  v[3] = (4u | (5u << 3) | (6u << 6) | (7u << 9)) | (75u << 12);
}

static int run_cs_opts(Exec *exec, const gpuProgram *prog, const uint32_t *user, uint32_t nuser, int fast_math) {
  gpuOptions opt = {.fault_trap = 1, .fast_math = fast_math ? 1u : 0u};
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
  ExecBind bind = {.compute = {.user_at = 0, .user_words = nuser}};
  ExecDispatch disp = {.pipeline = pipe, .bind = 0, .count = {1, 1, 1}};
  ExecOp op = {EXEC_OP_DISPATCH, 0};
  ExecStream st = {.version = EXEC_VERSION, .nops = 1, .ops = &op, .nbinds = 1, .binds = &bind,
                   .ndispatches = 1, .dispatches = &disp, .upload = (const uint8_t *)user, .upload_bytes = nuser * 4u};
  execSubmit(exec, 0, &st);
  execDrain(exec);
  execReleaseAfterQueued(exec, pipe);
  execDrain(exec);
  return 1;
}
static int run_cs(Exec *exec, const gpuProgram *prog, const uint32_t *user, uint32_t nuser) {
  return run_cs_opts(exec, prog, user, nuser, 0);
}

int main(int argc, char **argv) {
  int neg = (argc > 1 && strcmp(argv[1], "--neg") == 0);
  int failures = 0;
  @autoreleasepool {
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (!dev || ![dev supportsFamily:MTLGPUFamilyMetal4]) { fprintf(stderr, "Metal 4 required\n"); return 77; }
    MemErr merr = MEM_OK;
    Mem *mem = memCreate((__bridge void *)dev, &merr);
    memSetUnmappedMode(mem, MEM_UNMAPPED_ZERO_PAGE); // safe zero-page fallback for all 1,024 windows.

    uint64_t va = 0; uint32_t page = 0;
    if (memReserve(mem, 0, 256u * 1024u, MEM_PAGE, MEM_LO, MEM_HI, &va) != MEM_OK ||
        memPages(mem, 4, 1, &page) != MEM_OK) return 1;
    uint32_t pages[4] = {page, page + 1, page + 2, page + 3};
    if (memMap(mem, va, pages, 4, MEM_R | MEM_W) != MEM_OK) return 1;

    char tmpdir[] = "/tmp/xn_agx_gate_XXXXXX";
    if (!mkdtemp(tmpdir)) return 1;
    ExecConfig ec = {.queues = 1, .view_rows = 256, .sampler_rows = 256, .fault = on_fault, .archive = tmpdir};
    ExecErr eerr = EXEC_OK;
    Exec *ex = execCreate((__bridge void *)dev, mem, &ec, &eerr);
    ExecMap mp = {.va = va, .first_page = 0, .pages = 4};
    if (!execMapSync(ex, &mp, 1, pages, 4)) return 1;

    uint32_t *in_p  = (uint32_t *)(uintptr_t)va;
    uint32_t *out_p = (uint32_t *)(uintptr_t)(va + 65536ull);
    uint64_t in_va  = va;
    uint64_t out_va = va + 65536ull;

    // Seed input buffer with distinct non-zero values
    for (uint32_t i = 0; i < 256; i++) in_p[i] = 0x13570000u + i * 0x111u + 1u;

    // Test 1: g_sbuf_slow (s_buffer_load_dwordx4 with #define CODE via s_getpc_b64 + partial-OOB size=12)
    {
      memset(out_p, 0, 1024);
      uint32_t code[64]; uint32_t nw = 0;
      code[nw++] = enc_s_getpc_b64(12);                 // triggers #define CODE -> g_sbuf_slow.
      enc_smem(&code[nw], 10, 8, 0, 0); nw += 2;        // s_buffer_load_dwordx4 s[8:11], s[0:3], 0
      code[nw++] = enc_v_mov_b32(1, 8);                 // v1 = s8
      code[nw++] = enc_v_mov_b32(2, 9);                 // v2 = s9
      code[nw++] = enc_v_mov_b32(3, 10);                // v3 = s10
      code[nw++] = enc_v_mov_b32(4, 11);                // v4 = s11
      enc_mubuf(&code[nw], 28, 1, 0, 4, 0, 0);  nw += 2; // store v1 -> out[0]
      enc_mubuf(&code[nw], 28, 2, 0, 4, 0, 4);  nw += 2; // store v2 -> out[1]
      enc_mubuf(&code[nw], 28, 3, 0, 4, 0, 8);  nw += 2; // store v3 -> out[2]
      enc_mubuf(&code[nw], 28, 4, 0, 4, 0, 12); nw += 2; // store v4 -> out[3]
      code[nw++] = enc_s_endpgm();

      gpuInit inits[8];
      for (uint32_t i = 0; i < 8; i++) inits[i] = (gpuInit){.kind = GPU_IN_USER, .reg = (uint8_t)i, .count = 1, .index = i};
      gpuProgram p = {.stage = GPU_COMPUTE, .flags = GPU_F_DX10_CLAMP | GPU_F_WAVE32, .float_mode = 0xc0u, .code = code, .words = nw,
                      .group = {32, 1, 1}, .user_words = 8, .init = inits, .ninit = 8};
      uint32_t user[8];
      make_raw_vsharp(&user[0], in_va, 12); // 12 bytes -> 3 valid dwords + 1 OOB zero (tests both CODE and slow path)
      make_raw_vsharp(&user[4], out_va, 1024);
      int ok = run_cs(ex, &p, user, 8);
      int pass = ok && out_p[0] == in_p[0] && out_p[1] == in_p[1] && out_p[2] == in_p[2] && out_p[3] == 0u;
      printf("[1] g_sbuf_slow (s_buffer_load_dwordx4): %s (got=%08x,%08x,%08x,%08x want=%08x,%08x,%08x,00000000)\n",
             pass ? "PASS" : "FAIL", out_p[0], out_p[1], out_p[2], out_p[3], in_p[0], in_p[1], in_p[2]);
      if (!pass) failures++;
    }

    // Test 2: g_sload_slow (s_load_dwordx4 with #define CODE via s_getpc_b64)
    {
      memset(out_p, 0, 1024);
      uint32_t code[64]; uint32_t nw = 0;
      code[nw++] = enc_s_getpc_b64(12);                 // triggers #define CODE -> g_sload_slow.
      enc_smem(&code[nw], 2, 8, 0, 0); nw += 2;         // s_load_dwordx4 s[8:11], s[0:1], 0
      code[nw++] = enc_v_mov_b32(1, 8);
      code[nw++] = enc_v_mov_b32(2, 9);
      code[nw++] = enc_v_mov_b32(3, 10);
      code[nw++] = enc_v_mov_b32(4, 11);
      enc_mubuf(&code[nw], 28, 1, 0, 4, 0, 0);  nw += 2;
      enc_mubuf(&code[nw], 28, 2, 0, 4, 0, 4);  nw += 2;
      enc_mubuf(&code[nw], 28, 3, 0, 4, 0, 8);  nw += 2;
      enc_mubuf(&code[nw], 28, 4, 0, 4, 0, 12); nw += 2;
      code[nw++] = enc_s_endpgm();

      gpuInit inits[8];
      for (uint32_t i = 0; i < 8; i++) inits[i] = (gpuInit){.kind = GPU_IN_USER, .reg = (uint8_t)i, .count = 1, .index = i};
      gpuProgram p = {.stage = GPU_COMPUTE, .flags = GPU_F_DX10_CLAMP | GPU_F_WAVE32, .float_mode = 0xc0u, .code = code, .words = nw,
                      .group = {32, 1, 1}, .user_words = 8, .init = inits, .ninit = 8};
      uint32_t user[8] = {(uint32_t)in_va, (uint32_t)(in_va >> 32), 0, 0};
      make_raw_vsharp(&user[4], out_va, 1024);
      int ok = run_cs(ex, &p, user, 8);
      int pass = ok && out_p[0] == in_p[0] && out_p[1] == in_p[1] && out_p[2] == in_p[2] && out_p[3] == in_p[3];
      printf("[2] g_sload_slow (s_load_dwordx4):       %s (got=%08x,%08x,%08x,%08x want=%08x,%08x,%08x,%08x)\n",
             pass ? "PASS" : "FAIL", out_p[0], out_p[1], out_p[2], out_p[3], in_p[0], in_p[1], in_p[2], in_p[3]);
      if (!pass) failures++;
    }

    // Test 3: arrays written in the loop over a Wave64's two halves
    {
      memset(out_p, 0, 1024);
      uint32_t code[64]; uint32_t nw = 0;
      // v0 = local_id (0..63)
      // v1 = v0 + 17 (VOP2 inside dual lane loop -> writes v1[h_])
      // v2 = v1 ^ 0x2a (VOP2 reading v1[h_] -> writes v2[h_])
      // v3 = v0 << 2 (byte offset for lane)
      // buffer_store_dword v2, v3, s[0:3], 0 offen
      code[nw++] = enc_v_add_nc_u32(1, 128 + 17, 0);
      code[nw++] = enc_v_xor_b32(2, 128 + 42, 1);
      code[nw++] = enc_v_lshlrev_b32(3, 128 + 2, 0);
      enc_mubuf(&code[nw], 28, 2, 3, 0, 1, 0); nw += 2;
      code[nw++] = enc_s_endpgm();

      gpuInit inits[5];
      for (uint32_t i = 0; i < 4; i++) inits[i] = (gpuInit){.kind = GPU_IN_USER, .reg = (uint8_t)i, .count = 1, .index = i};
      inits[4] = (gpuInit){.kind = GPU_IN_LOCAL_ID, .vgpr = 1, .reg = 0, .count = 1, .index = 0};
      gpuProgram p = {.stage = GPU_COMPUTE, .flags = GPU_F_DX10_CLAMP /* Wave64 */, .float_mode = 0xc0u, .code = code, .words = nw,
                      .group = {64, 1, 1}, .user_words = 4, .init = inits, .ninit = 5};
      uint32_t user[4];
      make_raw_vsharp(&user[0], out_va, 1024);
      int ok = run_cs(ex, &p, user, 4);
      int bad = 0;
      for (uint32_t lane = 0; lane < 64; lane++) {
        uint32_t want = (lane + 17u) ^ 42u;
        if (neg && lane == 33) want ^= 1u; // seeded fault.
        if (out_p[lane] != want) bad++;
      }
      int pass = ok && bad == 0;
      printf("[3] Wave64 dual-lane vN[2] store:        %s (bad=%d/64, lane0=%u lane31=%u lane32=%u lane63=%u)\n",
             pass ? "PASS" : "FAIL", bad, out_p[0], out_p[31], out_p[32], out_p[63]);
      if (!pass) failures++;
    }

    // Test 4: g_fetchD / g_putD audit (buffer_load_format_xyzw + buffer_store_format_xyzw, Wave32 & Wave64)
    for (int w64 = 0; w64 <= 1; w64++) {
      memset(out_p, 0, 4096);
      uint32_t code[64]; uint32_t nw = 0;
      // v0 = local_id (index 0..31 or 0..63), idxen=1 (bit 13 = 0x2000)
      // buffer_load_format_xyzw v[4:7], v0, s[0:3], 0 idxen
      code[nw++] = 0xe0002000u | (3u << 18); // op=3, idxen=1
      code[nw++] = (128u << 24) | (0u << 16) | (4u << 8) | 0u;
      // buffer_store_format_xyzw v[4:7], v0, s[4:7], 0 idxen
      code[nw++] = 0xe0002000u | (7u << 18); // op=7, idxen=1
      code[nw++] = (128u << 24) | (1u << 16) | (4u << 8) | 0u;
      code[nw++] = enc_s_endpgm();

      gpuInit inits[9];
      for (uint32_t i = 0; i < 8; i++) inits[i] = (gpuInit){.kind = GPU_IN_USER, .reg = (uint8_t)i, .count = 1, .index = i};
      inits[8] = (gpuInit){.kind = GPU_IN_LOCAL_ID, .vgpr = 1, .reg = 0, .count = 1, .index = 0};
      uint32_t nlanes = w64 ? 64u : 32u;
      gpuProgram p = {.stage = GPU_COMPUTE, .flags = GPU_F_DX10_CLAMP | (w64 ? 0u : GPU_F_WAVE32), .float_mode = 0xc0u, .code = code, .words = nw,
                      .group = {nlanes, 1, 1}, .user_words = 8, .init = inits, .ninit = 9};
      uint32_t user[8];
      make_fmt_vsharp_rgba32(&user[0], in_va, nlanes);
      make_fmt_vsharp_rgba32(&user[4], out_va, nlanes);
      int ok = run_cs(ex, &p, user, 8);
      int bad = 0;
      for (uint32_t i = 0; i < nlanes * 4u; i++) {
        if (out_p[i] != in_p[i]) bad++;
      }
      int pass = ok && bad == 0;
      printf("[4%c] g_fetchD/g_putD (%s):           %s (bad=%d/%u, got=%08x,%08x want=%08x,%08x)\n",
             w64 ? 'b' : 'a', w64 ? "Wave64" : "Wave32", pass ? "PASS" : "FAIL",
             bad, nlanes * 4u, out_p[0], out_p[4], in_p[0], in_p[4]);
      if (!pass) failures++;
    }

    // Test 5: g_load_x4_slow + g_storew_x4_slow (partial-OOB 12B raw buffer_load/store_dwordx4)
    {
      memset(out_p, 0, 1024);
      out_p[3] = 0xdeadbeefu; // sentinel at byte 12 (OOB for 12B store)
      uint32_t code[64]; uint32_t nw = 0;
      enc_mubuf(&code[nw], 14, 4, 0, 0, 0, 0); nw += 2; // buffer_load_dwordx4 v[4:7], off, s[0:3], 0
      enc_mubuf(&code[nw], 30, 4, 0, 4, 0, 0); nw += 2; // buffer_store_dwordx4 v[4:7], off, s[4:7], 0
      code[nw++] = enc_s_endpgm();
      gpuInit inits[8];
      for (uint32_t i = 0; i < 8; i++) inits[i] = (gpuInit){.kind = GPU_IN_USER, .reg = (uint8_t)i, .count = 1, .index = i};
      gpuProgram p = {.stage = GPU_COMPUTE, .flags = GPU_F_DX10_CLAMP | GPU_F_WAVE32, .float_mode = 0xc0u, .code = code, .words = nw,
                      .group = {32, 1, 1}, .user_words = 8, .init = inits, .ninit = 8};
      uint32_t user[8];
      make_raw_vsharp(&user[0], in_va, 12);
      make_raw_vsharp(&user[4], out_va, 12);
      int ok = run_cs_opts(ex, &p, user, 8, 1);
      int pass = ok && out_p[0] == in_p[0] && out_p[1] == in_p[1] && out_p[2] == in_p[2] && out_p[3] == 0xdeadbeefu;
      printf("[5] g_load/storew_x4_slow (fast_math=1): %s (got=%08x,%08x,%08x,%08x)\n",
             pass ? "PASS" : "FAIL", out_p[0], out_p[1], out_p[2], out_p[3]);
      if (!pass) failures++;
    }

    // Test 6: g_fetchD16_4/g_putD16_4 FP16 fast-path + missing .w=1.0f (fast_math=1)
    {
      memset(out_p, 0, 1024);
      // RG16F input: x=1.5 (0x3e00), y=-2.0 (0xc000) -> packed dword 0xc0003e00
      in_p[0] = 0xc0003e00u;
      uint32_t code[64]; uint32_t nw = 0;
      // buffer_load_format_xyzw v[4:7], v0, s[0:3], 0 idxen -> loads RG16F -> (1.5, -2.0, 0.0, 1.0): .w must be 1.0
      code[nw++] = 0xe0002000u | (3u << 18);
      code[nw++] = (128u << 24) | (0u << 16) | (4u << 8) | 0u;
      // buffer_store_format_xyzw v[4:7], v0, s[4:7], 0 idxen -> stores RGBA32F
      code[nw++] = 0xe0002000u | (7u << 18);
      code[nw++] = (128u << 24) | (1u << 16) | (4u << 8) | 0u;
      code[nw++] = enc_s_endpgm();
      gpuInit inits[9];
      for (uint32_t i = 0; i < 8; i++) inits[i] = (gpuInit){.kind = GPU_IN_USER, .reg = (uint8_t)i, .count = 1, .index = i};
      inits[8] = (gpuInit){.kind = GPU_IN_LOCAL_ID, .vgpr = 1, .reg = 0, .count = 1, .index = 0};
      gpuProgram p = {.stage = GPU_COMPUTE, .flags = GPU_F_DX10_CLAMP | GPU_F_WAVE32, .float_mode = 0xc0u, .code = code, .words = nw,
                      .group = {32, 1, 1}, .user_words = 8, .init = inits, .ninit = 9};
      uint32_t user[8];
      // RG16F: img_fmt=29 (stride=4), dst_sel=XYZW
      user[0] = (uint32_t)in_va; user[1] = (uint32_t)((in_va >> 32) & 0xffffu) | (4u << 16);
      user[2] = 1; user[3] = (4u | (5u << 3) | (6u << 6) | (7u << 9)) | (29u << 12);
      // RGBA32F: img_fmt=77 (stride=16), dst_sel=XYZW
      user[4] = (uint32_t)out_va; user[5] = (uint32_t)((out_va >> 32) & 0xffffu) | (16u << 16);
      user[6] = 1; user[7] = (4u | (5u << 3) | (6u << 6) | (7u << 9)) | (77u << 12);
      int ok = run_cs_opts(ex, &p, user, 8, 1);
      int pass = ok && out_p[0] == 0x3fc00000u && out_p[1] == 0xc0000000u && out_p[2] == 0x00000000u && out_p[3] == 0x3f800000u;
      printf("[6] RG16F missing .w=1.0f (fast_math=1): %s (got=%08x,%08x,%08x,%08x want=3fc00000,c0000000,00000000,3f800000)\n",
             pass ? "PASS" : "FAIL", out_p[0], out_p[1], out_p[2], out_p[3]);
      if (!pass) failures++;
    }

    // Test 7: Software FP64 (v_add_f64 + v_cvt_f32_f64) for diner CS PSOs
    {
      memset(out_p, 0, 1024);
      // in_p[0..1] = double(1.5) = 0x3ff80000_00000000, in_p[2..3] = double(-0.25) = 0xbfd00000_00000000
      // Sum = double(1.25) = 0x3ff40000_00000000 -> float(1.25f) = 0x3fa00000
      in_p[0] = 0x00000000u; in_p[1] = 0x3ff80000u;
      in_p[2] = 0x00000000u; in_p[3] = 0xbfd00000u;
      uint32_t code[64]; uint32_t nw = 0;
      // float_mode=0xc0: bits [3:2]=0 round fp64/fp16 to nearest even, as s_setreg_imm32_b32 hwreg(1, 2, 2), 0 does
      enc_mubuf(&code[nw], 14, 4, 0, 0, 0, 0); nw += 2; // buffer_load_dwordx4 v[4:7], off, s[0:3], 0
      // VOP3 v_add_f64 (op=356 = 0x164) v[8:9], v[4:5], v[6:7]
      code[nw++] = 0xd4000000u | (356u << 16) | 8u;
      code[nw++] = ((256u + 4u) & 0x1ffu) | (((256u + 6u) & 0x1ffu) << 9);
      // VOP1 v_cvt_f32_f64 (op=15) v10, v[8:9]: [31:25]=0x3f (0x7e000000), vdst=[24:17], op=[16:9], src0=[8:0]
      code[nw++] = 0x7e000000u | (10u << 17) | (15u << 9) | (256u + 8u);
      enc_mubuf(&code[nw], 28, 8, 0, 4, 0, 0);  nw += 2; // out[0] = v8 (f64 lo)
      enc_mubuf(&code[nw], 28, 9, 0, 4, 0, 4);  nw += 2; // out[1] = v9 (f64 hi)
      enc_mubuf(&code[nw], 28, 10, 0, 4, 0, 8); nw += 2; // out[2] = v10 (f32)
      code[nw++] = enc_s_endpgm();
      gpuInit inits[8];
      for (uint32_t i = 0; i < 8; i++) inits[i] = (gpuInit){.kind = GPU_IN_USER, .reg = (uint8_t)i, .count = 1, .index = i};
      gpuProgram p = {.stage = GPU_COMPUTE, .flags = GPU_F_DX10_CLAMP | GPU_F_WAVE32, .float_mode = 0xc0u, .code = code, .words = nw,
                      .group = {32, 1, 1}, .user_words = 8, .init = inits, .ninit = 8};
      uint32_t user[8];
      make_raw_vsharp(&user[0], in_va, 64);
      make_raw_vsharp(&user[4], out_va, 64);
      int ok = run_cs_opts(ex, &p, user, 8, 1);
      int pass = ok && out_p[0] == 0x00000000u && out_p[1] == 0x3ff40000u && out_p[2] == 0x3fa00000u;
      printf("[7] v_add_f64 + v_cvt_f32_f64:           %s (got=%08x_%08x f32=%08x want=3ff40000_00000000 f32=3fa00000)\n",
             pass ? "PASS" : "FAIL", out_p[1], out_p[0], out_p[2]);
      if (!pass) failures++;
    }

    // Teardown
    uint32_t none4[4] = {MEM_NONE, MEM_NONE, MEM_NONE, MEM_NONE};
    execMapSync(ex, &mp, 1, none4, 4);
    execDrain(ex);
    execDestroy(ex);
    memMap(mem, va, none4, 4, 0);
    memFree(mem, page, 4);
    memRelease(mem, va, 256u * 1024u);
    memDestroy(mem);
  }
  printf("test_agx_gate%s: %d failure(s)\n", neg ? " --neg" : "", failures);
  if (neg) return failures > 0 ? 0 : 1;
  return failures == 0 ? 0 : 1;
}
