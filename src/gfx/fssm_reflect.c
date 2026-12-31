// FSSM shader container parser & GfxBindMap builder.
#include "fssm_reflect.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

static uint32_t rd_u32(const uint8_t *p) {
  uint32_t v;
  memcpy(&v, p, sizeof v);
  return v;
}

static uint64_t rd_u64(const uint8_t *p) {
  uint64_t v;
  memcpy(&v, p, sizeof v);
  return v;
}

static FssmErr fail(FssmErr err, char why[160], const char *msg, size_t at) {
  if (why) snprintf(why, 160, "0x%zx: %s", at, msg);
  return err;
}

static uint8_t *inflate_exact(const uint8_t *src, size_t src_len, size_t want_len) {
  if (src_len > (size_t)UINT_MAX || want_len > FSSM_MAX_UNCOMPRESSED || want_len < 0x150u) {
    return NULL;
  }
  uint8_t *out = (uint8_t *)malloc(want_len + 1u);
  if (!out) return NULL;

  z_stream z;
  memset(&z, 0, sizeof z);
  // zlib API requires non-const Bytef*, though inflate does not modify input bytes.
  z.next_in   = (Bytef *)(uintptr_t)src;
  z.avail_in  = (uInt)src_len;
  z.next_out  = out;
  z.avail_out = (uInt)(want_len + 1u);

  if (inflateInit(&z) != Z_OK) {
    free(out);
    return NULL;
  }
  int rc = inflate(&z, Z_FINISH);
  uLong total = z.total_out;
  inflateEnd(&z);
  if (rc != Z_STREAM_END || total != (uLong)want_len) {
    free(out);
    return NULL;
  }
  return out;
}

static FssmStage decode_stage_id(uint32_t id) {
  switch (id) {
    case 0x20306u: return FSSM_STAGE_COMPUTE;
    case 0x20004u: return FSSM_STAGE_VERTEX;
    case 0x20105u: return FSSM_STAGE_PIXEL;
    case 0x20607u: return FSSM_STAGE_MESH;
    default:       return FSSM_STAGE_UNKNOWN;
  }
}

FssmErr fssm_reflect_parse(const void *container, size_t bytes, FssmReflect *out, char why[160]) {
  if (why) why[0] = '\0';
  if (!container || !out) return fail(FSSM_ERR_BAD_ARG, why, "null argument", 0);
  memset(out, 0, sizeof *out);

  const uint8_t *b = (const uint8_t *)container;
  if (bytes < 32u || memcmp(b, "DXBC", 4) != 0) {
    return fail(FSSM_ERR_NOT_DXBC, why, "not a DXBC container", 0);
  }

  uint32_t parts = rd_u32(b + 28);
  if (parts == 0u || (size_t)parts > (bytes - 32u) / 4u) {
    return fail(FSSM_ERR_BAD_DXBC, why, "part table out of bounds", 28);
  }

  uint8_t *fssm = NULL;
  size_t fssm_len = 0;

  for (uint32_t k = 0; k < parts; k++) {
    uint32_t part_off = rd_u32(b + 32u + (size_t)k * 4u);
    if ((size_t)part_off > bytes || bytes - (size_t)part_off < 8u) {
      free(fssm);
      return fail(FSSM_ERR_BAD_DXBC, why, "part header out of bounds", 32u + (size_t)k * 4u);
    }
    uint32_t part_sz = rd_u32(b + part_off + 4u);
    if ((size_t)part_sz > bytes - ((size_t)part_off + 8u)) {
      free(fssm);
      return fail(FSSM_ERR_BAD_DXBC, why, "part payload out of bounds", part_off);
    }

    const uint8_t *tag = b + part_off;
    size_t body = (size_t)part_off + 8u;
    size_t end  = body + (size_t)part_sz;

    if (memcmp(tag, "RTS0", 4) == 0) {
      out->has_rts0 = 1u;
    }

    if (!fssm && part_sz >= 24u) {
      for (size_t x = body; x <= end - 24u; x++) {
        if (b[x] == 'X' && memcmp(b + x, "XBCH", 4) == 0 && rd_u32(b + x + 4u) == 3u) {
          uint32_t packed = rd_u32(b + x + 8u);
          uint32_t uncomp = rd_u32(b + x + 16u);
          if ((size_t)packed > end - (x + 24u) || uncomp < 0x150u || uncomp > FSSM_MAX_UNCOMPRESSED) {
            return fail(FSSM_ERR_BAD_DXBC, why, "XBCH block size out of bounds", x);
          }
          fssm = inflate_exact(b + x + 24u, (size_t)packed, (size_t)uncomp);
          if (!fssm) {
            return fail(FSSM_ERR_INFLATE, why, "XBCH zlib inflate failed", x + 24u);
          }
          fssm_len = (size_t)uncomp;
          break;
        }
      }
    }
  }

  if (!fssm) {
    return fail(FSSM_ERR_NO_XBCH, why, "no XBCH kind-3 FSSM block found", 0);
  }

  FssmErr rc = FSSM_OK;
  if (fssm_len < 0x150u || memcmp(fssm, "FSSM", 4) != 0) {
    rc = fail(FSSM_ERR_NOT_FSSM, why, "inflated block is not FSSM", 0);
    goto done;
  }

  const uint8_t *payload = fssm + 0x10u;
  size_t plen = fssm_len - 0x10u;
  uint64_t declared_plen = rd_u64(fssm + 8u);
  if (declared_plen > (uint64_t)plen) {
    rc = fail(FSSM_ERR_NOT_FSSM, why, "FSSM declared payload exceeds inflated size", 8);
    goto done;
  }

  // Scan the 12 stage pointer slots at payload+0x08..payload+0x60 (fssm+0x18..fssm+0x70).
  uint64_t stage_start = 0;
  uint32_t active_slot = 0;
  int found_stage = 0;
  for (uint32_t s = 0x08u; s <= 0x60u; s += 8u) {
    if ((size_t)s + 8u > plen) break;
    uint64_t v = rd_u64(payload + s);
    if (v == 0u || v == 0xDEADBEEFDEADBEEFull) continue;
    // Stage header h is at fssm + v; stage record rec is at payload + v (= h + 0x10).
    if (v < 0x80u || v > (uint64_t)plen || (uint64_t)plen - v < 0x54u || v > (uint64_t)fssm_len || (uint64_t)fssm_len - v < 0x64u) {
      rc = fail(FSSM_ERR_NO_STAGE, why, "stage slot offset out of bounds", s);
      goto done;
    }
    if (found_stage) {
      rc = fail(FSSM_ERR_NO_STAGE, why, "multiple active stage slots in single FSSM", s);
      goto done;
    }
    stage_start = v;
    active_slot = s;
    found_stage = 1;
  }

  if (!found_stage) {
    rc = fail(FSSM_ERR_NO_STAGE, why, "no active stage slot in FSSM header", 0x18);
    goto done;
  }

  const uint8_t *h   = fssm + (size_t)stage_start;
  const uint8_t *rec = payload + (size_t)stage_start; // == h + 0x10

  // Validate native code offset and length.
  uint64_t code_rel = rd_u64(rec + 0x00u);
  uint64_t code_sz  = rd_u64(rec + 0x08u);
  if (code_rel > (uint64_t)plen || code_sz > (uint64_t)plen - code_rel ||
      code_sz == 0u || (code_rel & 3u) != 0u || (code_sz & 3u) != 0u) {
    rc = fail(FSSM_ERR_BAD_CODE_RANGE, why, "shader code range invalid", (size_t)stage_start);
    goto done;
  }

  uint32_t stage_id = rd_u32(h + 0x50u);
  out->stage_id = stage_id;
  FssmStage stage = decode_stage_id(stage_id);
  if (stage == FSSM_STAGE_UNKNOWN) {
    rc = fail(FSSM_ERR_UNKNOWN_STAGE, why, "unrecognized FSSM stage id", (size_t)stage_start + 0x50u);
    goto done;
  }

  uint32_t w24 = rd_u32(h + 0x24u);
  uint16_t uw_raw = (uint16_t)(w24 >> 16);
  uint16_t uw_masked = (uint16_t)(uw_raw & 0xffu);
  if (uw_masked > FSSM_MAX_USER_WORDS) {
    rc = fail(FSSM_ERR_LIMIT_EXCEEDED, why, "user_words exceeds FSSM_MAX_USER_WORDS", (size_t)stage_start + 0x24u);
    goto done;
  }

  out->stage_bytes       = (uint32_t)(fssm_len - stage_start);
  out->ps_db_control     = stage == FSSM_STAGE_PIXEL && out->stage_bytes >= 0x1a0u ? rd_u32(h + 0x19cu) : 0u;
  out->stage             = stage;
  out->stage_id          = stage_id;
  out->stage_slot_offset = active_slot;
  out->user_words        = uw_masked;
  out->user_words_raw    = uw_raw;
  out->wave32            = (w24 & 0x20u) ? 1u : 0u;
  out->has_fetch_shader  = ((uw_raw & 0x0400u) || (w24 & 0x04u)) ? 1u : 0u;

  if (stage == FSSM_STAGE_COMPUTE && (size_t)stage_start + 0x8cu <= fssm_len) {
    uint32_t rsrc2 = rd_u32(h + 0x88u);
    out->rsrc2_user_sgprs = (uint8_t)((rsrc2 >> 1) & 31u);
    if (out->rsrc2_user_sgprs > 0u && out->user_words > out->rsrc2_user_sgprs) {
      out->is_spilled_root = 1u;
    }
  }
  if (stage == FSSM_STAGE_VERTEX && out->has_fetch_shader && (size_t)stage_start + 0x12cu <= fssm_len) {
    out->vertex_input_count = rd_u32(h + 0x128u);
    out->fetch_sgpr = 4u;
    uint32_t max_w = (uint32_t)(code_sz / 4u);
    if (max_w > 16u) max_w = 16u;
    for (uint32_t wi = 0; wi < max_w; wi++) {
      uint32_t iw = rd_u32(payload + (size_t)code_rel + (size_t)wi * 4u);
      if ((iw & 0xFF80FF00u) == 0xBE802100u) { // SOP1 s_swappc_b64 s[dst:dst+1], s[src0:src0+1]
        uint8_t s0 = (uint8_t)(iw & 0xffu);
        if (s0 < 104u && (s0 & 1u) == 0u) out->fetch_sgpr = s0;
        break;
      }
    }
  }

  // Parse root-parameter table at payload + loff, count = lcnt (each entry 20 bytes).
  uint64_t loff = rd_u64(rec + 0x28u);
  uint32_t lcnt = rd_u32(rec + 0x38u);
  out->raw_entry_count = lcnt;

  if (lcnt > 0u) {
    if (loff == 0xDEADBEEFDEADBEEFull || loff > (uint64_t)plen || (uint64_t)lcnt > ((uint64_t)plen - loff) / 20ull) {
      rc = fail(FSSM_ERR_BAD_TABLE_RANGE, why, "root-parameter table out of bounds", (size_t)stage_start + 0x38u);
      goto done;
    }

    // Track per-word ownership to detect any overlapping user-data assignments.
    int8_t owner[FSSM_MAX_USER_WORDS];
    for (uint32_t i = 0; i < FSSM_MAX_USER_WORDS; i++) owner[i] = -1;

    for (uint32_t i = 0; i < lcnt; i++) {
      const uint8_t *e = payload + (size_t)loff + (size_t)i * 20u;
      uint32_t rt    = rd_u32(e + 0u);
      uint32_t sgprs = rd_u32(e + 8u);
      uint32_t reg   = rd_u32(e + 12u);
      uint8_t  ud    = e[16];
      uint8_t  slot  = e[17];

      if (rt == FSSM_RT_STATIC_SAMPLER) {
        if (sgprs != 0u || ud != 0u) {
          rc = fail(FSSM_ERR_BAD_ENTRY, why, "static sampler entry has non-zero sgprs/ud", (size_t)loff + (size_t)i * 20u);
          goto done;
        }
        int dup = 0;
        for (uint32_t k = 0; k < out->nstatic_samplers; k++) {
          if (out->static_samplers[k].slot == slot && out->static_samplers[k].reg_index == reg) {
            dup = 1;
            break;
          }
        }
        if (!dup) {
          if (out->nstatic_samplers >= FSSM_MAX_STATIC_SAMPLERS) {
            rc = fail(FSSM_ERR_LIMIT_EXCEEDED, why, "too many static samplers", (size_t)loff + (size_t)i * 20u);
            goto done;
          }
          out->static_samplers[out->nstatic_samplers++] = (FssmStaticSampler){
            .reg_index = reg,
            .slot      = slot
          };
        }
        continue;
      }

      // Validate known root_type values and their structural invariants.
      switch (rt) {
        case FSSM_RT_CONSTANTS:
          if (sgprs == 0u || sgprs > FSSM_MAX_USER_WORDS) {
            rc = fail(FSSM_ERR_BAD_ENTRY, why, "invalid constant sgprs count", (size_t)loff + (size_t)i * 20u);
            goto done;
          }
          break;
        case FSSM_RT_ROOT_DESC:
          if (sgprs != 2u) {
            rc = fail(FSSM_ERR_BAD_ENTRY, why, "root descriptor must use 2 sgprs", (size_t)loff + (size_t)i * 20u);
            goto done;
          }
          break;
        case FSSM_RT_DESC_TABLE:
          if (sgprs != 1u) {
            rc = fail(FSSM_ERR_BAD_ENTRY, why, "descriptor table must use 1 sgpr", (size_t)loff + (size_t)i * 20u);
            goto done;
          }
          break;
        case FSSM_RT_VIEW_HEAP:
        case FSSM_RT_SAMPLER_HEAP:
          if (sgprs != 1u || slot != 0u) {
            rc = fail(FSSM_ERR_BAD_ENTRY, why, "heap base entry must use 1 sgpr and slot 0", (size_t)loff + (size_t)i * 20u);
            goto done;
          }
          break;
        default:
          rc = fail(FSSM_ERR_UNKNOWN_ROOT_TYPE, why, "unrecognized FSSM root_type", (size_t)loff + (size_t)i * 20u);
          goto done;
      }

      if ((uint32_t)ud >= out->user_words || sgprs > (uint32_t)out->user_words - (uint32_t)ud) {
        rc = fail(FSSM_ERR_BAD_ENTRY, why, "entry user_data range exceeds user_words", (size_t)loff + (size_t)i * 20u);
        goto done;
      }

      // Deduplicate repeated descriptor-table rows matching (root_type, user_data, slot).
      int existing = -1;
      for (uint32_t k = 0; k < out->nparams; k++) {
        if (out->params[k].root_type == rt &&
            out->params[k].user_data == ud &&
            out->params[k].slot == slot) {
          existing = (int)k;
          break;
        }
      }

      if (existing >= 0) {
        if (out->params[existing].sgprs != sgprs) {
          rc = fail(FSSM_ERR_BAD_ENTRY, why, "duplicate param with mismatched sgprs", (size_t)loff + (size_t)i * 20u);
          goto done;
        }
        out->params[existing].desc_count++;
      } else {
        if (out->nparams >= FSSM_MAX_PARAMS) {
          rc = fail(FSSM_ERR_LIMIT_EXCEEDED, why, "too many distinct root params", (size_t)loff + (size_t)i * 20u);
          goto done;
        }
        int8_t idx = (int8_t)out->nparams;
        for (uint32_t w = 0; w < sgprs; w++) {
          if (owner[(uint32_t)ud + w] != -1) {
            rc = fail(FSSM_ERR_OVERLAP, why, "overlapping user_data word assignment", (size_t)loff + (size_t)i * 20u);
            goto done;
          }
          owner[(uint32_t)ud + w] = idx;
        }
        out->params[out->nparams++] = (FssmParam){
          .root_type  = rt,
          .sgprs      = sgprs,
          .reg_index  = reg,
          .desc_count = 1u,
          .user_data  = ud,
          .slot       = slot
        };
      }
    }
  }

done:
  free(fssm);
  return rc;
}

FssmErr fssm_build_bind_map(const FssmReflect *r, uint32_t expected_words, FssmBindMap *map) {
  if (!r || !map) return FSSM_ERR_BAD_ARG;
  memset(map, 0, sizeof *map);

  uint32_t n = expected_words ? expected_words : (uint32_t)r->user_words;
  if (n > FSSM_MAX_USER_WORDS) return FSSM_ERR_LIMIT_EXCEEDED;
  if (expected_words && r->is_spilled_root && expected_words < (uint32_t)r->user_words) {
    return FSSM_ERR_SPILLED_ROOT;
  }
  if (n < (uint32_t)r->user_words) return FSSM_ERR_BAD_ARG;

  map->n = n;
  for (uint32_t i = 0; i < r->nparams; i++) {
    const FssmParam *p = &r->params[i];
    if ((uint32_t)p->user_data >= n || p->sgprs > n - (uint32_t)p->user_data) {
      return FSSM_ERR_BAD_ENTRY;
    }
    switch (p->root_type) {
      case FSSM_RT_CONSTANTS:
        for (uint32_t c = 0; c < p->sgprs; c++) {
          map->w[(uint32_t)p->user_data + c] = (FssmBindWord){
            .src   = FSSM_GFX_SRC_CONST,
            .param = p->slot,
            .index = (uint16_t)c
          };
        }
        break;
      case FSSM_RT_ROOT_DESC:
        map->w[(uint32_t)p->user_data] = (FssmBindWord){
          .src   = FSSM_GFX_SRC_VA_LO,
          .param = p->slot,
          .index = 0u
        };
        map->w[(uint32_t)p->user_data + 1u] = (FssmBindWord){
          .src   = FSSM_GFX_SRC_VA_HI,
          .param = p->slot,
          .index = 0u
        };
        break;
      case FSSM_RT_DESC_TABLE:
        map->w[(uint32_t)p->user_data] = (FssmBindWord){
          .src   = FSSM_GFX_SRC_TABLE,
          .param = p->slot,
          .index = 0u
        };
        break;
      case FSSM_RT_VIEW_HEAP:
        map->w[(uint32_t)p->user_data] = (FssmBindWord){
          .src   = FSSM_GFX_SRC_VIEW_HI,
          .param = 0u,
          .index = 0u
        };
        break;
      case FSSM_RT_SAMPLER_HEAP:
        map->w[(uint32_t)p->user_data] = (FssmBindWord){
          .src   = FSSM_GFX_SRC_SAMPLER_HI,
          .param = 0u,
          .index = 0u
        };
        break;
      default:
        return FSSM_ERR_UNKNOWN_ROOT_TYPE;
    }
  }
  if (r->stage == FSSM_STAGE_VERTEX && r->has_fetch_shader) {
    uint32_t fsg = (r->fetch_sgpr < 104u && (r->fetch_sgpr & 1u) == 0u) ? (uint32_t)r->fetch_sgpr : 4u;
    if (fsg + 1u < n &&
        map->w[fsg].src == FSSM_GFX_SRC_ZERO &&
        map->w[fsg + 1u].src == FSSM_GFX_SRC_ZERO) {
      map->w[fsg]      = (FssmBindWord){ .src = FSSM_GFX_SRC_VB_LO, .param = 0u, .index = 0u };
      map->w[fsg + 1u] = (FssmBindWord){ .src = FSSM_GFX_SRC_VB_HI, .param = 0u, .index = 0u };
    }
  }
  return FSSM_OK;
}

const char *fssm_err_name(FssmErr err) {
  switch (err) {
    case FSSM_OK:                   return "FSSM_OK";
    case FSSM_ERR_BAD_ARG:          return "FSSM_ERR_BAD_ARG";
    case FSSM_ERR_NOT_DXBC:         return "FSSM_ERR_NOT_DXBC";
    case FSSM_ERR_BAD_DXBC:         return "FSSM_ERR_BAD_DXBC";
    case FSSM_ERR_NO_XBCH:          return "FSSM_ERR_NO_XBCH";
    case FSSM_ERR_INFLATE:          return "FSSM_ERR_INFLATE";
    case FSSM_ERR_NOT_FSSM:         return "FSSM_ERR_NOT_FSSM";
    case FSSM_ERR_NO_STAGE:         return "FSSM_ERR_NO_STAGE";
    case FSSM_ERR_UNKNOWN_STAGE:    return "FSSM_ERR_UNKNOWN_STAGE";
    case FSSM_ERR_BAD_CODE_RANGE:   return "FSSM_ERR_BAD_CODE_RANGE";
    case FSSM_ERR_BAD_TABLE_RANGE:  return "FSSM_ERR_BAD_TABLE_RANGE";
    case FSSM_ERR_UNKNOWN_ROOT_TYPE:return "FSSM_ERR_UNKNOWN_ROOT_TYPE";
    case FSSM_ERR_BAD_ENTRY:        return "FSSM_ERR_BAD_ENTRY";
    case FSSM_ERR_OVERLAP:          return "FSSM_ERR_OVERLAP";
    case FSSM_ERR_LIMIT_EXCEEDED:   return "FSSM_ERR_LIMIT_EXCEEDED";
    case FSSM_ERR_SPILLED_ROOT:     return "FSSM_ERR_SPILLED_ROOT";
    default:                        return "FSSM_ERR_UNKNOWN";
  }
}

