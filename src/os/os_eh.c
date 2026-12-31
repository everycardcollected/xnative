// Win64 two-phase SEH, C++ EH (__C_specific_handler, __CxxFrameHandler3, __CxxFrameHandler4), VEH, UnhandledExceptionFilter, and the Win64 RTL unwind
// APIs, over the images and unwinder of os_pe.h.

#include "os_eh.h"
#include "os_internal.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#define OS_EH_MAX_FRAMES         256
#define OS_EH_MAX_SCOPE_RECORDS  4096
#define OS_EH_MAX_FH4_ENTRIES    4096
#define OS_EH_MAX_CATCHABLE      64
#define OS_EH_MAX_TYPE_NAME      256
#define OS_EH_MAX_VEH            64

// MSVC C++ EH adjective flags (public ABI)
#define OS_HT_IS_CONST           0x01u
#define OS_HT_IS_VOLATILE        0x02u
#define OS_HT_IS_REFERENCE       0x08u
#define OS_TI_IS_CONST           0x01u
#define OS_TI_IS_VOLATILE        0x02u

// FH4 FuncInfo4 header bit flags (public MSVC FH4 format)
#define OS_FH4_IS_CATCH          0x01u
#define OS_FH4_IS_SEPARATED      0x02u
#define OS_FH4_BBT               0x04u
#define OS_FH4_UNWIND_MAP        0x08u
#define OS_FH4_TRY_BLOCK_MAP     0x10u

// FH4 HandlerType4 header bit flags
#define OS_FH4_HT_ADJECTIVES     0x01u
#define OS_FH4_HT_DISP_TYPE      0x02u
#define OS_FH4_HT_DISP_CATCH_OBJ 0x04u
#define OS_FH4_HT_CONT_IS_RVA    0x08u
#define OS_FH4_HT_CONT_MASK      0x30u
#define OS_FH4_HT_CONT_SHIFT     4u

typedef struct OsVehNode {
  uint32_t id;
  OsEhVectoredFn fn;
  void *ctx;
  struct OsVehNode *next;
} OsVehNode;

struct OsEhRuntime {
  OsSpace *space;
  OsEhCallbacks cbs;
  uint64_t va_c_specific;
  uint64_t va_cxx_fh3;
  uint64_t va_cxx_fh4;

  pthread_mutex_t lock;
  OsVehNode *veh_head;
  uint32_t next_veh_id;
};

static _Thread_local void *tls_cur_exc_ptr = NULL;
static _Thread_local void *tls_cur_exc_ctx = NULL;
static _Thread_local int tls_unwind_complete = 0;
static _Thread_local OsEhDispatchStatus tls_unwind_status = OS_EH_DISPATCH_UNHANDLED;
static _Thread_local uint64_t tls_catch_frame = 0;   // while __CxxFrameHandler4 unwinds to the frame of its catch block: that frame

static _Atomic uint64_t g_eh_thrown, g_eh_caught, g_eh_fh4;
OsEhCounts osEhCounts(void) {
  return (OsEhCounts){atomic_load(&g_eh_thrown), atomic_load(&g_eh_caught), atomic_load(&g_eh_fh4)};
}

static inline uint16_t eh_rd16(const uint8_t *p) {
  uint16_t v;
  memcpy(&v, p, 2);
  return v;
}

static inline uint32_t eh_rd32(const uint8_t *p) {
  uint32_t v;
  memcpy(&v, p, 4);
  return v;
}

static inline int32_t eh_rdi32(const uint8_t *p) {
  int32_t v;
  memcpy(&v, p, 4);
  return v;
}

// Checked guest memory read/write: only one bracket a thread at a time.
static int eh_guest_read(const OsMemOps *mem, uint64_t va, void *dst, uint64_t len) {
  if (!mem || !mem->hostBegin || !mem->hostEnd) return -1;
  if (len == 0) return 0;
  uint64_t bad = 0;
  void *p = mem->hostBegin(mem->ctx, va, len, OS_R, &bad);
  if (!p) return -1;
  memcpy(dst, p, (size_t)len);
  mem->hostEnd(mem->ctx, va, len);
  return 0;
}

static int eh_guest_write(const OsMemOps *mem, uint64_t va, const void *src, uint64_t len) {
  if (!mem || !mem->hostBegin || !mem->hostEnd) return -1;
  if (len == 0) return 0;
  uint64_t bad = 0;
  void *p = mem->hostBegin(mem->ctx, va, len, OS_W, &bad);
  if (!p) return -1;
  memcpy(p, src, (size_t)len);
  mem->hostEnd(mem->ctx, va, len);
  return 0;
}

// Returns a pointer to image-backed bytes inside a single section of `mod`, plus the bytes left until the end of that section (no read past it).
static const uint8_t *eh_image_slice(const OsModule *mod, uint32_t rva, size_t *avail_out) {
  if (!mod || !avail_out) return NULL;
  *avail_out = 0;
  const OsSection *sec = osPeSection(&mod->img, rva);
  if (!sec) return NULL;
  uint32_t off_in_sec = rva - sec->va;
  if (off_in_sec >= sec->file_size) return NULL;
  uint32_t avail = sec->file_size - off_in_sec;
  const uint8_t *ptr = osPePtr(&mod->img, rva, avail);
  if (!ptr) return NULL;
  *avail_out = (size_t)avail;
  return ptr;
}

// Read NUL-terminated ASCII string from guest memory (or image) with strict length bound.
static int eh_read_cstr(const OsSpace *space, uint64_t va, char *out, size_t cap) {
  if (!space || !out || cap < 2) return -1;
  const OsModule *mod = osModuleAt(space, va);
  if (mod && va >= mod->base) {
    uint32_t rva = (uint32_t)(va - mod->base);
    size_t avail = 0;
    const uint8_t *p = eh_image_slice(mod, rva, &avail);
    if (p && avail > 0) {
      size_t n = avail < (cap - 1) ? avail : (cap - 1);
      for (size_t i = 0; i < n; i++) {
        out[i] = (char)p[i];
        if (p[i] == 0) return 0;
      }
      out[n] = '\0';
      return 0;
    }
  }
  // Fallback: read byte-by-byte / small chunk from guest memory
  for (size_t i = 0; i < cap - 1; i++) {
    uint8_t ch = 0;
    if (eh_guest_read(&space->mem, va + i, &ch, 1) != 0) return -1;
    out[i] = (char)ch;
    if (ch == 0) return 0;
  }
  out[cap - 1] = '\0';
  return 0;
}

// Runtime Creation / Teardown
OsEhRuntime *osEhCreate(OsSpace *space, const OsEhCallbacks *cbs) {
  if (!space) return NULL;
  OsEhRuntime *rt = (OsEhRuntime *)calloc(1, sizeof(*rt));
  if (!rt) return NULL;
  rt->space = space;
  if (cbs) rt->cbs = *cbs;
  pthread_mutex_init(&rt->lock, NULL);
  rt->next_veh_id = 1;
  return rt;
}

void osEhDestroy(OsEhRuntime *rt) {
  if (!rt) return;
  pthread_mutex_lock(&rt->lock);
  OsVehNode *n = rt->veh_head;
  rt->veh_head = NULL;
  pthread_mutex_unlock(&rt->lock);
  while (n) {
    OsVehNode *next = n->next;
    free(n);
    n = next;
  }
  pthread_mutex_destroy(&rt->lock);
  free(rt);
}

void osEhRegisterPersonalities(OsEhRuntime *rt,
                               uint64_t va_c_specific_handler,
                               uint64_t va_cxx_frame_handler3,
                               uint64_t va_cxx_frame_handler4) {
  if (!rt) return;
  rt->va_c_specific = va_c_specific_handler;
  rt->va_cxx_fh3 = va_cxx_frame_handler3;
  rt->va_cxx_fh4 = va_cxx_frame_handler4;
}

// Vectored Exception Handling & UnhandledExceptionFilter
void *osEhAddVectoredHandler(OsEhRuntime *rt, uint32_t first, OsEhVectoredFn fn, void *ctx) {
  if (!rt || !fn) return NULL;
  OsVehNode *node = (OsVehNode *)calloc(1, sizeof(*node));
  if (!node) return NULL;
  node->fn = fn;
  node->ctx = ctx;

  pthread_mutex_lock(&rt->lock);
  node->id = rt->next_veh_id++;
  if (first || !rt->veh_head) {
    node->next = rt->veh_head;
    rt->veh_head = node;
  } else {
    OsVehNode *cur = rt->veh_head;
    while (cur->next) cur = cur->next;
    cur->next = node;
  }
  pthread_mutex_unlock(&rt->lock);
  return (void *)node;
}

uint32_t osEhRemoveVectoredHandler(OsEhRuntime *rt, void *handle) {
  if (!rt || !handle) return 0;
  pthread_mutex_lock(&rt->lock);
  OsVehNode **pp = &rt->veh_head;
  while (*pp) {
    if (*pp == (OsVehNode *)handle) {
      OsVehNode *dead = *pp;
      *pp = dead->next;
      pthread_mutex_unlock(&rt->lock);
      free(dead);
      return 1;
    }
    pp = &(*pp)->next;
  }
  pthread_mutex_unlock(&rt->lock);
  return 0;
}

int32_t osEhUnhandledExceptionFilter(OsEhRuntime *rt, OsExceptionPointers *ptrs) {
  if (!rt || !ptrs) return OS_EXCEPTION_EXECUTE_HANDLER;
  return OS_EXCEPTION_CONTINUE_SEARCH;
}

int osEhStdTypeInfoCompare(const char *lhs, const char *rhs) {
  if (!lhs || !rhs) return (lhs == rhs) ? 0 : (lhs ? 1 : -1);
  return strcmp(lhs, rhs);
}

// Public Win64 RTL Unwind APIs

// SCOPE_TABLE Validation & __C_specific_handler
int osSehValidateScopeTable(const OsSpace *space, uint64_t image_base, uint64_t table_va,
                            uint32_t *count_out, OsDiag *diag) {
  if (!space || table_va < image_base) {
    osFail(diag, OS_E_UNWIND_RANGE, table_va, image_base, "SCOPE_TABLE VA 0x%llx below image base",
           (unsigned long long)table_va);
    return 0;
  }
  OsModule *mod = osModuleAt(space, image_base);
  if (!mod || mod->base != image_base) {
    osFail(diag, OS_E_SEH_NO_MODULE, image_base, 0, "SCOPE_TABLE image base 0x%llx not loaded",
           (unsigned long long)image_base);
    return 0;
  }
  if (table_va - image_base >= mod->img.image_size) {
    osFail(diag, OS_E_UNWIND_RANGE, table_va, mod->img.image_size, "SCOPE_TABLE outside image");
    return 0;
  }
  uint32_t rva = (uint32_t)(table_va - image_base);
  size_t avail = 0;
  const uint8_t *p = eh_image_slice(mod, rva, &avail);
  if (!p || avail < 4) {
    osFail(diag, OS_E_UNWIND_RANGE, rva, avail, "SCOPE_TABLE header at 0x%x truncated", rva);
    return 0;
  }
  uint32_t count = eh_rd32(p);
  if (count > OS_EH_MAX_SCOPE_RECORDS) {
    osFail(diag, OS_E_UNWIND_RANGE, rva, count, "SCOPE_TABLE count %u exceeds safety limit", count);
    return 0;
  }
  uint64_t needed = 4ull + (uint64_t)count * 16ull;
  if (needed > avail) {
    osFail(diag, OS_E_UNWIND_RANGE, rva, count,
           "SCOPE_TABLE count %u needs %llu bytes, only %zu available in section",
           count, (unsigned long long)needed, avail);
    return 0;
  }
  // Validate every record's RVA bounds.
  for (uint32_t i = 0; i < count; i++) {
    const uint8_t *rec = p + 4 + (size_t)i * 16;
    uint32_t begin = eh_rd32(rec + 0);
    uint32_t end = eh_rd32(rec + 4);
    uint32_t handler = eh_rd32(rec + 8);
    uint32_t target = eh_rd32(rec + 12);
    if (begin >= end || end > mod->img.image_size) {
      osFail(diag, OS_E_UNWIND_RANGE, begin, end, "SCOPE_TABLE[%u] range [0x%x, 0x%x) invalid", i, begin, end);
      return 0;
    }
    if (handler != 0 && handler != 1 && handler >= mod->img.image_size) {
      osFail(diag, OS_E_UNWIND_HANDLER, handler, i, "SCOPE_TABLE[%u] handler RVA 0x%x out of image", i, handler);
      return 0;
    }
    if (target != 0 && target >= mod->img.image_size) {
      osFail(diag, OS_E_UNWIND_HANDLER, target, i, "SCOPE_TABLE[%u] target RVA 0x%x out of image", i, target);
      return 0;
    }
  }
  if (count_out) *count_out = count;
  return 1;
}

static int eh_read_scope_record(const OsSpace *space, uint64_t image_base, uint64_t table_va,
                                uint32_t idx, OsScopeRecord *out) {
  OsModule *mod = osModuleAt(space, image_base);
  if (!mod) return -1;
  uint32_t rva = (uint32_t)(table_va - image_base);
  size_t avail = 0;
  const uint8_t *p = eh_image_slice(mod, rva, &avail);
  if (!p || 4ull + (uint64_t)(idx + 1) * 16ull > avail) return -1;
  const uint8_t *rec = p + 4 + (size_t)idx * 16;
  out->begin_rva = eh_rd32(rec + 0);
  out->end_rva = eh_rd32(rec + 4);
  out->handler_rva = eh_rd32(rec + 8);
  out->jump_target_rva = eh_rd32(rec + 12);
  return 0;
}

OsExceptionDisposition osCSpecificHandler(OsEhRuntime *rt, OsExceptionRecord *exc_rec,
                                          uint64_t establisher_frame, OsX64Context *ctx,
                                          OsDispatcherContext *dc) {
  if (!rt || !exc_rec || !ctx || !dc) return OS_DISP_CONTINUE_SEARCH;
  OsDiag diag = {0};
  uint32_t count = 0;
  if (!osSehValidateScopeTable(rt->space, dc->ImageBase, dc->HandlerData, &count, &diag)) {
    return OS_DISP_CONTINUE_SEARCH;
  }
  if (dc->ControlPc < dc->ImageBase) return OS_DISP_CONTINUE_SEARCH;
  uint32_t control_rva = (uint32_t)(dc->ControlPc - dc->ImageBase);

  if ((exc_rec->ExceptionFlags & OS_EXCEPTION_UNWIND) == 0) {
    // Phase 1: Search for an __except filter accepting this exception.
    for (uint32_t i = dc->ScopeIndex; i < count; i++) {
      OsScopeRecord sr;
      if (eh_read_scope_record(rt->space, dc->ImageBase, dc->HandlerData, i, &sr) != 0) break;
      if (control_rva < sr.begin_rva || control_rva >= sr.end_rva) continue;
      if (sr.jump_target_rva == 0) continue; // __finally is Phase 2 only

      int32_t verdict = OS_EXCEPTION_CONTINUE_SEARCH;
      if (sr.handler_rva == 1u) {
        // Constant EXCEPTION_EXECUTE_HANDLER filter
        verdict = OS_EXCEPTION_EXECUTE_HANDLER;
      } else if (sr.handler_rva != 0 && rt->cbs.call_filter) {
        OsExceptionPointers ptrs = { exc_rec, ctx };
        verdict = rt->cbs.call_filter(rt->cbs.user_ctx, dc->ImageBase + sr.handler_rva,
                                      &ptrs, establisher_frame);
        tls_unwind_complete = 0;   // a throw caught inside the filter leaves it at 1, and the search would stop as handled
      }

      if (verdict < 0) {
        return OS_DISP_CONTINUE_EXECUTION;
      }
      if (verdict > 0) {
        // Trigger the Phase 2 unwind up to this frame and transfer to JumpTarget.
        uint64_t target_ip = dc->ImageBase + sr.jump_target_rva;
        OsEhDispatchStatus st = osRtlUnwindEx(rt, establisher_frame, target_ip,
                                              exc_rec, exc_rec->ExceptionCode, ctx, &diag);
        tls_unwind_complete = 1;
        tls_unwind_status = st;
        return OS_DISP_CONTINUE_EXECUTION;
      }
    }
    return OS_DISP_CONTINUE_SEARCH;
  } else {
    // Phase 2: Execute __finally termination handlers in inner-to-outer order.
    uint32_t target_rva = (dc->TargetIp >= dc->ImageBase) ? (uint32_t)(dc->TargetIp - dc->ImageBase) : 0;
    for (uint32_t i = dc->ScopeIndex; i < count; i++) {
      OsScopeRecord sr;
      if (eh_read_scope_record(rt->space, dc->ImageBase, dc->HandlerData, i, &sr) != 0) break;
      if (control_rva < sr.begin_rva || control_rva >= sr.end_rva) continue;

      if ((exc_rec->ExceptionFlags & OS_EXCEPTION_TARGET_UNWIND) != 0) {
        // Stop unwinding once we reach the target __except scope or a scope enclosing target_rva.
        if (sr.jump_target_rva == target_rva) break;
        if (target_rva >= sr.begin_rva && target_rva < sr.end_rva) break;
      }

      if (sr.jump_target_rva == 0 && sr.handler_rva != 0) {
        dc->ScopeIndex = i + 1;
        if (rt->cbs.call_finally) {
          rt->cbs.call_finally(rt->cbs.user_ctx, dc->ImageBase + sr.handler_rva,
                               1 /* abnormal_termination */, establisher_frame);
        }
      }
    }
    return OS_DISP_CONTINUE_SEARCH;
  }
}

// FH4 (MSVC __CxxFrameHandler4) Compressed Table Decoder
int osFh4ReadUnsigned(const uint8_t *buf, size_t len, size_t *pos, uint32_t *out) {
  if (!buf || !pos || !out || *pos >= len) return 0;
  uint8_t b0 = buf[*pos];
  if ((b0 & 0x01u) == 0) {
    *out = (uint32_t)(b0 >> 1);
    *pos += 1;
    return 1;
  }
  if ((b0 & 0x03u) == 0x01u) {
    if (*pos + 2 > len) return 0;
    uint16_t v = eh_rd16(buf + *pos);
    *out = (uint32_t)(v >> 2);
    *pos += 2;
    return 1;
  }
  if ((b0 & 0x07u) == 0x03u) {
    if (*pos + 3 > len) return 0;
    uint32_t v = (uint32_t)buf[*pos] | ((uint32_t)buf[*pos + 1] << 8) | ((uint32_t)buf[*pos + 2] << 16);
    *out = v >> 3;
    *pos += 3;
    return 1;
  }
  if ((b0 & 0x0Fu) == 0x07u) {
    if (*pos + 4 > len) return 0;
    uint32_t v = eh_rd32(buf + *pos);
    *out = v >> 4;
    *pos += 4;
    return 1;
  }
  if ((b0 & 0x0Fu) == 0x0Fu) {
    if (*pos + 5 > len) return 0;
    *out = eh_rd32(buf + *pos + 1);
    *pos += 5;
    return 1;
  }
  return 0;
}

static int fh4_read_int32(const uint8_t *buf, size_t len, size_t *pos, int32_t *out) {
  if (!buf || !pos || !out || *pos + 4 > len) return 0;
  *out = eh_rdi32(buf + *pos);
  *pos += 4;
  return 1;
}

void osFh4Free(OsFh4FuncInfo *info) {
  if (!info) return;
  free(info->unwind_map);
  if (info->try_blocks) {
    for (uint32_t i = 0; i < info->ntry; i++) {
      free(info->try_blocks[i].handlers);
    }
    free(info->try_blocks);
  }
  free(info->ip_states);
  memset(info, 0, sizeof(*info));
}

int osFh4Decode(const OsSpace *space, uint64_t image_base, uint32_t func_begin_rva,
                uint32_t func_info_rva, OsFh4FuncInfo *out, OsDiag *diag) {
  if (!space || !out) return 0;
  memset(out, 0, sizeof(*out));

  OsModule *mod = osModuleAt(space, image_base);
  if (!mod || mod->base != image_base) {
    osFail(diag, OS_E_SEH_NO_MODULE, image_base, 0, "FH4 image base 0x%llx not found",
           (unsigned long long)image_base);
    return 0;
  }

  size_t avail = 0;
  const uint8_t *buf = eh_image_slice(mod, func_info_rva, &avail);
  if (!buf || avail < 1) {
    osFail(diag, OS_E_UNWIND_RANGE, func_info_rva, 0, "FH4 FuncInfo4 at 0x%x out of bounds", func_info_rva);
    return 0;
  }

  size_t pos = 0;
  uint8_t hdr = buf[pos++];
  out->header = hdr;

  if (hdr & OS_FH4_BBT) {
    if (!osFh4ReadUnsigned(buf, avail, &pos, &out->bbt_flags)) {
      osFail(diag, OS_E_UNWIND_RANGE, func_info_rva, pos, "FH4 truncated BBT flags");
      goto fail;
    }
  }
  if (hdr & OS_FH4_UNWIND_MAP) {
    if (!fh4_read_int32(buf, avail, &pos, &out->disp_unwind_map)) {
      osFail(diag, OS_E_UNWIND_RANGE, func_info_rva, pos, "FH4 truncated dispUnwindMap");
      goto fail;
    }
  }
  if (hdr & OS_FH4_TRY_BLOCK_MAP) {
    if (!fh4_read_int32(buf, avail, &pos, &out->disp_try_block_map)) {
      osFail(diag, OS_E_UNWIND_RANGE, func_info_rva, pos, "FH4 truncated dispTryBlockMap");
      goto fail;
    }
  }
  if (!fh4_read_int32(buf, avail, &pos, &out->disp_ip_to_state_map)) {
    osFail(diag, OS_E_UNWIND_RANGE, func_info_rva, pos, "FH4 truncated dispIPtoStateMap");
    goto fail;
  }
  if (hdr & OS_FH4_IS_CATCH) {
    if (!osFh4ReadUnsigned(buf, avail, &pos, &out->disp_frame)) {
      osFail(diag, OS_E_UNWIND_RANGE, func_info_rva, pos, "FH4 truncated dispFrame");
      goto fail;
    }
  }

  // Decode UnwindMap4
  if ((hdr & OS_FH4_UNWIND_MAP) && out->disp_unwind_map != 0) {
    if (out->disp_unwind_map < 0) {
      osFail(diag, OS_E_UNWIND_RANGE, (uint64_t)out->disp_unwind_map, 0, "FH4 negative dispUnwindMap");
      goto fail;
    }
    size_t uavail = 0;
    const uint8_t *ubuf = eh_image_slice(mod, (uint32_t)out->disp_unwind_map, &uavail);
    size_t upos = 0;
    uint32_t ucnt = 0;
    if (!ubuf || !osFh4ReadUnsigned(ubuf, uavail, &upos, &ucnt) || ucnt > OS_EH_MAX_FH4_ENTRIES) {
      osFail(diag, OS_E_UNWIND_RANGE, (uint32_t)out->disp_unwind_map, ucnt, "FH4 invalid UnwindMap4");
      goto fail;
    }
    if (ucnt > 0) {
      out->unwind_map = (OsFh4UnwindEntry *)calloc(ucnt, sizeof(OsFh4UnwindEntry));
      if (!out->unwind_map) goto fail;
      out->nunwind = ucnt;
      for (uint32_t i = 0; i < ucnt; i++) {
        uint32_t raw = 0;
        if (!osFh4ReadUnsigned(ubuf, uavail, &upos, &raw)) {
          osFail(diag, OS_E_UNWIND_RANGE, (uint32_t)out->disp_unwind_map, i, "FH4 truncated UnwindMap4[%u]", i);
          goto fail;
        }
        OsFh4UnwindEntry *e = &out->unwind_map[i];
        e->type = (uint8_t)(raw & 3u);
        e->next_offset = (int32_t)(raw >> 2);
        if (e->type == OS_FH4_UW_DTOR_OBJ || e->type == OS_FH4_UW_DTOR_PTROBJ) {
          if (!fh4_read_int32(ubuf, uavail, &upos, &e->action_rva) ||
              !osFh4ReadUnsigned(ubuf, uavail, &upos, &e->object_off)) {
            osFail(diag, OS_E_UNWIND_RANGE, (uint32_t)out->disp_unwind_map, i, "FH4 truncated UnwindMap4 dtor[%u]", i);
            goto fail;
          }
          if (e->action_rva < 0 || (uint32_t)e->action_rva >= mod->img.image_size) {
            osFail(diag, OS_E_UNWIND_HANDLER, (uint32_t)e->action_rva, i, "FH4 dtor RVA out of image");
            goto fail;
          }
        } else if (e->type == OS_FH4_UW_RVA) {
          if (!fh4_read_int32(ubuf, uavail, &upos, &e->action_rva)) {
            osFail(diag, OS_E_UNWIND_RANGE, (uint32_t)out->disp_unwind_map, i, "FH4 truncated UnwindMap4 RVA[%u]", i);
            goto fail;
          }
          if (e->action_rva < 0 || (uint32_t)e->action_rva >= mod->img.image_size) {
            osFail(diag, OS_E_UNWIND_HANDLER, (uint32_t)e->action_rva, i, "FH4 cleanup RVA out of image");
            goto fail;
          }
        }
      }
    }
  }

  // Decode TryBlockMap4 & nested HandlerMap4
  if ((hdr & OS_FH4_TRY_BLOCK_MAP) && out->disp_try_block_map != 0) {
    if (out->disp_try_block_map < 0) {
      osFail(diag, OS_E_UNWIND_RANGE, (uint64_t)out->disp_try_block_map, 0, "FH4 negative dispTryBlockMap");
      goto fail;
    }
    size_t tavail = 0;
    const uint8_t *tbuf = eh_image_slice(mod, (uint32_t)out->disp_try_block_map, &tavail);
    size_t tpos = 0;
    uint32_t tcnt = 0;
    if (!tbuf || !osFh4ReadUnsigned(tbuf, tavail, &tpos, &tcnt) || tcnt > OS_EH_MAX_FH4_ENTRIES) {
      osFail(diag, OS_E_UNWIND_RANGE, (uint32_t)out->disp_try_block_map, tcnt, "FH4 invalid TryBlockMap4");
      goto fail;
    }
    if (tcnt > 0) {
      out->try_blocks = (OsFh4TryBlock *)calloc(tcnt, sizeof(OsFh4TryBlock));
      if (!out->try_blocks) goto fail;
      out->ntry = tcnt;
      for (uint32_t i = 0; i < tcnt; i++) {
        OsFh4TryBlock *tb = &out->try_blocks[i];
        if (!osFh4ReadUnsigned(tbuf, tavail, &tpos, &tb->try_low) ||
            !osFh4ReadUnsigned(tbuf, tavail, &tpos, &tb->try_high) ||
            !osFh4ReadUnsigned(tbuf, tavail, &tpos, &tb->catch_high) ||
            !fh4_read_int32(tbuf, tavail, &tpos, &tb->disp_handler_array)) {
          osFail(diag, OS_E_UNWIND_RANGE, (uint32_t)out->disp_try_block_map, i, "FH4 truncated TryBlockMap4[%u]", i);
          goto fail;
        }
        if (tb->try_low > tb->try_high || tb->disp_handler_array <= 0) {
          osFail(diag, OS_E_UNWIND_RANGE, tb->try_low, tb->try_high, "FH4 invalid try range/handler array");
          goto fail;
        }
        // Decode HandlerMap4 for this try block
        size_t havail = 0;
        const uint8_t *hbuf = eh_image_slice(mod, (uint32_t)tb->disp_handler_array, &havail);
        size_t hpos = 0;
        uint32_t hcnt = 0;
        if (!hbuf || !osFh4ReadUnsigned(hbuf, havail, &hpos, &hcnt) || hcnt == 0 || hcnt > OS_EH_MAX_FH4_ENTRIES) {
          osFail(diag, OS_E_UNWIND_RANGE, (uint32_t)tb->disp_handler_array, hcnt, "FH4 invalid HandlerMap4");
          goto fail;
        }
        tb->handlers = (OsFh4Handler *)calloc(hcnt, sizeof(OsFh4Handler));
        if (!tb->handlers) goto fail;
        tb->nhandlers = hcnt;
        for (uint32_t j = 0; j < hcnt; j++) {
          if (hpos >= havail) {
            osFail(diag, OS_E_UNWIND_RANGE, (uint32_t)tb->disp_handler_array, j, "FH4 truncated HandlerMap4[%u]", j);
            goto fail;
          }
          OsFh4Handler *hh = &tb->handlers[j];
          uint8_t hhdr = hbuf[hpos++];
          if (hhdr & OS_FH4_HT_ADJECTIVES) {
            if (!osFh4ReadUnsigned(hbuf, havail, &hpos, &hh->adjectives)) goto fail;
          }
          if (hhdr & OS_FH4_HT_DISP_TYPE) {
            hh->has_type = 1;
            if (!fh4_read_int32(hbuf, havail, &hpos, &hh->disp_type)) goto fail;
            if (hh->disp_type < 0 || (uint32_t)hh->disp_type >= mod->img.image_size) goto fail;
          }
          if (hhdr & OS_FH4_HT_DISP_CATCH_OBJ) {
            hh->has_catch_obj = 1;
            if (!osFh4ReadUnsigned(hbuf, havail, &hpos, &hh->disp_catch_obj)) goto fail;
          }
          if (!fh4_read_int32(hbuf, havail, &hpos, &hh->disp_of_handler)) goto fail;
          if (hh->disp_of_handler <= 0 || (uint32_t)hh->disp_of_handler >= mod->img.image_size) {
            osFail(diag, OS_E_UNWIND_HANDLER, (uint32_t)hh->disp_of_handler, j, "FH4 handler RVA invalid");
            goto fail;
          }
          hh->cont_is_rva = (uint8_t)((hhdr & OS_FH4_HT_CONT_IS_RVA) != 0);
          uint8_t ccnt = (uint8_t)((hhdr & OS_FH4_HT_CONT_MASK) >> OS_FH4_HT_CONT_SHIFT);
          if (ccnt > 2) ccnt = 2;
          hh->cont_count = ccnt;
          for (uint8_t c = 0; c < ccnt; c++) {
            if (hh->cont_is_rva) {
              int32_t r = 0;
              if (!fh4_read_int32(hbuf, havail, &hpos, &r) || r < 0 || (uint32_t)r >= mod->img.image_size) goto fail;
              hh->cont_addr[c] = (uint32_t)r;
            } else {
              if (!osFh4ReadUnsigned(hbuf, havail, &hpos, &hh->cont_addr[c])) goto fail;
            }
          }
        }
      }
    }
  }

  // Decode IPtoStateMap4 (non-separated primary map)
  if (out->disp_ip_to_state_map != 0) {
    if (out->disp_ip_to_state_map < 0) {
      osFail(diag, OS_E_UNWIND_RANGE, (uint64_t)out->disp_ip_to_state_map, 0, "FH4 negative dispIPtoStateMap");
      goto fail;
    }
    uint32_t map_rva = (uint32_t)out->disp_ip_to_state_map;
    if (hdr & OS_FH4_IS_SEPARATED) {
      // Separated map table: count, then (dispFunc, dispIP2State) pairs; pick matching func_begin_rva
      size_t savail = 0;
      const uint8_t *sbuf = eh_image_slice(mod, map_rva, &savail);
      size_t spos = 0;
      uint32_t scnt = 0;
      if (!sbuf || !osFh4ReadUnsigned(sbuf, savail, &spos, &scnt) || scnt == 0 || scnt > OS_EH_MAX_FH4_ENTRIES) {
        goto fail;
      }
      int found_seg = 0;
      for (uint32_t i = 0; i < scnt; i++) {
        int32_t fdisp = 0, mdisp = 0;
        if (!fh4_read_int32(sbuf, savail, &spos, &fdisp) || !fh4_read_int32(sbuf, savail, &spos, &mdisp)) goto fail;
        if ((uint32_t)fdisp == func_begin_rva || i == 0) {
          if (mdisp < 0) goto fail;
          map_rva = (uint32_t)mdisp;
          found_seg = 1;
          if ((uint32_t)fdisp == func_begin_rva) break;
        }
      }
      if (!found_seg) goto fail;
    }

    size_t iavail = 0;
    const uint8_t *ibuf = eh_image_slice(mod, map_rva, &iavail);
    size_t ipos = 0;
    uint32_t icnt = 0;
    if (!ibuf || !osFh4ReadUnsigned(ibuf, iavail, &ipos, &icnt) || icnt > OS_EH_MAX_FH4_ENTRIES) {
      osFail(diag, OS_E_UNWIND_RANGE, map_rva, icnt, "FH4 invalid IPtoStateMap4");
      goto fail;
    }
    if (icnt > 0) {
      out->ip_states = (OsFh4IpState *)calloc(icnt, sizeof(OsFh4IpState));
      if (!out->ip_states) goto fail;
      out->nip_states = icnt;
      uint32_t running_rva = func_begin_rva;
      for (uint32_t i = 0; i < icnt; i++) {
        uint32_t delta = 0, raw_state = 0;
        if (!osFh4ReadUnsigned(ibuf, iavail, &ipos, &delta) ||
            !osFh4ReadUnsigned(ibuf, iavail, &ipos, &raw_state)) {
          osFail(diag, OS_E_UNWIND_RANGE, map_rva, i, "FH4 truncated IPtoStateMap4[%u]", i);
          goto fail;
        }
        running_rva += delta;
        out->ip_states[i].rva = running_rva;
        out->ip_states[i].state = (int32_t)raw_state - 1;
      }
    }
  }

  return 1;

fail:
  osFh4Free(out);
  return 0;
}

static int32_t fh4_state_for_rva(const OsFh4FuncInfo *fi, uint32_t rva) {
  int32_t st = -1;
  for (uint32_t i = 0; i < fi->nip_states; i++) {
    if (rva < fi->ip_states[i].rva) break;
    st = fi->ip_states[i].state;
  }
  return st;
}

static void fh4_unwind_states(OsEhRuntime *rt, const OsFh4FuncInfo *fi, uint64_t image_base,
                              uint64_t establisher_frame, int32_t cur_state, int32_t target_state) {
  uint32_t steps = 0;
  while (cur_state > target_state && cur_state >= 0 && (uint32_t)cur_state < fi->nunwind) {
    if (++steps > fi->nunwind + 1) break; // Cycle guard
    const OsFh4UnwindEntry *e = &fi->unwind_map[cur_state];
    int32_t next_state = (e->next_offset > 0) ? (cur_state - e->next_offset) : -1;

    if (rt->cbs.call_dtor && e->type != OS_FH4_UW_NOUW && e->action_rva != 0) {
      uint64_t action_va = image_base + (uint32_t)e->action_rva;
      if (e->type == OS_FH4_UW_DTOR_OBJ) {
        uint64_t obj_va = establisher_frame + e->object_off;
        rt->cbs.call_dtor(rt->cbs.user_ctx, action_va, obj_va, establisher_frame, 1);
      } else if (e->type == OS_FH4_UW_DTOR_PTROBJ) {
        uint64_t ptr_slot = establisher_frame + e->object_off;
        uint64_t obj_va = 0;
        if (eh_guest_read(&rt->space->mem, ptr_slot, &obj_va, 8) == 0) {
          rt->cbs.call_dtor(rt->cbs.user_ctx, action_va, obj_va, establisher_frame, 1);
        }
      } else if (e->type == OS_FH4_UW_RVA) {
        rt->cbs.call_dtor(rt->cbs.user_ctx, action_va, 0, establisher_frame, 0);
      }
    }

    if (next_state >= cur_state) break; // Prevent non-decreasing loop
    cur_state = next_state;
  }
}

// Match thrown C++ exception against a catch handler's TypeDescriptor.
static int eh_match_cxx_type(const OsSpace *space, uint64_t catch_image_base, int32_t catch_disp_type,
                             uint32_t catch_adjectives, uint64_t exc_obj_va, uint64_t throw_info_va,
                             uint64_t throw_image_base, uint64_t *adjusted_obj_out,
                             uint32_t *copy_size_out) {
  if (adjusted_obj_out) *adjusted_obj_out = exc_obj_va;
  if (copy_size_out) *copy_size_out = 0;

  // Catch-all (...) matches any C++ exception.
  if (catch_disp_type == 0) return 1;

  char catch_name[OS_EH_MAX_TYPE_NAME];
  if (eh_read_cstr(space, catch_image_base + (uint32_t)catch_disp_type + 16ull,
                   catch_name, sizeof(catch_name)) != 0) {
    return 0;
  }
  if (catch_name[0] == '\0') return 1; // Empty type name => catch-all

  uint8_t ti_buf[16];
  if (eh_guest_read(&space->mem, throw_info_va, ti_buf, sizeof(ti_buf)) != 0) return 0;
  uint32_t ti_attrs = eh_rd32(ti_buf + 0);
  int32_t cta_rva = eh_rdi32(ti_buf + 12);
  if (cta_rva <= 0) return 0;

  if ((ti_attrs & OS_TI_IS_CONST) && !(catch_adjectives & OS_HT_IS_CONST) && (catch_adjectives & OS_HT_IS_REFERENCE)) {
    return 0;
  }
  if ((ti_attrs & OS_TI_IS_VOLATILE) && !(catch_adjectives & OS_HT_IS_VOLATILE) && (catch_adjectives & OS_HT_IS_REFERENCE)) {
    return 0;
  }

  uint64_t cta_va = throw_image_base + (uint32_t)cta_rva;
  int32_t ntypes = 0;
  if (eh_guest_read(&space->mem, cta_va, &ntypes, 4) != 0) return 0;
  if (ntypes <= 0 || ntypes > OS_EH_MAX_CATCHABLE) return 0;

  for (int32_t i = 0; i < ntypes; i++) {
    int32_t ct_rva = 0;
    if (eh_guest_read(&space->mem, cta_va + 4ull + (uint64_t)i * 4ull, &ct_rva, 4) != 0) return 0;
    if (ct_rva <= 0) continue;

    uint8_t ct_buf[28];
    if (eh_guest_read(&space->mem, throw_image_base + (uint32_t)ct_rva, ct_buf, sizeof(ct_buf)) != 0) continue;
    int32_t ptype_rva = eh_rdi32(ct_buf + 4);
    int32_t mdisp = eh_rdi32(ct_buf + 8);
    int32_t size_or_off = eh_rdi32(ct_buf + 20);
    if (ptype_rva <= 0) continue;

    char thrown_name[OS_EH_MAX_TYPE_NAME];
    if (eh_read_cstr(space, throw_image_base + (uint32_t)ptype_rva + 16ull,
                     thrown_name, sizeof(thrown_name)) != 0) {
      continue;
    }

    if (osEhStdTypeInfoCompare(catch_name, thrown_name) == 0) {
      if (adjusted_obj_out) *adjusted_obj_out = (uint64_t)((int64_t)exc_obj_va + mdisp);
      if (copy_size_out && size_or_off > 0) *copy_size_out = (uint32_t)size_or_off;
      return 1;
    }
  }
  return 0;
}

static void eh_copy_catch_object(const OsSpace *space, uint64_t establisher_frame,
                                 uint32_t disp_catch_obj, uint32_t adjectives,
                                 uint64_t adjusted_obj_va, uint32_t copy_size) {
  if (!space || disp_catch_obj == 0 || adjusted_obj_va == 0) return;
  uint64_t dst_va = establisher_frame + disp_catch_obj;
  if (adjectives & OS_HT_IS_REFERENCE) {
    (void)eh_guest_write(&space->mem, dst_va, &adjusted_obj_va, 8);
  } else if (copy_size > 0 && copy_size <= 4096) {
    uint8_t tmp[4096];
    if (eh_guest_read(&space->mem, adjusted_obj_va, tmp, copy_size) == 0) {
      (void)eh_guest_write(&space->mem, dst_va, tmp, copy_size);
    }
  } else {
    (void)eh_guest_write(&space->mem, dst_va, &adjusted_obj_va, 8);
  }
}

OsExceptionDisposition osCxxFrameHandler4(OsEhRuntime *rt, OsExceptionRecord *exc_rec,
                                          uint64_t establisher_frame, OsX64Context *ctx,
                                          OsDispatcherContext *dc) {
  if (!rt || !exc_rec || !ctx || !dc) return OS_DISP_CONTINUE_SEARCH;
  if (dc->ControlPc < dc->ImageBase || dc->HandlerData < dc->ImageBase) return OS_DISP_CONTINUE_SEARCH;

  // HandlerData points to a 4-byte RVA pointing to the compressed FuncInfo4 stream.
  uint32_t fi_rva = 0;
  if (eh_guest_read(&rt->space->mem, dc->HandlerData, &fi_rva, 4) != 0) {
    return OS_DISP_CONTINUE_SEARCH;
  }

  OsFh4FuncInfo fi;
  OsDiag diag = {0};
  if (!osFh4Decode(rt->space, dc->ImageBase, dc->FunctionEntry.begin, fi_rva, &fi, &diag)) {
    return OS_DISP_CONTINUE_SEARCH;
  }

  uint32_t control_rva = (uint32_t)(dc->ControlPc - dc->ImageBase);
  int32_t cur_state = fh4_state_for_rva(&fi, control_rva);

  if ((exc_rec->ExceptionFlags & OS_EXCEPTION_UNWIND) != 0) {
    // The frame of a catch block that this very handler has found: it destroys the objects of the try block itself, right after the unwind and down
    // to the right state. Doing it here too would destroy each of them twice.
    if ((exc_rec->ExceptionFlags & OS_EXCEPTION_TARGET_UNWIND) != 0 && tls_catch_frame == establisher_frame) {
      osFh4Free(&fi);
      return OS_DISP_CONTINUE_SEARCH;
    }
    // Phase 2 unwind of this frame's local C++ objects.
    int32_t target_state = -1;
    if ((exc_rec->ExceptionFlags & OS_EXCEPTION_TARGET_UNWIND) != 0 && dc->TargetIp >= dc->ImageBase) {
      target_state = fh4_state_for_rva(&fi, (uint32_t)(dc->TargetIp - dc->ImageBase));
    }
    fh4_unwind_states(rt, &fi, dc->ImageBase, establisher_frame, cur_state, target_state);
    osFh4Free(&fi);
    return OS_DISP_CONTINUE_SEARCH;
  }

  // Phase 1: Match C++ exception (0xE06D7363) against TryBlockMap4.
  if (exc_rec->ExceptionCode != OS_EH_EXCEPTION_NUMBER || exc_rec->NumberParameters < 3) {
    osFh4Free(&fi);
    return OS_DISP_CONTINUE_SEARCH;
  }

  uint64_t exc_obj_va = exc_rec->ExceptionInformation[1];
  uint64_t throw_info_va = exc_rec->ExceptionInformation[2];
  uint64_t throw_base = (exc_rec->NumberParameters >= 4) ? exc_rec->ExceptionInformation[3] : dc->ImageBase;

  for (uint32_t i = 0; i < fi.ntry; i++) {
    const OsFh4TryBlock *tb = &fi.try_blocks[i];
    if (cur_state < (int32_t)tb->try_low || cur_state > (int32_t)tb->try_high) continue;

    for (uint32_t j = 0; j < tb->nhandlers; j++) {
      const OsFh4Handler *hh = &tb->handlers[j];
      uint64_t adj_obj = exc_obj_va;
      uint32_t copy_sz = 0;
      if (!eh_match_cxx_type(rt->space, dc->ImageBase, hh->has_type ? hh->disp_type : 0,
                             hh->adjectives, exc_obj_va, throw_info_va, throw_base,
                             &adj_obj, &copy_sz)) {
        continue;
      }

      // Match found. Phase 2: unwind inner frames first up to `establisher_frame`.
      uint64_t cont_ip = 0;
      if (hh->cont_count > 0) {
        cont_ip = hh->cont_is_rva
                      ? (dc->ImageBase + hh->cont_addr[0])
                      : (dc->ImageBase + dc->FunctionEntry.begin + hh->cont_addr[0]);
      }

      const uint64_t prev_catch_frame = tls_catch_frame;   // a destructor on the way may throw and catch for itself
      tls_catch_frame = establisher_frame;
      OsEhDispatchStatus st = osRtlUnwindEx(rt, establisher_frame, cont_ip,
                                            exc_rec, 0, ctx, &diag);
      tls_catch_frame = prev_catch_frame;
      atomic_fetch_add(&g_eh_fh4, 1);

      // Unwind local objects inside the try block [cur_state .. try_low-1] in inner-to-outer order.
      fh4_unwind_states(rt, &fi, dc->ImageBase, establisher_frame, cur_state, (int32_t)tb->try_low - 1);

      // Copy/bind catch object into catch frame slot.
      if (hh->has_catch_obj) {
        eh_copy_catch_object(rt->space, establisher_frame, hh->disp_catch_obj,
                             hh->adjectives, adj_obj, copy_sz);
      }

      // Track current exception for __current_exception / __current_exception_context.
      void *prev_exc = tls_cur_exc_ptr;
      void *prev_ctx = tls_cur_exc_ctx;
      tls_cur_exc_ptr = exc_rec;
      tls_cur_exc_ctx = ctx;

      uint64_t handler_va = dc->ImageBase + (uint32_t)hh->disp_of_handler;
      if (rt->cbs.call_catch) {
        uint64_t ret_ip = rt->cbs.call_catch(rt->cbs.user_ctx, handler_va, establisher_frame, adj_obj);
        if (ret_ip != 0) cont_ip = ret_ip;
      } else if (cont_ip == 0) {
        cont_ip = handler_va;
      }

      tls_cur_exc_ptr = prev_exc;
      tls_cur_exc_ctx = prev_ctx;

      ctx->rip = cont_ip;
      dc->CatchReturnIp = cont_ip;
      tls_unwind_complete = 1;
      tls_unwind_status = (st == OS_EH_DISPATCH_HANDLED) ? OS_EH_DISPATCH_HANDLED : st;
      osFh4Free(&fi);
      return OS_DISP_CONTINUE_EXECUTION;
    }
  }

  osFh4Free(&fi);
  return OS_DISP_CONTINUE_SEARCH;
}

// FH3 (MSVC __CxxFrameHandler3)
typedef struct {
  uint32_t magic_and_bbt;
  int32_t max_state;
  int32_t disp_unwind_map;
  uint32_t ntry_blocks;
  int32_t disp_try_block_map;
  uint32_t nip_map_entries;
  int32_t disp_ip_to_state_map;
  int32_t disp_uw_help;
  int32_t disp_es_type_list;
  int32_t eh_flags;
} OsFh3FuncInfo;

static int fh3_read_funcinfo(const OsSpace *space, uint64_t image_base, uint32_t fi_rva, OsFh3FuncInfo *out) {
  OsModule *mod = osModuleAt(space, image_base);
  if (!mod || mod->base != image_base) return 0;
  size_t avail = 0;
  const uint8_t *p = eh_image_slice(mod, fi_rva, &avail);
  if (!p || avail < 36) return 0;
  out->magic_and_bbt = eh_rd32(p + 0);
  uint32_t magic = out->magic_and_bbt & 0x1FFFFFFFu;
  if (magic != OS_EH_MAGIC_NUMBER1 && magic != OS_EH_MAGIC_NUMBER2 && magic != OS_EH_MAGIC_NUMBER3) return 0;
  out->max_state = eh_rdi32(p + 4);
  out->disp_unwind_map = eh_rdi32(p + 8);
  out->ntry_blocks = eh_rd32(p + 12);
  out->disp_try_block_map = eh_rdi32(p + 16);
  out->nip_map_entries = eh_rd32(p + 20);
  out->disp_ip_to_state_map = eh_rdi32(p + 24);
  out->disp_uw_help = eh_rdi32(p + 28);
  out->disp_es_type_list = eh_rdi32(p + 32);
  out->eh_flags = (avail >= 40) ? eh_rdi32(p + 36) : 0;
  if (out->max_state < 0 || out->max_state > OS_EH_MAX_FH4_ENTRIES ||
      out->ntry_blocks > OS_EH_MAX_FH4_ENTRIES || out->nip_map_entries > OS_EH_MAX_FH4_ENTRIES) {
    return 0;
  }
  return 1;
}

static int32_t fh3_state_for_rva(const OsSpace *space, uint64_t image_base, const OsFh3FuncInfo *fi, uint32_t rva) {
  if (fi->nip_map_entries == 0 || fi->disp_ip_to_state_map <= 0) return -1;
  OsModule *mod = osModuleAt(space, image_base);
  if (!mod) return -1;
  size_t avail = 0;
  const uint8_t *p = eh_image_slice(mod, (uint32_t)fi->disp_ip_to_state_map, &avail);
  if (!p || (uint64_t)fi->nip_map_entries * 8ull > avail) return -1;
  int32_t st = -1;
  for (uint32_t i = 0; i < fi->nip_map_entries; i++) {
    uint32_t ip = eh_rd32(p + (size_t)i * 8 + 0);
    int32_t s = eh_rdi32(p + (size_t)i * 8 + 4);
    if (rva < ip) break;
    st = s;
  }
  return st;
}

static void fh3_unwind_states(OsEhRuntime *rt, const OsFh3FuncInfo *fi, uint64_t image_base,
                              uint64_t establisher_frame, int32_t cur_state, int32_t target_state) {
  if (fi->max_state <= 0 || fi->disp_unwind_map <= 0) return;
  OsModule *mod = osModuleAt(rt->space, image_base);
  if (!mod) return;
  size_t avail = 0;
  const uint8_t *p = eh_image_slice(mod, (uint32_t)fi->disp_unwind_map, &avail);
  if (!p || (uint64_t)fi->max_state * 8ull > avail) return;

  uint32_t steps = 0;
  while (cur_state > target_state && cur_state >= 0 && cur_state < fi->max_state) {
    if (++steps > (uint32_t)fi->max_state + 1) break;
    int32_t to_state = eh_rdi32(p + (size_t)cur_state * 8 + 0);
    int32_t action = eh_rdi32(p + (size_t)cur_state * 8 + 4);
    if (action > 0 && (uint32_t)action < mod->img.image_size && rt->cbs.call_dtor) {
      rt->cbs.call_dtor(rt->cbs.user_ctx, image_base + (uint32_t)action, 0, establisher_frame, 0);
    }
    if (to_state >= cur_state) break;
    cur_state = to_state;
  }
}

OsExceptionDisposition osCxxFrameHandler3(OsEhRuntime *rt, OsExceptionRecord *exc_rec,
                                          uint64_t establisher_frame, OsX64Context *ctx,
                                          OsDispatcherContext *dc) {
  if (!rt || !exc_rec || !ctx || !dc) return OS_DISP_CONTINUE_SEARCH;
  if (dc->ControlPc < dc->ImageBase || dc->HandlerData < dc->ImageBase) return OS_DISP_CONTINUE_SEARCH;

  uint32_t fi_rva = 0;
  if (eh_guest_read(&rt->space->mem, dc->HandlerData, &fi_rva, 4) != 0) return OS_DISP_CONTINUE_SEARCH;

  OsFh3FuncInfo fi;
  if (!fh3_read_funcinfo(rt->space, dc->ImageBase, fi_rva, &fi)) return OS_DISP_CONTINUE_SEARCH;

  uint32_t control_rva = (uint32_t)(dc->ControlPc - dc->ImageBase);
  int32_t cur_state = fh3_state_for_rva(rt->space, dc->ImageBase, &fi, control_rva);

  if ((exc_rec->ExceptionFlags & OS_EXCEPTION_UNWIND) != 0) {
    int32_t target_state = -1;
    if ((exc_rec->ExceptionFlags & OS_EXCEPTION_TARGET_UNWIND) != 0 && dc->TargetIp >= dc->ImageBase) {
      target_state = fh3_state_for_rva(rt->space, dc->ImageBase, &fi, (uint32_t)(dc->TargetIp - dc->ImageBase));
    }
    fh3_unwind_states(rt, &fi, dc->ImageBase, establisher_frame, cur_state, target_state);
    return OS_DISP_CONTINUE_SEARCH;
  }

  if (exc_rec->ExceptionCode != OS_EH_EXCEPTION_NUMBER || exc_rec->NumberParameters < 3) {
    return OS_DISP_CONTINUE_SEARCH;
  }

  OsModule *mod = osModuleAt(rt->space, dc->ImageBase);
  if (!mod || fi.ntry_blocks == 0 || fi.disp_try_block_map <= 0) return OS_DISP_CONTINUE_SEARCH;

  size_t tavail = 0;
  const uint8_t *tbuf = eh_image_slice(mod, (uint32_t)fi.disp_try_block_map, &tavail);
  if (!tbuf || (uint64_t)fi.ntry_blocks * 20ull > tavail) return OS_DISP_CONTINUE_SEARCH;

  uint64_t exc_obj_va = exc_rec->ExceptionInformation[1];
  uint64_t throw_info_va = exc_rec->ExceptionInformation[2];
  uint64_t throw_base = (exc_rec->NumberParameters >= 4) ? exc_rec->ExceptionInformation[3] : dc->ImageBase;

  for (uint32_t i = 0; i < fi.ntry_blocks; i++) {
    const uint8_t *tb = tbuf + (size_t)i * 20;
    int32_t try_low = eh_rdi32(tb + 0);
    int32_t try_high = eh_rdi32(tb + 4);
    int32_t ncatches = eh_rdi32(tb + 12);
    int32_t disp_handlers = eh_rdi32(tb + 16);
    if (cur_state < try_low || cur_state > try_high) continue;
    if (ncatches <= 0 || ncatches > OS_EH_MAX_FH4_ENTRIES || disp_handlers <= 0) continue;

    size_t havail = 0;
    const uint8_t *hbuf = eh_image_slice(mod, (uint32_t)disp_handlers, &havail);
    if (!hbuf || (uint64_t)ncatches * 20ull > havail) continue;

    for (int32_t j = 0; j < ncatches; j++) {
      const uint8_t *hh = hbuf + (size_t)j * 20;
      uint32_t adjectives = eh_rd32(hh + 0);
      int32_t disp_type = eh_rdi32(hh + 4);
      uint32_t disp_catch_obj = eh_rd32(hh + 8);
      int32_t disp_handler = eh_rdi32(hh + 12);
      if (disp_handler <= 0 || (uint32_t)disp_handler >= mod->img.image_size) continue;

      uint64_t adj_obj = exc_obj_va;
      uint32_t copy_sz = 0;
      if (!eh_match_cxx_type(rt->space, dc->ImageBase, disp_type, adjectives,
                             exc_obj_va, throw_info_va, throw_base, &adj_obj, &copy_sz)) {
        continue;
      }

      OsDiag diag = {0};
      uint64_t handler_va = dc->ImageBase + (uint32_t)disp_handler;
      OsEhDispatchStatus st = osRtlUnwindEx(rt, establisher_frame, handler_va, exc_rec, 0, ctx, &diag);
      fh3_unwind_states(rt, &fi, dc->ImageBase, establisher_frame, cur_state, try_low - 1);
      eh_copy_catch_object(rt->space, establisher_frame, disp_catch_obj, adjectives, adj_obj, copy_sz);

      uint64_t cont_ip = handler_va;
      if (rt->cbs.call_catch) {
        uint64_t ret_ip = rt->cbs.call_catch(rt->cbs.user_ctx, handler_va, establisher_frame, adj_obj);
        if (ret_ip != 0) cont_ip = ret_ip;
      }
      ctx->rip = cont_ip;
      dc->CatchReturnIp = cont_ip;
      tls_unwind_complete = 1;
      tls_unwind_status = st;
      return OS_DISP_CONTINUE_EXECUTION;
    }
  }
  return OS_DISP_CONTINUE_SEARCH;
}

// Personality Dispatcher
static OsExceptionDisposition eh_invoke_personality(OsEhRuntime *rt, uint64_t handler_va,
                                                    OsExceptionRecord *exc_rec,
                                                    uint64_t establisher_frame,
                                                    OsX64Context *ctx,
                                                    OsDispatcherContext *dc) {
  if (handler_va != 0 && handler_va == rt->va_c_specific) {
    return osCSpecificHandler(rt, exc_rec, establisher_frame, ctx, dc);
  }
  if (handler_va != 0 && handler_va == rt->va_cxx_fh4) {
    return osCxxFrameHandler4(rt, exc_rec, establisher_frame, ctx, dc);
  }
  if (handler_va != 0 && handler_va == rt->va_cxx_fh3) {
    return osCxxFrameHandler3(rt, exc_rec, establisher_frame, ctx, dc);
  }
  if (rt->cbs.call_custom_personality) {
    return rt->cbs.call_custom_personality(rt, exc_rec, establisher_frame, ctx, dc);
  }
  return OS_DISP_CONTINUE_SEARCH;
}

// Phase 2 Unwinder: RtlUnwindEx
OsEhDispatchStatus osRtlUnwindEx(OsEhRuntime *rt, uint64_t target_frame, uint64_t target_ip,
                                 OsExceptionRecord *exc_rec, uint64_t return_value,
                                 OsX64Context *ctx, OsDiag *diag) {
  if (!rt || !ctx) return OS_EH_DISPATCH_ERROR;

  OsExceptionRecord local_rec;
  if (!exc_rec) {
    memset(&local_rec, 0, sizeof(local_rec));
    local_rec.ExceptionCode = OS_STATUS_UNWIND_CONSOLIDATE;
    local_rec.ExceptionAddress = ctx->rip;
    exc_rec = &local_rec;
  }

  uint32_t saved_flags = exc_rec->ExceptionFlags;
  exc_rec->ExceptionFlags |= OS_EXCEPTION_UNWINDING;
  if (target_frame == 0) exc_rec->ExceptionFlags |= OS_EXCEPTION_EXIT_UNWIND;

  OsX64Context cur_ctx = *ctx;

  for (int depth = 0; depth < OS_EH_MAX_FRAMES; depth++) {
    uint64_t control_pc = cur_ctx.rip;
    OsX64Context next_ctx = cur_ctx;
    OsUnwindResult uw;
    memset(&uw, 0, sizeof(uw));

    OsErr e = osSehUnwind(rt->space, &next_ctx, &uw, diag);
    if (e != OS_OK) {
      exc_rec->ExceptionFlags = saved_flags;
      return OS_EH_DISPATCH_ERROR;
    }

    int is_target = (target_frame != 0 && uw.establisher == target_frame);
    if (is_target) {
      exc_rec->ExceptionFlags |= OS_EXCEPTION_TARGET_UNWIND;
    }

    if (!uw.leaf && !uw.epilog && (uw.flags & UNW_FLAG_UHANDLER) != 0) {
      OsModule *mod = (uw.module < rt->space->nmodules) ? rt->space->module[uw.module] : NULL;
      if (mod && uw.handler_rva != 0) {
        OsDispatcherContext dc;
        memset(&dc, 0, sizeof(dc));
        dc.ControlPc = control_pc;
        dc.ImageBase = mod->base;
        dc.FunctionEntry = uw.fn;
        dc.EstablisherFrame = uw.establisher;
        dc.TargetIp = target_ip;
        dc.ContextRecord = &cur_ctx;
        dc.LanguageHandler = mod->base + uw.handler_rva;
        dc.HandlerData = uw.handler_data_rva ? (mod->base + uw.handler_data_rva) : 0;
        dc.ScopeIndex = 0;

        OsExceptionDisposition disp = eh_invoke_personality(rt, dc.LanguageHandler, exc_rec,
                                                            uw.establisher, &cur_ctx, &dc);
        if (disp == OS_DISP_COLLIDED_UNWIND) {
          // Collided unwind: adopt the updated target and continue unwinding.
          exc_rec->ExceptionFlags |= OS_EXCEPTION_COLLIDED_UNWIND;
          target_frame = dc.EstablisherFrame;
          target_ip = dc.TargetIp;
          if (dc.ContextRecord && dc.ContextRecord != &cur_ctx) {
            cur_ctx = *dc.ContextRecord;
          }
          continue;
        }
      }
    }

    if (is_target) {
      // Target frame reached: preserve target frame's RSP/RBP/nonvolatiles in `cur_ctx`,
      // redirect RIP to `target_ip` and RAX to `return_value`.
      cur_ctx.rip = target_ip;
      cur_ctx.gpr[OS_RAX] = return_value;
      *ctx = cur_ctx;
      exc_rec->ExceptionFlags = saved_flags;
      return OS_EH_DISPATCH_HANDLED;
    }

    if (next_ctx.rip == 0) break;
    cur_ctx = next_ctx;
  }

  exc_rec->ExceptionFlags = saved_flags;
  if (target_frame == 0) {
    *ctx = cur_ctx;
    return OS_EH_DISPATCH_HANDLED;
  }
  osFail(diag, OS_E_SEH_STACK, target_frame, 0, "RtlUnwindEx: target frame 0x%llx not found",
         (unsigned long long)target_frame);
  return OS_EH_DISPATCH_ERROR;
}

// Two-Phase SEH Dispatch
OsEhDispatchStatus osEhDispatchException(OsEhRuntime *rt, OsExceptionRecord *exc_rec,
                                         OsX64Context *ctx, OsDiag *diag) {
  if (!rt || !exc_rec || !ctx) return OS_EH_DISPATCH_ERROR;

  OsExceptionPointers ptrs = { exc_rec, ctx };

  // Step 0: Vectored Exception Handlers (VEH)
  OsVehNode snapshot[OS_EH_MAX_VEH];
  int nveh = 0;
  pthread_mutex_lock(&rt->lock);
  for (OsVehNode *n = rt->veh_head; n && nveh < OS_EH_MAX_VEH; n = n->next) {
    snapshot[nveh++] = *n;
  }
  pthread_mutex_unlock(&rt->lock);

  for (int i = 0; i < nveh; i++) {
    int32_t r = snapshot[i].fn(snapshot[i].ctx, &ptrs);
    if (r == OS_EXCEPTION_CONTINUE_EXECUTION) {
      if (exc_rec->ExceptionFlags & OS_EXCEPTION_NONCONTINUABLE) {
        return OS_EH_DISPATCH_ERROR;
      }
      return OS_EH_DISPATCH_CONTINUE_EXECUTION;
    }
  }

  // Phase 1: Non-mutating frame walk searching for an accepting exception handler.
  OsX64Context scan_ctx = *ctx;
  tls_unwind_complete = 0;
  tls_unwind_status = OS_EH_DISPATCH_UNHANDLED;

  for (int depth = 0; depth < OS_EH_MAX_FRAMES; depth++) {
    uint64_t control_pc = scan_ctx.rip;
    OsUnwindResult uw;
    memset(&uw, 0, sizeof(uw));

    OsErr e = osSehUnwind(rt->space, &scan_ctx, &uw, diag);
    if (e != OS_OK) {
      // Top of stack or outside loaded modules -> stop search, go to UnhandledExceptionFilter.
      break;
    }

    if (!uw.leaf && !uw.epilog && (uw.flags & UNW_FLAG_EHANDLER) != 0) {
      OsModule *mod = (uw.module < rt->space->nmodules) ? rt->space->module[uw.module] : NULL;
      if (mod && uw.handler_rva != 0) {
        OsDispatcherContext dc;
        memset(&dc, 0, sizeof(dc));
        dc.ControlPc = control_pc;
        dc.ImageBase = mod->base;
        dc.FunctionEntry = uw.fn;
        dc.EstablisherFrame = uw.establisher;
        dc.TargetIp = 0;
        dc.ContextRecord = ctx; // Live context (only mutated if Phase 2 unwind runs or filter requests continue)
        dc.LanguageHandler = mod->base + uw.handler_rva;
        dc.HandlerData = uw.handler_data_rva ? (mod->base + uw.handler_data_rva) : 0;
        dc.ScopeIndex = 0;

        OsExceptionDisposition disp = eh_invoke_personality(rt, dc.LanguageHandler, exc_rec,
                                                            uw.establisher, ctx, &dc);
        if (tls_unwind_complete) {
          return tls_unwind_status;
        }
        if (disp == OS_DISP_CONTINUE_EXECUTION) {
          if (exc_rec->ExceptionFlags & OS_EXCEPTION_NONCONTINUABLE) {
            return OS_EH_DISPATCH_ERROR;
          }
          return OS_EH_DISPATCH_CONTINUE_EXECUTION;
        }
      }
    }

    if (scan_ctx.rip == 0) break;
  }

  // No frame handler accepted: invoke UnhandledExceptionFilter.
  int32_t uf = osEhUnhandledExceptionFilter(rt, &ptrs);
  if (uf == OS_EXCEPTION_CONTINUE_EXECUTION) {
    if (exc_rec->ExceptionFlags & OS_EXCEPTION_NONCONTINUABLE) {
      return OS_EH_DISPATCH_ERROR;
    }
    return OS_EH_DISPATCH_CONTINUE_EXECUTION;
  }
  return OS_EH_DISPATCH_UNHANDLED;
}

OsEhDispatchStatus osEhRaiseException(OsEhRuntime *rt, uint32_t code, uint32_t flags,
                                      uint32_t nparams, const uint64_t *params,
                                      OsX64Context *ctx, OsDiag *diag) {
  if (!rt || !ctx) return OS_EH_DISPATCH_ERROR;
  OsExceptionRecord rec;
  memset(&rec, 0, sizeof(rec));
  rec.ExceptionCode = code;
  rec.ExceptionFlags = flags & OS_EXCEPTION_NONCONTINUABLE;
  rec.ExceptionAddress = ctx->rip;
  if (nparams > OS_EXCEPTION_MAXIMUM_PARAMETERS) nparams = OS_EXCEPTION_MAXIMUM_PARAMETERS;
  rec.NumberParameters = nparams;
  if (params && nparams > 0) {
    memcpy(rec.ExceptionInformation, params, (size_t)nparams * sizeof(uint64_t));
  }
  const int cxx = code == OS_EH_EXCEPTION_NUMBER;
  if (cxx) atomic_fetch_add(&g_eh_thrown, 1);
  const OsEhDispatchStatus st = osEhDispatchException(rt, &rec, ctx, diag);
  if (cxx && st == OS_EH_DISPATCH_HANDLED) atomic_fetch_add(&g_eh_caught, 1);
  return st;
}
