// exec_redstone.h: AMD's frame generation with a neural network (FSR "Redstone", FidelityFX SDK 2.4.0) as the third kind of frame
// generation (FRAME_GEN 3, xn_picture.h). The network is AMD's; what runs it here is ours. Its steps and weights are not in this
// repository: tools/redstone/make.sh makes them from AMD's own file into data/redstone/live. Without that folder the choice does nothing.
// All steps go into the caller's command buffer.
#pragma once
#include <stdint.h>
typedef struct {
  void *command_buffer, *wait, *update;         // id<MTL4CommandBuffer> without an open encoder; fences to wait for and to update, each may be NULL
  void *color, *prev_color, *depth, *motion, *output;   // display values, both pictures of the pair; R32Float; RG16Float; written by the last step
  float mv_x, mv_y;                             // motion texture values -> pixels of that texture, previous minus current
  int depth_reversed, reset;                    // reset: only begins the history, output untouched
  int cam_valid;                                // the two below are the camera of this picture (column vectors, float4x4 by columns)
  float world_to_view[16], view_to_clip[16];
  double anchor[3];                             // the point world_to_view counts from (exec_fg_cam.h); it may move from picture to picture without a reset
} XnRedstoneFrame;
int xnRedstoneHere(uint32_t out_w, uint32_t out_h);   // the made data is there for this picture size
void *xnRedstoneCreate(void *device, uint32_t out_w, uint32_t out_h);   // loads everything, seconds: not on the exec thread. NULL: not available
void *xnRedstoneCreateNet(void *device, uint32_t out_w, uint32_t out_h, uint32_t net_h);   // the network works at this height (720, 900, 1080, ...) and only the last step at the picture's; 0: all at the picture's
int xnRedstoneNetHere(uint32_t out_w, uint32_t out_h, uint32_t net_h);
int xnRedstoneEncode(void *, const XnRedstoneFrame *);   // 1: output will hold the picture between the two. 2: history begun. 0: refused, nothing encoded
void xnRedstoneFree(void *);                    // after the GPU is done
