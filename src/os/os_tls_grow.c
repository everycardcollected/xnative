// Grows a thread's TLS pointer array and makes the TLS blocks of DLLs loaded late, without invalidating existing slots.

#include "os_eh.h"
#include "os_internal.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

enum {
  OS_TLS_INITIAL_CAP = 64,
  OS_TLS_MAX_THREADS = 256,
  OS_TLS_MAX_ALIGN   = 8192
};

struct OsTlsRegistry {
  pthread_mutex_t lock;
  OsTlsThreadState *threads[OS_TLS_MAX_THREADS];
  uint32_t nthreads;
};

static OsErr tls_guest_read(const OsMemOps *m, uint64_t va, void *dst, uint64_t len, OsDiag *d) {
  if (len == 0) return OS_OK;
  uint64_t bad = 0;
  void *p = m->hostBegin(m->ctx, va, len, OS_R, &bad);
  if (!p) return osFail(d, OS_E_MEM, bad, len, "tls guest read failed at 0x%llx", (unsigned long long)bad);
  memcpy(dst, p, (size_t)len);
  m->hostEnd(m->ctx, va, len);
  return OS_OK;
}

static OsErr tls_guest_write(const OsMemOps *m, uint64_t va, const void *src, uint64_t len, OsDiag *d) {
  if (len == 0) return OS_OK;
  uint64_t bad = 0;
  void *p = m->hostBegin(m->ctx, va, len, OS_W, &bad);
  if (!p) return osFail(d, OS_E_MEM, bad, len, "tls guest write failed at 0x%llx", (unsigned long long)bad);
  if (src) memcpy(p, src, (size_t)len);
  else memset(p, 0, (size_t)len);
  m->hostEnd(m->ctx, va, len);
  return OS_OK;
}

static OsErr tls_alloc_region(OsSpace *s, uint64_t bytes, uint64_t *va_out, OsDiag *d) {
  uint64_t sz = up(bytes, OS_MEM_PAGE);
  const OsMemOps *m = &s->mem;
  int me = m->reserve(m->ctx, 0, sz, OS_MEM_PAGE, OS_MEM_LO, OS_MEM_HI, va_out);
  if (me != 0) {
    return osFail(d, OS_E_PLACEMENT, 0, (uint64_t)me, "tls reserve 0x%llx failed (%d)",
                  (unsigned long long)sz, me);
  }
  me = m->commit(m->ctx, *va_out, sz, OS_R | OS_W);
  if (me != 0) {
    m->release(m->ctx, *va_out, sz);
    return osFail(d, OS_E_MEM, *va_out, (uint64_t)me, "tls commit failed (%d)", me);
  }
  OsErr e = tls_guest_write(m, *va_out, NULL, sz, d);
  if (e != OS_OK) {
    m->release(m->ctx, *va_out, sz);
    return e;
  }
  return OS_OK;
}

static int tls_record_alloc(OsTlsThreadState *ts, uint64_t va, uint64_t bytes) {
  if (ts->nallocs == ts->alloc_cap) {
    uint32_t nc = ts->alloc_cap ? ts->alloc_cap * 2u : 8u;
    OsTlsAlloc *na = (OsTlsAlloc *)realloc(ts->allocs, nc * sizeof(OsTlsAlloc));
    if (!na) return -1;
    ts->allocs = na;
    ts->alloc_cap = nc;
  }
  ts->allocs[ts->nallocs++] = (OsTlsAlloc){ va, bytes };
  return 0;
}

OsTlsRegistry *osTlsRegistryCreate(void) {
  OsTlsRegistry *reg = (OsTlsRegistry *)calloc(1, sizeof(*reg));
  if (!reg) return NULL;
  pthread_mutex_init(&reg->lock, NULL);
  return reg;
}

void osTlsRegistryDestroy(OsTlsRegistry *reg, OsSpace *space) {
  if (!reg) return;
  pthread_mutex_lock(&reg->lock);
  for (uint32_t i = 0; i < reg->nthreads; i++) {
    OsTlsThreadState *ts = reg->threads[i];
    if (!ts) continue;
    if (space) {
      for (uint32_t k = 0; k < ts->nallocs; k++) {
        space->mem.release(space->mem.ctx, ts->allocs[k].va, ts->allocs[k].bytes);
      }
    }
    free(ts->allocs);
    free(ts->slot_va);
    free(ts);
  }
  reg->nthreads = 0;
  pthread_mutex_unlock(&reg->lock);
  pthread_mutex_destroy(&reg->lock);
  free(reg);
}

OsErr osTlsAssignLateModules(OsTlsRegistry *reg, OsSpace *space, OsDiag *diag) {
  if (!space) return osFail(diag, OS_E_ARG, 0, 0, "osTlsAssignLateModules: NULL space");
  if (reg) pthread_mutex_lock(&reg->lock);
  for (uint32_t i = 0; i < space->nmodules; i++) {
    OsModule *m = space->module[i];
    if (!m || !m->tls.present || m->tls_assigned) continue;
    if (space->ntls >= OS_TLS_MAX_SLOTS) {
      if (reg) pthread_mutex_unlock(&reg->lock);
      return osFail(diag, OS_E_TLS_LIMIT, 0, space->ntls, "exceeded %u dynamic TLS slots", OS_TLS_MAX_SLOTS);
    }
    uint32_t idx = space->ntls;
    OsErr e = tls_guest_write(&space->mem, m->base + m->tls.index_rva, &idx, 4, diag);
    if (e != OS_OK) {
      if (reg) pthread_mutex_unlock(&reg->lock);
      return e;
    }
    m->tls_index = idx;
    m->tls_assigned = 1;
    space->ntls++;
  }
  if (reg) pthread_mutex_unlock(&reg->lock);
  return OS_OK;
}

OsErr osTlsThreadRegister(OsTlsRegistry *reg, OsSpace *space, const OsThread *base_thread,
                          uint32_t tid, OsTlsThreadState **out, OsDiag *diag) {
  if (!reg || !space || !base_thread || !out) {
    return osFail(diag, OS_E_ARG, 0, 0, "osTlsThreadRegister: invalid argument");
  }
  *out = NULL;

  OsTlsThreadState *ts = (OsTlsThreadState *)calloc(1, sizeof(*ts));
  if (!ts) return osFail(diag, OS_E_NOMEM, 0, 0, "out of memory");

  ts->base = *base_thread;
  ts->current_vector_va = base_thread->tls_vector;
  ts->vector_cap = OS_TLS_INITIAL_CAP;
  ts->tid = tid;
  ts->active = 1;
  ts->slot_va = (uint64_t *)calloc(ts->vector_cap, sizeof(uint64_t));
  if (!ts->slot_va) {
    free(ts);
    return osFail(diag, OS_E_NOMEM, 0, 0, "out of memory");
  }

  for (uint32_t i = 0; i < OS_MAX_MODULES && i < ts->vector_cap; i++) {
    ts->slot_va[i] = base_thread->tls_block[i];
  }

  pthread_mutex_lock(&reg->lock);
  if (reg->nthreads >= OS_TLS_MAX_THREADS) {
    pthread_mutex_unlock(&reg->lock);
    free(ts->slot_va);
    free(ts);
    return osFail(diag, OS_E_TLS_LIMIT, 0, reg->nthreads, "TLS registry thread limit reached");
  }
  reg->threads[reg->nthreads++] = ts;
  pthread_mutex_unlock(&reg->lock);

  *out = ts;
  return OS_OK;
}

OsErr osTlsThreadUnregister(OsTlsRegistry *reg, OsSpace *space, OsTlsThreadState *ts,
                            int destroy_base, OsDiag *diag) {
  if (!reg || !space || !ts) return osFail(diag, OS_E_ARG, 0, 0, "osTlsThreadUnregister: invalid argument");

  pthread_mutex_lock(&reg->lock);
  for (uint32_t i = 0; i < reg->nthreads; i++) {
    if (reg->threads[i] == ts) {
      reg->threads[i] = reg->threads[--reg->nthreads];
      reg->threads[reg->nthreads] = NULL;
      break;
    }
  }
  pthread_mutex_unlock(&reg->lock);

  for (uint32_t k = 0; k < ts->nallocs; k++) {
    space->mem.release(space->mem.ctx, ts->allocs[k].va, ts->allocs[k].bytes);
  }
  OsErr e = OS_OK;
  if (destroy_base && ts->base.reservation) {
    e = osThreadDestroy(space, &ts->base, diag);
  }
  free(ts->allocs);
  free(ts->slot_va);
  free(ts);
  return e;
}

static OsErr grow_thread_locked(OsSpace *space, OsTlsThreadState *ts, uint32_t min_slots, OsDiag *diag) {
  if (!space || !ts || !ts->active) return OS_OK;

  uint32_t need_slots = space->ntls;
  if (min_slots > need_slots) need_slots = min_slots;
  if (need_slots > OS_TLS_MAX_SLOTS) {
    return osFail(diag, OS_E_TLS_LIMIT, 0, need_slots, "requested TLS slots %u exceeds max %u",
                  need_slots, OS_TLS_MAX_SLOTS);
  }

  // Step 1: If the thread's TLS pointer vector needs expansion, allocate a larger vector, copy ALL existing slot pointers verbatim (existing TLS
  // blocks keep their address), and update TEB+OS_TEB_TLS atomically. The old vector stays alive until thread exit.
  if (need_slots > ts->vector_cap) {
    uint32_t new_cap = ts->vector_cap;
    while (new_cap < need_slots) {
      new_cap *= 2u;
      if (new_cap > OS_TLS_MAX_SLOTS) {
        new_cap = OS_TLS_MAX_SLOTS;
        break;
      }
    }

    uint64_t vec_bytes = up((uint64_t)new_cap * 8ull, OS_MEM_PAGE);
    uint64_t new_vec_va = 0;
    OsErr e = tls_alloc_region(space, vec_bytes, &new_vec_va, diag);
    if (e != OS_OK) return e;

    // Copy existing slots into the new guest TLS pointer array.
    if (ts->vector_cap > 0) {
      e = tls_guest_write(&space->mem, new_vec_va, ts->slot_va, (uint64_t)ts->vector_cap * 8ull, diag);
      if (e != OS_OK) {
        space->mem.release(space->mem.ctx, new_vec_va, vec_bytes);
        return e;
      }
    }

    uint64_t *new_host_slots = (uint64_t *)realloc(ts->slot_va, new_cap * sizeof(uint64_t));
    if (!new_host_slots) {
      space->mem.release(space->mem.ctx, new_vec_va, vec_bytes);
      return osFail(diag, OS_E_NOMEM, 0, new_cap, "out of memory expanding host TLS slots");
    }
    memset(new_host_slots + ts->vector_cap, 0, (new_cap - ts->vector_cap) * sizeof(uint64_t));
    ts->slot_va = new_host_slots;

    if (tls_record_alloc(ts, new_vec_va, vec_bytes) != 0) {
      space->mem.release(space->mem.ctx, new_vec_va, vec_bytes);
      return osFail(diag, OS_E_NOMEM, 0, 0, "out of memory recording TLS alloc");
    }

    // Publish TEB + OS_TEB_TLS (0x58) only after all host metadata allocations succeeded.
    e = tls_guest_write(&space->mem, ts->base.teb + OS_TEB_TLS, &new_vec_va, 8, diag);
    if (e != OS_OK) {
      return e;
    }
    ts->vector_cap = new_cap;
    ts->current_vector_va = new_vec_va;
  }

  // Step 2: Materialize TLS data blocks for any late-loaded modules missing from this thread.
  for (uint32_t i = 0; i < space->nmodules; i++) {
    const OsModule *m = space->module[i];
    if (!m || !m->tls.present || !m->tls_assigned) continue;
    uint32_t idx = m->tls_index;
    if (idx >= ts->vector_cap) continue;
    if (ts->slot_va[idx] != 0) continue; // already there: never touch an existing slot

    uint64_t total = (uint64_t)m->tls.raw_bytes + (uint64_t)m->tls.zero_bytes;
    if (total == 0) total = 16;
    uint32_t align = m->tls.align < 16u ? 16u : m->tls.align;
    if (align > OS_TLS_MAX_ALIGN) {
      return osFail(diag, OS_E_TLS_ALIGN, align, idx, "TLS alignment %u exceeds max", align);
    }

    uint64_t alloc_sz = up(total, OS_MEM_PAGE);
    uint64_t block_va = 0;
    OsErr e = tls_alloc_region(space, alloc_sz, &block_va, diag);
    if (e != OS_OK) return e;

    // Copy relocated TLS template from loaded image into new per-thread block.
    if (m->tls.raw_bytes > 0) {
      uint8_t *tmp = (uint8_t *)malloc(m->tls.raw_bytes);
      if (!tmp) {
        space->mem.release(space->mem.ctx, block_va, alloc_sz);
        return osFail(diag, OS_E_NOMEM, 0, m->tls.raw_bytes, "out of memory copying TLS template");
      }
      e = tls_guest_read(&space->mem, m->base + m->tls.start_rva, tmp, m->tls.raw_bytes, diag);
      if (e == OS_OK) {
        e = tls_guest_write(&space->mem, block_va, tmp, m->tls.raw_bytes, diag);
      }
      free(tmp);
      if (e != OS_OK) {
        space->mem.release(space->mem.ctx, block_va, alloc_sz);
        return e;
      }
    }

    // Write the new block VA into the thread's active TLS vector at slot `idx`.
    e = tls_guest_write(&space->mem, ts->current_vector_va + (uint64_t)idx * 8ull, &block_va, 8, diag);
    if (e != OS_OK) {
      space->mem.release(space->mem.ctx, block_va, alloc_sz);
      return e;
    }

    if (tls_record_alloc(ts, block_va, alloc_sz) != 0) {
      return osFail(diag, OS_E_NOMEM, 0, 0, "out of memory recording TLS block alloc");
    }
    ts->slot_va[idx] = block_va;
    if (idx < OS_MAX_MODULES) ts->base.tls_block[idx] = block_va;
  }

  return OS_OK;
}

OsErr osTlsGrowThread(OsTlsRegistry *reg, OsSpace *space, OsTlsThreadState *ts,
                      uint32_t min_slots, OsDiag *diag) {
  if (!reg || !space || !ts) return osFail(diag, OS_E_ARG, 0, 0, "osTlsGrowThread: invalid argument");
  pthread_mutex_lock(&reg->lock);
  OsErr e = grow_thread_locked(space, ts, min_slots, diag);
  pthread_mutex_unlock(&reg->lock);
  return e;
}

OsErr osTlsGrowAllThreads(OsTlsRegistry *reg, OsSpace *space, uint32_t min_slots, OsDiag *diag) {
  if (!reg || !space) return osFail(diag, OS_E_ARG, 0, 0, "osTlsGrowAllThreads: invalid argument");
  pthread_mutex_lock(&reg->lock);
  OsErr e = OS_OK;
  for (uint32_t i = 0; i < reg->nthreads; i++) {
    e = grow_thread_locked(space, reg->threads[i], min_slots, diag);
    if (e != OS_OK) break;
  }
  pthread_mutex_unlock(&reg->lock);
  return e;
}

uint64_t osTlsGetSlotVa(OsTlsRegistry *reg, const OsTlsThreadState *ts, uint32_t tls_index) {
  if (!reg || !ts) return 0;
  pthread_mutex_lock(&reg->lock);
  uint64_t va = (tls_index < ts->vector_cap) ? ts->slot_va[tls_index] : 0;
  pthread_mutex_unlock(&reg->lock);
  return va;
}
