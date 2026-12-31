// xn_config_load (XNATIVE_CONSOLE_MODE) and the built-in defaults (include/xn_prod_defaults.h: a clean table, and only unset variables are filled).
// CPU only. --neg: asserts that a bogus value is accepted, which must fail.
#include "xn_config.h"
#include "xn_prod_defaults.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, msg) do { if (cond) g_pass++; else { g_fail++; fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, msg); } } while (0)

// val == NULL unsets the variable.
static int load(const char *val, XnConfig *c, char *err, size_t cap) {
  if (val) setenv("XNATIVE_CONSOLE_MODE", val, 1); else unsetenv("XNATIVE_CONSOLE_MODE");
  return xn_config_load(c, err, cap);
}

static void expect_ok(const char *val, uint32_t mode, int expl) {
  XnConfig c; char err[160] = "";
  int rc = load(val, &c, err, sizeof err);
  CHECK(rc == 0, val ? val : "(unset)");
  CHECK(c.console_mode == mode, "console_mode");
  CHECK(c.console_mode_explicit == expl, "console_mode_explicit");
}

static void unset_prod_defaults(void) {
  unsigned n = 0;
  const XnProdDefault *t = xnProdDefaults(&n);
  for (unsigned i = 0; i < n; i++) unsetenv(t[i].name);
}


// The table, and that every override ("0") still wins.
static void test_prod_defaults(void) {
  unsigned n = 0;
  const XnProdDefault *t = xnProdDefaults(&n);
  CHECK(n >= 15u, "prod table size");
  for (unsigned i = 0; i < n; i++) {
    CHECK(!strncmp(t[i].name, "XNATIVE_", 8) && t[i].value && t[i].value[0], t[i].name);
    for (unsigned j = i + 1; j < n; j++) CHECK(strcmp(t[i].name, t[j].name) != 0, "duplicate prod default");
  }
  unset_prod_defaults();
  CHECK(xnApplyProdDefaults() == n, "fills every unset name");
  CHECK(xnApplyProdDefaults() == 0u, "idempotent");
  CHECK(!strcmp(getenv("XNATIVE_CONSOLE_MODE"), "anaconda"), "console default anaconda");

  // Explicit values (the A/B switches) are never overwritten; empty counts as unset.
  unset_prod_defaults();
  setenv("XNATIVE_UP_ROWPUB", "0", 1);
  setenv("XNATIVE_LIVE_PSO_BUDGET", "", 1);
  CHECK(xnApplyProdDefaults() == n - 1u, "explicit 0 kept, empty filled");
  CHECK(!strcmp(getenv("XNATIVE_UP_ROWPUB"), "0"), "explicit 0 wins");
  CHECK(!strcmp(getenv("XNATIVE_LIVE_PSO_BUDGET"), XN_PROD_LIVE_PSO_BUDGET), "empty -> default");
  CHECK(!strcmp(xnProdOr(getenv("XNATIVE_UP_ROWPUB"), XN_PROD_UP_ROWPUB), "0"), "xnProdOr keeps explicit 0");
  CHECK(!strcmp(xnProdOr("", XN_PROD_UP_ROWPUB), "1"), "xnProdOr empty -> default");

  unset_prod_defaults();
}

int main(int argc, char **argv) {
  if (argc > 1 && strcmp(argv[1], "--neg") == 0) {
    XnConfig c; char err[160];
    CHECK(load("bogus", &c, err, sizeof err) == 0, "neg: claims 'bogus' is accepted");
    unset_prod_defaults();
    setenv("XNATIVE_UP_ROWPUB", "0", 1);
    (void)xnApplyProdDefaults();
    CHECK(!strcmp(getenv("XNATIVE_UP_ROWPUB"), "1"), "neg: claims the default overwrites an explicit XNATIVE_UP_ROWPUB=0");
    unset_prod_defaults();
    // A heartbeat that takes an X-ray at every [MEM_BREAKDOWN hb] must be refused
    CHECK(xn_config_load(&c, err, sizeof err) == 0 && xn_mem_xray_full("hb"),
          "neg: claims the default heartbeat takes the full ra.coh X-ray");
    fprintf(stderr, "test_xn_config --neg: %d failed as expected\n", g_fail);
    return g_fail ? 1 : 0;
  }
  test_prod_defaults();
  expect_ok(NULL, 0x60u, 0);
  expect_ok("", 0x60u, 0);
  const char *s60[] = {"lockhart", "seriess", "0x60", "LOCKHART", "SeriesS", "0X60"};
  const char *s64[] = {"anaconda", "seriesx", "0x64", "ANACONDA", "SeriesX", "0X64"};
  for (size_t i = 0; i < sizeof s60 / sizeof *s60; i++) expect_ok(s60[i], 0x60u, 1);
  for (size_t i = 0; i < sizeof s64 / sizeof *s64; i++) expect_ok(s64[i], 0x64u, 1);

  const char *bad[] = {"bogus", "0x61", "x", " lockhart", "0x6"};
  for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
    XnConfig c; char err[160] = "";
    CHECK(load(bad[i], &c, err, sizeof err) == -1, bad[i]);
    char want[200];
    snprintf(want, sizeof want, "XNATIVE_CONSOLE_MODE='%s' invalid (lockhart|anaconda|0x60|0x64)", bad[i]);
    CHECK(strcmp(err, want) == 0, "error text");
    CHECK(c.console_mode == 0x60u && c.console_mode_explicit == 0, "defaults on invalid");
  }
  { // tiny / NULL err buffers must not crash
    XnConfig c; char e1[1];
    CHECK(load("bogus", &c, e1, sizeof e1) == -1, "tiny err");
    CHECK(load("bogus", &c, NULL, 0) == -1, "null err");
  }
  { // The periodic heartbeat never takes the texMemStats (ra.coh) X-ray; every exit and the on-demand memdump still do.
    CHECK(!xn_mem_xray_full("hb"), "default: heartbeat skips the X-ray");
    CHECK(!xn_mem_xray_full(NULL), "default: NULL reason (logs as hb) skips the X-ray");
    const char *exits[] = {"stop", "stop-frame", "signal", "window-exit", "exit", "on-demand"};
    for (size_t i = 0; i < sizeof exits / sizeof *exits; i++)
      CHECK(xn_mem_xray_full(exits[i]), exits[i]);
  }
  { // XNATIVE_TEXMEM: unknown values stop the start instead of being ignored. Without a word, XN_TEXMEM_PARTS decides about own rows
    XnConfig c; char err[256];
    enum { DEF = XN_TEXMEM_PARTS, OWN = XN_TEXMEM_OWN_ROWS };
    static const struct { const char *v, *console; int want; uint32_t parts; } t[] = {
      {"shared-all-linear", NULL, 0, 0}, {"shared-allx", NULL, 0, 0},
      {"shared-all-ownrow", NULL, 3, DEF}, {"shared-all-ownro", NULL, 0, 0}, {"shared-all-ownrow-ownrow", NULL, 0, 0},
      {"shared-all-noownrow", NULL, 3, DEF & ~OWN}, {"shared-all-noownrow", "seriesx", 3, DEF & ~OWN},
      {"shared-all-noownro", NULL, 0, 0}, {"shared-all-noownrow-noownrow", NULL, 0, 0}, {"shared-all-ownrow-noownrow", NULL, 0, 0},
      {"shared-all-nosplice", NULL, 0, 0}, {"shared-all-nogiveback", "seriesx", 3, DEF & ~XN_TEXMEM_GIVE_BACK}, {"shared-all-noonecommit", NULL, 0, 0}, {"shared-all-skipzero", NULL, 3, DEF | XN_TEXMEM_SKIP_ZERO}, {"shared-all-maps", NULL, 3, DEF | XN_TEXMEM_MAPS},
      {"shared-all-noskipzero", NULL, 3, DEF & ~XN_TEXMEM_SKIP_ZERO}, {"shared-all-nosamestaged", NULL, 3, DEF & ~XN_TEXMEM_SAME_STAGED}, {"shared-all-samestaged", NULL, 3, DEF}, {"shared-all-giveback", NULL, 3, DEF},
      {"shared-all-", NULL, 0, 0}, {"shared-all-no", NULL, 0, 0}, {"shared-all-nonogiveback", NULL, 0, 0}, {"shared-all-giveback-nogiveback", NULL, 0, 0}, {"shared-allnogiveback", NULL, 0, 0},
      {NULL, NULL, 3, DEF}, {"", NULL, 3, DEF}, {NULL, "seriess", 3, DEF}, {NULL, "seriesx", 3, DEF}, {"", "seriesx", 3, DEF}, {"shared", NULL, 0, 0}, {"shared", "seriesx", 0, 0}, {"shared", "seriess", 0, 0},
      {"shared-all", NULL, 3, DEF}, {"shared-all", "seriesx", 3, DEF}, {"surfaces", NULL, 0, 0}, {"surfaces-linear", "seriesx", 0, 0}, {"old", NULL, 0, 0}, {"new", NULL, 0, 0}, {"old", "seriesx", 0, 0}};
    for (size_t i = 0; i < sizeof t / sizeof *t; i++) {
      if (t[i].v) setenv("XNATIVE_TEXMEM", t[i].v, 1); else unsetenv("XNATIVE_TEXMEM");
      if (t[i].console) setenv("XNATIVE_CONSOLE_MODE", t[i].console, 1); else unsetenv("XNATIVE_CONSOLE_MODE");
      const int r = xn_config_load(&c, err, sizeof err);
      CHECK(t[i].want ? r == 0 && c.texmem == t[i].want && c.texmem_parts == t[i].parts && xnTexmemParts() == t[i].parts : r == -1 && strstr(err, "XNATIVE_TEXMEM"), "texmem value");
    }
    unsetenv("XNATIVE_CONSOLE_MODE");
    unsetenv("XNATIVE_TEXMEM");
  }
  { // stay_put and pool_on_demand: on for Series X, off for Series S
    XnConfig c; char err[256];
    unsetenv("XNATIVE_CONSOLE_MODE"); CHECK(!xn_config_load(&c, err, sizeof err) && !c.stay_put && !c.pool_on_demand, "pool off on Series S");
    setenv("XNATIVE_CONSOLE_MODE", "seriesx", 1); CHECK(!xn_config_load(&c, err, sizeof err) && c.stay_put && c.pool_on_demand, "pool on on Series X");
    unsetenv("XNATIVE_CONSOLE_MODE");
  }
  { // XNATIVE_TM_DIRECT: not set, on where large textures start late, on both consoles
    XnConfig c; char err[256];
    static const struct { const char *direct, *tm, *console; int want; } t[] = {
      {NULL, NULL, NULL, 1}, {NULL, NULL, "seriess", 1}, {NULL, NULL, "seriesx", 1}, {"", NULL, "seriesx", 1}, {"0", NULL, "seriesx", 0}, {"1", NULL, "seriesx", 1}, {"1", NULL, "seriess", 1},
      {NULL, "shared-all", "seriesx", 1}, {NULL, "shared-all", "seriess", 1}, {"0", NULL, "seriess", 0}, {"yes", NULL, "seriesx", -1}};
    for (size_t i = 0; i < sizeof t / sizeof *t; i++) {
      if (t[i].direct) setenv("XNATIVE_TM_DIRECT", t[i].direct, 1); else unsetenv("XNATIVE_TM_DIRECT");
      if (t[i].tm) setenv("XNATIVE_TEXMEM", t[i].tm, 1); else unsetenv("XNATIVE_TEXMEM");
      if (t[i].console) setenv("XNATIVE_CONSOLE_MODE", t[i].console, 1); else unsetenv("XNATIVE_CONSOLE_MODE");
      const int r = xn_config_load(&c, err, sizeof err);
      CHECK(t[i].want < 0 ? r == -1 && strstr(err, "XNATIVE_TM_DIRECT='yes' invalid (0|1)") : r == 0 && c.tm_direct == t[i].want, "tm_direct default");
    }
    unsetenv("XNATIVE_TM_DIRECT"); unsetenv("XNATIVE_TEXMEM"); unsetenv("XNATIVE_CONSOLE_MODE");
  }
  { // switches that do not exist change nothing
    XnConfig c; char err[256];
    static const char *const gone[] = {"XNATIVE_COH", "XNATIVE_MC2_LEVEL"};
    for (size_t i = 0; i < sizeof gone / sizeof *gone; i++) {
      setenv(gone[i], "yes", 1);
      CHECK(xn_config_load(&c, err, sizeof err) == 0, gone[i]);
      unsetenv(gone[i]);
    }
  }
  { // Kid Mode: off by default; bleep is the default audio with kid_mode; strict values; capture needs kid_mode
    XnConfig c; char err[256];
    const char *keys[] = {"XNATIVE_KID_MODE", "XNATIVE_KID_AUDIO", "XNATIVE_KID_CAPTURE", "XNATIVE_KID_FIND_TEXT",
                          "XNATIVE_KID_CAPTURE_MAX_GB", "XNATIVE_KID_AUDIO_DIAG", "XNATIVE_KID_AUDIO_DELAY_MS",
                          "XNATIVE_KID_AUDIO_PRE_MS"};
    for (size_t i = 0; i < sizeof keys / sizeof *keys; i++) unsetenv(keys[i]);
    CHECK(xn_config_load(&c, err, sizeof err) == 0 && !c.kid_mode && !c.kid_audio && !c.kid_capture[0] &&
          !c.kid_find_text && c.kid_capture_max_gb == 0.0 && !c.kid_audio_diag &&
          xn_config_kid_finish(&c, err, sizeof err) == 0, "kid off by default");
    setenv("XNATIVE_KID_MODE", "1", 1);
    CHECK(xn_config_load(&c, err, sizeof err) == 0 && c.kid_mode && c.kid_audio == 1 && !c.kid_audio_explicit, "kid mode: bleep");
    setenv("XNATIVE_KID_AUDIO", "mute", 1);
    CHECK(xn_config_load(&c, err, sizeof err) == 0 && c.kid_audio == 2 && c.kid_audio_explicit, "kid audio mute");
    setenv("XNATIVE_KID_AUDIO", "off", 1);
    CHECK(xn_config_load(&c, err, sizeof err) == 0 && c.kid_audio == 0 && c.kid_audio_explicit, "kid audio off");
    setenv("XNATIVE_KID_AUDIO", "loud", 1);
    CHECK(xn_config_load(&c, err, sizeof err) == -1 && strstr(err, "XNATIVE_KID_AUDIO='loud' invalid"), "kid audio refused");
    unsetenv("XNATIVE_KID_AUDIO");
    setenv("XNATIVE_KID_MODE", "yes", 1);
    CHECK(xn_config_load(&c, err, sizeof err) == -1 && strstr(err, "XNATIVE_KID_MODE='yes' invalid (0|1)"), "kid mode refused");
    setenv("XNATIVE_KID_MODE", "0", 1);
    setenv("XNATIVE_KID_CAPTURE", "/tmp/kidcap", 1);
    CHECK(xn_config_load(&c, err, sizeof err) == 0 && !strcmp(c.kid_capture, "/tmp/kidcap") &&
          xn_config_kid_finish(&c, err, sizeof err) == -1 && strstr(err, "needs XNATIVE_KID_MODE=1"), "capture needs kid mode");
    c.kid_mode = 1;  // as --kid-mode would
    CHECK(xn_config_kid_finish(&c, err, sizeof err) == 0 && c.kid_audio == 1, "capture with --kid-mode, bleep");
    unsetenv("XNATIVE_KID_CAPTURE");
    setenv("XNATIVE_KID_CAPTURE_MAX_GB", "0.5", 1);
    CHECK(xn_config_load(&c, err, sizeof err) == 0 && c.kid_capture_max_gb == 0.5, "capture cap 0.5");
    setenv("XNATIVE_KID_CAPTURE_MAX_GB", "-1", 1);
    CHECK(xn_config_load(&c, err, sizeof err) == -1 && strstr(err, "XNATIVE_KID_CAPTURE_MAX_GB='-1' invalid"), "capture cap refused");
    setenv("XNATIVE_KID_FIND_TEXT", "1", 1);
    unsetenv("XNATIVE_KID_CAPTURE_MAX_GB");
    CHECK(xn_config_load(&c, err, sizeof err) == 0 && c.kid_find_text, "find text");
    setenv("XNATIVE_KID_AUDIO_DIAG", "1", 1);
    CHECK(xn_config_load(&c, err, sizeof err) == 0 && c.kid_audio_diag, "kid audio diag");
    setenv("XNATIVE_KID_AUDIO_DIAG", "on", 1);
    CHECK(xn_config_load(&c, err, sizeof err) == -1 && strstr(err, "XNATIVE_KID_AUDIO_DIAG='on' invalid"), "kid audio diag refused");
    unsetenv("XNATIVE_KID_AUDIO_DIAG");
    // Mix delay / pre (default 400 / 350; clamped; pre <= delay; garbage refused)
    CHECK(xn_config_load(&c, err, sizeof err) == 0 && c.kid_audio_delay_ms == 400 && c.kid_audio_pre_ms == 350, "kid mix defaults");
    setenv("XNATIVE_KID_AUDIO_DELAY_MS", "9999", 1);
    CHECK(xn_config_load(&c, err, sizeof err) == 0 && c.kid_audio_delay_ms == 1500 && c.kid_audio_pre_ms == 350, "kid delay clamp");
    setenv("XNATIVE_KID_AUDIO_DELAY_MS", "200", 1);
    CHECK(xn_config_load(&c, err, sizeof err) == 0 && c.kid_audio_delay_ms == 200 && c.kid_audio_pre_ms == 200, "kid pre <= delay");
    setenv("XNATIVE_KID_AUDIO_DELAY_MS", "0", 1);
    setenv("XNATIVE_KID_AUDIO_PRE_MS", "-5", 1);
    CHECK(xn_config_load(&c, err, sizeof err) == 0 && c.kid_audio_delay_ms == 0 && c.kid_audio_pre_ms == 0, "kid delay 0");
    setenv("XNATIVE_KID_AUDIO_PRE_MS", "1s", 1);
    CHECK(xn_config_load(&c, err, sizeof err) == -1 && strstr(err, "XNATIVE_KID_AUDIO_PRE_MS='1s' invalid"), "kid pre refused");
    for (size_t i = 0; i < sizeof keys / sizeof *keys; i++) unsetenv(keys[i]);
  }
  unsetenv("XNATIVE_CONSOLE_MODE");
  fprintf(stderr, "test_xn_config: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
