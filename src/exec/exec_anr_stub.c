#include "exec_anr.h"
int xnAnrSetup(void) { return 0; }
int xnAnrPrepare(void *device, const void *owner, uint32_t in_w, uint32_t in_h, uint32_t out_w, uint32_t out_h) {
  (void)device; (void)owner; (void)in_w; (void)in_h; (void)out_w; (void)out_h;
  return 0;
}
int xnAnrEncode(const XnAnrFrame *f) { (void)f; return 0; }
void xnAnrForget(void *device, const void *owner) { (void)device; (void)owner; }
