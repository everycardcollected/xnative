// airfence.h: a barrier within the group in place of a fence for the whole device, on the bitcode of a finished library (airlib.h).
// Apple's converter makes every group barrier that also orders buffers and pictures into two calls: air.atomic.fence(7, 4, 3), a fence for the whole device, and air.wg.barrier(0, 1), which orders nothing.
// Swapping the first argument of the two gives fence(0, 4, 3), which orders nothing, and wg.barrier(7, 1): buffers, group memory and pictures, among the threads of the group. That is all s_barrier promises.
// Only for a program that doesn't talk to other groups (the caller knows). 264c5807: .0345 ms to .0295 (gap-teach-t3, 30 Dec 2026). Not understood: 0, and nothing is changed.
#pragma once
#include "airmesh.h"
static int airFenceSwap(AirMesh *m) {   // how many pairs, or -1
  const AirItem *names = airIn(&m->a->top, AIR_B_STRTAB); if (!names || !names->nin || !names->in[names->nin - 1u].blob) return airNo(m, "names") - 1;
  names = &names->in[names->nin - 1u];
  uint32_t nglob = 0, nfn = 0, body = 0; int done = 0; uint8_t *kind = airGet(m->a, m->nval + 1u); const AirItem **fn = airGet(m->a, (m->nval + 1u) * sizeof *fn); if (!kind || !fn) return airNo(m, "memory") - 1;
  static const char kFence[] = "air.atomic.fence", kBar[] = "air.wg.barrier";
  for (uint32_t i = 0; i < m->mod->nin; i++) {
    const AirItem *r = &m->mod->in[i]; if (r->kind != AIR_REC || !(r->id == 7u || r->id == 8u || r->id == 9u || r->id == 14u || r->id == 15u)) continue;
    if (nglob >= m->nval) return airNo(m, "values") - 1;
    if (r->id == 8u) {
      if (r->n < 5u || r->op[0] > names->nblob || r->op[1] > names->nblob - r->op[0]) return airNo(m, "names") - 1;
      const uint8_t *s = names->blob + r->op[0]; const uint64_t z = r->op[1];
      kind[nglob] = z == sizeof kFence - 1u && !memcmp(s, kFence, z) ? 1u : z == sizeof kBar - 1u && !memcmp(s, kBar, z) ? 2u : 0u;
      if (!r->op[4]) fn[nfn++] = r;
    }
    nglob++;
  }
  for (uint32_t i = 0; i < m->mod->nin; i++) {
    AirItem *f = &m->mod->in[i]; if (f->kind != AIR_BLOCK || f->id != AIR_B_FUNC) continue;
    if (body == nfn) return airNo(m, "functions") - 1;
    uint64_t ty = fn[body++]->op[2]; if (ty < m->ntype && m->type[ty]->id == 8u) ty = m->type[ty]->op[0];
    if (ty >= m->ntype || m->type[ty]->id != 21u || m->type[ty]->n < 2u) return airNo(m, "functions") - 1;
    const uint32_t room = m->nval + airCount(f) + m->type[ty]->n; uint8_t *is = airGet(m->a, room); uint32_t *v = airGet(m->a, room * 4u); if (m->a->bad) return airNo(m, "memory") - 1;
    memcpy(is, m->isI32, m->nval); memcpy(v, m->i32, m->nval * 4u); uint32_t nv = m->nval + m->type[ty]->n - 2u; AirItem *was = NULL; uint32_t wasAt = 0;
    for (uint32_t k = 0; k < f->nin; k++) {
      AirItem *r = &f->in[k];
      if (r->kind == AIR_BLOCK) { if (r->id == AIR_B_CONST && !airValues(m, r, &nv, is, v, room)) return airNo(m, "values") - 1; continue; }
      if (r->kind != AIR_REC || r->id == 35u || r->id == 33u) continue;   // the last two: a line of the source, not an instruction
      const AirItem *t; const int makes = airMakes(m, r, &t); if (makes < 0) return airNo(m, "an instruction") - 1;
      AirItem *fence = NULL; uint32_t at = 0;
      if (t) {
        at = r->op[1] >> 17 & 1u ? 4u : 3u; if (r->n <= at) return airNo(m, "a call") - 1;
        const uint32_t callee = nv - (uint32_t)r->op[at], what = callee < nglob ? kind[callee] : 0u;
        #define ARG(rec, a, i) ((rec)->op[(a) + 1u + (i)] <= nv ? nv - (uint32_t)(rec)->op[(a) + 1u + (i)] : room)
        #define IS(x, w) ((x) < room && is[x] && v[x] == (w))
        if (what && !makes) {
          if (what == 1u && r->n == at + 4u && IS(ARG(r, at, 0), 7u) && IS(ARG(r, at, 1), 4u) && IS(ARG(r, at, 2), 3u)) fence = r;
          if (what == 2u && was && r->n == at + 3u && IS(ARG(r, at, 0), 0u) && IS(ARG(r, at, 1), 1u)) { const uint64_t x = was->op[wasAt + 1u]; was->op[wasAt + 1u] = r->op[at + 1u]; r->op[at + 1u] = x; done++; }   // both count from nv
        }
        #undef ARG
        #undef IS
      }
      was = fence; wasAt = at;
      if (makes) { if (nv >= room) return airNo(m, "values") - 1; nv++; }
    }
  }
  return done;
}
// The library in *lib with every such pair swapped: how many. 0: left as it was, and *why says so if something wasn't understood.
static int airFenceNear(uint8_t **lib, size_t *size, const char **why) {
  AirMesh m; memset(&m, 0, sizeof m); m.why = ""; m.a = airRead(*lib, *size); if (!m.a) { *why = "the library can't be read"; return 0; }
  int n = airMeshRead(&m) ? airFenceSwap(&m) : -1; size_t z; uint8_t *o = n > 0 ? airWrite(m.a, *lib, *size, &z) : NULL;
  if (o) { free(*lib); *lib = o; *size = z; } else if (n > 0) { n = 0; m.why = "it can't be written"; }
  *why = m.why; airFree(m.a); return n > 0 ? n : 0;
}
