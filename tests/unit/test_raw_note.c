// The note "ranges written by address exist" (src/tex/tex_raw_note.h): while ranges are in, it must be set once everybody is through, or
// nobody tidies them until the next such write. The other thread's step is put into the middle of ours by hand. CPU only.
#include "tex_raw_note.h"
#include <stdio.h>

static int fails;
#define CHECK(c, what) do { if (!(c)) { fails++; fprintf(stderr, "FAIL line %d: %s\n", __LINE__, what); } } while (0)

static _Atomic uint32_t g_note;
static uint32_t g_ranges, g_tidied;   // what the coherence holds; how often a tidy looked at it

typedef void (*Enter)(_Atomic uint32_t *note, void (*enter)(void *), void *ctx);
// As it was: the note only in front.
static void old_enter(_Atomic uint32_t *note, void (*enter)(void *), void *ctx) {
  atomic_store_explicit(note, 1, memory_order_release);
  enter(ctx);
}

static uint32_t look(void *ctx) { (void)ctx; g_tidied++; return g_ranges; }
static uint32_t look_done(void *ctx) { (void)ctx; g_tidied++; return g_ranges = 0; }   // all uploads have run
static void add(void *ctx) { (void)ctx; g_ranges++; }
static void tidy_then_add(void *ctx) { texRawNoteTidy(&g_note, look, ctx); g_ranges++; }
static void add_then_tidy(void *ctx) { g_ranges++; texRawNoteTidy(&g_note, look, ctx); }
static Enter g_enter;
static uint32_t enter_then_look(void *ctx) { g_enter(&g_note, add, ctx); return look(ctx); }
static uint32_t look_then_enter(void *ctx) { const uint32_t n = look(ctx); g_enter(&g_note, add, ctx); return n; }

static void clear(void) { atomic_store(&g_note, 0); g_ranges = g_tidied = 0; }

// Is the note there after a tidy that came between the first note and the first range?
static int kept_in_the_gap(Enter enter) {
  clear();
  enter(&g_note, tidy_then_add, NULL);
  CHECK(g_tidied == 1 && g_ranges == 1, "the tidy looked before the range was in");
  return atomic_load(&g_note) == 1;
}

int main(void) {
  CHECK(!kept_in_the_gap(old_enter), "the old order loses the note: this is the fault");
  CHECK(kept_in_the_gap(texRawNoteEnter), "a tidy before the first range");

  g_enter = texRawNoteEnter;
  clear();
  texRawNoteEnter(&g_note, add_then_tidy, NULL);
  CHECK(atomic_load(&g_note) == 1, "a tidy after the range");
  clear();
  atomic_store(&g_note, 1);
  texRawNoteTidy(&g_note, enter_then_look, NULL);
  CHECK(g_ranges == 1 && atomic_load(&g_note) == 1, "ranges come after the note is taken, before the look");
  clear();
  atomic_store(&g_note, 1);
  texRawNoteTidy(&g_note, look_then_enter, NULL);
  CHECK(g_ranges == 1 && atomic_load(&g_note) == 1, "ranges come after the look");

  // And the note goes when nothing is left; without it a tidy looks at nothing.
  g_tidied = 0;
  texRawNoteTidy(&g_note, look_done, NULL);
  CHECK(g_tidied == 1 && atomic_load(&g_note) == 0, "nothing left");
  texRawNoteTidy(&g_note, look, NULL);
  CHECK(g_tidied == 1, "no note, no look");

  printf("test_raw_note: %s\n", fails ? "FAILED" : "ok");
  return fails != 0;
}
