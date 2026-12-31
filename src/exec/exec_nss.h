// exec_nss.h: Arm's neural upscaler (NSS v1) as a choice of the UPSCALER switch (xn_picture.h). The code is src/nss (Apache 2.0). Its trained weights are Arm's, under
// the Arm AI Model Community License, and stay out of git: tools/nss_data.sh puts them and the built kernels in data/nss. Without that folder the choice does nothing.
#pragma once
#include "exec_fsr4.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct XnNss XnNss;
// Reads files, compiles and times kernel versions on a queue of its own: a few tenths of a second, never on the exec thread. dir NULL: data/nss. NULL when it can not work.
XnNss *xnNssCreate(void *device, const char *dir, uint32_t in_w, uint32_t in_h, uint32_t out_w, uint32_t out_h);
// Into an id<MTL4CommandBuffer> without an open encoder; every texture must be resident on its queue. 0: other sizes than it was made for, nothing encoded.
int xnNssEncode(XnNss *, void *command_buffer, const XnFsr4Frame *);
void xnNssDestroy(XnNss *);
#ifdef __cplusplus
}
#endif
