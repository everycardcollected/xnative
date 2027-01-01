// test_xn_gfx_menu.c: include/xn_gfx_menu.h. CPU only.
#include "xn_gfx_menu.h"
static int bad;
#define CHECK(c) do { if (!(c)) { printf("FAILED line %d: %s\n", __LINE__, #c); bad++; } } while (0)
enum { MENU = 1, VIEW = 2, A = 4, B = 8, X = 16, UP = 32, DOWN = 64, LEFT = 128, RIGHT = 256 };
static const XnGmPad kPad = {MENU, VIEW, A, B, X, UP, DOWN, LEFT, RIGHT};
static int find(const char *k) { for (int i = 0; i < XN_GM_N; i++) if (!strcmp(kXnGm[i].key, k)) return i; return -1; }

static int all(XnGm *g, int level) { int n = 0; const bool d = xnGmLevel(g, level); while (xnGmFollow(g)) n++; return d ? n : -1; }   // the level, and every setting after it
static uint32_t seen;   // what the game may see
static bool look(XnGm *g, uint32_t b, uint64_t now) {
  seen = b;
  const bool all = xnGmLook(g, &kPad, &seen, now);
  if (all) seen = 0;
  return all;
}

int main(void) {
  // the table
  for (int i = 0; i < XN_GM_N; i++) {
    const XnGmOption *o = &kXnGm[i];
    CHECK(o->n >= 2 && o->n <= 5 && o->x >= 0 && o->x < o->n && o->s >= 0 && o->s < o->n);
    CHECK((o->kind == XN_GM_SWITCH || o->kind == XN_GM_FREE) == (o->sw != NULL) && xnGmField(o) == (o->at != 0) && o->at + 4 <= XN_GM_BLOCK && !(o->at & 3));
    CHECK(o->heavy < o->n && (o->heavy < 0 || o->when == XN_GM_LIVE) && o->aut >= 0 && o->aut < o->n && o->aut >= o->heavy);   // nothing goes down by itself that stops the picture
    CHECK(o->at != 0x58c && o->at != 0x4c4);   // these must never change in a running game
    CHECK(o->when == XN_GM_LIVE || (xnGmField(o) && o->heavy < 0));   // nothing with a pause is ever lowered by itself
    CHECK(!i || o->group >= kXnGm[i - 1].group);
    for (int k = 0; k < i; k++) CHECK(strcmp(o->key, kXnGm[k].key) && (!o->at || o->at != kXnGm[k].at));
  }
  XnGm g;
  uint8_t blk[XN_GM_BLOCK + 8], was[XN_GM_BLOCK + 8];
  memset(blk, 0xab, sizeof blk);
  memcpy(was, blk, sizeof blk);

  // nobody chose: nothing is written
  xnGmInit(&g);
  CHECK(xnGmApply(&g, blk, XN_GM_START) == 0 && !memcmp(blk, was, sizeof blk));
  CHECK(xnGmProfile(&g) == XN_GM_P_X && xnGmFactor(&g, XN_GM_CROWD) == 1.0f);

  // a whole profile: exactly the listed words change, and a running game keeps those that need a start
  xnGmTake(&g, XN_GM_P_S);
  CHECK(xnGmProfile(&g) == XN_GM_P_S);
  (void)xnGmApply(&g, blk, XN_GM_LIVE);
  const int sun = find("sun_shadows"), ray = find("ray_scene"), grass = find("grass_distance");
  CHECK(!memcmp(blk + kXnGm[sun].at, was + kXnGm[sun].at, 4));
  CHECK(!memcmp(blk + kXnGm[ray].at, was + kXnGm[ray].at, 4) && xnGmRead(&kXnGm[grass], blk) == .8f);   // the ray scene waits for the pause, too
  (void)xnGmApply(&g, blk, XN_GM_START);
  CHECK(xnGmRead(&kXnGm[sun], blk) == kXnGm[sun].c[kXnGm[sun].s].v && xnGmRead(&kXnGm[ray], blk) == 0);
  CHECK(xnGmApply(&g, blk, XN_GM_START) == 0);
  for (uint32_t a = 0; a < sizeof blk; a++) {
    bool listed = false;
    for (int i = 0; i < XN_GM_N; i++) listed |= xnGmField(&kXnGm[i]) && a >= kXnGm[i].at && a < kXnGm[i].at + 4;
    for (int i = 0; i < XN_GM_DEEP; i++) listed |= a >= kXnGmDeep[i].at && a < kXnGmDeep[i].at + 4;
    if (!listed) CHECK(blk[a] == was[a]);
  }
  xnGmObserve(&g, blk);
  CHECK(xnGmWaiting(&g, XN_GM_PAUSE) == 0);
  CHECK(xnGmChoose(&g, sun, 2) && xnGmWaits(&g, sun) && xnGmWaiting(&g, XN_GM_PAUSE) == 1 && xnGmWaiting(&g, XN_GM_START) == 0);
  CHECK(xnGmProfile(&g) == XN_GM_P_OWN);
  CHECK(!xnGmChoose(&g, sun, 3) && !xnGmChoose(&g, sun, -1) && !xnGmChoose(&g, XN_GM_N, 0));

  // nothing chosen, but the start switches differ from the full picture (object distance 70%)
  XnGm q;
  xnGmInit(&q); CHECK(!strcmp(xnGmNamed(&q), "Always full quality"));
  xnGmSeen(&q, find("object_distance"), 70); CHECK(!strcmp(xnGmNamed(&q), "As before") && !q.edits);
  q.sel = 0; xnGmStep(&q, 1); CHECK(!strcmp(xnGmNamed(&q), "Automatic"));
  xnGmInit(&q); (void)xnGmChoose(&q, find("object_distance"), 0); CHECK(!strcmp(xnGmNamed(&q), "Custom, from Always full quality"));

  char line[4096]; uint8_t block[XN_GM_BLOCK];
  // frame generation and the upscaler: for trying out, in no profile, kept in the file, and nobody's choice stays nobody's choice
  const int fg = find("frame_generation"), up = find("upscaler");
  CHECK(fg >= 0 && up >= 0 && kXnGm[fg].kind == XN_GM_FREE && kXnGm[up].kind == XN_GM_FREE && !xnGmField(&kXnGm[fg]) && kXnGm[fg].when == XN_GM_LIVE && kXnGm[up].when == XN_GM_LIVE);
  xnGmInit(&q); xnGmSeen(&q, fg, 0); xnGmSeen(&q, up, 0); CHECK(q.now[up] == 1 && !strcmp(kXnGm[up].c[1].text, "FSR 4") && kXnGm[up].x == 1);
  for (int p = 0; p < XN_GM_PROFILES; p++) { xnGmTake(&q, p); CHECK(q.want[fg] < 0 && q.want[up] < 0 && xnGmUse(&q, fg) < 0 && xnGmProfile(&q) == p); }
  CHECK(xnGmChoose(&q, fg, 1) && xnGmChoose(&q, up, 0) && kXnGm[fg].c[xnGmUse(&q, fg)].v == 1 && kXnGm[up].c[xnGmUse(&q, up)].v == 1);
  for (int p = 0; p < XN_GM_PROFILES; p++) { xnGmTake(&q, p); CHECK(q.want[fg] == 1 && q.want[up] == 0 && xnGmProfile(&q) == p && !strcmp(xnGmNamed(&q), xnGmProfileName(p))); }
  xnGmTake(&q, XN_GM_P_AUTO30); (void)xnGmLevel(&q, 1); while (xnGmFollow(&q)) {}
  CHECK(xnGmUse(&q, fg) == 1 && xnGmUse(&q, up) == 0);   // Automatic leaves them alone
  CHECK(xnGmSave(&q, line, sizeof line) && strstr(line, "\nframe_generation = Apple\n") && strstr(line, "\nupscaler = Apple\n"));
  xnGmInit(&q); CHECK(!xnGmLoad(&q, line) && q.want[fg] == 1 && q.want[up] == 0);
  xnGmInit(&q); (void)xnGmChoose(&q, fg, 1); xnGmSeen(&q, find("object_distance"), 70); CHECK(!strcmp(xnGmNamed(&q), "As before"));   // alone it says nothing about the picture

  // the counter, sound and Kid Mode: in no profile, Kid Mode off and sound on until somebody says otherwise
  const int own[4] = {find("counter"), find("sound"), find("kid_mode"), find("kid_sound")};
  for (int i = 0; i < 4; i++) CHECK(own[i] >= 0 && kXnGm[own[i]].kind == XN_GM_FREE && kXnGm[own[i]].when == XN_GM_LIVE);
  CHECK(own[3] == own[2] + 1 && kXnGm[own[2]].x == 0 && kXnGm[own[1]].x == 1);   // xnative_gfxmenu.inc takes the row behind it
  xnGmInit(&q); CHECK(xnGmChoose(&q, own[2], 1) && xnGmChoose(&q, own[1], 0));
  for (int p = 0; p < XN_GM_PROFILES; p++) { xnGmTake(&q, p); CHECK(q.want[own[2]] == 1 && q.want[own[1]] == 0 && xnGmProfile(&q) == p); }
  CHECK(xnGmSave(&q, line, sizeof line) && strstr(line, "\nkid_mode = On\n") && strstr(line, "\nsound = Off\n"));
  // the power lines: as in the game until somebody chooses, in no profile, and the choice is in the file
  const int wires = find("power_lines");
  CHECK(wires >= 0 && kXnGm[wires].kind == XN_GM_FREE && kXnGm[wires].when == XN_GM_LIVE && !strcmp(kXnGm[wires].sw, "WIRES") && kXnGm[wires].n == 2 && kXnGm[wires].x == 0 && kXnGm[wires].c[0].v == 0 && kXnGm[wires].c[1].v == 3);
  xnGmInit(&q); CHECK(xnGmUse(&q, wires) < 0 && xnGmChoose(&q, wires, 1));
  for (int p = 0; p < XN_GM_PROFILES; p++) { xnGmTake(&q, p); CHECK(q.want[wires] == 1 && xnGmProfile(&q) == p); }
  CHECK(xnGmSave(&q, line, sizeof line) && strstr(line, "\npower_lines = Thin\n"));
  xnGmInit(&q); CHECK(!xnGmLoad(&q, line) && q.want[wires] == 1);
  // the smooth road: off until somebody chooses it, never by a profile or by Automatic
  const int road = find("smooth_road");
  CHECK(road >= 0 && kXnGm[road].kind == XN_GM_FREE && kXnGm[road].when == XN_GM_LIVE && !strcmp(kXnGm[road].sw, "SMOOTH_ROAD") && kXnGm[road].n == 2 && kXnGm[road].x == 0 && kXnGm[road].heavy < 0 && kXnGm[road].c[0].v == 0 && kXnGm[road].c[1].v == 1);
  xnGmInit(&q); CHECK(xnGmUse(&q, road) < 0);
  for (int p = 0; p < XN_GM_PROFILES; p++) { xnGmTake(&q, p); CHECK(q.want[road] < 0); }
  CHECK(xnGmChoose(&q, road, 1) && xnGmSave(&q, line, sizeof line) && strstr(line, "\nsmooth_road = On\n"));
  xnGmInit(&q); CHECK(!xnGmLoad(&q, line) && q.want[road] == 1);
  // the dark areas: as in the game until somebody chooses, in no profile, and the choice is in the file
  const int dark = find("dark_areas");
  CHECK(dark == up + 1 && kXnGm[dark].kind == XN_GM_FREE && kXnGm[dark].when == XN_GM_LIVE && !strcmp(kXnGm[dark].sw, "DARK_LIFT") && kXnGm[dark].n == 4 && kXnGm[dark].x == 0);
  for (int i = 0; i < 4; i++) CHECK(kXnGm[dark].c[i].v == i);
  xnGmInit(&q); CHECK(xnGmUse(&q, dark) < 0 && xnGmChoose(&q, dark, 2));
  for (int p = 0; p < XN_GM_PROFILES; p++) { xnGmTake(&q, p); CHECK(q.want[dark] == 2 && xnGmProfile(&q) == p); }
  CHECK(xnGmSave(&q, line, sizeof line) && strstr(line, "\ndark_areas = Much lighter\n"));
  xnGmInit(&q); CHECK(!xnGmLoad(&q, line) && q.want[dark] == 2);
  // no profile holds a size of the picture
  for (int i = 0; i < XN_GM_N; i++) CHECK(!xnGmField(&kXnGm[i]) || !(kXnGm[i].at == 0x594 || (kXnGm[i].at >= 0x638 && kXnGm[i].at < 0x644) || (kXnGm[i].at >= 0x654 && kXnGm[i].at < 0x65c)));

  // a game started with its Series S settings: no profile and no file lifts a field above them
  for (int p = 0; p < XN_GM_PROFILES; p++)
    for (int level = 0; level < 2; level++) {
      xnGmInit(&q); q.fast = true;
      xnGmTake(&q, p); (void)xnGmLevel(&q, level); while (xnGmFollow(&q)) {}
      memset(block, 0, sizeof block);
      for (int i = 0; i < XN_GM_N; i++) if (xnGmField(&kXnGm[i])) {   // the game's own Series S section
        const float v = kXnGm[i].c[kXnGm[i].s].v; const int32_t w = (int32_t)v;
        if (kXnGm[i].kind == XN_GM_F32) memcpy(block + kXnGm[i].at, &v, 4); else if (kXnGm[i].kind == XN_GM_BOOL) block[kXnGm[i].at] = v != 0; else memcpy(block + kXnGm[i].at, &w, 4);
      }
      for (int i = 0; i < XN_GM_DEEP; i++) { const float v = kXnGmDeep[i].s; const int32_t w = (int32_t)v; memcpy(block + kXnGmDeep[i].at, kXnGmDeep[i].kind == XN_GM_F32 ? (const void *)&v : (const void *)&w, 4); }
      const int n = xnGmApply(&q, block, XN_GM_START);
      CHECK((n == 0) == (p == XN_GM_P_X || p == XN_GM_P_NEAR || !level));   // only what lowers by itself goes further down
      for (int i = 0; i < XN_GM_N; i++) if (xnGmField(&kXnGm[i])) CHECK(xnGmRead(&kXnGm[i], block) <= kXnGm[i].c[kXnGm[i].s].v);
      xnGmObserve(&q, block); CHECK(!xnGmWaiting(&q, XN_GM_PAUSE) && xnGmProfile(&q) == p && (level || !xnGmLowered(&q, NULL, 0)));
    }
  xnGmInit(&q); q.fast = true; xnGmTake(&q, XN_GM_P_X); q.sel = find("lamp_shadows") + 1;
  xnGmStep(&q, 1); CHECK(q.want[q.sel - 1] == 2 && xnGmBase(&q, q.sel - 1) == 0);   // not above it by hand either
  q.sel = find("object_distance") + 1; xnGmStep(&q, -1); CHECK(q.want[q.sel - 1] == 3);   // our own switches stay free
  // and without that start the same profile is the full picture, as before
  xnGmInit(&q); xnGmTake(&q, XN_GM_P_X); memset(block, 0, sizeof block); CHECK(xnGmApply(&q, block, XN_GM_START) > 0 && xnGmRead(&kXnGm[find("sun_shadows")], block) == 2);

  // Automatic with room is the full picture
  for (int i = 0; i < XN_GM_N; i++) CHECK(kXnGm[i].kind == XN_GM_AUTO || kXnGm[i].aut == kXnGm[i].x);

  // the file, there and back, and lines nobody understands
  char text[4096];
  CHECK(xnGmSave(&g, text, sizeof text) > 0);
  XnGm h;
  xnGmInit(&h);
  CHECK(xnGmLoad(&h, text) == 0 && !memcmp(h.want, g.want, sizeof g.want));
  xnGmInit(&h);
  CHECK(xnGmLoad(&h, "profile = Automatic\r\n\n# x\n  sun_shadows=High  \nsun_shadows = Ultra\nnonsense\npeople = 200%") == 3);
  CHECK(h.want[sun] == 2 && h.want[ray] == kXnGm[ray].aut);
  // sun shadows: the game's level 0 is a map between those of 1 and 2. Handed over as 0, read back as itself, kept in the file by its name; "Faster" may stand at 1 or at 0, the other profiles at 2
  {
    XnGm u; uint8_t b[XN_GM_BLOCK]; char t[4096];
    static const float level[3] = {1, 0, 2};
    static const char *const name[3] = {"\nsun_shadows = Medium\n", "\nsun_shadows = Medium plus\n", "\nsun_shadows = High\n"};
    for (int c = 0; c < 3; c++) {
      xnGmInit(&u); xnGmTake(&u, XN_GM_P_S); (void)xnGmChoose(&u, sun, c);
      memset(b, 0xff, sizeof b); (void)xnGmApply(&u, b, XN_GM_PAUSE);
      CHECK(xnGmRead(&kXnGm[sun], b) == level[c]);
      xnGmObserve(&u, b); CHECK(u.now[sun] == c && !xnGmWaits(&u, sun));
      CHECK(xnGmSave(&u, t, sizeof t) && strstr(t, name[c]));
      xnGmInit(&u); CHECK(!xnGmLoad(&u, t) && u.want[sun] == c);
    }
    for (int p = 0; p < XN_GM_PROFILES; p++) CHECK(kXnGm[sun].c[xnGmOf(&kXnGm[sun], p)].v == (p == XN_GM_P_S ? level[kXnGm[sun].s] : 2));
    xnGmInit(&u); u.fast = true; xnGmTake(&u, XN_GM_P_X); (void)xnGmChoose(&u, sun, 1); CHECK(xnGmBase(&u, sun) == kXnGm[sun].s);   // a game started with its Series S settings stays at the choice of "Faster"
  }
  CHECK(xnGmSave(&g, text, 200) == 0);

  const int surf = find("surface_detail");
  // automatic: only downwards, never above the player's choice, and the file keeps the player's choice
  xnGmInit(&h);
  CHECK(!xnGmAuto(&h) && all(&h, 1) == 0 && xnGmUse(&h, surf) == -1 && all(&h, 0) == 0);   // nobody chose: the game's own
  xnGmTake(&h, XN_GM_P_AUTO);
  CHECK(xnGmAuto(&h) && xnGmUse(&h, surf) == 2 && all(&h, 1) == xnGmTurn(XN_GM_N) && all(&h, 1) == -1 && xnGmUse(&h, surf) == 0 && xnGmUse(&h, sun) == h.want[sun]);
  CHECK(xnGmProfile(&h) == XN_GM_P_AUTO && xnGmShown(&h, surf) == 2);
  (void)xnGmApply(&h, blk, XN_GM_LIVE);
  CHECK(xnGmRead(&kXnGm[surf], blk) == 0 && xnGmRead(&kXnGm[grass], blk) == .6f);
  (void)xnGmChoose(&h, grass, 0);
  CHECK(xnGmUse(&h, grass) == 0);
  CHECK(xnGmChoose(&h, grass, 2) && xnGmUse(&h, grass) == 2 && xnGmUse(&h, surf) == 0 && xnGmProfile(&h) == XN_GM_P_OWN);   // changed by hand: stays, the rest still goes down
  CHECK(xnGmSave(&h, text, sizeof text) > 0 && strstr(text, "surface_detail = High") && strstr(text, "automatic = On"));
  CHECK(all(&h, 0) == xnGmTurn(XN_GM_N) - 1 && xnGmApply(&h, blk, XN_GM_LIVE) > 0 && xnGmRead(&kXnGm[surf], blk) == 2);
  xnGmInit(&h);
  xnGmSeen(&h, surf, 1);
  CHECK(xnGmChoose(&h, xnGmFind(XN_GM_AUTO), 0) && h.want[surf] == 1 && h.want[sun] < 0);   // switched on alone: the values in use are the upper limit
  CHECK(all(&h, 1) >= 0 && xnGmChoose(&h, xnGmFind(XN_GM_AUTO), 1) && !h.level && !h.down && !xnGmAuto(&h));

  xnGmTake(&h, XN_GM_P_AUTO);
  for (int i = 0; i < XN_GM_N; i++) if (kXnGm[i].heavy >= 0) (void)xnGmChoose(&h, i, kXnGm[i].heavy);
  CHECK(!xnGmAuto(&h) && xnGmChoose(&h, surf, 1) && !xnGmAuto(&h) && xnGmChoose(&h, surf, 2) && xnGmAuto(&h));   // nothing left to lower

  int low[XN_GM_N];
  xnGmInit(&h); CHECK(xnGmAutoState(&h) == XN_GM_AUTO_OFF && !xnGmLowered(&h, low, XN_GM_N));
  xnGmTake(&h, XN_GM_P_AUTO); CHECK(xnGmAutoState(&h) == XN_GM_AUTO_FULL && !xnGmLowered(&h, low, XN_GM_N));
  CHECK(xnGmLevel(&h, 1) && xnGmFollow(&h) && xnGmAutoState(&h) == XN_GM_AUTO_GOING_DOWN && xnGmLowered(&h, low, XN_GM_N) == 1 && low[0] == find("object_distance"));
  while (xnGmFollow(&h)) {}
  CHECK(xnGmAutoState(&h) == XN_GM_AUTO_LOWERED && xnGmLowered(&h, low, 2) == xnGmTurn(XN_GM_N));
  CHECK(xnGmLevel(&h, 0) && xnGmFollow(&h) && xnGmAutoState(&h) == XN_GM_AUTO_GOING_UP && all(&h, 0) == -1 && xnGmAutoState(&h) == XN_GM_AUTO_FULL);
  xnGmTake(&h, XN_GM_P_AUTO);   // one after the other; what went down first comes back first, from wherever it is
  CHECK(xnGmLevel(&h, 1) && xnGmFollow(&h) && xnGmUse(&h, find("object_distance")) == 2 && xnGmUse(&h, grass) == 3 && xnGmFollow(&h) && xnGmUse(&h, grass) == 1 && xnGmUse(&h, surf) == 2);
  const int far = find("object_distance");
  CHECK(xnGmLevel(&h, 0) && xnGmFollow(&h) && xnGmUse(&h, far) == 4 && xnGmUse(&h, grass) == 1 && xnGmFollow(&h) && !xnGmFollow(&h) && !h.down && !h.back && !xnGmLowered(&h, low, XN_GM_N));
  CHECK(xnGmLevel(&h, 1) && xnGmFollow(&h) && xnGmFollow(&h) && xnGmFollow(&h) && xnGmLevel(&h, 0) && xnGmFollow(&h) && xnGmFollow(&h) && xnGmLowered(&h, low, XN_GM_N) == 1);   // turned round halfway up
  CHECK(xnGmLevel(&h, 1) && xnGmFollow(&h) && xnGmUse(&h, grass) == 1 && xnGmUse(&h, far) == 4 && xnGmFollow(&h) && xnGmUse(&h, far) == 2 && xnGmLowered(&h, low, XN_GM_N) == 3);
  while (xnGmFollow(&h)) {}
  CHECK(xnGmLowered(&h, low, XN_GM_N) == xnGmTurn(XN_GM_N) && !xnGmMoving(&h));
  CHECK(xnGmLevel(&h, 0) && all(&h, 0) == -1 && !xnGmMoving(&h));

  // Automatic: 30 FPS is the same picture with another rule; the file and the numbers of the older choices stay
  const int autom = xnGmFind(XN_GM_AUTO);
  xnGmInit(&h); CHECK(!xnGmAutoFps(&h));
  xnGmTake(&h, XN_GM_P_AUTO); CHECK(xnGmAutoFps(&h) == 25 && h.want[autom] == 0 && !strcmp(xnGmNamed(&h), "Automatic") && xnGmSave(&h, text, sizeof text) && strstr(text, "\nautomatic = On\n"));
  XnGm k = h;
  xnGmTake(&h, XN_GM_P_AUTO30); CHECK(xnGmAutoFps(&h) == 30 && xnGmAuto(&h) && !strcmp(xnGmNamed(&h), "Automatic: 30 FPS"));
  for (int i = 0; i < XN_GM_N; i++) CHECK(i == autom || h.want[i] == k.want[i]);
  CHECK(xnGmSave(&h, text, sizeof text) && strstr(text, "\nautomatic = 30 FPS\n"));
  xnGmInit(&k); CHECK(!xnGmLoad(&k, text) && !memcmp(k.want, h.want, sizeof h.want));
  xnGmInit(&k); CHECK(!xnGmLoad(&k, "profile = Automatic: 30 FPS") && xnGmProfile(&k) == XN_GM_P_AUTO30);
  xnGmInit(&k); CHECK(!xnGmLoad(&k, "automatic = Off") && !xnGmAutoFps(&k) && k.want[autom] == 1);
  // the start: the ray scene is low from the first picture on, everything else as chosen; the row itself keeps saying High, and a choice of the player stays
  for (int p = 0; p < XN_GM_PROFILES; p++) {
    uint8_t b0[XN_GM_BLOCK] = {0}, b1[XN_GM_BLOCK] = {0};
    xnGmInit(&k); xnGmTake(&k, p); (void)xnGmApply(&k, b0, XN_GM_START); (void)xnGmApply(&k, b1, XN_GM_PAUSE);
    for (int i = 0; i < XN_GM_N; i++) if (xnGmField(&kXnGm[i])) CHECK(xnGmRead(&kXnGm[i], b0) == kXnGm[i].c[i == ray && p == XN_GM_P_AUTO30 ? 0 : k.want[i]].v && xnGmRead(&kXnGm[i], b1) == xnGmRead(&kXnGm[i], b0));
    CHECK(k.want[ray] == xnGmOf(&kXnGm[ray], p));
    CHECK(xnGmChoose(&k, ray, 1) && (xnGmApply(&k, b0, XN_GM_START), xnGmRead(&kXnGm[ray], b0) == 1));
  }
  // even pictures: off in every profile, a choice of the player's own set, kept in the file, at rest while frame generation is on
  const int ev = find("even_pictures");
  for (int p = 0; p < XN_GM_PROFILES; p++) {
    xnGmInit(&k); xnGmTake(&k, p); CHECK(kXnGm[ev].c[xnGmUse(&k, ev)].v == 0);
    CHECK(xnGmChoose(&k, ev, 1) && k.active == XN_GM_P_OWN && k.from == p && kXnGm[ev].c[xnGmUse(&k, ev)].v == 8);
    (void)xnGmLevel(&k, 1); while (xnGmFollow(&k)) {}
    CHECK(kXnGm[ev].c[xnGmUse(&k, ev)].v == 8);   // nothing turns it down
    CHECK(xnGmSave(&k, text, sizeof text) && strstr(text, "\neven_pictures = On\n"));
    XnGm r; xnGmInit(&r); CHECK(!xnGmLoad(&r, text) && r.want[ev] == 1 && !strcmp(xnGmNamed(&r), xnGmNamed(&k)));
    CHECK(xnGmChoose(&k, ev, 0) && k.active == p && !k.have);
  }
  xnGmInit(&k); CHECK(!xnGmLoad(&k, "chosen = Automatic\nautomatic = On\n") && !strcmp(xnGmNamed(&k), "Automatic") && k.want[ev] == 0);   // a file from before the row
  for (int i = 0; i < XN_GM_N; i++) CHECK(xnGmRests(i, true) == (i == ev) && !xnGmRests(i, false));
  // busy lamp shadows: nothing turns them down by itself. Every profile has "Every frame", so who chose just that in the menu gets it in a slow scene, too
  const int lamp = find("lamp_turns");
  for (int p = 0; p < XN_GM_PROFILES; p++) for (int by_hand = 0; by_hand < 2; by_hand++) for (int c = 0; c < kXnGm[lamp].n; c++) {
    xnGmInit(&k); xnGmTake(&k, p);
    if (by_hand) (void)xnGmChoose(&k, lamp, c);
    const float v = kXnGm[lamp].c[k.want[lamp]].v;
    CHECK(v == (by_hand ? kXnGm[lamp].c[c].v : 0));
    (void)xnGmLevel(&k, 1); while (xnGmFollow(&k)) {}
    CHECK(kXnGm[lamp].c[xnGmUse(&k, lamp)].v == v);
  }
  // it goes further down than the older one with three settings, and leaves small things out; both only while lowered
  const int cars = find("detailed_cars");
  CHECK(!xnGmSmall(&h) && xnGmUse(&h, cars) == 2 && xnGmUse(&h, far) == 4);
  CHECK(all(&h, 1) == xnGmTurn(XN_GM_N) && xnGmSmall(&h) && xnGmUse(&h, far) == 0 && xnGmUse(&h, grass) == 0 && xnGmUse(&h, cars) == 0 && xnGmUse(&h, sun) == h.want[sun] && xnGmLowered(&h, low, XN_GM_N) == xnGmTurn(XN_GM_N) + 2);
  CHECK(xnGmChoose(&h, cars, 1) && xnGmUse(&h, cars) == 1 && xnGmChoose(&h, cars, 2) && xnGmUse(&h, cars) == 0);   // the player's own choice stays
  CHECK(xnGmChoose(&h, autom, 0) && h.level == 1 && xnGmUse(&h, surf) == 0 && xnGmUse(&h, ray) == 2 && xnGmUse(&h, far) == 2 && xnGmUse(&h, cars) == 2 && !xnGmSmall(&h));   // to the older one: what both lower stays down
  CHECK(xnGmChoose(&h, autom, 2) && xnGmSmall(&h) && xnGmLevel(&h, 0) && all(&h, 0) == -1 && !xnGmSmall(&h) && xnGmUse(&h, cars) == 2 && xnGmUse(&h, far) == 4 && !xnGmLowered(&h, low, XN_GM_N));

  // the pad
  xnGmInit(&g);
  uint64_t t = 1;
  CHECK(!look(&g, VIEW, t) && !g.open);
  CHECK(look(&g, VIEW | MENU, t) && g.open);
  CHECK(look(&g, VIEW | MENU, t) && g.open);
  CHECK(look(&g, 0, t) && g.open);
  CHECK(look(&g, UP, t) && g.sel == XN_GM_N);
  (void)look(&g, 0, t);
  (void)look(&g, DOWN, t); CHECK(g.sel == 0);
  (void)look(&g, DOWN, t + 300000000); CHECK(g.sel == 0);
  (void)look(&g, DOWN, t + 400000000); CHECK(g.sel == 1);
  (void)look(&g, DOWN, t + 450000000); CHECK(g.sel == 1);
  (void)look(&g, DOWN, t + 520000000); CHECK(g.sel == 2);
  (void)look(&g, 0, t);
  g.sel = find("object_distance") + 1; const int row = g.sel - 1;
  (void)look(&g, RIGHT, t); CHECK(g.want[row] < 0);   // at its highest choice already
  (void)look(&g, 0, t);
  (void)look(&g, LEFT, t); CHECK(g.want[row] == kXnGm[row].n - 2);
  (void)look(&g, X, t); CHECK(g.want[row] == kXnGm[row].x);
  CHECK(look(&g, B, t) && !g.open);
  CHECK(look(&g, B, t));      // the closing press never reaches the game
  CHECK(!look(&g, 0, t) && !look(&g, B, t) && !g.open);

  // the game never sees the first button of the pair; View or Menu alone still work
  const uint64_t ms = 1000000;
  xnGmInit(&g);
  t = 1000 * ms;
  CHECK(!look(&g, MENU, t) && !seen);
  CHECK(!look(&g, MENU | UP, t + 50 * ms) && seen == UP);
  CHECK(look(&g, MENU | VIEW, t + 100 * ms) && g.open && !seen);
  CHECK(look(&g, 0, t + 200 * ms) && look(&g, B, t + 300 * ms) && !g.open && look(&g, B, t + 310 * ms) && !look(&g, 0, t + 320 * ms) && !seen);
  t += 1000 * ms;   // a long press: a little later
  CHECK(!look(&g, MENU, t) && !seen && !look(&g, MENU, t + 119 * ms) && !seen && !look(&g, MENU, t + 121 * ms) && seen == MENU);
  CHECK(!look(&g, MENU, t + 500 * ms) && seen == MENU && !look(&g, 0, t + 510 * ms) && !seen);
  t += 1000 * ms;   // a short one: when it is let go, once
  CHECK(!look(&g, VIEW, t) && !seen && !look(&g, 0, t + 60 * ms) && seen == VIEW && !look(&g, 0, t + 100 * ms) && seen == VIEW && !look(&g, 0, t + 145 * ms) && !seen);
  CHECK(!look(&g, B, t + 200 * ms) && seen == B && !g.open);

  // The caller adds the stick (or A and D of the keyboard) as directions only while the menu is open. One held when it opens does nothing until it is let go.
  for (int key = 0; key < 2; key++) {   // opened with the pad, and with the key G
    xnGmInit(&g);
    xnGmTake(&g, XN_GM_P_S);
    t += 10000 * ms;
    if (key) { CHECK(!look(&g, 0, t)); xnGmOpen(&g, true); }
    else CHECK(look(&g, VIEW | MENU, t) && look(&g, VIEW | MENU | LEFT, t + 10 * ms));
    for (int i = 2; i < 200; i++) CHECK(look(&g, LEFT, t + (uint64_t)i * 10 * ms) && g.open && !g.sel);
    CHECK(xnGmProfile(&g) == XN_GM_P_S);
    CHECK(look(&g, LEFT | DOWN, t + 2000 * ms) && g.sel == 1 && look(&g, LEFT, t + 2010 * ms) && look(&g, LEFT, t + 2500 * ms) && xnGmProfile(&g) == XN_GM_P_S);   // nor by the repeat of another one
    CHECK(look(&g, UP | LEFT, t + 2600 * ms) && !g.sel && look(&g, 0, t + 2610 * ms));
    CHECK(look(&g, LEFT, t + 2620 * ms) && xnGmProfile(&g) == XN_GM_P_NEAR);   // let go and pressed again: one step
    CHECK(look(&g, LEFT, t + 2700 * ms) && xnGmProfile(&g) == XN_GM_P_NEAR && look(&g, LEFT, t + 3030 * ms) && xnGmProfile(&g) == XN_GM_P_X);   // and the repeat
    CHECK(look(&g, 0, t + 3040 * ms) && look(&g, B, t + 3050 * ms) && !g.open && !look(&g, 0, t + 3060 * ms));
  }

  // the profiles go round
  g.sel = 0;
  xnGmTake(&g, XN_GM_P_X);
    xnGmStep(&g, 1); CHECK(xnGmProfile(&g) == XN_GM_P_NEAR);
  xnGmStep(&g, 1); CHECK(xnGmProfile(&g) == XN_GM_P_S);
  xnGmStep(&g, 1); CHECK(xnGmProfile(&g) == XN_GM_P_AUTO30);
  xnGmStep(&g, 1); CHECK(xnGmProfile(&g) == XN_GM_P_AUTO);
  xnGmStep(&g, 1); CHECK(xnGmProfile(&g) == XN_GM_P_X);
  xnGmStep(&g, -1); CHECK(xnGmProfile(&g) == XN_GM_P_AUTO);
  // "Almost full quality": one row below full quality, no distance and no crowd, and nothing else, the file keeps it, and a custom set that began there says so
  {
    XnGm a, b; char t2[4096]; int apart = 0;
    xnGmInit(&a); xnGmTake(&a, XN_GM_P_X); xnGmInit(&b); xnGmTake(&b, XN_GM_P_NEAR);
    for (int i = 0; i < XN_GM_N; i++) apart += a.want[i] != b.want[i];
    CHECK(apart == 1 && kXnGm[find("object_distance")].c[b.want[find("object_distance")]].v == 100 && b.want[find("grass_distance")] == 3 && xnGmFactor(&b, XN_GM_CROWD) == 1 && xnGmFactor(&b, XN_GM_TRAFFIC) == 1 && b.want[find("lamp_shadows")] == 0);
    CHECK(!xnGmAutoOn(&b) && b.want[find("sun_shadows")] == 2 && b.want[find("ray_scene")] == 2);
    CHECK(xnGmSave(&b, t2, sizeof t2) && strstr(t2, "\nchosen = Almost full quality\n"));
    xnGmInit(&a); CHECK(!xnGmLoad(&a, t2) && a.active == XN_GM_P_NEAR && !memcmp(a.want, b.want, sizeof a.want));
    CHECK(xnGmChoose(&a, find("trees"), 0) && !strcmp(xnGmNamed(&a), "Custom, from Almost full quality") && xnGmChoose(&a, find("trees"), 1) && a.active == XN_GM_P_NEAR);
    (void)xnGmChoose(&a, find("trees"), 0); a.sel = 0; xnGmStep(&a, 1); CHECK(a.active == XN_GM_P_AUTO); xnGmStep(&a, -1); CHECK(a.active == XN_GM_P_OWN);   // the custom set is the last on the line
  }
  // "Faster": all 27 values, and back again; the 14 without a row stay with a custom set that began there
  uint8_t full[XN_GM_BLOCK];
  xnGmInit(&g); xnGmTake(&g, XN_GM_P_X); memset(full, 0, sizeof full); (void)xnGmApply(&g, full, XN_GM_START);
  memcpy(block, full, sizeof block);
  xnGmTake(&g, XN_GM_P_S); (void)xnGmApply(&g, block, XN_GM_LIVE); xnGmObserve(&g, block); CHECK(g.late == 6 && xnGmWaiting(&g, XN_GM_PAUSE) == 10);
  (void)xnGmApply(&g, block, XN_GM_PAUSE); xnGmObserve(&g, block); CHECK(!g.late && !xnGmWaiting(&g, XN_GM_PAUSE));
  int differ = 0; for (int i = 0; i < XN_GM_BLOCK; i += 4) differ += memcmp(block + i, full + i, 4) != 0;
  CHECK(differ == 27);
  (void)xnGmChoose(&g, find("trees"), 1); CHECK(!strcmp(xnGmNamed(&g), "Custom, from Faster") && xnGmApply(&g, block, XN_GM_PAUSE) == 1);
  xnGmTake(&g, XN_GM_P_X); (void)xnGmApply(&g, block, XN_GM_PAUSE); CHECK(!memcmp(block, full, sizeof full));
  for (int i = 0; i < XN_GM_DEEP; i++) {
    const uint32_t o = kXnGmDeep[i].at; CHECK(!(o == 0x594 || (o >= 0x638 && o < 0x644) || (o >= 0x654 && o < 0x65c)));
    for (int r = 0; r < XN_GM_N; r++) CHECK(kXnGm[r].at != o);
  }
  // "Automatic" with "Faster settings" on, as it is played today, and "Faster": the same values in use, at rest and lowered
  for (int rule = 0; rule < 2; rule++) for (int level = 0; level < 2; level++) {
    XnGm a, b;
    xnGmInit(&a); a.fast = true; xnGmTake(&a, rule ? XN_GM_P_AUTO30 : XN_GM_P_AUTO); 
    b = a; b.fast = false; xnGmFromFasterRow(&b); CHECK(!strcmp(xnGmNamed(&b), rule ? "Custom, from Faster" : "Faster") && xnGmAutoFps(&b) == xnGmAutoFps(&a));
    (void)xnGmLevel(&a, level); while (xnGmFollow(&a)) {}
    (void)xnGmLevel(&b, level); while (xnGmFollow(&b)) {}
    for (int i = 0; i < XN_GM_N; i++) if ((kXnGm[i].at != 0x4f8 || !level) && i != find("object_distance") && i != find("people") && i != find("traffic")) CHECK(xnGmUse(&a, i) == xnGmUse(&b, i));
  }
  xnGmInit(&k); (void)xnGmLoad(&k, "profile = Series S look\nautomatic = Off\n"); CHECK(!strcmp(xnGmNamed(&k), "Faster") && xnGmAutoFps(&k) == 25);   // saved by a version up to 21
  // XNATIVE_FASTER_LOOKS=1, as the play script passes it, starts three switches lower (70%, no burn marks, every second frame). A row with a choice replaces that
  // value as soon as the menu is ready, so what counts is the row, before the move to "Faster" and after it.
  static const struct { const char *key; float start, full; } looks[] = {{"object_distance", 70, 100}, {"burn_marks", 2, 0}, {"lamp_turns", 1, 0}};
  for (int moved = 0; moved < 2; moved++) for (int level = 0; level < 2; level++) for (int l = 0; l < 3; l++) {
    XnGm a, b;
    xnGmInit(&a); a.fast = true; xnGmTake(&a, XN_GM_P_AUTO); 
    b = a;
    if (moved) { b.fast = false; xnGmFromFasterRow(&b); }
    const int i = find(looks[l].key);
    (void)xnGmLevel(&a, level); while (xnGmFollow(&a)) {}
    (void)xnGmLevel(&b, level); while (xnGmFollow(&b)) {}
    const int ua = xnGmUse(&a, i), ub = xnGmUse(&b, i);
    CHECK(ua >= 0 && ub >= 0);   // never left to the start value
    const float va = ua < 0 ? looks[l].start : kXnGm[i].c[ua].v, vb = ub < 0 ? looks[l].start : kXnGm[i].c[ub].v;
    if (moved && !l) { CHECK(vb == 70); continue; }   // "Faster" has object distance 70% since 28 Dec 2026
    CHECK(va == vb && (level || vb == looks[l].full));
  }
  // Series S: only the rows outside the profiles; what the file says about Series X is neither used nor written again
  xnGmInit(&k); (void)xnGmLoad(&k, "chosen = Faster\ncustom_from = Automatic\ntrees = Low\nsound = Off\n"); xnGmOnlyFree(&k);
  CHECK(k.sel == find("frame_generation") + 1 && k.want[find("sound")] == 0 && k.want[find("trees")] < 0 && !xnGmAutoOn(&k) && xnGmHome(&k) < 0);
  for (int i = 0; i < 2 * XN_GM_N; i++) { xnGmMove(&k, i < XN_GM_N ? 1 : -1); CHECK(k.sel && kXnGm[k.sel - 1].kind == XN_GM_FREE); }
  CHECK(xnGmSave(&k, text, sizeof text) && strstr(text, "sound = Off") && !strstr(text, "chosen") && !strstr(text, "trees"));
  // the custom set
  xnGmInit(&g); xnGmTake(&g, XN_GM_P_AUTO); g.sel = find("trees") + 1;
  xnGmStep(&g, -1); CHECK(!strcmp(xnGmNamed(&g), "Custom, from Automatic") && xnGmAutoFps(&g) == 25);   // Automatic goes on lowering the other rows
  (void)xnGmChoose(&g, find("sound"), 0); (void)xnGmChoose(&g, find("kid_mode"), 1);
  const XnGm mine = g;
  g.sel = 0; xnGmStep(&g, 1); CHECK(!strcmp(xnGmNamed(&g), "Automatic") && g.want[find("trees")] == 1);
  xnGmStep(&g, 1); xnGmStep(&g, 1); xnGmStep(&g, 1); CHECK(xnGmProfile(&g) == XN_GM_P_S);
  CHECK(xnGmSave(&g, text, sizeof text) && strstr(text, "\nchosen = Faster\ncustom_from = Automatic\n") && strstr(text, "\ncustom_trees = Low\n") && !strstr(text, "custom_sound"));
  xnGmInit(&h); CHECK(!xnGmLoad(&h, text) && h.active == XN_GM_P_S && h.have && !memcmp(h.want, g.want, sizeof g.want));   // after closing the game, too
  xnGmTake(&h, XN_GM_P_OWN); CHECK(!strcmp(xnGmNamed(&h), "Custom, from Automatic") && !memcmp(h.want, mine.want, sizeof h.want));
  CHECK(xnGmSave(&h, text, sizeof text)); xnGmInit(&k); CHECK(!xnGmLoad(&k, text) && k.active == XN_GM_P_OWN && k.from == XN_GM_P_AUTO && !memcmp(k.want, mine.want, sizeof k.want));
  g.sel = find("waves") + 1; const int8_t waves = g.want[g.sel - 1];
  xnGmStep(&g, 1); CHECK(g.ask == g.sel && g.want[g.sel - 1] == waves && g.active == XN_GM_P_S);   // another profile changed by hand: it asks before the custom set is replaced
  xnGmMove(&g, 1); xnGmMove(&g, -1); xnGmStep(&g, 1); CHECK(g.ask && g.active == XN_GM_P_S);
  xnGmStep(&g, 1); CHECK(!g.ask && !strcmp(xnGmNamed(&g), "Custom, from Faster") && g.want[find("trees")] == 0);
  xnGmStep(&g, -1); CHECK(!strcmp(xnGmNamed(&g), "Faster") && !g.have);   // back at the profile: nothing of its own is left
  CHECK(xnGmSave(&g, text, sizeof text) && strstr(text, "\ncustom_from = None\n"));
  // a file of version 21: as it is, and with a row changed
  xnGmInit(&k); CHECK(!xnGmLoad(&k, "automatic = On\nfaster_start = On\nobject_distance = 100%\ngrass_distance = 100%\npeople = 100%\ntraffic = 100%\ndetailed_cars = 2\ntrees = Medium\nfar_objects = Medium\nsurface_detail = High\nsun_shadows = High\n"
                                   "lamp_shadows = High\nlamp_turns = Every frame\nray_scene = High\ngrass_shadows = Medium\nglass_shadows = Medium\nburn_marks = On\nparticles = Medium\nhair = High\nwaves = High\nfog_light = Medium\n"));
  CHECK(k.moved && !strcmp(xnGmNamed(&k), "Faster") && !k.have && xnGmAutoFps(&k) == 25);
  CHECK(xnGmSave(&k, text, sizeof text) && strstr(text, "\nfaster_start = On\n") && strstr(text, "\nchosen = Faster\n"));   // versions up to 23 go on showing the same picture
  const XnGm there = k;
  xnGmInit(&k); CHECK(!xnGmLoad(&k, text) && !k.moved && k.active == XN_GM_P_S && !memcmp(k.want, there.want, sizeof k.want));   // once
  xnGmTake(&k, XN_GM_P_X); CHECK(xnGmSave(&k, text, sizeof text) && strstr(text, "\nfaster_start = Off\n")); xnGmInit(&k); CHECK(!xnGmLoad(&k, text) && !k.moved && k.active == XN_GM_P_X);
  xnGmInit(&k); (void)xnGmLoad(&k, "profile = Automatic\nwaves = Low\nfaster_start = Off\n"); CHECK(!k.moved && !strcmp(xnGmNamed(&k), "Custom, from Automatic") && k.want[find("waves")] == 0);
  xnGmInit(&k); (void)xnGmLoad(&k, "profile = Automatic\nwaves = Low\nfaster_start = On\n"); CHECK(k.moved && !strcmp(xnGmNamed(&k), "Custom, from Faster") && k.want[find("waves")] == 0 && k.want[find("sun_shadows")] == kXnGm[sun].s);
  xnGmInit(&k); (void)xnGmLoad(&k, "profile = Always full quality\nfaster_start = On\n"); CHECK(k.moved && !strcmp(xnGmNamed(&k), "Custom, from Faster") && !xnGmAutoFps(&k));   // nothing lowered by itself before, nothing after
  xnGmInit(&k); (void)xnGmLoad(&k, "profile = Automatic\nfaster_start = On, smaller picture\n"); CHECK(k.moved && k.active == XN_GM_P_S && xnGmSave(&k, text, sizeof text) && !strstr(text, "faster_start"));   // the line with the size stays in the file
  printf(bad ? "test_xn_gfx_menu: %d FAILED\n" : "test_xn_gfx_menu: all good\n", bad);
  return bad != 0;
}
