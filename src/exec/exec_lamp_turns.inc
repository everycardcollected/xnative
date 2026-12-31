// Part of exec_metal.m; encoding thread only. A look switch (xn_looks.h): the picture is not exact. The game keeps a stored shadow map of
// what stands still around a lamp. In every frame CS_DepthCopy copies it into the lamp's map, then everything that can move is drawn on
// top. Among wrecks and crowds a few lamps draw 100 to 420 such objects each. Here those maps take turns: a map with many draws is made
// anew in every second frame.
// set LAMP_TURNS 0|1|2   0 off. 1: copy and draws of such a map are left out together, never two frames in a row. 2: leaves nothing out,
// counts the same.
// set LAMP_TURNS_MIN n   from so many draws in the map's last turn on (100)
// Only a lamp that stands still: its map is copied from the same stored map as in its last turn and nothing was drawn, cleared or copied
// into that stored map since. The game has to make the stored map anew when the lamp moves or gets another place, so a moving lamp, or
// one without a stored map, is drawn in every frame. Left out only if the copy job was: a pass that clears the map itself is drawn.
#include "xn_looks.h"
#include "xn_lamp_turns.h"
uint32_t g_xn_lamp_turns = 0u, g_xn_lamp_min = 100u;
__attribute__((constructor)) static void lamp_turns_env(void) { g_xn_lamp_turns = xnLookStart("XNATIVE_LAMP_TURNS"); }   // xn_looks.h: 1 under XNATIVE_FASTER_LOOKS
static uint8_t lamp_kind(uint64_t guest) { return (guest >> 32) == 0x60bdced1u; }
static struct { XnLt t; uint64_t t_frame, unread; } g_lt;
static const ExecObject *lt_tex(ExecHandle h, uint32_t *tex, uint32_t *slice) {
  const ExecObject *v = h ? execObject(h) : NULL;
  if (v && v->view && v->parent) { *slice += v->base_slice; h = v->parent; v = execObject(h); }
  *tex = h;
  return v;
}
static void lt_tick(uint32_t mode) {
  XnLt *t = &g_lt.t; const uint64_t f = xnProf3dFrame();   // for the log only
  if (mode != t->mode) {   // nothing was noted before: start from nothing
    const uint64_t now = t->now; memset(&g_lt, 0, sizeof g_lt); t->now = now; t->mode = mode; g_lt.t_frame = f;
    fprintf(stderr, "[LAMP_TURNS] mode %u from f3d=%llu, maps from %u draws on\n", mode, (unsigned long long)f, g_xn_lamp_min);
  }
  const int again = f > g_lt.t_frame + 240u;   // it was off in between
  if (f < g_lt.t_frame + 60u) return;
  const double n = (double)(f - g_lt.t_frame);
  if (!again) fprintf(stderr, "[LAMP_TURNS] mode %u f3d=%llu a frame: faces copied %.1f, big ones %.2f, of these left out %.2f with %.0f draws, had their turn %.2f, stored map changed %.2f | big without a stored map %.2f with %.0f draws | copies not read %llu, table cleaned %llu, holds %u, no room %llu\n",
          mode, (unsigned long long)f, t->copies / n, t->big / n, t->out / n, t->draws_out / n, t->turn / n, t->moved / n, t->none / n, t->none_draws / n,
          (unsigned long long)g_lt.unread, (unsigned long long)t->cleaned, t->used, (unsigned long long)t->no_room);
  g_lt.t_frame = f; t->copies = t->big = t->out = t->draws_out = t->turn = t->moved = t->none = t->none_draws = 0u; g_lt.unread = 0u;
}
static void lt_present(uint64_t frame_no) { xnLtFrame(&g_lt.t, frame_no); }   // from the game's present, on this thread and in the order of its queue
static void lt_dropped(void) { xnLtDropped(&g_lt.t); }   // a present that is never shown
static int lt_row(__unsafe_unretained ExecMetal *d, const uint32_t t[8], int write, ExecHandle *h) {   // the view a descriptor names, as the shader finds it
  const uint32_t row = t[4] & 0xffffffu;
  if (t[0] != 0x54230001u || (t[4] ^ t[6]) != UINT32_MAX || !row || row >= d->mscViewRows) return 0;
  const RowMeta *m = &d->rowMeta[row];
  if (m->gen != t[5]) return 0;
  *h = write && m->write_h ? m->write_h : m->view_h;
  return *h != 0u;
}
// The copy job. 1: leave it out.
static int lt_copy(__unsafe_unretained ExecMetal *d, const ExecStream *s, const ExecDispatch *x, const ExecBind *b, uint32_t mode) {
  lt_tick(mode);
  const uint64_t ended = d->e ? execEnded(d->e) : 0ull;
  uint32_t u[5], t[20], v[4], from, to; ExecHandle fh, th;
  g_lt.unread++;
  if (!s->upload || b->compute.user_at + sizeof u > s->upload_bytes || !x->count[2] || x->count[2] > XN_LT_FACES) return 0;
  memcpy(u, (const uint8_t *)s->upload + b->compute.user_at, sizeof u);
  const uint64_t tv = execNbDescVa(b->view_heap, b->sampler_heap, u[4], 0u);
  if (execNbRangeDirty(&d->nbDirty, ended, tv, sizeof t) || !ml_read(d->mem, tv, t, sizeof t)) return 0;
  const uint64_t cv = execNbCbGuestVa(t + 16, b->view_heap, b->sampler_heap);
  if (execNbCbBytes(t + 16) < sizeof v || execNbRangeDirty(&d->nbDirty, ended, cv, sizeof v) || !ml_read(d->mem, cv, v, sizeof v)) return 0;
  if (!lt_row(d, t, 0, &fh) || !lt_row(d, t + 8, 1, &th)) return 0;
  uint32_t fs = v[2], ts = v[3];
  const ExecObject *fo = lt_tex(fh, &from, &fs), *to_o = lt_tex(th, &to, &ts);
  if (!fo || !to_o) return 0;
  g_lt.unread--;
  const int whole = to_o->width == to_o->height && to_o->width <= 2048u && !(x->flags & (EXEC_DRAW_INDIRECT | EXEC_DRAW_THREADS)) &&
                    x->count[0] * 32u >= to_o->width && x->count[1] * 32u >= to_o->height;   // the whole map in one job
  return xnLtCopy(&g_lt.t, to, ts, from, fs, x->count[2], whole, g_xn_lamp_min);
}
static void lt_changed(ExecHandle h, uint32_t slice) {   // cleared, or written by a copy
  uint32_t tex; if (g_lt.t.used && lt_tex(h, &tex, &slice)) xnLtChanged(&g_lt.t, tex, slice);
}
// A pass into a depth image. 1: its draws are left out.
static int lt_pass(const ExecPass *p, uint32_t mode) {
  lt_tick(mode);
  if (!p->depth.texture || p->depth.read_only) return 0;
  for (int i = 0; i < 8; i++) if (p->color[i].texture) return 0;
  uint32_t tex, slice = p->depth.slice; const ExecObject *o = lt_tex(p->depth.texture, &tex, &slice);
  if (!o) return 0;
  return xnLtPass(&g_lt.t, tex, slice, p->layers, p->depth.load == EXEC_LOAD, p->draws, o->width == o->height && o->width <= 2048u, g_xn_lamp_min);
}
