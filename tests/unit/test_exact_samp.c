// Which samplers a shader uses only for reads that name their level (src/gfx/gfx_exact_samp.h), on code put together here.
// test_exact_samp <file>...: the same over real shader containers, as figures. No GPU.
#include <stdio.h>
#include "exec_sampler.h"
#include "gfx_exact_samp.h"

static int g_fail, g_ok;
#define CHECK(c, ...) do { if (c) g_ok++; else { g_fail++; printf("FAIL %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
static uint32_t c[256], n;
enum { S = 0x20, L = 0x24, LZ = 0x27, S_ENDPGM = 0xbf810000u };
static void mov(uint32_t d, uint32_t v) { c[n++] = 0xbe8003ffu | d << 16; c[n++] = v; }                    // s_mov_b32 sd, #v
static void movk(uint32_t d, uint32_t v) { c[n++] = 0xb0000000u | d << 16 | (v & 0xffffu); }               // s_movk_i32
static void inl(uint32_t d, uint32_t v) { c[n++] = 0xbe800380u | d << 16 | v; }                            // s_mov_b32 sd, 0..64
static void movs(uint32_t d, uint32_t s) { c[n++] = 0xbe800300u | d << 16 | s; }                           // s_mov_b32 sd, ss
static void load4(uint32_t d) { c[n++] = 0xf4080000u | d << 6; c[n++] = 125u << 25; }                      // s_load_dwordx4 from s0
static void and32(uint32_t d) { c[n++] = 0x87000000u | d << 16 | 1u << 8 | 2u; }                           // s_and_b32 sd, s2, s1
static void img(uint32_t op, uint32_t samp) { c[n++] = 0xf0000f08u | op << 18; c[n++] = 4u << 16 | (samp / 4u) << 21; }
static const uint32_t A[4] = {0x92u, 0x00fff000u, 0x18500000u, 0u}, B[4] = {0u, 0x00fff000u, 0x18500000u, 0u};
static void sampler(uint32_t d, const uint32_t w[4]) { for (uint32_t k = 0; k < 4u; k++) w[k] ? mov(d + k, w[k]) : inl(d + k, 0u); }
static ExecExactSamps scan(EsCount *k) {
  c[n++] = S_ENDPGM;
  const gpuProgram p = {.code = c, .words = n};
  ExecExactSamps o;
  if (k) memset(k, 0, sizeof *k);
  exactSampScan(&p, &o, k);
  n = 0;
  return o;
}
static int only(const ExecExactSamps *o, const uint32_t w[4]) { return o->state == EXEC_EXACT_KNOWN && o->n == 1u && !memcmp(o->w[0], w, 16); }
static int none(const ExecExactSamps *o, uint32_t state) { return o->state == state && !o->n; }

static int files(int argc, char **argv) {
  uint64_t shaders = 0, bad = 0, unsure = 0, listed = 0, r[3][4] = {{0}}, act[4] = {0}, samps[4] = {0};
  for (int a = 1; a < argc; a++) {
    FILE *f = fopen(argv[a], "rb");
    if (!f) { bad++; continue; }
    fseek(f, 0, SEEK_END); const size_t bytes = (size_t)ftell(f); rewind(f);
    void *b = malloc(bytes ? bytes : 1u);
    gpuProgram p; char why[160];
    const int ok = fread(b, 1, bytes, f) == bytes && gpuOpen(b, bytes, &p, why) == GPU_OK;
    fclose(f);
    if (ok) {
      ExecExactSamps o; EsCount k = {0};
      exactSampScan(&p, &o, &k);
      gpuClose(&p);
      shaders++; unsure += o.state == EXEC_EXACT_UNSURE; listed += o.n != 0u;
      for (int i = 0; i < 3; i++) for (int j = 0; j < 4; j++) r[i][j] += k.reads[i][j];
      for (uint32_t i = 0; i < k.n; i++) {   // reads that name their level, by what becomes of them
        const int scene = execSamplerBias(k.seen[i].w, 0, -4.0f) != execSamplerBias(k.seen[i].w, 0, 0.0f);
        int in = 0;
        for (uint32_t q = 0; q < o.n; q++) in |= !memcmp(o.w[q], k.seen[i].w, 16);
        const int how = !scene ? 0 : in ? 1 : (k.seen[i].kinds & ES_ORDINARY) ? 2 : 3;
        act[how] += k.seen[i].exact; samps[how] += k.seen[i].exact != 0u;
      }
    } else bad++;
    free(b);
  }
  printf("shaders %llu, not readable %llu, with a sampler listed %llu, unsure %llu\n", (unsigned long long)shaders, (unsigned long long)bad, (unsigned long long)listed, (unsigned long long)unsure);
  static const char *const kind[] = {"ordinary", "exact level", "top level"};
  for (int i = 0; i < 3; i++) printf("%-12s sampler from memory %llu, constant %llu, computed %llu\n", kind[i], (unsigned long long)r[i][0], (unsigned long long)r[i][1], (unsigned long long)r[i][2]);
  static const char *const how[] = {"no scene bias anyway", "FIXED", "OPEN: sampler also serves ordinary reads", "OPEN: shader unsure or list full"};
  for (int i = 0; i < 4; i++) printf("exact reads, constant sampler, %-42s %llu reads, %llu samplers\n", how[i], (unsigned long long)act[i], (unsigned long long)samps[i]);
  return 0;
}

int main(int argc, char **argv) {
  if (argc > 1) return files(argc, argv);
  ExecExactSamps o; EsCount k;
  sampler(8, A); img(L, 8); o = scan(&k);
  CHECK(only(&o, A) && k.reads[1][1] == 1u, "an exact read with a constant sampler is listed (state %u n %u)", o.state, o.n);
  sampler(8, A); img(LZ, 8); o = scan(NULL); CHECK(only(&o, A) && !o.shifted, "a top level read is listed, and takes no shift");
  sampler(8, A); img(S, 8); o = scan(NULL); CHECK(none(&o, EXEC_EXACT_KNOWN) && o.shifted == 1u, "an ordinary read is not listed, its sampler takes the shift (n %u, shifted %u)", o.n, o.shifted);
  sampler(8, A); img(L, 8); img(S, 8); o = scan(NULL); CHECK(none(&o, EXEC_EXACT_KNOWN), "exact, then ordinary, through one sampler: not listed (n %u)", o.n);
  sampler(8, A); img(S, 8); sampler(12, A); img(L, 12); o = scan(NULL); CHECK(none(&o, EXEC_EXACT_KNOWN), "the same words in other registers are one sampler (n %u)", o.n);
  sampler(8, A); sampler(12, B); img(L, 8); img(S, 12); o = scan(NULL); CHECK(only(&o, A) && o.shifted == 1u, "two samplers: only the exact one is listed, only the other takes the shift (n %u, shifted %u)", o.n, o.shifted);
  sampler(8, A); load4(12); img(L, 8); img(S, 12); o = scan(&k);
  CHECK(only(&o, A) && k.reads[0][0] == 1u, "an ordinary read with a sampler from memory changes nothing (state %u n %u)", o.state, o.n);
  sampler(8, A); sampler(12, B); and32(12); img(L, 8); img(S, 12); o = scan(NULL); CHECK(none(&o, EXEC_EXACT_UNSURE), "an ordinary read with an unknown sampler: unsure, nothing listed (state %u n %u)", o.state, o.n);
  sampler(8, A); and32(8); img(L, 8); o = scan(NULL); CHECK(none(&o, EXEC_EXACT_KNOWN), "an exact read with an unknown sampler is not listed");
  sampler(8, A); load4(8); img(L, 8); o = scan(NULL); CHECK(none(&o, EXEC_EXACT_KNOWN), "a load over the constants is seen");
  { uint32_t w[4] = {0xffff8092u, A[1], A[2], 0u};
    movk(8, 0x8092u); mov(9, w[1]); mov(10, w[2]); inl(11, 0u); img(L, 8); o = scan(NULL); CHECK(only(&o, w), "s_movk_i32 keeps its sign (%08x)", o.w[0][0]); }
  sampler(8, A); for (uint32_t i = 0; i < 4u; i++) movs(12 + i, 8 + i); img(L, 12); o = scan(NULL); CHECK(only(&o, A), "a copied sampler is followed");
  for (uint32_t i = 0; i < 9u; i++) { uint32_t w[4] = {0x92u + (i << 12), A[1], A[2], 0u}; sampler(8, w); img(L, 8); }
  o = scan(NULL); CHECK(o.state == EXEC_EXACT_UNSURE && o.n == 8u, "nine samplers: eight listed, the rest counted (state %u n %u)", o.state, o.n);
  { static const uint8_t junk[64] = {1, 2, 3};
    CHECK(!gfxExactSamps(junk, sizeof junk, 7u) && !gfxExactSamps(NULL, 0, 7u) && !gfxExactSamps(junk, sizeof junk, 0u), "what is no shader has no answer"); }
  printf("%d ok, %d failed\n", g_ok, g_fail);
  return g_fail != 0;
}
