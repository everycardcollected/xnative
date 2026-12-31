// xn_look_detail.h: the game's object distance never goes back to full for a picture because another setting was handed over.
#include "xn_look_detail.h"
#include <math.h>
#include <stdio.h>
static int bad;
#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); bad++; } } while (0)
static float root, block, pending;
static XnLookDetail d;
static void look(uint32_t pct) { float to; if (!xnLookDetailIdle(&d, pct) && xnLookDetailStep(&d, pct, root, &to)) root = to; }
static void hand(uint32_t pct) { pending = xnLookDetailHand(&d, pct, block); }
static void apply(void) { block = root = pending; }
static bool near(float a, float b) { return fabsf(a - b) < 1e-5f; }
int main(void) {
  for (int k = 0; k < 2; k++) {
    const float own = k ? 0.75f : 1.0f;   // Series X, Series S
    d = (XnLookDetail){0}; root = block = own;
    look(100); CHECK(root == own && d.put == 0);
    hand(100); apply(); CHECK(root == own);   // nothing lowered: the game's own value, bit for bit
    look(100); CHECK(root == own);
    // down by one percent a picture, a setting handed over every eighth, applied before or after our next look
    uint32_t p = 100;
    for (int f = 0; p > 55; f++) {
      const float was = root;
      if (f % 8 == 0) hand(p);
      if (f % 16 == 0) apply();
      CHECK(root <= was + 0.011f);
      p--; look(p); CHECK(near(root, own * (float)p / 100));
      if (f % 16 == 8) { apply(); CHECK(near(root, own * (float)(p + 1) / 100)); look(p); CHECK(near(root, own * (float)p / 100)); }
    }
    for (int f = 0; f < 10; f++) { hand(p); apply(); CHECK(near(root, own * 0.55f)); look(p); CHECK(near(root, own * 0.55f)); }
    // up again; the last block came before the end, and one is applied when we are at full already
    while (p < 98) { p++; look(p); }
    hand(p); p = 100; look(p); CHECK(root == own);
    apply(); CHECK(near(root, own * 0.98f)); look(p); CHECK(root == own);
    hand(100); apply(); CHECK(root == own && block == own);
    // the game sets a value of its own, by its settings or by the root alone
    pending = 0.5f; apply(); look(100); CHECK(root == 0.5f); look(60); CHECK(near(root, 0.3f));
    hand(60); apply(); CHECK(near(root, 0.3f)); look(100); CHECK(root == 0.5f);
    look(10); CHECK(near(root, 0.15f));   // never below 30 percent
  }
  puts(bad ? "test_xn_look_detail: FAILED" : "test_xn_look_detail: all good");
  return bad != 0;
}
