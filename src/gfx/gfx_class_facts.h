// gfx_class_facts.h: which facts of the list a shader's version with fixed formats (.st.classes) is made from, and whether what came out is the general form with only that fixed.
// No device: tests/unit/test_class_facts.c. Used by gfx_pso.c.
#ifndef GFX_CLASS_FACTS_H
#define GFX_CLASS_FACTS_H
#include "../gpuc/backend/dxil_abi.h"
#include "exec.h"
#include "shader.h"
#include "xn_lean_geometry.h"
#include "../gpuc/v2/access2.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Consume only MSC-stage records (pipe=0) from the native binder's
// dispatch intersection. Treat observations as hints. Correctness still
// depends on checking the actual views at every bind.
// A shader without plan slots has no plan hash: its line carries the hash of its code instead (classKey), with 0 slots.
static uint64_t classKey(uint64_t plan, uint32_t count, uint64_t guest) { return count ? plan : guest; }
static int classProofFor(FILE *f, uint64_t hash, uint32_t count, const DxilAbi *abi, int car, VariantProof *out) {
  if (!f || (!count && !hash) || count > VARIANT_MAX_SLOTS || !abi || abi->n_res_heap > DXIL_MAX_RES_HEAP ||
      (abi->flags & ~DXIL_ABI_CLASS_BASE_FLAGS)) return 0;
  char line[4096];
  while (fgets(line, sizeof line, f)) {
    if (line[0] != '0' || line[1] != '\t' || strtoull(line + 2, NULL, 16) != hash) continue;
    char *p = line;
    uint64_t col[28];
    int valid = 1;
    int has_tb_col = 0;
    for (int i = 0; i < 28; i++) {
      char *end = NULL;
      errno = 0;
      col[i] = strtoull(p, &end, (i == 1 || i >= 4) ? 16 : 10);
      if (errno || end == p) { valid = 0; break; }
      if (i == 27) {
        if (*end == '\t') { has_tb_col = 1; p = end + 1; }
        else if (*end == '\n' || *end == '\0') { p = end; }
        else { valid = 0; break; }
      } else {
        if (*end != '\t') { valid = 0; break; }
        p = end + 1;
      }
    }
    if (!valid || col[1] != hash || col[2] != count || !col[3]) continue;
    VariantProof vp = {.specialize = VARIANT_MSC_SLOT_CLASSES};
    for (uint32_t i = 0; car != XN_CAR_BURNT && i < abi->n_res_heap; i++) {
      const DxilResEntry *r = &abi->res_heap[i];
      if (r->kind != DX_BIND_SRV && r->kind != DX_BIND_UAV) continue;
      uint32_t s = r->bp_slot;
      if (s >= count || r->comp_ty != 3u || !vproofBit(&col[8], s)) continue;
      int fl = vproofBit(&col[12], s), ui = vproofBit(&col[16], s), si = vproofBit(&col[20], s);
      if (fl + ui + si != 1) continue;
      vproofSetBit(fl ? vp.float_view_mask : ui ? vp.uint_view_mask : vp.sint_view_mask, s);
      vp.enabled = 1u;
    }
    if (has_tb_col) {
      if (*p == '-') {
        p++;
      } else {
        while (*p && *p != '\t' && *p != '\n') {
          char *e1 = NULL, *e2 = NULL, *e3 = NULL, *e4 = NULL;
          unsigned long bp = strtoul(p, &e1, 16);
          if (!e1 || *e1 != ':') break;
          unsigned long uw = strtoul(e1 + 1, &e2, 10);
          if (!e2 || *e2 != ':') break;
          unsigned long fb = strtoul(e2 + 1, &e3, 10);
          if (!e3 || *e3 != '=') break;
          unsigned long md = strtoul(e3 + 1, &e4, 10);
          if (!e4 || (*e4 != ',' && *e4 != '\t' && *e4 != '\n' && *e4 != '\0')) break;
          if (bp == V2_RAW_VIEW && md <= 2ul) {   // a texture without a plan slot: its kind of number
            for (uint32_t i = 0; car != XN_CAR_BURNT && i < abi->n_res_heap; i++) {
              const DxilResEntry *r = &abi->res_heap[i];
              if ((r->kind == DX_BIND_SRV || r->kind == DX_BIND_UAV) && r->bp_slot == 0xfffeu && r->comp_ty == 3u &&
                  r->user_word == (uint16_t)uw && r->first_byte == (uint32_t)fb) {
                vproofMergeTb(&vp, V2_RAW_VIEW, (uint16_t)uw, (uint32_t)fb, (uint8_t)(md + 1u));
                vp.enabled = 1u;
                break;
              }
            }
          } else if (md < 40ul) {   // 32 and more: a buffer of 16-bit parts (DX_TB_D16)
            for (uint32_t i = 0; i < abi->n_res_heap; i++) {
              const DxilResEntry *r = &abi->res_heap[i];
              if ((r->kind != DX_BIND_TYPED_SRV && r->kind != DX_BIND_TYPED_UAV) || !dxTypedFixed(r->dim, (uint8_t)(md + 1u))) continue;
              if (car == XN_CAR_BURNT && (r->kind != DX_BIND_TYPED_SRV || r->atomic_u32)) continue;
              if (r->bp_slot == (uint16_t)bp &&
                  (bp != 0xfffeul || (r->user_word == (uint16_t)uw && r->first_byte == (uint32_t)fb))) {
                vproofMergeTb(&vp, (uint16_t)bp, (uint16_t)uw, (uint32_t)fb, (uint8_t)(md + 1u));
                vp.enabled = 1u;
                break;
              }
            }
          }
          p = (*e4 == ',') ? (e4 + 1) : e4;
        }
      }
      // Optional column 29: min_bufs (bp:uw:fb=bytes,...)
      if (*p == '\t') {
        p++;
        if (*p == '-') {
          p++;
        } else {
          while (*p && *p != '\t' && *p != '\n') {
            char *e1 = NULL, *e2 = NULL, *e3 = NULL, *e4 = NULL;
            unsigned long bp = strtoul(p, &e1, 16);
            if (!e1 || *e1 != ':') break;
            unsigned long uw = strtoul(e1 + 1, &e2, 10);
            if (!e2 || *e2 != ':') break;
            unsigned long fb = strtoul(e2 + 1, &e3, 10);
            if (!e3 || *e3 != '=') break;
            unsigned long mb = strtoul(e3 + 1, &e4, 10);
            if (!e4 || (*e4 != ',' && *e4 != '\t' && *e4 != '\n' && *e4 != '\0')) break;
            if (!car && mb > 0ul && mb <= 0x7fffff00ul) {
              for (uint32_t i = 0; i < abi->n_res_heap; i++) {
                const DxilResEntry *r = &abi->res_heap[i];
                if (r->kind != DX_BIND_CB && r->kind != DX_BIND_CB_RAW &&
                    r->kind != DX_BIND_RAW_SRV && r->kind != DX_BIND_RAW_UAV) continue;
                if (r->bp_slot == (uint16_t)bp &&
                    (bp != 0xfffeul || (r->user_word == (uint16_t)uw && r->first_byte == (uint32_t)fb))) {
                  vproofMergeMinBuf(&vp, (uint16_t)bp, (uint16_t)uw, (uint32_t)fb, (uint32_t)mb);
                  vp.enabled = 1u;
                  break;
                }
              }
            }
            p = (*e4 == ',') ? (e4 + 1) : e4;
          }
        }
      }
      // Optional columns 30..37: unorm[0..3], snorm[0..3] hex64
      if (*p == '\t') {
        p++;
        uint64_t nm[8] = {0};
        int nok = 1;
        for (int k = 0; k < 8; k++) {
          char *end = NULL;
          errno = 0;
          nm[k] = strtoull(p, &end, 16);
          if (errno || end == p) { nok = 0; break; }
          if (k < 7) {
            if (*end != '\t') { nok = 0; break; }
            p = end + 1;
          } else {
            if (*end != '\t' && *end != '\n' && *end != '\0') { nok = 0; break; }
            p = end;
          }
        }
        if (nok && car != XN_CAR_BURNT) {
          for (uint32_t i = 0; i < abi->n_res_heap; i++) {
            const DxilResEntry *r = &abi->res_heap[i];
            if (r->kind != DX_BIND_SRV) continue;
            uint32_t s = r->bp_slot;
            if (s >= count || !vproofBit(&col[8], s)) continue;
            int un = vproofBit(&nm[0], s), sn = vproofBit(&nm[4], s);
            if (un + sn != 1) continue;
            vproofSetBit(un ? vp.unorm_view_mask : vp.snorm_view_mask, s);
            vp.enabled = 1u;
          }
        }
      }
    }
    // A row with no usable format can be followed by a learned row for the same plan.
    if (car && !vp.enabled) continue;
    *out = vp;
    return vp.enabled;
  }
  return 0;
}
static int classProof(FILE *f, uint64_t hash, uint32_t count, const DxilAbi *abi, VariantProof *out) {
  return classProofFor(f, hash, count, abi, 0, out);
}

// XNATIVE_FIXED_GUESS=1: what no line of the list knows is taken from the shader's own code (V2_GUESS_*), so that a shader nobody recorded gets a version with fixed
// formats too. The bind checks a guess as it checks a fact. 2: kinds only, 3: sizes only. Off by default: it doubles what is built.
static uint32_t classGuess(void) {
  const char *g = getenv("XNATIVE_FIXED_GUESS");
  return !g || !*g || *g == '0' ? 0u : *g == '2' ? V2_GUESS_KINDS : *g == '3' ? V2_GUESS_SIZES : V2_GUESS_KINDS | V2_GUESS_SIZES;
}
static int classFacts(FILE *f, uint64_t key, uint32_t count, const DxilAbi *abi, VariantProof *out) {
  const int known = classProof(f, key, count, abi, out);
  const uint32_t guess = classGuess();
  if (guess && count <= VARIANT_MAX_SLOTS) {
    if (!known) *out = (VariantProof){0};
    out->enabled = 1u;
    out->specialize = VARIANT_MSC_SLOT_CLASSES;
    out->guess = guess;
    return 1;
  }
  return known;
}

// The general stage tells us where each descriptor lives. The same buffer can have a plan slot
// in one program and a direct address in another. Keep any facts already supplied for this plan.
static int classCarFacts(const ShaderOutput *so, uint64_t guest, VariantProof *vp) {
  const DxilAbi *a = so->msc_abi;
  const ExecBindSlot *slots = so->bind_slots;
  if (so->reflect.stage != SHADER_STAGE_VERTEX || !xnCarFormats(guest) ||
      !a || so->msc_abi_bytes != sizeof *a || a->n_res_heap > DXIL_MAX_RES_HEAP ||
      (a->flags & ~DXIL_ABI_CLASS_BASE_FLAGS) || so->nbind_slots > VARIANT_MAX_SLOTS ||
      (so->nbind_slots && !slots)) return 0;
  vp->enabled = 1;
  vp->specialize = VARIANT_MSC_SLOT_CLASSES;
  for (unsigned i = 0; i < a->n_res_heap; i++) {
    const DxilResEntry *r = &a->res_heap[i];
    const uint16_t s = r->bp_slot;
    if (s != 0xfffeu && s >= so->nbind_slots) continue;
    if (r->kind == DX_BIND_TYPED_SRV && !r->dim && !r->atomic_u32) {
      const uint16_t word = s == 0xfffeu ? r->user_word : slots[s].user_word;
      const uint32_t off = s == 0xfffeu ? r->first_byte : slots[s].first_byte;
      // Four floats at word 8, one unsigned short at word 9. The proof stores mode plus one.
      const int mode = word == 8 && (off == 1664 || off == 2432) ? 5 : word == 9 && off == 32 ? 1 : -1;
      if (mode >= 0 && vproofLookupTb(vp, s, word, off) < 0) vproofMergeTb(vp, s, word, off, (uint8_t)(mode + 1));
    }
    // The other switches in step 31 read class zero at user words 276, 278 or 281.
    // Use the row only to find the texture. The proof and the bind use its slot or address.
    if (r->kind == DX_BIND_SRV && r->comp_ty == 3 && (i == 20 || i == 22 || i == 25)) {
      if (s == 0xfffeu) {
        if (vproofLookupTb(vp, V2_RAW_VIEW, r->user_word, r->first_byte) < 0)
          vproofMergeTb(vp, V2_RAW_VIEW, r->user_word, r->first_byte, 1);
      } else if (!vproofBit(vp->uint_view_mask, s) && !vproofBit(vp->sint_view_mask, s)) vproofSetBit(vp->float_view_mask, s);
    }
  }
  return 1;
}

// Without a layered vertex shader every lamp goes to layer zero, so keep the general shader if the fixed formats change its bindings.
enum { CLASS_LAYERS_NONE, CLASS_LAYERS_GENERAL, CLASS_LAYERS_OWN, CLASS_LAYERS_NO_FIT };
static int classLayersPick(int has_general, const ShaderOutput *vertex, const ShaderOutput *own) {
  if (!has_general) return CLASS_LAYERS_NONE;   // not a grid pipeline, or its general form has no layers either
  if (!vertex) return CLASS_LAYERS_GENERAL;
  if (!own || !own->ir_bytes || !own->ir_len || !own->msc_abi || !vertex->msc_abi || own->msc_abi_bytes != vertex->msc_abi_bytes || memcmp(own->msc_abi, vertex->msc_abi, vertex->msc_abi_bytes) ||
      own->bind_plan_hash != vertex->bind_plan_hash || own->nbind_slots != vertex->nbind_slots ||
      (own->nbind_slots && (!own->bind_slots || !vertex->bind_slots || memcmp(own->bind_slots, vertex->bind_slots, own->nbind_slots * sizeof(ExecBindSlot))))) return CLASS_LAYERS_NO_FIT;
  return CLASS_LAYERS_OWN;
}

static int classCompatibleFor(const ShaderOutput *so, const DxilAbi *general, uint64_t hash,
                              const void *slots, uint32_t count, int car) {
  if (!so->ir_len || !so->ir_bytes || so->msc_abi_bytes != sizeof(DxilAbi) ||
      !so->msc_abi || !general || count > VARIANT_MAX_SLOTS || count != so->nbind_slots ||
      (count && (!slots || hash != so->bind_plan_hash || !so->bind_slots || memcmp(slots, so->bind_slots, count * sizeof(ExecBindSlot))))) return 0;
  const DxilAbi *spec = so->msc_abi;
  const int once = (spec->flags & DXIL_ABI_F_VERTEX_ONCE) != 0;
  if (once && (so->reflect.stage != SHADER_STAGE_VERTEX || !(general->flags & DXIL_ABI_F_GLOBAL_HEAP))) return 0;
  uint32_t spec_base = spec->flags & ~(DXIL_ABI_F_SLOT_CLASSES | DXIL_ABI_F_MIN_BUF_SIZE | DXIL_ABI_F_VERTEX_ONCE);
  int flags_ok = ((spec->flags & DXIL_ABI_F_SLOT_CLASSES) != 0u) &&
                 ((spec_base == general->flags) ||
                  ((spec->flags & DXIL_ABI_F_MIN_BUF_SIZE) && (spec_base | DXIL_ABI_F_BUF_SIZES) == general->flags));
  if (!flags_ok ||
      (general->flags & ~DXIL_ABI_CLASS_BASE_FLAGS) ||
      general->n_res_heap > DXIL_MAX_RES_HEAP || spec->n_res_heap > DXIL_MAX_RES_HEAP ||
      spec->n_samp_heap != general->n_samp_heap || spec->n_samp_heap > DXIL_MAX_SAMP_HEAP ||
      spec->gx != general->gx || spec->gy != general->gy || spec->gz != general->gz ||
      memcmp(spec->samp_heap, general->samp_heap, spec->n_samp_heap * sizeof(DxilSampEntry))) return 0;
  unsigned j = 0, gains = 0, mb_gains = 0, typed_reads = 0;
  for (unsigned i = 0; i < general->n_res_heap; ++i) {
    const DxilResEntry *a = &general->res_heap[i];
    if (a->kind == DX_BIND_USER_CB) continue;
    if (j < spec->n_res_heap && spec->res_heap[j].kind == DX_BIND_USER_CB) ++j;
    if (j >= spec->n_res_heap) return 0;
    DxilResEntry b = spec->res_heap[j++];
    if ((a->kind == DX_BIND_SRV || a->kind == DX_BIND_UAV) &&
        a->bp_slot < count && a->comp_ty == 3u && b.comp_ty < 3u) {
      b.comp_ty = 3u;
      ++gains;
    }
    if ((a->kind == DX_BIND_SRV || a->kind == DX_BIND_UAV) && a->bp_slot == 0xfffeu && a->comp_ty == 3u && b.comp_ty < 3u &&
        b.min_bytes == DX_VIEW_BY_FACT) {
      b.comp_ty = 3u;
      b.min_bytes = 0u;
      ++gains;
    }
    if (a->kind == DX_BIND_SRV && a->bp_slot < count && a->atomic_u32 == 0u &&
        (b.atomic_u32 == DX_SRV_NORM_UNORM || b.atomic_u32 == DX_SRV_NORM_SNORM)) {
      b.atomic_u32 = 0u;
      ++gains;
    }
    if ((a->kind == DX_BIND_TYPED_SRV || a->kind == DX_BIND_TYPED_UAV) &&
        a->atomic_u32 == 0u && dxTypedFixed(a->dim, b.atomic_u32)) {
      b.atomic_u32 = 0u;
      ++gains;
      typed_reads += a->kind == DX_BIND_TYPED_SRV;
    }
    if ((a->kind == DX_BIND_CB || a->kind == DX_BIND_CB_RAW ||
         a->kind == DX_BIND_RAW_SRV || a->kind == DX_BIND_RAW_UAV) &&
        a->min_bytes == 0u && b.min_bytes > 0u) {
      b.min_bytes = 0u;
      ++gains;
      ++mb_gains;
    }
    if (memcmp(a, &b, sizeof b)) return 0;
  }
  if (j < spec->n_res_heap && spec->res_heap[j].kind == DX_BIND_USER_CB) ++j;
  if ((spec->flags & DXIL_ABI_F_MIN_BUF_SIZE) && !mb_gains) return 0;
  return j == spec->n_res_heap && (car == XN_CAR_BURNT ? typed_reads > 0u : gains > 0u || once);
}

static int classCompatible(const ShaderOutput *so, const DxilAbi *general, uint64_t hash,
                           const void *slots, uint32_t count) {
  return classCompatibleFor(so, general, hash, slots, count, 0);
}

static int classCarKind(ShaderStage stage, uint64_t guest) {
  return stage == SHADER_STAGE_VERTEX || stage == SHADER_STAGE_MESH ? xnCarFormatKind(guest, stage == SHADER_STAGE_MESH) : 0;
}

static int classNewCarFacts(FILE *f, const ShaderOutput *so, uint64_t guest, int car, VariantProof *vp) {
  if (car != XN_CAR_DENT && car != XN_CAR_BURNT) return 0;
  const DxilAbi *abi = so->msc_abi;
  if (!f || !abi || so->msc_abi_bytes != sizeof *abi || abi->n_res_heap > DXIL_MAX_RES_HEAP ||
      (abi->flags & ~DXIL_ABI_CLASS_BASE_FLAGS) || so->nbind_slots > VARIANT_MAX_SLOTS ||
      (so->nbind_slots && !so->bind_slots)) return 0;
  *vp = (VariantProof){0};
  if (classProofFor(f, classKey(so->bind_plan_hash, so->nbind_slots, guest), so->nbind_slots, abi, car, vp)) return 1;
  if (car != XN_CAR_DENT || !(abi->flags & DXIL_ABI_F_GLOBAL_HEAP)) return 0;
  // The vertex shader can share a triangle descriptor after checking its layout in the shader.
  vp->enabled = 1u;
  vp->specialize = VARIANT_MSC_SLOT_CLASSES;
  return 1;
}

static int classStageCompatible(const ShaderOutput *spec, const ShaderOutput *base, int car) {
  const ShaderReflect *a = &base->reflect, *b = &spec->reflect;
  if (a->stage != b->stage ||
      !classCompatibleFor(spec, base->msc_abi, base->bind_plan_hash, base->bind_slots, base->nbind_slots, car)) return 0;
  return car != XN_CAR_BURNT ||
         (a->simd_width == b->simd_width && !memcmp(a->group, b->group, sizeof a->group) &&
          !memcmp(a->guest_group, b->guest_group, sizeof a->guest_group) &&
          a->mesh_vertices == b->mesh_vertices && a->mesh_primitives == b->mesh_primitives);
}
// Recover the facts actually used by a cached compute pipeline. The list
// that produced it may since have changed. classCompatible has already
// checked every entry and the wide result must reproduce the entire table.
static inline void wideClassProof(const DxilAbi *base, const DxilAbi *fixed, VariantProof *vp) {
  *vp = (VariantProof){.enabled = 1, .specialize = VARIANT_MSC_SLOT_CLASSES};
  for (unsigned i = 0, j = 0; i < base->n_res_heap; i++) {
    const DxilResEntry *a = &base->res_heap[i];
    if (a->kind == DX_BIND_USER_CB) continue;
    if (fixed->res_heap[j].kind == DX_BIND_USER_CB) j++;
    const DxilResEntry *b = &fixed->res_heap[j++];
    const uint16_t s = b->bp_slot;
    if (a->comp_ty != b->comp_ty) {
      if (s == 0xfffeu) vproofMergeTb(vp, V2_RAW_VIEW, b->user_word, b->first_byte, b->comp_ty + 1);
      else vproofSetBit(b->comp_ty == 0 ? vp->float_view_mask : b->comp_ty == 1 ? vp->uint_view_mask : vp->sint_view_mask, s);
    }
    if (a->atomic_u32 != b->atomic_u32) {
      if (b->kind == DX_BIND_SRV) vproofSetBit(b->atomic_u32 == DX_SRV_NORM_UNORM ? vp->unorm_view_mask : vp->snorm_view_mask, s);
      else vproofMergeTb(vp, s, b->user_word, b->first_byte, b->atomic_u32);
    }
    if (a->min_bytes != b->min_bytes && b->min_bytes != DX_VIEW_BY_FACT)
      vproofMergeMinBuf(vp, s, b->user_word, b->first_byte, b->min_bytes);
  }
}
#endif
