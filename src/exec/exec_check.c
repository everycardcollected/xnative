// Validate streams and group their operations into encoders.
#include "exec_dev.h"
#include "mem.h"   // MEM_NONE (EXEC_MAPS_VA_FREE)
#include "tex.h"
#include <stdio.h>
#include <string.h>
typedef struct { const ExecStream *s; const char *why; int live; int dead, facts; } Check;
#define ALIVE(o, text) do { if (c->live && !(o)) { c->dead = 1; c->why = (text); return 0; } } while (0)
#define NEED(ok, text) do { if (!(ok)) { c->why = (text); return 0; } } while (0)
static int inside(uint64_t from, uint64_t n, uint64_t all) { return from <= all && n <= all - from; }
// Title memory: [512 GiB, 1 TiB - 4 GiB), mem's contract. Whether it is reserved is asked when it is encoded.
static int memory(uint64_t va, uint64_t bytes, uint32_t align) { return bytes && va % align == 0 && va >= 0x8000000000ull && va < 0xff00000000ull && bytes <= 0xff00000000ull - va; }

uint32_t execFormatBytes(uint32_t f, uint32_t plane, uint32_t *block) {
  *block = 1;
  if (f == 260) return plane == 1 ? 4 : plane == 2 ? 1 : 0;                    // Depth32Float_Stencil8
  if (f == 253 || f == 261) return plane == 1 ? 0 : 1;                         // Stencil8, its view
  if (f == 252) return plane == 2 ? 0 : 4;
  if (f == 250) return plane == 2 ? 0 : 2;
  if (plane) return 0;
  if (f >= 130 && f <= 153) { *block = 4; return f <= 131 || f == 140 || f == 141 ? 8 : 16; }  // BC
  return f >= 1 && f <= 14 ? 1 : f >= 20 && f <= 43 ? 2 : f >= 53 && f <= 94 ? 4 : f >= 103 && f <= 115 ? 8 : f >= 123 && f <= 125 ? 16 : 0;
}
static int depthFormat(uint32_t f) { return f == 250 || f == 252 || f == 260; }
static int stencilFormat(uint32_t f) { return f == 253 || f == 260 || f == 261; }
static uint32_t at(uint32_t size, uint32_t level) { return size >> level ? size >> level : 1; }
static uint32_t slices(const ExecObject *t, uint32_t level) { return t->type == 7 ? at(t->depth, level) : t->slices ? t->slices : 1; }
// What a live handle is, when asked with an executor. A dead one refuses nothing there: execSubmit aborts dead-handle for it.
static const ExecObject *object(Check *c, ExecHandle h, uint32_t kind) { const ExecObject *o = c->facts ? execObject(h) : NULL; return o && o->kind == kind ? o : NULL; }

static int bind(Check *c, uint32_t i, int compute) {
  const ExecStream *s = c->s;
  NEED(i < s->nbinds, "bind index");
  const ExecStageData *d[3] = {&s->binds[i].geometry, &s->binds[i].pixel, &s->binds[i].compute};
  for (int k = compute ? 2 : 0; k < (compute ? 3 : 2); k++)
    NEED(d[k]->user_at % 4 == 0 && inside(d[k]->user_at, 4ull * d[k]->user_words, s->upload_bytes), "user data outside the upload block");
  return 1;
}
static int indirect(Check *c, uint32_t flags, uint64_t args, uint32_t max, uint64_t count, uint32_t words) {
  if (!(flags & EXEC_DRAW_INDIRECT)) { NEED(!args && !max && !count, "indirect arguments on a direct command"); return 1; }
  NEED(max == 1 && !count, "indirect: more than one record or a count address");
  NEED(!(flags & EXEC_DRAW_THREADS), "indirect thread counts (Metal reads the group size behind them)");
  NEED(memory(args, 4 * words, 4), "indirect argument address");
  return 1;
}
// Metal makes a cut last group a smaller one. Only a cut along the group's last dimension above 1 leaves every other thread its place in
// the group; any other cut has no exact form.
static int groups(Check *c, const uint32_t count[3], uint32_t flags, const ExecObject *p) {
  if (flags & EXEC_DRAW_INDIRECT) return 1;
  if (!(flags & EXEC_DRAW_THREADS)) { NEED(count[0] <= 0x1000000u && count[1] <= 0x1000000u && count[2] <= 0x1000000u, "more than 16M groups in a dimension"); return 1; }
  if (!p) return 1;
  if (p->kind == EXEC_PIPE_COMPUTE) return 1; // compute partial threadgroups are masked in the shader entry, for any 1D/2D/3D cut
  int last = p->group[2] > 1 ? 2 : p->group[1] > 1 ? 1 : 0;
  for (int k = 0; k < 3; k++) NEED(k == last || count[k] % p->group[k] == 0, "a thread group cut in a dimension that is not its last");
  return 1;
}
static const ExecTarget *target(const ExecPass *p, int k) { return k < 8 ? &p->color[k] : k == 8 ? &p->depth : &p->stencil; }
static int draw(Check *c, const ExecPass *p, const ExecDraw *d) {
  const ExecStream *s = c->s;
  NEED(!(d->flags & ~(31u | EXEC_DRAW_DISABLED | EXEC_DRAW_LIVE | EXEC_DRAW_ARM_A | EXEC_DRAW_ARM_B | EXEC_DRAW_ARM_Z)), "draw flags");
  int indexed = d->flags & EXEC_DRAW_INDEXED, mesh = d->flags & EXEC_DRAW_MESH;
  NEED(!indexed || !mesh, "an indexed mesh draw"); NEED(mesh || !(d->flags & EXEC_DRAW_THREADS), "thread counts on a draw that is not a mesh draw");
  NEED(indexed || !(d->flags & EXEC_DRAW_INDEX32), "32-bit indices on a draw without indices");
  NEED(d->pipeline, "no pipeline"); NEED(d->raster < s->nrasters, "raster index");
  if (!bind(c, d->bind, 0)) return 0;
  const ExecRaster *r = &s->rasters[d->raster];
  NEED(r->shading_rate[0] == 1 && r->shading_rate[1] == 1, "a shading rate other than 1x1");
  NEED(r->cull <= 2 && r->front_ccw <= 1 && r->depth_clip <= 1, "raster state");
  if (mesh && execTopoWide(r->topology)) NEED(!(d->flags & EXEC_DRAW_THREADS), "thread counts on a widened mesh draw");
  if (!mesh) NEED((r->topology >= 1 && r->topology <= 5) || execTopoExpands(r->topology), "topology");
  NEED(d->query <= EXEC_QUERIES, "more occlusion slots than there are");
  if (!indirect(c, d->flags, d->args_va, d->args_max, d->count_va, mesh ? 3 : indexed ? 5 : 4)) return 0;
  uint32_t size = d->flags & EXEC_DRAW_INDEX32 ? 4 : 2;
  if (indexed) {
    NEED(memory(d->index_va, d->index_bytes, size) && d->index_bytes % size == 0, "index buffer");
    if (!(d->flags & EXEC_DRAW_INDIRECT)) { // past the buffer the console reads index 0; Metal gives vertex 0 and forgets the base
      NEED((uint64_t)d->first * size < d->index_bytes, "indices that begin past their buffer");
      NEED(!d->base_vertex || ((uint64_t)d->first + d->count[0]) * size <= d->index_bytes, "indices past their buffer with a base vertex");
    }
  }
  if (!mesh && r->topology == 17) {
    NEED(indexed || (d->flags & EXEC_DRAW_INDIRECT) || (d->first % 3 == 0 && d->count[0] <= UINT32_MAX / 2 && d->first <= UINT32_MAX / 2), "a rectangle list that does not begin on a rectangle");
  }
  const ExecObject *o = object(c, d->pipeline, EXEC_PIPE_GRAPHICS);
  ALIVE(o, "dead pipeline, or not one for draws");
  if (o) {
    // IBStripCutValue DISABLED (0) on indexed strips is accepted as well as all-ones; Metal always treats all-ones as a restart, which
    // strip indices do not otherwise contain.
    NEED(!indexed || (r->topology != 3 && r->topology != 5) || o->strip_cut == 0u || o->strip_cut == (size == 4 ? 2u : 1u), "a strip whose cut is not the index type's all-ones");
    NEED(!o->mesh == !mesh, "mesh draw and pipeline differ");
    if (p->depth.texture && p->depth.read_only) NEED(!o->depth_write, "a pipeline that writes depth in a pass that holds it read-only");
    if (p->stencil.texture && p->stencil.read_only) NEED(!o->stencil_write, "a pipeline that writes stencil in a pass that holds it read-only");
    for (int k = 0; k < 8; k++) {
      const ExecObject *t = p->color[k].texture ? object(c, p->color[k].texture, EXEC_TEXTURE) : NULL;
      NEED(!o->color[k] || (t && texMetalBacking(t->format, t->usage & 4u) == o->color[k]), "a target's format is not the pipeline's");
    }
  }
  return !mesh || groups(c, d->count, d->flags, o);
}
static int pass(Check *c, const ExecPass *p) {
  const ExecStream *s = c->s; int any = 0;
  NEED(inside(p->first_draw, p->draws, s->ndraws), "draw range"); NEED(p->layers <= 2048, "layers");
  for (int k = 0; k < 10; k++) {
    const ExecTarget *t = target(p, k); if (!t->texture) continue;
    any = 1; NEED(t->load <= EXEC_DISCARD, "load action");
    NEED(!t->read_only || k >= 8, "a colour target held read-only"); NEED(!t->read_only || (t->load == EXEC_LOAD && !t->discard_after), "a read-only plane cleared or discarded");
    const ExecObject *o = object(c, t->texture, EXEC_TEXTURE);
    ALIVE(o, "dead target"); if (!o) continue;
    NEED(o->samples <= 1, "a target with more than one sample"); NEED(o->usage & 4, "a target that is not made as one");
    NEED(k == 8 ? depthFormat(o->format) : k == 9 ? stencilFormat(o->format) : !depthFormat(o->format) && !stencilFormat(o->format), "a target's format for its plane");
    NEED(t->level < o->levels && inside(t->slice, p->layers ? p->layers : 1, slices(o, t->level)), "a target's level or slice");
    NEED(p->width <= at(o->width, t->level) && p->height <= at(o->height, t->level), "a pass larger than its target");
  }
  NEED(any || (p->width && p->height), "a pass with no target and no size");
  for (uint32_t i = 0; i < p->draws; i++) {
    if (!draw(c, p, &s->draws[p->first_draw + i])) return 0;
    uint32_t q = s->draws[p->first_draw + i].query; // Metal counts a slot once per encoder, in one run of draws
    if (q && i && s->draws[p->first_draw + i - 1].query != q)
      for (uint32_t k = 0; k + 1 < i; k++) NEED(s->draws[p->first_draw + k].query != q, "an occlusion slot in two runs of draws of a pass");
  }
  return 1;
}
static int dispatch(Check *c, const ExecDispatch *d) {
  NEED(d->pipeline, "no pipeline"); NEED(!(d->flags & ~(uint32_t)(EXEC_DRAW_INDIRECT | EXEC_DRAW_THREADS)), "dispatch flags");
  NEED(!d->launch[0] && !d->launch[1], "a launch override");
  if (!bind(c, d->bind, 1) || !indirect(c, d->flags, d->args_va, d->args_max, 0, 3)) return 0;
  const ExecObject *o = object(c, d->pipeline, EXEC_PIPE_COMPUTE);
  ALIVE(o, "dead pipeline, or not one for dispatches");
  return groups(c, d->count, d->flags, o);
}
static int image(Check *c, ExecHandle h, uint32_t level, uint32_t slice, const uint32_t origin[3], const uint32_t size[3], const ExecObject **out) {
  NEED(h, "no texture"); const ExecObject *o = *out = object(c, h, EXEC_TEXTURE); ALIVE(o, "dead texture");
  NEED(size[0] && size[1] && size[2], "an empty copy");
  if (!o) return 1;
  NEED(o->samples <= 1, "a texture with more than one sample");
  NEED(level < o->levels && slice < (o->type == 7 ? 1 : o->slices ? o->slices : 1), "a copy's level or slice");
  uint32_t block, n = execFormatBytes(o->format, 0, &block); (void)n;
  for (int k = 0; k < 3; k++) {
    uint32_t all = at(k == 0 ? o->width : k == 1 ? o->height : o->type == 7 ? o->depth : 1, level), b = k < 2 ? block : 1;
    NEED(inside(origin[k], size[k], (all + b - 1) / b * b), "a copy past its texture"); NEED(origin[k] % b == 0 && (size[k] % b == 0 || origin[k] + size[k] >= all), "a copy that cuts blocks");
  }
  return 1;
}
static int copy(Check *c, const ExecCopy *x) {
  const ExecObject *a = NULL, *b = NULL; NEED(x->kind <= EXEC_COPY_SCALE, "copy kind"); NEED(x->plane <= 2, "copy plane");
  if (x->kind == EXEC_COPY_BLIT || x->kind == EXEC_COPY_SCALE) {
    NEED(x->from_texture && x->to_texture, "blit textures");
    a = object(c, x->from_texture, EXEC_TEXTURE); ALIVE(a, "dead src texture");
    b = object(c, x->to_texture, EXEC_TEXTURE); ALIVE(b, "dead dst texture");
    NEED(x->size[0] && x->size[1] && x->to_origin[0] && x->to_origin[1], "blit size");
    return 1;
  }
  int from = x->kind == EXEC_COPY_FROM_TEXTURE || x->kind == EXEC_COPY_TEXTURE, to = x->kind == EXEC_COPY_TO_TEXTURE || x->kind == EXEC_COPY_TEXTURE;
  if (from && !image(c, x->from_texture, x->from_level, x->from_slice, x->from_origin, x->size, &a)) return 0;
  uint32_t dsize[3] = {x->size[0], x->size[1], x->size[2]};
  if (x->kind == EXEC_COPY_TEXTURE && a) {
    const ExecObject *bo = object(c, x->to_texture, EXEC_TEXTURE);
    if (bo) {
      uint32_t ba = 1, bb = 1;
      execFormatBytes(a->format, x->plane, &ba);
      execFormatBytes(bo->format, x->plane, &bb);
      if (ba && bb && ba != bb) {
        dsize[0] = ((x->size[0] + ba - 1) / ba) * bb;
        dsize[1] = ((x->size[1] + ba - 1) / ba) * bb;
      }
    }
  }
  if (to && !image(c, x->to_texture, x->to_level, x->to_slice, x->to_origin, dsize, &b)) return 0;
  if (x->kind == EXEC_COPY_MEMORY) {
    NEED(memory(x->from_va, x->bytes, 1) && memory(x->to_va, x->bytes, 1), "a copy's address");
    NEED(x->from_va + x->bytes <= x->to_va || x->to_va + x->bytes <= x->from_va, "a copy onto itself"); return 1;
  }
  if (x->kind == EXEC_COPY_FILL) { NEED(memory(x->to_va, x->bytes, 4) && x->bytes % 4 == 0, "a fill's address or size"); return 1; }
  uint32_t block, n, other = 1;
  for (int k = 0; k < 2; k++) { const ExecObject *o = k ? b : a; if (o) NEED(execFormatBytes(o->format, x->plane, &block), "a copy's format or plane"); }
  if (a && b) {
    n = execFormatBytes(a->format, x->plane, &block);
    NEED(n == execFormatBytes(b->format, x->plane, &other) && (block == other || block == 1 || other == 1), "a copy between formats of other sizes");
  } else if (from != to) {
    const ExecObject *o = a ? a : b; uint64_t rows = x->size[1]; NEED(x->row_bytes, "a copy's row bytes");
    if (o) {
      n = execFormatBytes(o->format, x->plane, &block); rows = (x->size[1] + block - 1) / block;
      NEED(x->row_bytes % n == 0 && x->row_bytes >= (uint64_t)(x->size[0] + block - 1) / block * n, "a copy's row bytes");
      NEED((rows * x->size[2] - 1) * x->row_bytes + (uint64_t)(x->size[0] + block - 1) / block * n <= x->bytes, "a copy past its bytes");
    }
    NEED(memory(from ? x->to_va : x->from_va, x->bytes, 1), "a copy's address");
  }
  return 1;
}
static int clear(Check *c, const ExecClear *x) {
  const ExecStream *s = c->s; NEED(x->plane <= 2, "clear plane"); NEED(inside(x->first_rect, x->rects, s->nrects), "clear rectangles");
  for (uint32_t i = 0; i < x->rects; i++) { const ExecRect *r = &s->rects[x->first_rect + i]; NEED(r->left >= 0 && r->top >= 0 && r->left <= r->right && r->top <= r->bottom, "a clear's rectangle"); }
  if (!x->texture) { NEED(!x->rects && memory(x->to_va, x->bytes, 4) && x->bytes % 4 == 0, "a clear's address or size"); return 1; }
  NEED(!x->to_va && !x->bytes, "a clear of a texture and of memory"); const ExecObject *o = object(c, x->texture, EXEC_TEXTURE); ALIVE(o, "dead texture"); if (!o) return 1;
  uint32_t block; NEED(execFormatBytes(o->format, x->plane, &block) && block == 1, "a clear's format or plane"); NEED(o->samples <= 1, "a texture with more than one sample");
  NEED(x->level < o->levels && x->slice < slices(o, x->level), "a clear's level or slice");
  for (uint32_t i = 0; i < x->rects; i++) { const ExecRect *r = &s->rects[x->first_rect + i]; NEED((uint32_t)r->right <= at(o->width, x->level) && (uint32_t)r->bottom <= at(o->height, x->level), "a clear past its texture"); }
  return 1;
}
static int one(Check *c, ExecOp o) {
  const ExecStream *s = c->s;
  switch (o.op) {
  case EXEC_OP_PASS: NEED(o.at < s->npasses, "pass index"); return pass(c, &s->passes[o.at]);
  case EXEC_OP_DISPATCH: NEED(o.at < s->ndispatches, "dispatch index"); return dispatch(c, &s->dispatches[o.at]);
  case EXEC_OP_COPY: NEED(o.at < s->ncopies, "copy index"); return copy(c, &s->copies[o.at]);
  case EXEC_OP_CLEAR: NEED(o.at < s->nclears, "clear index"); return clear(c, &s->clears[o.at]);
  case EXEC_OP_BARRIER: { NEED(o.at < s->nbarriers, "barrier index"); const ExecBarrier *b = &s->barriers[o.at];
    NEED((b->after & EXEC_STAGE_ALL) && b->before && !(b->after & ~(uint32_t)(EXEC_STAGE_ALL | EXEC_BARRIER_FLAGS)) && !(b->before & ~(uint32_t)EXEC_STAGE_ALL), "barrier stages");
    NEED(!b->range_n || inside(b->range_off, b->range_n, s->nbar_ranges), "barrier ranges"); return 1; }
  case EXEC_OP_LABEL: { NEED(o.at < s->nlabels, "label index"); const ExecLabel *l = &s->labels[o.at];
    NEED(l->bytes == 4 || l->bytes == 8, "label size"); NEED(l->clock <= 1, "label clock"); NEED(memory(l->va, l->bytes, 4), "label address") /* 8 bytes at 4 mod 8 too */; return 1; }
  case EXEC_OP_RESOLVE: { NEED(o.at < s->nresolves, "resolve index"); const ExecResolve *r = &s->resolves[o.at];
    NEED(r->binary <= 1, "resolve kind"); NEED(!r->inside || r->inside < r->count, "counts inside a query"); NEED(r->count && inside(r->first, r->count, EXEC_QUERIES), "occlusion slots"); NEED(memory(r->to_va, 8ull * r->count, 8), "resolve address");
    return 1; }
  case EXEC_OP_QUERY_ZERO: NEED(inside(o.at & 0xffffu, (o.at >> 16) + 1u, EXEC_QUERIES), "occlusion slots to zero"); return 1;
  case EXEC_OP_MAP: { NEED(o.at < s->nmaps, "map index"); const ExecMap *m = &s->maps[o.at];
    NEED(m->pages && inside(m->first_page, m->pages, s->npage_list), "page list"); NEED(memory(m->va, 65536ull * m->pages, 65536), "map address"); return 1; }
  case EXEC_OP_LIST: return 1;
  case EXEC_OP_BUILD_AS: { NEED(o.at < s->nbuild_as, "build_as index"); const ExecBuildAS *b = &s->build_as[o.at];
    NEED(b->type <= EXEC_RT_TYPE_BLAS, "build_as type");
    if (b->type == EXEC_RT_TYPE_BLAS) { NEED(!b->geom_count || inside(b->first_geom, b->geom_count, s->nrt_geoms), "build_as geoms"); }
    return 1; }
  case EXEC_OP_COPY_AS: { NEED(o.at < s->ncopy_as, "copy_as index"); return 1; }
  default: NEED(0, "unknown op");
  }
}
static int arrays(Check *c) {
  const ExecStream *s = c->s; NEED(s->version == EXEC_VERSION, "stream version"); NEED(!(s->flags & ~(uint32_t)(EXEC_ORDER_TOTAL | EXEC_TIMES | EXEC_MAPS_VA_FREE | EXEC_MAPS_EPOCH)), "stream flags"); NEED(s->nops <= 1u << 24, "more than 2^24 ops");
  // Unmaps from gfxVaFree and held guest unmaps: map ops only, every page MEM_NONE.
  if (s->flags & (EXEC_MAPS_VA_FREE | EXEC_MAPS_EPOCH)) {
    NEED(!(s->flags & (EXEC_ORDER_TOTAL | EXEC_TIMES)) && s->nops && s->nmaps && s->ops && s->maps && s->page_list && s->npage_list &&
         !s->npasses && !s->ndraws && !s->ndispatches && !s->ncopies && !s->nclears && !s->nrects && !s->nbarriers && !s->nlabels &&
         !s->nresolves && !s->nrasters && !s->nbinds && !s->upload_bytes && !s->nbuild_as && !s->ncopy_as && !s->nrt_geoms && !s->nbar_ranges,
         "EXEC_MAPS_VA_FREE on a stream that is not map-only");
    for (uint32_t i = 0; i < s->nops; i++) NEED(s->ops[i].op == EXEC_OP_MAP, "EXEC_MAPS_VA_FREE on a stream that is not map-only");
    for (uint32_t i = 0; i < s->npage_list; i++) NEED(s->page_list[i] == MEM_NONE, "EXEC_MAPS_VA_FREE on a page that is not an unmap");
  }
#define HAVE(n, p) NEED(!s->n || s->p, "a missing array: " #p)
  HAVE(nops, ops); HAVE(npasses, passes); HAVE(ndraws, draws); HAVE(ndispatches, dispatches); HAVE(ncopies, copies); HAVE(nclears, clears); HAVE(nrects, rects); HAVE(nbarriers, barriers);
  HAVE(nlabels, labels); HAVE(nresolves, resolves); HAVE(nmaps, maps); HAVE(npage_list, page_list); HAVE(nrasters, rasters); HAVE(nbinds, binds); HAVE(upload_bytes, upload);
  HAVE(nbuild_as, build_as); HAVE(ncopy_as, copy_as); HAVE(nrt_geoms, rt_geoms); HAVE(nbar_ranges, bar_ranges);
  return 1;
}
uint32_t execCheckWith(Exec *e, const ExecStream *s, ExecRefusal *list, uint32_t max) { return execCheckAll(s, list, max, e != NULL, NULL); }
uint32_t execCheckAll(const ExecStream *s, ExecRefusal *list, uint32_t max, int facts, int *dead) { // dead: a dead handle is a refusal too, and one was
  Check c = {.s = s, .facts = facts, .live = dead != NULL}; uint32_t n = 0, clocks = 0;
#define SAY(i) do { if (n < max) { list[n].op = (i); snprintf(list[n].what, sizeof list[n].what, "%s", c.why); } n++; } while (0)
  if (!arrays(&c)) { SAY(0); return n; }
  for (uint32_t i = 0; i < s->nops; i++) {
    int ok = one(&c, s->ops[i]);
    if (ok && s->ops[i].op == EXEC_OP_LABEL && s->labels[s->ops[i].at].clock && ++clocks > EXEC_CLOCKS) ok = 0, c.why = "more than 2048 clock labels in a stream";
    if (!ok) SAY(i);
  }
  if (dead) *dead = c.dead;
  return n;
}
static int queried(const ExecStream *s, const ExecPass *p) { for (uint32_t i = 0; i < p->draws; i++) if (s->draws[p->first_draw + i].query) return 1; return 0; }
static int joins(const ExecStream *s, const ExecPass *a, const ExecPass *b) {
  if (a->width != b->width || a->height != b->height || a->layers != b->layers) return 0;
  for (int k = 0; k < 10; k++) {
    const ExecTarget *x = target(a, k), *y = target(b, k);
    if (x->texture != y->texture) return 0;
    if (x->texture && (x->level != y->level || x->slice != y->slice || x->read_only != y->read_only || x->discard_after || y->load != EXEC_LOAD)) return 0;
  }
  return !queried(s, a) && !queried(s, b);
}
// Encoders in stream order; each is a run of ops. List marks order nothing, so passes join over them; a barrier, a label or a page
// edit keeps passes apart. Marks and barriers in front of a first encoder, and page edits, are in none.
uint32_t execPlanWithFlags(const ExecStream *s, ExecEncoder *out, uint32_t max, int no_merge) {
  uint32_t n = 0; ExecEncoder e = {0}; const ExecPass *last = NULL; int open = 0, apart = 0;
#define SHUT() do { if (open) { if (n < max) out[n] = e; n++; open = 0; } } while (0)
  for (uint32_t i = 0; i < s->nops; i++) {
    ExecOp o = s->ops[i];
    if (o.op == EXEC_OP_MAP) { SHUT(); continue; }
    if (o.op == EXEC_OP_LIST || o.op == EXEC_OP_BARRIER) {
      if (open) e.ops = i + 1 - e.first_op;
      apart |= o.op == EXEC_OP_BARRIER; continue;
    }
    const ExecPass *p = o.op == EXEC_OP_PASS ? &s->passes[o.at] : NULL;
    if (open && (p ? e.kind != 0 || apart || no_merge || (s->flags & EXEC_ORDER_TOTAL) || !joins(s, last, p) : e.kind != 1)) SHUT();
    if (!open) { e = (ExecEncoder){p ? 0 : 1, i, 0, p ? p->first_draw : 0, 0}; open = 1; }
    e.ops = i + 1 - e.first_op; apart = 0;
    if (p) e.draws += p->draws, last = p;
  }
  SHUT(); return n;
}
