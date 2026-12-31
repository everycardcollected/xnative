// A slot of a shader-visible heap that gets a view row of its own (XNATIVE_TEXMEM..-ownrow): the row shows the slot's old
// texture to work handed over before the write and the new one to later work, and nobody waits. Looked at is what becomes of such a row when
// the game copies the descriptor, in every way gfx_desc.c has. CPU only: the real gfx and row bookkeeping on the mock backend, with a small
// model of the GPU's view rows in place of exec's.
// test_own_row [case] exit 1 = a case failed. tests/unit/own_row_mutants.py plants the faults.
// After every step, for every slot:
// - work that has not ended finds the texture that was in the slot when it was handed over
// - work handed over from now on finds the texture the game wrote last
// - an own row is in one slot at most, and in no heap that only the CPU sees
// - the texture memory owner knows the texture of every descriptor that is written
// - later work finds the levels that the game wrote last, but in a slot whose view goes in a little later (gfx_desc.c, lateAdd): there the ones before
#define execArrivalEpoch base_epoch
#define execStageOwnHelps base_helps
#define execStageWhy base_why
#define execRowSettled base_settled
#define execRowChanging base_changing
#define execStageViewRowForUpload base_stage
#define execTexUploadNeedsWait base_needs_wait
#define execWaitTexPublication base_wait
#define execViewRow base_view_row
#define execRowReleaseAfterQueuedGen base_row_release
#define execPromoteDsEarlyForTex base_early
#define execRowLate base_late
#define execRowLateBlack base_late_black
#include "gfx_mock_backend.c"
#undef execRowLate
#undef execRowLateBlack
#undef execArrivalEpoch
#undef execStageOwnHelps
#undef execStageWhy
#undef execRowSettled
#undef execRowChanging
#undef execStageViewRowForUpload
#undef execTexUploadNeedsWait
#undef execWaitTexPublication
#undef execViewRow
#undef execRowReleaseAfterQueuedGen
#undef execPromoteDsEarlyForTex
#include "gfx_internal.h"
#include <sys/wait.h>
#include <unistd.h>
#include "xn_tm_game.h"
#include "xn_same_staged.h"
#include "exec_dev.h"

uint32_t gfxDeviceReclaimStaleViewRows(void *device, uint64_t now_frame, uint32_t min_stale_frames, uint32_t min_missed_censuses,
                                       uint32_t max_drop, int allow_general, uint32_t *out_superseded, uint32_t *out_general);

#define C(o, m, ...) (o)->v->m((o), ##__VA_ARGS__)
enum { MIPS = 3, ROWS = 4096, SLOTS = 1024, TEXTURES = 24, WORKS = 64, USED = 960, VIEWS_T = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV };
static int fails, told;
static const char *in = "";
#define FAIL(...) do { fails++; if (told++ < 6) { printf("FAIL %s: ", in); printf(__VA_ARGS__); printf("\n"); } } while (0)
#define CHECK(c, ...) do { if (!(c)) FAIL(__VA_ARGS__); } while (0)

// the scene
typedef struct { ID3D12Resource *res; ExecHandle base; uint32_t row, gen, tm; int pending; uint32_t vrow[MIPS], vgen[MIPS]; int whole; uint64_t filled; } Texture;   // vrow: of its views from level 1 on. whole: not by level; then level 0 is there for work behind `filled` only
typedef struct { ID3D12DescriptorHeap *h; uint64_t at; uint8_t has[SLOTS], from[SLOTS]; } Heap;   // has: what the game put there: a texture, 0 = empty; from: from which level on
static Texture tex[TEXTURES + 1];                    // from 1
static Heap V, W, S;                                 // shader-visible; the CPU's; S: slot i holds texture i, only a source
static ID3D12Device2 *dev;
static Exec *ex; static Mem *mem; static Tex *store;
static int with_owner;
static int own_on;
static void own_row_switch(int on) { own_on = on; }

// the GPU's rows
// Work k sees a row as it was changed up to k. A staged row changes in the next work handed over. gate: nothing runs, so it stays staged with work
// behind it, until open_gate.
typedef struct { uint32_t gen; int live, staged; ExecHandle own, before; uint64_t at, flip, release; ExecHandle view; uint32_t w1, w3; uint64_t last, undone; } Row;   // at: works handed over when it was staged
// last: the work whose ticket brings an ordinary change of the row, one without a staging. undone: that change still ran when the row was staged, so
// this work and all behind it find the row's own texture, whatever the staging says.
static Row row[ROWS];
typedef struct { int runs; uint64_t at; uint8_t had[SLOTS], from[SLOTS]; } Work;
enum { ANY = 255 };                                  // Work.had: nothing is said about what it finds (at_once)
static Work work[WORKS];
static uint64_t now, ended;                          // works handed over; all up to here have ended
static uint32_t waits, staged, refuse, along, not_along[XN_SAME_COUNT];   // refuse: no row can be staged; along: staged together with the slot's old row
static int gate;
static uint32_t busy_row = 1;                        // STAGE_BUSY_ROW
static ExecHandle base_of(ExecHandle h) { Handle *t = T(h); return t && t->parent ? t->parent : h; }
static int texture_of(ExecHandle base) { for (int i = 1; i <= TEXTURES; i++) if (base && tex[i].base == base) return i; return base ? 99 : 0; }

static uint32_t races;                               // so many new rows get a change of their own at once
int execViewRow(Exec *e, uint32_t r, uint32_t gen, ExecHandle rd, ExecHandle wr, uint32_t w1, uint32_t w3) {
  if (r < ROWS && row[r].live) FAIL("row %u is given away while it is still in use", r);
  if (r < ROWS) row[r] = (Row){.gen = gen, .live = 1, .own = base_of(rd), .view = rd, .w1 = w1, .w3 = w3};
  if (r < ROWS && races) { races--; row[r].last = now; }   // the encoder gives the texture's rows to an open ticket before the new one is staged
  return base_view_row(e, r, gen, rd, wr, w1, w3);
}
static void rows_end(void) {                         // a released row can be read until the work handed over before that has ended
  for (uint32_t r = 1; r < ROWS; r++) if (row[r].live && row[r].release && row[r].release - 1 <= ended) {
    const uint32_t gen = row[r].gen;
    row[r] = (Row){0};
    base_row_release(ex, r, gen);
  }
}
void execRowReleaseAfterQueuedGen(Exec *e, uint32_t r, uint32_t gen) {
  (void)e;
  if (r >= ROWS || !row[r].live || row[r].gen != gen) { FAIL("row %u generation %u is released and is not there", r, gen); return; }
  row[r].release = now + 1;
  rows_end();
}
uint64_t execArrivalEpoch(Exec *e) { (void)e; return now; }
int execTexUploadNeedsWait(Exec *e, ExecHandle h) { (void)e; const int t = texture_of(base_of(h)); return t && t <= TEXTURES && tex[t].pending && ended < now; }
static int helps;                                    // the last refusal was about the new row
int execStageOwnHelps(void) { return helps; }
static uint32_t why;                                  // EXEC_NS_*: why the last one was refused
uint32_t execStageWhy(void) { return why; }
static uint32_t moving;                               // this row's levels change, in a ticket that nothing shows yet
int execRowSettled(Exec *e, uint32_t r, uint32_t gen) { (void)e; return !(r < ROWS && row[r].live && row[r].gen == gen && (row[r].staged || row[r].flip > ended || r == moving)); }
int execRowChanging(Exec *e, uint32_t r, uint32_t gen) { (void)e; return r < ROWS && row[r].live && row[r].gen == gen && (row[r].staged || row[r].flip > ended); }
// LATE_BLACK; black_old, planted: 1 without the question whether the row is staged for another slot, 2 without the one whether the slot shows
// nothing. This row shows nothing until its ordinary change (Row.last) has ended, or, black_waits, that change is still queued.
static uint32_t late_black = 1, black_old, black_row, black_waits, black_asked[3];
static int is_black(uint32_t r, uint32_t gen) { return r && r == black_row && r < ROWS && row[r].live && row[r].gen == gen && (row[r].last > ended || black_waits); }
static int is_other(uint32_t r, uint32_t gen) { return r && r == black_row && r < ROWS && row[r].live && row[r].gen == gen && (row[r].staged || row[r].flip > ended); }
int execRowLate(Exec *e, uint32_t r, uint32_t gen) { (void)e; return is_black(r, gen) || is_other(r, gen); }
int execRowLateBlack(Exec *e, uint32_t r, uint32_t gen, uint32_t old, uint32_t old_gen, int how) { (void)e; (void)old_gen; black_asked[how]++; if (how || !late_black || ended >= now) return 0; if (!old) return black_old || !is_other(r, gen) ? 0 : 2; return black_old == 1 ? is_black(r, gen) && !is_other(r, gen) : is_black(r, gen) || is_other(r, gen); }
static XnSameView same_view(const Row *r) {
  const Handle *v = T(r->view);
  const int t = texture_of(r->own);
  return (XnSameView){.texture = r->own, .format = v->t.format, .type = v->t.type, .first = v->level, .end = v->level + v->t.levels, .slice = v->slice, .slices = v->t.slices,
                      .word1 = r->w1, .word3 = r->w3, .by_level = !(t && t <= TEXTURES && tex[t].whole)};
}
// As exec does: refused when the row may be in use, or the old one is or was staged itself and that has not ended. But when no work was handed over
// since the old one was staged, the new one shows what that shows, and with work in between if both are rows of one texture and xnSameStaged allows it.
int execStageViewRowForUpload(Exec *e, ExecHandle up, uint32_t nr, uint32_t ng, uint32_t or, uint32_t og, uint64_t shown) {
  (void)e;
  helps = 1;
#define NO(w) return why = EXEC_NS_##w, 0
  if (refuse) NO(UPLOAD);
  if (shown && now >= shown && ended < now) NO(IN_USE);
  if (!nr || nr >= ROWS || or >= ROWS || nr == or || !row[nr].live || row[nr].release || row[nr].gen != ng || row[nr].own != base_of(up)) NO(NEW_GONE);
  if (row[nr].flip > ended) NO(NEW_PATCH);
  helps = 0;
  ExecHandle old = 0;
  uint64_t at = now;
  if (or) {
    if (!row[or].live || row[or].release || row[or].gen != og) NO(OLD_GONE);
    if (row[or].flip > ended) NO(OLD_PATCH);
    if (or == moving) NO(OLD_CHANGES);
    if (row[or].staged && row[or].at != now) {
      const XnSameView a = same_view(&row[or]), b = same_view(&row[nr]);
      const uint32_t said = xnSameStaged(&a, &b, 0, row[or].at, row[nr].staged ? row[nr].at : UINT64_MAX);
      not_along[said]++;
      if (said != XN_SAME_GO) NO(OLD_STAGED);
      along++;
#ifndef PLANT_NOW
      at = row[or].at;
#endif
    }
    old = row[or].staged ? row[or].before : row[or].own;
  }
  helps = 1;
  if (row[nr].staged && row[nr].before != old) NO(OTHER_OLD);
  if (row[nr].staged) return 1;
  if (xnRowOwnChange(row[nr].last, row[nr].staged, ended, busy_row)) NO(NEW_PATCH);
#undef NO
  row[nr].undone = row[nr].last > ended ? row[nr].last : 0;
  row[nr].staged = 1; row[nr].before = old; row[nr].at = at; staged++;
  return 1;
}
static void look(void);
static int in_call;                                  // a wait in the middle of a copy: only part of the slots is written, so only older work is judged
static void open_gate(void) {                        // a staged row changes for the first work behind its staging
  gate = 0;
  for (uint32_t r = 1; r < ROWS; r++) if (row[r].staged && row[r].at < now) { row[r].staged = 0; row[r].flip = row[r].at + 1; }
}
static void all_end(void) { look(); open_gate(); ended = now; for (int i = 0; i < WORKS; i++) work[i].runs = 0; rows_end(); }
int execWaitTexPublication(Exec *e, ExecHandle h) {  // until the upload has ended or its readers have: here both
  (void)e;
  waits++;
  in_call = 1; all_end(); in_call = 0;
  const int t = texture_of(base_of(h));
  if (t && t <= TEXTURES) tex[t].pending = 0;
  return 1;
}

// what is looked at
static int image(const uint32_t *w) { return w[0] == XN_DESC_IMAGE_W0 && w[6] == ~w[4] && (w[7] == XN_DESC_IMAGE_W7 || w[7] == XN_DESC_IMAGE_W7_FAILED); }
static const uint32_t *words(const Heap *h, uint32_t i) { return (const uint32_t *)(uintptr_t)(h->at + 32ull * i); }
static const Row *row_at(const uint32_t *w) { const Row *r = image(w) && w[4] && w[4] < ROWS ? &row[w[4]] : NULL; return r && r->live && r->gen == w[5] ? r : NULL; }
static uint32_t also[2];                             // a shared row of another resource, number and generation
static int shared(const uint32_t *w, int t) {
  int is = w[4] == tex[t].row && w[5] == tex[t].gen;
  for (uint32_t m = 1; m < MIPS; m++) is |= tex[t].vrow[m] && w[4] == tex[t].vrow[m] && w[5] == tex[t].vgen[m];
  return is || (also[0] && w[4] == also[0] && w[5] == also[1]);
}
static uint32_t own_rows(uint32_t from, uint32_t to) {   // slots of V in it that name a row of their own
  uint32_t n = 0;
  for (uint32_t i = from; i < to; i++) if (V.has[i] && !shared(words(&V, i), V.has[i])) n++;
  return n;
}
static int over;                                     // the textures and heaps are gone
static uint32_t level_of(const Row *r) { return r ? T(r->view)->level : 0u; }
static GfxDevice *gd(void) { return (GfxDevice *)(void *)dev; }
static const GfxLate *late_at(uint32_t i) {          // what is to go into slot i of V later
  for (uint32_t k = 0; k < gd()->late_n; k++) if (gd()->late_va[k] == V.at + 32ull * i) return &gd()->late[k];
  return NULL;
}
static void anything(uint32_t i) { for (int k = 0; k < WORKS; k++) work[k].had[i] = ANY; }
static void before_a_submission(void) {              // as execute() does
  static uint64_t va[GFX_LATE_MAX];
  const uint32_t n = gd()->late_n;
  memcpy(va, gd()->late_va, n * sizeof *va);
  gfxLock(gd()); gfxLateViewsLocked(gd()); gfxUnlock(gd());
  for (uint32_t k = 0; k < n; k++) {                 // without an upload under way it goes in at once, as in at_once
    const uint32_t i = (uint32_t)((va[k] - V.at) / 32u);
    if (i < SLOTS && !late_at(i) && !(row_at(words(&V, i)) && row_at(words(&V, i))->staged)) anything(i);
  }
}
static void submit(void) {                           // work that may read every slot
  before_a_submission();
  now++;
  for (uint32_t r = 1; !gate && r < ROWS; r++) if (row[r].staged) { row[r].staged = 0; row[r].flip = now; }
  Work *w = &work[now % WORKS];
  if (w->runs) all_end();
  w->runs = 1; w->at = now; memcpy(w->had, V.has, sizeof w->had); memcpy(w->from, V.from, sizeof w->from);
  for (uint32_t i = 0; gd()->late_n && i < SLOTS; i++) if (late_at(i)) w->from[i] = (uint8_t)level_of(row_at(words(&V, i)));   // it finds the levels from before
}
static void look(void) {
  if (over) return;
  static uint16_t where[ROWS];
  memset(where, 0, sizeof where);
  for (uint32_t i = 0; i < SLOTS; i++) {
    const uint32_t *w = words(&V, i);
    const Row *r = row_at(w);
    const int later = r ? texture_of(r->own) : 0;
    if (!in_call && later != V.has[i]) FAIL("later work finds texture %d in slot %u and not %u (row %u)", later, i, V.has[i], w[4]);
    const GfxLate *l = in_call ? NULL : late_at(i);
    if (l && memcmp(l->old, w, 32)) l = NULL;          // written meanwhile by somebody who does not take the lock: it will not go in
    if (l && (!row_at(l->w) || level_of(row_at(l->w)) != V.from[i])) FAIL("what is to go into slot %u later is not what the game wrote last", i);
    if (l && r && r->release) FAIL("slot %u shows row %u for a while longer, and that row is released", i, w[4]);
    if (!in_call && !l && r && V.has[i] && level_of(r) != V.from[i]) FAIL("later work finds texture %d in slot %u from level %u on and not from %u (row %u)", later, i, level_of(r), V.from[i], w[4]);
    for (int k = 0; k < WORKS; k++) {
      if (!work[k].runs || work[k].had[i] == ANY) continue;
      const int first = r && (r->staged ? work[k].at <= r->at : r->flip && work[k].at < r->flip) && !(r->undone && work[k].at >= r->undone);   // what the slot showed first
      const int black = r && !first && is_black(w[4], w[5]) && (black_waits || work[k].at < r->last);   // unstaged: it shows nothing yet
      const int sees = !r || black ? 0 : texture_of(first ? r->before : r->own);
      if (sees != work[k].had[i]) FAIL("older work finds texture %d in slot %u and not %u (row %u)", sees, i, work[k].had[i], w[4]);
      if (!r || first || !sees || sees > TEXTURES) continue;
      const uint32_t level = T(r->view)->level;
      if (level > work[k].from[i]) FAIL("older work finds texture %d in slot %u from level %u on, not from %u (row %u)", sees, i, level, work[k].from[i], w[4]);
      if (tex[sees].whole && !level && work[k].from[i] && work[k].at <= tex[sees].filled) FAIL("older work, for which the slot began behind level 0, finds that level of texture %d in slot %u before it was filled (row %u)", sees, i, w[4]);
    }
    if (in_call) continue;
    if (V.has[i] && r && !shared(w, V.has[i])) {
      if (where[w[4]]) FAIL("the own row %u is in the slots %u and %u", w[4], where[w[4]] - 1u, i);
      where[w[4]] = (uint16_t)(i + 1);
    }
    const uint32_t *c = words(&W, i);
    const Row *rc = row_at(c);
    const int there = rc ? texture_of(rc->own) : 0;
    if (there != W.has[i]) FAIL("texture %d in slot %u of the CPU's heap and not %u", there, i, W.has[i]);
    if (W.has[i] && !shared(c, W.has[i])) FAIL("an own row, %u, is in slot %u of the CPU's heap", c[4], i);
    if (W.has[i] && level_of(rc) != W.from[i]) FAIL("slot %u of the CPU's heap has texture %d from level %u on and not from %u", i, there, level_of(rc), W.from[i]);
  }
}

// the texture memory owner: which texture a row shows
static struct { uint32_t gen, id; } known[ROWS];
static uint32_t owner_ids, owner_refs[256], same_as;   // same_as: the next resource gets the texture of this one
static ExecHandle owner_tex[256];
static uint32_t stale;                               // so often the owner says that a texture was written again
static int t_take(XnTmGame *g, const TexDesc *d, uint64_t va, const ExecTextureDesc *t, uint32_t m, uint32_t *id, ExecHandle *x, ExecHandle *s) {
  (void)g; (void)d; (void)va; (void)m;
  if (!with_owner || t->usage & 6u || owner_ids > 200) return 0;
  if (same_as) { *id = tex[same_as].tm; *x = owner_tex[*id]; *s = 0; owner_refs[*id]++; same_as = 0; return 1; }
  *id = ++owner_ids; *x = owner_tex[*id] = execTexture(ex, t); *s = 0; owner_refs[*id] = 1;
  return *x != 0;
}
static void t_give(XnTmGame *g, uint32_t id) { (void)g; if (!--owner_refs[id]) execReleaseAfterQueued(ex, owner_tex[id]); }
static void t_row(XnTmGame *g, uint32_t r, uint32_t gen, uint32_t id) { (void)g; if (r < ROWS) { known[r].gen = gen; known[r].id = id; } }
static int t_name(XnTmGame *g, const uint32_t *w, uint32_t n) {
  (void)g;
  for (n &= ~(uint32_t)XN_TM_NAME_UNSEEN; with_owner && n--; w += 8) {
    const Row *r = row_at(w);
    if (!image(w) || !w[4] || !r) continue;
    const int t = texture_of(r->own);
    if (t && (known[w[4]].gen != w[5] || known[w[4]].id != tex[t].tm)) FAIL("the owner is not told which texture row %u shows", w[4]);
  }
  if (stale) { stale--; return 1; }
  return 0;
}
static void t_words(XnTmGame *g, const uint32_t *w, uint32_t n) { (void)g; (void)w; (void)n; }
static void t_device(XnTmGame *g, struct GfxDevice *d) { (void)g; (void)d; }
static void t_ids(XnTmGame *g, const uint32_t *ids, uint32_t n) { (void)g; (void)ids; (void)n; }
static void t_sync(XnTmGame *g) { (void)g; }
static void t_id(XnTmGame *g, uint32_t id) { (void)g; (void)id; }
static void t_home(XnTmGame *g, uint32_t id, uint32_t mips) { (void)g; (void)id; (void)mips; }
static void t_wrote(XnTmGame *g, uint32_t q, uint64_t va, uint64_t n, uint32_t by, uint64_t at) { (void)g; (void)q; (void)va; (void)n; (void)by; (void)at; }
static void t_surface(XnTmGame *g, TexId id, uint64_t va, uint64_t n) { (void)g; (void)id; (void)va; (void)n; }
static void t_surface_wrote(XnTmGame *g, uint32_t q, TexId id, uint64_t at) { (void)g; (void)q; (void)id; (void)at; }
static void t_made(XnTmGame *g, const TexDesc *d, uint64_t va) { (void)g; (void)d; (void)va; }
static const XnTmOps ops = {.take = t_take, .give = t_give, .row = t_row, .name = t_name, .sync_words = t_words, .device = t_device, .hold = t_ids, .let_go = t_ids, .sync = t_sync,
                            .home = t_home, .barrier = t_id, .wrote = t_wrote, .surface = t_surface, .surface_wrote = t_surface_wrote, .made = t_made};

// the game's calls
static D3D12_CPU_DESCRIPTOR_HANDLE cpu(const Heap *h, uint32_t i) { return (D3D12_CPU_DESCRIPTOR_HANDLE){h->at + 32ull * i}; }
// A texture without an upload under way, or the empty view, goes into the slot at once: what older work finds there from then on is not said.
static void at_once(const Heap *to, uint32_t i, int t, uint32_t m) { if (to == &V && (t != V.has[i] || m != V.from[i]) && !(t && (tex[t].pending || (late_black && !refuse && is_black(tex[t].row, tex[t].gen))))) anything(i); }
static void copy(Heap *to, uint32_t di, Heap *from, uint32_t si, uint32_t n) {   // CopyDescriptorsSimple
  for (uint32_t i = 0; i < n; i++) at_once(to, di + i, from->has[si + i], from->from[si + i]);
  C(dev, CopyDescriptorsSimple, n, cpu(to, di), cpu(from, si), VIEWS_T);
  memmove(to->has + di, from->has + si, n); memmove(to->from + di, from->from + si, n);
  look();
}
typedef struct { Heap *h; uint32_t at, n; } Range;
static void copy_ranges(const Range *to, uint32_t nt, const Range *from, uint32_t nf) {   // CopyDescriptors
  static D3D12_CPU_DESCRIPTOR_HANDLE d[SLOTS], s[SLOTS];
  static UINT dn[SLOTS], sn[SLOTS];
  static uint8_t all[SLOTS], lev[SLOTS];
  uint32_t k = 0;
  for (uint32_t i = 0; i < nf; i++) { s[i] = cpu(from[i].h, from[i].at); sn[i] = from[i].n; memcpy(all + k, from[i].h->has + from[i].at, from[i].n); memcpy(lev + k, from[i].h->from + from[i].at, from[i].n); k += from[i].n; }
  for (uint32_t i = 0; i < nt; i++) { d[i] = cpu(to[i].h, to[i].at); dn[i] = to[i].n; }
  k = 0;
  for (uint32_t i = 0; i < nt; i++) for (uint32_t j = 0; j < to[i].n; j++, k++) at_once(to[i].h, to[i].at + j, all[k], lev[k]);
  C(dev, CopyDescriptors, nt, d, dn, nf, s, sn, VIEWS_T);
  k = 0;
  for (uint32_t i = 0; i < nt; i++) { memcpy(to[i].h->has + to[i].at, all + k, to[i].n); memcpy(to[i].h->from + to[i].at, lev + k, to[i].n); k += to[i].n; }
  look();
}
static void view(Heap *h, uint32_t i, int t) {       // CreateShaderResourceView; 0: the empty view
  const D3D12_SHADER_RESOURCE_VIEW_DESC none = {.Format = DXGI_FORMAT_R8G8B8A8_UNORM, .ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D,
                                               .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, .Texture2D = {.MipLevels = 1}};
  at_once(h, i, t, 0);
  C(dev, CreateShaderResourceView, t ? tex[t].res : NULL, t ? NULL : &none, cpu(h, i));
  h->has[i] = (uint8_t)t; h->from[i] = 0;
}
static void view_from(Heap *h, uint32_t i, int t, uint32_t m, int swapped) {   // t from level m on; swapped: red and green change places
  const D3D12_SHADER_RESOURCE_VIEW_DESC v = {.Format = DXGI_FORMAT_R8G8B8A8_UNORM, .ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D,
                                            .Shader4ComponentMapping = swapped ? (1u | 0u << 3 | 2u << 6 | 3u << 9 | 1u << 12) : D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
                                            .Texture2D = {.MostDetailedMip = m, .MipLevels = MIPS - m}};
  at_once(h, i, t, m);
  C(dev, CreateShaderResourceView, tex[t].res, &v, cpu(h, i));
  h->has[i] = (uint8_t)t; h->from[i] = (uint8_t)m;
  look();
}
static void on_fault(void *ctx, const char *name, const char *detail) { (void)ctx; FAIL("gfx fault %s: %s", name, detail); }
static void heap(Heap *h, int visible) {
  const D3D12_DESCRIPTOR_HEAP_DESC d = {VIEWS_T, SLOTS, visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : 0, 0};
  *h = (Heap){0};
  if (C(dev, CreateDescriptorHeap, &d, &IID_ID3D12DescriptorHeap, (void **)&h->h) != S_OK) { fprintf(stderr, "no heap\n"); exit(2); }
  D3D12_CPU_DESCRIPTOR_HANDLE start;
  h->at = C(h->h, GetCPUDescriptorHandleForHeapStart, &start)->ptr;
}
static void look_at_heaps(uint64_t frame) {          // as rt_view_rows_step
  int exact = 0;
  (void)gfxDeviceTouchLiveDescRows(dev, NULL, &exact);
  if (exact) (void)xn_ra_note_exact_census(gfxDeviceRa(dev), frame); else FAIL("the look at the heaps was not complete");
}
static void shared_row(int t) { view(&S, (uint32_t)t, t); const uint32_t *w = words(&S, (uint32_t)t); tex[t].row = w[4]; tex[t].gen = w[5]; }
static void shared_views(int t) { for (uint32_t m = 1; m < MIPS; m++) { view_from(&S, TEXTURES + 1, t, m, 0); const uint32_t *w = words(&S, TEXTURES + 1); tex[t].vrow[m] = w[4]; tex[t].vgen[m] = w[5]; } }
static void begin(int on, int owner) {
  mockReset();
  memset(row, 0, sizeof row); memset(work, 0, sizeof work); memset(tex, 0, sizeof tex); memset(known, 0, sizeof known);
  over = gate = 0; now = ended = 0; moving = stale = same_as = 0; memset(also, 0, sizeof also); memset(not_along, 0, sizeof not_along); along = 0; waits = staged = refuse = owner_ids = 0; with_owner = owner;
  MemErr me = MEM_OK; ExecErr ee = EXEC_OK;
  mem = memCreate(NULL, &me); store = texCreate(mem);
  const ExecConfig ec = {.queues = 4, .view_rows = ROWS, .sampler_rows = 32, .clock_hz = 100000000ull};
  ex = execCreate(NULL, mem, &ec, &ee);
  const GfxConfig gc = {.fault = on_fault, .queues = 4, .view_rows = ROWS, .sampler_rows = 32, .timestamp_hz = 100000000ull, .lazy_pso = 1};
  g_xn_tm_ops = owner ? &ops : NULL;
  own_row_switch(on);
  if (gfxCreateDevice(mem, store, ex, &gc, &IID_ID3D12Device2, (void **)&dev) != S_OK) { fprintf(stderr, "no device\n"); exit(2); }
  gfxOwnRows(dev, own_on);
  heap(&V, 1); heap(&W, 0); heap(&S, 0);
  for (int t = 1; t <= TEXTURES; t++) {
    const D3D12_HEAP_PROPERTIES hp = {.Type = D3D12_HEAP_TYPE_DEFAULT};
    const D3D12_RESOURCE_DESC d = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = 64, .Height = 64, .DepthOrArraySize = 1, .MipLevels = MIPS,
                                   .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc = {1, 0}, .Layout = 0x100 | 27};
    if (C(dev, CreateCommittedResource, &hp, 0, &d, 0, NULL, &IID_ID3D12Resource, (void **)&tex[t].res) != S_OK) { fprintf(stderr, "no texture\n"); exit(2); }
    const GfxResource *r = (const GfxResource *)tex[t].res;
    tex[t].base = r->tex; tex[t].tm = r->tm_id;
    if (owner && !r->tm_id) { fprintf(stderr, "the owner got no texture\n"); exit(2); }
    shared_row(t);
  }
}
static void end(void) {
  all_end();
  submit(); all_end();
  over = 1;
  for (int t = 1; t <= TEXTURES; t++) if (tex[t].res) C(tex[t].res, Release);
  C(V.h, Release); C(W.h, Release); C(S.h, Release);
  all_end();
  execDrain(ex);
  CHECK(!mockLiveRows(), "%u rows are left when all textures are gone", mockLiveRows());
  CHECK(!mockErrors(), "the backend says: %s", mockErrorText());
  C(dev, Release);
  execDestroy(ex); texDestroy(store); memDestroy(mem);
}
// Textures 1 to 8 are old and lie in slots 0 to 599; 9 to 24 are new, each in use through a slot of its own from used on, so the shared row
// cannot be staged, and an upload into each is pending. Older work is under way. W holds the new ones in slots 0 to 399.
enum { OLD = 8, NEW = TEXTURES - OLD };
static int old_at(uint32_t i) { return 1 + (int)(i % OLD); }
static int new_at(uint32_t i) { return OLD + 1 + (int)(i % NEW); }
static void scene(void) {
  for (uint32_t i = 0; i < 600; i++) copy(&V, i, &S, (uint32_t)old_at(i), 1);
  for (uint32_t i = 0; i < NEW; i++) copy(&V, USED + i, &S, (uint32_t)new_at(i), 1);
  for (uint32_t i = 0; i < 400; i++) copy(&W, i, &S, (uint32_t)new_at(i), 1);
  submit();
  for (uint32_t i = 0; i < NEW; i++) tex[new_at(i)].pending = 1;
  waits = staged = 0;
}
static void uploads_end(void) { all_end(); for (int t = 1; t <= TEXTURES; t++) tex[t].pending = 0; }
// n slots of V from `at` on have rows of their own, and nobody waited.
static void got(uint32_t at, uint32_t n) {
  CHECK(own_rows(at, at + n) == n, "%u of %u slots have a row of their own", own_rows(at, at + n), n);
  CHECK(!waits, "%u waits", waits);
}
static void after(uint32_t at, uint32_t n) {         // later work, the upload's end; a new write goes back to the shared row
  submit(); look();
  submit(); look();
  uploads_end(); look();
  submit(); all_end();
  static uint8_t had[SLOTS];
  memcpy(had, V.has, sizeof had);
  for (uint32_t i = at; i < at + n; i++) copy(&V, i, &S, had[i], 1);
  CHECK(!own_rows(at, at + n), "%u slots keep a row of their own when all is over and they are written again", own_rows(at, at + n));
}

// the cases
static void c_one(void) {
  scene();
  for (uint32_t i = 0; i < 40; i++) copy(&V, i, &S, (uint32_t)new_at(i), 1);
  got(0, 40); after(0, 40);
}
static void c_one_range(void) {
  scene();
  for (uint32_t i = 0; i < 40; i++) copy_ranges(&(Range){&V, i, 1}, 1, &(Range){&W, i, 1}, 1);
  got(0, 40); after(0, 40);
}
static void c_made_there(void) {                     // CreateShaderResourceView straight into the visible heap
  scene();
  for (uint32_t i = 0; i < 40; i++) { view(&V, i, new_at(i)); look(); }
  got(0, 40); after(0, 40);
}
static void c_run(void) { scene(); copy(&V, 0, &W, 0, 300); got(0, 300); after(0, 300); }
static void c_gather(void) {
  scene();
  Range from[150];
  for (uint32_t i = 0; i < 150; i++) from[i] = (Range){&W, (i * 7) % 400, 1};
  copy_ranges(&(Range){&V, 0, 150}, 1, from, 150);
  got(0, 150); after(0, 150);
}
static void c_ranges_cross(void) {                   // the ranges' extents overlap: everything is read before anything is written
  scene();
  copy(&V, 0, &W, 0, 50); copy(&V, 500, &W, 50, 50);
  copy_ranges((Range[]){{&V, 200, 60}, {&V, 260, 40}}, 2, (Range[]){{&V, 0, 50}, {&V, 500, 50}}, 2);
  got(0, 50); got(200, 100); got(500, 50); after(200, 100);
}
static void c_slot_to_slot(void) {                   // out of a visible slot that has a row of its own, one, a run, gathered
  scene();
  copy(&V, 0, &W, 0, 200);
  copy(&V, 200, &V, 0, 1);
  copy(&V, 201, &V, 1, 1);
  copy(&V, 202, &V, 2, 150);
  Range from[40];
  for (uint32_t i = 0; i < 40; i++) from[i] = (Range){&V, i * 5, 1};
  copy_ranges(&(Range){&V, 400, 40}, 1, from, 40);
  got(0, 352); got(400, 40); after(0, 352);
}
static void c_cpu_heap(void) {                       // visible, CPU, CPU, visible
  scene();
  copy(&V, 0, &W, 0, 200);
  copy(&W, 400, &V, 0, 1); copy(&W, 401, &V, 1, 1);
  copy(&W, 402, &V, 2, 198);
  Range from[40];
  for (uint32_t i = 0; i < 40; i++) from[i] = (Range){&V, i * 3, 1};
  copy_ranges(&(Range){&W, 700, 40}, 1, from, 40);
  copy_ranges(&(Range){&W, 760, 1}, 1, &(Range){&V, 5, 1}, 1);   // one through CopyDescriptors goes another way than one through CopyDescriptorsSimple
  copy_ranges((Range[]){{&W, 800, 10}, {&W, 810, 10}}, 2, (Range[]){{&V, 20, 5}, {&V, 60, 15}}, 2);
  copy(&W, 600, &W, 400, 100);
  copy(&V, 200, &W, 600, 100);
  got(0, 300); after(0, 300);
}
static void c_overlap(void) {                        // a run moved by one slot, both ways, across the block of 128
  scene();
  for (uint32_t i = 0; i < 200; i++) copy(&W, i, &S, (uint32_t)new_at(3), 1);
  copy(&V, 0, &W, 0, 200);
  copy(&V, 1, &V, 0, 200);                           // the same texture: each row stays where it is, the last slot gets one
  got(0, 201);
  copy(&V, 0, &V, 1, 200);
  got(0, 201);
  end(); begin(1, with_owner); scene();
  copy(&V, 0, &W, 0, 200);
  copy(&V, 1, &V, 0, 200);                           // other textures: the old rows are staged themselves, so a wait is right
  copy(&V, 0, &V, 1, 200);
  after(0, 201);
}
static void c_over_itself(void) {                    // the texture is written again into the slot that has its own row
  scene();
  copy(&V, 0, &W, 0, 1);
  const uint32_t r = words(&V, 0)[4];
  got(0, 1);
  copy(&V, 0, &W, 0, 1); copy(&V, 0, &S, (uint32_t)new_at(0), 1); copy_ranges(&(Range){&V, 0, 1}, 1, &(Range){&W, 0, 1}, 1);
  view(&V, 0, new_at(0)); look();
  CHECK(words(&V, 0)[4] == r, "the slot's row changed from %u to %u", r, words(&V, 0)[4]);
  got(0, 1);
  submit();                                          // its change is on the way
  copy(&V, 0, &W, 0, 1);
  CHECK(words(&V, 0)[4] == r, "the slot's row changed from %u to %u while its change is on the way", r, words(&V, 0)[4]);
  tex[new_at(0)].pending = 0;                        // the upload has ended, the work that changes the row has not, nor has the older
  copy(&V, 0, &W, 0, 1);
  CHECK(words(&V, 0)[4] == r, "the slot's row changed from %u to %u when the upload had ended and its change had not", r, words(&V, 0)[4]);
  after(0, 1);
}
static void c_third(void) {                          // overwritten once more before the first change: that waits only if work came in between
  scene();
  copy(&V, 0, &W, 0, 1);
  copy(&V, 0, &W, 1, 1);
  CHECK(!waits, "%u waits with no work in between", waits);
  uploads_end(); submit();
  tex[new_at(2)].pending = tex[new_at(3)].pending = 1;
  waits = 0;
  copy(&V, 1, &W, 2, 1);
  got(1, 1);
  submit();                                          // work between the two writes
  copy(&V, 1, &W, 3, 1);
  CHECK(waits == 1, "%u waits and not one, with work in between", waits);
  after(0, 2);
}
static void c_refused(void) {                        // the row cannot be staged: a wait as before, and no row is left over
  scene();
  const uint32_t before = mockLiveRows();
  refuse = 1;
  copy(&V, 0, &W, 0, 1);
  CHECK(waits == 1, "%u waits and not one", waits);
  CHECK(!own_rows(0, 1), "the slot has a row of its own that was not staged");
  all_end();
  CHECK(mockLiveRows() == before, "%u rows and not %u after a refusal", mockLiveRows(), before);
}
static void c_empty(void) {                          // the slot held the empty view
  scene();
  for (uint32_t i = 700; i < 710; i++) view(&V, i, 0);
  submit();
  copy(&V, 700, &W, 0, 5);
  for (uint32_t i = 5; i < 10; i++) { view(&V, 700 + i, new_at(i)); look(); }   // CreateShaderResourceView
  got(700, 10);
  after(700, 10);
}
static void c_written_twice(void) {                  // twice, three times, with no work in between: nobody waits. With work in between: a wait
  scene();
  for (uint32_t i = 700; i < 710; i++) view(&V, i, 0);
  submit();
  for (uint32_t k = 0; k < 3; k++) { copy(&V, 0, &W, k, 40); copy(&V, 700, &W, 5 + k, 10); }
  got(0, 40); got(700, 10);
  after(0, 40); after(700, 10);
  submit();
  for (uint32_t i = 0; i < NEW; i++) tex[new_at(i)].pending = 1;
  waits = 0;
  copy(&V, 0, &W, 1, 1);
  submit();
  CHECK(!waits, "%u waits at the first write", waits);
  copy(&V, 0, &W, 2, 1);
  CHECK(waits == 1, "%u waits, not one, when work was handed over between two writes", waits);
}
// The slot goes on to another view of the same texture while its row still waits, with work in between (xn_same_staged.h).
static int same_scene(int whole) {                    // the slots 0 to 19 show old textures, and older work reads them
  scene();
  const int t = new_at(0);
  shared_views(t);
  tex[t].whole = whole;
  gate = 1;                                          // from now on nothing runs until a wait or open_gate
  return t;
}
static void c_same_texture(void) {
  const int t = same_scene(0);
  view_from(&V, 0, t, 1, 0); submit(); view_from(&V, 0, t, 0, 0);
  CHECK(!waits && along == 1, "%u waits, %u rows that went along, for a finer view of the same texture", waits, along);
  view_from(&V, 1, t, 2, 0); submit(); view_from(&V, 1, t, 1, 0); submit(); view_from(&V, 1, t, 0, 0); submit();   // three times
  CHECK(!waits && along == 3, "%u waits, %u rows that went along, for three views one behind the other", waits, along);
  view(&V, 2, 0); submit(); view_from(&V, 2, t, 1, 0); submit(); view_from(&V, 2, t, 0, 0);                       // over the empty view
  CHECK(!waits && along == 4, "%u waits, %u rows that went along, over the empty view", waits, along);
  for (uint32_t m = 3; m-- > 0;) { view_from(&W, 3, t, m, 0); copy(&V, 3, &W, 3, 1); submit(); }                 // by copies
  CHECK(!waits && along == 6, "%u waits, %u rows that went along, for copies", waits, along);
  look(); open_gate(); look();
  after(0, 4);
}
static void refused_as(uint32_t why, const char *what) { CHECK(waits == 1 && not_along[why] && !along, "%s: %u waits, not one, refused for this %u times, %u rows went along", what, waits, not_along[why], along); look(); submit(); look(); }
static void c_same_coarser(void) { g_xn_late_view = 0; const int t = same_scene(0); view_from(&V, 0, t, 1, 0); submit(); view_from(&V, 0, t, 2, 0); refused_as(XN_SAME_LEVELS, "a coarser view"); }
static void c_same_whole(void) {
  g_xn_late_view = 0;
  const int t = same_scene(1);
  view_from(&V, 0, t, 1, 0); submit();
  tex[t].filled = now;                               // level 0 is uploaded behind that work
  view_from(&V, 0, t, 0, 0);
  refused_as(XN_SAME_WHOLE, "a texture with all its levels");
}
static void c_same_channels(void) { const int t = same_scene(0); view_from(&V, 0, t, 1, 0); submit(); view_from(&V, 0, t, 0, 1); refused_as(XN_SAME_VIEW, "other channels"); }
static void c_same_not(void) { const int t = same_scene(0); view_from(&V, 0, t, 0, 0); submit(); copy(&V, 0, &S, (uint32_t)new_at(1), 1); refused_as(XN_SAME_TEXTURE, "another texture"); }
static void c_same_rule(void) {                      // what the model never asks, too
  const XnSameView o = {.texture = 7, .format = 1, .type = 2, .first = 1, .end = 5, .slice = 0, .slices = 1, .word1 = 9, .word3 = 1u << 12 | 4u << 16 | 0xfac, .by_level = 1};
#define SAYS(want, changed, n_at, ...) do { XnSameView n = o; __VA_ARGS__; const uint32_t is = xnSameStaged(&o, &n, changed, 50, n_at); CHECK(is == (want), "the rule says %u, not %u: " #__VA_ARGS__, is, (uint32_t)(want)); } while (0)
  SAYS(XN_SAME_GO, 0, UINT64_MAX, n.first = 0, n.word3 = 4u << 16 | 0xfac);
  SAYS(XN_SAME_GO, 0, 50, (void)n);
  SAYS(XN_SAME_TIME, 0, 49, (void)n); SAYS(XN_SAME_TIME, 0, 51, (void)n);
  SAYS(XN_SAME_CHANGED, 1, UINT64_MAX, (void)n);
  SAYS(XN_SAME_TEXTURE, 0, UINT64_MAX, n.texture = 8);
  SAYS(XN_SAME_VIEW, 0, UINT64_MAX, n.format = 3); SAYS(XN_SAME_VIEW, 0, UINT64_MAX, n.type = 3); SAYS(XN_SAME_VIEW, 0, UINT64_MAX, n.slice = 1); SAYS(XN_SAME_VIEW, 0, UINT64_MAX, n.slices = 2);
  SAYS(XN_SAME_VIEW, 0, UINT64_MAX, n.word1 = 8); SAYS(XN_SAME_VIEW, 0, UINT64_MAX, n.word3 ^= 1);
  SAYS(XN_SAME_LEVELS, 0, UINT64_MAX, n.first = 2); SAYS(XN_SAME_LEVELS, 0, UINT64_MAX, n.end = 4);
  SAYS(XN_SAME_GO, 0, UINT64_MAX, n.by_level = 0);
  SAYS(XN_SAME_WHOLE, 0, UINT64_MAX, n.by_level = 0, n.first = 0); SAYS(XN_SAME_WHOLE, 0, UINT64_MAX, n.by_level = 0, n.end = 6);
#undef SAYS
}
static void c_by_memory(void) {                      // the game copies the bytes itself: the row is in two slots, and stays while one names it
  scene();
  copy(&V, 0, &W, 0, 1);
  const uint32_t r = words(&V, 0)[4], gen = words(&V, 0)[5];
  submit(); uploads_end(); submit(); all_end();
  memcpy((void *)(uintptr_t)(V.at + 32 * 700), words(&V, 0), 32);
  V.has[700] = V.has[0];
  copy(&V, 0, &S, 1, 1);
  for (uint32_t k = 0; k < 12; k++) { look_at_heaps(1000 + 1000 * k); (void)gfxDeviceReclaimStaleViewRows(dev, 1000 + 1000 * k, 1, 2, 4096, 1, NULL, NULL); all_end(); }
  CHECK(row[r].live && row[r].gen == gen, "row %u was freed while a slot names it", r);
  look();
  copy(&V, 700, &S, 1, 1);
  for (uint32_t k = 0; k < 12; k++) { look_at_heaps(100000 + 1000 * k); (void)gfxDeviceReclaimStaleViewRows(dev, 100000 + 1000 * k, 1, 2, 4096, 1, NULL, NULL); all_end(); }
  CHECK(!row[r].live || row[r].gen != gen, "row %u is kept though no slot names it", r);
}
// The game keeps the bytes of a slot in memory of its own, the row is taken back, and then the bytes come into a slot again.
static uint32_t early_slot;                          // watch this slot of V: what was in it when exec was asked for its texture's early upload
static struct { uint32_t n, row; } early;
void execPromoteDsEarlyForTex(Exec *e, ExecHandle h) {
  if (early_slot && base_of(h) == tex[new_at(0)].base) { early.n++; early.row = words(&V, early_slot)[4]; }
  base_early(e, h);
}
static void c_taken_back(void) {
  scene();
  const int t = new_at(0);
  copy(&V, 0, &W, 0, 1);
  got(0, 1);
  uint32_t kept[8];
  memcpy(kept, words(&V, 0), sizeof kept);
  submit(); uploads_end(); submit(); all_end();
  copy(&V, 0, &S, 1, 1);
  uint32_t n = 0;
  for (uint32_t k = 1; k <= 4; k++) { look_at_heaps(1000 * k); n += gfxOwnRowReclaim(dev, 1000 * k, 0); all_end(); }
  CHECK(n == 1 && (!row[kept[4]].live || row[kept[4]].gen != kept[5]), "%u rows were taken back: the case proves nothing", n);
  GfxOwnRowStats a, b, c;
  gfxOwnRowStats(dev, &a);
  // Into the CPU's heap by the game itself, from there by the ways of D3D12.
  memcpy((void *)(uintptr_t)(W.at + 32 * 500), kept, 32);
  C(dev, CopyDescriptorsSimple, 1, cpu(&V, 700), cpu(&W, 500), VIEWS_T); V.has[700] = (uint8_t)t;
  look();
  memcpy((void *)(uintptr_t)(W.at + 32 * 501), kept, 32);
  C(dev, CopyDescriptorsSimple, 2, cpu(&V, 701), cpu(&W, 500), VIEWS_T); V.has[701] = V.has[702] = (uint8_t)t;
  look();
  gfxOwnRowStats(dev, &b);
  CHECK(b.back_by_copy - a.back_by_copy == 3, "%llu copies were put right, not 3", (unsigned long long)(b.back_by_copy - a.back_by_copy));
  // Into a visible slot by the game itself: right from the next look at the heaps on, but not while an upload is under way.
  memcpy((void *)(uintptr_t)(V.at + 32 * 710), kept, 32);
  submit();
  tex[t].pending = 1;
  look_at_heaps(6000);
  CHECK(!memcmp(words(&V, 710), kept, 32), "the slot is changed while an upload into the texture is under way");
  uploads_end();
  // The queue may have left out the ticket of an early upload (exec.c, ds_early_hw2_pending): it has to come back before the slot shows the texture.
  early_slot = 710; early.n = 0;
  look_at_heaps(7000);
  early_slot = 0;
  CHECK(early.n == 1 && early.row == kept[4], "early uploads were asked for %u times before slot 710 showed the texture, not once (row %u then)", early.n, early.row);
  V.has[710] = W.has[500] = W.has[501] = (uint8_t)t;
  look();
  gfxOwnRowStats(dev, &c);
  CHECK(c.back_in_slot - b.back_in_slot == 3, "%llu slots were put right, not 3", (unsigned long long)(c.back_in_slot - b.back_in_slot));
  submit(); all_end();
  // The texture ends: then the bytes name nothing any more.
  for (uint32_t i = 0; i < SLOTS; i++) { if (V.has[i] == t) view(&V, i, 0); if (W.has[i] == t) view(&W, i, 0); }
  view(&S, (uint32_t)t, 0);
  C(tex[t].res, Release); tex[t].res = NULL; tex[t].base = 0;
  all_end();
  memcpy((void *)(uintptr_t)(V.at + 32 * 711), kept, 32);
  look_at_heaps(8000);
  CHECK(!memcmp(words(&V, 711), kept, 32), "a slot was changed that names an ended texture");
}
static void c_shared_gone(void) {                    // the shared row was given back, the own row lives; then it is copied
  scene();
  const int t = new_at(0);
  copy(&V, 0, &W, 0, 1);
  got(0, 1);
  const uint32_t r = tex[t].row, gen = tex[t].gen;
  all_end();                                         // else older work still reads the slot that is overwritten next
  copy(&V, USED, &S, 1, 1);
  for (uint32_t i = 0; i < 400; i++) if (W.has[i] == t) view(&W, i, 0);
  view(&S, (uint32_t)t, 0);
  for (uint32_t k = 0; k < 12; k++) { look_at_heaps(1000 + 1000 * k); (void)gfxDeviceReclaimStaleViewRows(dev, 1000 + 1000 * k, 1, 2, 4096, 1, NULL, NULL); }
  CHECK(row[r].release || row[r].gen != gen, "the shared row is still there: the case proves nothing");
  const uint32_t own = words(&V, 0)[4];
  C(dev, CopyDescriptorsSimple, 1, cpu(&W, 500), cpu(&V, 0), VIEWS_T); W.has[500] = (uint8_t)t;
  CHECK(words(&W, 500)[4] != own, "the own row went into the CPU's heap");
  tex[t].row = words(&W, 500)[4]; tex[t].gen = words(&W, 500)[5];
  look();
  copy(&V, 1, &V, 0, 1);
  CHECK(!waits, "%u waits", waits);
  after(0, 2);
}
static void c_released(void) {                       // the game releases the new texture, or the old one, while the row still waits
  scene();
  copy(&V, 0, &W, 0, 20);
  got(0, 20);
  for (uint32_t i = 0; i < SLOTS; i++) { if (V.has[i] == new_at(1) || V.has[i] == new_at(2)) copy(&V, i, &S, (uint32_t)new_at(0), 1); if (W.has[i] == new_at(1)) copy(&W, i, &S, 1, 1); }
  C(tex[new_at(1)].res, Release); tex[new_at(1)].res = NULL; S.has[new_at(1)] = 0;
  submit(); look(); uploads_end(); submit(); all_end();
}
// a view that goes in a little later (gfx_desc.c, lateAdd)
static uint32_t lates(void) { return gd()->late_n; }
static void ends_up_to(uint64_t k) { look(); ended = k; for (int i = 0; i < WORKS; i++) if (work[i].at <= k) work[i].runs = 0; rows_end(); look(); }
// The slots from 0 on show t from level 1 on, and the change to that runs in the newest work: no row can be staged over it.
static int late_scene(uint32_t n) {
  scene();
  const int t = new_at(0);
  shared_views(t);
  waits = 0;
  for (uint32_t i = 0; i < n; i++) view_from(&V, i, t, 1, 0);
  submit();
  return t;
}
// The older change ends while newer work runs and the upload is under way. So what goes in now has to be staged.
static void change_ends(void) {
  const uint64_t flip = row_at(words(&V, 0))->flip;
  const uint32_t n = lates();
  submit(); look();
  CHECK(lates() == n, "%u of %u views went in while the change of the old row was running", n - lates(), n);
  ends_up_to(flip);
}
// The new texture's shared row is in no slot, and an ordinary change of it is in the ticket of the second of two older works (its conversion too). Then
// the row goes into slot 0, which both read. Staged as it is, the change would undo the staging, and the second work would find the new texture.
static void busy_scene(void) {
  const int t = new_at(0);
  copy(&V, 0, &S, 1, 1);
  submit(); submit();
  row[tex[t].row].last = now;
  tex[t].pending = 1;
  waits = staged = 0;
  copy(&V, 0, &S, (uint32_t)t, 1);
}
static void c_busy_row(void) { busy_scene(); got(0, 1); after(0, 1); }
// The same, and the encoder is faster than the staging for the first n rows of the slot's own.
static void busy_race(uint32_t n) {
  GfxOwnRowStats a, b;
  gfxOwnRowStats(dev, &a);
  races = n;
  busy_scene();
  gfxOwnRowStats(dev, &b);
  CHECK(!races && b.raced - a.raced == (n < 3 ? n : 3) && b.refused - a.refused == (n > 3), "%u rows changed at once: %llu made again, %llu refused, %u left", n, (unsigned long long)(b.raced - a.raced), (unsigned long long)(b.refused - a.refused), races);
}
static void c_busy_race(void) { busy_race(1); got(0, 1); after(0, 1); }
static void c_busy_race_most(void) { busy_race(3); got(0, 1); after(0, 1); }
static void c_busy_race_lost(void) {                 // four times: only now the game's thread waits, as another texture is in the slot
  busy_race(4);
  CHECK(waits == 1 && !lates(), "%u waits, %u views left for later", waits, lates());
}
// And if the slot shows the same texture from another level on, nobody waits even then: the view goes in with the next work.
static void c_busy_race_late(void) {
  const int t = new_at(0);
  shared_views(t);
  view_from(&V, 0, t, 1, 0);
  submit(); all_end();
  submit(); submit();
  row[tex[t].row].last = now;
  tex[t].pending = 1;
  waits = 0; races = 4;
  view(&V, 0, t);                                    // a copy has no such way out, it waits
  CHECK(!races && !waits && lates() == 1, "%u races left, %u waits, %u views left for later", races, waits, lates());
  submit(); look();
  CHECK(!lates() && !waits, "after the next work: %u views left for later, %u waits", lates(), waits);
  uploads_end(); submit(); look();
}
static void c_busy_row_before(void) {                // with STAGE_BUSY_ROW 0 the look has to find just that, else c_busy_row proves nothing
  busy_row = 0;
  told = 99;                                         // these failures are wanted
  busy_scene();
  const int found = fails;
  fails = told = 0;
  CHECK(found == 1 && staged == 1 && !own_rows(0, 1), "the old rule: %d wrong looks and not one, %u rows staged, %u rows of their own", found, staged, own_rows(0, 1));
  ended = now;
  for (int k = 0; k < WORKS; k++) work[k].runs = 0;
}
// As busy_scene, but the conversion has ended before the change of the row, so no upload is pending: the row shows nothing until then (LATE_BLACK).
static void black_scene(void) {
  const int t = new_at(0);
  copy(&V, 0, &S, 1, 1);
  submit(); submit();
  row[tex[t].row].last = now;
  black_row = tex[t].row;
  tex[t].pending = 0;
  waits = staged = 0;
  memset(black_asked, 0, sizeof black_asked);
  copy(&V, 0, &S, (uint32_t)t, 1);
}
static void c_black_row(void) { black_scene(); CHECK(black_asked[1] == 1 && !black_asked[2], "%u staged, %u refused", black_asked[1], black_asked[2]); got(0, 1); black_row = 0; after(0, 1); }
static void c_black_row_before(void) {
  late_black = 0;
  black_scene();
  CHECK(!staged && !waits && !own_rows(0, 1) && !black_asked[1], "switched off: %u rows staged, %u waits, %u rows of their own", staged, waits, own_rows(0, 1));
  ended = now;
  for (int k = 0; k < WORKS; k++) work[k].runs = 0;
}
// Two slots, and the row's change is still queued: the first gets the shared row, staged over what it had. In the second that row would show the first
// slot's old texture to older work, so this one needs a row of its own.
static void black_runs(void) { row[black_row].last = now + 1; black_waits = 0; }   // the queued change goes into the next work
static void black_two(void) {
  const int t = new_at(0);
  copy(&V, 0, &S, 1, 1); copy(&V, 1, &S, 2, 1);
  submit(); submit();
  black_row = tex[t].row; black_waits = 1;
  tex[t].pending = 0;
  waits = staged = 0;
  copy(&V, 0, &S, (uint32_t)t, 1);
  copy(&V, 1, &S, (uint32_t)t, 1);
}
static void c_black_two(void) {
  black_two(); look();
  CHECK(!waits && staged == 2 && !own_rows(0, 1) && own_rows(1, 2) == 1, "%u waits, %u rows staged, own rows %u and %u", waits, staged, own_rows(0, 1), own_rows(1, 2));
  black_runs();
  after(0, 2);
}
static void c_black_two_before(void) {               // without that question the look has to find it
  black_old = 1;
  told = 99;
  black_two(); look();
  const int found = fails;
  fails = told = 0;
  CHECK(found > 0 && staged == 1 && !own_rows(0, 2), "the old rule: %d wrong looks, %u rows staged, %u rows of their own", found, staged, own_rows(0, 2));
  black_row = black_waits = 0;
  ended = now;
  for (int k = 0; k < WORKS; k++) work[k].runs = 0;
}
// One of the two slots shows nothing. Older work has to go on finding nothing there, and not the other slot's old texture. empty: which slot is it, the
// one that is written first or second.
static void black_empty(uint32_t empty) {
  const int t = new_at(0);
  view(&V, empty, 0); copy(&V, !empty, &S, 1, 1);
  submit(); submit();
  black_row = tex[t].row; black_waits = 1;
  tex[t].pending = 0;
  waits = staged = 0;
  copy(&V, 0, &S, (uint32_t)t, 1);
  copy(&V, 1, &S, (uint32_t)t, 1);
}
static void black_empty_right(uint32_t empty) {
  black_empty(empty); look();
  CHECK(!waits && staged == 2 - !empty && !own_rows(0, 1) && own_rows(1, 2) == 1, "%u waits, %u rows staged, own rows %u and %u", waits, staged, own_rows(0, 1), own_rows(1, 2));
  black_runs();
  after(0, 2);
}
static void c_black_empty_second(void) { black_empty_right(1); }
static void c_black_empty_first(void) { black_empty_right(0); }
static void c_black_empty_before(void) {             // without that question the look has to find it
  black_old = 2;
  told = 99;
  black_empty(1); look();
  const int found = fails;
  fails = told = 0;
  CHECK(found > 0 && staged == 1 && !own_rows(0, 2), "the old rule: %d wrong looks, %u rows staged, %u rows of their own", found, staged, own_rows(0, 2));
  black_row = black_waits = 0;
  ended = now;
  for (int k = 0; k < WORKS; k++) work[k].runs = 0;
}
static void c_black_row_refused(void) {              // no row can be staged: it goes in as it is, nobody waits, and no row is left over
  const int t = new_at(0);
  copy(&V, 0, &S, 1, 1);
  submit(); submit();
  row[tex[t].row].last = now;
  black_row = tex[t].row;
  tex[t].pending = 0;
  waits = staged = 0;
  memset(black_asked, 0, sizeof black_asked);
  const uint32_t before = mockLiveRows();
  refuse = 1;
  copy(&V, 0, &S, (uint32_t)t, 1);
  CHECK(!waits && !staged && black_asked[2] == 1 && !own_rows(0, 1), "%u waits, %u staged, %u refused", waits, staged, black_asked[2]);
  ended = now;
  for (int k = 0; k < WORKS; k++) work[k].runs = 0;
  rows_end();                                        // the row that was made for the try goes when the older work has ended
  CHECK(mockLiveRows() == before, "%u rows and not %u after a refusal", mockLiveRows(), before);
}
static void c_busy_row_ended(void) {                 // the change has ended: the shared row is staged as always
  const int t = new_at(0);
  copy(&V, 0, &S, 1, 1);
  submit();
  row[tex[t].row].last = now;
  submit();
  ends_up_to(now - 1);
  tex[t].pending = 1;
  waits = staged = 0;
  copy(&V, 0, &S, (uint32_t)t, 1);
  CHECK(!waits && staged == 1 && !own_rows(0, 1), "%u waits, %u rows staged, %u rows of their own", waits, staged, own_rows(0, 1));
  after(0, 1);
}
static void c_busy_rule(void) {
  CHECK(xnRowOwnChange(10, 0, 9, 1), "a change that runs is not seen");
  CHECK(!xnRowOwnChange(10, 0, 10, 1), "a change that has ended still counts");
  CHECK(!xnRowOwnChange(0, 0, 0, 1), "a row that was never changed counts as changing");
  CHECK(!xnRowOwnChange(10, 1, 9, 1), "a staged row is refused for the change that keeps it up to date");
  CHECK(!xnRowOwnChange(10, 0, 9, 0), "the switch does not switch it off");
}
static void c_late(void) {
  const int t = late_scene(2);
  uint32_t was[8];
  memcpy(was, words(&V, 0), sizeof was);
  view_from(&V, 0, t, 2, 0); view_from(&V, 1, t, 0, 0);   // a coarser and a finer one
  CHECK(!waits && late_at(0) && late_at(1) && !memcmp(was, words(&V, 0), sizeof was), "%u waits, %u views go in later", waits, lates());
  change_ends();
  submit(); look();
  CHECK(!waits && !lates(), "%u waits, %u views not in yet", waits, lates());
  CHECK(row_at(words(&V, 0))->flip == now && row_at(words(&V, 1))->flip == now, "the new rows were not staged for the older work");
  CHECK(!own_rows(0, 1), "a row that was in no slot counts as shown");
  submit(); look(); uploads_end(); look();
}
static void c_late_reasons(void) {
  const int t = late_scene(3);
  gate = 1;                                          // the next staged rows stay staged
  view_from(&V, 5, t, 1, 0); submit();
  moving = words(&V, 5)[4];
  view_from(&V, 5, t, 2, 0);                         // OLD_STAGED, and then OLD_CHANGES
  CHECK(!waits && late_at(5), "%u waits over a staged row", waits);
  open_gate(); submit(); look(); submit();
  ends_up_to(row_at(words(&V, 5))->flip);
  view_from(&V, 6, t, 1, 0); submit(); look();
  CHECK(late_at(5), "the view went in while the levels of the old row change");
  moving = 0;
  submit(); look();
  CHECK(!waits && !late_at(5), "%u waits, %u views not in yet", waits, lates());
}
static void c_late_whole(void) {                     // not by level: level 0 is filled behind work for which the slot began at level 1
  const int t = same_scene(1);
  gate = 0;
  view_from(&V, 0, t, 1, 0); submit();
  tex[t].filled = now;
  view_from(&V, 0, t, 0, 0);
  CHECK(!waits && late_at(0), "%u waits", waits);
  change_ends();
  submit(); look();
  CHECK(!waits && !lates(), "%u waits, %u views not in yet", waits, lates());
  submit(); look();
}
static void buffer(uint32_t i) {                     // CreateConstantBufferView
  const D3D12_CONSTANT_BUFFER_VIEW_DESC b = {.BufferLocation = 0x123450000ull + 256u * i, .SizeInBytes = 256};
  anything(i);
  C(dev, CreateConstantBufferView, &b, cpu(&V, i));
  V.has[i] = V.from[i] = 0;
}
// Every write in the meantime wins, also one of just what the slot shows.
static void c_late_again(void) {
  enum { N = 16 };
  const int t = late_scene(N);
  uint32_t now_in[N][8];
  for (uint32_t i = 500; i < 502; i++) view_from(&V, i, t, 1, 0);
  for (uint32_t i = 10; i < 14; i++) view_from(&W, i, t, 1, 0);
  submit();
  for (uint32_t i = 0; i < N; i++) view_from(&V, i, t, 2, 0);
  CHECK(!waits && lates() == N, "%u waits, %u views go in later", waits, lates());
  view_from(&V, 0, t, 1, 0);
  copy(&V, 1, &W, 10, 1);
  copy(&V, 2, &W, 10, 2);
  copy_ranges(&(Range){&V, 4, 2}, 1, (Range[]){{&W, 10, 1}, {&W, 12, 1}}, 2);
  copy_ranges((Range[]){{&V, 6, 1}, {&V, 502, 1}}, 2, &(Range){&V, 500, 2}, 1);   // the ranges' extents overlap
  copy(&V, 8, &W, 10, 1);                            // the short way, now that both heaps are known
  buffer(9);
  anything(10); memcpy((void *)(uintptr_t)(V.at + 320), words(&S, 3), 32); V.has[10] = 3; V.from[10] = 0;   // the game itself, past us
  view(&V, 11, 0);
  copy(&V, 12, &S, 4, 1);
  copy_ranges(&(Range){&V, 13, 1}, 1, &(Range){&W, 11, 1}, 1);
  view_from(&V, 14, t, 0, 0);                        // another one that goes in later
  CHECK(late_at(7) && late_at(14) && late_at(15) && lates() <= 5, "%u views go in later", lates());   // 9 and 10 may stay until the next submission looks
  look();
  for (uint32_t i = 0; i < N; i++) memcpy(now_in[i], words(&V, i), 32);
  for (int k = 0; k < 2; k++) { submit(); look(); ends_up_to(now - 1); }
  submit(); uploads_end(); submit(); look();
  CHECK(!lates(), "%u views not in yet", lates());
  for (uint32_t i = 0; i < 14; i++) CHECK((i == 7) != !memcmp(now_in[i], words(&V, i), 32), "slot %u does not have what the game wrote last", i);   // 7: nobody wrote it again
}
static void c_late_copied(void) {                    // a copy gets the new view, whichever way it goes
  const int t = late_scene(9);
  for (uint32_t i = 0; i < 9; i++) view_from(&V, i, t, 2, 0);
  CHECK(!waits && lates() == 9, "%u waits, %u views go in later", waits, lates());
  copy(&W, 20, &V, 0, 1);
  copy(&W, 21, &V, 1, 2);
  copy_ranges(&(Range){&W, 23, 2}, 1, (Range[]){{&V, 3, 1}, {&V, 5, 1}}, 2);
  copy_ranges(&(Range){&W, 25, 1}, 1, &(Range){&V, 6, 1}, 1);
  copy(&W, 30, &V, 6, 1);                            // the short way
  copy(&V, 300, &V, 7, 1);
  copy_ranges(&(Range){&V, 302, 2}, 1, (Range[]){{&V, 0, 1}, {&V, 400, 1}}, 2);   // the ranges' extents overlap
  CHECK(lates() == 9, "%u views go in later after the copies", lates());
  change_ends();
  submit(); look();
  copy(&W, 31, &V, 6, 1);
  submit(); look(); uploads_end(); look();
}
static void c_late_not(void) {                       // another texture
  late_scene(1);
  view(&V, 0, new_at(1)); look();
  CHECK(waits == 1 && !lates(), "%u waits, not one, %u views go in later", waits, lates());
  submit(); look();
}
static void c_late_look(void) {                      // other channels: see c_same_channels
  const int t = late_scene(1);
  view_from(&V, 0, t, 2, 1);
  CHECK(waits == 1 && !lates(), "%u waits, not one, %u views go in later", waits, lates());
}
static void c_late_off(void) {
  g_xn_late_view = 0;
  const int t = late_scene(1);
  view_from(&V, 0, t, 2, 0);
  CHECK(waits == 1 && !lates(), "%u waits, not one, %u views go in later", waits, lates());
}
static void c_late_plain(void) {                     // without rows of their own
  const int t = late_scene(1);
  waits = 0;
  if (row_at(words(&V, 0))->flip != now) return;     // the row went in without a staging: nothing to see here
  view_from(&V, 0, t, 2, 0);
  CHECK(!waits && late_at(0), "%u waits", waits);
  change_ends(); submit(); look();
  CHECK(!lates(), "%u views not in yet", lates());
}
// Two resources on one texture, as when the game places one anew: it writes the slot with the second and releases the first, whose row the slot still shows.
static void c_late_kept(void) {
  if (!with_owner) return;
  const int t = late_scene(1);
  ID3D12Resource *first = tex[t].res;
  also[0] = words(&V, 0)[4]; also[1] = words(&V, 0)[5];
  same_as = (uint32_t)t;
  const D3D12_HEAP_PROPERTIES hp = {.Type = D3D12_HEAP_TYPE_DEFAULT};
  const D3D12_RESOURCE_DESC rd = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = 64, .Height = 64, .DepthOrArraySize = 1, .MipLevels = MIPS,
                                  .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc = {1, 0}, .Layout = 0x100 | 27};
  CHECK(C(dev, CreateCommittedResource, &hp, 0, &rd, 0, NULL, &IID_ID3D12Resource, (void **)&tex[t].res) == S_OK && !same_as, "no second resource");
  for (uint32_t i = 0; i < SLOTS; i++) { if (i && V.has[i] == t) view(&V, i, 0); if (W.has[i] == t) view(&W, i, 0); }
  shared_row(t); shared_views(t);
  CHECK(tex[t].vrow[2] != also[0] && tex[t].vrow[1] != also[0], "both resources have the same rows: the case proves nothing");
  view_from(&V, 0, t, 2, 0);
  CHECK(!waits && late_at(0), "%u waits", waits);
  C(first, Release);
  look();
  submit(); look();
  ends_up_to(now - 1);
  submit(); look();
  CHECK(!waits && !lates(), "%u waits, %u views not in yet", waits, lates());
  submit(); all_end();
  CHECK(!row[also[0]].live || row[also[0]].gen != also[1], "row %u of the first resource is still there", also[0]);
}
static void c_late_gone(void) {                      // the heap ends, or the texture, before the view went in
  Heap X, Y;
  scene();
  heap(&X, 1); heap(&Y, 1);
  const int a = new_at(1), b = new_at(2);
  waits = 0;
  view_from(&X, 0, a, 1, 0); view_from(&Y, 0, b, 1, 0);
  view_from(&X, 1, a, 0, 0); view_from(&Y, 1, b, 0, 0);
  for (uint32_t i = 0; i < 2; i++) { view(&X, i, 1); view(&Y, i, 1); }
  submit();
  view_from(&X, 0, a, 1, 0); view_from(&Y, 0, b, 1, 0);
  submit();
  view_from(&X, 0, a, 2, 0); view_from(&Y, 0, b, 2, 0);
  CHECK(!waits && lates() == 2, "%u waits, %u views go in later: the case proves nothing", waits, lates());
  C(X.h, Release);
  CHECK(lates() == 1, "%u views go in later after the end of a heap, not one", lates());
  for (uint32_t i = 0; i < SLOTS; i++) { if (V.has[i] == b) copy(&V, i, &S, 1, 1); if (W.has[i] == b) copy(&W, i, &S, 1, 1); }
  C(tex[b].res, Release); tex[b].res = NULL; S.has[b] = 0;
  submit(); submit(); all_end();
  submit();
  CHECK(!lates(), "%u views not in yet", lates());
  C(Y.h, Release);
}
static void c_late_full(void) {
  const uint32_t n = GFX_LATE_MAX + 1;
  const int t = late_scene(n);
  GfxLateStats s;
  for (uint32_t i = 0; i < n; i++) view_from(&V, i, t, 2, 0);
  gfxLateStats(dev, &s);
  CHECK(waits == 1 && s.not_taken == 1 && s.waits == 1, "%u waits, not one, %llu views not taken", waits, (unsigned long long)s.not_taken);
  submit(); look();
  CHECK(!lates(), "%u views not in yet", lates());
}
static void c_late_upload_over(void) {               // the upload ends while the change of the old row still waits: nothing has to be staged any more
  const int t = same_scene(0);
  view_from(&V, 0, t, 1, 0); submit();
  view_from(&V, 0, t, 2, 0);
  CHECK(!waits && late_at(0), "%u waits", waits);
  submit(); look();
  CHECK(late_at(0), "the view went in over a staged row");
  tex[t].pending = 0;
  submit(); look();
  CHECK(!waits && !lates(), "%u waits, %u views not in yet", waits, lates());
}
static void c_late_stale(void) {                     // the texture was written again: the submission that is put brings it up to date, so the next one looks again
  if (!with_owner) return;
  const int t = late_scene(1);
  view_from(&V, 0, t, 2, 0);
  change_ends();
  stale = 2;
  submit(); CHECK(late_at(0), "the view went in with a texture that is out of date");
  submit(); CHECK(late_at(0), "the view went in with a texture that is out of date");
  submit(); CHECK(!lates() && !waits, "%u waits, %u views not in yet", waits, lates());
  look();
}
static void c_late_stale_on(void) {                  // a texture that is written again before every submission: three times the view stays away, then it goes in all the same
  if (!with_owner) return;
  const int t = late_scene(1);
  view_from(&V, 0, t, 2, 0);
  change_ends();
  for (int i = 1; i <= 3; i++) { stale = 100; submit(); CHECK(late_at(0), "the view went in at submission %d", i); }
  stale = 100;
  submit(); CHECK(!lates() && !waits, "%u waits, %u views not in yet after four submissions", waits, lates());
  stale = 0;
  look();
}
static void c_late_queue(void) {                     // ExecuteCommandLists looks at it before the work is put
  const int t = late_scene(1);
  view_from(&V, 0, t, 2, 0);
  CHECK(!waits && late_at(0), "%u waits", waits);
  all_end();
  ID3D12CommandQueue *q = NULL; ID3D12CommandAllocator *a = NULL; ID3D12GraphicsCommandList6 *l = NULL;
  const D3D12_COMMAND_QUEUE_DESC qd = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(C(dev, CreateCommandQueue, &qd, &IID_ID3D12CommandQueue, (void **)&q) == S_OK && C(dev, CreateCommandAllocator, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void **)&a) == S_OK &&
        C(dev, CreateCommandList, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, a, NULL, &IID_ID3D12GraphicsCommandList6, (void **)&l) == S_OK && C(l, Close) == S_OK, "no list");
  void *lists[1] = {l};
  C(q, ExecuteCommandLists, 1, lists);
  CHECK(!lates(), "%u views not in yet", lates());
  anything(0); look();
  C(l, Release); C(a, Release); C(q, Release);
}
static void c_late_refused(void) {                   // no row can be staged when its turn comes: it stays, and its row does not count as shown for it
  const int t = late_scene(1);
  view_from(&V, 0, t, 2, 0);
  change_ends();
  refuse = 1;
  submit(); look();
  CHECK(late_at(0) && !waits, "%u waits, and the view does not wait on", waits);
  ends_up_to(now - 1);
  refuse = 0;
  submit(); look();
  CHECK(!lates() && !waits && !own_rows(0, 1), "%u waits, %u views not in yet, %u rows of their own", waits, lates(), own_rows(0, 1));
}
// The game's calls that take no lock at first, while a submission looks at the slot. They came last, so they have to win: a buffer written into the slot has
// to be there in the end, and whole; a copy out of the slot has the view that the game wrote last, not the one that is shown for a while longer.
enum { RACES = 4000 };
static _Atomic uint32_t race_go, race_done;
static uint32_t race_delay, race_copies;
static D3D12_CONSTANT_BUFFER_VIEW_DESC race_buffer(uint32_t k) { return (D3D12_CONSTANT_BUFFER_VIEW_DESC){.BufferLocation = 0x200000000ull + 256u * k, .SizeInBytes = 256}; }
static void *race_writer(void *arg) {
  (void)arg;
  for (uint32_t k = 1; k <= RACES; k++) {
    while (atomic_load_explicit(&race_go, memory_order_acquire) != k) {}
    for (volatile uint32_t i = 0; i < race_delay; i++) {}
    const D3D12_CONSTANT_BUFFER_VIEW_DESC b = race_buffer(k);
    if (race_copies) C(dev, CopyDescriptorsSimple, 1, cpu(&W, 40), cpu(&V, 0), VIEWS_T);
    else C(dev, CreateConstantBufferView, &b, cpu(&V, 0));
    atomic_store_explicit(&race_done, k, memory_order_release);
  }
  return NULL;
}
static void race(uint32_t copies) {
  const int t = late_scene(1);
  GfxLateStats a, z;
  pthread_t th;
  race_copies = copies;
  copy(&W, 40, &V, 1, 1);                            // both heaps are known from now on
  gfxLateStats(dev, &a);
  if (pthread_create(&th, NULL, race_writer, NULL)) { FAIL("no thread"); return; }
  uint64_t frame = 0;
  for (uint32_t k = 1; k <= RACES; k++) {
    all_end();
    for (int j = 0; k % 256 == 0 && j < 4; j++) { frame += 1000; look_at_heaps(frame); (void)gfxOwnRowReclaim(dev, frame, 0); all_end(); }   // rows of their own are few
    anything(0);
    view(&V, 0, 1); submit(); all_end();
    tex[t].pending = 1; submit();
    view_from(&V, 0, t, 1, 0); submit();
    view_from(&V, 0, t, 2, 0);
    if (!late_at(0)) FAIL("round %u: %u waits, and nothing goes in later", k, waits);
    ended = now;
    for (int w = 0; w < WORKS; w++) work[w].runs = 0;
    race_delay = k * 7u % 400u;                        // both waits differ from round to round, so that now one is first and now the other
    atomic_store_explicit(&race_go, k, memory_order_release);
    for (volatile uint32_t i = 0; i < k * 13u % 1500u; i++) {}
    gfxLock(gd()); gfxLateViewsLocked(gd()); gfxUnlock(gd());
    while (atomic_load_explicit(&race_done, memory_order_acquire) != k) {}
    if (copies) {
      const Row *r = row_at(words(&W, 40));
      if (!r || texture_of(r->own) != t || level_of(r) != 2) FAIL("round %u: the copy shows texture %d from level %u on, not %d from 2 on", k, r ? texture_of(r->own) : 0, level_of(r), t);
      W.has[40] = (uint8_t)t; W.from[40] = 2;
      continue;
    }
    uint32_t is[8], want[8];
    const D3D12_CONSTANT_BUFFER_VIEW_DESC b = race_buffer(k);
    memcpy(is, words(&V, 0), 32);
    C(dev, CreateConstantBufferView, &b, cpu(&V, 900)); memcpy(want, words(&V, 900), 32);
    if (memcmp(is, want, 32)) FAIL("round %u: the slot has %08x %08x %08x %08x %08x and not the buffer that the game wrote last", k, is[0], is[1], is[3], is[4], is[7]);
    gfxLock(gd()); gfxLateViewsLocked(gd()); gfxUnlock(gd());
    if (memcmp(words(&V, 0), want, 32)) FAIL("round %u: the buffer was written over by a view from before", k);
    V.has[0] = V.from[0] = V.has[900] = V.from[900] = 0; anything(900);
  }
  pthread_join(th, NULL);
  gfxLateStats(dev, &z);
  const uint64_t views = z.placed - a.placed, calls = copies ? z.copied - a.copied : z.gone - a.gone;
  CHECK(views > RACES / 40 && calls > RACES / 40, "%llu views went in first and %llu calls came first: too few of one kind to say anything", (unsigned long long)views, (unsigned long long)calls);
  anything(0);
}
static void c_late_race(void) { race(0); }
static void c_late_read_before(void) { race(1); }
static void c_random(void) {
  static uint32_t seed;
  uint32_t x = 2463534242u + 7919u * ++seed, made = 0, had = 0;
#define RND(n) (x ^= x << 13, x ^= x >> 17, x ^= x << 5, (x >> 8) % (n))
  scene();
  for (uint32_t i = 600; i < USED; i++) view(&V, i, 0);
  for (uint32_t i = 400; i < SLOTS; i++) view(&W, i, 0);   // a slot the game never wrote is no empty view: no work may read it, and nothing is kept for it
  for (int t = 1; t <= TEXTURES; t++) shared_views(t);
  GfxLateStats a, z;
  gfxLateStats(dev, &a);
  for (int k = 0; k < 1500 && !fails; k++) {
    g_xn_late_view = RND(10) != 0;
    Heap *to = RND(3) ? &V : &W, *from = RND(3) ? &V : &W;
    const uint32_t n = RND(4) ? 1 + RND(4) : 1 + RND(200), a = RND(600 - n), b = RND(600 - n);
    switch (RND(12)) {
    case 9: case 10: case 11: {                      // a few slots that change their levels all the time, and copies out of them and over them
      const uint32_t i = RND(8);
      const int t = V.has[i] > OLD ? V.has[i] : new_at(RND(3));
      if (!tex[t].pending && RND(2)) { submit(); tex[t].pending = 1; }
      view_from(&V, i, t, RND(MIPS), 0);
      if (RND(2)) { submit(); look(); }
      const uint32_t o = 20 + RND(8), many = 1 + RND(2);
      if (!RND(4)) copy(to, o, &V, i, many);
      if (!RND(8)) copy(&V, i, from, o, 1);
      break;
    }
    case 0: submit(); look(); break;
    case 1: if (!RND(3)) { uploads_end(); look(); } break;
    case 2: { const int t = new_at(RND(NEW)); if (!tex[t].pending) { submit(); tex[t].pending = 1; } break; }
    case 3: view(to, a, RND(8) ? 1 + (int)RND(TEXTURES) : 0); look(); break;
    case 4: copy(to, a, &S, 1 + RND(TEXTURES), 1); break;
    case 5: case 6: copy(to, a, from, b, n); break;
    case 7: { Range s[200]; for (uint32_t i = 0; i < n; i++) s[i] = (Range){from, RND(600), 1}; copy_ranges(&(Range){to == from ? (to == &V ? &W : &V) : to, a, n}, 1, s, n); break; }
    default: if (n > 1) copy_ranges((Range[]){{to, a / 2, n / 2}, {to, 300 + a / 2, n - n / 2}}, 2, (Range[]){{from, b / 2, 1}, {from, 300 + b / 2, n - 1}}, 2); break;
    }
    const uint32_t h = own_rows(0, SLOTS);
    if (h > had) made += h - had;
    had = h;
  }
  CHECK(made > 50, "only %u rows of their own came up", made);
  gfxLateStats(dev, &z);
  CHECK(z.taken - a.taken > 10 && z.placed > a.placed && z.over > a.over && z.copied > a.copied, "later: %llu taken, %llu placed, %llu written over, %llu copied: too few to say anything",
        (unsigned long long)(z.taken - a.taken), (unsigned long long)(z.placed - a.placed), (unsigned long long)(z.over - a.over), (unsigned long long)(z.copied - a.copied));
  uploads_end(); submit(); look();
  CHECK(!gd()->late_n, "%u views have not gone in when all uploads are over", gd()->late_n);
#undef RND
}
static void c_off(void) {                            // not switched on: nothing of this happens
  scene();
  copy(&V, 0, &W, 0, 40);
  CHECK(!own_rows(0, 40) && waits, "%u own rows, %u waits", own_rows(0, 40), waits);
}

static const struct { const char *name; void (*run)(void); int on, times; } cases[] = {
  {"one", c_one, 1, 1}, {"one-range", c_one_range, 1, 1}, {"made-there", c_made_there, 1, 1}, {"run", c_run, 1, 1}, {"gather", c_gather, 1, 1}, {"ranges-cross", c_ranges_cross, 1, 1},
  {"slot-to-slot", c_slot_to_slot, 1, 1}, {"cpu-heap", c_cpu_heap, 1, 1}, {"overlap", c_overlap, 1, 1}, {"over-itself", c_over_itself, 1, 1}, {"third", c_third, 1, 1},
  {"refused", c_refused, 1, 1}, {"empty", c_empty, 1, 1}, {"written-twice", c_written_twice, 1, 1}, {"by-memory", c_by_memory, 1, 1},
  {"same-texture", c_same_texture, 1, 1}, {"same-coarser", c_same_coarser, 1, 1}, {"same-whole", c_same_whole, 1, 1}, {"same-channels", c_same_channels, 1, 1}, {"same-not", c_same_not, 1, 1}, {"same-rule", c_same_rule, 1, 1}, {"black-row", c_black_row, 1, 1}, {"black-row-before", c_black_row_before, 1, 1}, {"black-row-refused", c_black_row_refused, 1, 1}, {"black-two", c_black_two, 1, 1}, {"black-two-before", c_black_two_before, 1, 1}, {"black-empty-second", c_black_empty_second, 1, 1}, {"black-empty-first", c_black_empty_first, 1, 1}, {"black-empty-before", c_black_empty_before, 1, 1}, {"busy-row", c_busy_row, 1, 1}, {"busy-race", c_busy_race, 1, 1}, {"busy-race-most", c_busy_race_most, 1, 1}, {"busy-race-lost", c_busy_race_lost, 1, 1}, {"busy-race-late", c_busy_race_late, 1, 1}, {"busy-row-before", c_busy_row_before, 1, 1}, {"busy-row-ended", c_busy_row_ended, 1, 1}, {"busy-rule", c_busy_rule, 1, 1}, {"taken-back", c_taken_back, 1, 1}, {"shared-gone", c_shared_gone, 1, 1}, {"released", c_released, 1, 1}, {"off", c_off, 0, 1},
  {"late", c_late, 1, 1}, {"late-reasons", c_late_reasons, 1, 1}, {"late-whole", c_late_whole, 1, 1}, {"late-again", c_late_again, 1, 1}, {"late-copied", c_late_copied, 1, 1},
  {"late-not", c_late_not, 1, 1}, {"late-look", c_late_look, 1, 1}, {"late-off", c_late_off, 1, 1}, {"late-kept", c_late_kept, 1, 1}, {"late-gone", c_late_gone, 1, 1}, {"late-full", c_late_full, 1, 1},
  {"late-upload-over", c_late_upload_over, 1, 1}, {"late-stale", c_late_stale, 1, 1}, {"late-stale-on", c_late_stale_on, 1, 1}, {"late-queue", c_late_queue, 1, 1}, {"late-refused", c_late_refused, 1, 1}, {"late-race", c_late_race, 1, 1}, {"late-read-before", c_late_read_before, 1, 1}, {"late-plain", c_late_plain, 0, 1},
  {"random", c_random, 1, 12}};
int main(int argc, char **argv) {
  int bad_cases = 0, ran = 0;
  for (uint32_t k = 0; k < sizeof cases / sizeof *cases; k++) for (int owner = 0; owner < 2; owner++) {
    if (argc > 1 && strcmp(argv[1], cases[k].name)) continue;
    in = cases[k].name;
    fflush(stdout);
    const pid_t child = fork();                      // a case that goes wrong leaves its device behind, and the next needs a new one
    if (!child) {
      alarm(60);                                     // one that hangs must not go on for ever when the test itself is stopped
      for (int i = 0; i < cases[k].times && !fails; i++) { begin(cases[k].on, owner); cases[k].run(); if (!fails) end(); }
      fflush(stdout);
      _exit(fails ? 1 : 0);
    }
    int st = 1;
    if (child < 0 || waitpid(child, &st, 0) != child) { fprintf(stderr, "no process for a case\n"); return 2; }
    if (WIFSIGNALED(st)) printf("FAIL %s: ended by signal %d\n", in, WTERMSIG(st));
    printf("%s, %s memory: %s\n", in, owner ? "new" : "old", st ? "WRONG" : "right");
    ran++; bad_cases += st != 0;
  }
  printf("own_row: %d of %d cases wrong\n", bad_cases, ran);
  return !ran || bad_cases;
}
