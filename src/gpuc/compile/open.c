// gpuOpen: the container the title hands over. What is relied on was seen in the bytes of 2,365 containers (corpus/frames/vqis/shaders): an "XBCH"
// block of kind 3 holding a zlib stream of an "FSSM" program; the program's header at the offset one of FSSM's slots gives. Anything else is GPU_BAD.
//
// FSSM, from the header (H = 0xb0): +0x10 code offset and +0x18 size (from 0x10 on); +0x24 low half: 0x20 = wave32, high half: user SGPRs;
// +0x54 MODE[7:0]; +0x5c group memory bytes; +0x60 low half: vector registers, bits 20.. the scalar ones; compute +0x88 COMPUTE_PGM_RSRC2, +0x8c group.
#include "../gpu.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>
typedef struct { uint8_t *data; gpuInit init[64]; } Owned; // what a gpuProgram from a container points to; behind it the code

static uint32_t u32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t u64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static gpuErr bad(char why[160], const char *what, size_t at) { snprintf(why, 160, "0x%zx %s", at, what); return GPU_BAD; }

static uint8_t *inflateAll(const uint8_t *in, size_t n, size_t want) {
  uint8_t *out = malloc(want + 1);
  z_stream z = {.next_in = (Bytef *)in, .avail_in = (uInt)n, .next_out = out, .avail_out = (uInt)want + 1};
  int ok = inflateInit(&z) == Z_OK;
  if (ok) { ok = inflate(&z, Z_FINISH) == Z_STREAM_END && z.total_out == want; inflateEnd(&z); }
  if (!ok) { free(out); return 0; }
  return out;
}
void gpuOpenStage(uint8_t *fssm, size_t n, const uint8_t *h, uint32_t *code_mut, gpuProgram *, gpuInit *init, uint32_t threads); // compile/inputs.c
// The threads of a group as written, from the validation part (PSV0: its record's size, then the record; [numthreads] at 36 from the 48-byte one on). 0: not stated
static uint32_t threadCount(const uint8_t *b, size_t bytes, uint32_t parts) {
  for (uint32_t k = 0; k < parts; k++) {
    uint64_t o = u32(b + 32 + 4 * k);
    if (o + 8 > bytes || o + 8 + u32(b + o + 4) > bytes || memcmp(b + o, "PSV0", 4) || u32(b + o + 4) < 52 || u32(b + o + 8) < 48) continue;
    uint64_t n = (uint64_t)u32(b + o + 48) * u32(b + o + 52);
    if (n <= 1024) n *= u32(b + o + 56);
    return n <= 1024 ? (uint32_t)n : 0;
  }
  return 0;
}

gpuErr gpuOpen(const void *container, size_t bytes, gpuProgram *out, char why[160]) {
  const uint8_t *b = container, *d = 0;
  memset(out, 0, sizeof *out);
  why[0] = 0;
  if (bytes < 32 || memcmp(b, "DXBC", 4)) return bad(why, "not a container", 0);
  uint32_t parts = u32(b + 28);
  if (parts > (bytes - 32) / 4) return bad(why, "a part table past the end", 28);
  size_t n = 0, at = 0;
  for (uint32_t k = 0; k < parts && !d; k++) {
    uint64_t o = u32(b + 32 + 4 * k);
    if (o + 8 > bytes || o + 8 + u32(b + o + 4) > bytes) return bad(why, "a part past the end", 32 + 4 * k);
    uint64_t end = o + 8 + u32(b + o + 4);
    for (uint64_t x = o + 8; x + 24 <= end; x++)
      if (!memcmp(b + x, "XBCH", 4) && u32(b + x + 4) == 3) {
        uint64_t packed = u32(b + x + 8), size = u32(b + x + 16);
        if (x + 24 + packed > end || size < 0x150) return bad(why, "a block past its part", x);
        if (!(d = inflateAll(b + x + 24, packed, size))) return bad(why, "a damaged stream", x + 24);
        n = size, at = x;
        break;
      }
  }
  if (!d) return bad(why, "no native program in the container", 0);
  Owned *own = calloc(1, sizeof *own);
  own->data = (uint8_t *)d;
  out->init = own->init; // gpuClose finds `own` by it
  const char *what = "not a program";
  uint32_t H = 0xb0;
  for (at = 0x18; at < 0xb0 && u64(d + at) != H; at += 8) {} // one slot per stage; the one in use says where the header is
  if (memcmp(d, "FSSM", 4) || at == 0xb0) goto wrong;
  const uint8_t *h = d + H;
  uint64_t code = u64(h + 0x10) + 0x10, size = u64(h + 0x18);
  what = "code past the end";
  if (code > n || size > n - code || size & 3 || code & 3 || !size) goto wrong;
  out->code = (const uint32_t *)(d + code), out->words = (uint32_t)(size / 4);
  out->flags = GPU_F_DX10_CLAMP | (u32(h + 0x24) & 0x20 ? GPU_F_WAVE32 : 0); // IEEE mode is not in the header: off [U]
  out->user_words = (u32(h + 0x24) >> 16) & 0xffu, out->float_mode = u32(h + 0x54), out->lds_bytes = u32(h + 0x5c);
  out->vgprs = u32(h + 0x60) & 0xffff, out->sgprs = u32(h + 0x60) >> 20;
  switch (u32(h + 0x50)) {
  case 0x20306: out->stage = GPU_COMPUTE; break;
  case 0x20004: out->stage = GPU_VERTEX; break;
  case 0x20105: out->stage = GPU_PIXEL; break;
  case 0x20607: out->stage = GPU_MESH; break;
  default: what = "a stage that is not known"; goto wrong;
  }
  gpuOpenStage((uint8_t *)d, n, h, (uint32_t *)((uint8_t *)d + code), out, own->init, out->stage == GPU_MESH ? threadCount(b, bytes, parts) : 0);
  return GPU_OK;
wrong:
  gpuClose(out);
  return bad(why, what, at);
}
void gpuClose(gpuProgram *p) {
  if (p->init) { Owned *o = (Owned *)((char *)(uintptr_t)p->init - offsetof(Owned, init)); free(o->data), free(o); }
  memset(p, 0, sizeof *p);
}
