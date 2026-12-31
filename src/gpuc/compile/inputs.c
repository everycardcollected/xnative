// What each stage's registers hold at the start, from the header of its container.
#include "../gpu.h"
#include <string.h>
static uint32_t u32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static void add(gpuProgram *p, gpuInit *init, gpuIn kind, int vgpr, unsigned reg, unsigned count, uint32_t index) {
  if (p->ninit < 64) init[p->ninit++] = (gpuInit){(uint8_t)kind, (uint8_t)vgpr, (uint8_t)reg, (uint8_t)count, index};
}
static void compute(const uint8_t *h, gpuProgram *p, gpuInit *init) {
  uint32_t rsrc2 = u32(h + 0x88), reg = rsrc2 >> 1 & 31; // the registers the hardware fills; more user words only reach the program in memory
  if (p->user_words > reg) p->user_words = reg;
  add(p, init, GPU_IN_USER, 0, 0, p->user_words, 0);
  for (int k = 0; k < 3; k++) {
    p->group[k] = u32(h + 0x8c + 4 * k);
    if (rsrc2 >> (7 + k) & 1) add(p, init, GPU_IN_GROUP_ID, 0, reg++, 1, k);
  }
  if (rsrc2 >> 10 & 1) add(p, init, GPU_IN_GROUP_INFO, 0, reg++, 1, 0);
  for (unsigned k = 0; k <= (rsrc2 >> 11 & 3) && k < 3; k++) add(p, init, GPU_IN_LOCAL_ID, 1, k, 1, k);
}
// Pixel, from the header: +0x188 attributes; +0x190 SPI_SHADER_Z_FORMAT; +0x198 SPI_PS_INPUT_ENA; +0x19c DB_SHADER_CONTROL; +0x88 8 bytes an attribute
// (usage, semantic, channels, number, 0, semantic of the high halves, row, interpolation: low 3 bits 1 flat 2 perspective, 8 and 16: low and high halves);
// +0x1b0 per target: the place of its export in the code and the code to put there, for each of the ten export formats. What stands there is format 4.
static void pixel(const uint8_t *fssm, size_t n, const uint8_t *h, uint32_t *code_mut, gpuProgram *p, gpuInit *init) {
  uint32_t ena = u32(h + 0x198), v = 0;
  add(p, init, GPU_IN_USER, 0, 0, p->user_words, 0);
  add(p, init, GPU_IN_PRIM_MASK, 0, p->user_words, 1, 0);
  for (unsigned k = 0; k < 16; k++) {
    if (!(ena >> k & 1)) continue;
    unsigned n = k < 7 ? (k == 3 ? 3 : 2) : 1;
    if (k < 7) add(p, init, GPU_IN_BARY, 1, v, n, k);
    else if (k == 7) add(p, init, GPU_IN_CONST, 1, v, 1, 0);
    else if (k < 12) add(p, init, GPU_IN_POS, 1, v, 1, k - 8);
    else add(p, init, k == 12 ? GPU_IN_FRONT : k == 13 ? GPU_IN_ANCILLARY : k == 14 ? GPU_IN_COVERAGE : GPU_IN_POS_FIXED, 1, v, 1, 0);
    v += n;
  }
  p->nattr = u32(h + 0x188);
  if (p->nattr > 32) p->nattr = 32;
  for (unsigned k = 0; k < p->nattr; k++) {
    const uint8_t *e = h + 0x88 + 8 * k;
    p->attr[k].semantic = e[1], p->attr[k].flat = (e[7] & 7) == 1;
  }
  p->depth_format = (uint8_t)u32(h + 0x190);
  if (u32(h + 0x19c) >> 12 & 1) p->flags |= GPU_F_EARLY_Z;
  uint32_t psize = (h + 0x1b0 <= fssm + n) ? u32(h + 0x1ac) : 0;
  for (unsigned k = 0; k < 8; k++) {
    const uint8_t *pe = h + 0x1b0 + 0x194 * k;
    if (pe + 0x194 > fssm + n) break;
    uint32_t off = u32(pe);
    if (off == ~0u) continue;
    // Patch export slot 9 (32_ABGR full 32-bit float export) when valid, avoiding FP16 truncation.
    const uint8_t *slot9 = pe + 4 + 9 * 40;
    int nonzero = 0;
    if (psize > 0 && psize <= 10 && (uint64_t)off + psize <= p->words) {
      for (uint32_t j = 0; j < psize; j++) if (u32(slot9 + 4 * j) != 0) { nonzero = 1; break; }
    }
    if (nonzero && code_mut) {
      uint32_t *dst = code_mut + off;
      for (uint32_t j = 0; j < psize; j++) dst[j] = u32(slot9 + 4 * j);
      p->export_format[k] = 9;
    } else {
      p->export_format[k] = 4;
    }
  }
}
// Vertex: +0x1ec parameters; +0x204 PA_CL_VS_OUT_CNTL; +0x20c how many of the start VGPRs (0: vertex; 3: instance too); +0x12c 6 bytes a parameter (usage, semantic, number,
// semantic of the high halves less one, 0, halves: 1 low 2 high).
static void parameters(const uint8_t *h, gpuProgram *p) {
  p->nattr = u32(h + 0x1ec);
  if (p->nattr > 32) p->nattr = 32;
  for (unsigned k = 0; k < p->nattr; k++) {
    const uint8_t *e = h + 0x12c + 6 * k;
    p->attr[k].semantic = e[1], p->attr[k].linear = e[5] & 1, p->attr[k].sample = e[5] >> 1 & 1;
  }
}
static void vertex(const uint8_t *fssm, size_t n, const uint8_t *h, gpuProgram *p, gpuInit *init) {
  add(p, init, GPU_IN_USER, 0, 0, p->user_words, 0);
  add(p, init, GPU_IN_VERTEX_ID, 1, 0, 1, 0);
  if (h + 0x210 <= fssm + n && u32(h + 0x20c) >= 3) add(p, init, GPU_IN_INSTANCE_ID, 1, 3, 1, 0);
  if (h + 0x12c <= fssm + n && (u32(h + 0x24) & 0x04000004u)) {
    uint32_t nvin = u32(h + 0x128);
    if (nvin > 32) nvin = 32;
    p->nvfetch = nvin;
    for (unsigned k = 0; k < nvin; k++) {
      const uint8_t *e = h + 0x88 + 5 * k;
      p->vfetch[k].row = e[1];
      p->vfetch[k].mask = e[2];
      p->vfetch[k].vgpr = e[3];
      p->vfetch[k].hi = e[4];
    }
  }
  if (h + 0x208 <= fssm + n) p->clip_control = u32(h + 0x204); // PA_CL_VS_OUT_CNTL
  parameters(h, p);
}
// Mesh, one hardware (NGG) stage whose user words start behind eight SGPRs the hardware fills: +0x12c and +0x1ec parameters as a vertex program's
// (bit 7 of the number: the primitive's, not the vertex's); +0x1f8 PA_CL_VS_OUT_CNTL; +0x4ac u16 lanes of a group, most vertices, most primitives,
// u8 user words, u8 corners of a primitive less one. `threads`: the thread count the program was written with, 0 not stated. v5 counts by the
// most of threads, vertices and primitives [A]; a program in corpus shifts it down by that (128), and reads it by v_readfirstlane only.
static void mesh(const uint8_t *h, gpuProgram *p, gpuInit *init, uint32_t threads) {
  uint32_t info = u32(h + 0x4ac), more = u32(h + 0x4b0);
  p->group[0] = info & 0xffff, p->group[1] = p->group[2] = 1;
  p->mesh_vertices = info >> 16, p->mesh_primitives = more & 0xffff, p->mesh_topology = more >> 24, p->clip_control = u32(h + 0x1f8);
  uint32_t stride = threads > p->mesh_vertices ? threads : p->mesh_vertices;
  if (p->mesh_primitives > stride) stride = p->mesh_primitives;
  add(p, init, GPU_IN_USER, 0, 8, p->user_words, 0);
  add(p, init, GPU_IN_MERGED_WAVE, 0, 3, 1, 0);
  add(p, init, GPU_IN_VERTEX_ID, 1, 5, 1, threads ? stride : 0);
  parameters(h, p);
  for (unsigned k = 0; k < p->nattr; k++) { const uint8_t *e = h + 0x12c + 6 * k; if (!e[0] || e[2] != k) p->flags |= GPU_F_UNLINKED; }
}
void gpuOpenStage(uint8_t *fssm, size_t n, const uint8_t *h, uint32_t *code_mut, gpuProgram *p, gpuInit *init, uint32_t threads) {

  if (p->stage == GPU_COMPUTE) compute(h, p, init);
  if (p->stage == GPU_PIXEL) pixel(fssm, n, h, code_mut, p, init);
  if (p->stage == GPU_VERTEX) vertex(fssm, n, h, p, init);
  if (p->stage == GPU_MESH && h + 0x4b4 <= fssm + n) mesh(h, p, init, threads);
}
