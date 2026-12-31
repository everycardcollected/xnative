// exec_fg_cam.h: the title's own camera (gCameraCB) -> MTL4FXFrameInterpolator worldToViewMatrix / viewToClipMatrix, and the FFX
// frameTimeDelta -> fi.deltaTime. Header-only C, no framework dependency: shared by exec_metal.m (the gCameraCB capture, the guide
// snapshot, t_present2) and tests/unit/test_fg_cam.c.
// Every 4x4 here is column-major, simd_float4x4 compatible: element (row r, column c) at m[c * 4 + r]. gCameraCB stores its matrices like
// that too, so its floats are copied without a transpose.
// gCameraCB (>= 480 B, little-endian, offsets from the CBV base):
// +0x000 worldToView V (rotation R in the upper 3x3)
// +0x040 viewToClip P (perspective, reverse-Z, maybe jittered)
// +0x080 viewInverse
// +0x0C0 camBase float4
// +0x0D0 worldOrigin float3 + int16 originTileX (+0x0DC), originTileY (+0x0DE)  (32 m tiled origin rebasing)
// +0x160 viewProj = P * V_camrel (V with column 3 = (0,0,0,1))
// +0x1A0 prevViewProj: current camera-relative point -> previous clip = P_{t-1} * [R_{t-1} | R_{t-1} * (P_world(t) - P_world(t-1))]
// The continuous camera position is P_world = (32 * tileX + worldOrigin.x, 32 * tileY + worldOrigin.y, worldOrigin.z) in double. MetalFX
// wants a world-to-view whose translation moves with the camera and never jumps: we keep a double anchor (set on reset / first frame / >
// 512 m away, which also asks for a history reset, since Apple's interpolator keeps the last matrices inside; an owner of his own
// matrices can carry them over with xn_fg_cam_move_anchor) and feed t_view = -(R * (P_world - anchor)), rounded to float once.
// Checks, all of them every frame; any failure gives identity matrices = "not supplied":
// C1 storage order: P.c3.w == 0 and |P.c2.w| == 1 (a row-major read puts near / nf/(f-n) in c2.w instead).
// C2 agreement with FFX: |P.c1.y| == 1 / tan(fov / 2) (rel 1e-3); |P.c1.y / P.c0.x| == 16/9 or render_w / render_h (rel 1e-3); P.c2.xy
// either ~0 (unjittered) or == 2 * |jitter| / render size per axis (1e-5, either sign).
// C3 depth: z_ndc of the view-space points at distance near / far in front of the camera (w = |c2.w| * d > 0) is 1 / 0 (reversed) or 0 /
// 1 (forward), within 1e-3; far = +inf (or an infinite P) uses the d -> inf limit c2.z / c2.w. The zero pattern c0.yzw, c1.xzw, c3.xy ==
// 0 (1e-5); |c2.w| == 1 (1e-5).
// C4 V is rigid: max |R^T R - I| < 1e-3, |det R - 1| < 1e-3 (no mirror), bottom row (0,0,0,1) within 1e-5; and P * V_camrel == viewProj
// within 1e-3 (every element).
// C5 previous frame: prevViewProj(t) agrees with the previous frame's own P / R and our P_world (col 0..2: 1e-3 absolute; col 3: 1e-3
// relative to max(1, |expected|_inf)); the previous P either as stored or with its jitter removed. Skipped on the first frame, after a
// rejected frame, and on reset_hint (camera cut).
// Plus a finiteness guard over every float used (FFX far may be +inf) and FFX range checks (near > 0, far > near, 0 < fov < pi, render
// size > 0).
#pragma once
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

// FFX frameTimeDelta (ffxDispatchDescUpscale +0x190, milliseconds). EXEC_COPY_SCALE.to_va: low 32 bits = the reactive texture handle,
// high 32 bits = the float bits of the frameTimeDelta (0: not supplied). A value is used only when finite and in [1, 250] ms; anything
// else reads as 0 (fallback to the CPU interval).
#define XN_FG_FTD_MIN_MS 1.0f
#define XN_FG_FTD_MAX_MS 250.0f
static inline float xn_fg_ftd_sanitize_ms(float ms) {
  return (isfinite(ms) && ms >= XN_FG_FTD_MIN_MS && ms <= XN_FG_FTD_MAX_MS) ? ms : 0.0f;
}
static inline float xn_fg_ftd_unpack(uint64_t to_va) {
  const uint32_t b = (uint32_t)(to_va >> 32);
  float ms;
  memcpy(&ms, &b, sizeof ms);
  return xn_fg_ftd_sanitize_ms(ms);
}

static inline void xn_fg_m4d_identity(double o[16]) {
  memset(o, 0, 16 * sizeof o[0]);
  o[0] = o[5] = o[10] = o[15] = 1.0;
}
static inline void xn_fg_m4f_identity(float o[16]) {
  memset(o, 0, 16 * sizeof o[0]);
  o[0] = o[5] = o[10] = o[15] = 1.0f;
}
static inline void xn_fg_m4d_mul(const double a[16], const double b[16], double o[16]) {   // o = a * b (o may alias)
  double t[16];
  for (int c = 0; c < 4; c++)
    for (int r = 0; r < 4; r++) {
      double s = 0.0;
      for (int k = 0; k < 4; k++) s += a[k * 4 + r] * b[c * 4 + k];
      t[c * 4 + r] = s;
    }
  memcpy(o, t, sizeof t);
}
static inline void xn_fg_m4d_mul_vec(const double m[16], const double v[4], double o[4]) {   // o = m * v
  double t[4];
  for (int r = 0; r < 4; r++) t[r] = m[r] * v[0] + m[4 + r] * v[1] + m[8 + r] * v[2] + m[12 + r] * v[3];
  memcpy(o, t, sizeof t);
}
static inline void xn_fg_m4f_transpose(const float m[16], float o[16]) {
  float t[16];
  for (int c = 0; c < 4; c++)
    for (int r = 0; r < 4; r++) t[r * 4 + c] = m[c * 4 + r];
  memcpy(o, t, sizeof t);
}
static inline void xn_fg_m4f_to_d(const float m[16], double o[16]) { for (int i = 0; i < 16; i++) o[i] = m[i]; }
// General inverse (cofactors; layout-agnostic since inv(M^T) = inv(M)^T). Returns 0 (o = identity) when singular or
// non-finite.
static inline int xn_fg_m4d_inverse(const double m[16], double o[16]) {
  double v[16];
  v[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
  v[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
  v[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
  v[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
  v[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
  v[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
  v[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
  v[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
  v[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
  v[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
  v[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
  v[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
  v[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
  v[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
  v[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
  v[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
  const double det = m[0] * v[0] + m[1] * v[4] + m[2] * v[8] + m[3] * v[12];
  if (!isfinite(det) || fabs(det) < 1e-300) { xn_fg_m4d_identity(o); return 0; }
  const double inv = 1.0 / det;
  for (int i = 0; i < 16; i++) o[i] = v[i] * inv;
  return 1;
}

enum {
  XN_FG_CAM_CB_W2V = 0x000, XN_FG_CAM_CB_V2C = 0x040, XN_FG_CAM_CB_VINV = 0x080, XN_FG_CAM_CB_CAMBASE = 0x0C0,
  XN_FG_CAM_CB_WORIGIN = 0x0D0, XN_FG_CAM_CB_TILE_X = 0x0DC, XN_FG_CAM_CB_TILE_Y = 0x0DE, XN_FG_CAM_CB_VP = 0x160,
  XN_FG_CAM_CB_PREV_VP = 0x1A0,
  XN_FG_CAM_CB_MIN_BYTES = 0x1E0,   // through prevViewProj
  XN_FG_CAM_CB_MAX_BYTES = 0x200    // the most any reader looks at
};
// Each returns 0 (outputs untouched) when the field is not entirely inside [0, bytes) or cb is NULL.
static inline int xn_fg_cam_cb_m4(const uint8_t *cb, uint32_t bytes, uint32_t off, float out[16]) {
  if (!cb || off > bytes || bytes - off < 64u) return 0;
  memcpy(out, cb + off, 64);
  return 1;
}
static inline int xn_fg_cam_cb_cam_base(const uint8_t *cb, uint32_t bytes, float out[4]) {
  if (!cb || bytes < XN_FG_CAM_CB_CAMBASE + 16u) return 0;
  memcpy(out, cb + XN_FG_CAM_CB_CAMBASE, 16);
  return 1;
}
// worldOrigin float3 @+0x0D0, originTileX int16 @+0x0DC (low half of the dword), originTileY int16 @+0x0DE.
static inline int xn_fg_cam_cb_origin(const uint8_t *cb, uint32_t bytes, float wo[3], int16_t *tile_x, int16_t *tile_y) {
  if (!cb || bytes < XN_FG_CAM_CB_WORIGIN + 16u) return 0;
  memcpy(wo, cb + XN_FG_CAM_CB_WORIGIN, 12);
  memcpy(tile_x, cb + XN_FG_CAM_CB_TILE_X, 2);
  memcpy(tile_y, cb + XN_FG_CAM_CB_TILE_Y, 2);
  return 1;
}
#define XN_FG_CAM_TILE_M 32.0
static inline void xn_fg_cam_world_pos(const float wo[3], int16_t tile_x, int16_t tile_y, double out[3]) {
  out[0] = XN_FG_CAM_TILE_M * (double)tile_x + (double)wo[0];
  out[1] = XN_FG_CAM_TILE_M * (double)tile_y + (double)wo[1];
  out[2] = (double)wo[2];
}

// Every field of one CB image, plus which ones were inside the bytes read.
enum {
  XN_FG_CAM_HAVE_V = 1u, XN_FG_CAM_HAVE_P = 2u, XN_FG_CAM_HAVE_VINV = 4u, XN_FG_CAM_HAVE_CAMBASE = 8u,
  XN_FG_CAM_HAVE_ORIGIN = 16u, XN_FG_CAM_HAVE_VP = 32u, XN_FG_CAM_HAVE_PREV_VP = 64u, XN_FG_CAM_HAVE_ALL = 127u
};
typedef struct {
  float v[16], p[16], vinv[16], vp[16], prev_vp[16], cam_base[4], wo[3];
  int16_t tile_x, tile_y;
  uint32_t have;
} XnFgCamCb;
static inline void xn_fg_cam_cb_parse(const uint8_t *cb, uint32_t bytes, XnFgCamCb *o) {
  memset(o, 0, sizeof *o);
  o->have |= xn_fg_cam_cb_m4(cb, bytes, XN_FG_CAM_CB_W2V, o->v) ? XN_FG_CAM_HAVE_V : 0u;
  o->have |= xn_fg_cam_cb_m4(cb, bytes, XN_FG_CAM_CB_V2C, o->p) ? XN_FG_CAM_HAVE_P : 0u;
  o->have |= xn_fg_cam_cb_m4(cb, bytes, XN_FG_CAM_CB_VINV, o->vinv) ? XN_FG_CAM_HAVE_VINV : 0u;
  o->have |= xn_fg_cam_cb_cam_base(cb, bytes, o->cam_base) ? XN_FG_CAM_HAVE_CAMBASE : 0u;
  o->have |= xn_fg_cam_cb_origin(cb, bytes, o->wo, &o->tile_x, &o->tile_y) ? XN_FG_CAM_HAVE_ORIGIN : 0u;
  o->have |= xn_fg_cam_cb_m4(cb, bytes, XN_FG_CAM_CB_VP, o->vp) ? XN_FG_CAM_HAVE_VP : 0u;
  o->have |= xn_fg_cam_cb_m4(cb, bytes, XN_FG_CAM_CB_PREV_VP, o->prev_vp) ? XN_FG_CAM_HAVE_PREV_VP : 0u;
}

// reject_mask bits (0 = every check passed).
enum {
  XN_FG_CAM_REJ_SHORT_CB = 1u << 0,      // CB shorter than XN_FG_CAM_CB_MIN_BYTES (or NULL)
  XN_FG_CAM_REJ_NONFINITE = 1u << 1,     // NaN / Inf in a float used (CB or FFX; FFX far may be +inf)
  XN_FG_CAM_REJ_FFX = 1u << 2,           // FFX camera out of range (near <= 0, far <= near, fov not in (0, pi), size 0)
  XN_FG_CAM_REJ_C1_LAYOUT = 1u << 3,     // C1: P.c3.w != 0 or |P.c2.w| != 1 (transposed / not a perspective P)
  XN_FG_CAM_REJ_C2_FY = 1u << 4,         // C2: |P.c1.y| != 1 / tan(fov / 2)
  XN_FG_CAM_REJ_C2_ASPECT = 1u << 5,     // C2: |P.c1.y / P.c0.x| is neither 16/9 nor render_w / render_h
  XN_FG_CAM_REJ_C2_JITTER = 1u << 6,     // C2: P.c2.xy jittered but not by the FFX jitter
  XN_FG_CAM_REJ_C3_HAND = 1u << 7,       // C3: |P.c2.w| != 1 (1e-5)
  XN_FG_CAM_REJ_C3_NEAR = 1u << 8,       // C3: z_ndc(near) != 1 (reversed) / 0 (forward)
  XN_FG_CAM_REJ_C3_FAR = 1u << 9,        // C3: z_ndc(far) != 0 (reversed) / 1 (forward)
  XN_FG_CAM_REJ_C3_ZERO = 1u << 10,      // C3: non-zero where a perspective P has zeros
  XN_FG_CAM_REJ_C4_ORTHO = 1u << 11,     // C4: R not orthonormal
  XN_FG_CAM_REJ_C4_DET = 1u << 12,       // C4: det R != +1 (mirror)
  XN_FG_CAM_REJ_C4_AFFINE = 1u << 13,    // C4: V bottom row != (0,0,0,1)
  XN_FG_CAM_REJ_C4_CLOSURE = 1u << 14,   // C4: P * V_camrel != viewProj
  XN_FG_CAM_REJ_C5_PREV_VP = 1u << 15,   // C5: prevViewProj disagrees with the previous frame + our P_world delta
};
// Bits that make this frame unusable as the next frame's C5 reference (the CB matrices themselves are bad).
#define XN_FG_CAM_REJ_PREV_BLOCK                                                                                        \
  (XN_FG_CAM_REJ_SHORT_CB | XN_FG_CAM_REJ_NONFINITE | XN_FG_CAM_REJ_C1_LAYOUT | XN_FG_CAM_REJ_C3_HAND |                 \
   XN_FG_CAM_REJ_C4_ORTHO | XN_FG_CAM_REJ_C4_DET | XN_FG_CAM_REJ_C4_AFFINE | XN_FG_CAM_REJ_C4_CLOSURE)

#define XN_FG_CAM_TOL_C1_W 1e-6       // |P.c3.w|
#define XN_FG_CAM_TOL_C1_HAND 1e-5    // ||P.c2.w| - 1| (C1 and C3)
#define XN_FG_CAM_TOL_FY 1e-3         // relative
#define XN_FG_CAM_TOL_ASPECT 1e-3     // relative
#define XN_FG_CAM_JITTER_ZERO 1e-6    // |P.c2.x|, |P.c2.y| below this = unjittered
#define XN_FG_CAM_TOL_JITTER 1e-5     // NDC
#define XN_FG_CAM_TOL_Z 1e-3
#define XN_FG_CAM_TOL_ZERO 1e-5
#define XN_FG_CAM_TOL_ORTHO 1e-3
#define XN_FG_CAM_TOL_DET 1e-3
#define XN_FG_CAM_TOL_AFFINE 1e-5
#define XN_FG_CAM_TOL_CLOSURE 1e-3
#define XN_FG_CAM_TOL_PREV 1e-3
#define XN_FG_CAM_REANCHOR_M 512.0
#define XN_FG_CAM_TELEPORT_M 10.0

// The FFX upscale camera of the same frame.
typedef struct {
  float cam_near, cam_far, fov_rad;   // metres, metres (+inf allowed), vertical FOV radians
  float jitter[2];                    // render pixels
  uint32_t render_w, render_h;
  int depth_reversed;
} XnFgCamFfx;

// One validated frame for MetalFX. valid == 0 -> both matrices are identity (MetalFX "not supplied").
typedef struct {
  float world_to_view[16];   // column-major == simd_float4x4 columns[0..3]; R from the CB, t = -(R (pos - anchor))
  float view_to_clip[16];    // column-major; the CB P with its jitter (c2.xy) removed
  float aspect;              // |P.c1.y / P.c0.x| (== fi.aspectRatio)
  float jitter_ndc[2];       // the NDC jitter removed from P (0 when the CB P is unjittered)
  double world_pos[3];       // continuous 64-bit camera position (32 m tiles resolved)
  double anchor[3];          // the anchor world_to_view is relative to
  uint64_t guide_seq;
  int valid;
  int anchor_moved;          // 1: need_reset only because the camera drove too far from the anchor, no cut (xn_fg_cam_resets)
  int jittered;
  uint32_t reject_mask;
} XnFgCamMat;

// Per-stream state (owned by one thread). Zero-initialise (xn_fg_cam_state_init).
typedef struct {
  double anchor[3];
  int has_anchor;
  float prev_v[16], prev_p[16];   // previous structurally valid frame's CB V and P (C5)
  double prev_pos[3];
  int has_prev;
  int last_fed_valid;              // valid <-> identity transitions force a history reset
  double reanchor_m;               // 0 = XN_FG_CAM_REANCHOR_M (512 m)
  double teleport_m;               // 0 = XN_FG_CAM_TELEPORT_M (10 m/frame); < 0 disables teleport check
  uint64_t frames, frames_ok, frames_fallback, reanchors, teleports, prev_vp_checked, prev_vp_mismatch;
} XnFgCamState;
static inline void xn_fg_cam_state_init(XnFgCamState *st) { memset(st, 0, sizeof *st); }
// Reset temporal continuity (e.g. after 2D menu / loading screens without 3D guides) while keeping lifetime counters.
static inline void xn_fg_cam_state_reset_history(XnFgCamState *st) {
  st->has_prev = 0;
  st->has_anchor = 0;
  st->last_fed_valid = 0;
}

// Diagnostic metrics for one CB (xn_fg_cam_cb_stats). Unavailable metrics (field outside the bytes read, no FFX,
// no previous frame) are NaN.
typedef struct {
  float ortho_err;       // max |R^T R - I|
  float det;             // det R
  float fy, fy_ffx;      // |P.c1.y|, 1 / tan(fov / 2)
  float near_ndc, far_ndc;
  float aspect;          // |P.c1.y / P.c0.x|
  float hand;            // P.c2.w (-1 right-handed -Z forward, +1 left-handed +Z forward)
  float zero_err;        // max |zero-pattern element| of P
  float jitter_ndc[2];   // P.c2.xy / P.c2.w
  float closure_vp;      // max |P * V_camrel - viewProj|
  float prev_closure;    // C5 error (NaN when not checked)
  float vinv_err;        // max |V * viewInverse - I| (informational: is +0x080 the inverse of +0x000?)
  float v_t[3];          // the CB V translation (0 = camera-relative, else sector / absolute)
  float cam_base[3];
  double world_pos[3];
  int16_t tile_x, tile_y;
  uint32_t reject_mask;
  int finite;            // 1 = the finiteness guard passed
  int prev_checked;      // 1 = C5 ran
} XnFgCamCbStats;

static inline int xn_fg_cam_finite_(const float *f, int n) {
  for (int i = 0; i < n; i++)
    if (!isfinite(f[i])) return 0;
  return 1;
}
// z_ndc of the view-space point at distance d in front of the camera (z_view = sign(c2.w) * d); d = +inf -> limit.
static inline double xn_fg_cam_z_ndc_(const float p[16], double d) {
  if (p[11] == 0.0f || !(d > 0.0)) return NAN;
  if (isinf(d)) return (double)p[10] / (double)p[11];
  const double zv = (p[11] < 0.0f ? -1.0 : 1.0) * d;
  const double w = (double)p[11] * zv + (double)p[15];
  return w != 0.0 ? ((double)p[10] * zv + (double)p[14]) / w : NAN;
}
static inline void xn_fg_cam_rot_(const float v[16], double r[3][3]) {   // r[row][col] = V upper 3x3
  for (int i = 0; i < 3; i++)
    for (int j = 0; j < 3; j++) r[i][j] = (double)v[j * 4 + i];
}
// C5 closure of the current CB against the previous frame (prev P, prev V rotation, prev position).
static inline double xn_fg_cam_prev_closure_(const float prev_p[16], const float prev_v[16], const double prev_pos[3],
                                             const double pos[3], const float prev_vp[16]) {
  double pp[16], vcr[16], m[16], r[3][3];
  xn_fg_m4f_to_d(prev_p, pp);
  xn_fg_m4f_to_d(prev_v, vcr);
  vcr[12] = vcr[13] = vcr[14] = 0.0;
  vcr[15] = 1.0;
  xn_fg_cam_rot_(prev_v, r);
  const double d[3] = {pos[0] - prev_pos[0], pos[1] - prev_pos[1], pos[2] - prev_pos[2]};
  for (int i = 0; i < 3; i++) vcr[12 + i] = r[i][0] * d[0] + r[i][1] * d[1] + r[i][2] * d[2];
  xn_fg_m4d_mul(pp, vcr, m);
  double err = 0.0, big = 1.0;
  for (int i = 0; i < 12; i++) err = fmax(err, fabs(m[i] - (double)prev_vp[i]));
  for (int i = 12; i < 16; i++) big = fmax(big, fabs(m[i]));
  for (int i = 12; i < 16; i++) err = fmax(err, fabs(m[i] - (double)prev_vp[i]) / big);
  return isfinite(err) ? err : INFINITY;
}

// Cheap structural pre-filter for fg_cam_cb_probe: rejects most buffers that are not gCameraCB in ~25 FP ops without the FFX parameters.
// xn_fg_cam_validate_and_build() still runs every check.
static inline int xn_fg_cam_quick_check(const uint8_t *cb, uint32_t bytes) {
  if (!cb || bytes < XN_FG_CAM_CB_MIN_BYTES) return 0;
  float v[16], p[16], vp0[4];
  memcpy(v, cb + XN_FG_CAM_CB_W2V, 64);
  memcpy(p, cb + XN_FG_CAM_CB_V2C, 64);
  memcpy(vp0, cb + XN_FG_CAM_CB_VP, 16);
  if (!xn_fg_cam_finite_(p, 16) || !xn_fg_cam_finite_(v, 16) || !xn_fg_cam_finite_(vp0, 4)) return 0;
  if (!(fabsf(p[15]) < 1e-5f) || !(fabsf(fabsf(p[11]) - 1.0f) < 1e-4f)) return 0;
  if (!(fabsf(p[0]) > 0.05f) || !(fabsf(p[5]) > 0.05f)) return 0;
  static const int kZ[8] = {1, 2, 3, 4, 6, 7, 12, 13};
  for (int i = 0; i < 8; i++)
    if (!(fabsf(p[kZ[i]]) < 1e-4f)) return 0;
  if (!(fabsf(v[3]) + fabsf(v[7]) + fabsf(v[11]) < 1e-4f) || !(fabsf(v[15] - 1.0f) < 1e-4f)) return 0;
  const float n0 = v[0] * v[0] + v[1] * v[1] + v[2] * v[2];
  const float n1 = v[4] * v[4] + v[5] * v[5] + v[6] * v[6];
  const float d01 = v[0] * v[4] + v[1] * v[5] + v[2] * v[6];
  if (!(fabsf(n0 - 1.0f) < 1e-2f) || !(fabsf(n1 - 1.0f) < 1e-2f) || !(fabsf(d01) < 1e-2f)) return 0;
  // Column 0 of P * V_camrel must match viewProj column 0.
  const float c0 = p[0] * v[0] + p[8] * v[2];
  const float c1 = p[5] * v[1] + p[9] * v[2];
  const float c2 = p[10] * v[2];
  const float c3 = p[11] * v[2];
  if (!(fabsf(c0 - vp0[0]) < 1e-2f) || !(fabsf(c1 - vp0[1]) < 1e-2f) ||
      !(fabsf(c2 - vp0[2]) < 1e-2f) || !(fabsf(c3 - vp0[3]) < 1e-2f))
    return 0;
  return 1;
}

// C1 to C5 over a parsed CB. st (nullable) supplies the previous frame for C5 and is never modified.
static inline uint32_t xn_fg_cam_eval(const XnFgCamState *st, const XnFgCamCb *c, const XnFgCamFfx *ffx, int reset_hint,
                                      XnFgCamCbStats *s) {
  uint32_t rej = 0;
  memset(s, 0, sizeof *s);
  s->ortho_err = s->det = s->fy = s->fy_ffx = s->near_ndc = s->far_ndc = s->aspect = s->hand = NAN;
  s->zero_err = s->jitter_ndc[0] = s->jitter_ndc[1] = s->closure_vp = s->prev_closure = s->vinv_err = NAN;
  s->v_t[0] = s->v_t[1] = s->v_t[2] = s->cam_base[0] = s->cam_base[1] = s->cam_base[2] = NAN;
  s->world_pos[0] = s->world_pos[1] = s->world_pos[2] = NAN;
  s->tile_x = c->tile_x;
  s->tile_y = c->tile_y;
  const uint32_t h = c->have;
  if ((h & XN_FG_CAM_HAVE_ALL) != XN_FG_CAM_HAVE_ALL) rej |= XN_FG_CAM_REJ_SHORT_CB;
  // Finiteness guard: every float the checks or the output use.
  int fin = 1;
  if (h & XN_FG_CAM_HAVE_V) fin &= xn_fg_cam_finite_(c->v, 16);
  if (h & XN_FG_CAM_HAVE_P) fin &= xn_fg_cam_finite_(c->p, 16);
  if (h & XN_FG_CAM_HAVE_VP) fin &= xn_fg_cam_finite_(c->vp, 16);
  if (h & XN_FG_CAM_HAVE_PREV_VP) fin &= xn_fg_cam_finite_(c->prev_vp, 16);
  if (h & XN_FG_CAM_HAVE_ORIGIN) fin &= xn_fg_cam_finite_(c->wo, 3);
  if (ffx) {
    fin &= isfinite(ffx->cam_near) && !isnan(ffx->cam_far) && isfinite(ffx->fov_rad) && isfinite(ffx->jitter[0]) &&
           isfinite(ffx->jitter[1]);
    if (!(ffx->cam_near > 0.0f) || !(ffx->cam_far > ffx->cam_near) || !(ffx->fov_rad > 0.0f) ||
        !(ffx->fov_rad < 3.14159265f) || !ffx->render_w || !ffx->render_h)
      rej |= XN_FG_CAM_REJ_FFX;
  } else {
    rej |= XN_FG_CAM_REJ_FFX;
  }
  s->finite = fin;
  if (!fin) rej |= XN_FG_CAM_REJ_NONFINITE;
  const int ffx_ok = ffx && !(rej & XN_FG_CAM_REJ_FFX) && isfinite(ffx->fov_rad);
  if (ffx_ok) s->fy_ffx = (float)(1.0 / tan(0.5 * (double)ffx->fov_rad));
  if (h & XN_FG_CAM_HAVE_CAMBASE) memcpy(s->cam_base, c->cam_base, sizeof s->cam_base);

  if (h & XN_FG_CAM_HAVE_P) {
    const float *p = c->p;
    s->hand = p[11];
    // C1: column-major perspective.
    if (!(fabs((double)p[15]) < XN_FG_CAM_TOL_C1_W) || !(fabs(fabs((double)p[11]) - 1.0) < XN_FG_CAM_TOL_C1_HAND))
      rej |= XN_FG_CAM_REJ_C1_LAYOUT;
    // C2: FFX FOV, aspect, jitter.
    const double fy = fabs((double)p[5]), fx = fabs((double)p[0]);
    s->fy = (float)fy;
    if (!ffx_ok || !(fabs(fy - (double)s->fy_ffx) / (double)s->fy_ffx < XN_FG_CAM_TOL_FY)) rej |= XN_FG_CAM_REJ_C2_FY;
    const double asp = fx > 0.0 ? fy / fx : NAN;
    s->aspect = (float)asp;
    const double a169 = 16.0 / 9.0, arender = (ffx && ffx->render_h) ? (double)ffx->render_w / ffx->render_h : NAN;
    if (!(fabs(asp - a169) / a169 < XN_FG_CAM_TOL_ASPECT) && !(fabs(asp - arender) / arender < XN_FG_CAM_TOL_ASPECT))
      rej |= XN_FG_CAM_REJ_C2_ASPECT;
    const double jx = p[11] != 0.0f ? (double)p[8] / p[11] : NAN, jy = p[11] != 0.0f ? (double)p[9] / p[11] : NAN;
    s->jitter_ndc[0] = (float)jx;
    s->jitter_ndc[1] = (float)jy;
    const int jittered = !(fabs((double)p[8]) < XN_FG_CAM_JITTER_ZERO && fabs((double)p[9]) < XN_FG_CAM_JITTER_ZERO);
    if (jittered) {
      const double ex = (ffx && ffx->render_w) ? 2.0 * fabs((double)ffx->jitter[0]) / ffx->render_w : NAN;
      const double ey = (ffx && ffx->render_h) ? 2.0 * fabs((double)ffx->jitter[1]) / ffx->render_h : NAN;
      if (!(fabs(fabs(jx) - ex) < XN_FG_CAM_TOL_JITTER) || !(fabs(fabs(jy) - ey) < XN_FG_CAM_TOL_JITTER))
        rej |= XN_FG_CAM_REJ_C2_JITTER;
    }
    // C3: handedness, depth mapping, zero pattern.
    if (!(fabs(fabs((double)p[11]) - 1.0) < XN_FG_CAM_TOL_C1_HAND)) rej |= XN_FG_CAM_REJ_C3_HAND;
    const double zn = ffx ? xn_fg_cam_z_ndc_(p, (double)ffx->cam_near) : NAN;
    const double zf = ffx ? xn_fg_cam_z_ndc_(p, (double)ffx->cam_far) : NAN;
    s->near_ndc = (float)zn;
    s->far_ndc = (float)zf;
    const int rev = ffx ? ffx->depth_reversed != 0 : 1;
    if (!(fabs(zn - (rev ? 1.0 : 0.0)) < XN_FG_CAM_TOL_Z)) rej |= XN_FG_CAM_REJ_C3_NEAR;
    if (!(fabs(zf - (rev ? 0.0 : 1.0)) < XN_FG_CAM_TOL_Z)) rej |= XN_FG_CAM_REJ_C3_FAR;
    static const int kZero[8] = {1, 2, 3, 4, 6, 7, 12, 13};   // c0.yzw, c1.xzw, c3.xy
    double ze = 0.0;
    for (int i = 0; i < 8; i++) ze = fmax(ze, fabs((double)p[kZero[i]]));
    s->zero_err = (float)ze;
    if (!(ze < XN_FG_CAM_TOL_ZERO)) rej |= XN_FG_CAM_REJ_C3_ZERO;
  }

  if (h & XN_FG_CAM_HAVE_V) {
    const float *v = c->v;
    double r[3][3], oe = 0.0;
    xn_fg_cam_rot_(v, r);
    for (int i = 0; i < 3; i++)
      for (int j = 0; j < 3; j++) {
        const double d = r[0][i] * r[0][j] + r[1][i] * r[1][j] + r[2][i] * r[2][j] - (i == j ? 1.0 : 0.0);
        oe = fmax(oe, fabs(d));
      }
    if (!isfinite(oe)) oe = INFINITY;
    const double det = r[0][0] * (r[1][1] * r[2][2] - r[1][2] * r[2][1]) - r[0][1] * (r[1][0] * r[2][2] - r[1][2] * r[2][0]) +
                       r[0][2] * (r[1][0] * r[2][1] - r[1][1] * r[2][0]);
    s->ortho_err = (float)oe;
    s->det = (float)det;
    s->v_t[0] = v[12];
    s->v_t[1] = v[13];
    s->v_t[2] = v[14];
    if (!(oe < XN_FG_CAM_TOL_ORTHO)) rej |= XN_FG_CAM_REJ_C4_ORTHO;
    if (!(fabs(det - 1.0) < XN_FG_CAM_TOL_DET)) rej |= XN_FG_CAM_REJ_C4_DET;
    if (!(fabs((double)v[3]) + fabs((double)v[7]) + fabs((double)v[11]) < XN_FG_CAM_TOL_AFFINE) ||
        !(fabs((double)v[15] - 1.0) < XN_FG_CAM_TOL_AFFINE))
      rej |= XN_FG_CAM_REJ_C4_AFFINE;
    if (h & XN_FG_CAM_HAVE_VINV) {
      double vd[16], vi[16], m[16], e = 0.0;
      xn_fg_m4f_to_d(v, vd);
      xn_fg_m4f_to_d(c->vinv, vi);
      xn_fg_m4d_mul(vd, vi, m);
      for (int i = 0; i < 16; i++) e = fmax(e, fabs(m[i] - ((i % 5) == 0 ? 1.0 : 0.0)));
      s->vinv_err = (float)(isfinite(e) ? e : INFINITY);
    }
    if ((h & XN_FG_CAM_HAVE_P) && (h & XN_FG_CAM_HAVE_VP)) {
      double pd[16], vcr[16], m[16], e = 0.0;
      xn_fg_m4f_to_d(c->p, pd);
      xn_fg_m4f_to_d(v, vcr);
      vcr[12] = vcr[13] = vcr[14] = 0.0;
      vcr[15] = 1.0;
      xn_fg_m4d_mul(pd, vcr, m);
      for (int i = 0; i < 16; i++) e = fmax(e, fabs(m[i] - (double)c->vp[i]));
      if (!isfinite(e)) e = INFINITY;
      s->closure_vp = (float)e;
      if (!(e < XN_FG_CAM_TOL_CLOSURE)) rej |= XN_FG_CAM_REJ_C4_CLOSURE;
    }
  }

  if (h & XN_FG_CAM_HAVE_ORIGIN) xn_fg_cam_world_pos(c->wo, c->tile_x, c->tile_y, s->world_pos);

  // C5: only against a previous frame whose own matrices were sound, never across a cut. Titles build prevViewProj from P_{t-1} with one
  // of three jitter conventions:
  // (a) P_{t-1} as stored (prev jitter jit_{t-1}),
  // (b) P_{t-1} unjittered (0, 0), or
  // (c) P_{t-1} with current frame's jitter jit_t (this title's convention so prevNDC - curNDC cancels jitter).
  if (st && st->has_prev && !reset_hint && (h & XN_FG_CAM_HAVE_PREV_VP) && (h & XN_FG_CAM_HAVE_ORIGIN)) {
    double e = xn_fg_cam_prev_closure_(st->prev_p, st->prev_v, st->prev_pos, s->world_pos, c->prev_vp);
    float pu[16];
    memcpy(pu, st->prev_p, sizeof pu);
    pu[8] = pu[9] = 0.0f;
    e = fmin(e, xn_fg_cam_prev_closure_(pu, st->prev_v, st->prev_pos, s->world_pos, c->prev_vp));
    if ((h & XN_FG_CAM_HAVE_P) && isfinite(c->p[8]) && isfinite(c->p[9]) && isfinite(c->p[11]) && c->p[11] != 0.0f) {
      float pc[16];
      memcpy(pc, st->prev_p, sizeof pc);
      const double scale = (double)st->prev_p[11] / (double)c->p[11];
      pc[8] = (float)((double)c->p[8] * scale);
      pc[9] = (float)((double)c->p[9] * scale);
      e = fmin(e, xn_fg_cam_prev_closure_(pc, st->prev_v, st->prev_pos, s->world_pos, c->prev_vp));
    }
    s->prev_closure = (float)e;
    s->prev_checked = 1;
    if (!(e < XN_FG_CAM_TOL_PREV)) rej |= XN_FG_CAM_REJ_C5_PREV_VP;
  }
  s->reject_mask = rej;
  return rej;
}

// C1 to C5 metrics of one raw CB image (bytes may be anything: never read past it; fields outside it are NaN and set
// XN_FG_CAM_REJ_SHORT_CB). st (nullable) is read only, for C5: call it before xn_fg_cam_validate_and_build for the same frame (afterwards
// st already holds this frame). ffx nullable. No allocation.
static inline void xn_fg_cam_cb_stats(const XnFgCamState *st_or_null, const uint8_t *cb, uint32_t bytes,
                                      const XnFgCamFfx *ffx, XnFgCamCbStats *out) {
  XnFgCamCb c;
  xn_fg_cam_cb_parse(cb, bytes, &c);
  (void)xn_fg_cam_eval(st_or_null, &c, ffx, 0, out);
}

// C1 to C5 and the MetalFX matrices for one frame (exec thread; st is per stream).
// cb / cb_bytes  the raw gCameraCB image (never read past cb_bytes)
// ffx            this frame's FFX camera
// reset_hint     the frame resets MetalFX history anyway (FFX reset, camera cut): skip C5, re-anchor
// guide_seq      copied to out->guide_seq
// out            always written; identity matrices unless valid
// out_need_reset (nullable) set to 1 when the caller must reset MetalFX history: the anchor moved (first frame,
// reset_hint, > reanchor_m from the anchor) or valid <-> identity changed; else 0
// stats          (nullable) the frame's metrics Returns out->valid (1 iff every check passed).
static inline int xn_fg_cam_validate_and_build(XnFgCamState *st, const uint8_t *cb, uint32_t cb_bytes,
                                               const XnFgCamFfx *ffx, int reset_hint, uint64_t guide_seq,
                                               XnFgCamMat *out, int *out_need_reset, XnFgCamCbStats *stats) {
  XnFgCamCb c;
  XnFgCamCbStats s;
  xn_fg_cam_cb_parse(cb, cb_bytes, &c);
  const uint32_t rej = xn_fg_cam_eval(st, &c, ffx, reset_hint, &s);
  memset(out, 0, sizeof *out);
  xn_fg_m4f_identity(out->world_to_view);
  xn_fg_m4f_identity(out->view_to_clip);
  out->guide_seq = guide_seq;
  out->reject_mask = rej;
  out->aspect = s.aspect;
  memcpy(out->world_pos, s.world_pos, sizeof out->world_pos);
  int need_reset = 0;
  st->frames++;
  if (s.prev_checked) {
    st->prev_vp_checked++;
    if (rej & XN_FG_CAM_REJ_C5_PREV_VP) st->prev_vp_mismatch++;
  }
  if (!rej) {
    const double *pos = s.world_pos;
    const double lim = st->reanchor_m > 0.0 ? st->reanchor_m : XN_FG_CAM_REANCHOR_M;
    const double tlim = st->teleport_m > 0.0 ? st->teleport_m : (st->teleport_m < 0.0 ? INFINITY : XN_FG_CAM_TELEPORT_M);
    const double dx = pos[0] - st->anchor[0], dy = pos[1] - st->anchor[1], dz = pos[2] - st->anchor[2];
    const double adist = sqrt(dx * dx + dy * dy + dz * dz);
    int teleported = 0;
    if (!reset_hint && st->has_prev && isfinite(tlim)) {
      const double sx = pos[0] - st->prev_pos[0], sy = pos[1] - st->prev_pos[1], sz = pos[2] - st->prev_pos[2];
      if (!(sqrt(sx * sx + sy * sy + sz * sz) <= tlim)) teleported = 1;
    }
    if (reset_hint || !st->has_anchor || !(adist <= lim) || teleported) {
      // Distance alone. has_prev: without it the check for a teleport did not run.
      out->anchor_moved = !reset_hint && !teleported && st->has_anchor && st->has_prev && st->last_fed_valid;
      if (st->has_anchor) st->reanchors++;
      if (teleported) st->teleports++;
      memcpy(st->anchor, pos, sizeof st->anchor);
      st->has_anchor = 1;
      need_reset = 1;
    }
    double r[3][3];
    xn_fg_cam_rot_(c.v, r);
    const double dp[3] = {pos[0] - st->anchor[0], pos[1] - st->anchor[1], pos[2] - st->anchor[2]};
    float *w = out->world_to_view;
    for (int col = 0; col < 3; col++) {
      for (int row = 0; row < 3; row++) w[col * 4 + row] = c.v[col * 4 + row];
      w[col * 4 + 3] = 0.0f;
    }
    for (int row = 0; row < 3; row++) w[12 + row] = (float)-(r[row][0] * dp[0] + r[row][1] * dp[1] + r[row][2] * dp[2]);
    w[15] = 1.0f;
    memcpy(out->view_to_clip, c.p, sizeof out->view_to_clip);
    out->jittered = !(fabsf(c.p[8]) < (float)XN_FG_CAM_JITTER_ZERO && fabsf(c.p[9]) < (float)XN_FG_CAM_JITTER_ZERO);
    if (out->jittered) {
      out->jitter_ndc[0] = s.jitter_ndc[0];
      out->jitter_ndc[1] = s.jitter_ndc[1];
    }
    out->view_to_clip[8] = out->view_to_clip[9] = 0.0f;
    memcpy(out->anchor, st->anchor, sizeof out->anchor);
    out->valid = 1;
    st->frames_ok++;
  } else {
    st->frames_fallback++;
  }
  if (out->valid != st->last_fed_valid) need_reset = 1;
  st->last_fed_valid = out->valid;
  // The next frame's C5 reference: this frame's own CB matrices, if they are sound (C5 / FFX failures do not matter).
  if (!(rej & XN_FG_CAM_REJ_PREV_BLOCK) && (c.have & XN_FG_CAM_HAVE_ORIGIN)) {
    memcpy(st->prev_v, c.v, sizeof st->prev_v);
    memcpy(st->prev_p, c.p, sizeof st->prev_p);
    memcpy(st->prev_pos, s.world_pos, sizeof st->prev_pos);
    st->has_prev = 1;
  } else {
    st->has_prev = 0;
  }
  if (out_need_reset) *out_need_reset = need_reset;
  if (stats) *stats = s;
  return out->valid;
}

// Must the history begin anew over a moved anchor? can_carry: its owner shifts his last matrix with xn_fg_cam_move_anchor. Cuts,
// teleports and a lost or regained camera always do.
static inline int xn_fg_cam_resets(const XnFgCamMat *m, int need_reset, int can_carry) {
  return need_reset && !(can_carry && m->anchor_moved);
}
// m (column-major) takes points relative to `from`: m * (x - from). Afterwards the same camera takes them relative to `to`,
// since x - from = (x - to) + (to - from).
static inline void xn_fg_cam_move_anchor(double m[16], const double from[3], const double to[3]) {
  for (int r = 0; r < 4; r++)
    for (int c = 0; c < 3; c++) m[12 + r] += m[c * 4 + r] * (to[c] - from[c]);
}

// Camera-only reprojection. For a guide texel (gx, gy) of a W x H render with depth d (the depth texture value, NDC z): the motion the
// camera alone produces, in render pixels, FFX / MetalFX convention prev - cur (y down):
// ndc = ((gx + .5) / W * 2 - 1, 1 - (gy + .5) / H * 2, d, 1);  prev_clip = P_{t-1} V_{t-1} inv(V_t) inv(P_t) ndc
// mv = ((prev.x * .5 + .5) * W - (gx + .5), (.5 - prev.y * .5) * H - (gy + .5))   (prev = prev_clip.xy / .w)
// Homogeneous throughout (no divide before the end), so d = 0 with an infinite reverse-Z P (sky) is the pure rotation limit. The four
// matrices are the XnFgCamMat outputs (same anchor) of the two frames.
typedef struct { double m[16]; uint32_t w, h; int ok; } XnFgCamReproj;
static inline int xn_fg_cam_reproj_init(XnFgCamReproj *r, const float p_t[16], const float v_t[16],
                                        const float p_prev[16], const float v_prev[16], uint32_t w, uint32_t h) {
  double pt[16], vt[16], pp[16], vp[16], ipt[16], ivt[16], a[16], b[16];
  xn_fg_m4f_to_d(p_t, pt);
  xn_fg_m4f_to_d(v_t, vt);
  xn_fg_m4f_to_d(p_prev, pp);
  xn_fg_m4f_to_d(v_prev, vp);
  r->w = w;
  r->h = h;
  const int inv_p = xn_fg_m4d_inverse(pt, ipt), inv_v = xn_fg_m4d_inverse(vt, ivt);
  r->ok = inv_p && inv_v && w && h;
  xn_fg_m4d_mul(pp, vp, a);
  xn_fg_m4d_mul(a, ivt, b);
  xn_fg_m4d_mul(b, ipt, r->m);
  return r->ok;
}
// Returns 1 and mv (render px) when the texel reprojects in front of the previous camera; else 0 and mv = 0.
static inline int xn_fg_cam_reproj_px(const XnFgCamReproj *r, uint32_t gx, uint32_t gy, float d, float mv[2]) {
  mv[0] = mv[1] = 0.0f;
  if (!r->ok || !isfinite(d)) return 0;
  const double cx = gx + 0.5, cy = gy + 0.5;
  const double ndc[4] = {cx / r->w * 2.0 - 1.0, 1.0 - cy / r->h * 2.0, (double)d, 1.0};
  double c[4];
  xn_fg_m4d_mul_vec(r->m, ndc, c);
  if (!(c[3] > 1e-12) || !isfinite(c[0]) || !isfinite(c[1])) return 0;
  const double px = (c[0] / c[3] * 0.5 + 0.5) * r->w, py = (0.5 - c[1] / c[3] * 0.5) * r->h;
  mv[0] = (float)(px - cx);
  mv[1] = (float)(py - cy);
  return 1;
}
// A recorded guide motion texel is usable (the fg_guides / fg_guard valid_mv rule).
static inline int xn_fg_cam_mv_valid(float mx, float my) {
  return isfinite(mx) && isfinite(my) && fabsf(mx) <= 4096.0f && fabsf(my) <= 4096.0f;
}
// |predicted - recorded| in output pixels (mv_to_out: exec_fg_math.h xn_fg_mv_to_out).
static inline float xn_fg_cam_mv_residual_out(const float pred[2], const float rec[2], const float mv_to_out[2]) {
  const double ex = ((double)pred[0] - rec[0]) * mv_to_out[0], ey = ((double)pred[1] - rec[1]) * mv_to_out[1];
  return (float)sqrt(ex * ex + ey * ey);
}

#ifdef __cplusplus
}
#endif
