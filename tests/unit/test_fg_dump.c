// CPU test of src/exec/exec_fg_dump.h: half floats and the pixel formats.
#include <stdio.h>
#include "exec_fg_dump.h"

static int g_fail = 0, g_checks = 0;
#define CHECK(cond, ...) do { ++g_checks; if (!(cond)) { ++g_fail; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
  printf(__VA_ARGS__); printf("\n"); } } while (0)

static void test_half_and_formats(void) {
  CHECK(xn_half_to_float(0x3c00) == 1.0f && xn_half_to_float(0xc000) == -2.0f && xn_half_to_float(0x0000) == 0.0f,
        "half normals");
  CHECK(xn_half_to_float(0x0001) == 5.9604644775390625e-8f && xn_half_to_float(0x7bff) == 65504.0f, "half edges");
  CHECK(xn_half_to_float(0x8001) == -0x1p-24f && xn_half_to_float(0x03ff) == 1023 * 0x1p-24f, "half subnormals");
  CHECK(isinf(xn_half_to_float(0x7c00)) && isnan(xn_half_to_float(0x7e00)), "half inf / nan");
  const uint8_t bgra[4] = {10, 20, 30, 255};
  float c[3];
  xn_fgd_rgb_at(bgra, XN_FGD_BGRA8, c);
  CHECK(c[0] == 30 / 255.0f && c[2] == 10 / 255.0f, "BGRA8 channel order");
  uint32_t v = 1023u | (512u << 10) | (0u << 20) | (3u << 30);
  uint8_t px[4]; memcpy(px, &v, 4);
  xn_fgd_rgb_at(px, XN_FGD_RGB10A2, c);
  CHECK(c[0] == 1.0f && fabsf(c[1] - 512 / 1023.0f) < 1e-7f && c[2] == 0.0f, "RGB10A2");
  const uint16_t hpx[4] = {0x3c00, 0x3800, 0x7e00, 0x3c00};
  xn_fgd_rgb_at((const uint8_t *)hpx, XN_FGD_RGBA16F, c);
  CHECK(c[0] == 1.0f && c[1] == 0.5f && isnan(c[2]), "RGBA16F");
}

int main(void) {
  test_half_and_formats();
  printf("test_fg_dump: %d checks, %d failures\n", g_checks, g_fail);
  return g_fail ? 1 : 0;
}
