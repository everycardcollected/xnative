// exec_class_facts.h: the check at the bind for textures of a shader version with fixed formats (.st.classes, DXIL_ABI_F_SLOT_CLASSES). No Metal: tests/unit/test_class_facts.c.
#ifndef EXEC_CLASS_FACTS_H
#define EXEC_CLASS_FACTS_H
#include "backend/dxil_abi.h"
#include "v2/access2.h"
#include <stdint.h>

// An empty texture reads as the stand-in of floats, with mode 0. Does this version do the same as the general form?
// With a plan slot only an entry that is still open does. Without one the entry is the general form's own, or a fact fixed its kind (DX_VIEW_BY_FACT):
// then only "float" is what the general form reads.
static inline int xnClassEmptyOk(const DxilResEntry *re) {
  if (re->atomic_u32) return 0;
  if (re->bp_slot == 0xfffeu) return re->comp_ty == 0u || re->comp_ty == 3u || re->min_bytes != DX_VIEW_BY_FACT;
  return re->comp_ty == 3u && re->bp_slot < VARIANT_MAX_SLOTS;
}
// A texture without a plan slot whose kind comes from a fact: does the one bound now have it? Without a fact the entry is the general form's, and its
// caller decides (a view of the other kind for a write, say).
static inline int xnClassRawOk(const DxilResEntry *re, uint32_t kind_now) {
  return re->bp_slot != 0xfffeu || re->min_bytes != DX_VIEW_BY_FACT || re->comp_ty == kind_now;
}
// A pipeline whose version with fixed formats keeps failing the check pays for two binds each time. After XN_CLASS_GIVE_UP failures (three for each success are
// forgiven) it is only tried once in 256 binds, until it holds again. What is drawn is the same either way. Encoding thread only.
enum { XN_CLASS_GIVE_UP = 32u };
typedef struct { uint8_t bad, turn; } XnClassTries;
static inline int xnClassTry(XnClassTries *t) { return t->bad < XN_CLASS_GIVE_UP || ++t->turn == 0u; }
static inline void xnClassSaw(XnClassTries *t, int held) {
  if (!held) { if (t->bad < 255u) t->bad++; }
  else t->bad = t->bad >= XN_CLASS_GIVE_UP ? XN_CLASS_GIVE_UP - 1u : t->bad > 3u ? (uint8_t)(t->bad - 3u) : 0u;
}
#endif
