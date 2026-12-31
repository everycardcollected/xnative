// What a dispatch's textures add to the barrier bookkeeping: xn_bd_tex_of (exec_bd_tex.h) against a plain version of the same, written out below.
// Lists and notes have to be the same bit for bit. test_exec_bd_tex          the comparison test_exec_bd_tex --neg    three planted faults, each has
// to be found test_exec_bd_tex --time   ns per texture, plain version and xn_bd_tex_of (built with -O2 and without a sanitizer)
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
static uint32_t g_neg;
#define XN_BD_TEX_NEG g_neg
#include "../src/exec/exec_bd_tex.h"

// exec.c links against Mem; nothing here reaches it.
MemErr memGpuMap(Mem *m, uint64_t va, const uint32_t *pages, uint32_t n, uint64_t before) { (void)m; (void)va; (void)pages; (void)n; (void)before; return MEM_OK; }
uint64_t memGpuAddr(Mem *m, uint64_t va, uint64_t bytes) { (void)m; (void)bytes; return va; }
uint32_t memGpuPageAt(Mem *m, uint64_t va) { (void)m; (void)va; return MEM_NONE; }
const void *memPagePin(Mem *m, uint32_t page) { (void)m; (void)page; return NULL; }
#include "mem_pin_mock.h"
void memPageUnpin(Mem *m, uint32_t page) { (void)m; (void)page; }
int memZeroClean(Mem *m) { (void)m; return 1; }
const char *memText(MemErr e) { (void)e; return "ok"; }
MemErr memGpuSubmit(Mem *m, void *queue, uint64_t ticket, int *barrier) { (void)m; (void)queue; (void)ticket; if (barrier) *barrier = 0; return MEM_OK; }
MemErr memGpuSubmitEx(Mem *m, void *queue, uint64_t ticket, int *barrier, const MemSubmitHw0 *hw0) { (void)hw0; return memGpuSubmit(m, queue, ticket, barrier); }
void memGpuEnded(Mem *m, uint64_t ticket, int failed) { (void)m; (void)ticket; (void)failed; }

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)
enum { ROOTS = 30000, VIEWS = 40000, ALL = ROOTS + VIEWS, PER_SET = 8, ROUNDS = 15 };
static ExecHandle roots[ROOTS], all[ALL + 2];
static XnBdLease *leases;
static uint64_t rs = 0x9e3779b97f4a7c15ull;
static uint32_t rnd(uint32_t n) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return n ? (uint32_t)((rs >> 20) % n) : 0; }

// The plain version: note_obj_hw2_upload, bd_tex_root, bd_tex_box, tex_sl_guest_range, without ExecMetal.
static uint64_t old_ev(const ExecObject *o) {
  if (!o) return 0;
  uint64_t ev = atomic_load_explicit(&((ExecObject *)o)->last_upload_hw2_ev, memory_order_acquire);
  if (o->view && o->parent) {
    const ExecObject *po = execObjectRaw(o->parent);
    if (po) {
      uint64_t pev = atomic_load_explicit(&((ExecObject *)po)->last_upload_hw2_ev, memory_order_acquire);
      if (pev > ev) ev = pev;
    }
  }
  return ev;
}
static uint64_t old_root(ExecHandle h) {
  for (uint32_t k = 0; h && k < 8u; k++) {
    const ExecObject *o = execObject(h);
    if (!o) return 0ull;
    if (!o->view || !o->parent) return (uint64_t)h;
    h = o->parent;
  }
  return 0ull;
}
static uint64_t old_box(ExecHandle h, uint64_t key, uint32_t want_ty, int boxes) {
  if (!boxes || want_ty == 0u || want_ty == 1u) return XN_BD_BOX_FULL;
  const ExecObject *v = execObject(h);
  if (!v || !v->view || (uint64_t)v->parent != key) return XN_BD_BOX_FULL;
  if (v->type == 0u || v->type == 1u) return XN_BD_BOX_FULL;
  const ExecObject *r = execObject((ExecHandle)key);
  if (!r || r->type == 0u || r->type == 1u || !v->levels || !v->slices || (uint64_t)v->base_level + v->levels > r->levels) return XN_BD_BOX_FULL;
  if (r->type == 7u) return xn_bd_box(v->base_level, v->levels, 0u, 65535u);
  if ((uint64_t)v->base_slice + v->slices > r->slices) return XN_BD_BOX_FULL;
  return xn_bd_box(v->base_level, v->levels, v->base_slice, v->slices);
}
static int old_lin(ExecHandle h, uint64_t *va, uint64_t *bytes) {
  const ExecObject *o = h ? execObject(h) : NULL;
  const XnBdLease *l = (o && o->kind == EXEC_TEXTURE) ? (const XnBdLease *)o->lin : NULL;
  if (!l || !l->b.length || l->va + l->b.length < l->va) return 0;
  *va = l->va; *bytes = l->b.length;
  return 1;
}

// bd_coll_tex with either half. Buffers go in by guest address: the walk over the pages is the same for both.
typedef struct { uint64_t ev; const ExecObject *root; uint32_t touched, unknown; } Notes;
static void add(XnBdAcc *a, Notes *n, uint64_t key, uint64_t box, int lin, uint64_t va, uint64_t bytes, int wr) {
  if (!key) { n->unknown += (uint32_t)wr; xn_bd_widen_tex_sl(a, wr, XN_BD_WHY_TEX_NULL, 1); return; }
  xn_bd_acc_tex_r_box(a, key, box);
  if (wr) xn_bd_acc_tex_w_box(a, key, box);
  if (!lin) return;
  n->touched += (uint32_t)wr;
  xn_bd_acc_buf_r(a, va, va + bytes);
  if (wr) xn_bd_acc_buf_w(a, va, va + bytes);
}
static __attribute__((noinline)) void coll_old(XnBdAcc *a, Notes *n, ExecHandle h, int wr, uint32_t want_ty, int boxes) {
  if (h) { const uint64_t ev = old_ev(execObject(h)); if (ev > n->ev) n->ev = ev; }
  const uint64_t key = old_root(h);
  if (!key) { add(a, n, 0, 0, 0, 0, 0, wr); return; }
  const uint64_t box = old_box(h, key, want_ty, boxes);
  uint64_t va = 0, bytes = 0;
  const int lin = old_lin((ExecHandle)key, &va, &bytes);
  n->root = execObject((ExecHandle)key);   // with shared ray tracing heaps
  add(a, n, key, box, lin, va, bytes, wr);
}
static __attribute__((noinline)) void coll_new(XnBdAcc *a, Notes *n, ExecHandle h, int wr, uint32_t want_ty, int boxes) {
  const XnBdTexOf t = xn_bd_tex_of(h, want_ty, boxes, 1);
  if (t.up_ev > n->ev) n->ev = t.up_ev;
  if (t.root) n->root = t.root;
  add(a, n, t.key, t.box, t.lin_n != 0, t.lin_va, t.lin_n, wr);
}
static int same(const XnBdAcc *a, const XnBdAcc *b) {
  return !memcmp(a, b, XN_BD_ACC_HDR) && !memcmp(a->br, b->br, a->nbr * sizeof *a->br) && !memcmp(a->bw, b->bw, a->nbw * sizeof *a->bw) &&
         !memcmp(a->tr, b->tr, a->ntr * sizeof *a->tr) && !memcmp(a->trb, b->trb, a->ntr * sizeof *a->trb) &&
         !memcmp(a->tw, b->tw, a->ntw * sizeof *a->tw) && !memcmp(a->twb, b->twb, a->ntw * sizeof *a->twb);
}
static int same_notes(const Notes *a, const Notes *b) { return a->ev == b->ev && a->root == b->root && a->touched == b->touched && a->unknown == b->unknown; }

// the objects
static const uint32_t types[] = {0, 1, 2, 2, 2, 3, 7};   // 1D, 1D array, 2D (most), 2D array, 3D
static uint32_t a_type(void) { return types[rnd(sizeof types / sizeof *types)]; }
static ExecHandle make(const ExecObject *o) { const ExecHandle h = execAdd(NULL, o); CHECK(h); execObjectRaw(h)->self_handle = h; return h; }
static uint32_t reclaimed;
static void die(ExecHandle h, int reclaim) {
  atomic_store_explicit(&execObjectRaw(h)->alive, 0u, memory_order_release);
  if (reclaim) reclaimed += (uint32_t)execReclaimHandle(h);
}
static void make_all(void) {
  CHECK((leases = calloc(ROOTS, sizeof *leases)));
  for (uint32_t i = 0; i < ROOTS; i++) {
    ExecObject o; memset(&o, 0, sizeof o);
    o.kind = EXEC_TEXTURE; o.type = a_type(); o.levels = 1 + rnd(12); o.slices = 1 + rnd(6); o.depth = o.samples = 1; o.width = o.height = 256;
    if (!rnd(4)) atomic_store(&o.last_upload_hw2_ev, 1 + rnd(1000000));
    if (!rnd(8)) {   // linear; now and then a lease without a length or past the end of the address space
      leases[i].va = rnd(50) ? 0x400000000ull + (uint64_t)rnd(1u << 20) * 4096 : UINT64_MAX - 100;
      leases[i].b.length = rnd(20) ? 4096ull * (1 + rnd(64)) : 0;
      o.lin = &leases[i];
    }
    all[i] = roots[i] = make(&o);
  }
  for (uint32_t i = 0; i < VIEWS; i++) {
    const uint32_t deep = !rnd(100);   // a view of a view: nobody makes one, but the plain walk allows it
    const ExecHandle up = deep && i ? all[ROOTS + rnd(i)] : roots[rnd(ROOTS)];
    ExecObject o = *execObjectRaw(up);
    o.view = 1; o.parent = up; o.lin = NULL;
    o.type = rnd(4) ? o.type : a_type();
    o.base_level = rnd(o.levels); o.base_slice = rnd(o.slices);
    // Most fit into the storage, some reach past its end, some have no size.
    o.levels = rnd(20) ? 1 + rnd(o.levels - o.base_level) : rnd(3) * 9;
    o.slices = rnd(20) ? 1 + rnd(o.slices - o.base_slice) : rnd(3) * 9;
    atomic_store(&o.last_upload_hw2_ev, rnd(4) ? 0 : 1 + rnd(1000000));
    all[ROOTS + i] = make(&o);
  }
  // A chain longer than the walk goes.
  ExecHandle h = roots[0];
  for (uint32_t i = 0; i < 10; i++) { ExecObject o = *execObjectRaw(h); o.view = 1; o.parent = h; o.lin = NULL; h = all[ALL - 10 + i] = make(&o); }
  all[ALL] = 0; all[ALL + 1] = (1u << 28) - 1;   // none, and one that was never made
}
static void kill_some(void) {   // storages that are gone while a view still names them, and dead views
  for (uint32_t i = 0; i < ROOTS / 50; i++) { const ExecHandle h = roots[1 + rnd(ROOTS - 1)]; if (execObject(h)) die(h, i & 1); }
  for (uint32_t i = 0; i < VIEWS / 50; i++) { const ExecHandle h = all[ROOTS + rnd(VIEWS - 10)]; if (execObject(h)) die(h, i & 1); }
}
static void shuffle(ExecHandle *v, uint32_t n) { for (uint32_t i = n; i > 1; i--) { const uint32_t j = rnd(i); const ExecHandle t = v[i - 1]; v[i - 1] = v[j]; v[j] = t; } }

// How many sets differ. Up to 40 textures each, so that some lists overflow.
static uint32_t compare(uint32_t sets) {
  uint32_t bad = 0;
  XnBdAcc a, b;
  for (uint32_t s = 0; s < sets; s++) {
    xn_bd_acc_clear(&a); xn_bd_acc_clear(&b);
    Notes na = {0}, nb = {0};
    const uint32_t n = 1 + rnd(rnd(10) ? PER_SET : 40);
    for (uint32_t i = 0; i < n; i++) {
      const ExecHandle h = all[rnd(ALL + 2)];
      const int wr = !rnd(4), boxes = rnd(8) != 0;
      const uint32_t ty = a_type();
      coll_old(&a, &na, h, wr, ty, boxes);
      coll_new(&b, &nb, h, wr, ty, boxes);
    }
    if (!same(&a, &b) || !same_notes(&na, &nb)) bad++;
  }
  return bad;
}

// ns per texture
static uint64_t now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static int by_size(const void *a, const void *b) { const double x = *(const double *)a, y = *(const double *)b; return (x > y) - (x < y); }
static volatile uint64_t sink;
// warm: view and storage have just been looked at, as the binding does right before in the game. Then the time of the looking alone is taken off.
static double pass(int which, int warm, const ExecHandle *v, uint32_t n) {
  XnBdAcc a; Notes notes = {0};
  uint64_t sum = 0;
  const uint64_t t0 = now();
  for (uint32_t i = 0; i < n; i++) {
    if (i % PER_SET == 0) { sum += i ? a.ntr : 0; xn_bd_acc_clear(&a); }
    if (warm) {
      const ExecObject *o = execObject(v[i]), *p = o->parent ? execObject(o->parent) : o;
      sum += o->levels + (p ? p->levels + (p->lin != NULL) + old_ev(p) : 0) + old_ev(o);
    }
    if (which == 1) coll_old(&a, &notes, v[i], 0, 2, 1);
    if (which == 2) coll_new(&a, &notes, v[i], 0, 2, 1);
  }
  const uint64_t t1 = now();
  sink += sum + notes.ev;
  return (double)(t1 - t0) / n;
}
static void time_it(void) {
  static ExecHandle v[VIEWS];
  memcpy(v, all + ROOTS, sizeof v);
  printf("%u objects of %zu bytes, %u views in random order, %u per set\n", ALL, sizeof(ExecObject), VIEWS - 10, PER_SET);
  for (int warm = 0; warm < 2; warm++) {
    double t[3][ROUNDS];
    for (uint32_t r = 0; r < ROUNDS; r++)
      for (uint32_t k = 0; k < 3; k++) { shuffle(v, VIEWS - 10); const int which = (int)((r + k) % 3); t[which][r] = pass(which, warm, v, VIEWS - 10); }
    for (uint32_t k = 0; k < 3; k++) qsort(t[k], ROUNDS, sizeof(double), by_size);
    const double base = t[0][ROUNDS / 2], o = t[1][ROUNDS / 2] - base, n = t[2][ROUNDS / 2] - base;
    printf("%s: old %.1f ns, new %.1f ns per texture, %.1f saved (middle of %d rounds; old from %.1f to %.1f, new from %.1f to %.1f)\n",
           warm ? "just looked at (nearer to the game)" : "not in the cache", o, n, o - n, ROUNDS, t[1][0] - base, t[1][ROUNDS - 1] - base, t[2][0] - base, t[2][ROUNDS - 1] - base);
  }
  // The copy of the finished list.
  XnBdAcc a, b; xn_bd_acc_clear(&a);
  for (uint32_t i = 0; i < PER_SET; i++) { xn_bd_acc_tex_r(&a, i + 1); xn_bd_acc_buf_r(&a, i * 8192ull, i * 8192ull + 4096); }
  const uint64_t t0 = now();
  for (uint32_t i = 0; i < 10000000; i++) { xn_bd_acc_copy(&b, &a); __asm__ volatile("" : : "r"(&b) : "memory"); }
  printf("copy of a list with %u textures and %u ranges: %.1f ns per dispatch\n", a.ntr, a.nbr, (double)(now() - t0) / 1e7);
  // The counter in bd_coll_tex: one more plain addition in memory. Next to a list being filled, and alone (a chain: each waits for the one before).
  static uint64_t count; double with[ROUNDS], without[ROUNDS];
  for (uint32_t r = 0; r < ROUNDS; r++) for (uint32_t k = 0; k < 2; k++) {
    const uint32_t on = (r + k) & 1;
    const uint64_t t2 = now();
    for (uint32_t i = 0; i < 4000000; i++) {
      if (i % PER_SET == 0) xn_bd_acc_clear(&a);
      if (on) count++;
      __asm__ volatile("" : : "r"(&count) : "memory");
      xn_bd_acc_tex_r(&a, i % PER_SET + 1);
    }
    (on ? with : without)[r] = (double)(now() - t2) / 4e6;
  }
  qsort(with, ROUNDS, sizeof(double), by_size); qsort(without, ROUNDS, sizeof(double), by_size);
  const uint64_t t3 = now();
  for (uint32_t i = 0; i < 100000000; i++) { count++; __asm__ volatile("" : : "r"(&count) : "memory"); }
  printf("one counter: %.2f ns beside a list, %.2f ns alone\n", with[ROUNDS / 2] - without[ROUNDS / 2], (double)(now() - t3) / 1e8);
}

int main(int argc, char **argv) {
  make_all();
  if (argc > 1 && !strcmp(argv[1], "--time")) { time_it(); return 0; }
  if (argc > 1 && !strcmp(argv[1], "--neg")) {
    static const struct { const char *name; uint32_t neg; } negs[] = {
      {"box from the view's own size", XN_BD_TEX_NEG_BOX}, {"parent not followed", XN_BD_TEX_NEG_PARENT}, {"linear bytes left out", XN_BD_TEX_NEG_LIN}};
    uint32_t found = 0;
    for (uint32_t i = 0; i < 3; i++) {
      g_neg = negs[i].neg;
      const uint32_t bad = compare(20000);
      printf("planted: %s: %u of 20000 sets differ%s\n", negs[i].name, bad, bad ? "" : ", NOT FOUND");
      found += bad != 0;
    }
    printf("test_exec_bd_tex: %u of 3 planted faults found\n", found);
    return found != 3;
  }
  const uint32_t live = compare(100000);
  kill_some();
  CHECK(reclaimed);
  const uint32_t dead = compare(100000);
  printf("test_exec_bd_tex: %u of 100000 sets differ, %u of 100000 with dead objects among them\n", live, dead);
  return live || dead;
}
