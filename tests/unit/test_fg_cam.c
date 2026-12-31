// The game's camera (gCameraCB) for MetalFX's worldToView / viewToClip and FSR's frameTimeDelta (src/exec/exec_fg_cam.h). CPU only. test_fg_cam: all
// checks. --neg: every check against broken variants; prints "NEG CONTROL DETECTED n/n" and exits 1 when all are caught. The cameras are made here in
// double precision, without the header: Z-up world, yaw and pitch, reverse-Z perspective (far 1e4 and infinite), right-handed (-Z forward) and
// left-handed (+Z forward, with a mirrored world so that R stays a rotation), jitter, 960x544 / 1120x624. Each frame becomes a 512-byte gCameraCB: V
// (its translation relative to the camera or the tile), P, viewInverse, camBase, worldOrigin + int16 tiles (32 m), viewProj = P * V_camrel,
// prevViewProj = P_{t-1} * [R_{t-1} | R_{t-1} * (P_world(t) - P_world(t-1))].
#include "exec_fg_cam.h"
#include "exec_fg_math.h"
#include <stdio.h>
#include <stdlib.h>

static int g_fail, g_quiet, g_mut, g_checks;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { if (!g_quiet) { fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
  fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } g_fail++; } } while (0)
static uint64_t g_rng;
static uint32_t rnd(void) { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17; return (uint32_t)g_rng; }
static double frnd(void) { return (double)(rnd() >> 8) / 16777216.0; }

// mutants (--neg)
// Corruptions of the CB / FFX inputs the validator must refuse, and implementation bugs the checks must expose.
enum { NMUT = 17 };
static const char *const g_what[NMUT + 1] = {
  "", "row-major (transposed) CB read", "tile ignored (no 32 m rebasing)", "NaN/Inf in CB", "handedness flipped (P.c2.w only)",
  "forward-Z P with reversed FFX", "prevViewProj from t (not t-1)", "FFX fov in degrees", "ftd from the low 32 bits",
  "no re-anchor beyond 512 m", "reprojection y-flip", "anchor translation not rotated", "jitter left in viewToClip",
  "unvalidated/NaN matrix leak", "broken teleport (>10 m) re-anchor",
  "history kept over a moved anchor without the shift", "history shifted the wrong way", "a cut taken for a moved anchor"};

// camera model (independent of the header)
typedef struct { double pos[3], yaw, pitch; } Pose;   // physical: X east, Y north, Z up; yaw CCW from +X
typedef struct {
  const char *name;
  int lh;            // 0: right-handed view (-Z forward); 1: left-handed view (+Z forward) in a mirrored (LH) world
  int reversed, infinite, jitter;
  int vmode;         // CB V translation: 0 zero (camera-relative), 1 relative to the tile origin
  double fov, znear, zfar, aspect;
  uint32_t w, h;
  float ffx_far;     // the FFX cameraFar the title reports (may be +inf)
} Lens;

static void basis(const Pose *p, double r[3], double u[3], double f[3]) {
  const double cp = cos(p->pitch), sp = sin(p->pitch), cy = cos(p->yaw), sy = sin(p->yaw);
  f[0] = cp * cy; f[1] = cp * sy; f[2] = sp;
  r[0] = sy; r[1] = -cy; r[2] = 0.0;                    // f x Z, normalised
  u[0] = -cy * sp; u[1] = -sy * sp; u[2] = cp;           // r x f
}
// World rotation rows (view = R (x - c)). LH: rows (r, u, f) of the physical frame times the world mirror diag(1,-1,1).
static void cam_rot(const Lens *L, const Pose *p, double R[3][3]) {
  double r[3], u[3], f[3];
  basis(p, r, u, f);
  for (int j = 0; j < 3; j++) { R[0][j] = r[j]; R[1][j] = u[j]; R[2][j] = L->lh ? f[j] : -f[j]; }
  if (L->lh) for (int i = 0; i < 3; i++) R[i][1] = -R[i][1];
}
static void cam_pos(const Lens *L, const Pose *p, double c[3]) {
  c[0] = p->pos[0]; c[1] = L->lh ? -p->pos[1] : p->pos[1]; c[2] = p->pos[2];
}
static double hand_s(const Lens *L) { return L->lh ? 1.0 : -1.0; }
static void cam_proj(const Lens *L, int reversed, double jx, double jy, double P[16]) {
  memset(P, 0, 16 * sizeof P[0]);
  const double fy = 1.0 / tan(0.5 * L->fov), fx = fy / L->aspect, s = hand_s(L), n = L->znear, f = L->zfar;
  P[0] = fx; P[5] = fy; P[8] = s * jx; P[9] = s * jy; P[11] = s;
  if (reversed && L->infinite) { P[10] = 0.0; P[14] = n; }
  else if (reversed) { P[14] = n * f / (f - n); P[10] = -s * n / (f - n); }
  else if (L->infinite) { P[10] = s; P[14] = -n; }
  else { P[14] = -n * f / (f - n); P[10] = s * f / (f - n); }
}
static void frame_jitter(const Lens *L, uint32_t i, float jpx[2], double jndc[2]) {
  jpx[0] = (float)((double)(i % 8u) / 8.0 - 0.4375);
  jpx[1] = (float)((double)((i * 3u) % 8u) / 8.0 - 0.4375);
  jndc[0] = L->jitter ? 2.0 * jpx[0] / L->w : 0.0;
  jndc[1] = L->jitter ? -2.0 * jpx[1] / L->h : 0.0;
}
static void vcr_of(const double R[3][3], double V[16]) {   // V_camrel (column-major)
  xn_fg_m4d_identity(V);
  for (int r = 0; r < 3; r++) for (int c = 0; c < 3; c++) V[c * 4 + r] = R[r][c];
}
static void put_m4(uint8_t *cb, uint32_t off, const double m[16]) {
  float f[16];
  for (int i = 0; i < 16; i++) f[i] = (float)m[g_mut == 1 ? (i % 4) * 4 + i / 4 : i];
  memcpy(cb + off, f, 64);
}
static void put_f(uint8_t *cb, uint32_t off, float v) { memcpy(cb + off, &v, 4); }

static XnFgCamFfx ffx_of(const Lens *L, uint32_t i) {
  XnFgCamFfx x;
  memset(&x, 0, sizeof x);
  double jn[2];
  frame_jitter(L, i, x.jitter, jn);
  x.cam_near = (float)L->znear;
  x.cam_far = L->ffx_far;
  x.fov_rad = (float)(g_mut == 7 ? L->fov * 180.0 / M_PI : L->fov);
  x.render_w = L->w;
  x.render_h = L->h;
  x.depth_reversed = L->reversed;
  return x;
}

// The CB of frame i (prev = frame i - 1's pose or NULL), as the title would write it.
static void build_cb(uint8_t cb[XN_FG_CAM_CB_MAX_BYTES], const Lens *L, const Pose *cur, uint32_t i, const Pose *prev) {
  memset(cb, 0xcd, XN_FG_CAM_CB_MAX_BYTES);
  double R[3][3], c[3], P[16], jn[2], V[16], Vi[16], VP[16], PVP[16];
  float jp[2];
  cam_rot(L, cur, R);
  cam_pos(L, cur, c);
  frame_jitter(L, i, jp, jn);
  const int rev = g_mut == 5 ? 0 : L->reversed;
  cam_proj(L, rev, jn[0], jn[1], P);
  const int16_t tx = (int16_t)floor(c[0] / 32.0), ty = (int16_t)floor(c[1] / 32.0);
  const float wo[3] = {(float)(c[0] - 32.0 * tx), (float)(c[1] - 32.0 * ty), (float)c[2]};
  vcr_of(R, V);
  xn_fg_m4d_mul(P, V, VP);
  if (L->vmode == 1)
    for (int r = 0; r < 3; r++) V[12 + r] = -(R[r][0] * wo[0] + R[r][1] * wo[1] + R[r][2] * wo[2]);
  (void)xn_fg_m4d_inverse(V, Vi);
  if (prev) {
    double Rp[3][3], cp[3], Pp[16], jnp[2], M[16];
    float jpp[2];
    cam_rot(L, prev, Rp);
    cam_pos(L, prev, cp);
    frame_jitter(L, i - 1u, jpp, jnp);
    cam_proj(L, rev, jnp[0], jnp[1], Pp);
    if (g_mut == 6) { memcpy(Rp, R, sizeof Rp); memcpy(Pp, P, sizeof Pp); }   // indexed with t, not t - 1
    vcr_of(Rp, M);
    const double d[3] = {c[0] - cp[0], c[1] - cp[1], c[2] - cp[2]};
    for (int r = 0; r < 3; r++) M[12 + r] = Rp[r][0] * d[0] + Rp[r][1] * d[1] + Rp[r][2] * d[2];
    xn_fg_m4d_mul(Pp, M, PVP);
  } else {
    memcpy(PVP, VP, sizeof PVP);
  }
  if (g_mut == 4) P[11] = -P[11];   // only the stored P: viewProj / prevViewProj keep the real handedness
  put_m4(cb, XN_FG_CAM_CB_W2V, V);
  put_m4(cb, XN_FG_CAM_CB_V2C, P);
  put_m4(cb, XN_FG_CAM_CB_VINV, Vi);
  put_f(cb, XN_FG_CAM_CB_CAMBASE, -wo[0]); put_f(cb, XN_FG_CAM_CB_CAMBASE + 4, -wo[1]);
  put_f(cb, XN_FG_CAM_CB_CAMBASE + 8, -wo[2]); put_f(cb, XN_FG_CAM_CB_CAMBASE + 12, 0.0f);
  memcpy(cb + XN_FG_CAM_CB_WORIGIN, wo, 12);
  const int16_t wtx = g_mut == 2 ? 0 : tx, wty = g_mut == 2 ? 0 : ty;
  memcpy(cb + XN_FG_CAM_CB_TILE_X, &wtx, 2);
  memcpy(cb + XN_FG_CAM_CB_TILE_Y, &wty, 2);
  put_m4(cb, XN_FG_CAM_CB_VP, VP);
  put_m4(cb, XN_FG_CAM_CB_PREV_VP, PVP);
}

// Header calls behind the implementation mutants.
static int validate_m(XnFgCamState *st, const uint8_t *cb, uint32_t n, const XnFgCamFfx *ffx, int reset, uint64_t seq,
                      XnFgCamMat *out, int *nr, XnFgCamCbStats *s) {
  if (g_mut == 14) st->teleport_m = -1.0;
  const int v = xn_fg_cam_validate_and_build(st, cb, n, ffx, reset, seq, out, nr, s);
  if (g_mut == 11 && v)
    for (int r = 0; r < 3; r++) out->world_to_view[12 + r] = (float)-(out->world_pos[r] - out->anchor[r]);
  if (g_mut == 12 && v && out->jittered) {
    out->view_to_clip[8] = out->jitter_ndc[0] * out->view_to_clip[11];
    out->view_to_clip[9] = out->jitter_ndc[1] * out->view_to_clip[11];
  }
  if (g_mut == 13 && !v && cb && n >= XN_FG_CAM_CB_MIN_BYTES) {
    // Mutant: leak unvalidated raw CB matrices instead of fail-closed identity.
    memcpy(out->world_to_view, cb + XN_FG_CAM_CB_W2V, 64);
    memcpy(out->view_to_clip, cb + XN_FG_CAM_CB_V2C, 64);
  }
  return v;
}
static int reproj_m(const XnFgCamReproj *r, uint32_t gx, uint32_t gy, float d, float mv[2]) {
  const int ok = xn_fg_cam_reproj_px(r, gx, gy, d, mv);
  if (g_mut == 10) mv[1] = -mv[1];
  return ok;
}
static int resets_m(const XnFgCamMat *m, int need_reset, int can_carry) {
  return g_mut == 17 ? need_reset && !m->valid : xn_fg_cam_resets(m, need_reset, can_carry);
}
static void move_anchor_m(double m[16], const double from[3], const double to[3]) {
  if (g_mut == 15) return;
  xn_fg_cam_move_anchor(m, g_mut == 16 ? to : from, g_mut == 16 ? from : to);
}
static float ftd_unpack_m(uint64_t va) {
  if (g_mut != 8) return xn_fg_ftd_unpack(va);
  const uint32_t b = (uint32_t)va;
  float f;
  memcpy(&f, &b, 4);
  return xn_fg_ftd_sanitize_ms(f);
}

// paths
enum { MAXF = 400 };
typedef struct { Lens L; Pose start; double speed, yaw_amp; int n; double tol_m; } PathCfg;
static void make_poses(const PathCfg *pc, Pose *ps) {
  Pose p = pc->start;
  const double yaw0 = p.yaw;
  for (int i = 0; i < pc->n; i++) {
    p.yaw = yaw0 + pc->yaw_amp * sin(0.05 * i);
    p.pitch = 0.03 * sin(0.07 * i);
    ps[i] = p;
    p.pos[0] += pc->speed * cos(p.yaw);
    p.pos[1] += pc->speed * sin(p.yaw);
    p.pos[2] += pc->speed * 0.02 * sin(0.03 * i);
  }
}
// The camera position the output world_to_view implies: anchor - R^T t.
static void out_cam_pos(const XnFgCamMat *o, double c[3]) {
  const float *w = o->world_to_view;
  for (int j = 0; j < 3; j++)
    c[j] = o->anchor[j] - ((double)w[j * 4 + 0] * w[12] + (double)w[j * 4 + 1] * w[13] + (double)w[j * 4 + 2] * w[14]);
}

typedef struct { double max_abs, max_step, max_rel_t, max_rel_r, max_vp, max_pvp, max_t; int crossings, resets; } PathRes;
static void run_path(const PathCfg *pc, Pose *ps, XnFgCamMat *outs, PathRes *res) {
  make_poses(pc, ps);
  const Lens *L = &pc->L;
  XnFgCamState st;
  xn_fg_cam_state_init(&st);
  if (pc->speed > XN_FG_CAM_TELEPORT_M) st.teleport_m = -1.0;   // synthetic high-speed test for 512 m distance re-anchor
  if (g_mut == 9) st.reanchor_m = 1e30;
  memset(res, 0, sizeof *res);
  double anchor_true[3] = {0, 0, 0}, prev_c[3] = {0, 0, 0}, prev_true[3] = {0, 0, 0};
  int16_t ltx = 0, lty = 0;
  int bad = 0, reset_bad = 0;
  for (int i = 0; i < pc->n; i++) {
    uint8_t cb[XN_FG_CAM_CB_MAX_BYTES];
    build_cb(cb, L, &ps[i], (uint32_t)i, i ? &ps[i - 1] : NULL);
    if (g_mut == 3 && i == 0) put_f(cb, XN_FG_CAM_CB_WORIGIN + 8, INFINITY);
    if (g_mut == 3 && i == 37) put_f(cb, XN_FG_CAM_CB_VP + 20, NAN);
    const XnFgCamFfx ffx = ffx_of(L, (uint32_t)i);
    XnFgCamCbStats s;
    int nr = -1;
    XnFgCamMat *o = &outs[i];
    const int v = validate_m(&st, cb, sizeof cb, &ffx, 0, (uint64_t)i + 1u, o, &nr, &s);
    if (!v || o->reject_mask) { if (bad++ < 3) CHECK(0, "%s frame %d rejected 0x%x", L->name, i, o->reject_mask); continue; }
    double c[3];
    cam_pos(L, &ps[i], c);
    const double dist = sqrt((c[0] - anchor_true[0]) * (c[0] - anchor_true[0]) + (c[1] - anchor_true[1]) * (c[1] - anchor_true[1]) +
                             (c[2] - anchor_true[2]) * (c[2] - anchor_true[2]));
    const int want_reset = i == 0 || dist > XN_FG_CAM_REANCHOR_M;
    if (want_reset) memcpy(anchor_true, c, sizeof c);
    if (nr != want_reset && reset_bad++ < 3) CHECK(0, "%s frame %d need_reset=%d want %d", L->name, i, nr, want_reset);
    res->resets += nr;
    if (i && (s.tile_x != ltx || s.tile_y != lty)) res->crossings++;
    ltx = s.tile_x; lty = s.tile_y;
    // Continuity: the implied camera position is the true one (no 32 m tile step), frame to frame too.
    double oc[3];
    out_cam_pos(o, oc);
    for (int j = 0; j < 3; j++) {
      res->max_abs = fmax(res->max_abs, fabs(oc[j] - c[j]));
      if (i && !nr) res->max_step = fmax(res->max_step, fabs((oc[j] - prev_c[j]) - (c[j] - prev_true[j])));
      res->max_t = fmax(res->max_t, fabs((double)o->world_to_view[12 + j]));
    }
    memcpy(prev_c, oc, sizeof oc);
    memcpy(prev_true, c, sizeof c);
    // Relative motion V_t * inv(V_{t-1}) against the true [R_t R_{t-1}^T | R_t (c_{t-1} - c_t)].
    if (i && !nr && outs[i - 1].valid) {
      double a[16], b[16], ib[16], rel[16], Rt[3][3], Rp[3][3], cp[3];
      xn_fg_m4f_to_d(o->world_to_view, a);
      xn_fg_m4f_to_d(outs[i - 1].world_to_view, b);
      (void)xn_fg_m4d_inverse(b, ib);
      xn_fg_m4d_mul(a, ib, rel);
      cam_rot(L, &ps[i], Rt); cam_rot(L, &ps[i - 1], Rp); cam_pos(L, &ps[i - 1], cp);
      for (int r = 0; r < 3; r++) {
        for (int col = 0; col < 3; col++) {
          const double t = Rt[r][0] * Rp[col][0] + Rt[r][1] * Rp[col][1] + Rt[r][2] * Rp[col][2];
          res->max_rel_r = fmax(res->max_rel_r, fabs(rel[col * 4 + r] - t));
        }
        const double tt = Rt[r][0] * (cp[0] - c[0]) + Rt[r][1] * (cp[1] - c[1]) + Rt[r][2] * (cp[2] - c[2]);
        res->max_rel_t = fmax(res->max_rel_t, fabs(rel[12 + r] - tt));
      }
    }
    res->max_vp = fmax(res->max_vp, s.closure_vp);
    if (i) {
      CHECK(s.prev_checked, "%s frame %d: C5 did not run", L->name, i);
      res->max_pvp = fmax(res->max_pvp, s.prev_checked ? s.prev_closure : 1.0);
    }
    // Output P: the CB P with c2.xy cleared; aspect = |fy / fx|.
    float cbp[16];
    memcpy(cbp, cb + XN_FG_CAM_CB_V2C, 64);
    int same = o->view_to_clip[8] == 0.0f && o->view_to_clip[9] == 0.0f;
    for (int k = 0; k < 16; k++) if (k != 8 && k != 9) same &= o->view_to_clip[k] == cbp[k];
    if (!same || fabs(o->aspect - L->aspect) > 1e-5 * L->aspect || o->jittered != L->jitter)
      if (bad++ < 3) CHECK(0, "%s frame %d: output P / aspect %.6f / jittered %d", L->name, i, o->aspect, o->jittered);
  }
  CHECK(st.frames == (uint64_t)pc->n && st.frames_ok == (uint64_t)pc->n && st.prev_vp_mismatch == 0u &&
        st.prev_vp_checked == (uint64_t)pc->n - 1u, "%s counters ok=%llu mismatch=%llu checked=%llu", L->name,
        (unsigned long long)st.frames_ok, (unsigned long long)st.prev_vp_mismatch, (unsigned long long)st.prev_vp_checked);
  CHECK(res->max_abs < pc->tol_m && res->max_step < pc->tol_m, "%s continuity: |pos err| %.2e m, |step err| %.2e m",
        L->name, res->max_abs, res->max_step);
  CHECK(res->max_rel_r < 1e-5 && res->max_rel_t < pc->tol_m, "%s relative motion: R %.2e, t %.2e m", L->name,
        res->max_rel_r, res->max_rel_t);
  CHECK(res->max_vp < 1e-5 && res->max_pvp < 1e-4, "%s closures: viewProj %.2e prevViewProj %.2e", L->name, res->max_vp,
        res->max_pvp);
  CHECK(res->max_t <= XN_FG_CAM_REANCHOR_M + 2.0 * pc->speed, "%s anchored |t| %.1f m", L->name, res->max_t);
  if (!g_quiet && !g_mut)
    printf("  path %-14s %3d frames: crossings=%d resets=%d |pos err|=%.1e |step err|=%.1e rel R=%.1e t=%.1e vp=%.1e "
           "pvp=%.1e max|t|=%.0f m\n", L->name, pc->n, res->crossings, res->resets, res->max_abs, res->max_step,
           res->max_rel_r, res->max_rel_t, res->max_vp, res->max_pvp, res->max_t);
}

static const Lens kA = {"rh-inf-jit", 0, 1, 1, 1, 0, 0.9437, 0.05, 1e4, 16.0 / 9.0, 960, 544, INFINITY};
static const Lens kB = {"rh-fin-tile", 0, 1, 0, 0, 1, 0.9437, 0.1, 1e4, 960.0 / 544.0, 960, 544, 1e4f};
static const Lens kC = {"lh-inf-jit-tile", 1, 1, 1, 1, 1, 1.0472, 0.05, 1e4, 16.0 / 9.0, 960, 544, 1e4f};
static const Lens kD = {"lh-fin", 1, 1, 0, 0, 0, 0.8, 0.1, 1e4, 1120.0 / 624.0, 1120, 624, 1e4f};
static Pose g_ps[MAXF];
static XnFgCamMat g_outs[MAXF];

static void check_paths(void) {
  const PathCfg car[4] = {
    {kA, {{-1010.3, 2047.9, 35.2}, 0.4, 0}, 0.9, 0.3, 300, 1e-3},
    {kB, {{-1010.3, 2047.9, 35.2}, 2.2, 0}, 0.9, 0.3, 300, 1e-3},
    {kC, {{-5000.7, -300.2, 12.0}, -0.7, 0}, 0.9, 0.3, 300, 1e-3},
    {kD, {{31.99, -0.01, 3.0}, 0.9, 0}, 0.9, 0.3, 300, 1e-3},
  };
  for (int k = 0; k < 4; k++) {
    PathRes r;
    run_path(&car[k], g_ps, g_outs, &r);
    CHECK(r.crossings >= 5 && r.resets == 1, "%s: %d tile crossings, %d resets", car[k].L.name, r.crossings, r.resets);
  }
  // Long drive (45 m / frame, 11 km): re-anchors whenever > 512 m from the anchor, each with need_reset.
  const PathCfg lng = {kA, {{100.5, -20000.25, 50.0}, 0.1, 0}, 45.0, 0.05, 250, 2e-3};
  PathRes r;
  run_path(&lng, g_ps, g_outs, &r);
  CHECK(r.resets >= 10, "long drive: %d need_reset frames (first + >= 9 re-anchors @ 512 m)", r.resets);
}

// Criteria 1..5 refusals (single frames)
static uint32_t rej_of(const Lens *L, const Pose *cur, uint32_t i, const Pose *prev, XnFgCamFfx *ffx_override,
                       void (*edit)(uint8_t *)) {
  uint8_t cb[XN_FG_CAM_CB_MAX_BYTES];
  build_cb(cb, L, cur, i, prev);
  if (edit) edit(cb);
  const XnFgCamFfx ffx = ffx_override ? *ffx_override : ffx_of(L, i);
  XnFgCamState st;
  xn_fg_cam_state_init(&st);
  XnFgCamMat o;
  int nr = 0;
  const int v = validate_m(&st, cb, sizeof cb, &ffx, 0, 1u, &o, &nr, NULL);
  CHECK(v == (o.reject_mask == 0u), "valid %d vs mask 0x%x", v, o.reject_mask);
  if (!v) {
    float id[16];
    xn_fg_m4f_identity(id);
    CHECK(!memcmp(o.world_to_view, id, 64) && !memcmp(o.view_to_clip, id, 64), "rejected frame not identity");
  }
  return o.reject_mask;
}
static void ed_transpose(uint8_t *cb) {
  const uint32_t offs[5] = {XN_FG_CAM_CB_W2V, XN_FG_CAM_CB_V2C, XN_FG_CAM_CB_VINV, XN_FG_CAM_CB_VP, XN_FG_CAM_CB_PREV_VP};
  for (int k = 0; k < 5; k++) {
    float m[16];
    memcpy(m, cb + offs[k], 64);
    xn_fg_m4f_transpose(m, m);
    memcpy(cb + offs[k], m, 64);
  }
}
static void ed_flip_hand(uint8_t *cb) { float v; memcpy(&v, cb + 0x40 + 44, 4); v = -v; memcpy(cb + 0x40 + 44, &v, 4); }
static void ed_mirror(uint8_t *cb) {
  for (int c = 0; c < 3; c++) { float v; memcpy(&v, cb + c * 16, 4); v = -v; memcpy(cb + c * 16, &v, 4); }
}
static void ed_scale(uint8_t *cb) {
  for (int k = 0; k < 12; k++) { float v; memcpy(&v, cb + k * 4, 4); v *= 1.01f; memcpy(cb + k * 4, &v, 4); }
}
static void ed_affine(uint8_t *cb) { put_f(cb, 3 * 4, 0.01f); }
static void ed_vp(uint8_t *cb) { float v; memcpy(&v, cb + XN_FG_CAM_CB_VP, 4); put_f(cb, XN_FG_CAM_CB_VP, v + 0.01f); }
static void ed_nan_wz(uint8_t *cb) { put_f(cb, XN_FG_CAM_CB_WORIGIN + 8, NAN); }
static void ed_inf_p(uint8_t *cb) { put_f(cb, XN_FG_CAM_CB_V2C, INFINITY); }
static void ed_nan_pvp(uint8_t *cb) { put_f(cb, XN_FG_CAM_CB_PREV_VP + 48, NAN); }
static void ed_zero(uint8_t *cb) { put_f(cb, XN_FG_CAM_CB_V2C + 4, 0.01f); }

static void check_refusals(void) {
  Pose ps[2];
  const PathCfg pc = {kA, {{-1010.3, 2047.9, 35.2}, 0.4, 0}, 0.9, 0.3, 2, 1e-3};
  make_poses(&pc, ps);
  const Lens *L = &kA;
  uint32_t m = rej_of(L, &ps[1], 1, &ps[0], NULL, NULL);
  CHECK(m == 0u, "baseline frame rejected 0x%x", m);
  m = rej_of(L, &ps[1], 1, &ps[0], NULL, ed_transpose);
  CHECK(m & XN_FG_CAM_REJ_C1_LAYOUT, "transposed CB: 0x%x", m);
  // Flipped P.c2.w alone: reverse-Z depth hardly depends on the sign (infinite: c2.z = 0, z = near / d exactly;
  // finite: off by 2 near / (far - near) = 2e-5), so C3 cannot see it; the check on viewProj (C4) does.
  m = rej_of(L, &ps[1], 1, &ps[0], NULL, ed_flip_hand);
  CHECK(m == XN_FG_CAM_REJ_C4_CLOSURE, "P.c2.w flipped (infinite): 0x%x", m);
  m = rej_of(&kB, &ps[1], 1, &ps[0], NULL, ed_flip_hand);
  CHECK(m == XN_FG_CAM_REJ_C4_CLOSURE, "P.c2.w flipped (finite): 0x%x", m);
  Lens fz = *L;
  fz.reversed = 0;   // a forward-Z P while FFX says reversed
  {
    uint8_t cb[XN_FG_CAM_CB_MAX_BYTES];
    build_cb(cb, &fz, &ps[1], 1, &ps[0]);
    XnFgCamFfx f = ffx_of(L, 1);
    XnFgCamState st;
    xn_fg_cam_state_init(&st);
    XnFgCamMat o;
    (void)xn_fg_cam_validate_and_build(&st, cb, sizeof cb, &f, 0, 1u, &o, NULL, NULL);
    CHECK((o.reject_mask & XN_FG_CAM_REJ_C3_NEAR) && (o.reject_mask & XN_FG_CAM_REJ_C3_FAR) && !o.valid,
          "forward-Z with reversed FFX: 0x%x", o.reject_mask);
    // ... and accepted when FFX says forward (finite and infinite far).
    for (int inf = 0; inf < 2; inf++) {
      fz.infinite = inf;
      build_cb(cb, &fz, &ps[1], 1, &ps[0]);
      f.depth_reversed = 0;
      f.cam_far = inf ? INFINITY : (float)fz.zfar;
      xn_fg_cam_state_init(&st);
      CHECK(xn_fg_cam_validate_and_build(&st, cb, sizeof cb, &f, 0, 1u, &o, NULL, NULL), "forward-Z inf=%d: 0x%x", inf,
            o.reject_mask);
    }
  }
  XnFgCamFfx f = ffx_of(L, 1);
  f.fov_rad = (float)(L->fov * 180.0 / M_PI);
  m = rej_of(L, &ps[1], 1, &ps[0], &f, NULL);
  CHECK(m & XN_FG_CAM_REJ_C2_FY, "fov in degrees: 0x%x", m);
  f = ffx_of(L, 1);
  f.fov_rad *= 1.01f;
  m = rej_of(L, &ps[1], 1, &ps[0], &f, NULL);
  CHECK(m == XN_FG_CAM_REJ_C2_FY, "fov 1%% off: 0x%x", m);
  f = ffx_of(L, 1);
  f.jitter[0] *= 2.0f;
  m = rej_of(L, &ps[1], 1, &ps[0], &f, NULL);
  CHECK(m == XN_FG_CAM_REJ_C2_JITTER, "jitter mismatch: 0x%x", m);
  f = ffx_of(L, 1);
  f.jitter[0] = -f.jitter[0]; f.jitter[1] = -f.jitter[1];   // sign conventions differ between APIs: accepted
  m = rej_of(L, &ps[1], 1, &ps[0], &f, NULL);
  CHECK(m == 0u, "jitter sign: 0x%x", m);
  f = ffx_of(&kB, 1);
  f.render_w = 1024; f.render_h = 1024;   // kB's P aspect is 960/544 (not 16/9): now neither candidate
  m = rej_of(&kB, &ps[1], 1, &ps[0], &f, NULL);
  CHECK(m == XN_FG_CAM_REJ_C2_ASPECT, "aspect: 0x%x", m);
  m = rej_of(L, &ps[1], 1, &ps[0], NULL, ed_mirror);
  CHECK(m & XN_FG_CAM_REJ_C4_DET, "mirrored V: 0x%x", m);
  m = rej_of(L, &ps[1], 1, &ps[0], NULL, ed_scale);
  CHECK(m & XN_FG_CAM_REJ_C4_ORTHO, "scaled V: 0x%x", m);
  m = rej_of(L, &ps[1], 1, &ps[0], NULL, ed_affine);
  CHECK(m & XN_FG_CAM_REJ_C4_AFFINE, "V bottom row: 0x%x", m);
  m = rej_of(L, &ps[1], 1, &ps[0], NULL, ed_vp);
  CHECK(m == XN_FG_CAM_REJ_C4_CLOSURE, "viewProj off by 0.01: 0x%x", m);
  m = rej_of(L, &ps[1], 1, &ps[0], NULL, ed_zero);
  CHECK(m & XN_FG_CAM_REJ_C3_ZERO, "P zero pattern: 0x%x", m);
  // Only the finiteness guard can see a NaN worldOrigin.z on a first frame (no C5 yet).
  m = rej_of(L, &ps[0], 0, NULL, NULL, ed_nan_wz);
  CHECK(m == XN_FG_CAM_REJ_NONFINITE, "NaN worldOrigin.z: 0x%x", m);
  m = rej_of(L, &ps[1], 1, &ps[0], NULL, ed_inf_p);
  CHECK(m & XN_FG_CAM_REJ_NONFINITE, "Inf in P: 0x%x", m);
  m = rej_of(L, &ps[0], 0, NULL, NULL, ed_nan_pvp);
  CHECK(m == XN_FG_CAM_REJ_NONFINITE, "NaN prevViewProj (first frame): 0x%x", m);
  f = ffx_of(L, 1);
  f.cam_near = NAN;
  m = rej_of(L, &ps[1], 1, &ps[0], &f, NULL);
  CHECK((m & XN_FG_CAM_REJ_NONFINITE) && (m & XN_FG_CAM_REJ_FFX), "NaN FFX near: 0x%x", m);
  f = ffx_of(L, 1);
  f.cam_far = NAN;
  m = rej_of(L, &ps[1], 1, &ps[0], &f, NULL);
  CHECK(m & XN_FG_CAM_REJ_NONFINITE, "NaN FFX far: 0x%x", m);
  f = ffx_of(L, 1);
  f.render_h = 0;
  m = rej_of(L, &ps[1], 1, &ps[0], &f, NULL);
  CHECK(m & XN_FG_CAM_REJ_FFX, "render_h 0: 0x%x", m);
}

// C5 / state: prevViewProj indexed with t, NaN mid-path, reset_hint, short CBs.
static void check_state(void) {
  const PathCfg pc = {kA, {{-1010.3, 2047.9, 35.2}, 0.4, 0}, 0.9, 0.3, 60, 1e-3};
  Pose ps[60];
  make_poses(&pc, ps);
  const Lens *L = &kA;
  XnFgCamState st;
  xn_fg_cam_state_init(&st);
  XnFgCamMat o;
  XnFgCamCbStats s;
  int nr = 0;
  uint8_t cb[XN_FG_CAM_CB_MAX_BYTES];
  for (uint32_t i = 0; i < 20; i++) {
    build_cb(cb, L, &ps[i], i, i ? &ps[i - 1] : NULL);
    const XnFgCamFfx f = ffx_of(L, i);
    if (i == 10) {
      // C5 with a prevViewProj built from frame t instead of t - 1.
      Lens bad = *L;
      const int keep = g_mut;
      g_mut = 6;
      uint8_t cb6[XN_FG_CAM_CB_MAX_BYTES];
      build_cb(cb6, &bad, &ps[i], i, &ps[i - 1]);
      g_mut = keep;
      memcpy(cb + XN_FG_CAM_CB_PREV_VP, cb6 + XN_FG_CAM_CB_PREV_VP, 64);
      XnFgCamState copy = st;
      (void)xn_fg_cam_validate_and_build(&copy, cb, sizeof cb, &f, 0, i, &o, &nr, &s);
      CHECK(o.reject_mask == XN_FG_CAM_REJ_C5_PREV_VP && s.prev_checked && copy.prev_vp_mismatch == 1u,
            "prevViewProj(t): 0x%x err %.3e", o.reject_mask, (double)s.prev_closure);
      build_cb(cb, L, &ps[i], i, &ps[i - 1]);
      // The probe with state is read-only and sees the same C5.
      XnFgCamCbStats ps0;
      XnFgCamState before;
      memcpy(&before, &st, sizeof st);
      xn_fg_cam_cb_stats(&st, cb, sizeof cb, &f, &ps0);
      CHECK(!memcmp(&before, &st, sizeof st) && ps0.prev_checked && ps0.prev_closure < 1e-4f && !ps0.reject_mask,
            "stats with state: pvp %.2e rej 0x%x", (double)ps0.prev_closure, ps0.reject_mask);
    }
    if (i == 12) put_f(cb, XN_FG_CAM_CB_V2C + 20, NAN);   // a NaN frame mid-path
    const double anchor0 = st.anchor[0];
    (void)xn_fg_cam_validate_and_build(&st, cb, sizeof cb, &f, 0, i, &o, &nr, &s);
    if (i == 12) {
      CHECK(!o.valid && (o.reject_mask & XN_FG_CAM_REJ_NONFINITE) && nr == 1 && !st.has_prev && st.anchor[0] == anchor0,
            "NaN frame: valid %d rej 0x%x need_reset %d has_prev %d", o.valid, o.reject_mask, nr, st.has_prev);
    } else if (i == 13) {
      CHECK(o.valid && nr == 1 && !s.prev_checked && st.anchor[0] == anchor0, "after NaN: valid %d nr %d C5 %d", o.valid,
            nr, s.prev_checked);
    } else if (i == 14) {
      CHECK(o.valid && nr == 0 && s.prev_checked, "two after NaN: valid %d nr %d C5 %d", o.valid, nr, s.prev_checked);
    } else {
      CHECK(o.valid && nr == (i == 0), "frame %u: valid %d nr %d rej 0x%x", i, o.valid, nr, o.reject_mask);
    }
  }
  // A camera cut with reset_hint: prevViewProj is garbage, C5 skipped, re-anchored here.
  build_cb(cb, L, &ps[40], 40, NULL);
  ed_nan_pvp(cb);
  put_f(cb, XN_FG_CAM_CB_PREV_VP + 48, 123.0f);
  const XnFgCamFfx f40 = ffx_of(L, 40);
  const uint64_t re0 = st.reanchors;
  CHECK(xn_fg_cam_validate_and_build(&st, cb, sizeof cb, &f40, 1, 40, &o, &nr, &s) && nr == 1 && !s.prev_checked &&
        st.anchor[0] == o.world_pos[0] && st.reanchors == re0 + 1u && fabsf(o.world_to_view[12]) < 1e-6f &&
        fabsf(o.world_to_view[13]) < 1e-6f && fabsf(o.world_to_view[14]) < 1e-6f,
        "reset_hint: nr %d C5 %d rej 0x%x", nr, s.prev_checked, o.reject_mask);
  // The same cut without the hint is refused by C5.
  XnFgCamState st2;
  xn_fg_cam_state_init(&st2);
  build_cb(cb, L, &ps[30], 30, &ps[29]);
  XnFgCamFfx f30 = ffx_of(L, 30);
  (void)xn_fg_cam_validate_and_build(&st2, cb, sizeof cb, &f30, 0, 1, &o, &nr, &s);
  build_cb(cb, L, &ps[50], 50, &ps[49]);
  const XnFgCamFfx f50 = ffx_of(L, 50);
  CHECK(!xn_fg_cam_validate_and_build(&st2, cb, sizeof cb, &f50, 0, 2, &o, &nr, &s) &&
        o.reject_mask == XN_FG_CAM_REJ_C5_PREV_VP && nr == 1, "unhinted cut: rej 0x%x nr %d", o.reject_mask, nr);

  // Short / NULL CBs: heap copies of exactly the bytes offered (ASan sees any over-read).
  build_cb(cb, L, &ps[5], 5, &ps[4]);
  const XnFgCamFfx f5 = ffx_of(L, 5);
  const uint32_t lens[6] = {0u, 0x3Fu, 0x60u, 0x100u, XN_FG_CAM_CB_MIN_BYTES - 1u, XN_FG_CAM_CB_MIN_BYTES};
  for (int k = 0; k < 6; k++) {
    uint8_t *h = (uint8_t *)malloc(lens[k] ? lens[k] : 1u);
    if (!h) { CHECK(0, "alloc"); return; }
    memcpy(h, cb, lens[k]);
    XnFgCamState s3;
    xn_fg_cam_state_init(&s3);
    const int v = xn_fg_cam_validate_and_build(&s3, k == 0 ? NULL : h, lens[k], &f5, 0, 1, &o, &nr, &s);
    const int full = lens[k] >= XN_FG_CAM_CB_MIN_BYTES;
    CHECK(v == full && !!(o.reject_mask & XN_FG_CAM_REJ_SHORT_CB) == !full, "%u bytes: valid %d rej 0x%x", lens[k], v,
          o.reject_mask);
    xn_fg_cam_cb_stats(NULL, k == 0 ? NULL : h, lens[k], &f5, &s);
    if (lens[k] == 0x60u) CHECK(isfinite(s.ortho_err) && isnan(s.fy) && isnan(s.closure_vp) && isnan(s.world_pos[0]),
                                "0x60 bytes: V metrics only");
    if (lens[k] == 0x100u) CHECK(isfinite(s.fy) && isfinite(s.world_pos[0]) && isnan(s.closure_vp) && !s.prev_checked,
                                 "0x100 bytes: V, P, origin");
    free(h);
  }
  // The metrics.
  xn_fg_cam_cb_stats(NULL, cb, sizeof cb, &f5, &s);
  CHECK(!s.reject_mask && s.finite && s.ortho_err < 1e-6f && fabsf(s.det - 1.0f) < 1e-6f &&
        fabsf(s.fy - s.fy_ffx) < 1e-6f * s.fy && fabsf(s.near_ndc - 1.0f) < 1e-6f && fabsf(s.far_ndc) < 1e-6f &&
        s.closure_vp < 1e-5f && s.vinv_err < 1e-5f && s.hand == -1.0f && !s.prev_checked,
        "stats: rej 0x%x ortho %.2e det %f", s.reject_mask, (double)s.ortho_err, (double)s.det);
}

// Criterion 6: static reprojection
static uint16_t f2h(float v) { const _Float16 h = (_Float16)v; uint16_t u; memcpy(&u, &h, 2); return u; }
static float h2f(uint16_t u) { _Float16 h; memcpy(&h, &u, 2); return (float)h; }
// The exact camera motion of texel (gx, gy) seen at view distance dist (sky: direction only) from the true cameras.
static void exact_mv(const Lens *L, const Pose *cur, const Pose *prev, uint32_t gx, uint32_t gy, double dist, int sky,
                     float *d_out, double mv[2]) {
  double Rt[3][3], Rp[3][3], ct[3], cp[3], Pt[16], Pp[16];
  cam_rot(L, cur, Rt); cam_rot(L, prev, Rp); cam_pos(L, cur, ct); cam_pos(L, prev, cp);
  cam_proj(L, L->reversed, 0, 0, Pt);
  cam_proj(L, L->reversed, 0, 0, Pp);
  const double s = hand_s(L), cx = gx + 0.5, cy = gy + 0.5;
  const double xn = cx / L->w * 2.0 - 1.0, yn = 1.0 - cy / L->h * 2.0;
  double v[3] = {xn / Pt[0], yn / Pt[5], s}, w[3], q[4];
  if (!sky) for (int k = 0; k < 3; k++) v[k] *= dist;
  for (int k = 0; k < 3; k++) w[k] = Rt[0][k] * v[0] + Rt[1][k] * v[1] + Rt[2][k] * v[2] + (sky ? 0.0 : ct[k] - cp[k]);
  for (int k = 0; k < 3; k++) q[k] = Rp[k][0] * w[0] + Rp[k][1] * w[1] + Rp[k][2] * w[2];
  q[3] = sky ? 0.0 : 1.0;
  double clip[4];
  xn_fg_m4d_mul_vec(Pp, q, clip);
  mv[0] = (clip[0] / clip[3] * 0.5 + 0.5) * L->w - cx;
  mv[1] = (0.5 - clip[1] / clip[3] * 0.5) * L->h - cy;
  *d_out = sky ? 0.0f : (float)((Pt[10] * v[2] + Pt[14]) / dist);
}
static int cmp_d(const void *a, const void *b) { const double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }
static double median(double *v, size_t n) { qsort(v, n, sizeof *v, cmp_d); return n ? v[n / 2] : 0.0; }

static void check_reproj(const PathCfg *pc, int t, double sky_frac) {
  const Lens *L = &pc->L;
  PathRes pr;
  const int keep_quiet = g_quiet;
  g_quiet = 1;
  run_path(pc, g_ps, g_outs, &pr);   // its own failures are reported by check_paths
  g_quiet = keep_quiet;
  const XnFgCamMat *a = &g_outs[t - 1], *b = &g_outs[t];
  CHECK(a->valid && b->valid && a->anchor[0] == b->anchor[0], "%s pair %d invalid", L->name, t);
  XnFgCamReproj r;
  CHECK(xn_fg_cam_reproj_init(&r, b->view_to_clip, b->world_to_view, a->view_to_clip, a->world_to_view, L->w, L->h),
        "reproj init");
  float m2o[2];
  const float one[2] = {1.0f, 1.0f};
  xn_fg_mv_to_out(one, 1920u, 1080u, L->w, L->h, m2o);
  const size_t cap = (size_t)(L->w / 3u + 1u) * (L->h / 3u + 1u);
  double *ex = (double *)malloc(cap * sizeof *ex), *sk = (double *)malloc(cap * sizeof *sk),
         *rc = (double *)malloc(cap * sizeof *rc);
  if (!ex || !sk || !rc) { CHECK(0, "alloc"); free(ex); free(sk); free(rc); return; }
  size_t ne = 0, ns = 0, nrc = 0, within = 0;
  double max_ex = 0, max_sky = 0, mean_mv = 0;
  g_rng = 0x2545f4914f6cdd1dull;
  for (uint32_t gy = 1; gy < L->h; gy += 3)
    for (uint32_t gx = 0; gx < L->w; gx += 3) {
      const int sky = L->infinite && frnd() < sky_frac;
      const double dist = 0.5 + 800.0 * frnd() * frnd();
      double mv[2];
      float d, pred[2];
      exact_mv(L, &g_ps[t], &g_ps[t - 1], gx, gy, dist, sky, &d, mv);
      if (!reproj_m(&r, gx, gy, d, pred)) { CHECK(0, "%s texel %u,%u not reprojected", L->name, gx, gy); continue; }
      const float exf[2] = {(float)mv[0], (float)mv[1]};
      const double e = xn_fg_cam_mv_residual_out(pred, exf, m2o);
      if (sky) { sk[ns++] = e; max_sky = fmax(max_sky, e); continue; }
      ex[ne++] = e;
      max_ex = fmax(max_ex, e);
      mean_mv += hypot(mv[0], mv[1]);
      // The recorded guide: RG16F, and ~20% independently moving texels (cars, player, foliage).
      float rec[2] = {h2f(f2h(exf[0])), h2f(f2h(exf[1]))};
      if (frnd() < 0.2) { rec[0] += (float)(3.0 + 7.0 * frnd()); rec[1] -= (float)(2.0 * frnd()); }
      CHECK(xn_fg_cam_mv_valid(rec[0], rec[1]), "recorded mv valid");
      const double er = xn_fg_cam_mv_residual_out(pred, rec, m2o);
      rc[nrc++] = er;
      within += er < 1.0;
    }
  const double med_ex = median(ex, ne), med_sky = median(sk, ns), med_rc = median(rc, nrc);
  const double frac = nrc ? (double)within / nrc : 0.0;
  CHECK(ne > 1000 && med_ex < 0.05 && max_ex < 0.05, "%s C6 exact: median %.2e max %.2e output px (n=%zu)", L->name,
        med_ex, max_ex, ne);
  CHECK(!L->infinite || (ns > 100 && med_sky < 0.02 && max_sky < 0.02), "%s C6 sky: median %.2e max %.2e (n=%zu)",
        L->name, med_sky, max_sky, ns);
  CHECK(med_rc < 0.05 && frac > 0.75, "%s C6 recorded: median %.3f px, %.1f%% within 1 px", L->name, med_rc, 100 * frac);
  CHECK(mean_mv / (ne ? ne : 1) > 1.0, "%s C6 pair has real motion (mean %.2f px)", L->name, mean_mv / (ne ? ne : 1));
  if (!g_quiet && !g_mut)
    printf("  C6 %-14s pair %d: static n=%zu median %.1e max %.1e out px; sky n=%zu median %.1e max %.1e; recorded "
           "median %.3f, %.1f%% < 1 px; mean |mv| %.2f render px\n", L->name, t, ne, med_ex, max_ex, ns, med_sky,
           max_sky, med_rc, 100 * frac, mean_mv / (ne ? ne : 1));
  free(ex); free(sk); free(rc);
}

// Criterion 7: motion signs
static void check_signs(const Lens *L) {
  const Pose base = {{500.3, -200.7, 30.0}, 0.3, 0.05};
  for (int kind = 0; kind < 3; kind++) {
    Pose cur = base;
    double r[3], u[3], f[3];
    basis(&base, r, u, f);
    if (kind == 0) cur.yaw -= 0.01;                                  // yaw right
    if (kind == 1) cur.pitch += 0.01;                                // pitch up
    if (kind == 2) for (int k = 0; k < 3; k++) cur.pos[k] += f[k];   // 1 m forward
    XnFgCamState st;
    xn_fg_cam_state_init(&st);
    XnFgCamMat o0, o1;
    uint8_t cb[XN_FG_CAM_CB_MAX_BYTES];
    build_cb(cb, L, &base, 0, NULL);
    XnFgCamFfx fx = ffx_of(L, 0);
    (void)validate_m(&st, cb, sizeof cb, &fx, 0, 1, &o0, NULL, NULL);
    build_cb(cb, L, &cur, 1, &base);
    fx = ffx_of(L, 1);
    (void)validate_m(&st, cb, sizeof cb, &fx, 0, 2, &o1, NULL, NULL);
    CHECK(o0.valid && o1.valid, "%s C7 kind %d invalid (0x%x 0x%x)", L->name, kind, o0.reject_mask, o1.reject_mask);
    XnFgCamReproj rp;
    (void)xn_fg_cam_reproj_init(&rp, o1.view_to_clip, o1.world_to_view, o0.view_to_clip, o0.world_to_view, L->w, L->h);
    int n = 0, good = 0;
    double sxy = 0, sxx = 0, syy = 0;
    for (uint32_t gy = 8; gy < L->h; gy += 16)
      for (uint32_t gx = 8; gx < L->w; gx += 16) {
        double mv[2];
        float d, p[2];
        exact_mv(L, &cur, &base, gx, gy, 20.0, 0, &d, mv);
        if (!reproj_m(&rp, gx, gy, d, p)) continue;
        const double xn = (gx + 0.5) / L->w * 2.0 - 1.0, yn = 1.0 - (gy + 0.5) / L->h * 2.0;
        int ok = 1;
        if (kind == 0) ok = p[0] > 0.0f;
        if (kind == 1) ok = p[1] < 0.0f;
        if (kind == 2) {
          if (xn > 0.05) ok &= p[0] < 0.0f;
          if (xn < -0.05) ok &= p[0] > 0.0f;
          if (yn > 0.05) ok &= p[1] > 0.0f;
          if (yn < -0.05) ok &= p[1] < 0.0f;
        }
        n++;
        good += ok;
        for (int k = 0; k < 2; k++) { sxy += p[k] * mv[k]; sxx += (double)p[k] * p[k]; syy += mv[k] * mv[k]; }
      }
    const double corr = sxy / sqrt(sxx * syy);
    static const char *const kn[3] = {"yaw right -> mv.x > 0", "pitch up -> mv.y < 0", "forward -> expands"};
    CHECK(n > 100 && good == n && corr > 0.99, "%s C7 %s: %d/%d signs, corr %.4f", L->name, kn[kind], good, n, corr);
    if (!g_quiet && !g_mut) printf("  C7 %-14s %-22s %d/%d texels, corr %.6f\n", L->name, kn[kind], good, n, corr);
  }
}

// FFX frameTimeDelta, configuration, matrix helpers
static void check_ftd(void) {
  const float good[6] = {1.0f, 16.6667f, 33.3f, 41.64f, 100.0f, 250.0f};
  for (int k = 0; k < 6; k++) {
    uint32_t bits;
    memcpy(&bits, &good[k], 4);
    const uint64_t va = ((uint64_t)bits << 32) | 0xdeadbeefu;
    CHECK(ftd_unpack_m(va) == good[k], "ftd %f round trip (%f)", (double)good[k], (double)ftd_unpack_m(va));
  }
  const float bad[9] = {NAN, INFINITY, -INFINITY, 0.0f, 0.5f, 0.999f, 250.01f, 300.0f, -16.0f};
  for (int k = 0; k < 9; k++) {
    uint32_t bits;
    memcpy(&bits, &bad[k], 4);
    CHECK(ftd_unpack_m(((uint64_t)bits << 32) | 77u) == 0.0f, "ftd %f not rejected", (double)bad[k]);
    CHECK(xn_fg_ftd_sanitize_ms(bad[k]) == 0.0f, "sanitize %f", (double)bad[k]);
  }
  CHECK(ftd_unpack_m(0x0000000000001234ull) == 0.0f && ftd_unpack_m(0) == 0.0f, "old capture (high bits 0) -> 0");
  CHECK(xn_fg_ftd_sanitize_ms(33.3f) == 33.3f, "sanitize passes");
}
static void check_math(void) {
  g_rng = 0x9e3779b97f4a7c15ull;
  double a[16], ia[16], m[16];
  for (int k = 0; k < 16; k++) a[k] = frnd() * 2.0 - 1.0 + (k % 5 == 0 ? 3.0 : 0.0);
  CHECK(xn_fg_m4d_inverse(a, ia), "inverse");
  xn_fg_m4d_mul(a, ia, m);
  double e = 0;
  for (int k = 0; k < 16; k++) e = fmax(e, fabs(m[k] - (k % 5 == 0)));
  CHECK(e < 1e-12, "A * inv(A) = I (%.2e)", e);
  // Column-major: (M * v) = sum v[c] * column c.
  const double v[4] = {1.0, 2.0, 3.0, 4.0};
  double o[4];
  xn_fg_m4d_mul_vec(a, v, o);
  CHECK(fabs(o[2] - (a[2] + 2 * a[6] + 3 * a[10] + 4 * a[14])) < 1e-12, "column-major mul_vec");
  const double sing[16] = {1, 2, 3, 4, 2, 4, 6, 8, 0, 0, 1, 0, 0, 0, 0, 1};
  CHECK(!xn_fg_m4d_inverse(sing, ia) && ia[0] == 1.0 && ia[1] == 0.0, "singular -> identity, 0");
  // Tiled origin: tile * 32 + worldOrigin, negative tiles, int16 halves of the +0xDC dword.
  uint8_t cb[XN_FG_CAM_CB_MAX_BYTES];
  memset(cb, 0, sizeof cb);
  const uint32_t dw = 0xFFFEu | (0x0003u << 16);   // X = -2 (low half), Y = 3 (high half)
  memcpy(cb + XN_FG_CAM_CB_TILE_X, &dw, 4);
  const float wo[3] = {5.5f, 31.25f, -7.0f};
  memcpy(cb + XN_FG_CAM_CB_WORIGIN, wo, 12);
  float w2[3], af[16];
  int16_t tx = 0, ty = 0;
  double p[3];
  CHECK(xn_fg_cam_cb_origin(cb, sizeof cb, w2, &tx, &ty) && tx == -2 && ty == 3, "tile halves %d %d", tx, ty);
  xn_fg_cam_world_pos(w2, tx, ty, p);
  CHECK(p[0] == -58.5 && p[1] == 127.25 && p[2] == -7.0, "world pos %f %f %f", p[0], p[1], p[2]);
  CHECK(!xn_fg_cam_cb_origin(cb, 0xDFu, w2, &tx, &ty) && !xn_fg_cam_cb_m4(cb, 0x19Fu, XN_FG_CAM_CB_VP, af) &&
        xn_fg_cam_cb_m4(cb, 0x1A0u, XN_FG_CAM_CB_VP, af) && !xn_fg_cam_cb_m4(NULL, 512u, 0u, af) &&
        !xn_fg_cam_cb_m4(cb, 512u, 0xFFFFFFF0u, af), "field bounds");
}

// Values recorded from the game: fy, jitter, prevViewProj with the frame's jitter, the tile step (-42,91)->(-41,90); a fixed point of the world moves
// less than 0.01 px, a jump of more than 10 m a frame starts anew, quick_check, reset_history
static void build_cb_gta6(uint8_t cb[XN_FG_CAM_CB_MAX_BYTES], const Lens *L, const Pose *cur, const double jndc[2],
                          const Pose *prev, const Lens *prevL) {
  memset(cb, 0xcd, XN_FG_CAM_CB_MAX_BYTES);
  double R[3][3], c[3], P[16], V[16], Vi[16], VP[16], PVP[16];
  cam_rot(L, cur, R);
  cam_pos(L, cur, c);
  const int rev = g_mut == 5 ? 0 : L->reversed;
  cam_proj(L, rev, jndc[0], jndc[1], P);
  const int16_t tx = (int16_t)floor(c[0] / 32.0), ty = (int16_t)floor(c[1] / 32.0);
  const float wo[3] = {(float)(c[0] - 32.0 * tx), (float)(c[1] - 32.0 * ty), (float)c[2]};
  vcr_of(R, V);   // live GTA6 vt = (0,0,0)
  xn_fg_m4d_mul(P, V, VP);
  (void)xn_fg_m4d_inverse(V, Vi);
  if (prev) {
    // GTA6 builds prevViewProj with P_{t-1} carrying CURRENT frame jitter jndc (so prevNDC - curNDC cancels jitter).
    double Rp[3][3], cp[3], Pp[16], M[16];
    const Lens *pL = prevL ? prevL : L;
    cam_rot(pL, prev, Rp);
    cam_pos(pL, prev, cp);
    cam_proj(pL, rev, jndc[0], jndc[1], Pp);
    if (g_mut == 6) { memcpy(Rp, R, sizeof Rp); memcpy(Pp, P, sizeof Pp); }
    vcr_of(Rp, M);
    const double d[3] = {c[0] - cp[0], c[1] - cp[1], c[2] - cp[2]};
    for (int r = 0; r < 3; r++) M[12 + r] = Rp[r][0] * d[0] + Rp[r][1] * d[1] + Rp[r][2] * d[2];
    xn_fg_m4d_mul(Pp, M, PVP);
  } else {
    memcpy(PVP, VP, sizeof PVP);
  }
  if (g_mut == 4) P[11] = -P[11];
  put_m4(cb, XN_FG_CAM_CB_W2V, V);
  put_m4(cb, XN_FG_CAM_CB_V2C, P);
  put_m4(cb, XN_FG_CAM_CB_VINV, Vi);
  put_f(cb, XN_FG_CAM_CB_CAMBASE, -wo[0]); put_f(cb, XN_FG_CAM_CB_CAMBASE + 4, -wo[1]);
  put_f(cb, XN_FG_CAM_CB_CAMBASE + 8, -wo[2]); put_f(cb, XN_FG_CAM_CB_CAMBASE + 12, 0.0f);
  memcpy(cb + XN_FG_CAM_CB_WORIGIN, wo, 12);
  const int16_t wtx = g_mut == 2 ? 0 : tx, wty = g_mut == 2 ? 0 : ty;
  memcpy(cb + XN_FG_CAM_CB_TILE_X, &wtx, 2);
  memcpy(cb + XN_FG_CAM_CB_TILE_Y, &wty, 2);
  put_m4(cb, XN_FG_CAM_CB_VP, VP);
  put_m4(cb, XN_FG_CAM_CB_PREV_VP, PVP);
}

static void check_live_gta6_r86_68(void) {
  // Camera parameters from the game: fy=2.65180 & fy=3.32958, hand=-1, reverse-Z zn=1, 1120x624, 16:9.
  const double fov_play = 2.0 * atan(1.0 / 2.65180);
  const double fov_cut  = 2.0 * atan(1.0 / 3.32958);
  const Lens Lplay = {"gta6-r86-68-play", 0, 1, 0, 1, 0, fov_play, 0.15, 10000.0, 16.0 / 9.0, 1120, 624, 10000.0f};
  const Lens Lcut  = {"gta6-r86-68-cut",  0, 1, 0, 1, 0, fov_cut,  0.15, 10000.0, 16.0 / 9.0, 1120, 624, 10000.0f};
  // Subpixel jitter in normalized device coordinates.
  static const double kLiveJit[8][2] = {
    { 0.0,       0.0      },
    { 0.0,       0.0      },
    { 4.38e-4,  -1.38e-3  },
    { 8.75e-4,   4.48e-4  },
    {-4.73e-4,  -9.31e-4  },
    {-3.48e-5,   8.95e-4  },
    { 4.03e-4,  -4.83e-4  },
    { 3.68e-4,   4.12e-4  },
  };
  // 8 frames of a drive over both tile borders: tile=(-42,91) -> (-41,90) at x=-1312, y=2912. With yaw=0.0 (|fwd.x|=1.0), where jitter left in
  // prevViewProj would exceed 1e-3 (1.38e-3).
  Pose ps[8];
  for (int i = 0; i < 8; i++) {
    ps[i].pos[0] = -1313.8 + 0.65 * i;   // crosses -1312.0 between i=2 (-1312.50, tile -42) and i=3 (-1311.85, tile -41)
    ps[i].pos[1] =  2913.8 - 0.65 * i;   // crosses  2912.0 between i=2 ( 2912.50, tile  91) and i=3 ( 2911.85, tile  90)
    ps[i].pos[2] =    31.742 + 0.02 * i;
    ps[i].yaw    = (i < 4) ? 0.0 : 0.015 * (i - 3);
    ps[i].pitch  = 0.01 * sin(0.2 * i);
  }
  XnFgCamState st;
  xn_fg_cam_state_init(&st);
  XnFgCamMat mats[8];
  double max_pvp = 0.0, max_step_err = 0.0;
  int saw_tile_cross = 0;
  for (int i = 0; i < 8; i++) {
    uint8_t cb[XN_FG_CAM_CB_MAX_BYTES];
    build_cb_gta6(cb, &Lplay, &ps[i], kLiveJit[i], i ? &ps[i - 1] : NULL, &Lplay);
    if (g_mut == 3 && i == 2) put_f(cb, XN_FG_CAM_CB_VP + 12, NAN);
    XnFgCamFfx ffx;
    memset(&ffx, 0, sizeof ffx);
    ffx.cam_near = (float)Lplay.znear;
    ffx.cam_far = Lplay.ffx_far;
    ffx.fov_rad = (float)(g_mut == 7 ? Lplay.fov * 180.0 / M_PI : Lplay.fov);
    ffx.jitter[0] = (float)(0.5 * kLiveJit[i][0] * Lplay.w);
    ffx.jitter[1] = (float)(-0.5 * kLiveJit[i][1] * Lplay.h);
    ffx.render_w = Lplay.w;
    ffx.render_h = Lplay.h;
    ffx.depth_reversed = 1;
    // Quick check must accept valid GTA6 CB (when uncorrupted).
    if (!g_mut) CHECK(xn_fg_cam_quick_check(cb, sizeof cb) == 1, "quick_check live GTA6 f=%d", i);
    XnFgCamCbStats s;
    int nr = -1;
    const int v = validate_m(&st, cb, sizeof cb, &ffx, 0, (uint64_t)i + 1u, &mats[i], &nr, &s);
    CHECK(v == 1 && mats[i].reject_mask == 0u, "live GTA6 f=%d rejected 0x%x (pvp=%.2e)", i, mats[i].reject_mask,
          (double)s.prev_closure);
    if (!v) continue;
    CHECK(nr == (i == 0), "live GTA6 f=%d unexpected reset nr=%d (tile=%d,%d)", i, nr, s.tile_x, s.tile_y);
    CHECK(mats[i].view_to_clip[8] == 0.0f && mats[i].view_to_clip[9] == 0.0f, "live GTA6 f=%d unstripped jitter", i);
    if (i == 2) CHECK(s.tile_x == -42 && s.tile_y == 91, "pre-cross tile %d,%d", s.tile_x, s.tile_y);
    if (i == 3) {
      CHECK(s.tile_x == -41 && s.tile_y == 90, "post-cross tile %d,%d", s.tile_x, s.tile_y);
      saw_tile_cross = 1;
    }
    if (i > 0) {
      // With the frame's own jitter in C5, pvp must be < 1e-5 (1.38e-3 without it at yaw=0).
      CHECK(s.prev_checked && s.prev_closure < 1e-5f, "live GTA6 f=%d pvp=%.2e (want <1e-5)", i, (double)s.prev_closure);
      max_pvp = fmax(max_pvp, (double)s.prev_closure);
      double oc[3], op[3];
      out_cam_pos(&mats[i], oc);
      out_cam_pos(&mats[i - 1], op);
      for (int k = 0; k < 3; k++)
        max_step_err = fmax(max_step_err, fabs((oc[k] - op[k]) - (ps[i].pos[k] - ps[i - 1].pos[k])));
    }
  }
  CHECK(saw_tile_cross && max_step_err < 1e-4, "live GTA6 tile cross=%d step_err=%.2e m", saw_tile_cross, max_step_err);

  // A point of the world, reprojected: < 0.01 output px in ordinary motion (pair 1->2) and over the tile border (pair 2->3), with the very
  // worldToViewMatrix and viewToClipMatrix that MTL4FXFrameInterpolator is given.
  float m2o[2];
  const float one[2] = {1.0f, 1.0f};
  xn_fg_mv_to_out(one, 1920u, 1080u, Lplay.w, Lplay.h, m2o);
  const int pairs[2] = {2, 3};   // 2 = normal motion within (-42,91), 3 = live (-42,91)->(-41,90) tile crossing
  double max_reproj_out = 0.0;
  for (int pi = 0; pi < 2; pi++) {
    const int t = pairs[pi];
    if (!mats[t - 1].valid || !mats[t].valid) continue;
    XnFgCamReproj rp;
    CHECK(xn_fg_cam_reproj_init(&rp, mats[t].view_to_clip, mats[t].world_to_view,
                                mats[t - 1].view_to_clip, mats[t - 1].world_to_view, Lplay.w, Lplay.h),
          "live GTA6 reproj init pair %d", t);
    double pair_max = 0.0;
    for (uint32_t gy = 32; gy < Lplay.h; gy += 48)
      for (uint32_t gx = 32; gx < Lplay.w; gx += 64) {
        const double dist = 4.0 + 30.0 * ((gx * 7u + gy * 13u) % 17u) / 16.0;
        double mv_exact[2];
        float d, pred[2];
        exact_mv(&Lplay, &ps[t], &ps[t - 1], gx, gy, dist, 0, &d, mv_exact);
        CHECK(reproj_m(&rp, gx, gy, d, pred), "live GTA6 reproj %u,%u", gx, gy);
        const float exf[2] = {(float)mv_exact[0], (float)mv_exact[1]};
        const double err = xn_fg_cam_mv_residual_out(pred, exf, m2o);
        pair_max = fmax(pair_max, err);
      }
    CHECK(pair_max < 0.01, "live GTA6 pair %d reprojection max=%.4f out px (want <0.01)", t, pair_max);
    max_reproj_out = fmax(max_reproj_out, pair_max);
  }

  // Live f=149 cutscene / FOV change (fy=2.65180 -> 3.32958, pos jump ~59 m) with reset_hint=1: re-anchors cleanly.
  {
    const Pose p149 = {{-1318.210, 2880.515, 11.394}, 0.5, -0.02};
    uint8_t cb[XN_FG_CAM_CB_MAX_BYTES];
    build_cb_gta6(cb, &Lcut, &p149, kLiveJit[7], NULL, NULL);
    XnFgCamFfx ffx;
    memset(&ffx, 0, sizeof ffx);
    ffx.cam_near = (float)Lcut.znear; ffx.cam_far = Lcut.ffx_far;
    ffx.fov_rad = (float)(g_mut == 7 ? Lcut.fov * 180.0 / M_PI : Lcut.fov);
    ffx.jitter[0] = (float)(0.5 * kLiveJit[7][0] * Lcut.w);
    ffx.jitter[1] = (float)(-0.5 * kLiveJit[7][1] * Lcut.h);
    ffx.render_w = Lcut.w; ffx.render_h = Lcut.h; ffx.depth_reversed = 1;
    XnFgCamMat o; XnFgCamCbStats s; int nr = -1;
    const uint64_t re0 = st.reanchors;
    const int v = validate_m(&st, cb, sizeof cb, &ffx, 1, 149u, &o, &nr, &s);
    CHECK(v == 1 && nr == 1 && st.reanchors == re0 + 1u && fabsf(s.fy - 3.32958f) < 1e-4f &&
          s.tile_x == -42 && s.tile_y == 90 && fabsf(o.world_to_view[12]) < 1e-6f &&
          fabsf(o.world_to_view[13]) < 1e-6f && fabsf(o.world_to_view[14]) < 1e-6f,
          "live f=149 cut: v=%d nr=%d fy=%.5f tile=%d,%d", v, nr, (double)s.fy, s.tile_x, s.tile_y);

    // Unhinted teleport (> 10 m/frame, consistent prevViewProj): must re-anchor cleanly & set need_reset=1.
    const Pose p_tele = {{-1293.210, 2880.515, 11.394}, 0.5, -0.02};   // +25 m single-frame jump
    build_cb_gta6(cb, &Lcut, &p_tele, kLiveJit[3], &p149, &Lcut);
    ffx.jitter[0] = (float)(0.5 * kLiveJit[3][0] * Lcut.w);
    ffx.jitter[1] = (float)(-0.5 * kLiveJit[3][1] * Lcut.h);
    const uint64_t re1 = st.reanchors, tp1 = st.teleports;
    const int vt = validate_m(&st, cb, sizeof cb, &ffx, 0, 150u, &o, &nr, &s);
    CHECK(vt == 1 && nr == 1 && st.reanchors == re1 + 1u && st.teleports == tp1 + 1u &&
          fabsf(o.world_to_view[12]) < 1e-6f && fabsf(o.world_to_view[13]) < 1e-6f && fabsf(o.world_to_view[14]) < 1e-6f,
          "unhinted 25 m teleport: v=%d nr=%d re=%llu tp=%llu t=(%.2f,%.2f,%.2f)", vt, nr,
          (unsigned long long)st.reanchors, (unsigned long long)st.teleports,
          (double)o.world_to_view[12], (double)o.world_to_view[13], (double)o.world_to_view[14]);
  }

  // Menu/loading screen history reset (xn_fg_cam_state_reset_history) + quick_check negative tests.
  if (!g_mut) {
    const uint64_t ok_before = st.frames_ok;
    xn_fg_cam_state_reset_history(&st);
    CHECK(!st.has_prev && !st.has_anchor && !st.last_fed_valid && st.frames_ok == ok_before, "state_reset_history");
    uint8_t cb[XN_FG_CAM_CB_MAX_BYTES];
    build_cb_gta6(cb, &Lplay, &ps[0], kLiveJit[0], NULL, NULL);
    CHECK(xn_fg_cam_quick_check(cb, sizeof cb) == 1, "quick_check valid");
    CHECK(xn_fg_cam_quick_check(NULL, sizeof cb) == 0, "quick_check NULL");
    CHECK(xn_fg_cam_quick_check(cb, XN_FG_CAM_CB_MIN_BYTES - 1u) == 0, "quick_check short");
    uint8_t bad[XN_FG_CAM_CB_MAX_BYTES];
    memset(bad, 0, sizeof bad);
    CHECK(xn_fg_cam_quick_check(bad, sizeof bad) == 0, "quick_check zeroed");
    memcpy(bad, cb, sizeof bad); ed_transpose(bad);
    CHECK(xn_fg_cam_quick_check(bad, sizeof bad) == 0, "quick_check transposed");
    memcpy(bad, cb, sizeof bad); put_f(bad, XN_FG_CAM_CB_V2C + 15 * 4, 1.0f); put_f(bad, XN_FG_CAM_CB_V2C + 11 * 4, 0.0f);
    CHECK(xn_fg_cam_quick_check(bad, sizeof bad) == 0, "quick_check ortho");
    memcpy(bad, cb, sizeof bad); put_f(bad, XN_FG_CAM_CB_VP, 99.0f);
    CHECK(xn_fg_cam_quick_check(bad, sizeof bad) == 0, "quick_check bad VP");
    memcpy(bad, cb, sizeof bad); put_f(bad, XN_FG_CAM_CB_W2V, NAN);
    CHECK(xn_fg_cam_quick_check(bad, sizeof bad) == 0, "quick_check NaN");
  }
  // prevViewProj built from the buffer's worldOrigin and this frame's jitter must close to < 1e-6 at 960x544 with the largest jitter (1.84e-3 NDC).
  if (!g_mut) {
    const Lens L960 = {"gta6-960x544-jit", 0, 1, 0, 1, 0, fov_play, 0.15, 10000.0, 16.0 / 9.0, 960, 544, 10000.0f};
    const Pose p0 = {{-1348.75, 2930.0, 31.75}, 0.0, 0.0};   // exact dyadic binary floats -> zero wo quantization
    const Pose p1 = {{-1348.25, 2930.0, 31.75}, 0.0, 0.0};
    const double j0[2] = {0.0, 0.0};
    const double j1[2] = {2.0 * 0.5 / 960.0, -2.0 * 0.5 / 544.0};   // 1.04e-3, -1.84e-3 NDC
    uint8_t cb0[XN_FG_CAM_CB_MAX_BYTES], cb1[XN_FG_CAM_CB_MAX_BYTES];
    build_cb_gta6(cb0, &L960, &p0, j0, NULL, NULL);
    build_cb_gta6(cb1, &L960, &p1, j1, &p0, &L960);
    XnFgCamFfx f0, f1;
    memset(&f0, 0, sizeof f0); memset(&f1, 0, sizeof f1);
    f0.cam_near = f1.cam_near = 0.15f; f0.cam_far = f1.cam_far = 10000.0f;
    f0.fov_rad = f1.fov_rad = (float)fov_play;
    f0.render_w = f1.render_w = 960; f0.render_h = f1.render_h = 544;
    f0.depth_reversed = f1.depth_reversed = 1;
    f1.jitter[0] = 0.5f; f1.jitter[1] = 0.5f;
    XnFgCamState s960; xn_fg_cam_state_init(&s960);
    XnFgCamMat m0, m1; XnFgCamCbStats st1; int nr0 = 0, nr1 = 0;
    CHECK(xn_fg_cam_validate_and_build(&s960, cb0, sizeof cb0, &f0, 0, 1, &m0, &nr0, NULL) == 1, "960x544 f0");
    CHECK(xn_fg_cam_validate_and_build(&s960, cb1, sizeof cb1, &f1, 0, 2, &m1, &nr1, &st1) == 1 &&
          st1.prev_checked && st1.prev_closure < 1e-6f && nr1 == 0,
          "960x544 max-jit cardinal pvp=%.2e rej=0x%x nr=%d", (double)st1.prev_closure, st1.reject_mask, nr1);
  }
  if (!g_quiet && !g_mut)
    printf("  live r86_68 GTA6 (-42,91)->(-41,90): max_pvp=%.2e max_step=%.2e m max_reproj=%.4f out px (0 resets across tile)\n",
           max_pvp, max_step_err, max_reproj_out);
}

// the history over a moved anchor (Redstone, FG_KEEP_ANCHOR)
// The last picture's clip space to this one's, as xnRedstoneEncode makes it.
static void to_cur_of(const XnFgCamMat *was, const XnFgCamMat *now, int shift, double m[16]) {
  double p[16], v[16], a[16], b[16];
  xn_fg_m4f_to_d(now->view_to_clip, p); xn_fg_m4f_to_d(now->world_to_view, v); xn_fg_m4d_mul(p, v, a);
  xn_fg_m4f_to_d(was->view_to_clip, p); xn_fg_m4f_to_d(was->world_to_view, v); xn_fg_m4d_mul(p, v, b);
  if (shift) move_anchor_m(b, was->anchor, now->anchor);
  (void)xn_fg_m4d_inverse(b, b);
  xn_fg_m4d_mul(a, b, m);
}
static Pose drive_at(double dist, uint32_t i) {   // straight on, the head turning a little
  const double yaw = 0.4;
  const Pose p = {{-1010.3 + dist * cos(yaw), 2047.9 + dist * sin(yaw), 35.2}, yaw + 0.05 * sin(0.05 * i), 0.02 * sin(0.07 * i)};
  return p;
}
// Pixel distance between where m (last clip to this clip) puts the point and where it truly is. The point: at ndc (xn, yn),
// z metres in front of the true camera `cur`.
static double carried_px(const Lens *L, const double m[16], const Pose *cur, const Pose *prev, double xn, double yn, double z) {
  double Rt[3][3], Rp[3][3], ct[3], cp[3], P[16], w[3], q[4], c[4];
  cam_rot(L, cur, Rt); cam_rot(L, prev, Rp); cam_pos(L, cur, ct); cam_pos(L, prev, cp);
  cam_proj(L, L->reversed, 0, 0, P);
  const double v[3] = {xn / P[0] * z, yn / P[5] * z, hand_s(L) * z};
  for (int k = 0; k < 3; k++) w[k] = Rt[0][k] * v[0] + Rt[1][k] * v[1] + Rt[2][k] * v[2] + ct[k] - cp[k];
  for (int k = 0; k < 3; k++) q[k] = Rp[k][0] * w[0] + Rp[k][1] * w[1] + Rp[k][2] * w[2];
  q[3] = 1.0;
  xn_fg_m4d_mul_vec(P, q, c);   // where the last picture shows it
  xn_fg_m4d_mul_vec(m, c, c);
  const double ex = (c[0] / c[3] - xn) * 0.5 * L->w, ey = (c[1] / c[3] - yn) * 0.5 * L->h;
  return isfinite(ex) && isfinite(ey) ? sqrt(ex * ex + ey * ey) : INFINITY;
}
// The same drive with an anchor that moves after lim metres and with one that never moves. Over the move every point must go
// where it goes without one, and where it truly goes, within the rounding of a float translation of lim metres.
static void check_anchor_move(const Lens *L, double lim) {
  const double step = 8.5, ulp = lim * 0x1p-23;   // below the 10 m of a teleport
  XnFgCamState st[2];
  XnFgCamMat was[2], now[2];
  memset(was, 0, sizeof was);
  for (int k = 0; k < 2; k++) xn_fg_cam_state_init(&st[k]);
  st[0].reanchor_m = lim;
  st[1].reanchor_m = 1e30;
  Pose prev = drive_at(0, 0);
  int moves = 0;
  double moved_px = 0, still_px = 0, unshifted_px = 0;
  const uint32_t n = (uint32_t)(lim / step) + 4u;
  for (uint32_t i = 0; i < n; i++) {
    const Pose cur = drive_at(step * i, i);
    uint8_t cb[XN_FG_CAM_CB_MAX_BYTES];
    build_cb(cb, L, &cur, i, i ? &prev : NULL);
    const XnFgCamFfx f = ffx_of(L, i);
    int nr[2] = {0, 0}, ok = 1;
    for (int k = 0; k < 2; k++) ok &= validate_m(&st[k], cb, sizeof cb, &f, 0, i + 1u, &now[k], &nr[k], NULL);
    if (!ok) { CHECK(0, "%s anchor %.0f m: frame %u rejected 0x%x", L->name, lim, i, now[0].reject_mask); return; }
    if (nr[1] != (i == 0) || now[1].anchor_moved || (!nr[0] && now[0].anchor_moved))
      CHECK(0, "%s anchor %.0f m: frame %u, a move where none is", L->name, lim, i);
    if (i && nr[0]) {
      moves++;
      CHECK(!resets_m(&now[0], nr[0], 1), "%s anchor %.0f m: the history is dropped", L->name, lim);
      CHECK(resets_m(&now[0], nr[0], 0), "%s anchor %.0f m: Apple's history is kept", L->name, lim);
      double a[16], b[16], c[16];
      to_cur_of(&was[0], &now[0], 1, a);
      to_cur_of(&was[1], &now[1], 1, b);
      to_cur_of(&was[0], &now[0], 0, c);
      const double zs[3] = {8, 40, 200};
      for (int k = 0; k < 27; k++) {
        const double xn = 0.8 * (k % 3 - 1), yn = 0.8 * (k / 3 % 3 - 1), z = zs[k / 9];
        const double tol = 4.0 * L->w * ulp / z;   // both translations wrong by a rounding each, seen at z metres, and some room
        const double ea = carried_px(L, a, &cur, &prev, xn, yn, z), eb = carried_px(L, b, &cur, &prev, xn, yn, z);
        CHECK(ea < tol && eb < tol, "%s anchor %.0f m, point %d at %.0f m: %.2e px off, without a move %.2e, allowed %.2e",
              L->name, lim, k, z, ea, eb, tol);
        moved_px = fmax(moved_px, ea); still_px = fmax(still_px, eb);
        unshifted_px = fmax(unshifted_px, carried_px(L, c, &cur, &prev, xn, yn, z));
      }
    }
    memcpy(was, now, sizeof was);
    prev = cur;
  }
  CHECK(moves == 1, "%s anchor %.0f m: %d moves", L->name, lim, moves);
  CHECK(unshifted_px > 20.0, "%s anchor %.0f m: the shift is not needed? %.2e px", L->name, lim, unshifted_px);
  if (!g_quiet && !g_mut)
    printf("  anchor %-14s moved after %5.0f m: %.1e px off, without a move %.1e, without the shift %.0f\n", L->name, lim,
           moved_px, still_px, unshifted_px);
}
// Cuts reset even where the anchor would have moved anyway: here it moves at every step.
static int step_resets(XnFgCamState *st, const Lens *L, const Pose *prev, const Pose *cur, uint32_t i, int hint, int *valid) {
  uint8_t cb[XN_FG_CAM_CB_MAX_BYTES];
  build_cb(cb, L, cur, i, prev);
  const XnFgCamFfx f = ffx_of(L, i);
  XnFgCamMat o;
  int nr = 0;
  *valid = validate_m(st, cb, sizeof cb, &f, hint, i + 1u, &o, &nr, NULL);
  return resets_m(&o, nr, 1);
}
static void check_cuts(const Lens *L) {
  const Pose p0 = drive_at(0, 0), p1 = drive_at(8.5, 1), p2 = drive_at(17, 2), p3 = drive_at(25.5, 3), away = drive_at(617, 2);
  XnFgCamState base, st;
  int v = 0, r;
  xn_fg_cam_state_init(&base);
  base.reanchor_m = 5.0;
  r = step_resets(&base, L, NULL, &p0, 0, 0, &v);
  CHECK(v && r, "first picture: valid %d resets %d", v, r);
  r = step_resets(&base, L, &p0, &p1, 1, 0, &v);
  CHECK(v && !r, "drive: valid %d resets %d", v, r);
  st = base;
  r = step_resets(&st, L, &p1, &p2, 2, 1, &v);
  CHECK(v && r, "the game's own reset: valid %d resets %d", v, r);
  st = base;
  r = step_resets(&st, L, &p1, &away, 2, 0, &v);
  CHECK(v && r && st.teleports == 1u, "600 m in one picture: valid %d resets %d", v, r);
  st = base;
  r = step_resets(&st, L, &away, &away, 2, 0, &v);   // the game's last camera is not the last picture's
  CHECK(!v && r, "a cut that check C5 finds: valid %d resets %d", v, r);
  st = base;
  XnFgCamMat o;
  int nr = 0;
  (void)validate_m(&st, NULL, 0u, NULL, 0, 3u, &o, &nr, NULL);
  CHECK(!o.valid && resets_m(&o, nr, 1), "camera lost: valid %d", o.valid);
  r = step_resets(&st, L, &p2, &p3, 3, 0, &v);
  CHECK(v && r, "camera back: valid %d resets %d", v, r);
  st = base;
  xn_fg_cam_state_reset_history(&st);
  r = step_resets(&st, L, &p1, &p2, 2, 0, &v);
  CHECK(v && r, "after a menu: valid %d resets %d", v, r);
}

static void run_all(void) {
  check_math();
  check_ftd();
  check_refusals();
  check_state();
  check_paths();
  check_live_gta6_r86_68();
  const PathCfg pa = {kA, {{-1010.3, 2047.9, 35.2}, 0.4, 0}, 0.9, 0.3, 130, 1e-3};
  const PathCfg pd = {kD, {{31.99, -0.01, 3.0}, 0.9, 0}, 0.9, 0.3, 230, 1e-3};
  const PathCfg pb = {kB, {{-1010.3, 2047.9, 35.2}, 2.2, 0}, 0.9, 0.3, 100, 1e-3};
  check_reproj(&pa, 121, 0.1);
  check_reproj(&pd, 201, 0.0);
  check_reproj(&pb, 61, 0.0);
  check_signs(&kA);
  check_signs(&kD);
  check_anchor_move(&kA, XN_FG_CAM_REANCHOR_M);
  check_anchor_move(&kD, XN_FG_CAM_REANCHOR_M);
  check_anchor_move(&kA, 10000.0);
  check_anchor_move(&kD, 10000.0);
  check_cuts(&kA);
  check_cuts(&kD);
}

int main(int argc, char **argv) {
  if (argc > 1 && !strcmp(argv[1], "--neg")) {
    g_quiet = 1;
    int det = 0;
    for (g_mut = 1; g_mut <= NMUT; g_mut++) {
      g_fail = 0;
      run_all();
      const int f = g_fail > 0;
      det += f;
      printf("NEG %d (%s): %s (%d failed checks)\n", g_mut, g_what[g_mut], f ? "DETECTED" : "MISSED", g_fail);
    }
    printf("NEG CONTROL DETECTED %d/%d\n", det, NMUT);
    return det == NMUT ? 1 : 2;
  }
  run_all();
  if (g_fail) { printf("test_fg_cam: %d of %d checks FAILED\n", g_fail, g_checks); return 1; }
  printf("test_fg_cam: PASS (%d checks: Criteria 1-5 on 4 car paths + 11 km re-anchor drive, refusals, state, "
         "C6 reprojection, C7 signs, FFX frameTimeDelta, history over a moved anchor)\n", g_checks);
  return 0;
}
