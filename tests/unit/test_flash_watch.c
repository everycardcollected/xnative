// CPU test of src/exec/exec_flash_watch.h: a patch of anything that is there for one to three pictures counts, on moving ground too; what only moves, passes in front, comes or goes does not.
#include <stdio.h>
#include <stdlib.h>
#include "exec_flash_watch.h"
static FwPic G[5]; static const FwPic *P[5]; static int bad;
static uint8_t tex(int x, int y, int k) {   // ground with detail: soft noise, the same at the same place of the world
  uint32_t v = 0; for (int s = 0; s < 2; s++) { const uint32_t u = (uint32_t)((x >> (2 + s)) * 73 + k * 11), w = (uint32_t)((y >> (2 + s)) * 151); uint32_t h = u * 2654435u + w * 40503u + (uint32_t)s; h ^= h >> 13; h *= 0x5bd1e995u; h ^= h >> 15; v += h & 63u; }
  return (uint8_t)(60u + v);
}
static void world(int speed) {   // the ground moves `speed` pixels to the left with each picture
  for (int i = 0; i < 5; i++) {
    P[i] = &G[i]; G[i].f3d = 100u + (uint64_t)i; G[i].has_z = G[i].has_m = 1;
    for (int k = 0; k < 3; k++) for (int y = 0; y < kFwH; y++) for (int x = 0; x < kFwW; x++) G[i].c[k][y][x] = tex(x + speed * i, y, k);
    for (int j = 0; j < kFwCy; j++) for (int c = 0; c < kFwCx; c++) { G[i].z[j][c] = 0.01f; G[i].m[j][c][0] = (float)speed; G[i].m[j][c][1] = 0.0f; }
  }
}
static void box(int i, int x0, int kind, float z) {   // 40x40 at x0, 80. kind 0 black, 1 another picture, 2 one colour
  for (int k = 0; k < 3; k++) for (int y = 80; y < 120; y++) for (int x = x0; x < x0 + 40; x++) G[i].c[k][y][x] = kind == 0 ? 0 : kind == 1 ? (uint8_t)(255 - tex(x * 3 + 900, y * 2 + 77, 2 - k)) : (uint8_t)(k == 2 ? 240 : 10);
  for (int j = 0; j < kFwCy; j++) for (int c = 0; c < kFwCx; c++) if (c * 4 + 4 >= x0 && c * 4 + 4 < x0 + 40 && j * 4 + 4 >= 80 && j * 4 + 4 < 120) G[i].z[j][c] = z;
}
static void want(const char *w, uint32_t n, uint32_t least, uint32_t most, uint32_t len) { uint32_t l, c = fw_judge(P, n, kFwRule, &l, NULL); if (c < least || c > most || (c && (l > len || !l))) { bad = 1; printf("FAIL %s: %u cells, length %u; expected %u to %u, %u\n", w, c, l, least, most, len); } }
int main(void) {
  static const int speed[3] = {0, 5, 12}; static const char *const kind[3] = {"black", "a wrong texture", "one colour"}; char t[96];
  for (int v = 0; v < 3; v++) {
    world(speed[v]); want("nothing", 5, 0, 0, 0);
    for (int k = 0; k < 3; k++) for (int L = 1; L <= 3; L++) { world(speed[v]); for (int i = 0; i < L; i++) box(3 - i, 120, k, 0.01f); snprintf(t, sizeof t, "%s for %d, speed %d", kind[k], L, speed[v]); want(t, 5, 30, 160, (uint32_t)L); }
    world(speed[v]); box(3, 120, 0, 0.0f); want("depth lost as well", 5, 40, 160, 1);
    world(speed[v]); box(3, 120, 0, 0.05f); want("something nearer passes", 5, 0, 0, 0);
    world(speed[v]); for (int i = 0; i < 5; i++) box(i, 60 + 14 * i, 2, 0.01f); want("travels over the ground", 5, 0, 5, 3);
    world(speed[v]); for (int i = 0; i < 2; i++) for (int k = 0; k < 3; k++) for (int y = 0; y < kFwH; y++) for (int x = 0; x < kFwW; x++) G[i].c[k][y][x] = (uint8_t)(255 - G[i].c[k][y][x]);
    box(3, 120, 0, 0.01f); want("a jump of the camera two pictures ago", 4, 0, 0, 0);
    world(speed[v]); for (int i = 0; i < 4; i++) box(i, 200 - speed[v] * i, 1, 0.01f); want("goes away", 5, 0, 0, 0);
    world(speed[v]); box(4, 120, 1, 0.01f); want("comes", 5, 0, 0, 0);
    world(speed[v]); box(3, 120, 0, 0.01f); for (int i = 3; i < 5; i++) G[i].f3d += 3u; want("pictures are missing", 5, 0, 0, 0);
    world(speed[v]); want("too few pictures yet", 2, 0, 0, 0);
  }
  world(12); for (int i = 0; i < 5; i++) { box(i, 120, 2, 0.02f); for (int j = 0; j < kFwCy; j++) for (int c = 0; c < kFwCx; c++) if (G[i].z[j][c] == 0.02f) G[i].m[j][c][0] = 0.0f; }   // the player's car
  want("rides along", 5, 0, 0, 0); box(3, 120, 1, 0.02f); want("another picture on what rides along counts a quarter", 5, 8, 30, 1);
  puts(bad ? "test_flash_watch: FAILED" : "test_flash_watch: all passed"); return bad;
}
