// Exec_hdr_core.h: the colour maths of HDR output (XNATIVE_HDR), once for the GPU and once for tests and picture dumps: exec_kernels.inc
// takes the text of XN_HDR_CORE into the Metal source, xn_hdr.h compiles the same text as C. So everything inside the macro is plain
// scalar code that both languages read: no preprocessor lines, no literals in quotes.
// The game's HDR scene plane is HDR10: BT.2020 primaries, SMPTE ST 2084 (PQ) code values. The window's layer is extended sRGB in half
// floats, where 1.0 is the white of every other window on the screen and brighter values use the screen's headroom. So a pixel goes PQ
// code -> nits -> multiples of `white` nits -> BT.709 primaries (negative where a colour lies outside of them) -> a power curve,
// continued above 1 and mirrored below 0. The game's menus and HUD come as an ordinary sRGB plane and are blended over that with the same
// statement as without HDR, so they look the same.
// Why a power curve and not the sRGB one: the game's HDR picture is what its SDR picture looks like on a screen with a plain gamma, while
// every SDR window here is shown with the sRGB curve, which is far brighter near black. With the sRGB curve HDR has only 0.11 of SDR's
// light at code 4, 0.34 at 16, 0.72 at 40, 0.91 at 124; with gamma 2.3 it is 0.9 to 1.06 from code 6 up.
XN_HDR_CORE(
static inline float xnPqNits(float e) {   /* ST 2084 EOTF: code value 0..1 to nits 0..10000 */
  const float p = (float)pow(e < 0.0f ? 0.0f : e > 1.0f ? 1.0f : e, 1.0f / 78.84375f);
  const float n = p > 0.8359375f ? p - 0.8359375f : 0.0f;
  return 10000.0f * (float)pow(n / (18.8515625f - 18.6875f * p), 1.0f / 0.1593017578125f);
}
/* Linear BT.2020 to linear BT.709 (ITU-R BT.2087). */
static inline float xnHdrRed(float r, float g, float b) { return 1.660491f * r - 0.587641f * g - 0.072850f * b; }
static inline float xnHdrGreen(float r, float g, float b) { return 1.132900f * g - 0.124550f * r - 0.008350f * b; }
static inline float xnHdrBlue(float r, float g, float b) { return 1.118730f * b - 0.018151f * r - 0.100579f * g; }
static inline float xnHdrOut(float x, float gamma) {  /* gamma 0: the sRGB curve, the light exactly as the game says */
  const float a = x < 0.0f ? -x : x;
  const float y = gamma > 0.0f ? (float)pow(a, 1.0f / gamma) : a <= 0.0031308f ? a * 12.92f : 1.055f * (float)pow(a, 1.0f / 2.4f) - 0.055f;
  return x < 0.0f ? -y : y;
}
)
