// exec_bd_tex.h: what the barrier bookkeeping (exec_bar_defer.h) has to know of a bound texture, from two lookups: the view and the
// storage behind it.
#ifndef XNATIVE_EXEC_BD_TEX_H
#define XNATIVE_EXEC_BD_TEX_H

#include "exec_dev.h"
#include "exec_bar_defer.h"
#include "mem.h"

// Test only: which rule is broken.
#ifndef XN_BD_TEX_NEG
#define XN_BD_TEX_NEG 0u
#endif
enum { XN_BD_TEX_NEG_BOX = 1u, XN_BD_TEX_NEG_PARENT = 2u, XN_BD_TEX_NEG_LIN = 4u };

enum { XN_BD_TY_1D = 0, XN_BD_TY_1D_ARRAY = 1, XN_BD_TY_3D = 7 };   // MTLTextureType

// The guest bytes under a linear texture: exec_metal.m's ExecLinLease, field by field.
typedef struct { MemLinearBinding b; _Atomic uint32_t refs; uint64_t va; } XnBdLease;

typedef struct {
  const ExecObject *root;    // the storage; NULL: unknown, and key is 0
  uint64_t key, box;         // its handle, and the levels and slices that the view can reach (xn_bd_box)
  uint64_t lin_va, lin_n;    // the guest bytes that it lies on; lin_n 0: none
  uint64_t up_ev;            // the newest early upload into the view or its parent; only with want_ev
} XnBdTexOf;

static inline int xn_bd_ty_1d(uint32_t ty) { return ty == XN_BD_TY_1D || ty == XN_BD_TY_1D_ARRAY; }

// want_ty: the type the shader binds it as. boxes 0: every box is the whole storage.
static inline XnBdTexOf xn_bd_tex_of(ExecHandle h, uint32_t want_ty, int boxes, int want_ev) {
  XnBdTexOf t = {.box = XN_BD_BOX_FULL};
  const ExecObject *v = h ? execObject(h) : NULL, *r = v, *p = NULL;
  if (!v) return t;
  const ExecHandle up = v->view ? v->parent : 0;   // read once: a view's parent can be cleared meanwhile
  ExecHandle key = h;
  if (up && !(XN_BD_TEX_NEG & XN_BD_TEX_NEG_PARENT)) {
    key = up;
    r = p = execObject(up);
    for (uint32_t k = 2; r && r->view && r->parent; k++) {   // views are flat, so this ends at once
      if (k == 8u) { r = NULL; break; }
      key = r->parent;
      r = execObject(key);
    }
  }
  if (want_ev) {
    t.up_ev = atomic_load_explicit(&((ExecObject *)v)->last_upload_hw2_ev, memory_order_acquire);
    if (up && !p) p = execObjectRaw(up);
    const uint64_t ev = p ? atomic_load_explicit(&((ExecObject *)p)->last_upload_hw2_ev, memory_order_acquire) : 0u;
    if (ev > t.up_ev) t.up_ev = ev;
  }
  if (!r) return t;
  t.root = r;
  t.key = key;
  const ExecObject *of = XN_BD_TEX_NEG & XN_BD_TEX_NEG_BOX ? v : r;   // whose size limits the view
  if (boxes && up == key && !xn_bd_ty_1d(want_ty) && !xn_bd_ty_1d(v->type) && !xn_bd_ty_1d(r->type) && v->levels && v->slices &&
      (uint64_t)v->base_level + v->levels <= of->levels) {
    if (r->type == XN_BD_TY_3D) t.box = xn_bd_box(v->base_level, v->levels, 0u, 65535u);
    else if ((uint64_t)v->base_slice + v->slices <= of->slices) t.box = xn_bd_box(v->base_level, v->levels, v->base_slice, v->slices);
  }
  const XnBdLease *l = r->kind == EXEC_TEXTURE && !(XN_BD_TEX_NEG & XN_BD_TEX_NEG_LIN) ? (const XnBdLease *)r->lin : NULL;
  if (l && l->b.length && l->va + l->b.length >= l->va) { t.lin_va = l->va; t.lin_n = l->b.length; }
  return t;
}
#endif
