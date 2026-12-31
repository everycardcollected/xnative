#include "exec_fsr4.h"
#include <stdio.h>

uint32_t g_xn_fsr4_history16 = 1;

XnFsr4 *xnFsr4Create(void *device, const char *root, int mode) {
  (void)device; (void)root; (void)mode;
  fprintf(stderr, "[FSR4] unavailable in this build, using MetalFX Temporal\n");
  return NULL;
}

int xnFsr4Prewarm(XnFsr4 *state, uint32_t rw, uint32_t rh, uint32_t uw, uint32_t uh) {
  (void)state; (void)rw; (void)rh; (void)uw; (void)uh;
  return 0;
}

int xnFsr4Encode(XnFsr4 *state, void *command_buffer, const XnFsr4Frame *frame) {
  (void)state; (void)command_buffer; (void)frame;
  return 0;
}

void xnFsr4Destroy(XnFsr4 *state) { (void)state; }
