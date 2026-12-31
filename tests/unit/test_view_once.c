// SHADER_FORM_VIEW (e2PlanViewOnce, emit2.c): the handle of a picture that several reads use is fetched once, where the picture's row of the view table is made. Small console programs are written without and with the
// form. With it every read has to use the handle of the very row it used before, each handle has to be fetched right behind its own row and only if the row isn't 0, and a picture read once stays as it was. The reads
// are matched in the order they stand in the text. Makefile view_once plants four faults. CPU only.
#include "shader.h"
#include "../../src/gpuc/gpu.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern gpuErr gpuMetalKey(const gpuProgram *, const gpuOptions *, gpuResult *, uint8_t key[32], char fp[65], char **text, size_t *n);
extern void shaderBuildGpuOptions(const ShaderCompileOpts *, gpuOptions *);
#define SOPP(op, i) ((0x17fu << 23) | ((uint32_t)(op) << 16) | ((uint32_t)(i) & 0xffffu))
#define VOP1(op, d, s) ((0x3fu << 25) | ((uint32_t)(d) << 17) | ((uint32_t)(op) << 9) | (uint32_t)(s))
#define VOP2(op, d, s, v) (((uint32_t)(op) << 25) | ((uint32_t)(d) << 17) | ((uint32_t)(v) << 9) | (uint32_t)(s))
#define STORE(at, v) 0xdc708000u + (at), 0x00020000u | (uint32_t)(v) << 8                 // global_store_dword v at s[2:3] + v0 + at
#define READ(to, at, pic) 0xf09c0108u, (at) | (uint32_t)(to) << 8 | (uint32_t)(pic) / 4u << 16 | 1u << 21   // image_sample_lz: 2D, one part, picture s[pic..], sampler s[4:7]

typedef struct { int reads, rows, once, bad; char row[16][32]; } Seen;
static int bad;
static char *text(const char *name, const uint32_t *code, uint32_t words, uint32_t forms) {
  gpuInit init = {GPU_IN_USER, 0, 0, 24, 0};
  gpuProgram p = {.stage = GPU_COMPUTE, .code = code, .words = words, .flags = GPU_F_WAVE32 | GPU_F_DX10_CLAMP, .float_mode = 0xc0, .sgprs = 40, .vgprs = 12, .group = {32, 1, 1}, .init = &init, .ninit = 1, .user_words = 24, .forms = forms};
  ShaderCompileOpts o = {0}; o.flags = SHADER_OPT_ENGINE_ABI | SHADER_OPT_NATIVE_BIND | SHADER_OPT_FAST_MATH | SHADER_OPT_COMPACT_ATTRS;
  gpuOptions g; shaderBuildGpuOptions(&o, &g); gpuResult r; uint8_t key[32]; char hex[65]; char *t = NULL; size_t n = 0;
  if (gpuMetalKey(&p, &g, &r, key, hex, &t, &n) != GPU_OK) { printf("%s: %s   WRONG\n", name, r.why); return NULL; }
  if (getenv("SHOW")) { const char *k = strstr(t, "[[kernel"); printf("== %s %s\n%s\n", name, forms ? "once" : "plain", k ? k : t); }
  return t;
}
static Seen see(char *t) {
  Seen s = {0}; char *save = NULL, last[64] = "", row[64], again[64]; unsigned id; struct { unsigned id; char row[32]; } h[16]; int nh = 0;
  char *k = strstr(t, "[[kernel"); if (!k) k = t;
  if (strstr(k, "m126 = ")) s.bad = 1;   // the older writer took over: this one refused its text
  for (char *l = strtok_r(k, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
    while (*l == ' ') l++;
    int is_row = 0;
    if (strstr(l, " = v2_view_fast_u(") && sscanf(l, "%63s", last) == 1) { s.rows++; is_row = 1; char w[64]; if (sscanf(l, "%*s %63s", w) == 1 && strcmp(w, "=")) snprintf(last, sizeof last, "%s", w); }
    else if (sscanf(l, "_vh%u = %63s != 0u ? VIEWS_U[%63[^]]].read : 0ul;", &id, row, again) == 3) {
      s.once++; if (strcmp(row, last) || strcmp(row, again)) s.bad = 2;
      if (nh < 16) { h[nh].id = id; snprintf(h[nh++].row, 32, "%.31s", row); }
    } else if (!strncmp(l, "_vh", 3)) s.bad = 3;   // fetched some other way
    const char *g = !strncmp(l, "if (", 4) ? l : NULL, *v = g ? strstr(g, "_vh") : NULL, *u = g ? strstr(g, "VIEWS_U[") : NULL;
    if (v && sscanf(v, "_vh%u != 0ul", &id) == 1 && s.reads < 16) {
      int at = -1; for (int i = 0; i < nh; i++) if (h[i].id == id) at = i;
      snprintf(s.row[s.reads++], 32, "%s", at < 0 ? "none" : h[at].row); if (at < 0) s.bad = 4;
    } else if (u && sscanf(u, "VIEWS_U[%31[^]]].read", row) == 1 && s.reads < 16) snprintf(s.row[s.reads++], 32, "%.31s", row);
    if (!is_row) last[0] = 0;
  }
  return s;
}
static void look(const char *name, const uint32_t *code, uint32_t words, int reads, int once) {
  char *a = text(name, code, words, 0), *b = text(name, code, words, SHADER_FORM_VIEW); if (!a || !b) { bad++; return; }
  const Seen x = see(a), y = see(b); int same = x.reads == y.reads && x.rows == y.rows;
  for (int i = 0; same && i < x.reads; i++) same = !strcmp(x.row[i], y.row[i]);
  const int ok = same && !x.bad && !y.bad && x.reads == reads && !x.once && y.once == once; bad += !ok;
  printf("%-44s %d reads, %d handles fetched once%s\n", name, y.reads, y.once, ok ? "" : "   WRONG"); free(a); free(b);
}
#define LOOK(name, code, reads, once) look(name, code, sizeof code / 4u, reads, once)

int main(void) {
  // v0 lane, v1 and v2 where to read; pictures in s[8:15] and s[16:23]
#define WHERE VOP1(6, 1, 256), VOP1(6, 2, 256)
  const uint32_t one[] = {WHERE, READ(3, 1, 8), STORE(0, 3), SOPP(1, 0)};
  LOOK("one read", one, 1, 0);
  const uint32_t two[] = {WHERE, READ(3, 1, 8), VOP2(3, 1, 256 + 3, 1), READ(4, 1, 8), STORE(0, 3), STORE(4, 4), SOPP(1, 0)};
  LOOK("two reads, the second where the first says", two, 2, 1);
  const uint32_t side[] = {WHERE, VOP2(3, 5, 256 + 1, 1), VOP2(3, 6, 256 + 2, 2), READ(3, 1, 8), READ(4, 5, 8), VOP2(3, 1, 256 + 3, 4), READ(7, 1, 8), STORE(0, 3), STORE(4, 4), STORE(8, 7), SOPP(1, 0)};
  LOOK("two reads side by side and one after them", side, 2, 1);
  const uint32_t pics[] = {WHERE, READ(3, 1, 8), VOP2(3, 1, 256 + 3, 1), READ(4, 1, 16), VOP2(3, 1, 256 + 4, 1), READ(5, 1, 8), VOP2(3, 1, 256 + 5, 1), READ(6, 1, 16), STORE(0, 3), STORE(4, 4), STORE(8, 5), STORE(12, 6), SOPP(1, 0)};
  LOOK("two pictures in turns", pics, 4, 2);
  const uint32_t mixed[] = {WHERE, READ(3, 1, 8), VOP2(3, 1, 256 + 3, 1), READ(4, 1, 16), VOP2(3, 1, 256 + 4, 1), READ(5, 1, 8), STORE(0, 3), STORE(4, 4), STORE(8, 5), SOPP(1, 0)};
  LOOK("two pictures, one of them read once", mixed, 3, 1);
  puts(bad ? "test_view_once: WRONG" : "PASS view_once");
  return bad != 0;
}
