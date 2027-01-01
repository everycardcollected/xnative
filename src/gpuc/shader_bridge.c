// shader_bridge.c: Implements include/shader.h over pure-C gpuc (src/gpuc).
// Compiles console RDNA2 containers directly to Metal 4 .metallib bytes consuming GpuEnv (buffer 0).
#include "compile/join.h"
#include "compile/join_many.h"
#include "xn_wide_groups.h"
#include "shader.h"
#include "gpu.h"
#include "decode.h"
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(sizeof(gpuEnv) == sizeof(GpuEnv), "gpuEnv size mismatch with GpuEnv");
_Static_assert(offsetof(gpuEnv, user) == offsetof(GpuEnv, user), "user offset");
_Static_assert(offsetof(gpuEnv, window) == offsetof(GpuEnv, window), "window offset");
_Static_assert(offsetof(gpuEnv, views) == offsetof(GpuEnv, views), "views offset");
_Static_assert(offsetof(gpuEnv, samplers) == offsetof(GpuEnv, samplers), "samplers offset");
_Static_assert(offsetof(gpuEnv, nviews) == offsetof(GpuEnv, nviews), "nviews offset");
_Static_assert(offsetof(gpuEnv, nsamplers) == offsetof(GpuEnv, nsamplers), "nsamplers offset");
_Static_assert(offsetof(gpuEnv, fault) == offsetof(GpuEnv, fault), "fault offset");
_Static_assert(offsetof(gpuEnv, addr_hi) == offsetof(GpuEnv, addr_hi), "addr_hi offset");
_Static_assert(offsetof(gpuEnv, reserved) == offsetof(GpuEnv, reserved), "reserved offset");
_Static_assert(offsetof(gpuEnv, dispatch) == offsetof(GpuEnv, dispatch), "dispatch offset");
_Static_assert(offsetof(gpuEnv, tag) == offsetof(GpuEnv, tag), "tag offset");
_Static_assert(offsetof(gpuEnv, group_base) == offsetof(GpuEnv, group_base), "group_base offset");
_Static_assert(sizeof(gpuViewRow) == sizeof(GpuViewRow), "gpuViewRow size");
_Static_assert(sizeof(gpuSamplerRow) == sizeof(GpuSamplerRow), "gpuSamplerRow size");
_Static_assert(sizeof(gpuFaultOne) == sizeof(GpuFaultOne), "gpuFaultOne size");
_Static_assert(sizeof(gpuFault) == sizeof(GpuFault), "gpuFault size");

int shaderVerifyAbiLayout(void) {
  return (sizeof(gpuEnv) == 96 &&
          sizeof(GpuEnv) == 96 &&
          sizeof(gpuViewRow) == 32 &&
          sizeof(gpuSamplerRow) == 32 &&
          sizeof(gpuFaultOne) == 48 &&
          sizeof(gpuFault) == 96 &&
          sizeof(GpuConvertJob) == 64) ? 0 : 1;
}

void shaderBuildGpuOptions(const ShaderCompileOpts *opts, gpuOptions *gopt) {
  uint32_t eflags = shaderResolveFlags(opts ? opts->flags : 0u);
  *gopt = (gpuOptions){
    .simd = opts ? opts->simd_width : 0u,
    .fault_trap = opts && (opts->flags & SHADER_OPT_FAULT_TRAP) ? 1u : 0u,
    .compat_fp16_rtz = opts && (opts->flags & SHADER_OPT_COMPAT_FP16_RTZ) ? 1u : 0u,
    .fast_math = opts && (opts->flags & SHADER_OPT_FAST_MATH) ? 1u : 0u,
    .dual_source_blend = opts && (opts->flags & SHADER_OPT_DUAL_SOURCE_BLEND) ? 1u : 0u,
    .compact_attrs = opts && (opts->flags & SHADER_OPT_COMPACT_ATTRS) ? 1u : 0u,
    .uint_targets = opts ? opts->target_uint_mask & ~(uint32_t)SHADER_PIXEL_FORMS : 0u,
    .sint_targets = opts ? opts->target_sint_mask : 0u,
    .extra_attr_mask = opts ? opts->extra_attr_mask : 0u,
    .extra_attr_l_mask = opts ? opts->extra_attr_l_mask : 0u,
    .extra_attr_h_mask = opts ? opts->extra_attr_h_mask : 0u,
    .attr_width_a = opts ? opts->attr_width_a : 0ull,
    .has_vfetch_map = opts ? opts->has_vfetch_map : 0u,
    .env_resolved = 1u,
    .tg64_mode = (eflags & SHADER_OPT_TG64_ON) ? 2u : (eflags & SHADER_OPT_TG64_OFF) ? 1u : 0u,
    .force_dual = (eflags & SHADER_OPT_FORCE_DUAL) ? 1u : 0u,
    .gpu_tripwires = (eflags & SHADER_OPT_GPU_TRIPWIRES) ? 1u : 0u,
    .disable_hw_rt = (eflags & SHADER_OPT_NO_HW_RT) && !(opts && (opts->flags & SHADER_OPT_RT_NATIVE)) ? 1u : 0u,
    .rawpages = (eflags & SHADER_OPT_RAWPAGES) ? ((eflags & SHADER_OPT_RAWPAGES_W) ? 2u : 1u) : 0u,
    .readthrough = (eflags & SHADER_OPT_READTHROUGH) ? ((eflags & SHADER_OPT_READTHROUGH_COUNT) ? 2u : 1u) : 0u,
    .rx_mode = ((eflags & SHADER_OPT_READTHROUGH) && opts && (opts->flags & SHADER_OPT_READTHROUGH_INLINE) ? RX_M_INLINE : 0u) |
               ((eflags & SHADER_OPT_READTHROUGH) && (eflags & SHADER_OPT_READTHROUGH_DESC) ? RX_M_DESC : 0u) |
               ((eflags & SHADER_OPT_READTHROUGH) && (eflags & SHADER_OPT_READTHROUGH_POISON) ? RX_M_POISON : 0u),
    .native_bind = (opts && (opts->flags & SHADER_OPT_NATIVE_BIND)) ? 1u : 0u,
    .variant_proof = NULL,
    .has_ps_rt_mask = (opts && (opts->flags & SHADER_OPT_PS_RT_MASK)) ? 1u : 0u,
    .ps_rt_chan_mask = (opts && (opts->flags & SHADER_OPT_PS_RT_MASK)) ? opts->ps_rt_chan_mask : 0u,
    .no_msc = (opts && (opts->flags & SHADER_OPT_NO_MSC)) ? 1u : 0u,
    .rt_native = (opts && (opts->flags & SHADER_OPT_RT_NATIVE)) ? ((opts->flags & SHADER_OPT_RT_BRANCH) ? 2u : 1u) : 0u,
  };
  if (opts && opts->has_vfetch_map) {
    memcpy(gopt->vfetch_slot, opts->vfetch_slot, sizeof gopt->vfetch_slot);
    memcpy(gopt->vfetch_instanced, opts->vfetch_instanced, sizeof gopt->vfetch_instanced);
    memcpy(gopt->vfetch_step, opts->vfetch_step, sizeof gopt->vfetch_step);
  }
}

int shaderReadsFormats(const uint8_t *guest_bytes, size_t guest_len) {
  gpuProgram p = {0};
  char why[160];
  if (!guest_bytes || !guest_len || gpuOpen(guest_bytes, guest_len, &p, why) != GPU_OK) return 0;
  int found = 0;
  for (uint32_t at = 0; p.stage == GPU_COMPUTE && !found && at < p.words;) {
    Inst in;
    const int ok = instDecode(p.code + at, p.words - at, &in);
    found = ok && (!strncmp(in.row->name, "buffer_load_format_", 19) || !strncmp(in.row->name, "buffer_store_format_", 20));
    at += ok && in.words ? in.words : 1u;
  }
  gpuClose(&p);
  return found;
}

// Does a mesh program read the other corners of a triangle (ds_swizzle)? Only then may XNATIVE_CORNERS change it.
int shaderReadsCorners(const uint8_t *guest_bytes, size_t guest_len) {
  gpuProgram p = {0};
  char why[160];
  if (!guest_bytes || !guest_len || gpuOpen(guest_bytes, guest_len, &p, why) != GPU_OK) return 0;
  int found = 0;
  for (uint32_t at = 0; !found && at < p.words;) {
    Inst in;
    const int ok = instDecode(p.code + at, p.words - at, &in);
    found = ok && !strcmp(in.row->name, "ds_swizzle_b32");
    at += ok && in.words ? in.words : 1u;
  }
  gpuClose(&p);
  return found;
}

ShaderErr shaderCompileBound(const uint8_t *guest_bytes, size_t guest_len,
                             const ShaderCompileOpts *opts, const void *variant_proof,
                             ShaderOutput *out) {
  if (!out) return SHADER_BAD_INPUT;
  memset(out, 0, sizeof *out);
  // A depth-only draw still needs a fragment invocation to suppress
  // depth/stencil updates at holes in the guest coverage mask.
  int depth_only = opts && (opts->flags & SHADER_OPT_STIPPLE) && !guest_bytes && !guest_len;
  if (!depth_only && (!guest_bytes || !guest_len)) {
    snprintf(out->why, sizeof out->why, "empty guest shader input");
    return SHADER_BAD_INPUT;
  }

  gpuProgram prog = {0};
  char why[160] = {0};
  static const uint32_t endpgm = 0xbf810000u;
  gpuErr oe = GPU_OK;
  if (depth_only) prog = (gpuProgram){.stage = GPU_PIXEL, .code = &endpgm, .words = 1,
                         .flags = GPU_F_WAVE32 | GPU_F_DX10_CLAMP, .float_mode = 0xc0u};
  else oe = gpuOpen(guest_bytes, guest_len, &prog, why);
  if (opts && (opts->flags & SHADER_OPT_STIPPLE) && prog.stage == GPU_PIXEL)
    prog.flags = (opts->flags & SHADER_OPT_STIPPLE_EARLY ? prog.flags : prog.flags & ~GPU_F_EARLY_Z) | GPU_F_STIPPLE;
  if (oe != GPU_OK) {
    snprintf(out->why, sizeof out->why, "%s", why);
    return oe == GPU_BAD ? SHADER_BAD_INPUT : SHADER_REFUSED;
  }
  if (opts && (opts->target_uint_mask & (SHADER_FORM_WIDE | SHADER_FORM_WIDE_TEXT)) && prog.stage != GPU_COMPUTE) {
    snprintf(out->why, sizeof out->why, "%s", xnWideName(XN_WIDE_STAGE));
    gpuClose(&prog);
    return SHADER_REFUSED;
  }
  if (opts && (opts->flags & SHADER_OPT_SHORT_PIXEL) && prog.stage == GPU_PIXEL) prog.flags |= GPU_F_SHORT_PIXEL;
  if (opts && (opts->flags & SHADER_OPT_CONST_READS) && prog.stage == GPU_PIXEL) prog.flags |= GPU_F_CONST_READS;
  if (opts && prog.stage == GPU_PIXEL) {
    prog.forms = opts->target_uint_mask & (SHADER_PIXEL_FORMS & ~(uint32_t)SHADER_OPT_CLASS_BITS);
    if (opts->target_uint_mask & SHADER_OPT_CLASS_BITS) prog.flags |= GPU_F_CLASS_BITS;
  }
  if (opts && (opts->flags & SHADER_OPT_HELPERS) && prog.stage == GPU_PIXEL) prog.flags |= GPU_F_HELPERS;
  if (opts && (opts->flags & SHADER_OPT_LEAN_GEOMETRY) && (prog.stage == GPU_VERTEX || prog.stage == GPU_MESH)) prog.flags |= GPU_F_LEAN_GEOMETRY;
  if (opts && (opts->flags & SHADER_OPT_SOFT_F64) && !(opts->flags & SHADER_OPT_NO_MSC) && prog.stage == GPU_COMPUTE) prog.flags |= GPU_F_SOFT_F64;
  if (opts && (opts->flags & SHADER_OPT_TEX_FENCE) && prog.stage == GPU_COMPUTE) prog.flags |= GPU_F_TEX_FENCE;
  if (opts && prog.stage == GPU_MESH && (opts->flags & SHADER_OPT_ALONE) == SHADER_OPT_ALONE) prog.flags = (prog.flags & ~(uint32_t)GPU_F_LEAN_GEOMETRY) | GPU_F_ALONE;
  else if (opts && prog.stage == GPU_MESH && (opts->flags & SHADER_OPT_MESH_FORMAT) && (opts->flags & SHADER_OPT_QUAD_MESH)) prog.flags |= GPU_F_ONE_LANE;   // both together: xn_one_lane.h
  else if (opts && (opts->flags & SHADER_OPT_MESH_FORMAT) && prog.stage == GPU_MESH) prog.flags |= GPU_F_MESH_FORMAT;
  else if (opts && (opts->flags & SHADER_OPT_QUAD_MESH) && prog.stage == GPU_MESH) prog.flags |= GPU_F_QUAD_MESH;
  if (opts && (opts->flags & SHADER_OPT_ROUNDS) && !(opts->flags & SHADER_OPT_NO_MSC) && prog.stage == GPU_COMPUTE) prog.flags |= GPU_F_ROUNDS;
  if (opts && (opts->flags & SHADER_OPT_ONE_LANE) && prog.stage == GPU_COMPUTE) prog.flags |= GPU_F_ONE_LANE | (opts->flags & SHADER_OPT_PLAIN_MUL ? GPU_F_PLAIN_MUL : 0u);   // xn_one_lane.h
  if (opts && (opts->flags & SHADER_OPT_FORMAT_TABLE) && prog.stage == GPU_COMPUTE) prog.flags |= GPU_F_FORMAT_TABLE;
  if (opts && (opts->flags & SHADER_OPT_PROVEN) && prog.stage == GPU_COMPUTE) prog.flags |= GPU_F_PROVEN;
  if (opts && (prog.stage == GPU_COMPUTE || prog.stage == GPU_MESH)) prog.forms = opts->target_uint_mask;   // two lists of bits: SHADER_FORM_ for compute, SHADER_MESH_FORM_ for mesh
  if (opts && variant_proof && prog.stage == GPU_VERTEX && (opts->target_uint_mask & SHADER_VERTEX_FORM_ONCE)) prog.forms = SHADER_FORM_ONCE;
  if (prog.stage == GPU_COMPUTE && (prog.forms & SHADER_FORM_JOIN)) {   // its row in xn_heavy.h asks for it; the code lies in gpuOpen's own copy
    JoinPlan plan; char no[160];
    if (joinCopies((uint32_t *)(uintptr_t)prog.code, prog.words, prog.sgprs, &plan, no)) prog.sgprs = plan.regs + 6u;
    else prog.forms &= ~(uint32_t)SHADER_FORM_JOIN;
  }
  if (opts && (opts->flags & SHADER_OPT_JOIN_MANY) && prog.stage == GPU_PIXEL && !depth_only) {   // only the programs of kJoinMany; any other, and one where something is not as the row says, stays as it is
    const JmRow *const row = joinManyRow(guest_bytes, guest_len); char no[160];
    if (row && joinMany((uint32_t *)(uintptr_t)prog.code, &prog.words, row, no)) prog.sgprs = prog.sgprs > row->masks + 6u ? prog.sgprs : row->masks + 6u;
  }
  if (opts && (opts->flags & SHADER_OPT_PROVEN_PIXEL) && prog.stage == GPU_PIXEL) prog.flags |= GPU_F_PROVEN | (opts->flags & SHADER_OPT_HALF_PAIRS ? GPU_F_HALF_PAIRS : 0u);
  if (opts && (opts->flags & SHADER_OPT_GROUP_LIST) && prog.stage == GPU_COMPUTE) prog.flags |= GPU_F_GROUP_LIST;
  if (opts && (opts->flags & SHADER_OPT_RECT) && prog.stage == GPU_VERTEX)
    prog.flags |= GPU_F_RECT;
  if (opts && (opts->flags & SHADER_OPT_CONSERVATIVE) && (prog.stage == GPU_VERTEX || prog.stage == GPU_MESH))
    prog.flags |= GPU_F_CONSERVATIVE;
  if (opts && (opts->flags & SHADER_OPT_GRID_LAYERS) && (opts->flags & SHADER_OPT_CONSERVATIVE) && prog.stage == GPU_VERTEX) prog.flags |= GPU_F_GRID_LAYERS;

  gpuOptions gopt;
  shaderBuildGpuOptions(opts, &gopt);
  if (variant_proof) {
    gopt.native_bind = 1u;
    gopt.variant_proof = variant_proof;
  }
  gpuResult gr = {0};
  gpuErr ce = gpuCompile(&prog, &gopt, &gr);
  if (ce != GPU_OK) {
    snprintf(out->why, sizeof out->why, "%s", gr.why);
    gpuFree(&gr);
    gpuClose(&prog);
    return ce == GPU_BAD ? SHADER_BAD_INPUT : SHADER_REFUSED;
  }

  out->ir_bytes = gr.lib;
  out->ir_len = gr.bytes;
  out->bind_slots = gr.bind_slots;
  out->nbind_slots = gr.nbind_slots;
  out->bind_plan_hash = gr.bind_plan_hash;
  out->msc_abi = gr.msc_abi;
  out->msc_abi_bytes = gr.msc_abi_bytes;
  snprintf(out->entry, sizeof out->entry, "%s", (gr.msc_abi && prog.stage == GPU_COMPUTE) ? "main" : "main0");

  switch (prog.stage) {
  case GPU_COMPUTE: out->reflect.stage = SHADER_STAGE_COMPUTE; break;
  case GPU_VERTEX: out->reflect.stage = SHADER_STAGE_VERTEX; break;
  case GPU_PIXEL: out->reflect.stage = SHADER_STAGE_PIXEL; break;
  case GPU_MESH: out->reflect.stage = SHADER_STAGE_MESH; break;
  case GPU_AMPLIFICATION: out->reflect.stage = SHADER_STAGE_AMPLIFICATION; break;
  default: out->reflect.stage = SHADER_STAGE_UNKNOWN; break;
  }
  out->reflect.simd_width = gr.reflect.simd ? gr.reflect.simd : 32u;
  out->reflect.group[0] = gr.reflect.group[0] ? gr.reflect.group[0] : (prog.group[0] ? prog.group[0] : 1u);
  out->reflect.group[1] = gr.reflect.group[1] ? gr.reflect.group[1] : (prog.group[1] ? prog.group[1] : 1u);
  out->reflect.group[2] = gr.reflect.group[2] ? gr.reflect.group[2] : (prog.group[2] ? prog.group[2] : 1u);
  out->reflect.guest_group[0] = prog.group[0] ? prog.group[0] : 1u;
  out->reflect.guest_group[1] = prog.group[1] ? prog.group[1] : 1u;
  out->reflect.guest_group[2] = prog.group[2] ? prog.group[2] : 1u;
  out->reflect.user_words = prog.user_words;
  out->reflect.lds_bytes = prog.lds_bytes;
  out->reflect.scratch_bytes_per_lane = prog.scratch_bytes_per_lane;
  out->reflect.targets_written = gr.reflect.targets_written;
  out->reflect.attr_read_a = gr.reflect.attr_read_a;
  out->reflect.attr_read_l = gr.reflect.attr_read_l;
  out->reflect.attr_read_h = gr.reflect.attr_read_h;
  out->reflect.attr_width_a = gr.reflect.attr_width_a;
  out->reflect.mesh_vertices = gr.reflect.mesh_vertices;
  out->reflect.mesh_primitives = gr.reflect.mesh_primitives;
  out->reflect.wave64_cross_half = (!(prog.flags & GPU_F_WAVE32) ? 1u : 0u) |
                                   ((gr.reflect.wave_split > 1u ? gr.reflect.wave_split : 0u) << 8);
  out->reflect.stores_memory = gr.reflect.stores_memory;
  out->reflect.stores_image = gr.reflect.stores_image;
  out->reflect.cs_no_1d = gr.reflect.cs_no_1d;
  out->reflect.atomic64 = gr.reflect.atomic64;
  out->reflect.img_wr_static = gr.reflect.img_wr_static;
  out->reflect.rb_slot_mark = gr.reflect.rb_slot_mark;
  out->reflect.writes_depth = gr.reflect.writes_depth;
  out->reflect.kills = gr.reflect.kills;
  memcpy(out->reflect.bind_plan_digest, gr.reflect.bind_plan_digest, sizeof out->reflect.bind_plan_digest);
  out->reflect.bind_plan_flags = gr.reflect.bind_plan_flags;
  out->reflect.bind_nslots = gr.reflect.bind_nslots;
  out->reflect.bind_n_static_cb = gr.reflect.bind_n_static_cb;
  out->reflect.bind_n_static_view = gr.reflect.bind_n_static_view;
  out->reflect.bind_n_static_samp = gr.reflect.bind_n_static_samp;
  out->reflect.bind_n_static_buf = gr.reflect.bind_n_static_buf;
  out->reflect.bind_n_dynamic = gr.reflect.bind_n_dynamic;
  out->reflect.bind_n_escaped = gr.reflect.bind_n_escaped;

  gpuClose(&prog);
  return SHADER_OK;
}

ShaderErr shaderCompile(const uint8_t *guest_bytes, size_t guest_len,
                        const ShaderCompileOpts *opts, ShaderOutput *out) {
  return shaderCompileBound(guest_bytes, guest_len, opts, NULL, out);
}

void shaderFree(ShaderOutput *out) {
  if (!out) return;
  free(out->ir_bytes);
  free(out->bind_slots);
  free(out->msc_abi);
  memset(out, 0, sizeof *out);
}
