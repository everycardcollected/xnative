// exec_anr.h: ANR (Apex Neural Rendering FG V.B20) as the second kind of frame generation (FRAME_GEN 2, xn_picture.h). The Metal host is
// the MIT code in data/fsr4/src/anr, compiled in with XNATIVE_BUILD_FSR4=1. The network's licence is unknown, so it is not in this
// repository and must not be passed on; tools/anr_data.sh puts it in data/anr. Without the code or the folder the choice does nothing.
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct {
  void *device, *command_buffer, *fence;        // id<MTL4CommandBuffer> without an open encoder; the fence is waited for and updated
  const void *owner;                            // whose history: one per executor
  void *color, *depth, *motion, *output;        // BGRA8 (display values), R32Float, RG16Float, BGRA8
  uint32_t in_w, in_h, out_w, out_h;            // depth and motion; colour and output
  float mv_x, mv_y, near_plane, far_plane, dt, fov;
  int depth_reversed, reset;
} XnAnrFrame;
int xnAnrSetup(void);                           // at the start of the program, before other threads: sets what the code reads from the environment. 0: not here
int xnAnrPrepare(void *device, const void *owner, uint32_t in_w, uint32_t in_h, uint32_t out_w, uint32_t out_h);   // loads the network, waits for the GPU: not on the exec thread
int xnAnrEncode(const XnAnrFrame *);            // 1: output holds the picture between the last colour and this one. 2: history begun, output untouched. 0: refused, nothing usable
void xnAnrForget(void *device, const void *owner);   // after the GPU is done
#ifdef __cplusplus
}
#endif
