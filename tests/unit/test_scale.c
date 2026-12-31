// The settings of the picture's scale and of MetalFX. CPU only. --neg plants a fault.
#include "xnative_scale.h"
#include "xnative_window.h"
#include "exec.h"
#include "exec_sampler.h"
#include "../../src/app/xn_keys_parse.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg, ...)                                                    \
  do {                                                                           \
    if (cond) {                                                                  \
      g_pass++;                                                                  \
    } else {                                                                     \
      g_fail++;                                                                  \
      fprintf(stderr, "[FAIL] %s:%d: " msg "\n", __FILE__, __LINE__,             \
              ##__VA_ARGS__);                                                    \
    }                                                                            \
  } while (0)

static void clear_scale_env(void) {
  unsetenv("XNATIVE_PERF_MODE");
  unsetenv("XNATIVE_RENDER_SCALE");
  unsetenv("XNATIVE_METALFX_PRESENT");
  unsetenv("XNATIVE_METALFX_SPATIAL");
  unsetenv("XNATIVE_FSR4_PIXEL_FIX");
}

static void test_default_untouched(void) {
  clear_scale_env();
  XnScaleConfig cfg = xnScaleDefault();
  xnScaleLoadEnv(&cfg);
  xnScaleFinalize(&cfg);

  CHECK(cfg.active == 0, "default must be inactive");
  CHECK(cfg.render_scale_set == 0, "default render_scale_set must be 0");
  CHECK(fabsf(cfg.render_scale - 1.0f) < 1e-6f, "default render_scale must be 1.0");
  CHECK(cfg.display_res_set == 0, "default display_res_set must be 0");
  CHECK(cfg.metalfx_present == 0, "default metalfx_present must be 0");
  CHECK(cfg.metalfx_spatial == 0, "default metalfx_spatial must be 0");
  CHECK(xnScaleExecFlags(&cfg) == 0u, "default exec flags must be 0");
  CHECK(fabsf(xnScaleFfxRatio(&cfg) - 1.0f) < 1e-6f, "default FFX ratio must be 1.0");

  uint32_t dw = 3840u, dh = 2160u;
  xnScaleDisplayDims(&cfg, &dw, &dh);
  CHECK(dw == 3840u && dh == 2160u, "default display dims untouched (got %ux%u)", dw, dh);

  uint32_t rw = 0, rh = 0;
  xnScaleRenderDims(&cfg, 3840u, 2160u, &rw, &rh);
  CHECK(rw == 3840u && rh == 2160u, "default render dims untouched (got %ux%u)", rw, rh);

  uint32_t mw[8] = {0}, mh[8] = {0};
  uint32_t nm = xnScaleDisplayModes(&cfg, mw, mh, 8u);
  CHECK(nm == 3u && mw[0] == 1280u && mh[0] == 720u &&
        mw[1] == 1920u && mh[1] == 1080u && mw[2] == 3840u && mh[2] == 2160u,
        "default mode list must remain {720p, 1080p, 4K}");

  char banner[256] = "dirty";
  int blen = xnScaleFormatBanner(&cfg, banner, sizeof banner);
  CHECK(blen == 0 && banner[0] == '\0', "default banner must be empty");
}

static void test_rounding_and_clamping(void) {
  CHECK(xnScaleRoundDim(3840u, 1.0f, 16u) == 3840u, "scale 1.0 untouched");
  CHECK(xnScaleRoundDim(2160u, 1.0f, 16u) == 2160u, "scale 1.0 untouched (h)");
  CHECK(xnScaleRoundDim(3840u, 2.0f / 3.0f, 16u) == 2560u, "4K * 2/3 w == 2560");
  CHECK(xnScaleRoundDim(2160u, 2.0f / 3.0f, 16u) == 1440u, "4K * 2/3 h == 1440");
  CHECK(xnScaleRoundDim(3840u, 0.5f, 16u) == 1920u, "4K * 0.5 w == 1920");
  CHECK(xnScaleRoundDim(2160u, 0.5f, 16u) == 1088u, "4K * 0.5 h == 1088 (16-aligned)");
  CHECK(xnScaleRoundDim(3840u, 0.75f, 16u) == 2880u, "4K * 0.75 w == 2880");
  CHECK(xnScaleRoundDim(2160u, 0.75f, 16u) == 1616u, "4K * 0.75 h == 1616 (16-aligned)");
  CHECK(xnScaleRoundDim(3840u, 1.0f / 3.0f, 16u) == 1280u, "4K * 1/3 w == 1280");
  CHECK(xnScaleRoundDim(2160u, 1.0f / 3.0f, 16u) == 720u, "4K * 1/3 h == 720");
  // Ultra performance (1/3) must never round below ceil(base/3), so that the ratio stays <= 3.0x
  uint32_t u2560 = xnScaleRoundDim(2560u, 1.0f / 3.0f, 16u);
  uint32_t u1440 = xnScaleRoundDim(1440u, 1.0f / 3.0f, 16u);
  uint32_t u1600 = xnScaleRoundDim(1600u, 1.0f / 3.0f, 16u);
  uint32_t u900  = xnScaleRoundDim(900u,  1.0f / 3.0f, 16u);
  CHECK(u2560 == 864u && (u2560 % 16u) == 0u && (double)2560u / (double)u2560 <= 3.0,
        "2560 ultra-perf -> 864 (<=3.0x), got %u", u2560);
  CHECK(u1440 == 480u && (u1440 % 16u) == 0u && (double)1440u / (double)u1440 <= 3.0,
        "1440 ultra-perf -> 480 (<=3.0x), got %u", u1440);
  CHECK(u1600 == 544u && (u1600 % 16u) == 0u && (double)1600u / (double)u1600 <= 3.0,
        "1600 ultra-perf -> 544 (<=3.0x), got %u", u1600);
  CHECK(u900 == 304u && (u900 % 16u) == 0u && (double)900u / (double)u900 <= 3.0,
        "900 ultra-perf -> 304 (<=3.0x), got %u", u900);
  // Extreme low scale clamps to 1/3
  CHECK(xnScaleRoundDim(3840u, 0.05f, 16u) == 1280u, "scale < 1/3 clamps to 1/3");
  // Small base clamps to min dim 64 (or base if base < 64)
  CHECK(xnScaleRoundDim(128u, 0.35f, 16u) == 64u, "small dim clamps to 64");
  CHECK(xnScaleRoundDim(32u, 0.5f, 16u) == 32u, "sub-64 dim clamps to base");
}

static void test_presets_and_modes(void) {
  // Quality / Balanced / Performance / Ultra-Performance keep 4K display, scale FFX
  struct { const char *name; float exp_ratio; uint32_t exp_w, exp_h; } qcases[] = {
    {"quality",           1.5f, 2560u, 1440u},
    {"balanced",          12.f / 7.f, 2240u, 1264u},
    {"performance",       2.0f, 1920u, 1088u},
    {"economy",           16.f / 7.f, 1680u, 944u},
    {"ultra-performance", 3.0f, 1280u, 720u},
  };
  for (size_t i = 0; i < sizeof qcases / sizeof *qcases; i++) {
    XnScaleConfig cfg = xnScaleDefault();
    CHECK(xnScaleParsePreset(&cfg, qcases[i].name) == 1, "parse preset %s", qcases[i].name);
    xnScaleFinalize(&cfg);
    CHECK(cfg.active == 1 && cfg.render_scale_set == 1 && cfg.display_res_set == 0,
          "preset %s state", qcases[i].name);
    CHECK(fabsf(xnScaleFfxRatio(&cfg) - qcases[i].exp_ratio) < 0.01f,
          "preset %s ratio=%.3f exp=%.3f", qcases[i].name, xnScaleFfxRatio(&cfg), qcases[i].exp_ratio);
    uint32_t rw = 0, rh = 0;
    xnScaleRenderDims(&cfg, 3840u, 2160u, &rw, &rh);
    CHECK(rw == qcases[i].exp_w && rh == qcases[i].exp_h,
          "preset %s dims=%ux%u exp=%ux%u", qcases[i].name, rw, rh, qcases[i].exp_w, qcases[i].exp_h);
    CHECK((rw % 16u) == 0u && (rh % 16u) == 0u, "preset %s 16-aligned", qcases[i].name);
  }

  // Display presets 720p / 900p / 1080p / 1440p auto-enable MetalFX spatial present
  struct { const char *name; uint32_t w, h, nmodes; } dcases[] = {
    {"720p",  1280u, 720u,  1u},
    {"900p",  1600u, 900u,  2u},
    {"1080p", 1920u, 1080u, 3u},
    {"1440p", 2560u, 1440u, 4u},
  };
  for (size_t i = 0; i < sizeof dcases / sizeof *dcases; i++) {
    XnScaleConfig cfg = xnScaleDefault();
    CHECK(xnScaleParsePreset(&cfg, dcases[i].name) == 1, "parse display preset %s", dcases[i].name);
    xnScaleFinalize(&cfg);
    CHECK(cfg.active == 1 && cfg.display_res_set == 1 && cfg.render_scale_set == 0,
          "display preset %s state", dcases[i].name);
    CHECK(cfg.metalfx_present == 1, "display preset %s auto-enables metalfx_present", dcases[i].name);
    CHECK((xnScaleExecFlags(&cfg) & EXEC_SCALE_METALFX_PRESENT) != 0u,
          "display preset %s exec flag", dcases[i].name);
    uint32_t dw = 3840u, dh = 2160u;
    xnScaleDisplayDims(&cfg, &dw, &dh);
    CHECK(dw == dcases[i].w && dh == dcases[i].h, "display preset %s dims", dcases[i].name);
    uint32_t mw[8] = {0}, mh[8] = {0};
    uint32_t nm = xnScaleDisplayModes(&cfg, mw, mh, 8u);
    CHECK(nm == dcases[i].nmodes && mw[nm - 1] == dcases[i].w && mh[nm - 1] == dcases[i].h,
          "display preset %s modes=%u top=%ux%u", dcases[i].name, nm, mw[nm - 1], mh[nm - 1]);
  }
}

static void test_env_and_cli_precedence(void) {
  clear_scale_env();
  setenv("XNATIVE_PERF_MODE", "720p", 1);
  setenv("XNATIVE_RENDER_SCALE", "0.75", 1);
  XnScaleConfig cfg = xnScaleDefault();
  xnScaleLoadEnv(&cfg);
  char *argv[] = {"xnative_run", "--display-res", "1600x900", "--no-metalfx-present", "--render-scale", "1.0"};
  int argc = (int)(sizeof argv / sizeof *argv);
  for (int i = 1; i < argc; i++) {
    CHECK(xnScaleApplyArg(&cfg, argc, argv, &i) == 1, "CLI arg %s recognized", argv[i]);
  }
  xnScaleFinalize(&cfg);
  CHECK(cfg.active == 1, "display-res still active");
  CHECK(cfg.display_res_set == 1 && cfg.display_w == 1600u && cfg.display_h == 900u,
        "CLI --display-res overrides env preset");
  CHECK(cfg.metalfx_present == 0, "CLI --no-metalfx-present overrides auto-present");
  CHECK(cfg.render_scale_set == 0 && fabsf(cfg.render_scale - 1.0f) < 1e-6f,
        "CLI --render-scale 1.0 disables render_scale");

  // MetalFX spatial flag enables both EXEC_SCALE_METALFX_SPATIAL and auto EXEC_SCALE_METALFX_PRESENT
  clear_scale_env();
  setenv("XNATIVE_METALFX_SPATIAL", "1", 1);
  cfg = xnScaleDefault();
  xnScaleLoadEnv(&cfg);
  xnScaleFinalize(&cfg);
  CHECK(cfg.active == 1 && cfg.metalfx_spatial == 1 && cfg.metalfx_present == 1,
        "XNATIVE_METALFX_SPATIAL=1 enables spatial + present");
  CHECK(xnScaleExecFlags(&cfg) == (EXEC_SCALE_METALFX_PRESENT | EXEC_SCALE_METALFX_SPATIAL),
        "exec flags have both bits set");

  char banner[256] = {0};
  CHECK(xnScaleFormatBanner(&cfg, banner, sizeof banner) > 0 &&
        strncmp(banner, "[SCALE] OPT-IN ACTIVE", 21) == 0,
        "active banner formatted cleanly: %s", banner);

  // Percentage render scale + custom odd WxH rounding
  cfg = xnScaleDefault();
  CHECK(xnScaleParseRenderScale(&cfg, "65%") == 1 && cfg.render_scale_set == 1 &&
        fabsf(cfg.render_scale - 0.65f) < 1e-5f, "65%% parsed");
  CHECK(xnScaleParseDisplayRes(&cfg, "1365x767") == 1 &&
        cfg.display_w == 1364u && cfg.display_h == 766u, "odd WxH rounded even");

  // Invalid inputs rejected cleanly
  XnScaleConfig bad = xnScaleDefault();
  CHECK(xnScaleParsePreset(&bad, "bogus") == 0, "reject bogus preset");
  CHECK(xnScaleParseRenderScale(&bad, "0") == 0, "reject 0 scale");
  CHECK(xnScaleParseRenderScale(&bad, "-0.5") == 0, "reject negative scale");
  CHECK(xnScaleParseRenderScale(&bad, "abc") == 0, "reject non-numeric scale");
  CHECK(xnScaleParseDisplayRes(&bad, "0x0") == 0, "reject 0x0 display res");
  CHECK(xnScaleParseDisplayRes(&bad, "1920x") == 0, "reject incomplete WxH");
  xnScaleFinalize(&bad);
  CHECK(bad.active == 0, "rejected inputs leave config inactive");

  cfg = xnScaleDefault();
  char *fs[] = {"--fsr4", "--fsr4-root", "/tmp/models", "--fsr4-mode", "lite", "--fsr4-mode", "other"};
  int fi = 0;
  CHECK(xnScaleApplyArg(&cfg, 7, fs, &fi) && cfg.fsr4 == XN_FSR4_LITE_RG, "FSR4 defaults to reduced grid");
  fi = 1;
  CHECK(xnScaleApplyArg(&cfg, 7, fs, &fi) && fi == 2 && cfg.fsr4_root == fs[2], "FSR4 root");
  fi = 3;
  CHECK(xnScaleApplyArg(&cfg, 7, fs, &fi) && cfg.fsr4 == XN_FSR4_LITE && fi == 4, "FSR4 full grid");
  fi = 5;
  CHECK(!xnScaleApplyArg(&cfg, 7, fs, &fi) && fi == 5, "invalid FSR4 mode");
  CHECK(xnScaleConfigurePlanes(&cfg, 0x64u) == 82, "FSR4 default Series X planes (1080p scene + 4K UI)");
  xnScaleFinalize(&cfg);
  CHECK((xnScaleExecFlags(&cfg) & EXEC_SCALE_FSR4) && cfg.display_w == 1920, "FSR4 scale flags");
  CHECK(cfg.metalfx_present == 0 && !(xnScaleExecFlags(&cfg) & EXEC_SCALE_METALFX_PRESENT),
        "FSR4 defaults metalfx_present=0 (1080p DCP Retina scale)");

  // Explicit --metalfx-present still turns metalfx_present ON under --fsr4
  cfg = xnScaleDefault();
  char *fs_mfx[] = {"--fsr4", "--metalfx-present"};
  for (int i = 0; i < 2; ++i)
    CHECK(xnScaleApplyArg(&cfg, 2, fs_mfx, &i), "FSR4 + explicit --metalfx-present arg");
  CHECK(xnScaleConfigurePlanes(&cfg, 0x64u) == 82, "FSR4 + --metalfx-present planes");
  xnScaleFinalize(&cfg);
  CHECK(cfg.fsr4 == XN_FSR4_LITE_RG && cfg.metalfx_present == 1 &&
        (xnScaleExecFlags(&cfg) & EXEC_SCALE_METALFX_PRESENT) != 0u,
        "FSR4 respects explicit --metalfx-present");

  // Env XNATIVE_METALFX_PRESENT=1 still turns metalfx_present ON under --fsr4
  clear_scale_env();
  setenv("XNATIVE_METALFX_PRESENT", "1", 1);
  cfg = xnScaleDefault();
  xnScaleLoadEnv(&cfg);
  fi = 0;
  CHECK(xnScaleApplyArg(&cfg, 2, fs_mfx, &fi), "FSR4 + env XNATIVE_METALFX_PRESENT=1");
  CHECK(xnScaleConfigurePlanes(&cfg, 0x64u) == 82, "FSR4 + env metalfx_present planes");
  xnScaleFinalize(&cfg);
  CHECK(cfg.metalfx_present == 1, "FSR4 respects XNATIVE_METALFX_PRESENT=1");
  clear_scale_env();

  // FSR4 without xnScaleConfigurePlanes (e.g. Series S / explicit --display-res 1080p) also defaults metalfx_present=0
  cfg = xnScaleDefault();
  char *fs_1080[] = {"--fsr4", "--display-res", "1080p"};
  for (int i = 0; i < 3; ++i)
    CHECK(xnScaleApplyArg(&cfg, 3, fs_1080, &i), "FSR4 + --display-res 1080p");
  xnScaleFinalize(&cfg);
  CHECK(cfg.fsr4 == XN_FSR4_LITE_RG && cfg.display_w == 1920u && cfg.display_h == 1080u &&
        cfg.metalfx_present == 0, "FSR4 finalize without ConfigurePlanes defaults metalfx_present=0");

  cfg = xnScaleDefault();
  char *rg[] = {"--fsr4-mode", "lite-rg", "--frame-gen", "--metalfx-spatial"};
  for (int i = 0; i < 4; ++i)
    CHECK(xnScaleApplyArg(&cfg, 4, rg, &i), "FSR4 mode, FG and spatial arguments");
  CHECK(xnScaleConfigurePlanes(&cfg, 0x64u) == 82, "FSR4 with FG uses the 1080p graph + 4K UI");
  xnScaleFinalize(&cfg);
  CHECK(cfg.fsr4 == XN_FSR4_LITE_RG && cfg.frame_gen && !cfg.metalfx_spatial && !cfg.metalfx_present,
        "neural reconstruction retains frame interpolation, overrides spatial, and defaults metalfx_present=0");
  char *empty[] = {"--fsr4-root", "--frame-gen"};
  fi = 0;
  CHECK(!xnScaleApplyArg(&cfg, 2, empty, &fi) && fi == 0, "missing root does not consume a flag");
  CHECK(!xnScaleApplyArg(&cfg, 1, rg, &fi) && fi == 0, "missing mode");
  cfg = xnScaleDefault();
  fi = 1;
  CHECK(xnScaleApplyArg(&cfg, 7, fs, &fi) && !cfg.fsr4, "root alone does not enable FSR4");
  // Opt-in MetalFX Frame Interpolation CLI flags (default OFF)
  cfg = xnScaleDefault();
  xnScaleFinalize(&cfg);
  CHECK(cfg.frame_gen == 0 && (xnScaleExecFlags(&cfg) & EXEC_SCALE_FRAME_GEN) == 0u,
        "frame_gen default OFF");
  char *fg_argv[] = {"xnative_run", "--frame-gen"};
  int fg_argc = 2;
  for (int i = 1; i < fg_argc; i++) {
    CHECK(xnScaleApplyArg(&cfg, fg_argc, fg_argv, &i) == 1, "--frame-gen recognized");
  }
  xnScaleFinalize(&cfg);
  CHECK(cfg.active == 1 && cfg.frame_gen == 1 &&
        (xnScaleExecFlags(&cfg) & EXEC_SCALE_FRAME_GEN) == EXEC_SCALE_FRAME_GEN,
        "--frame-gen sets EXEC_SCALE_FRAME_GEN");
  char fg_banner[256] = {0};
  CHECK(xnScaleFormatBanner(&cfg, fg_banner, sizeof fg_banner) > 0 &&
        strstr(fg_banner, "frame_gen=ON") != NULL,
        "banner reports frame_gen=ON: %s", fg_banner);
  char *nofg_argv[] = {"xnative_run", "--no-frame-gen"};
  int nofg_i = 1;
  CHECK(xnScaleApplyArg(&cfg, 2, nofg_argv, &nofg_i) == 1, "--no-frame-gen recognized");
  xnScaleFinalize(&cfg);
  CHECK(cfg.active == 0 && cfg.frame_gen == 0 && xnScaleExecFlags(&cfg) == 0u,
        "--no-frame-gen disables frame_gen");

  // The FSR 4 qualities (lite-rg default, lite + pixelFix, full-rg, full, 1440p)
  clear_scale_env();
  CHECK(strcmp(xnScaleFsr4ModeName(XN_FSR4_OFF), "off") == 0, "mode name off");
  CHECK(strcmp(xnScaleFsr4ModeName(XN_FSR4_LITE_RG), "lite-rg") == 0, "mode name lite-rg");
  CHECK(strcmp(xnScaleFsr4ModeName(XN_FSR4_LITE), "lite") == 0, "mode name lite");
  CHECK(strcmp(xnScaleFsr4ModeName(XN_FSR4_FULL_RG), "full-rg") == 0, "mode name full-rg");
  CHECK(strcmp(xnScaleFsr4ModeName(XN_FSR4_FULL), "full") == 0, "mode name full");

  // Default --fsr4 stays 100% unchanged: lite-rg, pixelFix=0, 1080p, balanced, metalfx_present=0
  cfg = xnScaleDefault();
  xnScaleLoadEnv(&cfg);
  char *fs_def[] = {"--fsr4"};
  fi = 0;
  CHECK(xnScaleApplyArg(&cfg, 1, fs_def, &fi) && cfg.fsr4 == XN_FSR4_LITE_RG, "default --fsr4 is lite-rg");
  CHECK(xnScaleConfigurePlanes(&cfg, 0x64u) == 82, "default --fsr4 planes 82 MiB");
  xnScaleFinalize(&cfg);
  CHECK(cfg.fsr4 == XN_FSR4_LITE_RG && cfg.fsr4_pixel_fix == 0 &&
        cfg.display_w == 1920u && cfg.display_h == 1080u && cfg.metalfx_present == 0 &&
        xnScaleFsr4ExecMode(&cfg) == EXEC_FSR4_MODE_LITE_RG,
        "default --fsr4 invariants intact");
  char fs_banner[256] = {0};
  CHECK(xnScaleFormatBanner(&cfg, fs_banner, sizeof fs_banner) > 0 &&
        strstr(fs_banner, "fsr4=lite-rg") != NULL && strstr(fs_banner, "px2") == NULL,
        "default --fsr4 banner: %s", fs_banner);

  // XNATIVE_FSR4_PIXEL_FIX=1 without --fsr4 leaves config inactive
  setenv("XNATIVE_FSR4_PIXEL_FIX", "1", 1);
  cfg = xnScaleDefault();
  xnScaleLoadEnv(&cfg);
  xnScaleFinalize(&cfg);
  CHECK(cfg.active == 0 && cfg.fsr4 == XN_FSR4_OFF && cfg.fsr4_pixel_fix == 0,
        "XNATIVE_FSR4_PIXEL_FIX=1 alone does not activate FSR4");

  // XNATIVE_FSR4_PIXEL_FIX=1 ignored on lite-rg, full-rg, full; enabled on lite
  const struct {
    const char *mode_str;
    XnFsr4Mode exp_mode;
    int exp_exec_mode;
    int exp_px;
    const char *exp_banner_substr;
  } ladder[] = {
    {"lite-rg", XN_FSR4_LITE_RG, EXEC_FSR4_MODE_LITE_RG, 0, "fsr4=lite-rg"},
    {"lite",    XN_FSR4_LITE,    EXEC_FSR4_MODE_LITE,    1, "fsr4=lite(px2)"},
    {"full-rg", XN_FSR4_FULL_RG, EXEC_FSR4_MODE_FULL_RG, 0, "fsr4=full-rg"},
    {"full",    XN_FSR4_FULL,    EXEC_FSR4_MODE_FULL,    0, "fsr4=full"},
  };
  for (size_t li = 0; li < sizeof ladder / sizeof *ladder; li++) {
    setenv("XNATIVE_FSR4_PIXEL_FIX", "1", 1);
    cfg = xnScaleDefault();
    xnScaleLoadEnv(&cfg);
    char *largv[] = {"--fsr4-mode", (char *)ladder[li].mode_str};
    int lidx = 0;
    CHECK(xnScaleApplyArg(&cfg, 2, largv, &lidx) == 1 && lidx == 1, "parse --fsr4-mode %s", ladder[li].mode_str);
    CHECK(xnScaleConfigurePlanes(&cfg, 0x64u) == 82, "FSR4 %s default planes 82 MiB", ladder[li].mode_str);
    xnScaleFinalize(&cfg);
    CHECK(cfg.fsr4 == ladder[li].exp_mode && xnScaleFsr4ExecMode(&cfg) == ladder[li].exp_exec_mode &&
          cfg.fsr4_pixel_fix == ladder[li].exp_px && cfg.metalfx_present == 0 &&
          (xnScaleExecFlags(&cfg) & EXEC_SCALE_FSR4) != 0u,
          "FSR4 ladder %s state (mode=%d exec=%d px=%d)", ladder[li].mode_str,
          (int)cfg.fsr4, xnScaleFsr4ExecMode(&cfg), cfg.fsr4_pixel_fix);
    char lb[256] = {0};
    CHECK(xnScaleFormatBanner(&cfg, lb, sizeof lb) > 0 && strstr(lb, ladder[li].exp_banner_substr) != NULL,
          "FSR4 ladder %s banner: %s", ladder[li].mode_str, lb);
  }

  // --fsr4-mode full --fsr4 and --fsr4 --fsr4-mode full both select XN_FSR4_FULL
  clear_scale_env();
  cfg = xnScaleDefault();
  char *ord1[] = {"--fsr4", "--fsr4-mode", "full"};
  for (int i = 0; i < 3; ++i) CHECK(xnScaleApplyArg(&cfg, 3, ord1, &i), "ord1 arg %d", i);
  CHECK(cfg.fsr4 == XN_FSR4_FULL, "--fsr4 followed by --fsr4-mode full selects full");
  cfg = xnScaleDefault();
  char *ord2[] = {"--fsr4-mode", "full-rg", "--fsr4"};
  for (int i = 0; i < 3; ++i) CHECK(xnScaleApplyArg(&cfg, 3, ord2, &i), "ord2 arg %d", i);
  CHECK(cfg.fsr4 == XN_FSR4_FULL_RG, "--fsr4-mode full-rg followed by --fsr4 preserves full-rg");

  // --fsr4 --display-res 1440p selects 2560x1440 scene (96 MiB slab with 4K UI, quality 1712x960 render)
  cfg = xnScaleDefault();
  char *qhd_fsr[] = {"--fsr4", "--display-res", "1440p"};
  for (int i = 0; i < 3; ++i) CHECK(xnScaleApplyArg(&cfg, 3, qhd_fsr, &i), "FSR4 1440p arg %d", i);
  CHECK(xnScaleConfigurePlanes(&cfg, 0x64u) == 96, "FSR4 1440p planes 96 MiB");
  xnScaleFinalize(&cfg);
  uint32_t qrw = 0, qrh = 0;
  xnScaleRenderDims(&cfg, cfg.display_w, cfg.display_h, &qrw, &qrh);
  CHECK(cfg.fsr4 == XN_FSR4_LITE_RG && cfg.display_w == 2560u && cfg.display_h == 1440u &&
        cfg.metalfx_present == 0 && qrw == 1712u && qrh == 960u,
        "FSR4 1440p dims/preset (got %ux%u -> %ux%u)", qrw, qrh, cfg.display_w, cfg.display_h);

  clear_scale_env();
}

static void test_console_planes(void) {
  XnScaleConfig cfg = xnScaleDefault();
  CHECK(!xnScaleConfigurePlanes(&cfg, 0x60) && !xnScaleConfigurePlanes(&cfg, 0x64),
        "stock consoles retain guest display settings");
  xnScaleFinalize(&cfg);
  CHECK(!cfg.active && !cfg.display_res_set && !cfg.render_scale_set, "no stock overrides");

  cfg = xnScaleDefault();
  cfg.frame_gen = 1;
  CHECK(!xnScaleConfigurePlanes(&cfg, 0x60) && !cfg.display_res_set && !cfg.render_scale_set,
        "Series S FG retains guest defaults");
  CHECK(xnScaleConfigurePlanes(&cfg, 0x64) == 96 && cfg.display_w == 2560 && cfg.display_h == 1440,
        "Series X FG defaults to a 1440p scene with 4K HUD");
  xnScaleFinalize(&cfg);
  CHECK(cfg.render_scale_set && fabsf(cfg.render_scale - 2.f/3.f) < 1e-5f &&
        xnScaleExecFlags(&cfg) == EXEC_SCALE_FRAME_GEN, "FG defaults to quality and one composite");

  cfg = xnScaleDefault();
  xnScaleParsePreset(&cfg, "ultra-performance");
  CHECK(!xnScaleConfigurePlanes(&cfg, 0x64) && !cfg.display_res_set, "scale alone retains 4K");
  cfg.frame_gen = 1;
  xnScaleParseDisplayRes(&cfg, "4K");
  CHECK(!xnScaleConfigurePlanes(&cfg, 0x64) && cfg.display_w == 3840, "explicit 4K keeps one plane");
  xnScaleParseDisplayRes(&cfg, "1920x1200");
  CHECK(!xnScaleConfigurePlanes(&cfg, 0x64), "never guess the slab for unverified modes");

  for (int fg = 0; fg <= 1; ++fg) {
    cfg = xnScaleDefault();
    char *args[] = {"--perf-mode", "balanced"};
    int idx = 0;
    CHECK(xnScaleApplyArg(&cfg, 2, args, &idx) && idx == 1, "parse balanced CLI");
    cfg.frame_gen = fg;
    CHECK(xnScaleConfigurePlanes(&cfg, 0x64) == 82 && cfg.display_w == 1920 && cfg.display_h == 1080,
          "balanced reserves two 1080p scene and two 3840x2160 HUD buffers");
    xnScaleFinalize(&cfg);
    uint32_t rw, rh;
    xnScaleRenderDims(&cfg, cfg.display_w, cfg.display_h, &rw, &rh);
    CHECK(rw == 1120 && rh == 624 && cfg.frame_gen == fg && cfg.metalfx_present == 1,
          "balanced 624p with spatial presentation");
    xnScaleParsePreset(&cfg, "performance");
    xnScaleRenderDims(&cfg, cfg.display_w, cfg.display_h, &rw, &rh);
    CHECK(rw == 960 && rh == 544, "performance still renders 544p");
    for (int off = 0; off <= 1; off++) {
      for (int perf = 0; perf <= 1; perf++) {
        cfg = xnScaleDefault();
        cfg.frame_gen = fg;
        char *opt[] = {"--no-metalfx-present"};
        idx = 0;
        if (off) CHECK(xnScaleApplyArg(&cfg, 1, opt, &idx), "parse spatial opt-out");
        xnScaleParsePreset(&cfg, perf ? "performance" : "balanced");
        xnScaleConfigurePlanes(&cfg, 0x64);
        xnScaleFinalize(&cfg);
        CHECK(cfg.metalfx_present == !off && !cfg.metalfx_spatial,
              "preset respects opt-out and keeps temporal render scaling");
      }
    }
    for (int qhd = 0; qhd <= 1; ++qhd) {
      clear_scale_env();
      cfg = xnScaleDefault();
      cfg.frame_gen = fg;
      cfg.metalfx_present = 1;
      xnScaleParseDisplayRes(&cfg, qhd ? "2560x1440" : "1920x1080");
      xnScaleParsePreset(&cfg, qhd ? "performance" : "quality");
      uint32_t mib = xnScaleConfigurePlanes(&cfg, 0x64);
      uint32_t exp_mib = qhd ? 96u : 82u;
      CHECK(mib == exp_mib, "native slab matches mode (qhd=%d got=%u exp=%u)", qhd, mib, exp_mib);
      uint32_t scene_b = qhd ? 0xf10000u : 0x880000u;
      uint32_t ui_b = 0x2010000u;
      uint32_t used = 2u * (ui_b + scene_b);
      CHECK((mib << 20) >= used && (mib << 20) - used < (2u << 20),
            "split allocations fit and leave less than 2 MiB (mib=%u used=0x%x)", mib, used);
      xnScaleFinalize(&cfg);
      uint32_t w, h;
      xnScaleRenderDims(&cfg, cfg.display_w, cfg.display_h, &w, &h);
      CHECK(w == 1280 && h == 720 && cfg.frame_gen == fg && cfg.metalfx_present == 1,
            "scale from the scene and preserve explicit presentation options");
    }
    clear_scale_env();
  }
}

static void test_scene_bias(void) {
  XnScaleConfig cfg = xnScaleDefault();
  cfg.fsr4 = 0;
  CHECK(xnScaleSceneBias(&cfg) == 0.0f, "native untouched");

  xnScaleParsePreset(&cfg, "quality");
  CHECK(fabsf(xnScaleSceneBias(&cfg) - log2f(2.0f / 3.0f)) < 1e-6f, "quality scene LOD");

  xnScaleParsePreset(&cfg, "balanced");
  CHECK(fabsf(xnScaleSceneBias(&cfg) - log2f(7.0f / 12.0f)) < 1e-6f, "balanced scene LOD");

  xnScaleParsePreset(&cfg, "ultra-performance");
  CHECK(xnScaleSceneBias(&cfg) == -1.0f, "ultra-performance clamped to -1.0");

  xnScaleParsePreset(&cfg, "balanced");
  cfg.fsr4 = 1;
  CHECK(fabsf(xnScaleSceneBias(&cfg) - (log2f(7.0f / 12.0f) - 1.0f)) < 1e-6f, "FSR 4: one level finer");

  cfg = xnScaleDefault();
  cfg.fsr4 = 0;
  CHECK(xnScaleParseRenderScale(&cfg, "0.75") == 1, "custom render scale 0.75");
  CHECK(fabsf(xnScaleSceneBias(&cfg) - log2f(0.75f)) < 1e-6f, "custom render scale scene LOD");

  CHECK(xnScaleParseRenderScale(&cfg, "1.0") == 1, "custom render scale 1.0");
  CHECK(xnScaleSceneBias(&cfg) == 0.0f, "custom render scale 1.0 untouched");

  xnScaleParsePreset(&cfg, "performance");
  float bias = xnScaleSceneBias(&cfg);
  // Anisotropic trilinear material sampler (aniso=4x, lodMin=0, lodMax=12, mag=3, min=3, mip=2)
  uint32_t w[] = {2u << 9, 3072u << 12, (2u << 26) | (15u << 20), 0};
  CHECK(bias == -1.0f && execSamplerBias(w, 0, bias) == -1.0f, "performance aniso material");
  CHECK(execSamplerBias(w, 0, 0.0f) == 0.0f, "native aniso material untouched");
  CHECK(execSamplerBias(w, 1, bias) == 0.0f, "compare arg unchanged");

  // Non-anisotropic trilinear material sampler (MaxAnisotropy == 1: aniso=0, mag=1, min=1, mip=2)
  uint32_t w_trilin[] = {0u, 3072u << 12, (2u << 26) | (5u << 20), 0};
  CHECK(execSamplerBias(w_trilin, 0, bias) == -1.0f, "non-aniso trilinear gets scene bias");
  CHECK(execSamplerBias(w_trilin, 1, bias) == 0.0f, "non-aniso trilinear compare unchanged");

  // Point, nearest, non-trilinear, comparison, reduction and fixed-LOD samplers get no bias
  uint32_t w_pt[] = {0u, 3072u << 12, (2u << 26) | (0u << 20), 0};
  CHECK(execSamplerBias(w_pt, 0, bias) == 0.0f, "point mag+min unchanged");
  w_pt[2] = (2u << 26) | (1u << 20); // mag=linear, min=point
  CHECK(execSamplerBias(w_pt, 0, bias) == 0.0f, "point min unchanged");
  w_pt[2] = (2u << 26) | (4u << 20); // mag=point, min=linear
  CHECK(execSamplerBias(w_pt, 0, bias) == 0.0f, "point mag unchanged");
  w_pt[2] = (2u << 26) | (10u << 20); // mag=aniso_point, min=aniso_point
  CHECK(execSamplerBias(w_pt, 0, bias) == 0.0f, "aniso point unchanged");
  w_pt[2] = (0u << 26) | (15u << 20); // mip=none
  CHECK(execSamplerBias(w_pt, 0, bias) == 0.0f, "non-mipmapped unchanged");
  w_pt[2] = (1u << 26) | (15u << 20); // mip=nearest
  CHECK(execSamplerBias(w_pt, 0, bias) == 0.0f, "nearest mip unchanged");

  uint32_t w_cmp[] = {(2u << 9) | (1u << 12), 3072u << 12, (2u << 26) | (15u << 20), 0};
  CHECK(execSamplerBias(w_cmp, 0, bias) == 0.0f, "depth-compare word0 unchanged");
  uint32_t w_red[] = {(2u << 9) | (1u << 29), 3072u << 12, (2u << 26) | (15u << 20), 0};
  CHECK(execSamplerBias(w_red, 0, bias) == 0.0f, "reduction sampler unchanged");

  w[1] = 0u;
  CHECK(execSamplerBias(w, 0, bias) == 0.0f, "fixed mip (lodMax=0) unchanged");
  w[1] = 256u << 12;
  CHECK(execSamplerBias(w, 0, bias) == 0.0f, "clamp-to-mip1 (lodMax=1.0) unchanged");
  w[1] = (3072u << 12) | 1u;
  CHECK(execSamplerBias(w, 0, bias) == 0.0f, "nonzero lodMin unchanged");

  // Material samplers with a bias of their own: min(guest, scene_bias) if it is negative, guest + scene_bias if positive, clamped to -4.0, untouched
  // when scene_bias == 0.
  w[1] = 3072u << 12;
  uint32_t w_gneg = (2u << 26) | (15u << 20) | 0x3f80u; // guest = -0.5
  w[2] = w_gneg;
  CHECK(execSamplerBias(w, 0, 0.0f) == -0.5f, "native preserves guest -0.5");
  CHECK(execSamplerBias(w, 0, bias) == -1.0f, "guest -0.5 + scene -1.0 -> min(-0.5,-1.0) = -1.0");
  CHECK(fabsf(execSamplerBias(w, 0, -0.3f) - (-0.5f)) < 1e-6f, "guest -0.5 stronger than scene -0.3");
  CHECK(execSamplerBias(w, 1, bias) == -0.5f, "compare keeps guest -0.5 untouched");

  w[2] = (2u << 26) | (15u << 20) | 0x0080u; // guest = +0.5
  CHECK(execSamplerBias(w, 0, 0.0f) == 0.5f, "native preserves guest +0.5");
  CHECK(fabsf(execSamplerBias(w, 0, bias) - (-0.5f)) < 1e-6f, "guest +0.5 + scene -1.0 = -0.5");

  w[2] = (2u << 26) | (15u << 20) | 0x3b00u; // guest = -5.0
  CHECK(execSamplerBias(w, 0, bias) == -4.0f, "floor clamp -4.0 on extreme negative bias");

  // Raw dynamic S# sampler rows (initRawSamplers rows 1..272)
  float qbias = log2f(2.0f / 3.0f);
  float exp_raw_q = fmaxf(-0.5f, qbias * 0.5f);
  for (uint32_t row = 0; row <= 273u; row++) {
    CHECK(execRawSamplerBias(row, 0, 0.0f) == 0.0f, "raw row %u native == 0", row);
    CHECK(execRawSamplerBias(row, 1, qbias) == 0.0f, "raw row %u compare == 0", row);
    int expect_biased = (row >= 193u && row <= 208u) || row == 264u || row == 272u;
    float got = execRawSamplerBias(row, 0, qbias);
    if (expect_biased) {
      CHECK(fabsf(got - exp_raw_q) < 1e-6f, "raw row %u gets halved scene bias (got %.4f)", row, got);
      CHECK(fabsf(execRawSamplerBias(row, 0, -2.0f) - (-0.5f)) < 1e-6f, "raw row %u clamps at -0.5", row);
    } else {
      CHECK(got == 0.0f, "raw row %u stays unbiased (got %.4f)", row, got);
    }
  }
}

static void test_keys(void) {
  XnKeyEvent ev[16];
  uint32_t n = 0;
  xnKeysParseSpec("10:A:5,10:RT:20,15:RT=0.8:10,20:LT=0.4:5,10:LX+:10,12:LX=-0.3:8,10:LY-:5,10:RX=1.5:5,10:RY+:5,10:BOGUS:5",
                  ev, 16, &n);
  CHECK(n == 9u, "parsed 9 valid digital+analog tokens (got %u)", n);

  uint32_t mask = 0;
  float lx = 0, ly = 0, rx = 0, ry = 0, lt = 0, rt = 0;
  xnKeysEvalFrame(ev, n, 10, &mask, &lx, &ly, &rx, &ry, &lt, &rt);
  CHECK(mask == GameInputGamepadA, "frame 10 button A");
  CHECK(fabsf(rt - 1.0f) < 1e-5f && fabsf(lt) < 1e-5f, "frame 10 RT=1.0 LT=0");
  CHECK(fabsf(lx - 1.0f) < 1e-5f && fabsf(ly - (-1.0f)) < 1e-5f, "frame 10 LX+=1 LY-=-1");
  CHECK(fabsf(rx - 1.0f) < 1e-5f && fabsf(ry - 1.0f) < 1e-5f, "frame 10 RX clamped to 1.0, RY+=1");

  mask = 0; lx = ly = rx = ry = lt = rt = 0;
  xnKeysEvalFrame(ev, n, 15, &mask, &lx, &ly, &rx, &ry, &lt, &rt);
  CHECK(mask == 0u, "frame 15 button A released");
  CHECK(fabsf(rt - 1.0f) < 1e-5f, "frame 15 overlapping RT=1.0 and RT=0.8 takes max 1.0");
  CHECK(fabsf(lx - 0.7f) < 1e-5f, "frame 15 LX+1.0 + LX=-0.3 == 0.7 (got %.4f)", lx);

  mask = 0; lx = ly = rx = ry = lt = rt = 0;
  xnKeysEvalFrame(ev, n, 22, &mask, &lx, &ly, &rx, &ry, &lt, &rt);
  CHECK(fabsf(rt - 1.0f) < 1e-5f && fabsf(lt - 0.4f) < 1e-5f, "frame 22 RT=1.0 LT=0.4");
  CHECK(fabsf(lx) < 1e-5f && fabsf(ly) < 1e-5f, "frame 22 sticks released");

  mask = 0; lx = ly = rx = ry = lt = rt = 0;
  xnKeysEvalFrame(ev, n, 35, &mask, &lx, &ly, &rx, &ry, &lt, &rt);
  CHECK(mask == 0u && rt == 0.0f && lt == 0.0f && lx == 0.0f && ly == 0.0f && rx == 0.0f && ry == 0.0f,
        "frame 35 all events expired");

  // Native 1080p DCP drawable cap (min(backing, max_drawable))
  uint32_t dw = 0, dh = 0;
  xnWindowClampDrawableSize(3456u, 1976u, 1920u, 1080u, &dw, &dh);
  CHECK(dw == 1920u && dh == 1080u, "Retina 3456x1976 capped to exact 1920x1080 (got %ux%u)", dw, dh);
  xnWindowClampDrawableSize(3840u, 2160u, 1920u, 1080u, &dw, &dh);
  CHECK(dw == 1920u && dh == 1080u, "4K 3840x2160 capped to exact 1920x1080 (got %ux%u)", dw, dh);
  xnWindowClampDrawableSize(1280u, 720u, 1920u, 1080u, &dw, &dh);
  CHECK(dw == 1280u && dh == 720u, "smaller window 1280x720 stays 1280x720 (got %ux%u)", dw, dh);
  xnWindowClampDrawableSize(1600u, 1200u, 1920u, 1080u, &dw, &dh);
  CHECK(dw == 1600u && dh == 1080u, "per-axis clamp 1600x1200 -> 1600x1080 (got %ux%u)", dw, dh);
  xnWindowClampDrawableSize(3456u, 1976u, 0u, 0u, &dw, &dh);
  CHECK(dw == 3456u && dh == 1976u, "0x0 cap leaves native Retina backing untouched (got %ux%u)", dw, dh);
}

// The picture stays 16:9 whatever the view: first the shape, then the cap. "Within a pixel": width * 9 and height * 16 differ by less than one row or column.
static int shape_ok(uint32_t w, uint32_t h) {
  const int64_t d = (int64_t)w * 9 - (int64_t)h * 16;
  return d > -16 && d < 16;
}
static void test_picture_shape(void) {
  static const struct { uint32_t vw, vh, mw, mh, w, h; } k[] = {
    {1920, 1080, 1920, 1080, 1920, 1080}, {3840, 2160, 1920, 1080, 1920, 1080},   // 1920x1080 points at scale 1 and 2
    {1728, 1117, 1920, 1080, 1728, 972}, {3456, 2234, 1920, 1080, 1920, 1080},
    {1512, 982, 1920, 1080, 1512, 851}, {3024, 1964, 1920, 1080, 1920, 1080},     // 850.5
    {2560, 1440, 1920, 1080, 1920, 1080}, {5120, 2880, 1920, 1080, 1920, 1080},
    {1500, 1000, 1920, 1080, 1500, 844}, {2000, 900, 1920, 1080, 1600, 900},      // dragged: bars above and below, bars at the sides
    {3456, 1976, 1920, 1080, 1920, 1080}, {1600, 1200, 1920, 1080, 1600, 900}, {1280, 720, 1920, 1080, 1280, 720},
    {3456, 2160, 0, 0, 3456, 1944}, {5120, 1440, 0, 0, 2560, 1440},               // no cap: the shape holds all the same
  };
  for (size_t i = 0; i < sizeof k / sizeof *k; i++) {
    uint32_t w = 0, h = 0;
    xnWindowPictureSize(k[i].vw, k[i].vh, k[i].mw, k[i].mh, 1, &w, &h);
    CHECK(w == k[i].w && h == k[i].h && shape_ok(w, h), "view %ux%u cap %ux%u -> %ux%u (got %ux%u)", k[i].vw, k[i].vh, k[i].mw, k[i].mh, k[i].w, k[i].h, w, h);
  }
  // Within 2 percent of 16:9 the view is filled, as with the switch at 0; just beyond, on either side, there are bars.
  static const struct { uint32_t vw, vh, w, h; } near[] = {
    {3456, 1976, 3456, 1976}, {1728, 988, 1728, 988},
    {1600, 883, 1600, 883}, {1600, 882, 1568, 882},   // 1.9 and 2.04 percent too wide
    {1600, 918, 1600, 918}, {1600, 919, 1600, 900},   // 1.96 and 2.07 percent too tall
  };
  for (size_t i = 0; i < sizeof near / sizeof *near; i++) {
    uint32_t w = 0, h = 0;
    xnWindowPictureSize(near[i].vw, near[i].vh, 0, 0, 1, &w, &h);
    CHECK(w == near[i].w && h == near[i].h, "view %ux%u near 16:9 -> %ux%u (got %ux%u)", near[i].vw, near[i].vh, near[i].w, near[i].h, w, h);
    CHECK(xnWindowNearShape(near[i].vw, near[i].vh) == (near[i].w == near[i].vw && near[i].h == near[i].vh), "view %ux%u: filled or not", near[i].vw, near[i].vh);
  }
  uint32_t w = 0, h = 0;   // filling the view without the shape first loses it
  xnWindowPictureSize(1500u, 1000u, 1920u, 1080u, 0, &w, &h);
  CHECK(w == 1500u && h == 1000u && !shape_ok(w, h), "PICTURE_SHAPE 0 stretches as before (got %ux%u)", w, h);
}

int main(int argc, char **argv) {
  int neg = (argc > 1 && strcmp(argv[1], "--neg") == 0);
  if (neg) {
    // Negative control: invalid scale string must fail parser (return non-zero exit).
    XnScaleConfig cfg = xnScaleDefault();
    if (xnScaleParseRenderScale(&cfg, "not_a_number") == 0) {
      fprintf(stderr, "test_scale --neg: rejected invalid render-scale as expected\n");
      return 1;
    }
    return 0;
  }

  test_default_untouched();
  test_rounding_and_clamping();
  test_presets_and_modes();
  test_env_and_cli_precedence();
  test_console_planes();
  test_scene_bias();
  test_keys();
  test_picture_shape();

  if (g_fail) {
    fprintf(stderr, "test_scale: %d passed, %d FAILED\n", g_pass, g_fail);
    return 1;
  }
  printf("test_scale: ALL %d CHECKS PASSED\n", g_pass);
  return 0;
}
