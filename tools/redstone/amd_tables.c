// amd_tables.c: asks AMD's own function for the sizes of the network's tables and the number of groups of every step for a picture size, and copies the weights out.
// Runs that one pure function (no calls, no system) out of AMD's Windows file, in an x86 program under Rosetta. The addresses belong to the file make.sh checks by its sum.
// usage: amd_tables file.dll out-dir WxH...
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
enum { SIZE_FN = 0x80bb0, WEIGHTS = 0xdf80b0, WEIGHTS_N = 0xa29d80, IMAGE = 0x2400000, OUT_N = (92 + 191) * 16 };
static int put(const char *dir, const char *name, const void *p, size_t n) {
  char f[4096]; snprintf(f, sizeof f, "%s/%s", dir, name);
  FILE *o = fopen(f, "wb"); if (!o) { perror(f); return 1; }
  const int bad = fwrite(p, 1, n, o) != n; return fclose(o) || bad;
}
int main(int c, char **v) {
  if (c < 3) return 2;
  FILE *f = fopen(v[1], "rb"); if (!f) { perror(v[1]); return 1; }
  fseek(f, 0, SEEK_END); const long n = ftell(f); rewind(f);
  unsigned char *d = malloc((size_t)n); if (!d || fread(d, 1, (size_t)n, f) != (size_t)n) return 1;
  fclose(f);
  const unsigned pe = *(unsigned *)(d + 0x3c), sections = *(unsigned short *)(d + pe + 6), at = pe + 24 + *(unsigned short *)(d + pe + 20);
  unsigned char *m = mmap(0, IMAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  if (m == MAP_FAILED) return 1;
  unsigned code = 0, code_n = 0;
  for (unsigned i = 0; i < sections; i++) {
    const unsigned *s = (unsigned *)(d + at + i * 40 + 8), len = s[2] < s[0] ? s[2] : s[0];   // size, address, size in the file, place in the file
    if (s[1] + (size_t)len > IMAGE || s[3] + (size_t)len > (size_t)n) return 1;
    memcpy(m + s[1], d + s[3], len);
    if (!i) { code = s[1]; code_n = s[0]; }
  }
  if (put(v[2], "weights.bin", m + WEIGHTS, WEIGHTS_N)) return 1;
  if (mprotect(m + (code & ~0xfffu), (code_n + 0x1fff) & ~0xfffu, PROT_READ | PROT_EXEC)) { perror("mprotect"); return 1; }
  for (int i = 3; i < c; i++) {
    unsigned w, h; if (sscanf(v[i], "%ux%u", &w, &h) != 2) return 2;
    static unsigned char o[0x4000]; memset(o, 0, sizeof o);
    ((__attribute__((ms_abi)) void (*)(unsigned, unsigned, void *))(m + SIZE_FN))(w, h, o);
    for (int k = 0; k < 191; k++) memset(o + (92 + k) * 16 + 13, 0, 3);   // one byte counts
    char name[64]; snprintf(name, sizeof name, "%ux%u.table", w, h);
    if (put(v[2], name, o, OUT_N)) return 1;
  }
  return 0;
}
