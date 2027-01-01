// Processor-only corpus check. wide_groups.py links the Metal text writer
// to the capture below, so no text compiler, device or cache is involved.
#include "gpu.h"
#include "v2/access2.h"
#include "shader.h"
#include "xn_group_list.h"
#include "xn_heavy.h"
#include "xn_one_lane.h"
#include "xn_soft_f64.h"
#include "xn_tex_fence.h"
#include "xn_wide_groups.h"
#include "backend/msc_host.h"
#include <CommonCrypto/CommonDigest.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#ifdef FIXED
#include "gfx_class_facts.h"
#endif

static int wide, checked, failed;
static unsigned group;
#ifndef BASELINE
static uint8_t *normal;
static size_t bytes;
#endif

#ifndef CONVERT
// Return the full converter input so both the proof and the build ID
// comparison run without invoking the converter on thousands of programs.
int mscAvailable(void) { return 1; }
int mscCompileDxil(const uint8_t *data, size_t size, const MscCompileOpts *o,
                   uint8_t **lib, size_t *n, char why[160]) {
  (void)why;
  if (wide && (o->threads != XN_WIDE_THREADS || o->stage != DX_STAGE_CS)) failed = 1;
  *lib = malloc(*n = size);
  if (!*lib) return 1;
  memcpy(*lib, data, size);
  return 0;
}
#endif

int shaderCompileMetalWithFingerprint(const char *s, size_t n, const XnShaderFingerprint *fp,
                                      int inv, uint8_t **out, size_t *len, char why[160]) {
  (void)fp; (void)inv; (void)why;
  *out = (uint8_t *)strndup(s, n);
  *len = n;
  return *out != NULL;
}

#ifndef BASELINE
// Observe the actual modules as they go to the bitcode writer. For the wide
// one, serialize first. Undo only the allowed operations and serialize again.
// All bytes including operands, branches, metadata and the checksum must
// reproduce the normal DXIL. The converter receives the first, unedited bytes.
#define dxilSerialize serializeModule
#include "backend/dxil_bc.c"
#undef dxilSerialize
static unsigned constants, instructions;

static int undoInputs(DxilMod *m) {
  if (m->gx != XN_WIDE_THREADS || m->gy != 1 || m->gz != 1 ||
      m->fn_used[DX_FN_GROUP_ID] || m->fn_used[DX_FN_FLAT_TID_IN_GROUP] ||
      m->lds_nwords || m->nconst < constants) return 0;
  unsigned extra = 0;
  for (unsigned b = 0; b < m->nblk; b++) {
    DxBlock *bb = &m->blks[b];
    unsigned out = 0;
    for (unsigned k = 0; k < bb->ninst; k++) {
      unsigned id = bb->insts[k];
      DxInst *in = &m->insts[id];
      if (in->kind == IK_CALL && in->op == DX_FN_THREAD_ID) {
        uint32_t op, axis;
        if (in->ty != DX_TY_I32 || in->nargs != 2 ||
            !lvnIsConstU32(m, m->args[in->arg_off], &op) || op != 93 ||
            !lvnIsConstU32(m, m->args[in->arg_off + 1], &axis) || axis > 2) return 0;
        int place = 0;
        if (!axis) {
          uint32_t divisor;
          if (id < instructions || ++k == bb->ninst) return 0;
          extra++;
          in = &m->insts[bb->insts[k]];
          if (in->kind != IK_BINOP || in->ty != DX_TY_I32 || in->flags || in->nargs != 2 ||
              m->args[in->arg_off] != id || !lvnIsConstU32(m, m->args[in->arg_off + 1], &divisor) ||
              divisor != group || (in->op != DX_BIN_UDIV && in->op != DX_BIN_UREM)) return 0;
          place = in->op == DX_BIN_UREM;
        }
        in->kind = IK_CALL;
        in->op = place ? DX_FN_FLAT_TID_IN_GROUP : DX_FN_GROUP_ID;
        in->nargs = place ? 1 : 2;
        m->args[in->arg_off] = dxilConstI32(m, place ? 96 : 94);
        if (!place) m->args[in->arg_off + 1] = dxilConstI32(m, axis);
        m->fn_used[in->op] = 1;
      }
      bb->insts[out++] = bb->insts[k];
    }
    bb->ninst = out;
  }
  if (m->ninst != instructions + extra) return 0;
  // No consumer may refer to a removed grid read or one of the new constants.
  for (unsigned i = 0; i < instructions; i++) {
    const DxInst *in = &m->insts[i];
    for (unsigned a = 0; a < in->nargs; a += in->kind == IK_PHI ? 2 : 1) {
      DxVal v = m->args[in->arg_off + a];
      if (v & DX_VAL_CONST ? (v & ~DX_VAL_CONST) >= constants : v >= instructions) return 0;
    }
  }
  m->gx = group;
  m->fn_used[DX_FN_THREAD_ID] = 0;
  m->nconst = constants;
  m->ninst = instructions;
  return 1;
}

int dxilSerialize(DxilMod *m, uint8_t **data, size_t *size) {
  if (!wide) {
    constants = m->nconst;
    instructions = m->ninst;
    group = m->gx;
  }
  int rc = serializeModule(m, data, size);
  if (rc) return rc;
  if (!wide) {
    free(normal);
    normal = malloc(bytes = *size);
    memcpy(normal, *data, bytes);
  } else {
    uint8_t *back = NULL;
    size_t n = 0;
    checked = undoInputs(m) && !serializeModule(m, &back, &n) && n == bytes && !memcmp(normal, back, n);
    free(back);
  }
  return 0;
}

// Use all three coordinates, a non-power-of-two group, and an ordinary
// addition that must survive unchanged. Also try a kernel with no IDs.
static void selfTest(void) {
  for (int fault = -1; fault <= 3; fault++) {
    DxilMod *m = dxilModCreate(96, 1, 1, 32);
    assert(m);
    dxilSetBlock(m, dxilAddBlock(m));
    DxVal sum = 0;
    if (fault >= 0) {
      DxVal flat[] = {dxilConstI32(m, 96)};
      sum = dxilCall(m, DX_FN_FLAT_TID_IN_GROUP, flat, 1);
      for (unsigned i = 0; i < 3; i++) {
        DxVal id[] = {dxilConstI32(m, 94), dxilConstI32(m, i)};
        DxVal axis = dxilCall(m, DX_FN_GROUP_ID, id, 2);
        sum = dxilBinop(m, DX_TY_I32, DX_BIN_ADD, sum, axis, 0);
      }
    }
    dxilRetVoid(m);
    uint8_t *bc;
    size_t n;
    wide = 0;
    assert(!dxilGroupUses(m) && !dxilSerialize(m, &bc, &n));
    free(bc);
    wide = 1;
    assert(dxilWideGroups(m, XN_WIDE_THREADS));
    if (fault == 1) m->insts[sum].op = DX_BIN_SUB;
    if (fault == 2) m->gx = 32;
    if (fault == 3) m->args[m->insts[0].arg_off + 1] = dxilConstI32(m, 64);
    assert(!dxilSerialize(m, &bc, &n) && checked == (fault <= 0));
    free(bc);
    dxilModFree(m);
  }
  DxilMod *m = dxilModCreate(64, 1, 1, 32);
  assert(m);
  dxilSetBlock(m, dxilAddBlock(m));
  DxVal barrier[] = {dxilConstI32(m, 80), dxilConstI32(m, 2)};
  dxilCall(m, DX_FN_BARRIER, barrier, 2);
  assert(!dxilGroupUses(m));
  barrier[1] = dxilConstI32(m, 3);
  dxilCall(m, DX_FN_BARRIER, barrier, 2);
  assert(dxilGroupUses(m) == DX_GROUP_SHARED);
  DxVal derivative[] = {dxilConstI32(m, 83), dxilConstF32(m, 0)};
  dxilCall(m, DX_FN_UNARY_F32, derivative, 2);
  assert(dxilGroupUses(m) == (DX_GROUP_SHARED | DX_GROUP_QUAD));
  DxVal grid[] = {dxilConstI32(m, 93), dxilConstI32(m, 0)};
  dxilCall(m, DX_FN_THREAD_ID, grid, 2);
  assert(dxilGroupUses(m) & DX_GROUP_UNKNOWN);
  dxilModFree(m);
  free(normal);
  normal = NULL;
  fprintf(stderr, "PASS DXIL inputs, barriers, derivatives and three planted changes\n");
}

// Compare both complete texts against the exact old and new signatures.
static int checkText(const char *a, const char *b) {
  const char *p = strstr(a, "[[kernel,"), *q = strstr(b, "[[kernel,");
  if (!p || !q || p-a != q-b || memcmp(a, b, p-a)) return 0;
  const char *slot = strstr(p, "NativeSlot *ns_ [[buffer(1)]]") ? ", const device NativeSlot *ns_ [[buffer(1)]]" : "";
  char old[512], now[512];
  int n = snprintf(old, sizeof old, "[[kernel, max_total_threads_per_threadgroup(%u)]] void main0(constant gpuEnv &env [[buffer(0)]]%s, uint3 group_ [[threadgroup_position_in_grid]], uint simd_ [[thread_index_in_simdgroup]], uint sg_ [[simdgroup_index_in_threadgroup]]) {\n", group, slot);
  int k = snprintf(now, sizeof now, "[[kernel, max_total_threads_per_threadgroup(%u)]] void main0(constant gpuEnv &env [[buffer(0)]]%s, uint3 grid_ [[thread_position_in_grid]]) {\nconst uint3 group_ = uint3(grid_.x / %uu, grid_.y, grid_.z);\nconst uint place_ = grid_.x %% %uu, sg_ = place_ / 32u, simd_ = place_ %% 32u;\n", XN_WIDE_THREADS, slot, group, group);
  return !strncmp(p, old, n) && !strncmp(q, now, k) && !strcmp(p+n, q+k);
}
#endif

static void digest(const ShaderOutput *s) {
  CC_SHA256_CTX ctx;
  CC_SHA256_Init(&ctx);
  CC_SHA256_Update(&ctx, &s->reflect, sizeof s->reflect);
  CC_SHA256_Update(&ctx, s->ir_bytes, (CC_LONG)s->ir_len);
  if (s->msc_abi) CC_SHA256_Update(&ctx, s->msc_abi, s->msc_abi_bytes);
  if (s->nbind_slots) CC_SHA256_Update(&ctx, s->bind_slots, s->nbind_slots * sizeof(BindSlotDesc));
  uint8_t hash[32];
  CC_SHA256_Final(hash, &ctx);
  for (unsigned i = 0; i < 32; i++) printf("%02x", hash[i]);
}

static void measure(const char *path, const uint8_t *code, size_t len) {
  const char *base = strrchr(path, '/');
  base = base ? base + 1 : path;
  const uint64_t guest = strtoull(base, NULL, 16);
  ShaderCompileOpts o = {.flags = SHADER_OPT_ENGINE_ABI | shaderEnvFlags() |
    SHADER_OPT_NATIVE_BIND | SHADER_OPT_FAST_MATH | SHADER_OPT_COMPACT_ATTRS};
  if (xnTexFence(guest)) o.flags |= SHADER_OPT_TEX_FENCE;
  if (xnSoftF64(guest)) o.flags |= SHADER_OPT_SOFT_F64;
  if (xnGroupList(guest)) o.flags |= SHADER_OPT_GROUP_LIST;
  if (!xnProvenOpen(guest)) o.flags |= SHADER_OPT_PROVEN;
  if (xnOneLaneCompute(guest)) {
    o.flags |= SHADER_OPT_ONE_LANE;
    if (xnPlainMul(guest)) o.flags |= SHADER_OPT_PLAIN_MUL;
  }
  const XnHeavy *row = xnHeavy(SHADER_STAGE_COMPUTE, guest, code, len);
  if (row) { o.flags |= row->opts; o.target_uint_mask = row->forms; }
  ShaderOutput a = {0}, b = {0};
  wide = 0;
  checked = 0;
  printf("%s\t", base);
  gpuProgram p;
  char why[160];
  if (gpuOpen(code, len, &p, why) != GPU_OK) { failed = 1; puts("-\t-\t0\tbad input"); return; }
  int compute = p.stage == GPU_COMPUTE;
  gpuClose(&p);
  if (!compute) { puts("-\t-\t0\tother stage"); return; }
  if (shaderCompile(code, len, &o, &a) != SHADER_OK) {
    fprintf(stderr, "%s: ordinary: %s\n", base, a.why);
    puts("-\t-\t0\ttranslation failed");
    shaderFree(&a);
    return;
  }
#ifndef BASELINE
  if (xnBoomKind(guest)) {
    digest(&a);
    printf("\t%s\t%u\t%s\n", a.msc_abi ? "DXIL" : "MSL", a.reflect.group[0], xnWideName(XN_WIDE_PARTICLE));
    shaderFree(&a);
    return;
  }
#endif
#ifdef FIXED
  // Make a fixed-format copy as the precompiler does. For the wide one,
  // keep only what can be recovered from the two resulting binding tables.
  VariantProof facts = {.enabled = 1, .specialize = VARIANT_MSC_SLOT_CLASSES,
                        .guess = V2_GUESS_KINDS | V2_GUESS_SIZES};
  ShaderOutput fixed = {0};
  if (!a.msc_abi || shaderCompileBound(code, len, &o, &facts, &fixed) != SHADER_OK ||
      !classCompatible(&fixed, a.msc_abi, a.bind_plan_hash, a.bind_slots, a.nbind_slots)) {
    digest(&a);
    printf("\t%s\t%u\tno fixed formats\n", a.msc_abi ? "DXIL" : "MSL", a.reflect.group[0]);
    shaderFree(&a);
    shaderFree(&fixed);
    return;
  }
  wideClassProof(a.msc_abi, fixed.msc_abi, &facts);
  shaderFree(&a);
  a = fixed;
#endif
  digest(&a);
  group = a.reflect.group[0];
  printf("\t%s\t%u\t", a.msc_abi ? "DXIL" : "MSL", group);
#ifdef BASELINE
  puts("baseline");
#else
  wide = 1;
  o.target_uint_mask |= a.msc_abi ? SHADER_FORM_WIDE : SHADER_FORM_WIDE_TEXT;
#ifdef FIXED
  const VariantProof *vp = &facts;
#else
  const VariantProof *vp = NULL;
#endif
  if (shaderCompileBound(code, len, &o, vp, &b) != SHADER_OK) {
    XnWideReason r = xnWideFailure(b.why);
    if (r == XN_WIDE_COMPILE) { fprintf(stderr, "%s: wide: %s\n", base, b.why); failed = 1; }
    puts(xnWideName(r));
  } else {
    if (!a.msc_abi) checked = checkText((const char *)a.ir_bytes, (const char *)b.ir_bytes);
    if (!checked || !group || group % 32 || group >= XN_WIDE_THREADS || a.reflect.lds_bytes ||
        a.reflect.simd_width != 32 || a.reflect.wave64_cross_half >> 8 > 1 ||
        memcmp(&a.reflect, &b.reflect, sizeof a.reflect) || a.bind_plan_hash != b.bind_plan_hash ||
        a.nbind_slots != b.nbind_slots || a.msc_abi_bytes != b.msc_abi_bytes ||
        (a.msc_abi_bytes && memcmp(a.msc_abi, b.msc_abi, a.msc_abi_bytes)) ||
        (a.nbind_slots && memcmp(a.bind_slots, b.bind_slots, a.nbind_slots * sizeof(BindSlotDesc)))) {
      failed = 1;
      fprintf(stderr, "%s: comparison failed (code %d)\n", base, checked);
      puts("comparison failed");
    } else puts("taken");
  }
#endif
  shaderFree(&a);
  shaderFree(&b);
}

int main(int argc, char **argv) {
#ifndef BASELINE
  if (argc == 2 && !strcmp(argv[1], "--self-test")) { selfTest(); return 0; }
#endif
  if (argc < 2 || !mscAvailable()) return 2;
  for (int i = 1; i < argc; i++) {
    FILE *f = fopen(argv[i], "rb");
    if (!f || fseek(f, 0, SEEK_END)) return 2;
    long n = ftell(f);
    rewind(f);
    if (n <= 0) return 2;
    uint8_t *data = malloc(n);
    if (!data || fread(data, 1, n, f) != (size_t)n || fclose(f)) return 2;
    measure(argv[i], data, (size_t)n);
    free(data);
  }
#ifndef BASELINE
  free(normal);
#endif
  return failed;
}
