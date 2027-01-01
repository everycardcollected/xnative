#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <stdio.h>

#include "backend/dxil_bc.h"

// Check the ray query bit in the serialized feature word with and without a ray query.
static void checkFeatures(int rq) {
  DxilMod *m = dxilModCreate(32, 1, 1, 32);
  assert(m);
  dxilSetBlock(m, dxilAddBlock(m));
  dxilAddSfi0(m, DX_SFI_INT64_OPS | DX_SFI_NATIVE_16BIT | DX_SFI_SAMP_HEAP_INDEXING);
  DxVal lane[] = {dxilConstI32(m, 111)};
  dxilCall(m, DX_FN_WAVE_LANE_IDX, lane, 1);
  if (rq) {
    DxVal a[] = {dxilConstI32(m, 178), dxilConstI32(m, 0)};
    dxilCall(m, DX_FN_RQ_ALLOC, a, 2);
  }
  dxilRetVoid(m);
  size_t n;
  uint8_t *bytes;
  assert(!dxilSerialize(m, &bytes, &n) && n >= 56 && !memcmp(bytes, "DXBC", 4));
  uint32_t offset;
  uint64_t word;
  memcpy(&offset, bytes + 32, 4);
  assert(offset <= n-16 && !memcmp(bytes + offset, "SFI0", 4));
  memcpy(&word, bytes + offset + 8, 8);
  assert(word == (0x604c000u | (rq ? 0x100000u : 0u)));
  free(bytes);
  dxilModFree(m);
}

int main(void) {
  checkFeatures(0);
  checkFeatures(1);
  puts("PASS DXBC feature masks");
}
