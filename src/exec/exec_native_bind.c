#include "exec_native_bind.h"
#include "xn_hunt.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "xn_heavy_on.h"

static inline uint32_t v2VclsHost(uint32_t word1) {
  uint32_t f = (word1 >> 20) & 0x1ffu;
  uint32_t sh0 = (f - 1u < 63u) ? (f - 1u) : 63u;
  uint32_t sh1 = (f - 69u < 7u) ? (f - 69u) : 7u;
  uint32_t b0 = (uint32_t)(0x5041010008140820ull >> sh0) & 3u;
  uint32_t b1 = (0x92u >> sh1) & 3u;
  uint32_t b = (f - 1u < 63u) ? b0 : ((f - 69u < 8u) ? b1 : 0u);
  return (b >> 1) | ((b & 1u) << 1);
}

static inline int rangesOverlap(uint64_t a0, uint64_t an, uint64_t b0, uint64_t bn) {
  if (!an || !bn) return 0;
  uint64_t a1 = (UINT64_MAX - a0 < an) ? UINT64_MAX : (a0 + an);
  uint64_t b1 = (UINT64_MAX - b0 < bn) ? UINT64_MAX : (b0 + bn);
  return a0 < b1 && b0 < a1;
}

static int dirtyOverlaps(const ExecNbDirtyTracker *dt, uint64_t ended_ticket,
                         uint64_t va, uint64_t bytes) {
  if (!dt || !bytes) return 0;
  if (dt->overflow_ticket > ended_ticket) return 1;
  // A descriptor wholly inside a page cannot overlap an unretired
  // write if both conservative upper bounds have retired. Split reads
  // and all possible hits still use the original range test below.
  if (bytes <= MEM_PAGE - va % MEM_PAGE && dt->wide_ticket <= ended_ticket &&
      dt->page_ticket[(va / MEM_PAGE) % EXEC_NB_DIRTY_BUCKETS] <= ended_ticket)
    return 0;
  for (uint32_t i = 0; i < dt->count; i++) {
    if (dt->ring[i].ticket <= ended_ticket) continue;
    if (rangesOverlap(dt->ring[i].va, dt->ring[i].bytes, va, bytes)) return 1;
  }
  return 0;
}

// The read is refused. Was that only for conversions? The tracker belongs to the thread that binds.
static int refused(const ExecNbDirtyTracker *dt, uint64_t ended_ticket, uint64_t va, uint64_t bytes) {
  uint32_t back = 1;
  if (dt->overflow_ticket > ended_ticket) back = dt->overflow_back;
  else for (uint32_t i = 0; i < dt->count && back; i++)
    if (dt->ring[i].ticket > ended_ticket && rangesOverlap(dt->ring[i].va, dt->ring[i].bytes, va, bytes)) back = dt->ring[i].back;
  if (back) ((ExecNbDirtyTracker *)dt)->by_back = 1;
  return 0;
}

int execNbRangeDirty(const ExecNbDirtyTracker *dt, uint64_t ended_ticket, uint64_t va, uint64_t bytes) {
  return dirtyOverlaps(dt, ended_ticket, va, bytes);
}

uint32_t (*g_xn_hunt_cpu_page)(Mem *, uint64_t va);   // memPagePeek (no lock: a page is pinned here), set by exec_metal.m: the tests of this file have no such function

// per-resolve page-pin cache. Holds at most one memPagePin across consecutive descriptor
// reads that land on the same physical page; the owner MUST call nbPinRelease() on every exit.
typedef struct {
  Mem           *mem;
  uint32_t       page;
  const uint8_t *base;
} NbPinCache;

static inline void nbPinRelease(NbPinCache *pc) {
  if (pc->base) {
    memPageUnpin(pc->mem, pc->page);
    pc->base = NULL;
    pc->page = MEM_NONE;
  }
}

// The page's start, for reading [off, off + bytes) of it. NULL if there is no such page.
static inline const uint8_t *nbPinGet(NbPinCache *pc, uint32_t p, uint32_t off, uint32_t bytes) {
  if (pc->base && pc->page == p) return bytes && off < MEM_PAGE && bytes <= MEM_PAGE - off ? pc->base : NULL;
  nbPinRelease(pc);
  const uint8_t *b = (const uint8_t *)memPagePinRead(pc->mem, p, off, bytes);
  if (!b) return NULL;
  pc->page = p;
  pc->base = b;
  return b;
}

// Same contract as readGuestDescWords (unmapped page => zeros, pin failure => 0), via the pin cache.
static int readGuestDescWordsPc(NbPinCache *pc, uint64_t desc_va, uint32_t *out, uint32_t nwords) {
  uint64_t bytes = (uint64_t)nwords * 4ull;
  if (desc_va < 0x1000ull) {
    memset(out, 0, (size_t)bytes);
    return 1;
  }
  if (desc_va < MEM_LO || desc_va > MEM_HI - bytes) return 0;
  uint64_t off = desc_va & (MEM_PAGE - 1ull);
  if (off + bytes <= MEM_PAGE) {
    uint32_t p = memGpuPageAt(pc->mem, desc_va);
    if (p == MEM_NONE) {
      // [HUNT] t2c: the processor has a page there already, so its map is still queued behind this work
      if (g_xn_hunt_cpu_page && g_xn_hunt_cpu_page(pc->mem, desc_va) != MEM_NONE) xnHuntCase(XN_HUNT_T2C, desc_va, nwords);
      memset(out, 0, (size_t)bytes);
      return 1;
    }
    const uint8_t *base = nbPinGet(pc, p, (uint32_t)off, (uint32_t)bytes);
    if (!base) return 0;
    memcpy(out, base + off, (size_t)bytes);
    return 1;
  }
  for (uint32_t k = 0; k < nwords; k++) {
    uint64_t wa = desc_va + (uint64_t)k * 4ull;
    uint32_t p = memGpuPageAt(pc->mem, wa);
    if (p == MEM_NONE) {
      out[k] = 0u;
      continue;
    }
    const uint8_t *base = nbPinGet(pc, p, (uint32_t)(wa & (MEM_PAGE - 1ull)), 4u);
    if (!base) return 0;
    memcpy(&out[k], base + (wa & (MEM_PAGE - 1ull)), 4u);
  }
  return 1;
}

static int readGuestDescWords(Mem *mem, uint64_t desc_va, uint32_t *out, uint32_t nwords) {
  uint64_t bytes = (uint64_t)nwords * 4ull;
  if (desc_va < 0x1000ull) {
    memset(out, 0, (size_t)bytes);
    return 1;
  }
  if (desc_va < MEM_LO || desc_va > MEM_HI - bytes) return 0;
  uint64_t off = desc_va & (MEM_PAGE - 1ull);
  if (off + bytes <= MEM_PAGE) {
    uint32_t p = memGpuPageAt(mem, desc_va);
    if (p == MEM_NONE) {
      memset(out, 0, (size_t)bytes);
      return 1;
    }
    const uint8_t *base = (const uint8_t *)memPagePinRead(mem, p, (uint32_t)off, (uint32_t)bytes);
    if (!base) return 0;
    memcpy(out, base + off, (size_t)bytes);
    memPageUnpin(mem, p);
    return 1;
  }
  for (uint32_t k = 0; k < nwords; k++) {
    uint64_t wa = desc_va + (uint64_t)k * 4ull;
    uint32_t p = memGpuPageAt(mem, wa);
    if (p == MEM_NONE) {
      out[k] = 0u;
      continue;
    }
    const uint8_t *base = (const uint8_t *)memPagePinRead(mem, p, (uint32_t)(wa & (MEM_PAGE - 1ull)), 4u);
    if (!base) return 0;
    memcpy(&out[k], base + (wa & (MEM_PAGE - 1ull)), 4u);
    memPageUnpin(mem, p);
  }
  return 1;
}

// ---- Optional diagnostic modes (env-gated, zero hot-path overhead when disabled) ----

static int g_nb_env_init = 0;
void (*g_execNbEmpty)(uint32_t pipe, uint32_t slot, int why, const uint32_t *w);
int (*g_execNbPlant)(void);
static __attribute__((noinline, cold)) void nbEmpty(uint32_t pipe, uint32_t slot, int why, const uint32_t *w) {
  if (why && g_execNbEmpty) g_execNbEmpty(pipe, slot, why, w);
}
static char g_nb_facts_path[512];


typedef struct {
  uint32_t     pipe_handle;
  uint64_t     plan_hash;
  uint32_t     nslots;
  uint64_t     dispatches;
  VariantProof inter; // Bitwise AND intersection across all dispatches of this pipeline
} NbFactRec;

static pthread_mutex_t g_fact_lock = PTHREAD_MUTEX_INITIALIZER;
static NbFactRec *g_facts = NULL;
static uint32_t   g_nfacts = 0;
static uint32_t   g_cap_facts = 0;

static void nbInitEnvOnce(void) {
  if (__builtin_expect(g_nb_env_init, 1)) return;
  g_nb_env_init = 1;
  const char *ep = getenv("XNATIVE_NATIVE_BIND_DUMP_FACTS");
  if (ep && ep[0]) {
    snprintf(g_nb_facts_path, sizeof g_nb_facts_path, "%s", ep);
  }
  if (g_nb_facts_path[0]) {
    atexit(execNbFlushDiagnostics);
  }
}

int execNbDumpFactsEnabled(void) {
  nbInitEnvOnce();
  return g_nb_facts_path[0] != '\0';
}

void execNbRecordMscTbFacts(uint64_t plan_hash, uint32_t nslots, const VariantProof *vp) {
  if (!vp || !vp->n_tb_specs) return;
  nbInitEnvOnce();
  if (!g_nb_facts_path[0]) return;
  pthread_mutex_lock(&g_fact_lock);
  NbFactRec *rec = NULL;
  for (uint32_t i = 0; i < g_nfacts; i++) {
    if (g_facts[i].pipe_handle == 0u && g_facts[i].plan_hash == plan_hash && g_facts[i].nslots == nslots) {
      rec = &g_facts[i];
      break;
    }
  }
  if (!rec) {
    if (g_nfacts == g_cap_facts) {
      uint32_t nc = g_cap_facts ? g_cap_facts * 2u : 64u;
      NbFactRec *nr = (NbFactRec *)realloc(g_facts, (size_t)nc * sizeof *nr);
      if (!nr) { pthread_mutex_unlock(&g_fact_lock); return; }
      g_facts = nr;
      g_cap_facts = nc;
    }
    rec = &g_facts[g_nfacts++];
    memset(rec, 0, sizeof *rec);
    rec->pipe_handle = 0u;
    rec->plan_hash = plan_hash;
    rec->nslots = nslots;
    rec->dispatches = 1u;
  }
  uint32_t sn = vp->n_tb_specs < VARIANT_MAX_TB ? vp->n_tb_specs : VARIANT_MAX_TB;
  for (uint32_t i = 0; i < sn; i++) {
    const VariantTbSpec *t = &vp->tb_specs[i];
    vproofMergeTb(&rec->inter, t->bp_slot, t->user_word, t->first_byte, t->mode);
  }
  pthread_mutex_unlock(&g_fact_lock);
}

static void nbRecordFacts(uint32_t pipe_handle, uint64_t plan_hash, uint32_t nslots, const VariantProof *vp) {
  pthread_mutex_lock(&g_fact_lock);
  NbFactRec *rec = NULL;
  for (uint32_t i = 0; i < g_nfacts; i++) {
    if (g_facts[i].pipe_handle == pipe_handle && g_facts[i].plan_hash == plan_hash) {
      rec = &g_facts[i];
      break;
    }
  }
  if (!rec) {
    if (g_nfacts == g_cap_facts) {
      uint32_t nc = g_cap_facts ? g_cap_facts * 2u : 64u;
      NbFactRec *nr = (NbFactRec *)realloc(g_facts, (size_t)nc * sizeof *nr);
      if (!nr) { pthread_mutex_unlock(&g_fact_lock); return; }
      g_facts = nr;
      g_cap_facts = nc;
    }
    rec = &g_facts[g_nfacts++];
    memset(rec, 0, sizeof *rec);
    rec->pipe_handle = pipe_handle;
    rec->plan_hash = plan_hash;
    rec->nslots = nslots;
    rec->dispatches = 1u;
    rec->inter = *vp;
    pthread_mutex_unlock(&g_fact_lock);
    return;
  }
  rec->dispatches++;
  for (int k = 0; k < 4; k++) {
    rec->inter.null_mask[k]       &= vp->null_mask[k];
    rec->inter.nonnull_mask[k]    &= vp->nonnull_mask[k];
    rec->inter.float_view_mask[k] &= vp->float_view_mask[k];
    rec->inter.uint_view_mask[k]  &= vp->uint_view_mask[k];
    rec->inter.sint_view_mask[k]  &= vp->sint_view_mask[k];
    rec->inter.linear_buf_mask[k] &= vp->linear_buf_mask[k];
    rec->inter.unorm_view_mask[k] &= vp->unorm_view_mask[k];
    rec->inter.snorm_view_mask[k] &= vp->snorm_view_mask[k];
  }
  uint32_t dn = rec->inter.n_min_bufs < VARIANT_MAX_MINBUF ? rec->inter.n_min_bufs : VARIANT_MAX_MINBUF;
  for (uint32_t i = 0; i < dn; i++) {
    VariantMinBuf *dm = &rec->inter.min_bufs[i];
    uint32_t sb = vproofLookupMinBuf(vp, dm->bp_slot, dm->user_word, dm->first_byte);
    if (sb < dm->min_bytes) dm->min_bytes = sb;
  }
  pthread_mutex_unlock(&g_fact_lock);
}

// One line of a list of facts, as src/gfx/slot_facts.tsv has them.
static void nbFactLine(FILE *fp, uint32_t pipe, uint64_t plan, uint32_t nslots, uint64_t seen, const VariantProof *p) {
  fprintf(fp, "%u\t%016llx\t%u\t%llu",
          pipe, (unsigned long long)plan, nslots, (unsigned long long)seen);
  for (int k = 0; k < 4; k++) fprintf(fp, "\t%016llx", (unsigned long long)p->null_mask[k]);
  for (int k = 0; k < 4; k++) fprintf(fp, "\t%016llx", (unsigned long long)p->nonnull_mask[k]);
  for (int k = 0; k < 4; k++) fprintf(fp, "\t%016llx", (unsigned long long)p->float_view_mask[k]);
  for (int k = 0; k < 4; k++) fprintf(fp, "\t%016llx", (unsigned long long)p->uint_view_mask[k]);
  for (int k = 0; k < 4; k++) fprintf(fp, "\t%016llx", (unsigned long long)p->sint_view_mask[k]);
  for (int k = 0; k < 4; k++) fprintf(fp, "\t%016llx", (unsigned long long)p->linear_buf_mask[k]);
  fputc('\t', fp);
  uint32_t nt = p->n_tb_specs < VARIANT_MAX_TB ? p->n_tb_specs : VARIANT_MAX_TB;
  uint32_t emitted = 0u;
  for (uint32_t k = 0; k < nt; k++) {
    const VariantTbSpec *t = &p->tb_specs[k];
    if (!(t->mode >= 1u && t->mode <= 31u) && !(t->mode >= 33u && t->mode <= 36u) && t->mode != 0xffu) continue;   // 254: more than one was seen, never a fact again
    if (emitted++) fputc(',', fp);
    fprintf(fp, "%x:%u:%u=%u", (unsigned)t->bp_slot, (unsigned)t->user_word, (unsigned)t->first_byte, (unsigned)(t->mode - 1u));
  }
  if (!emitted) fputc('-', fp);
  fputc('\t', fp);
  uint32_t nm = p->n_min_bufs < VARIANT_MAX_MINBUF ? p->n_min_bufs : VARIANT_MAX_MINBUF;
  uint32_t mb_emitted = 0u;
  for (uint32_t k = 0; k < nm; k++) {
    const VariantMinBuf *m = &p->min_bufs[k];
    // 0: once there was no buffer; no fact, and it must stay none
    if (mb_emitted++) fputc(',', fp);
    fprintf(fp, "%x:%u:%u=%u", (unsigned)m->bp_slot, (unsigned)m->user_word, (unsigned)m->first_byte, (unsigned)m->min_bytes);
  }
  if (!mb_emitted) fputc('-', fp);
  for (int k = 0; k < 4; k++) fprintf(fp, "\t%016llx", (unsigned long long)p->unorm_view_mask[k]);
  for (int k = 0; k < 4; k++) fprintf(fp, "\t%016llx", (unsigned long long)p->snorm_view_mask[k]);
  fputc('\n', fp);
}
void execNbFlushDiagnostics(void) {
  if (g_nb_facts_path[0]) {
    pthread_mutex_lock(&g_fact_lock);
    FILE *fp = fopen(g_nb_facts_path, "w");
    if (fp) {
      fprintf(fp, "pipe\thash\tnslots\tdispatches\tnull0\tnull1\tnull2\tnull3\tnonnull0\tnonnull1\tnonnull2\tnonnull3\tfloat0\tfloat1\tfloat2\tfloat3\tuint0\tuint1\tuint2\tuint3\tsint0\tsint1\tsint2\tsint3\tlin0\tlin1\tlin2\tlin3\ttb_modes\tmin_bufs\tunorm0\tunorm1\tunorm2\tunorm3\tsnorm0\tsnorm1\tsnorm2\tsnorm3\n");
      for (uint32_t i = 0; i < g_nfacts; i++) {
        const NbFactRec *r = &g_facts[i];
        nbFactLine(fp, r->pipe_handle, r->plan_hash, r->nslots, r->dispatches, &r->inter);
      }
      fclose(fp);
    }
    pthread_mutex_unlock(&g_fact_lock);
  }
}

// ---- Learning (XNATIVE_LEARN_FACTS, off by default): what the game binds to shaders that run in their general form, kept in a file for the next start (docs in gfx_pso.c, learnStart).
// A line only ever gets weaker: a fact that failed once is gone, in this session and in all later ones.
typedef struct { uint64_t key; uint32_t nslots; uint64_t seen; VariantProof p; } NbLearnRec;
static pthread_mutex_t g_learn_lock = PTHREAD_MUTEX_INITIALIZER;
static NbLearnRec *g_learn;
static uint32_t g_nlearn, g_cap_learn, g_learn_new;   // new: changes not in the file yet
static char g_learn_path[1024];
uint32_t g_xn_learn;   // execNbLearnInto turned it on

int execNbFactParse(const char *s, uint64_t *key, uint32_t *nslots, uint64_t *seen, VariantProof *p) {
  char *e = NULL;
  memset(p, 0, sizeof *p);
  if (s[0] != '0' || s[1] != '\t') return 0;
  *key = strtoull(s + 2, &e, 16);
  if (*e != '\t') return 0;
  *nslots = (uint32_t)strtoul(e + 1, &e, 10);
  if (*e != '\t') return 0;
  *seen = strtoull(e + 1, &e, 10);
  uint64_t *const m[8] = {p->null_mask, p->nonnull_mask, p->float_view_mask, p->uint_view_mask, p->sint_view_mask, p->linear_buf_mask, p->unorm_view_mask, p->snorm_view_mask};
  for (int i = 0; i < 32; i++) {
    if (i == 24)
      for (int col = 0; col < 2; col++) {   // formats, then sizes: "slot:word:byte=value,..." or "-"
        if (*e != '\t') return 0;
        if (*++e == '-') { e++; continue; }
        while (*e != '\t') {
          const unsigned long bp = strtoul(e, &e, 16);
          if (*e != ':') return 0;
          const unsigned long uw = strtoul(e + 1, &e, 10);
          if (*e != ':') return 0;
          const unsigned long fb = strtoul(e + 1, &e, 10);
          if (*e != '=') return 0;
          const unsigned long v = strtoul(e + 1, &e, 10);
          if (*e != ',' && *e != '\t') return 0;
          if (!col) vproofMergeTb(p, (uint16_t)bp, (uint16_t)uw, (uint32_t)fb, v < 31u || (v >= 32u && v < 36u) ? (uint8_t)(v + 1u) : 0xffu);
          else vproofMergeMinBuf(p, (uint16_t)bp, (uint16_t)uw, (uint32_t)fb, (uint32_t)v);
          if (*e == ',') e++;
        }
      }
    if (*e != '\t') return 0;
    m[i / 4][i % 4] = strtoull(e + 1, &e, 16);
  }
  return *key != 0u && *nslots <= VARIANT_MAX_SLOTS && *seen != 0u;
}
static NbLearnRec *nbLearnRec(uint64_t key, uint32_t nslots) {   // g_learn_lock held
  for (uint32_t i = 0; i < g_nlearn; i++) if (g_learn[i].key == key && g_learn[i].nslots == nslots) return &g_learn[i];
  if (g_nlearn == g_cap_learn) {
    const uint32_t nc = g_cap_learn ? g_cap_learn * 2u : 256u;
    NbLearnRec *n = realloc(g_learn, (size_t)nc * sizeof *n);
    if (!n) return NULL;
    g_learn = n; g_cap_learn = nc;
  }
  NbLearnRec *r = &g_learn[g_nlearn++];
  memset(r, 0, sizeof *r);
  r->key = key; r->nslots = nslots;
  return r;
}
// The kinds and formats of `seen` (one good bind) go into the line of the shader. 1: the line is new or lost something.
int execNbLearnNote(uint64_t key, uint32_t nslots, const VariantProof *seen) {
  if (!key || nslots > VARIANT_MAX_SLOTS) return 0;
  pthread_mutex_lock(&g_learn_lock);
  NbLearnRec *r = nbLearnRec(key, nslots);
  int changed = 0;
  if (r) {
    const VariantProof was = r->p;
    if (!r->seen) r->p = *seen; else execNbProofIntersect(&r->p, seen);
    r->p.enabled = r->p.specialize = 0u;
    r->p.msc_float_mask = r->p.msc_uint_mask = r->p.msc_sint_mask = 0ull;
    changed = !r->seen || memcmp(&was, &r->p, sizeof was) != 0;
    r->seen++;
    g_learn_new += (uint32_t)changed;
  }
  pthread_mutex_unlock(&g_learn_lock);
  return changed;
}
// Writes the file if there is something new: whole beside it, then renamed. Any thread.
int execNbLearnSave(void) {
  int ok = 1;
  pthread_mutex_lock(&g_learn_lock);
  if (g_learn_new && g_learn_path[0]) {
    char tmp[1100];
    snprintf(tmp, sizeof tmp, "%s.tmp.%d", g_learn_path, (int)getpid());
    FILE *fp = fopen(tmp, "w");
    ok = fp != NULL;
    if (fp) {
      fprintf(fp, "# what this computer's games bound to shaders in their general form; made by XNATIVE_LEARN_FACTS, may be deleted\n");
      for (uint32_t i = 0; i < g_nlearn; i++) nbFactLine(fp, 0u, g_learn[i].key, g_learn[i].nslots, g_learn[i].seen, &g_learn[i].p);
      ok = !ferror(fp);
      ok = fclose(fp) == 0 && ok && rename(tmp, g_learn_path) == 0;
      if (ok) g_learn_new = 0; else unlink(tmp);
    }
  }
  pthread_mutex_unlock(&g_learn_lock);
  return ok;
}
static void nbLearnAtExit(void) { execNbLearnSave(); }
static void *nbLearnSaver(void *a) { (void)a; for (;;) { sleep(60); execNbLearnSave(); } return NULL; }   // a game may be killed: at most a minute is lost
uint32_t execNbLearnInto(const char *path) {
  snprintf(g_learn_path, sizeof g_learn_path, "%s", path);
  FILE *f = fopen(path, "r");
  char *l = NULL; size_t cap = 0;
  pthread_mutex_lock(&g_learn_lock);
  while (f && getline(&l, &cap, f) > 0) {
    uint64_t key, seen; uint32_t n; VariantProof p;
    if (!execNbFactParse(l, &key, &n, &seen, &p)) continue;
    NbLearnRec *r = nbLearnRec(key, n);
    if (r && !r->seen) { r->p = p; r->seen = seen; }
  }
  const uint32_t n = g_nlearn;
  pthread_mutex_unlock(&g_learn_lock);
  free(l); if (f) fclose(f);
  if (!g_xn_learn) {
    pthread_t t;
    atexit(nbLearnAtExit);
    if (!pthread_create(&t, NULL, nbLearnSaver, NULL)) pthread_detach(t);
  }
  __atomic_store_n(&g_xn_learn, 1u, __ATOMIC_RELEASE);
  return n;
}

// what one decoded slot reports besides its NativeSlot.
typedef struct {
  uint32_t note_row;   // != 0: on_view_row(note_row) once the slot is emitted (hits and misses alike)
  uint32_t dep_row;    // UINT32_MAX: no sampled view-row version
  uint32_t dep_ver;    // rowVer[dep_row], acquire-loaded BEFORE the shadow read
  uint32_t row_dep;    // 1: the result depends on view_shadow[row] (ours, 0 < row < view_rows, shadow present)
} NbSlotAux;

// one resolve's cache counters (hit[]: by BIND_OP_*), added to ExecNbDcStats once when the resolve returns.
typedef struct {
  uint32_t hit[5], lookups, fills, busy;
} NbDcCount;
static inline void nbDcCountFlush(ExecNbDcStats *st, const NbDcCount *n) {
  execNbDcStat(&st->lookups, n->lookups);
  execNbDcStat(&st->hit[EXEC_NB_DC_HIT_CB], n->hit[BIND_OP_CB]);
  execNbDcStat(&st->hit[EXEC_NB_DC_HIT_VIEW], n->hit[BIND_OP_VIEW]);
  execNbDcStat(&st->hit[EXEC_NB_DC_HIT_SAMP], n->hit[BIND_OP_SAMPLER]);
  execNbDcStat(&st->hit[EXEC_NB_DC_HIT_BUF], n->hit[BIND_OP_BUFFER]);
  execNbDcStat(&st->fills, n->fills);
  if (n->busy) execNbDcStat(&st->nofill_busy, n->busy);
}

// rv: the rowVer table to sample for an ours/in-range VIEW row (or NULL). facts: NULL unless facts are wanted.
// Never calls on_view_row (aux->note_row instead). Returns 0 for a fail-closed slot.
static inline __attribute__((always_inline)) int nbDecodeSlot(
    const ExecNbCtx *ctx, uint32_t i, uint32_t cls, const uint32_t w[8], const uint64_t *win, uint32_t hi0, uint32_t hi1,
    uint32_t pad1, const _Atomic uint32_t *rv, uint64_t raw_gpu, VariantProof *facts, NativeSlot *out, NbSlotAux *aux) {
  NativeSlot sl;
  memset(&sl, 0, sizeof sl);
  switch (cls) {
    case BIND_OP_CB: {
      uint64_t host_gpu;
      uint32_t lim_dw;
      execNbCbDecode(w, (uint64_t)hi0 << 32, ((uint64_t)hi1 << 32) | pad1, win, &host_gpu, &lim_dw);
      sl.address_or_read_id = host_gpu;
      sl.write_or_compare_id = 0ull;
      sl.byte_length = lim_dw;
      sl.stride_format = 0u;
      sl.flags = NATIVE_SLOT_F_VALID | NATIVE_SLOT_F_READABLE |
                 (lim_dw == 0u ? NATIVE_SLOT_F_NULL : 0u) |
                 ((uint32_t)BIND_OP_CB << NATIVE_SLOT_KIND_SHIFT);
      sl.generation = 0u;
      if (__builtin_expect(lim_dw == 0u && (w[0] | w[1] | w[2] | w[3]) != 0u, 0)) nbEmpty(ctx->pipe_handle, i, EXEC_NB_EMPTY_CB, w);
      if (facts && i < VARIANT_MAX_SLOTS) {
        uint64_t cb_b = (uint64_t)lim_dw * 4ull;
        if (cb_b > 0x3fffff00ull) cb_b = 0x3fffff00ull;
        if (lim_dw == 0u) vproofSetBit(facts->null_mask, i);
        else vproofSetBit(facts->nonnull_mask, i);
        vproofMergeMinBuf(facts, (uint16_t)i, 0xffffu, 0u, (uint32_t)cb_b);
      }
      break;
    }

    case BIND_OP_VIEW: {
      uint32_t row = w[4] & 0xffffffu;
      int ours = (((w[0] ^ 0x54230001u) | (w[6] ^ ~w[4])) == 0u);
      int resolved = 0;
      GpuViewRow vr;
      memset(&vr, 0, sizeof vr);
      if (ours && row != 0u && row < ctx->view_rows && ctx->view_shadow) {
        aux->row_dep = 1u;
        if (rv) {
          aux->dep_ver = execNbRowVerRead(&rv[row]);
          aux->dep_row = row;
        }
        const GpuViewRow *sr = &ctx->view_shadow[row];
        uint32_t g0 = __atomic_load_n(&sr->generation, __ATOMIC_ACQUIRE);
        if (g0 == w[5]) {
          vr = *sr;
          __atomic_thread_fence(__ATOMIC_ACQUIRE);
          uint32_t g1 = __atomic_load_n(&sr->generation, __ATOMIC_ACQUIRE);
          if (g1 == g0) resolved = !(__builtin_expect(g_execNbPlant != NULL, 0) && g_execNbPlant());
        }
      }
      if (resolved) {
        uint32_t vcls = v2VclsHost(vr.word1);
        sl.address_or_read_id = vr.read;
        sl.write_or_compare_id = vr.write;
        sl.byte_length = vr.word1;
        sl.stride_format = vr.word3;
        sl.flags = NATIVE_SLOT_F_VALID |
                   (vr.read ? NATIVE_SLOT_F_READABLE : 0u) |
                   (vr.write ? NATIVE_SLOT_F_WRITABLE : 0u) |
                   ((!vr.read && !vr.write) ? NATIVE_SLOT_F_NULL : 0u) |
                   (vcls == 0u ? NATIVE_SLOT_F_FLOAT2D : 0u) |
                   ((uint32_t)BIND_OP_VIEW << NATIVE_SLOT_KIND_SHIFT) |
                   ((vcls & 3u) << NATIVE_SLOT_VCLS_SHIFT);
        sl.generation = row;
        aux->note_row = row;
        if (__builtin_expect(!vr.read && !vr.write, 0)) nbEmpty(ctx->pipe_handle, i, EXEC_NB_EMPTY_ROW, w);
        if (facts && i < VARIANT_MAX_SLOTS) {
          if (!vr.read && !vr.write) vproofSetBit(facts->null_mask, i);
          if (vr.read != 0ull) vproofSetBit(facts->nonnull_mask, i);
          if (vcls == 0u) vproofSetBit(facts->float_view_mask, i);
          else if (vcls == 1u) vproofSetBit(facts->uint_view_mask, i);
          else if (vcls == 2u) vproofSetBit(facts->sint_view_mask, i);
          uint32_t nk = v2ViewNormKind(vr.word1);
          if (nk == 1u) vproofSetBit(facts->unorm_view_mask, i);
          else if (nk == 2u) vproofSetBit(facts->snorm_view_mask, i);
        }
      } else {
        nbEmpty(ctx->pipe_handle, i, execNbEmptyWhy(w, ctx->view_rows), w);
        sl.flags = NATIVE_SLOT_F_VALID | NATIVE_SLOT_F_NULL |
                   ((uint32_t)BIND_OP_VIEW << NATIVE_SLOT_KIND_SHIFT);
        if (facts && i < VARIANT_MAX_SLOTS) vproofSetBit(facts->null_mask, i);
      }
      break;
    }

    case BIND_OP_SAMPLER: {
      int ours = (((w[1] ^ ~w[0]) | ((w[0] >> 24) ^ 0x5eu) | w[2]) == 0u);
      if (!ours) {
        if ((w[0] | w[1] | w[2] | w[3]) == 0u) {
          sl.flags = NATIVE_SLOT_F_VALID | NATIVE_SLOT_F_NULL |
                     ((uint32_t)BIND_OP_SAMPLER << NATIVE_SLOT_KIND_SHIFT);
          if (facts && i < VARIANT_MAX_SLOTS) vproofSetBit(facts->null_mask, i);
          break;
        }
        // Raw non-interned hardware S# in descriptor heap: fail closed so g_sampler_slow + g_raw_bias run.
        return 0;
      }
      uint32_t row = w[0] & 0xffffffu;
      int resolved = 0;
      GpuSamplerRow sr_val;
      memset(&sr_val, 0, sizeof sr_val);
      if (row != 0u && row < ctx->sampler_rows && ctx->samplers) {
        const GpuSamplerRow *sr = &ctx->samplers[row];
        if (__atomic_load_n(&sr->generation, __ATOMIC_ACQUIRE) != 0u) {
          sr_val = *sr;
          resolved = 1;
        }
      }
      if (resolved) {
        sl.address_or_read_id = sr_val.sampler;
        sl.write_or_compare_id = sr_val.compare;
        sl.flags = NATIVE_SLOT_F_VALID |
                   (sr_val.sampler ? NATIVE_SLOT_F_READABLE : 0u) |
                   (sr_val.compare ? NATIVE_SLOT_F_COMPARE : 0u) |
                   ((!sr_val.sampler && !sr_val.compare) ? NATIVE_SLOT_F_NULL : 0u) |
                   ((uint32_t)BIND_OP_SAMPLER << NATIVE_SLOT_KIND_SHIFT);
        sl.generation = row;
        if (facts && i < VARIANT_MAX_SLOTS) {
          if (!sr_val.sampler && !sr_val.compare) vproofSetBit(facts->null_mask, i);
          else if (sr_val.sampler && sr_val.compare) vproofSetBit(facts->nonnull_mask, i);
        }
      } else {
        sl.flags = NATIVE_SLOT_F_VALID | NATIVE_SLOT_F_NULL |
                   ((uint32_t)BIND_OP_SAMPLER << NATIVE_SLOT_KIND_SHIFT);
        if (facts && i < VARIANT_MAX_SLOTS) vproofSetBit(facts->null_mask, i);
      }
      break;
    }

    case BIND_OP_BUFFER: {
      uint64_t bva = (uint64_t)w[0] | ((uint64_t)(w[1] & 0xffffu) << 32);
      uint32_t stride = (w[1] >> 16) & 0x3fffu;
      uint64_t sz = stride ? ((uint64_t)stride * (uint64_t)w[2]) : (uint64_t)w[2];
      uint32_t oob = (w[3] >> 28) & 3u;
      uint32_t swiz = w[1] >> 31;
      uint32_t add_lane = (w[3] >> 23) & 1u;
      uint64_t m = bva & 0xffffffffffull;
      uint32_t band = (uint32_t)(m >> 30);
      int ok = (((bva >> 40) & 0xffull) != 0xc5ull) && ((band - 512u) < 508u);

      uint64_t host = 0ull;
      uint32_t fast_cnt = 0u, fast_olim = 0u;
      if (ok) {
        host = m + win[band];
        uint64_t rem = 0xff00000000ull - m;
        uint32_t lim = rem >= 0x7fffff40ull ? 0x7fffff00u : (rem > 64ull ? (uint32_t)(rem - 64ull) : 0u);
        uint32_t flim = (uint32_t)(sz < (uint64_t)lim ? sz : (uint64_t)lim);
        int lin = (swiz == 0u && add_lane == 0u && sz <= (uint64_t)lim);
        fast_cnt = (lin && (oob == 0u || oob == 1u)) ? w[2] : 0u;
        if (fast_cnt != 0u) {
          if (oob == 0u) {
            fast_olim = (stride + 3u) & ~3u;
          } else {
            uint64_t sl_v = (uint64_t)lim - sz + (uint64_t)stride;
            fast_olim = sl_v > 0x7fffffffull ? 0x7fffffffu : (uint32_t)sl_v;
          }
        } else {
          fast_olim = (swiz == 0u && add_lane == 0u && oob == 3u && stride == 0u) ? flim : 0u;
        }
      }
      int is_null = ((w[0] | w[1] | w[2] | w[3]) == 0u);
      sl.address_or_read_id = host;
      sl.write_or_compare_id = raw_gpu;
      sl.byte_length = fast_olim;
      sl.stride_format = stride;
      sl.generation = fast_cnt;
      sl.flags = NATIVE_SLOT_F_VALID |
                 (is_null ? NATIVE_SLOT_F_NULL : (NATIVE_SLOT_F_READABLE | NATIVE_SLOT_F_WRITABLE)) |
                 ((fast_cnt != 0u || fast_olim != 0u) ? NATIVE_SLOT_F_LINEAR : 0u) |
                 ((uint32_t)BIND_OP_BUFFER << NATIVE_SLOT_KIND_SHIFT);
      if (facts && i < VARIANT_MAX_SLOTS) {
        uint32_t buf_b = 0u;
        if (is_null) vproofSetBit(facts->null_mask, i);
        else {
          vproofSetBit(facts->nonnull_mask, i);
          if (fast_cnt != 0u || fast_olim != 0u) {
            vproofSetBit(facts->linear_buf_mask, i);
            uint64_t bb = (fast_cnt != 0u && stride != 0u) ? ((uint64_t)fast_cnt * (uint64_t)stride) : (uint64_t)fast_olim;
            if (bb > 0x7fffff00ull) bb = 0x7fffff00ull;
            buf_b = (uint32_t)bb;
          }
        }
        vproofMergeMinBuf(facts, (uint16_t)i, 0xffffu, 0u, buf_b);
        vproofMergeMinBuf(facts, V2_ROW_KEY(i), 0xffffu, 0u,   // access2.h: every index in range reads whole rows, in one window
                          oob <= 1u && fast_cnt != 0u && !(bva & 3u) && !(stride & 3u) && v2BufInOneWindow(w) ? stride : 0u);
      }
      break;
    }

    default:
      return 0;
  }
  *out = sl;
  return 1;
}

static __attribute__((noinline)) int nbDecodeSlotCold(
    const ExecNbCtx *ctx, uint32_t i, uint32_t cls, const uint32_t w[8], const uint64_t *win, uint32_t hi0, uint32_t hi1,
    uint32_t pad1, const _Atomic uint32_t *rv, uint64_t raw_gpu, VariantProof *facts, NativeSlot *out, NbSlotAux *aux) {
  return nbDecodeSlot(ctx, i, cls, w, win, hi0, hi1, pad1, rv, raw_gpu, facts, out, aux);
}

// cache a freshly decoded slot. A row-dependent VIEW result is cached only with a non-busy version sampled
// from the cache's own rowVer table before its shadow read (else a writer may have been mid-row: nofill_busy).
// Returns NB_DC_FILLED / NB_DC_BUSY / NB_DC_SKIPPED (the caller counts).
enum { NB_DC_SKIPPED = 0, NB_DC_FILLED, NB_DC_BUSY };
static inline int nbDcFill(ExecNbDescCache *dc, uint32_t s, uint64_t desc_va, uint32_t ch, const NativeSlot *sl,
                           const uint32_t w[4], const NbSlotAux *a, const _Atomic uint32_t *rv_dc) {
  if (a->row_dep) {
    if (!rv_dc || a->dep_row == UINT32_MAX) return NB_DC_SKIPPED;
    if (execNbRowVerBusy(a->dep_ver)) return NB_DC_BUSY;
  }
  ExecNbDcEnt *e = execNbDcVictim(dc, s, desc_va, ch);
  e->desc_va = desc_va;
  e->gen = dc->gen;
  e->ch = (uint16_t)ch;
  e->dep = (uint8_t)a->row_dep;
  e->note = (uint8_t)(a->note_row != 0u);
  e->sl = *sl;
  if ((ch & 0xffu) == BIND_OP_VIEW) {
    e->row = a->row_dep ? a->dep_row : 0u;   // note_row != 0 implies row_dep, and then note_row == dep_row
    e->ver = a->row_dep ? a->dep_ver : 0u;
  } else {
    memcpy(e->raw, w, 16u);
  }
  return NB_DC_FILLED;
}

ExecBindResult execNbResolveEx(const ExecNbCtx *ctx,
                               const ExecBind *b,
                               const ExecStageData *sd,
                               const ExecStream *s,
                               const ExecBindSlot *slots,
                               uint32_t nslots,
                               uint64_t *out_root_gpu,
                               NativeSlot **out_slots_cpu,
                               VariantProof *out_facts) {
  if (out_slots_cpu) *out_slots_cpu = NULL;
  nbInitEnvOnce();
  const int cpu_slots = ctx && ctx->slots_buf && nslots <= ctx->slots_buf_cap;
  if (!ctx || !ctx->mem || (!cpu_slots && !ctx->alloc_upload) || !b || !sd || !s || !slots || !nslots ||
      !out_root_gpu) {
    return EXEC_BIND_FALLBACK_LEGACY;
  }
  if (ctx->dirty && ctx->dirty->overflow_ticket > ctx->ended_ticket) {
    (void)refused(ctx->dirty, ctx->ended_ticket, 0, 0);
    return EXEC_BIND_FALLBACK_LEGACY;
  }
  const uint64_t *win = memGpuWindowTableHost(ctx->mem);
  if (!win) {
    return EXEC_BIND_FALLBACK_LEGACY;
  }
  if (!s->upload || sd->user_at > s->upload_bytes) {
    return EXEC_BIND_FALLBACK_LEGACY;
  }
  const uint32_t *user = (const uint32_t *)((const uint8_t *)s->upload + sd->user_at);
  uint32_t avail_user = (uint32_t)((s->upload_bytes - sd->user_at) / 4u);
  uint32_t nuser = (sd->user_words > 0u && sd->user_words < avail_user) ? sd->user_words : avail_user;

  uint32_t nbuf_slots = 0u;
  for (uint32_t i = 0; i < nslots; i++) {
    if (slots[i].user_word >= nuser) {
      return EXEC_BIND_FALLBACK_LEGACY;
    }
    if (slots[i].opcode_class == BIND_OP_BUFFER) nbuf_slots++;
  }

  // Single 16-byte-aligned upload chunk: [NativeSlot[nslots]] [uint4 raw_buf[nbuf_slots]]
  // Bound directly at [[buffer(1)]] as `const device NativeSlot *ns_` (avoids AGX3 constant-space
  // preload overflow on >=96-slot kernels while preserving constant-offset uniform loads on ns_[k]).
  // CPU-only consumers (MSC binds) pass slots_buf and skip the unused GPU upload entirely.
  uint64_t slots_gpu = 0ull;
  NativeSlot *out_slots;
  uint32_t   *raw_tail = NULL;
  uint64_t    raw_tail_gpu = 0ull;
  if (cpu_slots) {
    out_slots = ctx->slots_buf;
  } else {
    uint64_t slots_bytes = (uint64_t)nslots * sizeof(NativeSlot);
    uint64_t raw_bytes = (uint64_t)nbuf_slots * 16ull;
    uint64_t total_bytes = slots_bytes + raw_bytes;
    uint8_t *base = (uint8_t *)ctx->alloc_upload(ctx->alloc_ud, total_bytes, 16ull, &slots_gpu);
    if (!base || !slots_gpu) {
      return EXEC_BIND_FALLBACK_LEGACY;
    }
    out_slots = (NativeSlot *)base;
    raw_tail = (uint32_t *)(base + slots_bytes);
    raw_tail_gpu = slots_gpu + slots_bytes;
  }

  uint32_t hi0 = (uint32_t)(b->view_heap >> 32);
  uint32_t hi1 = (uint32_t)(b->sampler_heap >> 32);
  uint32_t pad1 = (uint32_t)(b->sampler_heap & 0xffffffffu);
  const int want_deps = ctx->row_ver && ctx->dep_row && ctx->dep_ver && ctx->dep_cap > 0u;
  if (want_deps) {
    uint32_t z = nslots < ctx->dep_cap ? nslots : ctx->dep_cap;
    memset(ctx->dep_row, 0xff, (size_t)z * sizeof(uint32_t));
  }
  NbPinCache pc = { ctx->mem, MEM_NONE, NULL };

  int want_facts = (out_facts != NULL) || (g_nb_facts_path[0] != '\0');
  VariantProof facts;
  if (want_facts) {
    memset(&facts, 0, sizeof facts);
    facts.enabled = 1u;
    facts.specialize = 1u;
  }
  VariantProof *const fp = want_facts ? &facts : NULL;

  // the descriptor decode cache (CPU slot mode only; never with facts, whose
  // per-slot side effects a cached slot would skip). rv_dc: the rowVer table VIEW entries are validated against.
  const _Atomic uint32_t *rv_dc = ctx->dc_row_ver ? ctx->dc_row_ver : ctx->row_ver;
  ExecNbDescCache *dc = NULL;
  if (ctx->dcache && cpu_slots && !want_facts &&
      (!ctx->row_ver || !ctx->dc_row_ver || ctx->row_ver == ctx->dc_row_ver) &&
      execNbDcUsable(ctx->dcache, ctx->view_shadow, ctx->view_rows, ctx->samplers, ctx->sampler_rows, rv_dc))
    dc = ctx->dcache;
  // The table an ours/in-range VIEW row's version is sampled from (BEFORE its shadow read).
  const _Atomic uint32_t *rv = want_deps ? ctx->row_ver : (dc ? rv_dc : NULL);

  if (ctx->out_raw_ok && ctx->raw_v_cap > 0u) {
    uint32_t z = nslots < ctx->raw_v_cap ? nslots : ctx->raw_v_cap;
    memset(ctx->out_raw_ok, 0, z);
  }
  const uint32_t raw_cap = (ctx->out_raw_v && ctx->out_raw_ok) ? ctx->raw_v_cap : 0u;
  const uint32_t dep_cap = want_deps ? ctx->dep_cap : 0u;
  // consecutive descriptors mostly share a page: once a page is clean (dirtyOverlaps' page-watermark test) the
  // rest of this resolve skips it. The tracker cannot change here (same thread).
  const ExecNbDirtyTracker *const dt = (ctx->dirty && ctx->dirty->count > 0u) ? ctx->dirty : NULL;
  const int page_ok = dt && dt->wide_ticket <= ctx->ended_ticket;
  uint64_t clean_page = UINT64_MAX;
  const uint32_t heap_ch = dc ? execNbDcHeapId(dc, hi0, hi1, pad1) << 8 : 0u;
  NbDcCount n = { { 0u, 0u, 0u, 0u, 0u }, 0u, 0u, 0u };
  uint32_t raw_idx = 0u;
  for (uint32_t i = 0; i < nslots; i++) {
    const ExecBindSlot *bs = &slots[i];
    const uint32_t cls = bs->opcode_class;

    if (bs->space != BIND_SPACE_RESOURCE && bs->space != BIND_SPACE_SAMPLER) goto fail;

    uint32_t lo = (user[bs->user_word] + bs->first_byte) & ~3u;
    int is_samp_hi = (hi1 != 0u) && (pad1 != 0u) && (lo >= pad1) && ((lo - pad1) < 0x10000u);
    uint32_t hi = is_samp_hi ? hi1 : hi0;
    uint64_t desc_va = (uint64_t)lo | ((lo >= 0x1000u) ? ((uint64_t)hi << 32) : 0ull);
    uint32_t nwords = (cls == BIND_OP_VIEW) ? 8u : 4u;
    uint64_t desc_bytes = (uint64_t)nwords * 4ull;

    // The hazard check stays BEFORE any cache lookup: a recorded GPU write over a cached descriptor fails the bind.
    if (dt && desc_va >= 0x1000ull) {
      const uint64_t pg = desc_va / MEM_PAGE;
      const int whole = desc_bytes <= MEM_PAGE - desc_va % MEM_PAGE;
      if (!whole || pg != clean_page) {
        if (whole && page_ok && dt->page_ticket[pg % EXEC_NB_DIRTY_BUCKETS] <= ctx->ended_ticket) clean_page = pg;
        else if (dirtyOverlaps(dt, ctx->ended_ticket, desc_va, desc_bytes)) { (void)refused(dt, ctx->ended_ticket, desc_va, desc_bytes); goto fail; }
      }
    }

    const int is_v = cls == BIND_OP_CB || cls == BIND_OP_BUFFER;
    const int use_dc = dc && cls >= BIND_OP_CB && cls <= BIND_OP_BUFFER;
    const uint32_t ch = heap_ch | cls;
    uint32_t set = 0u;
    if (use_dc) {
      n.lookups++;
      set = execNbDcSet(desc_va);
      const ExecNbDcEnt *ce = execNbDcFind(dc, set, desc_va, ch, rv_dc);
      if (ce) {
        n.hit[cls]++;
        out_slots[i] = ce->sl;
        if (is_v) {
          if (i < raw_cap) {
            memcpy(ctx->out_raw_v[i], ce->raw, 16u);
            ctx->out_raw_ok[i] = 1u;
          }
        } else if (ce->dep) {
          if (i < dep_cap) {
            ctx->dep_ver[i] = ce->ver;
            ctx->dep_row[i] = ce->row;
          }
          if (ce->note && ctx->on_view_row) ctx->on_view_row(ctx->alloc_ud, ce->row);
        }
        continue;
      }
    }

    uint32_t w[8] = {0};
    NativeSlot sl;
    NbSlotAux aux = { 0u, UINT32_MAX, 0u, 0u };
    if (!readGuestDescWordsPc(&pc, desc_va, w, nwords)) goto fail;
    uint64_t raw_gpu = 0ull;
    if (cls == BIND_OP_BUFFER && raw_tail) {
      memcpy(raw_tail + (size_t)raw_idx * 4u, w, 16u);
      raw_gpu = raw_tail_gpu + (uint64_t)raw_idx * 16ull;
      raw_idx++;
    }
    if (!(__builtin_expect(fp != NULL, 0)
              ? nbDecodeSlotCold(ctx, i, cls, w, win, hi0, hi1, pad1, rv, raw_gpu, fp, &sl, &aux)
              : nbDecodeSlot(ctx, i, cls, w, win, hi0, hi1, pad1, rv, raw_gpu, NULL, &sl, &aux)))
      goto fail;
    if (use_dc) {
      const int f = nbDcFill(dc, set, desc_va, ch, &sl, w, &aux, rv_dc);
      n.fills += f == NB_DC_FILLED;
      n.busy += f == NB_DC_BUSY;
    }
    if (is_v && i < raw_cap) {
      memcpy(ctx->out_raw_v[i], w, 16u);
      ctx->out_raw_ok[i] = 1u;
    }
    if (i < dep_cap && aux.dep_row != UINT32_MAX) {
      ctx->dep_ver[i] = aux.dep_ver;
      ctx->dep_row[i] = aux.dep_row;
    }
    // Hits and misses both report the row here, in slot order.
    if (aux.note_row && ctx->on_view_row) ctx->on_view_row(ctx->alloc_ud, aux.note_row);
    out_slots[i] = sl;
  }
  nbPinRelease(&pc);
  if (dc) nbDcCountFlush(dc->st, &n);

  *out_root_gpu = slots_gpu;
  if (out_slots_cpu) *out_slots_cpu = out_slots;
  if (out_facts) *out_facts = facts;
  if (g_nb_facts_path[0]) nbRecordFacts(ctx->pipe_handle, ctx->plan_hash, nslots, &facts);

  return EXEC_BIND_OK;

fail:
  // every in-loop exit funnels here so the coalesced page pin is always released.
  nbPinRelease(&pc);
  if (dc) nbDcCountFlush(dc->st, &n);
  return EXEC_BIND_FALLBACK_LEGACY;
}

ExecBindResult execNbResolve(const ExecNbCtx *ctx,
                             const ExecBind *b,
                             const ExecStageData *sd,
                             const ExecStream *s,
                             const ExecBindSlot *slots,
                             uint32_t nslots,
                             uint64_t *out_root_gpu,
                             VariantProof *out_facts) {
  return execNbResolveEx(ctx, b, sd, s, slots, nslots, out_root_gpu, NULL, out_facts);
}

// ---- Facts for shaders that run our own Metal text ----
__asm__(".section __TEXT,__const\n.globl _xn_text_facts_beg\n_xn_text_facts_beg:\n.incbin \"src/gfx/text_facts.tsv\"\n"
        ".globl _xn_text_facts_end\n_xn_text_facts_end:\n.byte 0\n.text\n");
extern const char xn_text_facts_beg[], xn_text_facts_end[];
enum { NB_TEXT_MAX = 64 };
static struct { uint64_t plan; uint32_t nslots; VariantProof p; } g_text[NB_TEXT_MAX];
static uint32_t g_ntext;
// A line: plan hash, slots, then the columns null to linear of XNATIVE_NATIVE_BIND_DUMP_FACTS (6 x 4 words), then its min_bufs column. '#' starts a comment.
int execNbTextParse(const char *line, uint64_t *plan, uint32_t *nslots, VariantProof *p) {
  char *e = NULL;
  memset(p, 0, sizeof *p);
  *plan = strtoull(line, &e, 16);
  if (e == line || *e != '\t') return 0;
  *nslots = (uint32_t)strtoul(e + 1, &e, 10);
  uint64_t *const m[6] = {p->null_mask, p->nonnull_mask, p->float_view_mask, p->uint_view_mask, p->sint_view_mask, p->linear_buf_mask};
  for (int i = 0; i < 24; i++) {
    if (*e != '\t') return 0;
    m[i / 4][i % 4] = strtoull(e + 1, &e, 16);
  }
  if (*e != '\t') return 0;
  for (e++; *e && *e != '-' && *e != '\n';) {
    const unsigned long bp = strtoul(e, &e, 16);
    if (*e != ':') return 0;
    const unsigned long uw = strtoul(e + 1, &e, 10);
    if (*e != ':') return 0;
    const unsigned long fb = strtoul(e + 1, &e, 10);
    if (*e != '=') return 0;
    const unsigned long v = strtoul(e + 1, &e, 10);
    if (bp > 0xfffful || p->n_min_bufs >= VARIANT_MAX_MINBUF) return 0;
    vproofMergeMinBuf(p, (uint16_t)bp, (uint16_t)uw, (uint32_t)fb, (uint32_t)v);
    if (*e == ',') e++;
  }
  p->enabled = p->specialize = 1u;
  return *nslots > 0u && *nslots <= VARIANT_MAX_SLOTS;
}
static void nbTextLoad(void) {
  const char *on = getenv("XNATIVE_TEXT_FACTS");
  if (on && !strcmp(on, "0")) return;
  char line[4096];
  for (const char *s = xn_text_facts_beg; s < xn_text_facts_end && *s;) {
    const char *nl = memchr(s, '\n', (size_t)(xn_text_facts_end - s));
    const size_t n = nl ? (size_t)(nl - s) : (size_t)(xn_text_facts_end - s);
    if (!xnHeavyOn() && !strncmp(s, "# only with XNATIVE_HEAVY=1", 27)) return;
    if (*s != '#' && n > 1u) {
      if (n < sizeof line) { memcpy(line, s, n); line[n] = 0; }
      if (n < sizeof line && g_ntext < NB_TEXT_MAX && execNbTextParse(line, &g_text[g_ntext].plan, &g_text[g_ntext].nslots, &g_text[g_ntext].p)) g_ntext++;
      else fprintf(stderr, "[TEXT_FACTS] a line that can't be read: %.40s\n", s);
    }
    s += n + (nl != NULL);
    if (!nl) break;
  }
}
const VariantProof *execNbTextFacts(uint64_t plan, uint32_t nslots) {
  static pthread_once_t once = PTHREAD_ONCE_INIT;
  pthread_once(&once, nbTextLoad);
  for (uint32_t i = 0; i < g_ntext; i++) if (g_text[i].plan == plan && g_text[i].nslots == nslots) return &g_text[i].p;
  return NULL;
}
int execNbTextHolds(const ExecNbCtx *ctx, const ExecBind *b, const ExecStageData *sd, const ExecStream *s, const VariantProof *req, VariantProof *seen) {
  for (uint32_t i = 0; i < req->n_min_bufs; i++) {
    const VariantMinBuf *m = &req->min_bufs[i];
    if (m->bp_slot != 0xfffeu) continue;
    uint32_t w[4];
    vproofMergeMinBuf(seen, 0xfffeu, m->user_word, m->first_byte, execNbReadGuestDesc(ctx, b, sd, s, m->user_word, m->first_byte & ~3u, w, 4u) ? v2PlainDwords(w, m->first_byte & 1u) : 0u);
  }
  return execNbProofSatisfies(seen, req);
}
void execNbTextWhy(const ExecNbCtx *ctx, const ExecBind *b, const ExecStageData *sd, const ExecStream *s, const VariantProof *req, const VariantProof *seen) {
  static _Atomic uint32_t said;
  if (atomic_fetch_add_explicit(&said, 1u, memory_order_relaxed) >= 64u) return;
  char l[1024];
  int n = snprintf(l, sizeof l, "[TEXT_FACTS] plan %016llx: other data than expected, the version without facts draws.", (unsigned long long)ctx->plan_hash);
  static const char *const kName[6] = {"null", "nonnull", "float", "uint", "sint", "linear"};
  const uint64_t *const r[6] = {req->null_mask, req->nonnull_mask, req->float_view_mask, req->uint_view_mask, req->sint_view_mask, req->linear_buf_mask};
  const uint64_t *const o[6] = {seen->null_mask, seen->nonnull_mask, seen->float_view_mask, seen->uint_view_mask, seen->sint_view_mask, seen->linear_buf_mask};
  for (int k = 0; k < 24 && n < (int)sizeof l - 120; k++) {
    const uint64_t miss = r[k / 4][k % 4] & ~o[k / 4][k % 4];
    if (miss) n += snprintf(l + n, sizeof l - (size_t)n, " %s%d %llx", kName[k / 4], k % 4, (unsigned long long)miss);
  }
  for (uint32_t i = 0; i < req->n_min_bufs && n < (int)sizeof l - 120; i++) {
    const VariantMinBuf *m = &req->min_bufs[i];
    const uint32_t have = vproofLookupMinBuf(seen, m->bp_slot, m->user_word, m->first_byte);
    if (have >= m->min_bytes) continue;
    n += snprintf(l + n, sizeof l - (size_t)n, " %x:%u:%u=%u(%u)", m->bp_slot, m->user_word, m->first_byte, have, m->min_bytes);
    uint32_t w[4];
    if (m->bp_slot == 0xfffeu && execNbReadGuestDesc(ctx, b, sd, s, m->user_word, m->first_byte & ~3u, w, 4u))
      n += snprintf(l + n, sizeof l - (size_t)n, "[%08x %08x %08x %08x]", w[0], w[1], w[2], w[3]);
  }
  fprintf(stderr, "%s\n", l);
}

int execNbReadGuestDesc(const ExecNbCtx *ctx,
                        const ExecBind *b,
                        const ExecStageData *sd,
                        const ExecStream *s,
                        uint16_t user_word,
                        uint32_t first_byte,
                        uint32_t *out_words,
                        uint32_t nwords) {
  if (!ctx || !ctx->mem || !b || !sd || !s || !out_words || !nwords || nwords > 8u) return 0;
  if (ctx->dirty && ctx->dirty->overflow_ticket > ctx->ended_ticket) return refused(ctx->dirty, ctx->ended_ticket, 0, 0);
  if (!s->upload || sd->user_at > s->upload_bytes) return 0;
  const uint32_t *user = (const uint32_t *)((const uint8_t *)s->upload + sd->user_at);
  uint32_t avail_user = (uint32_t)((s->upload_bytes - sd->user_at) / 4u);
  uint32_t nuser = (sd->user_words > 0u && sd->user_words < avail_user) ? sd->user_words : avail_user;
  if (user_word >= nuser) return 0;
  const uint64_t desc_va = execNbDescVa(b->view_heap, b->sampler_heap, user[user_word], first_byte);
  return execNbReadDescChecked(ctx->mem, ctx->dirty, ctx->ended_ticket, desc_va, out_words, nwords);
}

void execNbBufDecode(const uint32_t w[4], const uint64_t *win, NativeSlot *out) {
  uint32_t v[8] = { w[0], w[1], w[2], w[3], 0u, 0u, 0u, 0u };
  NbSlotAux aux = { 0u, UINT32_MAX, 0u, 0u };
  (void)nbDecodeSlot(NULL, 0u, BIND_OP_BUFFER, v, win, 0u, 0u, 0u, NULL, 0ull, NULL, out, &aux);
}

int execNbReadDescsChecked(Mem *mem, const ExecNbDirtyTracker *dt, uint64_t ended, uint32_t n, const uint64_t *va,
                           const uint8_t *nw, uint32_t (*out)[8]) {
  if (dt && dt->overflow_ticket > ended) return refused(dt, ended, 0, 0);
  const ExecNbDirtyTracker *const t = dt && dt->count > 0u ? dt : NULL;
  const int page_ok = t && t->wide_ticket <= ended;
  uint64_t clean = UINT64_MAX;
  NbPinCache pc = { mem, MEM_NONE, NULL };
  int ok = 1;
  for (uint32_t i = 0; i < n && ok; i++) {
    const uint64_t bytes = (uint64_t)nw[i] * 4ull;
    if (t && va[i] >= 0x1000ull) {   // execNbResolveEx's hazard check
      const uint64_t pg = va[i] / MEM_PAGE;
      const int whole = bytes <= MEM_PAGE - va[i] % MEM_PAGE;
      if (!whole || pg != clean) {
        if (whole && page_ok && t->page_ticket[pg % EXEC_NB_DIRTY_BUCKETS] <= ended) clean = pg;
        else if (dirtyOverlaps(t, ended, va[i], bytes)) { ok = refused(t, ended, va[i], bytes); break; }
      }
    }
    ok = readGuestDescWordsPc(&pc, va[i], out[i], nw[i]);
  }
  nbPinRelease(&pc);
  return ok;
}

int execNbReadDescChecked(Mem *mem, const ExecNbDirtyTracker *dt, uint64_t ended, uint64_t va, uint32_t *out,
                          uint32_t n) {
  if (!mem || !out || !n || n > 8u) return 0;
  if (dt && dt->overflow_ticket > ended) return refused(dt, ended, 0, 0);
  if (dt && dt->count > 0u && va >= 0x1000ull && dirtyOverlaps(dt, ended, va, (uint64_t)n * 4ull)) return refused(dt, ended, va, (uint64_t)n * 4ull);
  return readGuestDescWords(mem, va, out, n);
}

uint32_t execNbReadGuestCb(const ExecNbCtx *ctx,
                           const ExecBind *b,
                           const ExecStageData *sd,
                           const ExecStream *s,
                           uint16_t user_word,
                           uint32_t first_byte,
                           void *out,
                           uint32_t max_bytes,
                           uint64_t *out_va,
                           uint64_t *out_size) {
  if (out_va) *out_va = 0ull;
  if (out_size) *out_size = 0ull;
  if (!out || !max_bytes) return 0u;
  uint32_t w[4] = {0u, 0u, 0u, 0u};
  if (!execNbReadGuestDesc(ctx, b, sd, s, user_word, first_byte, w, 4u)) return 0u;
  // == execNbResolveEx BIND_OP_CB (the shared execNbCb* decode): 48-bit V# base (dword aligned), stride *
  // num_records (or bytes when stride 0), then the 40-bit guest VA canonicalized with the heap high word.
  const uint64_t t = execNbCbGuestVa(w, b->view_heap, b->sampler_heap);
  const uint64_t sz = execNbCbBytes(w);
  if (out_va) *out_va = t;
  if (out_size) *out_size = sz;
  if (t < 0x1000ull || !sz) return 0u;
  uint32_t n = sz < (uint64_t)max_bytes ? (uint32_t)sz : max_bytes;
  n &= ~3u;
  if (!n || t < MEM_LO || t > MEM_HI - n) return 0u;
  if (ctx->dirty && (ctx->dirty->count > 0u || ctx->dirty->overflow_ticket > ctx->ended_ticket) &&
      dirtyOverlaps(ctx->dirty, ctx->ended_ticket, t, n))
    return 0u;
  uint8_t *dst = (uint8_t *)out;
  for (uint32_t k = 0; k < n;) {
    uint64_t a = t + k, off = a & (MEM_PAGE - 1ull);
    uint32_t chunk = (uint32_t)((MEM_PAGE - off) < (uint64_t)(n - k) ? (MEM_PAGE - off) : (uint64_t)(n - k));
    uint32_t p = memGpuPageAt(ctx->mem, a);
    if (p == MEM_NONE) return 0u;   // unlike descriptors, an unmapped CB page is not zeros: refuse
    const uint8_t *base = (const uint8_t *)memPagePinRead(ctx->mem, p, (uint32_t)off, chunk);
    if (!base) return 0u;
    memcpy(dst + k, base + off, chunk);
    memPageUnpin(ctx->mem, p);
    k += chunk;
  }
  return n;
}
