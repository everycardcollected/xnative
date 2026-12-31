#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Exec_fsr4.h: one ordered temporal stream per executor. Metal objects are borrowed for the encode. The caller supplies a retained Metal
// 3 (id<MTLCommandBuffer>) or Metal 4 (id<MTL4CommandBuffer>, begun with no active encoder) buffer and commits it.
typedef struct XnFsr4 XnFsr4;
typedef struct {
  void *color, *depth, *motion, *output;
  uint32_t in_w, in_h, out_w, out_h;
  float jitter_x, jitter_y, mv_x, mv_y, pre_exposure;
  int reset, depth_reversed;
} XnFsr4Frame;

// Matches EXEC_FSR4_MODE_* in include/exec.h (0 = lite, 1 = lite-rg).
typedef enum {
  XN_FSR4_CFG_LITE    = 0,
  XN_FSR4_CFG_LITE_RG = 1,
  XN_FSR4_CFG_FULL    = 2,
  XN_FSR4_CFG_FULL_RG = 3
} XnFsr4CfgMode;

XnFsr4 *xnFsr4Create(void *device, const char *root, int mode);
int xnFsr4Prewarm(XnFsr4 *, uint32_t rw, uint32_t rh, uint32_t uw, uint32_t uh);
int xnFsr4Encode(XnFsr4 *, void *command_buffer, const XnFsr4Frame *);
void xnFsr4Destroy(XnFsr4 *);
// The reduced grid keeps its last picture in 16 bits a channel (1, the default) or in 10 bits (0, how FSR 4 ships). Ten bits end at
// about 200 times the mean brightness, channel by channel: an orange street lamp comes out yellow-green. Any thread; the next picture follows.
extern uint32_t g_xn_fsr4_history16;

#ifdef __cplusplus
}
#endif
