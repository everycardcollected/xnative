// The judge of src/exec/exec_flash_watch.h for saved pictures: built and called by flash.py.
#include <stdlib.h>
#include "exec_flash_watch.h"
uint32_t flash_size(void) { return sizeof(FwPic); }
// rgb: n pictures of 180x320x3, f3d their numbers, z NULL or n x 44 x 79. out: n x 3 (cells, length, 3D picture), marks: n x 44 x 79. The entry of picture i is the run that ENDS right before it.
void flash_run(const uint8_t *rgb, const uint64_t *f3d, const float *z, uint32_t n, uint32_t novel, uint32_t same, uint32_t *out, uint8_t *marks) {
  FwPic *p = malloc(sizeof(FwPic) * kFwHold); const FwPic *g[kFwHold]; uint32_t held = 0; if (!p) abort();
  for (uint32_t i = 0; i < n; i++) {
    FwPic *w = &p[i % kFwHold]; const uint8_t *s = rgb + (size_t)i * kFwH * kFwW * 3;
    for (int y = 0; y < kFwH; y++) for (int x = 0; x < kFwW; x++) for (int k = 0; k < 3; k++) w->c[k][y][x] = s[(y * kFwW + x) * 3 + k];
    w->f3d = f3d[i]; w->has_z = z != NULL; w->has_m = 0; if (z) memcpy(w->z, z + (size_t)i * kFwCy * kFwCx, sizeof w->z);
    if (held < kFwHold) held++;
    for (uint32_t k = 0; k < held; k++) g[k] = &p[(i + 1 + kFwHold - held + k) % kFwHold];
    uint32_t len; const uint32_t c = fw_judge(g, held, (FwRule){novel, same}, &len, (uint8_t (*)[kFwCx])(marks + (size_t)i * kFwCy * kFwCx));
    out[i * 3] = c; out[i * 3 + 1] = len; out[i * 3 + 2] = (uint32_t)(f3d[i] - len);
  }
  free(p);
}
// small.bin of a game with XNATIVE_FLASH_KEEP: whole FwPic, as the game judged them.
void flash_small(const uint8_t *file, uint32_t n, uint32_t novel, uint32_t same, uint32_t *out, uint8_t *marks) {
  const FwPic *const p = (const FwPic *)(const void *)file, *g[kFwHold];
  for (uint32_t i = 0; i < n; i++) {
    const uint32_t held = i + 1 < kFwHold ? i + 1 : kFwHold; uint32_t len;
    for (uint32_t k = 0; k < held; k++) g[k] = &p[i + 1 - held + k];
    const uint32_t c = fw_judge(g, held, (FwRule){novel, same}, &len, (uint8_t (*)[kFwCx])(marks + (size_t)i * kFwCy * kFwCx));
    out[i * 3] = c; out[i * 3 + 1] = len; out[i * 3 + 2] = (uint32_t)(p[i].f3d - len);
  }
}
