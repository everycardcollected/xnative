// Internal resolution scaling and MetalFX upscaling config: presets, environment, flags, derived sizes. No GPU calls.
#include "xnative_scale.h"
#include "exec.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int eq_ci(const char *a, const char *b) {
  if (!a || !b) return 0;
  while (*a && *b) {
    if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
    a++;
    b++;
  }
  return *a == '\0' && *b == '\0';
}

static int parse_bool_str(const char *s, int *out) {
  if (!s || !*s || !out) return 0;
  if (eq_ci(s, "1") || eq_ci(s, "true") || eq_ci(s, "yes") || eq_ci(s, "on")) {
    *out = 1;
    return 1;
  }
  if (eq_ci(s, "0") || eq_ci(s, "false") || eq_ci(s, "no") || eq_ci(s, "off")) {
    *out = 0;
    return 1;
  }
  return 0;
}

static uint32_t clamp_even_dim(uint32_t v, uint32_t lo, uint32_t hi) {
  if (v < lo) v = lo;
  if (v > hi) v = hi;
  v &= ~1u;
  if (v < lo) v = (lo + 1u) & ~1u;
  return v;
}

XnScaleConfig xnScaleDefault(void) {
  XnScaleConfig cfg;
  memset(&cfg, 0, sizeof cfg);
  cfg.render_scale = 1.0f;
  cfg.metalfx_present = -1;
  cfg.metalfx_spatial = -1;
  cfg.frame_gen = -1;
  return cfg;
}

int xnScaleParseDisplayRes(XnScaleConfig *cfg, const char *spec) {
  if (!cfg || !spec || !*spec) return 0;
  uint32_t w = 0, h = 0;
  if (eq_ci(spec, "720p") || eq_ci(spec, "hd")) {
    w = 1280u; h = 720u;
  } else if (eq_ci(spec, "900p")) {
    w = 1600u; h = 900u;
  } else if (eq_ci(spec, "1080p") || eq_ci(spec, "fhd")) {
    w = 1920u; h = 1080u;
  } else if (eq_ci(spec, "1440p") || eq_ci(spec, "qhd")) {
    w = 2560u; h = 1440u;
  } else if (eq_ci(spec, "4k") || eq_ci(spec, "2160p") || eq_ci(spec, "uhd")) {
    w = 3840u; h = 2160u;
  } else if (eq_ci(spec, "native") || eq_ci(spec, "off") || eq_ci(spec, "default")) {
    cfg->display_res_set = 0;
    cfg->display_w = 0;
    cfg->display_h = 0;
    return 1;
  } else {
    char *end1 = NULL, *end2 = NULL;
    unsigned long pw = strtoul(spec, &end1, 10);
    if (!end1 || (*end1 != 'x' && *end1 != 'X' && *end1 != ',')) return 0;
    unsigned long ph = strtoul(end1 + 1, &end2, 10);
    if (!end2 || *end2 != '\0' || pw == 0 || ph == 0) return 0;
    if (pw > 16384ul) pw = 16384ul;
    if (ph > 16384ul) ph = 16384ul;
    w = clamp_even_dim((uint32_t)pw, XN_SCALE_MIN_DISP_W, XN_SCALE_MAX_DISP_W);
    h = clamp_even_dim((uint32_t)ph, XN_SCALE_MIN_DISP_H, XN_SCALE_MAX_DISP_H);
  }
  cfg->display_res_set = 1;
  cfg->display_w = w;
  cfg->display_h = h;
  return 1;
}

int xnScaleParseRenderScale(XnScaleConfig *cfg, const char *spec) {
  if (!cfg || !spec || !*spec) return 0;
  if (eq_ci(spec, "native") || eq_ci(spec, "off") || eq_ci(spec, "default")) {
    cfg->render_scale = 1.0f;
    cfg->render_scale_set = 0;
    return 1;
  }
  char *end = NULL;
  double v = strtod(spec, &end);
  if (!end || end == spec || !isfinite(v)) return 0;
  if (*end == '%') {
    v *= 0.01;
    end++;
  }
  if (*end != '\0' || v <= 0.0) return 0;
  if (v >= 0.9999) {
    cfg->render_scale = 1.0f;
    cfg->render_scale_set = 0;
    return 1;
  }
  if (v < (double)XN_SCALE_MIN_FACTOR) v = (double)XN_SCALE_MIN_FACTOR;
  cfg->render_scale = (float)v;
  cfg->render_scale_set = 1;
  return 1;
}

int xnScaleParsePreset(XnScaleConfig *cfg, const char *mode) {
  if (!cfg || !mode || !*mode) return 0;
  if (eq_ci(mode, "native") || eq_ci(mode, "off") || eq_ci(mode, "default") || eq_ci(mode, "none")) {
    *cfg = xnScaleDefault();
    return 1;
  }
  if (eq_ci(mode, "quality")) {
    cfg->render_scale = 2.0f / 3.0f;
    cfg->render_scale_set = 1;
    snprintf(cfg->preset, sizeof cfg->preset, "quality");
    return 1;
  }
  if (eq_ci(mode, "balanced")) {
    cfg->render_scale = 7.0f / 12.0f;
    cfg->render_scale_set = 1;
    snprintf(cfg->preset, sizeof cfg->preset, "balanced");
    return 1;
  }
  if (eq_ci(mode, "performance") || eq_ci(mode, "perf")) {
    cfg->render_scale = 0.5f;
    cfg->render_scale_set = 1;
    snprintf(cfg->preset, sizeof cfg->preset, "performance");
    return 1;
  }
  if (eq_ci(mode, "economy")) {   // at 1440p the drawing size 1080p has with "balanced" (1120x624)
    cfg->render_scale = 7.0f / 16.0f;
    cfg->render_scale_set = 1;
    snprintf(cfg->preset, sizeof cfg->preset, "economy");
    return 1;
  }
  if (eq_ci(mode, "ultra-performance") || eq_ci(mode, "ultra_performance") || eq_ci(mode, "ultra")) {
    cfg->render_scale = 1.0f / 3.0f;
    cfg->render_scale_set = 1;
    snprintf(cfg->preset, sizeof cfg->preset, "ultra-performance");
    return 1;
  }
  if (eq_ci(mode, "720p") || eq_ci(mode, "900p") || eq_ci(mode, "1080p") ||
      eq_ci(mode, "1440p") || eq_ci(mode, "4k") || eq_ci(mode, "2160p")) {
    if (!xnScaleParseDisplayRes(cfg, mode)) return 0;
    snprintf(cfg->preset, sizeof cfg->preset, "%s", mode);
    return 1;
  }
  return 0;
}

int xnScaleParseFsr4Mode(XnScaleConfig *cfg, const char *mode) {
  if (!cfg || !mode || !*mode) return 0;
  if (strcmp(mode, "lite-rg") == 0) cfg->fsr4 = XN_FSR4_LITE_RG;
  else if (strcmp(mode, "lite") == 0) cfg->fsr4 = XN_FSR4_LITE;
  else if (strcmp(mode, "full-rg") == 0) cfg->fsr4 = XN_FSR4_FULL_RG;
  else if (strcmp(mode, "full") == 0) cfg->fsr4 = XN_FSR4_FULL;
  else return 0;
  return 1;
}

const char *xnScaleFsr4ModeName(XnFsr4Mode mode) {
  switch (mode) {
    case XN_FSR4_LITE_RG: return "lite-rg";
    case XN_FSR4_LITE:    return "lite";
    case XN_FSR4_FULL_RG: return "full-rg";
    case XN_FSR4_FULL:    return "full";
    case XN_FSR4_OFF:
    default:              return "off";
  }
}

int xnScaleFsr4ExecMode(const XnScaleConfig *cfg) {
  if (!cfg) return EXEC_FSR4_MODE_LITE_RG;
  switch (cfg->fsr4) {
    case XN_FSR4_LITE:    return EXEC_FSR4_MODE_LITE;
    case XN_FSR4_LITE_RG: return EXEC_FSR4_MODE_LITE_RG;
    case XN_FSR4_FULL:    return EXEC_FSR4_MODE_FULL;
    case XN_FSR4_FULL_RG: return EXEC_FSR4_MODE_FULL_RG;
    case XN_FSR4_OFF:
    default:              return EXEC_FSR4_MODE_LITE_RG;
  }
}

void xnScaleLoadEnv(XnScaleConfig *cfg) {
  if (!cfg) return;
  const char *ev = NULL;
  ev = getenv("XNATIVE_PERF_MODE");
  if (ev && *ev) xnScaleParsePreset(cfg, ev);

  ev = getenv("XNATIVE_RENDER_SCALE");
  if (ev && *ev) xnScaleParseRenderScale(cfg, ev);

  ev = getenv("XNATIVE_METALFX_PRESENT");
  if (ev && *ev) {
    int b = 0;
    if (parse_bool_str(ev, &b)) cfg->metalfx_present = b;
  }

  ev = getenv("XNATIVE_METALFX_SPATIAL");
  if (ev && *ev) {
    int b = 0;
    if (parse_bool_str(ev, &b)) cfg->metalfx_spatial = b;
  }

  ev = getenv("XNATIVE_FSR4_PIXEL_FIX");
  if (ev && *ev) {
    int b = 0;
    if (parse_bool_str(ev, &b)) cfg->fsr4_pixel_fix = b;
  }

}

int xnScaleApplyArg(XnScaleConfig *cfg, int argc, char **argv, int *idx) {
  if (!cfg || !argv || !idx || *idx >= argc) return 0;
  const char *arg = argv[*idx];
  if (!arg) return 0;

  if (strcmp(arg, "--perf-mode") == 0 && *idx + 1 < argc) {
    xnScaleParsePreset(cfg, argv[++(*idx)]);
    return 1;
  }
  if (strcmp(arg, "--display-res") == 0 && *idx + 1 < argc) {
    xnScaleParseDisplayRes(cfg, argv[++(*idx)]);
    return 1;
  }
  if (strcmp(arg, "--render-scale") == 0 && *idx + 1 < argc) {
    xnScaleParseRenderScale(cfg, argv[++(*idx)]);
    return 1;
  }
  if (strcmp(arg, "--fsr4") == 0) {
    if (!cfg->fsr4) cfg->fsr4 = XN_FSR4_LITE_RG;
    return 1;
  }
  if (strcmp(arg, "--fsr4-mode") == 0 && *idx + 1 < argc) {
    if (!xnScaleParseFsr4Mode(cfg, argv[*idx + 1])) return 0;
    ++*idx;
    return 1;
  }
  if (strcmp(arg, "--fsr4-root") == 0 && *idx + 1 < argc &&
      argv[*idx + 1][0] && argv[*idx + 1][0] != '-') {
    cfg->fsr4_root = argv[++*idx];
    return 1;
  }
  if (strcmp(arg, "--metalfx-present") == 0) {
    cfg->metalfx_present = 1;
    return 1;
  }
  if (strcmp(arg, "--no-metalfx-present") == 0) {
    cfg->metalfx_present = 0;
    return 1;
  }
  if (strcmp(arg, "--metalfx-spatial") == 0) {
    cfg->metalfx_spatial = 1;
    return 1;
  }
  if (strcmp(arg, "--no-metalfx-spatial") == 0) {
    cfg->metalfx_spatial = 0;
    return 1;
  }
  if (strcmp(arg, "--frame-gen") == 0 || strcmp(arg, "--frame-interp") == 0) {
    cfg->frame_gen = 1;
    return 1;
  }
  if (strcmp(arg, "--no-frame-gen") == 0 || strcmp(arg, "--no-frame-interp") == 0) {
    cfg->frame_gen = 0;
    return 1;
  }
  return 0;
}

static int spatial_present_preset(const XnScaleConfig *cfg) {
  return eq_ci(cfg->preset, "balanced") || eq_ci(cfg->preset, "performance");
}

float xnScaleSceneBias(const XnScaleConfig *cfg) {
  if (!cfg || !cfg->render_scale_set ||
      !(cfg->render_scale > 0.0f && cfg->render_scale < 1.0f)) return 0.0f;
  // AMD's mip bias for FSR is log2(render / display) - 1: the frames it gathers hold one level more than each of them.
  return log2f(fmaxf(0.5f, cfg->render_scale)) - (cfg->fsr4 ? 1.0f : 0.0f);
}

uint32_t xnScaleConfigurePlanes(XnScaleConfig *cfg, uint32_t console_mode) {
  if (!cfg || console_mode != 0x64u) return 0;
  // Balanced targets a 1080p scene with a separate 4K HUD (the game's Series X UI
  // draws at 4K coordinates on t1). Respect explicit displays, including 4K (one plane), and the
  // other presets' FG default.
  if (!cfg->display_res_set) {
    if (cfg->fsr4 && !cfg->render_scale_set && !cfg->preset[0])
      xnScaleParsePreset(cfg, "balanced");
    if (cfg->fsr4 || eq_ci(cfg->preset, "balanced"))
      xnScaleParseDisplayRes(cfg, "1080p");
    else if (cfg->frame_gen > 0) xnScaleParseDisplayRes(cfg, "1440p");
  }
  if (!cfg->display_res_set) return 0;

  // Committed RT charges in 64 KiB units, including metadata: 0x201 for the
  // 4K UI (82/96 MiB in all). Round the sum of both pairs up to 2 MiB so
  // neither the allocator nor the guest's <2 MiB slack check trips.
  uint32_t scene;
  if (cfg->display_w == 1920 && cfg->display_h == 1080) scene = 0x88;
  else if (cfg->display_w == 2560 && cfg->display_h == 1440) scene = 0xf1;
  else return 0;

  const uint32_t ui = 0x201u;

  if (!cfg->render_scale_set) xnScaleParsePreset(cfg, "quality");
  // Both upscalers scale the scene before the independent UI is composited. FSR 4 (4.1.2 + RCAS) already outputs display_res cleanly, so
  // metalfx_present is 0 by default unless asked for (--metalfx-present / env).
  if (cfg->metalfx_present < 0 && cfg->metalfx_spatial <= 0)
    cfg->metalfx_present = cfg->fsr4 ? 0 : spatial_present_preset(cfg);
  return ((2u * (scene + ui) + 31u) / 32u) * 2u;
}

void xnScaleFinalize(XnScaleConfig *cfg) {
  if (!cfg) return;
  if (cfg->render_scale_set) {
    if (!isfinite(cfg->render_scale) || cfg->render_scale >= 0.9999f) {
      cfg->render_scale = 1.0f;
      cfg->render_scale_set = 0;
    } else if (cfg->render_scale < XN_SCALE_MIN_FACTOR) {
      cfg->render_scale = XN_SCALE_MIN_FACTOR;
    }
  } else {
    cfg->render_scale = 1.0f;
  }

  if (cfg->display_res_set) {
    if (cfg->display_w == 0 || cfg->display_h == 0) {
      cfg->display_res_set = 0;
      cfg->display_w = 0;
      cfg->display_h = 0;
    } else {
      cfg->display_w = clamp_even_dim(cfg->display_w, XN_SCALE_MIN_DISP_W, XN_SCALE_MAX_DISP_W);
      cfg->display_h = clamp_even_dim(cfg->display_h, XN_SCALE_MIN_DISP_H, XN_SCALE_MAX_DISP_H);
    }
  }

  if (cfg->metalfx_spatial < 0 || cfg->fsr4) cfg->metalfx_spatial = 0;
  if (cfg->fsr4 != XN_FSR4_LITE) cfg->fsr4_pixel_fix = 0;
  if (cfg->frame_gen < 0) cfg->frame_gen = 0;
  if (cfg->metalfx_present < 0) {
    if (cfg->fsr4) {
      cfg->metalfx_present = 0;
    } else if (cfg->metalfx_spatial > 0 || spatial_present_preset(cfg)) {
      cfg->metalfx_present = 1;
    } else if (cfg->display_res_set &&
               (cfg->display_w < XN_SCALE_MAX_DISP_W || cfg->display_h < XN_SCALE_MAX_DISP_H)) {
      cfg->metalfx_present = 1;
    } else {
      cfg->metalfx_present = 0;
    }
  }

  cfg->active = (cfg->render_scale_set || cfg->display_res_set ||
                 cfg->metalfx_present > 0 || cfg->metalfx_spatial > 0 ||
                 cfg->frame_gen > 0 || cfg->fsr4) ? 1 : 0;
}

uint32_t xnScaleRoundDim(uint32_t base, float scale, uint32_t align) {
  if (base == 0) return 0;
  if (!isfinite(scale) || scale >= 0.9999f) return base;
  if (scale < XN_SCALE_MIN_FACTOR) scale = XN_SCALE_MIN_FACTOR;
  uint32_t raw = (uint32_t)((double)base * (double)scale + 0.5);
  if (align > 1u) {
    raw = ((raw + align / 2u) / align) * align;
  }
  uint32_t floor3 = (uint32_t)ceil((double)base / 3.0 - 1e-6);
  if (raw < floor3) raw = align > 1u ? ((floor3 + align - 1u) / align) * align : floor3;
  uint32_t min_d = base < XN_SCALE_MIN_DIM ? base : XN_SCALE_MIN_DIM;
  if (raw < min_d) raw = min_d;
  if (raw > base) raw = base;
  return raw;
}

float xnScaleFfxRatio(const XnScaleConfig *cfg) {
  if (!cfg || !cfg->render_scale_set) return 1.0f;
  float s = cfg->render_scale;
  if (!isfinite(s) || s >= 0.9999f) return 1.0f;
  if (s < XN_SCALE_MIN_FACTOR) s = XN_SCALE_MIN_FACTOR;
  float r = 1.0f / s;
  if (r < 1.0f) r = 1.0f;
  if (r > 3.0f) r = 3.0f;
  return r;
}

void xnScaleRenderDims(const XnScaleConfig *cfg, uint32_t dw, uint32_t dh,
                       uint32_t *out_w, uint32_t *out_h) {
  uint32_t rw = dw, rh = dh;
  if (cfg && cfg->render_scale_set) {
    rw = xnScaleRoundDim(dw, cfg->render_scale, XN_SCALE_ALIGN);
    rh = xnScaleRoundDim(dh, cfg->render_scale, XN_SCALE_ALIGN);
  }
  if (out_w) *out_w = rw;
  if (out_h) *out_h = rh;
}

void xnScaleDisplayDims(const XnScaleConfig *cfg, uint32_t *out_w, uint32_t *out_h) {
  if (!cfg || !cfg->display_res_set) return;
  if (out_w) *out_w = cfg->display_w;
  if (out_h) *out_h = cfg->display_h;
}

uint32_t xnScaleDisplayModes(const XnScaleConfig *cfg,
                             uint32_t *out_w, uint32_t *out_h, uint32_t cap) {
  if (!out_w || !out_h || cap == 0) return 0;
  if (!cfg || !cfg->display_res_set) {
    static const uint32_t def_w[3] = {1280u, 1920u, 3840u};
    static const uint32_t def_h[3] = {720u, 1080u, 2160u};
    uint32_t n = cap < 3u ? cap : 3u;
    for (uint32_t i = 0; i < n; i++) {
      out_w[i] = def_w[i];
      out_h[i] = def_h[i];
    }
    return n;
  }

  static const uint32_t std_w[4] = {1280u, 1600u, 1920u, 2560u};
  static const uint32_t std_h[4] = {720u, 900u, 1080u, 1440u};
  uint32_t dw = cfg->display_w, dh = cfg->display_h;
  uint32_t n = 0;
  for (uint32_t i = 0; i < 4u && n + 1u < cap; i++) {
    if (std_w[i] <= dw && std_h[i] <= dh && !(std_w[i] == dw && std_h[i] == dh)) {
      out_w[n] = std_w[i];
      out_h[n] = std_h[i];
      n++;
    }
  }
  out_w[n] = dw;
  out_h[n] = dh;
  return n + 1u;
}

uint32_t xnScaleExecFlags(const XnScaleConfig *cfg) {
  if (!cfg || !cfg->active) return 0u;
  uint32_t f = 0u;
  if (cfg->metalfx_present > 0) f |= EXEC_SCALE_METALFX_PRESENT;
  if (cfg->metalfx_spatial > 0) f |= EXEC_SCALE_METALFX_SPATIAL;
  if (cfg->frame_gen > 0) f |= EXEC_SCALE_FRAME_GEN;
  if (cfg->fsr4) f |= EXEC_SCALE_FSR4;
  return f;
}

int xnScaleFormatBanner(const XnScaleConfig *cfg, char *buf, size_t cap) {
  if (!buf || cap == 0) return 0;
  buf[0] = '\0';
  if (!cfg || !cfg->active) return 0;
  uint32_t dw = 3840u, dh = 2160u;
  xnScaleDisplayDims(cfg, &dw, &dh);
  char rs_part[80];
  if (cfg->render_scale_set) {
    uint32_t rw = dw, rh = dh;
    xnScaleRenderDims(cfg, dw, dh, &rw, &rh);
    snprintf(rs_part, sizeof rs_part, "render_scale=%.3f (ffx=%.2fx -> %ux%u)",
             cfg->render_scale, xnScaleFfxRatio(cfg), rw, rh);
  } else {
    snprintf(rs_part, sizeof rs_part, "render_scale=guest-default");
  }
  char fsr4_part[32] = "";
  if (cfg->fsr4) {
    snprintf(fsr4_part, sizeof fsr4_part, " fsr4=%s%s",
             xnScaleFsr4ModeName(cfg->fsr4),
             (cfg->fsr4 == XN_FSR4_LITE && cfg->fsr4_pixel_fix > 0) ? "(px2)" : "");
  }
  return snprintf(buf, cap,
                  "[SCALE] OPT-IN ACTIVE%s%s: display=%ux%u%s %s metalfx_present=%s metalfx_spatial=%s%s%s",
                  cfg->preset[0] ? " preset=" : "",
                  cfg->preset[0] ? cfg->preset : "",
                  dw, dh,
                  cfg->display_res_set ? " (override)" : " (native)",
                  rs_part,
                  cfg->metalfx_present > 0 ? "ON" : "OFF",
                  cfg->metalfx_spatial > 0 ? "ON" : "OFF",
                  cfg->frame_gen > 0 ? " frame_gen=ON" : "",
                  fsr4_part);
}
