// test_airconst.c: airconst.h on one library. LIB KINDS OUT: KINDS a letter for each heap entry, c: may be constant memory. Prints what changed, writes the new library, then feeds it broken ones (under the
// sanitizers) if a fourth argument is given.
#include "airconst.h"
int main(int c, char **v) {
  if (c < 4) return 2;
  FILE *f = fopen(v[1], "rb"); if (!f) return 2;
  fseek(f, 0, SEEK_END); size_t z = (size_t)ftell(f); const size_t was = z; rewind(f); uint8_t *b = malloc(z), *old = malloc(z); if (fread(b, 1, z, f) != z) return 2;
  fclose(f); memcpy(old, b, z); const uint32_t nk = (uint32_t)strlen(v[2]); uint8_t *kinds = malloc(nk + 1u); for (uint32_t i = 0; i < nk; i++) kinds[i] = v[2][i] == 'c';
  uint32_t p = 0, r = 0; const char *why = ""; const int ok = airConst(&b, &z, kinds, nk, &p, &r, &why); printf("pointers %u reads %u%s%s\n", p, r, why[0] ? ", " : "", why);
  if (ok) { if (!(f = fopen(v[3], "wb"))) return 2; fwrite(b, 1, z, f); fclose(f); } else if (z != was || memcmp(b, old, was)) printf("CHANGED\n");
  const size_t code = airU64(old + 72), len = airU64(old + 80); uint32_t s = 12345;
  for (int i = 0; c > 4 && i < 400; i++) {   // a changed bit under a right hash: anything may come out, but nothing out of bounds
    uint8_t *x = malloc(was); memcpy(x, old, was); s = s * 1664525u + 1013904223u; x[code + (s >> 4) % len] ^= (uint8_t)(1u << (i & 7));
    uint8_t *h = memmem(x, was, "HASH\x20\0", 6); if (h) CC_SHA256(x + code, (CC_LONG)len, h + 6);
    size_t q = was; (void)airConst(&x, &q, kinds, nk, &p, &r, &why); free(x);
  }
  free(b); free(old); free(kinds); return 0;
}
