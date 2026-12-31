// Internal resolution scaling and MetalFX upscaling config. Everything is off by default.
#ifndef XNATIVE_SCALE_H
#define XNATIVE_SCALE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Render scale bounds: 1/3..1.0 (matches MetalFX max 3.0x upscale ratio).
#define XN_SCALE_MIN_FACTOR (1.0f / 3.0f)
#define XN_SCALE_MIN_DIM    64u
#define XN_SCALE_MIN_DISP_W 320u
#define XN_SCALE_MIN_DISP_H 180u
#define XN_SCALE_MAX_DISP_W 3840u
#define XN_SCALE_MAX_DISP_H 2160u
#define XN_SCALE_ALIGN      16u

typedef enum {
  XN_FSR4_OFF = 0,
  XN_FSR4_LITE_RG = 1,
  XN_FSR4_LITE = 2,
  XN_FSR4_FULL_RG = 3,
  XN_FSR4_FULL = 4
} XnFsr4Mode;

typedef struct {
  int      active;           // 0 when 100% native default; 1 if any scaling option is enabled
  int      render_scale_set; // 1 if FFX/internal render scale override is active (< 1.0)
  float    render_scale;     // (1/3 .. 1.0]; 1.0 when unset
  int      display_res_set;  // 1 if reported DXGI/Win32 display resolution is overridden
  uint32_t display_w;        // 0 when unset; else overridden display width
  uint32_t display_h;        // 0 when unset; else overridden display height
  int      metalfx_present;  // -1 unset before finalize; 0 off, 1 on after finalize
  int      metalfx_spatial;  // -1 unset before finalize; 0 off, 1 on after finalize
  int      frame_gen;        // -1 unset before finalize; 0 off, 1 on (MetalFX 2x Frame Interpolation)
  XnFsr4Mode fsr4;           // explicit CLI selection, default off
  int      fsr4_pixel_fix;   // 1 if XNATIVE_FSR4_PIXEL_FIX=1 on lite full-grid mode; 0 otherwise
  const char *fsr4_root;     // borrowed argv string, NULL for compiled default
  char     preset[32];       // Preset label if set (empty otherwise)
} XnScaleConfig;

// Returns the default native (all-OFF) configuration.
XnScaleConfig xnScaleDefault(void);

// Parses environment variables:
//   XNATIVE_PERF_MODE, XNATIVE_RENDER_SCALE,
//   XNATIVE_METALFX_PRESENT, XNATIVE_METALFX_SPATIAL,
//   XNATIVE_FSR4_PIXEL_FIX
void xnScaleLoadEnv(XnScaleConfig *cfg);

// Parses one CLI flag at argv[*idx] (advancing *idx for flags with values).
// Supports: --perf-mode, --display-res, --render-scale,
//           --metalfx-present, --no-metalfx-present,
//           --metalfx-spatial, --no-metalfx-spatial,
//           --frame-gen / --frame-interp, --no-frame-gen / --no-frame-interp,
//           --fsr4, --fsr4-mode lite-rg|lite|full-rg|full, --fsr4-root <directory>
// Returns 1 if argv[*idx] was recognized, 0 otherwise.
int xnScaleApplyArg(XnScaleConfig *cfg, int argc, char **argv, int *idx);

// Individual parsers (exposed for unit testing & programmatic config).
// Return 1 on valid input, 0 on unrecognized/invalid input.
int xnScaleParsePreset(XnScaleConfig *cfg, const char *mode);
int xnScaleParseDisplayRes(XnScaleConfig *cfg, const char *spec);
int xnScaleParseRenderScale(XnScaleConfig *cfg, const char *spec);
int xnScaleParseFsr4Mode(XnScaleConfig *cfg, const char *mode);
const char *xnScaleFsr4ModeName(XnFsr4Mode mode);
int xnScaleFsr4ExecMode(const XnScaleConfig *cfg);

// Apply title-specific display defaults before xnScaleFinalize. Returns the native
// scene + UI double-buffer budget in MiB, or zero for the original guest path.
uint32_t xnScaleConfigurePlanes(XnScaleConfig *cfg, uint32_t console_mode);

// Clamps ranges, resolves auto-defaults (e.g. metalfx_present for <4K display res),
// and computes cfg->active. Must be called after LoadEnv / ApplyArg.
void xnScaleFinalize(XnScaleConfig *cfg);

// Rounds base * scale to nearest multiple of align (when align > 1), clamped to [min, base].
// When scale >= 0.9999f, returns base untouched.
uint32_t xnScaleRoundDim(uint32_t base, float scale, uint32_t align);

// Computes FFX upscale ratio (1.0 / render_scale, clamped to [1.0, 3.0]).
// Returns 1.0f if !cfg || !cfg->render_scale_set.
float xnScaleFfxRatio(const XnScaleConfig *cfg);
float xnScaleSceneBias(const XnScaleConfig *cfg);

// Computes 16-pixel-aligned internal render dimensions for a given display (dw, dh).
// Leaves *out_w = dw, *out_h = dh untouched if !cfg || !cfg->render_scale_set.
void xnScaleRenderDims(const XnScaleConfig *cfg, uint32_t dw, uint32_t dh,
                       uint32_t *out_w, uint32_t *out_h);

// Writes reported DXGI display dimensions into *out_w / *out_h.
// Leaves them untouched (caller's default 3840x2160) if !cfg || !cfg->display_res_set.
void xnScaleDisplayDims(const XnScaleConfig *cfg, uint32_t *out_w, uint32_t *out_h);

// Populates DXGI display mode list (ascending) capped at (display_w, display_h).
// Returns number of modes written (at most cap).
// When !cfg || !cfg->display_res_set, writes the default {1280x720, 1920x1080, 3840x2160}.
uint32_t xnScaleDisplayModes(const XnScaleConfig *cfg,
                             uint32_t *out_w, uint32_t *out_h, uint32_t cap);

// Maps selected upscaler and presentation options into EXEC_SCALE_* bitmask.
uint32_t xnScaleExecFlags(const XnScaleConfig *cfg);

// Formats a single-line "[SCALE] ..." startup summary banner when cfg->active != 0.
// Writes empty string and returns 0 when !cfg || !cfg->active.
int xnScaleFormatBanner(const XnScaleConfig *cfg, char *buf, size_t cap);

#ifdef __cplusplus
}
#endif

#endif
