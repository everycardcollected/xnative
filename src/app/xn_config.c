// Reads the environment configuration once (XnConfig).
#include "xn_config.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

// A 0/1 switch: unset or empty gives def; anything but "0" or "1" is an error.
static int load_switch(const char *key, const char *p, int def, int *val, char *err, size_t cap) {
  *val = def;
  if (!p || !*p) return 0;
  if (!strcmp(p, "0") || !strcmp(p, "1")) { *val = p[0] == '1'; return 0; }
  if (err && cap) snprintf(err, cap, "%s='%s' invalid (0|1)", key, p);
  return -1;
}

// Kid Mode switches (include/kid_mode.h).
static int load_kid(XnConfig *out, char *err, size_t cap) {
  out->kid_audio = 0;
  out->kid_audio_explicit = 0;
  out->kid_capture[0] = 0;
  out->kid_capture_max_gb = 0.0;
  out->kid_audio_delay_ms = 400;
  out->kid_audio_pre_ms = 350;
  if (load_switch("XNATIVE_KID_MODE", getenv("XNATIVE_KID_MODE"), 0, &out->kid_mode, err, cap) < 0) return -1;
  if (load_switch("XNATIVE_KID_FIND_TEXT", getenv("XNATIVE_KID_FIND_TEXT"), 0, &out->kid_find_text, err, cap) < 0) return -1;
  if (load_switch("XNATIVE_KID_AUDIO_DIAG", getenv("XNATIVE_KID_AUDIO_DIAG"), 0, &out->kid_audio_diag, err, cap) < 0)
    return -1;
  const char *a = getenv("XNATIVE_KID_AUDIO");
  if (a && *a) {
    if (!strcmp(a, "off")) out->kid_audio = 0;
    else if (!strcmp(a, "bleep")) out->kid_audio = 1;
    else if (!strcmp(a, "mute")) out->kid_audio = 2;
    else {
      if (err && cap) snprintf(err, cap, "XNATIVE_KID_AUDIO='%s' invalid (off|bleep|mute)", a);
      return -1;
    }
    out->kid_audio_explicit = 1;
  }
  const char *d = getenv("XNATIVE_KID_CAPTURE");
  if (d && *d) {
    if (strlen(d) >= sizeof out->kid_capture) {
      if (err && cap) snprintf(err, cap, "XNATIVE_KID_CAPTURE path too long (%zu bytes)", strlen(d));
      return -1;
    }
    snprintf(out->kid_capture, sizeof out->kid_capture, "%s", d);
  }
  const char *g = getenv("XNATIVE_KID_CAPTURE_MAX_GB");
  if (g && *g) {
    char *end = NULL;
    const double v = strtod(g, &end);
    if (!end || end == g || *end || !(v > 0.0) || v > 1e6) {
      if (err && cap) snprintf(err, cap, "XNATIVE_KID_CAPTURE_MAX_GB='%s' invalid (0 < GiB <= 1e6)", g);
      return -1;
    }
    out->kid_capture_max_gb = v;
  }
  // Numbers are clamped (to [0, 1500] ms; the pre part also to the delay), anything else is an error.
  static const char *const msk[2] = {"XNATIVE_KID_AUDIO_DELAY_MS", "XNATIVE_KID_AUDIO_PRE_MS"};
  uint32_t *const mv[2] = {&out->kid_audio_delay_ms, &out->kid_audio_pre_ms};
  for (int i = 0; i < 2; i++) {
    const char *e = getenv(msk[i]);
    if (!e || !*e) continue;
    char *end = NULL;
    errno = 0;
    const long long v = strtoll(e, &end, 10);
    if (!end || end == e || *end || errno) {
      if (err && cap) snprintf(err, cap, "%s='%s' invalid (milliseconds, 0..1500)", msk[i], e);
      return -1;
    }
    *mv[i] = v < 0 ? 0u : v > 1500 ? 1500u : (uint32_t)v;
  }
  if (out->kid_audio_pre_ms > out->kid_audio_delay_ms) out->kid_audio_pre_ms = out->kid_audio_delay_ms;
  return 0;
}

int xn_config_kid_finish(XnConfig *c, char *err, size_t cap) {
  if (!c->kid_audio_explicit) c->kid_audio = c->kid_mode ? 1 : 0;
  if (c->kid_capture[0] && !c->kid_mode) {
    if (err && cap) snprintf(err, cap, "Kid Mode capture (%s) needs XNATIVE_KID_MODE=1 or --kid-mode", c->kid_capture);
    return -1;
  }
  return 0;
}

// On for Series X; off for Series S, where it was never tried.
static void load_pool(XnConfig *out) { out->stay_put = out->pool_on_demand = out->console_mode == 0x64u; }
// XNATIVE_TEXMEM defaults to shared-all. Each -<part> or -no<part> can appear once, in any order.
static uint32_t g_texmem_parts = XN_TEXMEM_PARTS;
uint32_t xnTexmemParts(void) { return g_texmem_parts; }
static int load_texmem_mode(XnConfig *out, char *err, size_t cap) {
  static const struct { const char *word; uint32_t part; } more[] = {
      {"ownrow", XN_TEXMEM_OWN_ROWS},
      {"giveback", XN_TEXMEM_GIVE_BACK}, {"maps", XN_TEXMEM_MAPS}, {"skipzero", XN_TEXMEM_SKIP_ZERO}, {"samestaged", XN_TEXMEM_SAME_STAGED}};
  uint32_t said = 0;
  const char *p = getenv("XNATIVE_TEXMEM");
  if (!p || !*p) p = "shared-all";
  out->texmem = !strncmp(p, "shared-all", 10) ? 3 : 0;
  out->texmem_parts = XN_TEXMEM_PARTS;
  for (const char *at = p + (out->texmem ? 10 : 0); out->texmem && *at;) {
    if (*at++ != '-') { out->texmem = 0; break; }
    const int off = !strncmp(at, "no", 2);
    if (off) at += 2;
    size_t i = 0;
    while (i < sizeof more / sizeof *more && (strncmp(at, more[i].word, strlen(more[i].word)) || (said & more[i].part))) i++;
    if (i == sizeof more / sizeof *more) { out->texmem = 0; break; }
    said |= more[i].part;
    if (off) out->texmem_parts &= ~more[i].part; else out->texmem_parts |= more[i].part;
    at += strlen(more[i].word);
  }
  g_texmem_parts = out->texmem ? out->texmem_parts : XN_TEXMEM_PARTS;
  if (out->texmem) return 0;
  if (err && cap) snprintf(err, cap, "XNATIVE_TEXMEM='%s' invalid (shared-all, then -[no]ownrow, giveback, maps, skipzero, samestaged)", p);
  return -1;
}
// Read last: the pool needs console_mode.
static int load_texmem(XnConfig *out, char *err, size_t cap) {
  load_pool(out);
  if (load_texmem_mode(out, err, cap) < 0) return -1;
  return load_switch("XNATIVE_TM_DIRECT", getenv("XNATIVE_TM_DIRECT"), 1, &out->tm_direct, err, cap);
}

// The loaded XNATIVE_RAWPAGES, read by gpuc (variant shaders) and the executor (page-set ring). Strong definition of the weak defaults in
// src/gpuc/compile/metal.c and src/exec (0 in binaries without this file).
static int g_rawpages;
int xnRawpagesFlag(void) { return g_rawpages; }

int xn_config_load(XnConfig *out, char *err, size_t cap) {
  out->console_mode = 0x60u;
  out->console_mode_explicit = 0;
  g_rawpages = 0;  // not an XnConfig field: xnative_run.m initialises XnConfig positionally
  const char *rp = getenv("XNATIVE_RAWPAGES");  // 0 | 1 (R+W marks) | w (W marks only); unset or empty: 0
  if (rp && *rp) {
    if (!strcmp(rp, "w")) g_rawpages = 2;
    else if (load_switch("XNATIVE_RAWPAGES", rp, 0, &g_rawpages, err, cap) < 0) {
      if (err && cap) snprintf(err, cap, "XNATIVE_RAWPAGES='%s' invalid (0|1|w)", rp);
      return -1;
    }
  }
  out->hud_mode = 1;
  out->debug_title = 0;
  if (load_kid(out, err, cap) < 0) return -1;
  if (!out->kid_audio_explicit) out->kid_audio = out->kid_mode ? 1 : 0;  // the capture check waits for the CLI flags
  const char *s = getenv("XNATIVE_CONSOLE_MODE");
  if (!s || !*s) return load_texmem(out, err, cap);
  uint32_t v = 0u;
  if (!strcasecmp(s, "lockhart") || !strcasecmp(s, "seriess") || !strcasecmp(s, "0x60")) v = 0x60u;
  else if (!strcasecmp(s, "anaconda") || !strcasecmp(s, "seriesx") || !strcasecmp(s, "0x64")) v = 0x64u;
  if (!v) {
    if (err && cap) snprintf(err, cap, "XNATIVE_CONSOLE_MODE='%s' invalid (lockhart|anaconda|0x60|0x64)", s);
    return -1;
  }
  out->console_mode = v;
  out->console_mode_explicit = 1;
  return load_texmem(out, err, cap);
}
