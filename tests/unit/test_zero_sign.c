// test_zero_sign.c: the console's old multiply gives +0 where a factor is 0, also for 0 times a negative number, where the usual one gives -0. The translator may use the usual one where both factors are finite
// and nobody sees the sign of a zero. In the proven pixel form a picture's coordinate is such a place. Proof here: the same program once with the old and once with the usual multiply is translated to the same
// bytes where the sign cannot be seen, and to other bytes where it can. CPU only.
#define main test_alone_main
#include "test_alone.c"
#undef main
static uint8_t g_got[1u << 20]; static size_t g_len;
static int blob(const uint8_t *d, size_t len) { if (g_len + len <= sizeof g_got) memcpy(g_got + g_len, d, len); g_len += len; return 1; }
enum { COORD, NEIGHBOUR, BOTH, OUT, COMPARED, ENDLESS, KINDS };
static const char *const NAME[KINDS] = {"a coordinate", "a coordinate by way of the lane beside it", "a coordinate and an output", "an output", "a compared number", "a coordinate, one factor perhaps endless"};
static uint32_t g_big[640];
static size_t text(int kind, unsigned mul, uint32_t flags, uint8_t *out) {
  g_pixel = 1; start(); c[n++] = vop1(5, 1, V + 0); c[n++] = vop1(5, 2, V + 0 + 1);          // two whole numbers as floats: finite, either sign
  if (kind == ENDLESS) c[n++] = vop1(0x2a, 2, V + 2);                            // 1 / x
  c[n++] = vop2(mul, 6, V + 1, 2); c[n++] = vop1(5, 7, V + 0); c[n++] = vop1(5, 8, V + 0 + 1);
  if (kind == NEIGHBOUR) { c[n++] = vop1(1, 6, 250); c[n++] = 6u | 0xb1u << 8 | 0xffu << 24; }
  if (kind == OUT) c[n++] = vop1(1, 9, V + 6);
  else {
    const unsigned op = kind == COMPARED ? 0x28u : 0x20u;   // image_sample, _c: the first number is the one compared with
    c[n++] = 0xf0000000u | op << 18 | 1u << 8 | 1u << 3; c[n++] = 6u | 12u << 8 | 10u << 16 | 12u << 21; c[n++] = 0xbf8c0000u; c[n++] = vop1(1, 9, V + 12);
  }
  c[n++] = vop1(1, 10, V + (kind == BOTH ? 6 : 9)); c[n++] = 0xf800180fu; c[n++] = 9u | 10u << 8 | 9u << 16 | 9u << 24; c[n++] = 0xbf810000u;
  memcpy(g_big, c, n * 4u);
  gpuInit init[] = {{GPU_IN_USER, 0, 8, 8, 0}, {GPU_IN_POS, 1, 0, 1, 0}, {GPU_IN_POS, 1, 1, 1, 1}}; gpuProgram p; memset(&p, 0, sizeof p);
  p.stage = GPU_PIXEL; p.code = g_big; p.words = n; p.flags = GPU_F_DX10_CLAMP | flags; p.float_mode = 0xc0; p.sgprs = 64; p.vgprs = 16; p.init = init; p.ninit = 3; p.user_words = 8; p.group[0] = 64; p.group[1] = p.group[2] = 1; p.export_format[0] = 9;
  gpuOptions o = {.fast_math = 1, .native_bind = 1, .disable_hw_rt = 1, .tg64_mode = 2, .compact_attrs = 1}; gpuResult r = {0}; g_len = 0;
  gpuCompile(&p, &o, &r); if (!g_len || g_len > sizeof g_got) { printf("test_zero_sign: %s: refused, %s\n", NAME[kind], r.why); gpuFree(&r); return 0; }
  gpuFree(&r); memcpy(out, g_got, g_len); return g_len;
}
int main(void) {
  setenv("XNATIVE_GPUC2", "1", 1); setenv("XNATIVE_MSC_PS", "1", 1); gpuc2DxilBlobTap = blob; static uint8_t a[sizeof g_got], b[sizeof g_got]; int bad = 0;
  for (int form = 0; form < 2; form++) for (int k = 0; k < KINDS; k++) {
    const uint32_t f = form ? GPU_F_PROVEN : 0u; const size_t la = text(k, 7, f, a), lb = text(k, 8, f, b); const int same = la && la == lb && !memcmp(a, b, la), want = form && (k == COORD || k == NEIGHBOUR);
    const int ok = la && lb && same == want; bad += !ok; printf("test_zero_sign: %s form, %s: the old multiply %s%s\n", form ? "proven" : "usual", NAME[k], same ? "became the usual one" : "keeps its test", ok ? "" : "   WRONG");
  }
  return bad != 0;
}
