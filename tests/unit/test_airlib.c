// test_airlib.c: our own reader and writer of Metal libraries (src/gpuc/compile/airlib.h, airmesh.h), under the address sanitizer. CPU only, no Metal, no tools while it runs.
//   test_airlib MESH.metallib BOTH.metallib      the first holds main0, the second main0 and other (tests/unit/airlib.metal)
#include "airmesh.h"
static int n, bad;
static void is(int ok, const char *what) { n++; if (!ok) { bad++; printf("FAIL %s\n", what); } }
static uint8_t *file(const char *p, size_t *z) { FILE *f = fopen(p, "rb"); if (!f) { printf("cannot read %s\n", p); exit(2); } fseek(f, 0, SEEK_END); *z = (size_t)ftell(f); rewind(f); uint8_t *b = malloc(*z); if (fread(b, 1, *z, f) != *z) exit(2); fclose(f); return b; }
// The mark stands as a text of its own among the notes, and the position's second entry is its number.
static int marked(const uint8_t *b, size_t z) {
  AirMesh m; memset(&m, 0, sizeof m); m.a = airRead(b, z); int r = -1;
  if (m.a && airMeshRead(&m)) { uint32_t k, no = 0; AirItem *p = airFirst(&m, "air.position", &k); r = 0;
    for (uint32_t i = 0, at = m.nstr; i < m.meta->nin; i++) { const AirItem *q = &m.meta->in[i]; if (!airNoteCounts(q)) continue; at++; if (q->id != 1u || q->n != 13u) continue; int same = 1; for (int c = 0; c < 13; c++) same &= q->op[c] == (uint8_t)"air.invariant"[c]; if (same) { r++; no = at; } }
    if (r && (k != 1u || p->op[1] != no)) r = -2; }
  airFree(m.a); return r;
}
static uint8_t *trip(const uint8_t *b, size_t z, size_t *len) { Air *a = airRead(b, z); uint8_t *o = a ? airWrite(a, b, z, len) : NULL; airFree(a); return o; }
static void rehash(uint8_t *b, size_t z) { uint8_t *h = memmem(b, z, "HASH\x20\0", 6); const uint64_t at = airU64(b + 72), len = airU64(b + 80); if (h && at <= z && len <= z - at) CC_SHA256(b + at, (CC_LONG)len, h + 6); }
int main(int c, char **v) {
  if (c != 3) return 2;
  size_t zm, zb, z1, z2; uint8_t *m = file(v[1], &zm), *both = file(v[2], &zb);
  uint8_t *once = trip(m, zm, &z1), *twice = once ? trip(once, z1, &z2) : NULL;
  is(once != NULL, "a library is read and written"); is(twice && z1 == z2 && !memcmp(once, twice, z1), "written again: the same bytes");
  is(airRead(both, zb) == NULL, "two functions are refused by the reader of one");
  uint8_t *mesh = malloc(zm); memcpy(mesh, m, zm); size_t zf = zm; const char *why = "";
  const int done = airMeshFinish(&mesh, &zf, &why); is(done, why[0] ? why : "the mesh step works");
  is(marked(m, zm) == 0 && marked(mesh, zf) == 1, "the position is marked"); uint8_t *again = trip(mesh, zf, &z2); is(again != NULL, "what the mesh step writes can be read"); free(again);
  uint8_t *a = airOnly(both, zb, "main0", &z1), *b = airOnly(both, zb, "other", &z2);
  is(a && b && z1 + z2 > zb / 2u, "each function alone"); again = a ? trip(a, z1, &zf) : NULL; is(again != NULL, "a function alone can be read"); free(again);
  is(a && memmem(a, z1, "main0", 6) && !memmem(a, 300, "other", 6), "the right one"); is(!airOnly(both, zb, "mai", &zf) && !airOnly(both, zb, "main00", &zf), "no other name fits");
  uint8_t *kern = malloc(z2 ? z2 : 1); if (b) memcpy(kern, b, z2); zf = z2; is(!airMeshFinish(&kern, &zf, &why) && zf == z2 && !memcmp(kern, b, z2), "a compute function is no mesh: refused, and left as it was");
  // planted faults: any changed byte of the code must be noticed by the hash; with the hash made right again nothing may read out of bounds, whatever it says
  const size_t code = airU64(m + 72); int through = 0, read = 0; uint32_t r = 12345;
  for (int i = 0; i < 400; i++) { uint8_t *x = malloc(zm); memcpy(x, m, zm); r = r * 1664525u + 1013904223u; const size_t at = code + (r >> 4) % airU64(m + 80); x[at] ^= (uint8_t)(1u << (i & 7)); size_t q = 0;
    uint8_t *o = trip(x, zm, &q); through += o != NULL; free(o); rehash(x, zm); o = trip(x, zm, &q); read += o != NULL; free(o);
    uint8_t *y = malloc(zm); memcpy(y, x, zm); q = zm; (void)airMeshFinish(&y, &q, &why); free(y); free(x); }
  is(through == 0, "a changed byte is noticed"); printf("changed bytes under a right hash: %d of 400 still read as a tree\n", read);
  for (size_t cut = 0; cut < zm; cut += cut < 400 ? 1 : 97) { uint8_t *x = malloc(cut ? cut : 1); memcpy(x, m, cut); size_t q = 0; if (trip(x, cut, &q) || airOnly(x, cut, "main0", &q)) { is(0, "a cut file is refused"); cut = zm; } if (cut < zm) free(x); }
  for (int i = 0; i < 4000; i++) { uint8_t *x = malloc(zb); memcpy(x, both, zb); r = r * 1664525u + 1013904223u; x[(r >> 4) % 400u] = (uint8_t)(r >> 20); size_t q = 0; uint8_t *o = airOnly(x, zb, i & 1 ? "main0" : "other", &q); free(o); free(x); }
  printf("test_airlib: %d checks, %d wrong: %s\n", n, bad, bad ? "FAIL" : "PASS"); return bad != 0;
}
