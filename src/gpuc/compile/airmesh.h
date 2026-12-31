// airmesh.h: what gpuFinalizeMeshLibrary does with metal-objdump, metal-as and metallib, on the bitcode itself (airlib.h): the same three changes under the same conditions.
// 1. a doubled clip distance varying leaves the vertex list, the varyings behind it move down by one; 2. the clip distances go to the end of that list; 3. the position is marked invariant.
#pragma once
#include "airlib.h"
typedef struct {
  Air *a; AirItem *mod, *meta, **type; uint32_t ntype;
  AirItem **note; uint32_t nnote, nstr; const uint8_t **str; uint32_t *nstrb;   // every note (metadata) by its number; the first nstr are texts
  uint32_t nval, room; uint8_t *isI32; uint32_t *i32;   // module values: whole numbers of 32 bits and their value
  const char *why;
} AirMesh;
static int airNo(AirMesh *m, const char *why) { m->why = why; return 0; }
static AirItem *airIn(AirItem *me, uint32_t id) { for (uint32_t i = 0; i < me->nin; i++) if (me->in[i].kind == AIR_BLOCK && me->in[i].id == id) return &me->in[i]; return NULL; }
static uint32_t airWord(uint64_t v) { return (uint32_t)(v & 1u ? 0u - (v >> 1) : v >> 1); }
static int airNoteCounts(const AirItem *r) { return r->kind == AIR_REC && r->id != 4u && r->id != 6u && r->id != 10u && r->id != 35u && r->id != 36u && r->id != 38u && r->id != 39u; }
static int airIsI32(const AirMesh *m, uint64_t t) { return t < m->ntype && m->type[t]->id == 7u && m->type[t]->n == 1u && m->type[t]->op[0] == 32u; }
static int airValues(AirMesh *m, const AirItem *consts, uint32_t *n, uint8_t *is, uint32_t *v, uint32_t room) {
  uint64_t t = UINT64_MAX;
  for (uint32_t i = 0; i < consts->nin; i++) {
    const AirItem *r = &consts->in[i]; if (r->kind != AIR_REC) continue;
    if (r->id == 1u) { t = r->n ? r->op[0] : UINT64_MAX; continue; }
    if (*n >= room) return 0;
    if (airIsI32(m, t) && ((r->id == 4u && r->n == 1u) || r->id == 2u)) { is[*n] = 1; v[*n] = r->id == 2u ? 0u : airWord(r->op[0]); }
    ++*n;
  }
  return 1;
}
static uint32_t airCount(const AirItem *b) { uint32_t n = b->nin; for (uint32_t i = 0; i < b->nin; i++) if (b->in[i].kind == AIR_BLOCK) n += airCount(&b->in[i]); return n; }
static int airMeshRead(AirMesh *m) {
  Air *a = m->a; m->mod = airIn(&a->top, AIR_B_MODULE); if (!m->mod) return airNo(m, "no module");
  m->meta = airIn(m->mod, AIR_B_META); AirItem *t = airIn(m->mod, AIR_B_TYPE); if (!m->meta || !t) return airNo(m, "no notes or types");
  m->type = airGet(a, (t->nin + 1u) * sizeof *m->type); if (!m->type) return 0;
  for (uint32_t i = 0; i < t->nin; i++) if (t->in[i].kind == AIR_REC && t->in[i].id != 1u && t->in[i].id != 19u) m->type[m->ntype++] = &t->in[i];
  AirItem *s = NULL; uint32_t blocks = 0;
  for (uint32_t i = 0; i < m->mod->nin; i++) blocks += m->mod->in[i].kind == AIR_BLOCK && m->mod->in[i].id == AIR_B_META;
  for (uint32_t i = 0; i < m->meta->nin; i++) { AirItem *r = &m->meta->in[i]; if (r->kind == AIR_REC && r->id == 35u) { if (s || m->nnote) return airNo(m, "texts not in front"); s = r; m->nnote = (uint32_t)(r->n == 2u ? r->op[0] : 0u); } else if (airNoteCounts(r)) m->nnote++; }
  if (blocks != 1u || !s || s->n != 2u || !s->blob || s->op[0] > s->nblob * 8ull || s->op[1] > s->nblob) return airNo(m, "texts of the notes");
  m->nstr = (uint32_t)s->op[0]; m->str = airGet(a, (m->nstr + 1u) * sizeof *m->str); m->nstrb = airGet(a, (m->nstr + 1u) * 4u); m->note = airGet(a, (m->nnote + 1u) * sizeof *m->note);
  if (a->bad) return airNo(m, "memory");
  Air l = {.b = s->blob, .end = s->op[1] * 8u}; size_t at = s->op[1];   // the lengths, then the letters
  for (uint32_t i = 0; i < m->nstr; i++) { const uint64_t z = airVbr(&l, 6); if (l.bad || z > s->nblob - at) return airNo(m, "texts of the notes"); m->str[i] = s->blob + at; m->nstrb[i] = (uint32_t)z; at += z; }
  uint32_t k = m->nstr; for (uint32_t i = 0; i < m->meta->nin; i++) if (airNoteCounts(&m->meta->in[i])) m->note[k++] = &m->meta->in[i];
  m->room = airCount(m->mod) + 1u; m->isI32 = airGet(a, m->room); m->i32 = airGet(a, m->room * 4u); if (a->bad) return airNo(m, "memory");
  for (uint32_t i = 0; i < m->mod->nin; i++) {
    AirItem *r = &m->mod->in[i];
    if (r->kind == AIR_REC && (r->id == 7u || r->id == 8u || r->id == 9u || r->id == 14u || r->id == 15u)) m->nval++;
    if (r->kind == AIR_BLOCK && r->id == AIR_B_CONST && !airValues(m, r, &m->nval, m->isI32, m->i32, m->room)) return airNo(m, "values");
  }
  return 1;
}
// Operands of a note are note numbers plus one, 0 is none.
static int airText(const AirMesh *m, uint64_t op, const char *t) { const size_t n = strlen(t); return op && op <= m->nstr && m->nstrb[op - 1u] == n && !memcmp(m->str[op - 1u], t, n); }
static int airIsNode(const AirMesh *m, uint64_t op) { return op > m->nstr && op <= m->nnote && (m->note[op - 1u]->id == 3u || m->note[op - 1u]->id == 5u); }
static int airNumber(const AirMesh *m, uint64_t op, uint32_t *v) {
  if (op <= m->nstr || op > m->nnote) return 0;
  const AirItem *r = m->note[op - 1u]; if (r->id != 2u || r->n != 2u || r->op[1] >= m->nval || !m->isI32[r->op[1]]) return 0;
  *v = m->i32[r->op[1]]; return 1;
}
static AirItem *airFirst(const AirMesh *m, const char *t, uint32_t *many) {   // the node that begins with this text
  AirItem *f = NULL; uint32_t n = 0;
  for (uint32_t i = m->nstr; i < m->nnote; i++) if (airIsNode(m, i + 1u) && m->note[i]->n && airText(m, m->note[i]->op[0], t)) { if (!f) f = m->note[i]; n++; }
  if (many) *many = n;
  return f;
}
static uint64_t airNewNote(AirMesh *m, uint32_t code, const uint64_t *op, uint32_t n) {   // at the end, so no number moves; returns its operand
  AirItem *r = airAdd(m->a, m->meta); if (!r) return 0;
  const uint32_t have = m->meta->nin; m->nnote++;
  *r = (AirItem){.kind = AIR_REC, .id = code, .ab = 3, .n = n, .op = airGet(m->a, (n + 1u) * 8u)}; if (!r->op) return 0;
  memcpy(r->op, op, n * 8u); (void)have;
  return m->nnote;
}
static uint64_t airNoteOf(AirMesh *m, uint32_t v) {   // the note "i32 v"
  for (uint32_t i = m->nstr; i < m->nnote; i++) { uint32_t x; if (m->note[i] && airNumber(m, i + 1u, &x) && x == v) return i + 1u; }
  for (uint32_t i = 0; i < m->nval; i++) if (m->isI32[i] && m->i32[i] == v) {
    uint32_t t = 0; while (t < m->ntype && !airIsI32(m, t)) t++;
    const uint64_t op[2] = {t, i}; return t < m->ntype ? airNewNote(m, 2, op, 2) : 0u;
  }
  return 0;
}
static AirItem *airList(AirMesh *m) { AirItem *t = airFirst(m, "air.mesh_type_info", NULL); return t && t->n > 1u && airIsNode(m, t->op[1]) ? m->note[t->op[1] - 1u] : NULL; }
// Does this instruction make a value? Calls: *call is the type of what is called.
static int airMakes(const AirMesh *m, const AirItem *r, const AirItem **call) {
  *call = NULL;
  switch (r->id) {
    case 1: case 10: case 11: case 12: case 15: case 24: case 33: case 35: case 36: case 39: case 44: case 45: case 55: case 60: return 0;
    case 34: {
      if (r->n < 4u) return -1;
      const uint32_t k = r->op[1] >> 17 & 1u ? 3u : 2u; if (!(r->op[1] >> 15 & 1u) || r->op[k] >= m->ntype) return -1;
      const AirItem *t = m->type[r->op[k]]; if (t->id != 21u || t->n < 2u || t->op[1] >= m->ntype) return -1;
      *call = t; return m->type[t->op[1]]->id != 2u;
    }
    case 5: case 31: case 40: case 47: case 48: case 49: case 50: case 51: case 52: case 57: return -1;   // calls that may be left by an exception: never seen here
    default: return 1;
  }
}
// The calls of functions whose name begins so: `each` gets the call and its second argument, a whole number, and may name another one. 0: something isn't understood.
typedef struct { uint32_t slot, count, written; int move; } AirClip;
static int airCalls(AirMesh *m, AirClip *c) {
  const AirItem *names = airIn(&m->a->top, AIR_B_STRTAB); if (!names || !names->nin || !names->in[names->nin - 1u].blob) return airNo(m, "names");
  names = &names->in[names->nin - 1u];
  uint32_t nglob = 0, body = 0; uint8_t *kind = airGet(m->a, m->nval + 1u); const AirItem **fn = airGet(m->a, (m->nval + 1u) * sizeof *fn); if (!kind || !fn) return airNo(m, "memory");
  uint32_t nfn = 0;
  static const char kVar[] = "air.set_vertex_data_mesh.", kClip[] = "air.set_clip_distance_mesh";
  for (uint32_t i = 0; i < m->mod->nin; i++) {
    const AirItem *r = &m->mod->in[i]; if (r->kind != AIR_REC || !(r->id == 7u || r->id == 8u || r->id == 9u || r->id == 14u || r->id == 15u)) continue;
    if (nglob >= m->nval) return airNo(m, "values");
    if (r->id == 8u) {
      if (r->n < 5u || r->op[0] > names->nblob || r->op[1] > names->nblob - r->op[0]) return airNo(m, "names");
      const uint8_t *s = names->blob + r->op[0]; const uint64_t z = r->op[1];
      if (z > sizeof kVar - 1u && !memcmp(s, kVar, sizeof kVar - 1u)) kind[nglob] = 1;
      if (z == sizeof kClip - 1u && !memcmp(s, kClip, z)) kind[nglob] = 2;
      if (!r->op[4]) fn[nfn++] = r;
    }
    nglob++;
  }
  for (uint32_t i = 0; i < m->mod->nin; i++) {
    AirItem *f = &m->mod->in[i]; if (f->kind != AIR_BLOCK || f->id != AIR_B_FUNC) continue;
    if (body == nfn) return airNo(m, "functions");
    uint64_t ty = fn[body++]->op[2]; if (ty < m->ntype && m->type[ty]->id == 8u) ty = m->type[ty]->op[0];
    if (ty >= m->ntype || m->type[ty]->id != 21u || m->type[ty]->n < 2u) return airNo(m, "functions");
    const uint32_t room = m->nval + airCount(f) + m->type[ty]->n; uint8_t *is = airGet(m->a, room); uint32_t *v = airGet(m->a, room * 4u); if (m->a->bad) return airNo(m, "memory");
    memcpy(is, m->isI32, m->nval); memcpy(v, m->i32, m->nval * 4u); uint32_t nv = m->nval + m->type[ty]->n - 2u, known = 0;
    for (uint32_t k = 0; k < f->nin; k++) {
      AirItem *r = &f->in[k];
      if (r->kind == AIR_BLOCK) { if (r->id == AIR_B_CONST && !airValues(m, r, &nv, is, v, room)) return airNo(m, "values"); known = nv; continue; }
      if (r->kind != AIR_REC) continue;
      const AirItem *t; const int makes = airMakes(m, r, &t); if (makes < 0) return airNo(m, "an instruction");
      if (t) {
        const uint32_t at = r->op[1] >> 17 & 1u ? 4u : 3u; if (r->n <= at) return airNo(m, "a call");
        const uint32_t callee = nv - (uint32_t)r->op[at], what = callee < nglob ? kind[callee] : 0u;
        if (what) {
          if (r->n < at + 3u) return airNo(m, "a call");
          const uint32_t arg = nv - (uint32_t)r->op[at + 2u]; if (arg >= room || !is[arg]) return airNo(m, "a varying without a fixed number");
          if (what == 2u) { if (v[arg] >= c->count) return airNo(m, "a clip distance too many"); c->written |= 1u << v[arg]; }
          else {
            if (v[arg] >= 32u || v[arg] == c->slot) return airNo(m, "the doubled clip distance is written");
            if (c->move && v[arg] > c->slot) {
              uint32_t q = 0; const uint32_t top = known ? known : m->nval; while (q < top && !(is[q] && v[q] == v[arg] - 1u)) q++;
              if (q == top) return airNo(m, "a number that isn't there");
              r->op[at + 2u] = (uint32_t)(nv - q);
            }
          }
        }
      }
      if (makes) { if (nv >= room) return airNo(m, "values"); nv++; }
    }
  }
  return 1;
}
static int airClipOnce(AirMesh *m) {
  uint32_t dup = UINT32_MAX, n = 0, at = UINT32_MAX, count = 0, slot = 0, many = 0; static const char kUser[] = "user(sv_clipdistance";
  for (uint32_t i = 0; i < m->nstr; i++) if (m->nstrb[i] >= sizeof kUser - 1u && !memcmp(m->str[i], kUser, sizeof kUser - 1u)) { n++; if (airText(m, i + 1u, "user(sv_clipdistance0)")) dup = i + 1u; }
  if (dup == UINT32_MAX) return 1;
  AirItem *list = airList(m), *node = NULL, *clip = airFirst(m, "air.clip_distance", NULL); if (n != 1u || !list || !clip) return airNo(m, "clip distances");
  for (uint32_t i = m->nstr; i < m->nnote; i++) if (airIsNode(m, i + 1u)) for (uint32_t k = 0; k < m->note[i]->n; k++) if (m->note[i]->op[k] == dup) { node = m->note[i]; at = i + 1u; many++; }
  if (many != 1u || node->n < 2u || !airText(m, node->op[0], "air.mesh_vertex_data") || !airNumber(m, node->op[1], &slot) || slot >= 32u) return airNo(m, "clip distances");
  for (uint32_t k = 0; k + 1u < clip->n; k++) if (airText(m, clip->op[k], "air.clip_distance_array_size")) (void)airNumber(m, clip->op[k + 1u], &count);
  if (!count || count > 4u) return airNo(m, "clip distances");
  uint32_t ref = 0; while (ref < list->n && list->op[ref] != at) ref++;
  if (!ref || ref == list->n) return airNo(m, "clip distances");
  AirClip c = {.slot = slot, .count = count};
  if (!airCalls(m, &c)) return 0;
  if (c.written != (1u << count) - 1u) return airNo(m, "a clip distance is never written");
  c.move = 1; if (!airCalls(m, &c)) return 0;
  for (uint32_t k = ref; k + 1u < list->n; k++) list->op[k] = list->op[k + 1u];
  list->n--;
  const uint32_t all = m->nnote;   // new notes come behind
  uint64_t to[32] = {0};
  for (uint32_t i = m->nstr; i < all; i++) {
    uint32_t v; if (!airIsNode(m, i + 1u) || m->note[i]->n < 2u || !airText(m, m->note[i]->op[0], "air.mesh_vertex_data")) continue;
    if (!airNumber(m, m->note[i]->op[1], &v) || v >= 32u) return airNo(m, "a varying's number");
    if (v > slot) to[v] = 1;
  }
  for (uint32_t v = 1; v < 32u; v++) if (to[v]) { const uint32_t was = m->nnote; to[v] = airNoteOf(m, v - 1u); if (!to[v]) return airNo(m, "a number that isn't there"); if (m->nnote != was) return airNo(m, "a new number"); }
  for (uint32_t i = m->nstr; i < all; i++) { uint32_t v; if (airIsNode(m, i + 1u) && m->note[i]->n > 1u && airText(m, m->note[i]->op[0], "air.mesh_vertex_data") && airNumber(m, m->note[i]->op[1], &v) && v > slot) m->note[i]->op[1] = to[v]; }
  return 1;
}
static void airClipLast(AirMesh *m) {
  AirItem *clip = airFirst(m, "air.clip_distance", NULL), *list = airList(m); if (!clip || !list) return;
  uint32_t id = 0; for (uint32_t i = m->nstr; i < m->nnote; i++) if (m->note[i] == clip) id = i + 1u;
  for (uint32_t k = 0; k < list->n; k++) if (list->op[k] == id) { for (; k + 1u < list->n; k++) list->op[k] = list->op[k + 1u]; list->op[list->n - 1u] = id; return; }
}
static int airInvariant(AirMesh *m) {
  uint32_t n; AirItem *p = airFirst(m, "air.position", &n); if (n != 1u || p->n < 2u) return airNo(m, "the position");
  int mesh = 0; for (uint32_t i = 0; i < m->meta->nin; i++) { const AirItem *r = &m->meta->in[i]; if (r->kind == AIR_REC && r->id == 4u && r->n == 8u) { mesh = 1; for (uint32_t k = 0; k < 8u; k++) mesh &= r->op[k] == (uint8_t)"air.mesh"[k]; if (mesh) break; } }
  if (!mesh) return airNo(m, "not a mesh shader");
  if (airText(m, p->op[1], "air.invariant")) return 1;
  if (!airText(m, p->op[1], "air.arg_type_name")) return airNo(m, "the position");
  for (uint32_t i = 0; i < m->mod->nin; i++) if (m->mod->in[i].kind == AIR_BLOCK && m->mod->in[i].id == AIR_B_FUNC && airIn(&m->mod->in[i], AIR_B_META)) return airNo(m, "notes inside a function");   // their numbers go on behind the module's
  uint64_t id = 0; for (uint32_t i = 0; i < m->nstr; i++) if (airText(m, i + 1u, "air.invariant")) id = i + 1u;
  uint64_t *op = airGet(m->a, (p->n + 1u) * 8u); if (!op) return airNo(m, "memory");
  op[0] = p->op[0]; memcpy(op + 2, p->op + 1, (p->n - 1u) * 8u);
  const uint32_t code = p->id, cnt = p->n + 1u; (void)code; p->op = op; p->n = cnt;   // before the list of notes grows and moves
  if (!id) { uint64_t t[13]; for (uint32_t k = 0; k < 13u; k++) t[k] = (uint8_t)"air.invariant"[k]; id = airNewNote(m, 1, t, 13); }
  if (!id) return airNo(m, "memory");
  op[1] = id; return 1;
}
// 1: *lib is the finished library; 0: untouched, *why says what wasn't understood.
static int airMeshFinish(uint8_t **lib, size_t *size, const char **why) {
  AirMesh m = {.a = airRead(*lib, *size)}; int ok = 0; size_t n = 0; uint8_t *o = NULL; m.why = m.a ? "" : "the library's form";
  if (m.a && airMeshRead(&m) && airClipOnce(&m)) { airClipLast(&m); ok = airInvariant(&m); }
  if (ok && !(o = airWrite(m.a, *lib, *size, &n))) { ok = 0; m.why = "writing"; }
  if (ok) { free(*lib); *lib = o; *size = n; }
  *why = m.why; airFree(m.a);
  return ok;
}
