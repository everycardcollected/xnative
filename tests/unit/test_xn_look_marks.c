// LOOK_NO_MARKS (xn_look_marks.h). Which passes count as the hidden picture of marks, which of their draws are left out for each value of the switch, the list
// of the cars' vertex shaders, the counts, and the lines for the log. The passes and draws are walked as render_draws (exec_metal.m) walks them, with the same
// two calls: xnLookMarksPassMode once a pass, xnLookMarksDraw for each of its draws. CPU only: no encoder, no GPU.
#include "xn_look_marks.h"
#include "xn_looks.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

// a made-up frame
enum { T_MARKS = 10, T_MARKS2, T_COLOR, T_NORMALS, T_DEPTH = 20, T_DEPTH2 };   // texture handles
static uint32_t format(ExecHandle h) { return h == T_MARKS || h == T_MARKS2 ? 123u : h == T_COLOR ? 70u : h == T_NORMALS ? 90u : h >= T_DEPTH ? 252u : 0u; }
#define CAR_A 0x2e71c21ba72a74f9ull
#define CAR_B 0x128004ff3449dce9ull
#define BODY_C 0x00000000c0ffee01ull
#define BODY_D 0xfeedfacefeedfaceull
enum { P_MARKS, P_GBUFFER, P_NO_DEPTH, P_OTHER_FORMAT, P_MARKS_SLOT3, P_TWO_MARKS, P_EMPTY, NPASS };
enum { NDRAW = 21 };
static ExecPass g_pass[NPASS];
static uint64_t g_hash[NDRAW];   // the vertex shader of each draw's pipeline; 0: none given
static int g_out[NDRAW];
static void frame_make(void) {
  memset(g_pass, 0, sizeof g_pass);
  // the hidden picture: one target of four integers and depth. Six draws: two cars, two bodies, a car again, and one without a hash
  g_pass[P_MARKS].color[0].texture = T_MARKS; g_pass[P_MARKS].depth.texture = T_DEPTH; g_pass[P_MARKS].first_draw = 0; g_pass[P_MARKS].draws = 6;
  g_hash[0] = CAR_A; g_hash[1] = CAR_B; g_hash[2] = BODY_C; g_hash[3] = BODY_D; g_hash[4] = CAR_A; g_hash[5] = 0;
  // the main scene: four targets, one of them of four integers, and depth. The same pipelines draw here
  g_pass[P_GBUFFER].color[0].texture = T_COLOR; g_pass[P_GBUFFER].color[1].texture = T_NORMALS; g_pass[P_GBUFFER].color[2].texture = T_MARKS2; g_pass[P_GBUFFER].color[3].texture = T_COLOR;
  g_pass[P_GBUFFER].depth.texture = T_DEPTH; g_pass[P_GBUFFER].first_draw = 6; g_pass[P_GBUFFER].draws = 4;
  g_hash[6] = CAR_A; g_hash[7] = BODY_C; g_hash[8] = CAR_B; g_hash[9] = 0;
  // a full-screen step that reads the hidden picture into another one of the same format: no depth buffer
  g_pass[P_NO_DEPTH].color[0].texture = T_MARKS2; g_pass[P_NO_DEPTH].first_draw = 10; g_pass[P_NO_DEPTH].draws = 2;
  g_hash[10] = CAR_A; g_hash[11] = BODY_C;
  // one target and depth, but another format
  g_pass[P_OTHER_FORMAT].color[0].texture = T_COLOR; g_pass[P_OTHER_FORMAT].depth.texture = T_DEPTH; g_pass[P_OTHER_FORMAT].first_draw = 12; g_pass[P_OTHER_FORMAT].draws = 3;
  g_hash[12] = CAR_A; g_hash[13] = CAR_B; g_hash[14] = BODY_C;
  // the hidden picture again, its one target in another slot
  g_pass[P_MARKS_SLOT3].color[3].texture = T_MARKS2; g_pass[P_MARKS_SLOT3].depth.texture = T_DEPTH2; g_pass[P_MARKS_SLOT3].first_draw = 15; g_pass[P_MARKS_SLOT3].draws = 2;
  g_hash[15] = BODY_C; g_hash[16] = CAR_B;
  // two targets of four integers and depth: not exactly one
  g_pass[P_TWO_MARKS].color[0].texture = T_MARKS; g_pass[P_TWO_MARKS].color[1].texture = T_MARKS2; g_pass[P_TWO_MARKS].depth.texture = T_DEPTH; g_pass[P_TWO_MARKS].first_draw = 17; g_pass[P_TWO_MARKS].draws = 2;
  g_hash[17] = CAR_A; g_hash[18] = BODY_C;
  // the hidden picture cleared and nothing drawn; and two draws that belong to no pass of this frame
  g_pass[P_EMPTY].color[0].texture = T_MARKS; g_pass[P_EMPTY].depth.texture = T_DEPTH; g_pass[P_EMPTY].first_draw = 19; g_pass[P_EMPTY].draws = 0;
  g_hash[19] = CAR_A; g_hash[20] = BODY_C;
}
// One frame as the encoder walks it. Returns how many draws were left out; g_out says which.
static uint32_t frame_draw(uint64_t f3d, FILE *log, uint32_t *said, const uint8_t *pass_on) {
  uint32_t n = 0;
  memset(g_out, 0, sizeof g_out);
  for (int i = 0; i < NPASS; i++) {
    if (pass_on && !pass_on[i]) continue;
    // each pass has an encoder of its own here: the top of render_draws
    const uint32_t mode = xnLookMarksMode();
    if ((mode | g_xn_look_marks.was) != 0u) { const uint32_t s = xnLookMarksTick(mode, f3d, log); if (said) *said |= s; }
    const ExecPass *p = &g_pass[i];
    const uint32_t look = mode != 0u ? xnLookMarksPassMode(mode, p, format) : 0u;
    for (uint32_t k = p->first_draw; k < p->first_draw + p->draws; k++)
      if (look != 0u && xnLookMarksDraw(look, g_hash[k])) { g_out[k] = 1; n++; }
  }
  return n;
}
static int outs_are(const char *want) {   // one character a draw: x left out, . drawn
  for (int k = 0; k < NDRAW; k++)
    if ((want[k] == 'x') != g_out[k]) { printf("  draw %d of %d: %s, expected the other\n", k, NDRAW, g_out[k] ? "left out" : "drawn"); return 0; }
  return 1;
}
static void set_mode(uint32_t v) { __atomic_store_n(&g_xn_look_marks.mode, v, __ATOMIC_RELAXED); }
static XnLookMarksList *list_of(uint64_t a, uint64_t b) {
  XnLookMarksList *l = calloc(1, sizeof *l);
  CHECK(l != NULL);
  if (l) { l->hash[0] = a; l->hash[1] = b; l->n = 2; }
  return l;
}
static uint64_t seen_of(uint64_t hash, int out) {
  for (uint32_t i = 0; i < atomic_load(&g_xn_look_marks.nseen); i++)
    if (g_xn_look_marks.seen[i].hash == hash) return atomic_load(out ? &g_xn_look_marks.seen[i].out : &g_xn_look_marks.seen[i].drawn);
  return 0;
}
static uint64_t total(int what) { return atomic_load(what == 0 ? &g_xn_look_marks.out : what == 1 ? &g_xn_look_marks.drawn : &g_xn_look_marks.passes); }
static void fresh(void) { memset(&g_xn_look_marks, 0, sizeof g_xn_look_marks); }

int main(void) {
  char *text = NULL;
  size_t len = 0;
  FILE *log = open_memstream(&text, &len);
  CHECK(log != NULL);
  if (!log) return 1;
  frame_make();
  //                 pass:  marks  gbuf no ot. s3 2m  -
  const char *none       = "...... .... .. ... .. .. ..", *all = "xxxxxx .... .. ... xx .. ..";
  const char *cars       = "xx..x. .... .. ... .x .. ..", *bodies = "..xx.x .... .. ... x. .. ..";
  char w_none[NDRAW + 1], w_all[NDRAW + 1], w_cars[NDRAW + 1], w_bodies[NDRAW + 1];
  const char *const from[4] = {none, all, cars, bodies};
  char *const to[4] = {w_none, w_all, w_cars, w_bodies};
  for (int i = 0; i < 4; i++) { int n = 0; for (const char *c = from[i]; *c; c++) if (*c != ' ') to[i][n++] = *c; to[i][n] = 0; CHECK(n == NDRAW); }

  // 1. Which passes are the hidden picture: exactly one colour target, of four integers, and depth.
  const int is[NPASS] = {1, 0, 0, 0, 1, 0, 1};
  for (int i = 0; i < NPASS; i++) CHECK(xnLookMarksPass(&g_pass[i], format) == is[i]);

  // 2. Off: nothing is left out, nothing is counted, nothing is written, and no state changes.
  fresh();
  uint32_t said = 0;
  for (uint64_t f = 1; f <= 400; f++) { CHECK(frame_draw(f, log, &said, NULL) == 0); }
  fflush(log);
  CHECK(outs_are(w_none) && !said && !len && !total(0) && !total(1) && !total(2) && !atomic_load(&g_xn_look_marks.nseen));
  XnLookMarks zero;
  memset(&zero, 0, sizeof zero);
  CHECK(!memcmp(&g_xn_look_marks, &zero, sizeof zero));

  // 3. Value 1: every draw of the two passes with draws that are the hidden picture, and no draw of any other pass. No list is needed.
  set_mode(1);
  said = 0;
  CHECK(frame_draw(401, log, &said, NULL) == 8 && outs_are(w_all));
  CHECK(said == XN_LOOK_MARKS_CHANGED && total(0) == 8 && total(1) == 0 && total(2) == 2);   // the pass without draws is not counted
  CHECK(seen_of(CAR_A, 1) == 2 && seen_of(CAR_B, 1) == 2 && seen_of(BODY_C, 1) == 2 && seen_of(BODY_D, 1) == 1 && seen_of(0, 1) == 1);
  fflush(log);
  CHECK(strstr(text, "[LOOK_NO_MARKS] f3d=401 now 1 (every draw of the hidden picture is left out), was 0; so far 0 draws left out and 0 drawn in 0 passes"));
  // The change is said once, and 120 frames later what was left out since, with the vertex shaders met.
  for (uint64_t f = 402; f < 401 + XN_LOOK_MARKS_PROOF; f++) { said = 0; CHECK(frame_draw(f, log, &said, NULL) == 8 && !said); }
  said = 0;
  CHECK(frame_draw(401 + XN_LOOK_MARKS_PROOF, log, &said, NULL) == 8 && said == XN_LOOK_MARKS_PROVED);
  fflush(log);
  CHECK(strstr(text, "the 120 frames since the change: value 1 (every draw of the hidden picture is left out), 960 draws left out and 0 drawn in 240 passes of the hidden picture, list of 0 vertex shaders"));
  CHECK(strstr(text, "[LOOK_NO_MARKS] vertex shader 2e71c21ba72a74f9: left out 240 draws, drawn 0\n"));
  for (uint64_t f = 522; f < 1200; f++) { said = 0; frame_draw(f, log, &said, NULL); CHECK(!said); }   // value 1 never says "matches nothing"

  // 4. Back to 0: said once, then silence and nothing left out, and the counts stand still.
  set_mode(0);
  const uint64_t out_was = total(0), passes_was = total(2);
  said = 0;
  CHECK(frame_draw(1200, log, &said, NULL) == 0 && outs_are(w_none) && said == XN_LOOK_MARKS_CHANGED);
  for (uint64_t f = 1201; f < 1600; f++) { said = 0; CHECK(frame_draw(f, log, &said, NULL) == 0 && !said); }
  CHECK(total(0) == out_was && total(2) == passes_was);

  // 5. Values 2 and 3 without a list: cars and bodies cannot be told apart, nothing is left out, and after 300 frames the log says so, once.
  for (uint32_t v = 2; v <= 3; v++) {
    fresh();
    set_mode(v);
    uint32_t all_said = 0, nothing = 0;
    for (uint64_t f = 1; f <= 1000; f++) {
      said = 0;
      CHECK(frame_draw(f, log, &said, NULL) == 0);
      all_said |= said;
      if (said & XN_LOOK_MARKS_NOTHING) { nothing++; CHECK(f == XN_LOOK_MARKS_QUIET + 1); }   // the 300th frame without a match is complete when the next one begins
    }
    CHECK(outs_are(w_none) && nothing == 1 && (all_said & XN_LOOK_MARKS_CHANGED) && total(0) == 0 && total(1) == 8000);
    fflush(log);
    CHECK(strstr(text, v == 2 ? "now 2 (the cars' draws are left out), was 0" : "now 3 (the bodies' draws are left out), was 0"));
    CHECK(strstr(text, "without a list cars and bodies cannot be told apart, nothing is left out"));
  }
  CHECK(strstr(text, "LOOK_NO_MARKS: list matches nothing. Value 3, 300 frames in a row drew the hidden picture and no draw had a vertex shader of the list (0 in it, so cars and bodies cannot be told apart): nothing was left out"));

  // 6. Value 2 with the cars' list: only the cars' draws in the hidden picture. Value 3: only the others there, the draw without a hash among them.
  fresh();
  XnLookMarksList *l = list_of(0x2e71c21ba72a74f9ull, 0x128004ff3449dce9ull);
  CHECK(l->n == 2 && l->hash[0] == CAR_A && l->hash[1] == CAR_B);
  atomic_store(&g_xn_look_marks.list, l);
  set_mode(2);
  CHECK(frame_draw(1, log, NULL, NULL) == 4 && outs_are(w_cars));
  CHECK(total(0) == 4 && total(1) == 4 && total(2) == 2 && atomic_load(&l->hits[0]) == 2 && atomic_load(&l->hits[1]) == 2);
  CHECK(seen_of(CAR_A, 1) == 2 && seen_of(CAR_A, 0) == 0 && seen_of(BODY_C, 0) == 2 && seen_of(BODY_C, 1) == 0 && seen_of(0, 0) == 1);
  set_mode(3);
  CHECK(frame_draw(2, log, NULL, NULL) == 4 && outs_are(w_bodies));
  CHECK(total(0) == 8 && total(1) == 8 && atomic_load(&l->hits[0]) == 4 && seen_of(CAR_A, 0) == 2 && seen_of(BODY_D, 1) == 1 && seen_of(0, 1) == 1);
  // A list that matches never says "matches nothing", however long.
  uint32_t ever = 0;
  for (uint64_t f = 3; f < 1500; f++) { said = 0; frame_draw(f, log, &said, NULL); ever |= said; }
  CHECK(!(ever & XN_LOOK_MARKS_NOTHING));

  // 7. A stale list, as after the cars' shaders got other hashes: 2 leaves nothing out, 3 everything of the pass. Both say so after 300 frames in which
  //    the pass was drawn. Frames without the pass neither count nor start the count again, and a match does start it again.
  for (uint32_t v = 2; v <= 3; v++) {
    fresh();
    XnLookMarksList *old = list_of(0x1111111111111111ull, 0x2222222222222222ull);
    atomic_store(&g_xn_look_marks.list, old);
    set_mode(v);
    uint8_t with[NPASS], without[NPASS];
    memset(with, 1, sizeof with);
    memset(without, 1, sizeof without);
    without[P_MARKS] = without[P_MARKS_SLOT3] = 0;
    uint64_t f = 1, told_at = 0;
    for (int k = 0; k < 200; k++, f++) { said = 0; CHECK(frame_draw(f, log, &said, with) == (v == 2 ? 0u : 8u)); CHECK(!(said & XN_LOOK_MARKS_NOTHING)); }
    for (int k = 0; k < 500; k++, f++) { said = 0; frame_draw(f, log, &said, without); CHECK(!(said & XN_LOOK_MARKS_NOTHING)); }   // the pass is not drawn: no count
    for (int k = 0; k < 400; k++, f++) { said = 0; frame_draw(f, log, &said, with); if (said & XN_LOOK_MARKS_NOTHING) { CHECK(!told_at); told_at = f; } }
    CHECK(told_at == 1 + 200 + 500 + 100);   // 200 before the break and 100 after it make 300; the frame after says it
    CHECK(outs_are(v == 2 ? w_none : w_all) && !atomic_load(&old->hits[0]) && !atomic_load(&old->hits[1]));
    fflush(log);
    CHECK(strstr(text, v == 2 ? "Value 2, 300 frames in a row drew the hidden picture and no draw had a vertex shader of the list (2 in it): nothing was left out"
                              : "Value 3, 300 frames in a row drew the hidden picture and no draw had a vertex shader of the list (2 in it): EVERYTHING of that pass was left out, as with 1"));
    CHECK(strstr(text, "[LOOK_NO_MARKS] list 1111111111111111: matched 0 draws\n"));
    // The right list comes (the file was edited): said, the count starts again, and nothing more is said about matching.
    XnLookMarksList *right = list_of(0x2e71c21ba72a74f9ull, 0x128004ff3449dce9ull);
    atomic_store(&g_xn_look_marks.list, right);
    said = 0;
    CHECK(frame_draw(f++, log, &said, with) == 4 && (said & XN_LOOK_MARKS_CHANGED) && outs_are(v == 2 ? w_cars : w_bodies));
    ever = 0;
    for (int k = 0; k < 700; k++, f++) { said = 0; frame_draw(f, log, &said, with); ever |= said; }
    CHECK(!(ever & XN_LOOK_MARKS_NOTHING));
    // And stale again after that: said a second time.
    atomic_store(&g_xn_look_marks.list, old);
    uint32_t again = 0;
    for (int k = 0; k < 700; k++, f++) { said = 0; frame_draw(f, log, &said, with); again += (said & XN_LOOK_MARKS_NOTHING) != 0; }
    CHECK(again == 1);
  }

  // 8. More vertex shaders than the table for the log holds: still left out, and counted as a rest.
  fresh();
  set_mode(1);
  for (uint64_t h = 1; h <= XN_LOOK_MARKS_SEEN + 10; h++) CHECK(xnLookMarksDraw(1, h) == 1);
  CHECK(atomic_load(&g_xn_look_marks.nseen) == XN_LOOK_MARKS_SEEN && atomic_load(&g_xn_look_marks.unlisted) == 10 && total(0) == XN_LOOK_MARKS_SEEN + 10);

  // 9. The exit line: nothing when the switch was never on, else the totals of the run and a line for each vertex shader and each row of the list.
  fresh();
  fflush(log);
  const size_t before = len;
  xnLookMarksReport(log, "quit");
  fflush(log);
  CHECK(len == before);
  atomic_store(&g_xn_look_marks.list, list_of(0x2e71c21ba72a74f9ull, 0x128004ff3449dce9ull));
  set_mode(2);
  for (uint64_t f = 1; f <= 10; f++) frame_draw(f, log, NULL, NULL);
  set_mode(0);
  frame_draw(11, log, NULL, NULL);
  fflush(log);
  const size_t at = len;
  xnLookMarksReport(log, "quit");
  fflush(log);
  CHECK(strstr(text + at, "[LOOK_NO_MARKS] exit (quit), the whole run: value 0 (off), 40 draws left out and 40 drawn in 20 passes of the hidden picture, list of 2 vertex shaders\n"));
  CHECK(strstr(text + at, "[LOOK_NO_MARKS] vertex shader 2e71c21ba72a74f9 (a car by the list): left out 20 draws, drawn 0\n"));
  CHECK(strstr(text + at, "[LOOK_NO_MARKS] vertex shader 00000000c0ffee01: left out 0 draws, drawn 20\n"));
  CHECK(strstr(text + at, "[LOOK_NO_MARKS] list 128004ff3449dce9: matched 20 draws\n"));

  // 10. Under XNATIVE_FASTER_LOOKS: the cars only, and only once the build has a list of them. The built-in list and the table's row agree.
  const XnLook *row = xnLookFind(kXnLooks, "XNATIVE_LOOK_NO_MARKS");
  XnLookMarksList *built = xnLookMarksBuiltIn();
  CHECK(row && row->usual == 0u && row->most == 3u && row->flag == XN_LOOK_MARKS_FLAG);
  CHECK(XN_LOOK_MARKS_FLAG == (built ? 2u : 0u) && (!built || (built->n && built->n == XN_LOOK_MARKS_CARS_N)));
  printf("built-in list of the cars: %u vertex shaders, so XNATIVE_FASTER_LOOKS=1 starts LOOK_NO_MARKS at %u\n", built ? built->n : 0u, XN_LOOK_MARKS_FLAG);

  fclose(log);
  if (fails) printf("---- the lines written:\n%s", text);
  printf("%s xn_look_marks: 7 kinds of passes, values 0 to 3, with a list, without, and with a stale one; %zu bytes of log lines read\n", fails ? "FAIL" : "PASS", len);
  free(text);
  return fails != 0;
}
