// test_airfence.c: airfence.h on one library: prints how many pairs it swapped, writes the new library, and feeds it broken ones (under the sanitizers).
#include "airfence.h"
int main(int c, char **v) {
  if (c != 3) return 2;
  FILE *f = fopen(v[1], "rb"); if (!f) return 2;
  fseek(f, 0, SEEK_END); size_t z = (size_t)ftell(f), was = z; rewind(f); uint8_t *b = malloc(z), *old = malloc(z); if (fread(b, 1, z, f) != z) return 2;
  fclose(f); memcpy(old, b, z); const char *why = "";
  const int n = airFenceNear(&b, &z, &why); f = fopen(v[2], "wb"); if (!f) return 2;
  fwrite(b, 1, z, f); fclose(f); const int again = airFenceNear(&b, &z, &why); printf("%d pairs, %d the second time%s%s\n", n, again, why[0] ? ", " : "", why);
  const size_t code = airU64(old + 72), len = airU64(old + 80); uint32_t r = 12345;
  for (int i = 0; i < 400; i++) {   // a changed byte under a right hash: anything may come out, but nothing out of bounds
    uint8_t *x = malloc(was); memcpy(x, old, was); r = r * 1664525u + 1013904223u; x[code + (r >> 4) % len] ^= (uint8_t)(1u << (i & 7));
    uint8_t *h = memmem(x, was, "HASH\x20\0", 6); if (h) CC_SHA256(x + code, (CC_LONG)len, h + 6);
    size_t q = was; (void)airFenceNear(&x, &q, &why); free(x);
  }
  free(b); free(old); return 0;
}
