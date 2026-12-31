// Built-in defaults: running xnative_run with no variables set gives the setup meant for play, while every explicit value (including "0") wins.
// Two halves use one table, so no place that reads a value can drift:
// - xnProdOr(getenv("XNATIVE_X"), XN_PROD_X) at each gfx / exec / app read site: unset or empty -> the default string. Sites that hash the value
// (stage keys, wlShaderFingerprintHex, the precompile fingerprint) therefore hash the SAME bytes for "unset" and for the explicit default, so caches
// stay valid.
// - xnApplyProdDefaults() at process entry (xnative_run main, gfx device create): setenv()s every unset/empty name to its default. src/gpuc reads
// XNATIVE_GPUC2 / XNATIVE_MSC_* / XNATIVE_HW_RT_COMPILE with plain getenv (and must not change: shader cache identity), so it must see the identical
// string.
// Empty is treated as unset in both halves (setenv overwrites "" too), so they can never disagree.
#ifndef XNATIVE_XN_PROD_DEFAULTS_H
#define XNATIVE_XN_PROD_DEFAULTS_H
#include <stdlib.h>

#define XN_PROD_GPUC2               "1"
#define XN_PROD_MSC_CS              "1"
#define XN_PROD_MSC_PS              "1"
#define XN_PROD_MSC_VS              "1"
#define XN_PROD_MSC_MESH            "1"
#define XN_PROD_MSC_SLOT_CLASSES    "cached"   // "0" / "off" (anything but cached|1) disables; "1" = async warmup
#define XN_PROD_NATIVE_BIND         "1"
#define XN_PROD_ASYNC_COMPUTE       "1"
#define XN_PROD_HW_RT               "only"     // 0|off|beside override; --hw-rt beats both
#define XN_PROD_HW_RT_COMPILE       "0"        // same as unset in gpuc (no HW RT loop lowering); listed for clarity
#define XN_PROD_LIVE_PSO_BUDGET     "1"
#define XN_PROD_CONSOLE_MODE        "anaconda" // Series X (0x64)
#define XN_PROD_UP_ROWPUB           "1"
// src/exec reads these with plain getenv once, after xnative_run main / gfxCreateDevice filled them in here. None of them enters a shader key or a
// precompile fingerprint, so caches are unaffected.
#define XN_PROD_CULL_OVERLAP        "3"        // 0 = off
                                               // Device visibility only where memory is aliased (exec_bar_vis.h mode 3: extends mode 2 to Render/Blit
                                               // edges with per-consumer SL/alias masks, render-UAV SL tracking, and Blit-consumer memGpuRangeAliased
                                               // guards; keeps VIS whenever sl_touched || alias_dirty || explicit_alias || need_rs || RS/AS). To
                                               // compare: =2 or =0.
#define XN_PROD_BAR_VIS_MODE        "3"

typedef struct { const char *name, *value; } XnProdDefault;
// The whole table (also used by tests to build the explicit-env twin). *count = number of entries.
static inline const XnProdDefault *xnProdDefaults(unsigned *count) {
  static const XnProdDefault t[] = {
    {"XNATIVE_GPUC2", XN_PROD_GPUC2},
    {"XNATIVE_MSC_CS", XN_PROD_MSC_CS},
    {"XNATIVE_MSC_PS", XN_PROD_MSC_PS},
    {"XNATIVE_MSC_VS", XN_PROD_MSC_VS},
    {"XNATIVE_MSC_MESH", XN_PROD_MSC_MESH},
    {"XNATIVE_MSC_SLOT_CLASSES", XN_PROD_MSC_SLOT_CLASSES},
    {"XNATIVE_NATIVE_BIND", XN_PROD_NATIVE_BIND},
    {"XNATIVE_ASYNC_COMPUTE", XN_PROD_ASYNC_COMPUTE},
    {"XNATIVE_HW_RT", XN_PROD_HW_RT},
    {"XNATIVE_HW_RT_COMPILE", XN_PROD_HW_RT_COMPILE},
    {"XNATIVE_LIVE_PSO_BUDGET", XN_PROD_LIVE_PSO_BUDGET},
    {"XNATIVE_CONSOLE_MODE", XN_PROD_CONSOLE_MODE},
    {"XNATIVE_UP_ROWPUB", XN_PROD_UP_ROWPUB},
    {"XNATIVE_CULL_OVERLAP", XN_PROD_CULL_OVERLAP},
    {"XNATIVE_BAR_VIS_MODE", XN_PROD_BAR_VIS_MODE},
  };
  if (count) *count = (unsigned)(sizeof t / sizeof t[0]);
  return t;
}

static inline const char *xnProdOr(const char *v, const char *def) { return (v && *v) ? v : def; }

// Idempotent; never overwrites a non-empty value. Call before any thread reads these (single-threaded init only).
// Returns the number of names it filled in.
static inline unsigned xnApplyProdDefaults(void) {
  unsigned n = 0, cnt = 0;
  const XnProdDefault *t = xnProdDefaults(&cnt);
  for (unsigned i = 0; i < cnt; i++) {
    const char *v = getenv(t[i].name);
    if (v && *v) continue;
    if (setenv(t[i].name, t[i].value, 1) == 0) n++;
  }
  return n;
}
#endif
