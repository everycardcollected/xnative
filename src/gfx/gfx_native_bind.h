// The binding manager builds common layouts in the background and creates fallbacks on demand.
#ifndef XNATIVE_GFX_NATIVE_BIND_H
#define XNATIVE_GFX_NATIVE_BIND_H

#include "gfx_internal.h"
#include "../gpuc/v2/access2.h"

int  gfxNativeBindEnabled(void);
void gfxNbAttachDevice(GfxDevice *d);
void gfxLearnStart(void);   // gfx_pso.c, XNATIVE_LEARN_FACTS
void gfxNbStopDevice(GfxDevice *d);
void gfxNbAdoptClassPipe(GfxDevice *d, ExecHandle base, ExecHandle spec);
// The worker owns the stage buffers only if the job was queued.
typedef struct PsoClassDefer PsoClassDefer;
int gfxNbQueueClass(GfxDevice *d, ExecHandle base, PsoClassDefer *job);
ExecHandle gfxPsoBuildClass(GfxDevice *d, GfxPso *p, PsoClassDefer *job);
void gfxPsoFreeClass(PsoClassDefer *job);
void gfxNbRegisterPso(GfxDevice *d, ExecHandle bound_pipe, GfxPso *p, int want_rect);
void gfxNbUnregisterPso(GfxDevice *d, GfxPso *p);
// Every built PSO of d once, each pinned (gfxLifeDrop); free(*out).
uint32_t gfxNbPinPsos(GfxDevice *d, GfxPso ***out);
void gfxNbPrewarmFallback(GfxDevice *d, ExecHandle bound_pipe);

// Implemented in gfx_pso.c using the existing stage-cache & execPipelineEx builders:
ExecHandle gfxPsoBuildLegacyFallback(GfxDevice *d, GfxPso *p, int want_rect);
ExecHandle gfxPsoBuildSpecialized(GfxDevice *d, GfxPso *p, int want_rect,
                                  const VariantProof proof[2], uint32_t stage_mask);

#endif
