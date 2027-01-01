// Which constant samplers a guest shader uses only for reads that name their level (image_sample_l and _lz).
// Metal adds a sampler's bias to such a read too, the console's shader means the level it
// names. So these samplers must not get the bias of the render resolution (src/exec/exec_sampler.h). Included by gfx_pso.c.
//
// The code is read once from front to back, each scalar register with what was last written to it. A branch is not followed: compilers
// load a sampler right before its reads. What cannot be told stays as it is: a sampler that also serves an ordinary read is not listed, and
// if the sampler of any ordinary read is unknown (not a constant, not from memory), nothing of that shader is.
#pragma once
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include "exec.h"
#include "../exec/exec_sampler.h"
#include "../gpuc/decode.h"

enum { ES_OUTSIDE, ES_CONST, ES_COMPUTED };   // from memory or given at the start; a known value; anything else
enum { ES_ORDINARY = 1, ES_EXACT = 2, ES_READ = 4 };   // ORDINARY: the chip finds the level; with READ unless it is only asked for (image_get_lod)
typedef struct { uint32_t v; uint8_t is; } EsReg;
typedef struct { uint32_t w[4], exact; uint8_t kinds; } EsSeen;
enum { ES_MAX = 32 };
typedef struct { uint32_t reads[3][4], n; EsSeen seen[ES_MAX]; } EsCount;   // reads: [ordinary, exact, top level][from memory, constant, computed, -]; for the test

static EsReg esSource(const EsReg *r, const Inst *i, uint32_t s) {
  if (s < 128u) return r[s];
  if (s <= 192u) return (EsReg){s - 128u, ES_CONST};
  if (s <= 208u) return (EsReg){(uint32_t)-(int32_t)(s - 192u), ES_CONST};
  if (s == 255u && i->hasLiteral) return (EsReg){i->literal, ES_CONST};
  return (EsReg){0u, ES_COMPUTED};
}
static uint32_t esReverse(uint32_t v) { uint32_t o = 0; for (int k = 0; k < 32; k++) o |= (v >> k & 1u) << (31 - k); return o; }

static void exactSampScan(const gpuProgram *p, ExecExactSamps *out, EsCount *count) {
  EsSeen seen[ES_MAX];
  uint32_t n = 0;
  int unknown = 0;
  EsReg r[128] = {0};
  memset(out, 0, sizeof *out);
  for (uint32_t pc = 0; pc < p->words;) {
    Inst i;
    if (!instDecode(p->code + pc, p->words - pc, &i)) break;   // data behind the last end
    pc += i.words;
    const char *name = i.row->name;
    if (i.row->enc == E_MIMG) {
      const int gather = !strncmp(name, "image_gather4", 13), sample = !strncmp(name, "image_sample", 12);
      if (!gather && !sample && strcmp(name, "image_get_lod")) continue;
      const char *end = sample || gather ? name + (sample ? 12 : 13) : "";
      const int lz = strstr(end, "_lz") != NULL, l = !lz && (strstr(end, "_l_") || (strlen(end) >= 2u && !strcmp(end + strlen(end) - 2u, "_l"))),
                kind = lz ? 2 : l ? 1 : 0;
      if (i.row->fields < 4u) { unknown |= !kind; continue; }
      const uint32_t s = instField(&i, i.row->field[3].at, i.row->field[3].width) * i.row->field[3].scale;
      int is = ES_CONST;
      for (uint32_t k = 0; k < 4u; k++) {
        const int a = s + k < 128u ? r[s + k].is : ES_COMPUTED;
        if (a == ES_OUTSIDE) { is = ES_OUTSIDE; break; }   // one word from memory: never one of the constant samplers
        if (a == ES_COMPUTED) is = ES_COMPUTED;
      }
      if (count) count->reads[kind][is]++;
      if (is == ES_COMPUTED && !kind) unknown = 1;
      if (is != ES_CONST) continue;
      const uint32_t w[4] = {r[s].v, r[s + 1u].v, r[s + 2u].v, r[s + 3u].v};
      uint32_t at = 0;
      while (at < n && memcmp(seen[at].w, w, 16u)) at++;
      if (at == n) {
        if (n == ES_MAX) { unknown = 1; continue; }
        memcpy(seen[n].w, w, 16u); seen[n].exact = 0; seen[n++].kinds = 0;
      }
#ifdef EXACT_SAMP_PLANT
      if (!kind) continue;   // the test's planted fault: ordinary reads are overlooked
#endif
      seen[at].kinds |= kind ? ES_EXACT : sample || gather ? ES_ORDINARY | ES_READ : ES_ORDINARY;
      seen[at].exact += kind == 1;
      continue;
    }
    // Every scalar register that an instruction writes: field 0, or field 1 beside a vector result.
    if (i.row->enc == E_SOPC || i.row->enc == E_SOPP || i.row->enc == E_MUBUF || i.row->enc == E_MTBUF) continue;
    const char *x = strstr(name, "dword");
    const int load = i.row->enc == E_SMEM && x;
    uint32_t words = strstr(name, "64") ? 2u : 1u;
    if (load) words = x[5] == 'x' ? (uint32_t)atoi(x + 6) : 1u;
    for (uint32_t f = 0; f < 2u && f < i.row->fields; f++) {
      const uint8_t set = i.row->field[f].set;
      if (f ? !(i.row->flags & F_SDST) : 0) break;
      if (set != S_OPR_SDST && set != S_OPR_SREG && set != S_OPR_SREG_NONULL) continue;
      const uint32_t d = instField(&i, i.row->field[f].at, i.row->field[f].width) * i.row->field[f].scale;
      EsReg a = {0u, ES_COMPUTED}, b = {0u, ES_COMPUTED};
      if (load) a.is = b.is = ES_OUTSIDE;
      else if (i.row->enc == E_SOPK && !strcmp(name, "s_movk_i32")) a = (EsReg){(uint32_t)(int32_t)(int16_t)(i.bits & 0xffffu), ES_CONST};
      else if (i.row->enc == E_SOP1) {
        const uint32_t s = (uint32_t)(i.bits & 0xffu);
        if (!strcmp(name, "s_mov_b32")) a = esSource(r, &i, s);
        else if (!strcmp(name, "s_brev_b32")) { a = esSource(r, &i, s); if (a.is == ES_CONST) a.v = esReverse(a.v); }
        else if (!strcmp(name, "s_mov_b64") && s != 255u) {
          a = esSource(r, &i, s);
          b = s < 127u ? r[s + 1u] : a.is == ES_CONST ? (EsReg){(int32_t)a.v < 0 ? ~0u : 0u, ES_CONST} : a;
        }
      }
      for (uint32_t k = 0; k < words && d + k < 128u; k++) r[d + k] = k ? (load ? a : k == 1u ? b : (EsReg){0u, ES_COMPUTED}) : a;
    }
  }
  if (count) { count->n = n; memcpy(count->seen, seen, n * sizeof *seen); }
  for (uint32_t k = 0; k < n; k++) out->shifted += (seen[k].kinds & ES_READ) && execSamplerBias(seen[k].w, 0, -4.0f) != execSamplerBias(seen[k].w, 0, 0.0f);
  out->state = unknown ? EXEC_EXACT_UNSURE : EXEC_EXACT_KNOWN;
  for (uint32_t k = 0; !unknown && k < n; k++)
    if (seen[k].kinds == ES_EXACT) {
      if (out->n == EXEC_EXACT_SAMPS) { out->state = EXEC_EXACT_UNSURE; break; }   // the rest keeps the scene's bias, and is counted
      memcpy(out->w[out->n++], seen[k].w, 16u);
    }
}

// One answer per shader, kept for the whole run. NULL: not looked at (the table is full, or it is no shader we can read).
static const ExecExactSamps *gfxExactSamps(const void *blob, size_t bytes, uint64_t hash) {
  enum { SLOTS = 1 << 16 };
  static struct { uint64_t hash; const ExecExactSamps *a; } *slots;
  static uint32_t used;
  static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
  if (!blob || !bytes || !hash) return NULL;
  pthread_mutex_lock(&mu);
  if (!slots) slots = calloc(SLOTS, sizeof *slots);
  uint32_t at = (uint32_t)hash & (SLOTS - 1u);
  while (slots && slots[at].hash && slots[at].hash != hash) at = (at + 1u) & (SLOTS - 1u);
  const ExecExactSamps *a = slots ? slots[at].a : NULL;
  const int full = !slots || used >= SLOTS / 4u * 3u;
  pthread_mutex_unlock(&mu);
  if (a || full) return a;
  gpuProgram p; char why[160];
  if (gpuOpen(blob, bytes, &p, why) != GPU_OK) return NULL;
  ExecExactSamps *mine = malloc(sizeof *mine);
  if (mine) exactSampScan(&p, mine, NULL);
  gpuClose(&p);
  if (!mine) return NULL;
  pthread_mutex_lock(&mu);
  at = (uint32_t)hash & (SLOTS - 1u);
  while (slots[at].hash && slots[at].hash != hash) at = (at + 1u) & (SLOTS - 1u);
  if (!slots[at].hash) { slots[at].hash = hash; slots[at].a = mine; used++; } else free(mine);   // another thread was faster
  a = slots[at].a;
  pthread_mutex_unlock(&mu);
  return a;
}
