// Exec_rt_places.h. XNATIVE_RT_PLACES_LOG=1, a log only: could a big ray scene be updated in place instead of being built anew in every
// frame? Two questions, both answered for each build of a scene with RPL_MIN or more objects:
// 1. Is the game's object list, read by the processor while the build is encoded, the one the GPU then converts?  rplDiffer
// 2. How many objects are the ones of the build before (standing still or moved, once the camera's own motion is taken out), and how many
//    are new? A place in the scene could stay with the first kind.  rplMatch
// No Metal in here: tests/unit/test_rt_places.c.
#ifndef XNATIVE_EXEC_RT_PLACES_H
#define XNATIVE_EXEC_RT_PLACES_H
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "gpu_abi.h"

enum { RPL_MIN = 64 };
static const float kRplStill = 0.05f, kRplNear = 8.0f;   // metres

// D3D12_RAYTRACING_INSTANCE_DESC
typedef struct { float row[12]; uint32_t id_mask, contribution_flags; uint64_t blas; } RplDesc;
_Static_assert(sizeof(RplDesc) == 64, "the game's object");
static inline uint64_t rplMesh(const RplDesc *d) { return d->blas & 0xffffffff00ull; }
static inline int rplLive(const RplDesc *d) { return (d->id_mask >> 24) && rplMesh(d) >= 0x10000ull; }

// What the GPU's conversion left of object i (its metadata and rows) against the processor's copy. 0: the same. It writes no metadata for
// an object without a known mesh, and neither metadata nor rows for one that is off, so for those less can be compared:
// *part is 1 when only the rows told, 2 when nothing was left to compare.
enum { RPL_ROWS = 1, RPL_ID = 2, RPL_FLAGS = 4, RPL_MESH = 8, RPL_ON = 16 };
static inline uint32_t rplDiffer(const RplDesc *d, const GpuRtInstMeta *m, const float rows[12], int *part) {
  const int live = rplLive(d), known = m->inst_node_ptr != 0u;
  uint32_t r = 0;
  *part = 0;
  if (!live) { if (known) return RPL_ON; *part = 2; return 0; }
  if (memcmp(d->row, rows, sizeof d->row)) r |= RPL_ROWS;
  if (!known) { *part = 1; return r; }
  if (d->id_mask != m->word0) r |= RPL_ID;
  if (d->contribution_flags != m->word1) r |= RPL_FLAGS;
  if ((uint32_t)(rplMesh(d) >> 8) != m->blas_base_shr8) r |= RPL_MESH;
  return r;
}

typedef struct { uint32_t mesh, used; float p[3]; uint64_t map; } RplObj;   // map: which build of the mesh; 0 when it was not there
typedef struct {
  uint32_t still, moved, fresh, gone, remade;   // remade: kept its place, but the mesh was built or moved in memory since
  uint32_t sure;                                // objects the camera's motion was taken from; under 3 it counts as none
  float cam[3], farthest;
} RplMatch;

static int rplOrder(const void *a, const void *b) {
  const RplObj *x = a, *y = b;
  if (x->mesh != y->mesh) return x->mesh < y->mesh ? -1 : 1;
  return (x->p[0] > y->p[0]) - (x->p[0] < y->p[0]);
}
static int rplFloat(const void *a, const void *b) { const float x = *(const float *)a, y = *(const float *)b; return (x > y) - (x < y); }
static inline uint32_t rplGroup(const RplObj *o, uint32_t n, uint32_t i) { uint32_t e = i; while (e < n && o[e].mesh == o[i].mesh) e++; return e; }

// The nearest free old object within r of `o`, or UINT32_MAX.
static uint32_t rplNearest(const RplObj *was, uint32_t a, uint32_t b, const RplObj *o, float r, float *dist) {
  uint32_t lo = a, hi = b, best = UINT32_MAX;
  while (lo < hi) { const uint32_t mid = (lo + hi) / 2u; if (was[mid].p[0] < o->p[0] - r) lo = mid + 1u; else hi = mid; }
  float d2 = r * r;
  for (uint32_t i = lo; i < b && was[i].p[0] <= o->p[0] + r; i++) {
    if (was[i].used) continue;
    const float x = was[i].p[0] - o->p[0], y = was[i].p[1] - o->p[1], z = was[i].p[2] - o->p[2], q = x * x + y * y + z * z;
    if (q <= d2) { d2 = q; best = i; }
  }
  *dist = sqrtf(d2);
  return best;
}

// Both lists are sorted here, and `was` is shifted by the camera's motion. 0: no memory.
static int rplMatch(RplObj *was, uint32_t nwas, RplObj *now, uint32_t nnow, RplMatch *out) {
  *out = (RplMatch){0};
  qsort(was, nwas, sizeof *was, rplOrder);
  qsort(now, nnow, sizeof *now, rplOrder);
  for (uint32_t i = 0; i < nwas; i++) was[i].used = 0u;
  for (uint32_t i = 0; i < nnow; i++) now[i].used = 0u;
  const uint32_t most = nwas < nnow ? nwas : nnow;
  float *d = malloc(((size_t)most + 1u) * 3u * sizeof *d);
  if (!d) return 0;
  // The camera: the middle move of the objects that are alone with their mesh, before and now.
  uint32_t n = 0;
  for (uint32_t i = 0, j = 0; i < nwas && j < nnow;) {
    const uint32_t ie = rplGroup(was, nwas, i), je = rplGroup(now, nnow, j);
    if (was[i].mesh < now[j].mesh) { i = ie; continue; }
    if (was[i].mesh > now[j].mesh) { j = je; continue; }
    if (ie == i + 1u && je == j + 1u) { for (int k = 0; k < 3; k++) d[(size_t)k * most + n] = now[j].p[k] - was[i].p[k]; n++; }
    i = ie; j = je;
  }
  out->sure = n;
  if (n >= 3u) for (int k = 0; k < 3; k++) { qsort(d + (size_t)k * most, n, sizeof *d, rplFloat); out->cam[k] = d[(size_t)k * most + n / 2u]; }
  free(d);
  for (uint32_t i = 0; i < nwas; i++) for (int k = 0; k < 3; k++) was[i].p[k] += out->cam[k];

  for (int pass = 0; pass < 2; pass++) {   // first all that stand still, so that none of them loses its place to one that moves
    const float r = pass ? kRplNear : kRplStill;
    for (uint32_t i = 0, j = 0; i < nwas && j < nnow;) {
      const uint32_t ie = rplGroup(was, nwas, i), je = rplGroup(now, nnow, j);
      if (was[i].mesh < now[j].mesh) { i = ie; continue; }
      if (was[i].mesh > now[j].mesh) { j = je; continue; }
      for (; j < je; j++) {
        float dist;
        const uint32_t at = now[j].used ? UINT32_MAX : rplNearest(was, i, ie, &now[j], r, &dist);
        if (at == UINT32_MAX) continue;
        was[at].used = now[j].used = 1u;
        if (pass) out->moved++; else out->still++;
        if (dist > out->farthest) out->farthest = dist;
        if (was[at].map != now[j].map) out->remade++;
      }
      i = ie;
    }
  }
  out->fresh = nnow - out->still - out->moved;
  out->gone = nwas - out->still - out->moved;
  return 1;
}

// RT_PLACES: a big ray scene updated in place. Every object keeps its place in the structure from frame to frame, so that the tree made
// for the frames before still fits. This part only chooses places. A poor choice makes a looser tree and never a wrong picture: the
// transform, mask, mesh and number of every object are written anew for every build, by the GPU, from the game's own list. The game's
// number of an object goes along as the descriptor's user instance id, and that is what every ray shader reads.
enum { RPP_LEAST = 512, RPP_UPDATES = 8, RPP_NEW = 90 };   // updates and new objects between two full builds
static const uint32_t kRppNone = UINT32_MAX;
typedef struct {
  RplDesc *at;             // by place: what stands there, or what stood there last (its mask does not count)
  uint8_t *live;           // by place
  uint32_t *order;         // the places of the last list's objects, in the order of that list
  uint32_t *place;         // object of this list -> place, or kRppNone for one that no ray can meet
  uint32_t *next, *slot;   // by place, by object
  uint32_t *cell, *cnext;  // the quick search: by hash of mesh and spot, by place
  uint32_t *key, *head, *was, *now, *from;   // by hash slot: mesh, chain of places, how many before and now, where to look first
  float *move;
  RplDesc *empty;          // out: the places without an object; id_mask is the place
  uint32_t nempty, norder, cap, room, hashes;
  uint32_t updates, fresh; // since the last full build
  uint32_t still, moved, news, gone;   // of the last plan, for the log
  int slow;                // in: 1 searches through all objects of a mesh for each one: 14 ms a scene downtown at night
  uint64_t steps;          // of the last plan: places looked at
  int full;                // out: 1 build in full, 0 update
  const char *why;
} RppScene;

static void rppFree(RppScene *s) {
  free(s->at); free(s->live); free(s->order); free(s->place); free(s->next); free(s->slot); free(s->key); free(s->head); free(s->was); free(s->now); free(s->from);
  free(s->cell); free(s->cnext); free(s->move); free(s->empty);
  const int slow = s->slow;
  *s = (RppScene){.slow = slow};
}
static inline uint32_t rppCap(uint32_t n) { const uint32_t more = n / 16u > 64u ? n / 16u : 64u; return (n + more + 63u) & ~63u; }
static int rppRoom(RppScene *s, uint32_t n) {   // for lists of n objects; what is known of the places is lost when it grows
  const uint32_t want = rppCap(n);
  if (want <= s->room) return 1;
  rppFree(s);
  const uint32_t r = want + want / 4u;
  uint32_t h = 1024u;
  while (h < r * 2u) h *= 2u;
  s->at = calloc(r, sizeof *s->at); s->live = calloc(r, 1); s->order = calloc(r, 4); s->place = calloc(r, 4); s->next = calloc(r, 4); s->slot = calloc(r, 4);
  s->key = calloc(h, 4); s->head = calloc(h, 4); s->was = calloc(h, 4); s->now = calloc(h, 4); s->from = calloc(h, 4); s->cell = calloc(h, 4); s->cnext = calloc(r, 4);
  s->move = calloc((size_t)r * 3u, sizeof *s->move); s->empty = calloc(r, sizeof *s->empty);
  if (!s->at || !s->live || !s->order || !s->place || !s->next || !s->slot || !s->key || !s->head || !s->was || !s->now || !s->from || !s->cell || !s->cnext || !s->move || !s->empty) { rppFree(s); return 0; }
  s->room = r; s->hashes = h;
  return 1;
}
static inline uint32_t rppSlot(RppScene *s, uint32_t mesh) {   // mesh is never 0
  uint32_t h = (mesh * 0x9e3779b1u) >> 7 & (s->hashes - 1u);
  while (s->key[h] && s->key[h] != mesh) h = (h + 1u) & (s->hashes - 1u);
  s->key[h] = mesh;
  return h;
}
static inline uint32_t rppMesh(const RplDesc *d) { return (uint32_t)(rplMesh(d) >> 8); }
static inline float rppFar(const RplDesc *was, const float cam[3], const RplDesc *now) {
  const float x = was->row[3] + cam[0] - now->row[3], y = was->row[7] + cam[1] - now->row[7], z = was->row[11] + cam[2] - now->row[11];
  return x * x + y * y + z * z;
}
// A finite matrix that isn't flat; the same test as the GPU's (rt_inst_matrix_ok), handed in so that this file needs no Metal text.
typedef unsigned (*RppMatrixOk)(const float *m);

// Everything in the order of the list, with room between: the full build.
static void rppAnew(RppScene *s, const RplDesc *l, uint32_t n, const char *why) {
  s->cap = rppCap(n); s->full = 1; s->why = why; s->updates = s->fresh = 0u; s->norder = 0u;
  memset(s->live, 0, s->cap);
  for (uint32_t i = 0; i < n; i++) {
    if (s->place[i] == kRppNone) continue;
    const uint32_t p = s->norder;
    s->place[i] = p; s->order[s->norder++] = p; s->live[p] = 1u; s->at[p] = l[i];
  }
  // The free places are spread over the scene: each stands inside an object, a tenth of its size.
  const uint32_t spare = s->cap - s->norder;
  for (uint32_t k = 0; k < spare; k++) {
    RplDesc *d = &s->at[s->norder + k];
    *d = s->at[(uint32_t)((uint64_t)k * s->norder / spare)];
    for (int r = 0; r < 3; r++) for (int c = 0; c < 3; c++) d->row[r * 4 + c] *= 0.1f;
  }
}
// The quick search. Downtown at night a scene holds a great many objects of one mesh, and many of them are not where the list's order has them.
// An object that stands still is found by its spot: boxes of 12.5 cm, so that everything within kRplStill is in the 8 boxes nearest to it.
enum { RPP_MOST = 300000 };   // looks for a whole plan, about 1 ms: after that nobody looks on and the scene is built in full
enum { RPP_LOOK = 128 };   // of the objects of its mesh that are left, a moved one looks at this many, from where the last one was found
static const float kRppBox = 0.125f, kRppWide = 1.0f;   // metres; the wide boxes are for the moved ones
static inline int32_t rppBox(float x, float box, int *side) {
  const float q = fabsf(x) < 1e6f ? x / box : 0.0f, f = floorf(q);   // not a number: box 0
  *side = q - f < 0.5f ? -1 : 1;
  return (int32_t)f;
}
static inline uint32_t rppBoxHash(const RppScene *s, uint32_t mesh, int32_t x, int32_t y, int32_t z) {
  uint32_t h = mesh * 0x9e3779b1u ^ (uint32_t)x * 0x85ebca6bu ^ (uint32_t)y * 0xc2b2ae35u ^ (uint32_t)z * 0x27d4eb2fu;
  h ^= h >> 15; h *= 0x2c1b3c6du; h ^= h >> 13;
  return h & (s->hashes - 1u);
}
static void rppBoxes(RppScene *s, const float cam[3], float box) {
  memset(s->cell, 255, s->hashes * 4u);
  for (uint32_t k = s->norder; k-- > 0;) {
    const uint32_t p = s->order[k];
    if (s->live[p] != 2u) continue;
    const RplDesc *d = &s->at[p];
    int side;
    const uint32_t h = rppBoxHash(s, rppMesh(d), rppBox(d->row[3] + cam[0], box, &side), rppBox(d->row[7] + cam[1], box, &side), rppBox(d->row[11] + cam[2], box, &side));
    s->cnext[p] = s->cell[h]; s->cell[h] = p;
  }
}
static uint32_t rppStill(RppScene *s, const float cam[3], const RplDesc *d) {
  int sx, sy, sz;
  const int32_t x = rppBox(d->row[3], kRppBox, &sx), y = rppBox(d->row[7], kRppBox, &sy), z = rppBox(d->row[11], kRppBox, &sz);
  const uint32_t mesh = rppMesh(d);
  for (int c = 0; c < 8; c++) {
    uint32_t *at = &s->cell[rppBoxHash(s, mesh, c & 1 ? x + sx : x, c & 2 ? y + sy : y, c & 4 ? z + sz : z)];
    for (uint32_t looks = 0; *at != kRppNone && looks < RPP_LOOK;) {
      const uint32_t p = *at;
      s->steps++;
      if (s->live[p] != 2u) { *at = s->cnext[p]; continue; }   // taken: nobody has to pass it again
      if (rppMesh(&s->at[p]) == mesh && rppFar(&s->at[p], cam, d) <= kRplStill * kRplStill) { *at = s->cnext[p]; return p; }
      at = &s->cnext[p]; looks++;
    }
  }
  return kRppNone;
}
// The nearest of its mesh in the 27 wide boxes around it.
static uint32_t rppMoved(RppScene *s, const float cam[3], const RplDesc *d) {
  int side;
  const int32_t x = rppBox(d->row[3], kRppWide, &side), y = rppBox(d->row[7], kRppWide, &side), z = rppBox(d->row[11], kRppWide, &side);
  const uint32_t mesh = rppMesh(d);
  uint32_t best = kRppNone, looks = 0;
  float d2 = kRplNear * kRplNear;
  for (int c = 0; c < 27; c++) {
    uint32_t *at = &s->cell[rppBoxHash(s, mesh, x + c % 3 - 1, y + c / 3 % 3 - 1, z + c / 9 - 1)];
    while (*at != kRppNone && looks < RPP_LOOK) {
      const uint32_t p = *at;
      s->steps++;
      if (s->live[p] != 2u) { *at = s->cnext[p]; continue; }
      if (rppMesh(&s->at[p]) == mesh) { const float q = rppFar(&s->at[p], cam, d); if (q <= d2) { d2 = q; best = p; } }
      at = &s->cnext[p]; looks++;
    }
  }
  return best;
}
static void rppQuick(RppScene *s, const RplDesc *l, uint32_t n, uint32_t m, const float cam[3]) {
  int boxes = 0;
  for (uint32_t i = 0; i < n && s->steps <= RPP_MOST; i++) {
    if (s->place[i] != kRppNone - 1u) continue;
    uint32_t *from = &s->from[s->slot[i]], p;
    while (*from != kRppNone && s->live[*from] != 2u) { *from = s->next[*from]; s->steps++; }
    p = *from;   // lists keep their order: mostly it is this one
    s->steps++;
    if (p == kRppNone || !(rppFar(&s->at[p], cam, &l[i]) <= kRplStill * kRplStill)) {
      if (!boxes) { rppBoxes(s, cam, kRppBox); boxes = 1; }
      p = rppStill(s, cam, &l[i]);
      if (p == kRppNone) continue;
    }
    s->place[i] = p; s->live[p] = 1u; s->still++; *from = s->next[p];
  }
  if ((m - s->still) * 4u > m || s->steps > RPP_MOST) return;
  // The moved ones, among what is left of their mesh.
  memset(s->head, 255, s->hashes * 4u);
  for (uint32_t k = s->norder; k-- > 0;) {
    const uint32_t p = s->order[k];
    if (s->live[p] != 2u) continue;
    const uint32_t h = rppSlot(s, rppMesh(&s->at[p]));
    s->next[p] = s->head[h]; s->head[h] = p;
  }
  memcpy(s->from, s->head, s->hashes * 4u);
  if (s->still < m) rppBoxes(s, cam, kRppWide);
  for (uint32_t i = 0; i < n && s->steps <= RPP_MOST; i++) {
    if (s->place[i] != kRppNone - 1u) continue;
    const uint32_t h = s->slot[i];
    if (s->head[h] == kRppNone) continue;
    uint32_t best = rppMoved(s, cam, &l[i]), looks = 0;
    float d2 = kRplNear * kRplNear;
    for (int turn = 0; turn < 2 && best == kRppNone && looks < RPP_LOOK; turn++) {
      uint32_t *at = turn ? &s->head[h] : &s->from[h];
      const uint32_t end = turn ? s->from[h] : kRppNone;
      while (*at != kRppNone && *at != end && looks < RPP_LOOK) {
        const uint32_t p = *at;
        s->steps++;
        if (s->live[p] != 2u) { *at = s->next[p]; continue; }
        const float q = rppFar(&s->at[p], cam, &l[i]);
        if (q <= d2) { d2 = q; best = p; }
        at = &s->next[p]; looks++;
      }
    }
    if (best == kRppNone) continue;
    s->place[i] = best; s->live[best] = 1u; s->moved++; s->from[h] = s->next[best];
  }
}
// l: the game's list for this build. 0: nothing can be done with places here, build in full.
static int rppPlan(RppScene *s, const RplDesc *l, uint32_t n, RppMatrixOk ok, int known) {
  if (n < RPP_LEAST || !rppRoom(s, n)) return 0;
  uint32_t m = 0;
  if (!s->cap) known = 0;
  for (uint32_t i = 0; i < n; i++) { const int on = rplLive(&l[i]) && ok(l[i].row); s->place[i] = on ? 0u : kRppNone; m += (uint32_t)on; }
  if (!m) return 0;
  s->still = s->moved = s->news = s->gone = 0u; s->steps = 0u;
  const char *why = !known ? "first" : m > s->cap ? "room" : s->updates >= RPP_UPDATES ? "eight" : NULL;
  if (!why) {
    memset(s->key, 0, s->hashes * 4u); memset(s->was, 0, s->hashes * 4u); memset(s->now, 0, s->hashes * 4u); memset(s->head, 255, s->hashes * 4u);
    for (uint32_t k = s->norder; k-- > 0;) { const uint32_t p = s->order[k], h = rppSlot(s, rppMesh(&s->at[p])); s->next[p] = s->head[h]; s->head[h] = p; s->was[h]++; }
    for (uint32_t i = 0; i < n; i++) if (s->place[i] != kRppNone) { const uint32_t h = rppSlot(s, rppMesh(&l[i])); s->slot[i] = h; s->now[h]++; }
    memcpy(s->from, s->head, s->hashes * 4u);
    // The camera: the middle move of the objects that are alone with their mesh, before and now.
    float cam[3] = {0, 0, 0};
    uint32_t alone = 0;
    for (uint32_t i = 0; i < n; i++) {
      if (s->place[i] == kRppNone || s->was[s->slot[i]] != 1u || s->now[s->slot[i]] != 1u) continue;
      const RplDesc *w = &s->at[s->head[s->slot[i]]];
      for (int k = 0; k < 3; k++) s->move[(size_t)k * s->room + alone] = l[i].row[3 + 4 * k] - w->row[3 + 4 * k];
      alone++;
    }
    if (alone >= 3u) for (int k = 0; k < 3; k++) { float *v = s->move + (size_t)k * s->room; qsort(v, alone, sizeof *v, rplFloat); cam[k] = v[alone / 2u]; }
    for (uint32_t i = 0; i < n; i++) if (s->place[i] != kRppNone) s->place[i] = kRppNone - 1u;   // not yet
    for (uint32_t k = 0; k < s->norder; k++) s->live[s->order[k]] = 2u;                            // not yet
    if (!s->slow) rppQuick(s, l, n, m, cam);
    else for (int pass = 0; pass < 2 && !(pass && (m - s->still) * 4u > m); pass++) {   // first all that stand still, so that none of them loses its place to one that moves
      const float r = pass ? kRplNear * kRplNear : kRplStill * kRplStill;
      for (uint32_t i = 0; i < n; i++) {
        if (s->place[i] != kRppNone - 1u) continue;
        const uint32_t h = s->slot[i];
        uint32_t best = kRppNone;
        float d2 = r;
        // From where the last one of this mesh was found: lists keep their order. Then from the front.
        for (int turn = 0; turn < 2 && best == kRppNone; turn++)
          for (uint32_t p = turn || pass ? s->head[h] : s->from[h], end = turn && !pass ? s->from[h] : kRppNone; p != end && p != kRppNone; p = s->next[p]) {
            s->steps++;
            if (s->live[p] != 2u) continue;
            const float q = rppFar(&s->at[p], cam, &l[i]);
            if (q > d2) continue;
            d2 = q; best = p;
            if (!pass) break;
          }
        if (best == kRppNone) continue;
        s->place[i] = best; s->live[best] = 1u;
        if (pass) s->moved++; else { s->still++; s->from[h] = s->next[best]; }
      }
    }
    s->news = m - s->still - s->moved; s->gone = s->norder - s->still - s->moved;
    if (s->fresh + s->news > RPP_NEW || s->news * 16u > m || (!s->slow && s->steps > RPP_MOST)) why = "new";
    else {
      for (uint32_t p = 0; p < s->cap; p++) {   // what is free moves with the scene
        if (s->live[p] == 1u) continue;
        s->live[p] = 0u;
        for (int k = 0; k < 3; k++) s->at[p].row[3 + 4 * k] += cam[k];
      }
      const float none[3] = {0, 0, 0};
      uint32_t nfree = 0;   // s->next: nobody reads the chains any more
      if (s->news) for (uint32_t p = 0; p < s->cap; p++) if (!s->live[p]) s->next[nfree++] = p;
      if (s->news) for (uint32_t i = 0; i < n; i++) {
        if (s->place[i] != kRppNone - 1u) continue;
        uint32_t best = kRppNone;
        float d2 = INFINITY;
        for (uint32_t k = 0; k < nfree; k++) { const uint32_t p = s->next[k]; if (s->live[p]) continue; const float q = rppFar(&s->at[p], none, &l[i]); if (q < d2 || best == kRppNone) { d2 = q; best = p; } }
        s->place[i] = best; s->live[best] = 1u;   // there is one: m <= cap
      }
      s->norder = 0u; s->full = 0; s->why = "update"; s->updates++; s->fresh += s->news;
      uint32_t some = kRppNone;
      for (uint32_t i = 0; i < n; i++) if (s->place[i] != kRppNone) { s->at[s->place[i]] = l[i]; s->order[s->norder++] = s->place[i]; if (some == kRppNone) some = i; }
      for (uint32_t p = 0; p < s->cap; p++) {   // a free place keeps a real mesh that the scene uses now: never one that may be gone
        if (s->live[p]) continue;
        const uint32_t h = rppSlot(s, rppMesh(&s->at[p]));
        if (!s->now[h]) s->at[p].blas = l[some].blas;
      }
    }
  }
  if (why) rppAnew(s, l, n, why);
  s->nempty = 0u;
  for (uint32_t p = 0; p < s->cap; p++) if (!s->live[p]) { s->empty[s->nempty] = s->at[p]; s->empty[s->nempty++].id_mask = p; }
  return 1;
}
#endif
