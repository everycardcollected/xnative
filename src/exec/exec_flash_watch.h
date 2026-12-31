// Exec_flash_watch.h (XNATIVE_FLASH_WATCH): finds content that is on the screen for one to three pictures and belongs to neither side: a
// black or wrongly painted road, a patchy car, a lost tile, a missing thing. Each picture is reduced to 320x180 RGB. A cell (8x8, every
// 4) counts when what it shows in the pictures between is nowhere near it in the picture before NOR in the one after, while the picture
// after shows there what the one before had: things that move are found again a little further on, things that come or go are not in
// both. With the game's own motion (what frame generation gets) each cell is followed from the picture after back to the one before, so
// road paint and shadows that slide past are found where they belong. Without it only a search round the same place is left: good for old
// recordings of a fault, useless as an alarm (a third of all pictures while driving). Colour only, so saved pictures can be judged too
// (tools/picture/flash.py); with depth (the game has it) a cell that is nearer meanwhile is a thing passing by and does not count. Pure
// C, tested by tests/unit/test_flash_watch.c. Blind to: faults that stay for four pictures or more, faults in the first picture of new
// content, less than about 24 pixels of 1080p, slight differences of shade.
#ifndef EXEC_FLASH_WATCH_H
#define EXEC_FLASH_WATCH_H
#include <stdint.h>
#include <string.h>
enum { kFwW = 320, kFwH = 180, kFwB = 8, kFwStep = 4, kFwCx = (kFwW - kFwB) / kFwStep + 1, kFwCy = (kFwH - kFwB) / kFwStep + 1, kFwNear = 4, kFwFar = 16, kFwHold = 5, kFwWhole = 4 };
typedef struct { uint64_t f3d; int has_z, has_m; uint8_t c[3][kFwH][kFwW]; float z[kFwCy][kFwCx], m[kFwCy][kFwCx][2]; } FwPic;   // depth reversed: near = large, far = 0; m: where the cell was one picture earlier, in pixels of 320x180 from here
typedef struct { uint32_t novel, same; } FwRule;   // sums over a cell's 192 values: at least so new in between, at most so different before and after
static const FwRule kFwRule = { 192u * 16u, 192u * 9u };
static inline uint32_t fw_sad(const FwPic *a, int ax, int ay, const FwPic *b, int bx, int by, uint32_t stop) {
  uint32_t s = 0;
  for (int k = 0; k < 3; k++) {
    for (int y = 0; y < kFwB; y++) { const uint8_t *p = &a->c[k][ay + y][ax], *q = &b->c[k][by + y][bx]; for (int x = 0; x < kFwB; x++) s += (uint32_t)(p[x] > q[x] ? p[x] - q[x] : q[x] - p[x]); }
    if (s >= stop) return s;
  }
  return s;
}
// The least difference of a's cell at x, y to anything within r of it in b; ends as soon as it is under `enough`.
static inline uint32_t fw_find(const FwPic *a, int x, int y, const FwPic *b, int r, uint32_t enough) {
  uint32_t best = fw_sad(a, x, y, b, x, y, UINT32_MAX);
  for (int d = 1; d <= r && best >= enough; d++)
    for (int i = -d; i <= d && best >= enough; i++) {
      const int at[4][2] = {{x + i, y - d}, {x + i, y + d}, {x - d, y + i}, {x + d, y + i}};
      for (int k = 0; k < 4; k++) {
        const int u = at[k][0], v = at[k][1]; if (u < 0 || v < 0 || u > kFwW - kFwB || v > kFwH - kFwB) continue;
        const uint32_t s = fw_sad(a, x, y, b, u, v, best); if (s < best) best = s;
      }
    }
  return best;
}
static inline int fw_cell(float p, int n) { const int i = (int)(p / kFwStep + 0.5f); return i < 0 ? 0 : i >= n ? n - 1 : i; }
static inline int fw_in(float x, float y) { return x >= 0.0f && y >= 0.0f && x <= (float)(kFwW - kFwB) && y <= (float)(kFwH - kFwB); }
// a's cell at ax, ay against b round bx, by: the least difference within r.
static inline uint32_t fw_near(const FwPic *a, int ax, int ay, const FwPic *b, int bx, int by, int r, uint32_t enough) {
  uint32_t best = UINT32_MAX;
  for (int v = by - r; v <= by + r; v++) for (int u = bx - r; u <= bx + r; u++) {
    if (u < 0 || v < 0 || u > kFwW - kFwB || v > kFwH - kFwB) continue;
    const uint32_t s = fw_sad(a, ax, ay, b, u, v, best); if (s < best) { best = s; if (best < enough) return best; }
  }
  return best;
}
// The nearest depth at a cell and its eight neighbours: a cell at the edge of something shows part of it.
static inline float fw_front(const FwPic *p, int i, int j) {
  float z = 0.0f;
  for (int v = j > 0 ? j - 1 : 0; v <= j + 1 && v < kFwCy; v++) for (int u = i > 0 ? i - 1 : 0; u <= i + 1 && u < kFwCx; u++) if (p->z[v][u] > z) z = p->z[v][u];
  return z;
}
// One cell of the picture after, followed back by the motion through the pictures between to the one before. 0: it cannot be followed.
static inline int fw_path(const FwPic *const *g, uint32_t n, uint32_t L, int i, int j, int px[4], int py[4]) {   // px, py [0..L): where it was in the pictures between, newest first; [L]: in the one before
  const FwPic *const b = g[n - 1], *const a = g[n - 2 - L]; const float w = b->z[j][i];
  float mx = b->m[j][i][0], my = b->m[j][i][1], fx = (float)(i * kFwStep) + mx, fy = (float)(j * kFwStep) + my;
  for (uint32_t q = 0; q < L; q++) {
    if (!(fw_in(fx, fy))) return 0;   // a motion that is no number ends here too
    px[q] = (int)(fx + 0.5f); py[q] = (int)(fy + 0.5f);
    const FwPic *const p = g[n - 2 - q]; const int ci = fw_cell(fx, kFwCx), cj = fw_cell(fy, kFwCy); const float z = p->z[cj][ci];
    if (z > 1.08f * w + 1e-6f || fw_front(p, ci, cj) > 1.08f * fw_front(b, i, j) + 1e-6f) return 0;   // something nearer passes in front
    if (z > 0.92f * w) { mx = p->m[cj][ci][0]; my = p->m[cj][ci][1]; }     // the same surface: its own motion; else (it is lost) the last one goes on
    fx += mx; fy += my;
  }
  if (!fw_in(fx, fy)) return 0;
  const float z = a->z[fw_cell(fy, kFwCy)][fw_cell(fx, kFwCx)]; if (z > 1.25f * w + 1e-6f || z < 0.8f * w - 1e-6f) return 0;
  px[L] = (int)(fx + 0.5f); py[L] = (int)(fy + 0.5f); return 1;
}
// Is q's cell only b's in another light (0.2 to 4 times as bright, the same colour)? The shadow of a tree on a passing car does that by the hundred; black is no light but a fault.
static inline int fw_shade(const FwPic *b, int bx, int by, const FwPic *q, int qx, int qy, uint32_t novel) {   // pixel by pixel: the edge of a shadow may go through the cell
  uint32_t e = 0;
  for (int y = 0; y < kFwB; y++) for (int x = 0; x < kFwB; x++) {
    int u[3], v[3], bb = 1, bq = 0; for (int k = 0; k < 3; k++) { u[k] = b->c[k][by + y][bx + x]; v[k] = q->c[k][qy + y][qx + x]; bb += u[k] * u[k]; bq += u[k] * v[k]; }
    int f = (int)(((int64_t)bq << 10) / bb); f = f < 205 ? 205 : f > 4096 ? 4096 : f;
    for (int k = 0; k < 3; k++) { const int d = (u[k] * f >> 10) - v[k]; e += (uint32_t)(d < 0 ? -d : d); }
  }
  return 2u * e < novel;
}
// 0: no fault; else the weight of the cell: kFwWhole, or 1 when it is only lit in another way.
static inline int fw_follow(const FwPic *const *g, uint32_t n, uint32_t L, int i, int j, FwRule r) {
  const FwPic *const b = g[n - 1], *const a = g[n - 2 - L]; const int x = i * kFwStep, y = j * kFwStep; int px[4], py[4];
  if (!fw_path(g, n, L, i, j, px, py)) return 0;
  for (uint32_t q = 0; q < L; q++) if (fw_near(b, x, y, g[n - 2 - q], px[q], py[q], kFwNear, r.novel) < r.novel) return 0;
  if (fw_near(b, x, y, a, px[L], py[L], kFwNear, r.same) >= r.same) return 0;
  for (uint32_t q = 0; q < L; q++) if (fw_near(a, px[L], py[L], g[n - 2 - q], px[q], py[q], kFwNear, r.novel) < r.novel) return 0;
  // What travels over the ground (the shadow of a car, a beam of light) is on a piece of road for one picture only, too: but it is on the screen near by before and after.
  for (uint32_t q = 0; q < L; q++) if (fw_find(g[n - 2 - q], px[q], py[q], b, kFwFar, r.novel) < r.novel || fw_find(g[n - 2 - q], px[q], py[q], a, kFwFar, r.novel) < r.novel) return 0;
  return fw_shade(b, x, y, g[n - 2], px[0], py[0], r.novel) ? 1 : kFwWhole;
}
// Is it still the same scene? After a jump of the camera single cells fit by chance.
static inline int fw_scene(const FwPic *const *g, uint32_t n, uint32_t L, FwRule r) {
  uint32_t all = 0, same = 0; int px[4], py[4];
  for (int j = 1; j < kFwCy; j += 4) for (int i = 1; i < kFwCx; i += 4) if (fw_path(g, n, L, i, j, px, py)) { all++; same += fw_near(g[n - 1], i * kFwStep, j * kFwStep, g[n - 2 - L], px[L], py[L], kFwNear, r.same) < r.same; }
  return all >= 20u && 2u * same >= all;
}
// How far the ground moves in a picture: the mean over the lower third. What stays on its place of the screen meanwhile rides along with the camera (the player's car):
// light and shadow of the whole street run over it, so such a cell counts a quarter, and nothing when it is only lit in another way.
static inline float fw_ground(const FwPic *p) {
  float s = 0.0f; int n = 0;
  for (int j = kFwCy * 2 / 3; j < kFwCy; j++) for (int i = 0; i < kFwCx; i++) { const float x = p->m[j][i][0], y = p->m[j][i][1], a = (x < 0 ? -x : x) + (y < 0 ? -y : y); if (a < 400.0f) { s += a; n++; } }
  return n ? s / (float)n : 0.0f;
}
static inline int fw_rides(const FwPic *p, int i, int j, float ground) {
  const float x = p->m[j][i][0], y = p->m[j][i][1]; return ground > 1.0f && j >= kFwCy * 9 / 20 && (x < 0 ? -x : x) + (y < 0 ? -y : y) < 0.1f * ground;
}
// g[0..n): the last pictures, oldest first; the newest is the first right one again. Cells of the best run; *len its pictures; mark (may be NULL) gets its cells.
static inline uint32_t fw_judge(const FwPic *const *g, uint32_t n, FwRule r, uint32_t *len, uint8_t mark[kFwCy][kFwCx]) {
  uint32_t best = 0; *len = 0; if (mark) memset(mark, 0, kFwCy * kFwCx);
  for (uint32_t L = 1; L <= 3u && L + 2u <= n; L++) {
    const FwPic *const b = g[n - 1], *const a = g[n - 2 - L]; uint8_t m[kFwCy][kFwCx]; uint32_t c = 0;
    if (b->f3d <= a->f3d || b->f3d - a->f3d > L + 2u) continue;   // more than one picture is missing in between
    memset(m, 0, sizeof m);
    int moves = 1; for (uint32_t q = 0; q <= L + 1u && moves; q++) moves = g[n - 1 - q]->has_m && g[n - 1 - q]->has_z;
    const float ground = moves ? fw_ground(b) : 0.0f;
    if (moves) for (int j = 0; j < kFwCy; j++) for (int i = 0; i < kFwCx; i++) { m[j][i] = (uint8_t)fw_follow(g, n, L, i, j, r); if (m[j][i] && fw_rides(b, i, j, ground)) m[j][i] = m[j][i] == kFwWhole; c += m[j][i]; }
    else    for (int j = 0; j < kFwCy; j++) for (int i = 0; i < kFwCx; i++) {
      const int x = i * kFwStep, y = j * kFwStep; int ok = 1;
      for (uint32_t q = 1; q <= L && ok; q++) ok = fw_find(g[n - 1 - q], x, y, b, kFwNear, r.novel) >= r.novel;       // cheap: most cells end here
      if (!ok || fw_find(b, x, y, a, kFwFar, r.same) >= r.same) continue;
      for (uint32_t q = 1; q <= L && ok; q++) {
        const FwPic *const p = g[n - 1 - q];
        if (p->has_z && a->has_z && b->has_z) { const float z = a->z[j][i] > b->z[j][i] ? a->z[j][i] : b->z[j][i]; if (p->z[j][i] > 1.08f * z) { ok = 0; break; } }
        ok = fw_find(p, x, y, b, kFwFar, r.novel) >= r.novel && fw_find(p, x, y, a, kFwFar, r.novel) >= r.novel;
      }
      if (ok) { m[j][i] = 1; c++; }
    }
    if (moves && c) c = fw_scene(g, n, L, r) ? (c + kFwWhole - 1u) / kFwWhole : 0u;
    if (c > best) { best = c; *len = L; if (mark) memcpy(mark, m, sizeof m); }
  }
  return best;
}
#endif
