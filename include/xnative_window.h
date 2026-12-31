// The macOS window: NSWindow + CAMetalLayer, the Metal compositor for two planes, keyboard and gamepad input.
#ifndef XNATIVE_WINDOW_H
#define XNATIVE_WINDOW_H

#include <stdint.h>
#include "xn_hud.h"
#include "xn_input_tap.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct XnWindow XnWindow;

typedef struct XnLiveInput {
  _Atomic uint32_t buttons;      // GameInputGamepadButtons bitmask
  _Atomic float left_x;
  _Atomic float left_y;
  _Atomic float right_x;
  _Atomic float right_y;
  _Atomic float left_trigger;
  _Atomic float right_trigger;
  XnInputTaps taps;              // buttons that went down since the game's last read
} XnLiveInput;

// Creates the NSApplication + resizable NSWindow + CAMetalLayer + Metal compositor on the main thread.
// Must be called from the main thread before xnWindowRunLoop().
XnWindow *xnWindowCreate(void *mtl_device /* id<MTLDevice> */,
                         uint32_t width, uint32_t height,
                         const char *title,
                         XnLiveInput *input,
                         _Atomic int *stopping, int frame_gen);

// FPS overlay modes (F3 / ` cycles off -> pill -> panel -> off): one element of a fixed size each, see XnHud in xnative_window.m.
enum { XN_HUD_OFF = 0, XN_HUD_COMPACT = 1 /* the launcher's usual word, the pill too */, XN_HUD_DETAILED = 2 /* the opened panel */, XN_HUD_MINIMAL = 3 /* the pill */, XN_HUD_MEDIUM = 4 /* the pill with a second line: names and ms */ };

// Main thread, right after xnWindowCreate. The HUD starts as the pill, and any mode that is not off or the panel means the pill.
void xnWindowSetHudMode(XnWindow *win, int mode);
// on != 0: the title bar shows frame/FPS debug stats (refreshed every 0.5 s); otherwise it keeps the title passed
// to xnWindowCreate.
void xnWindowSetDebugTitle(XnWindow *win, int on);
// Caps CAMetalLayer.drawableSize and backing_wh to min(backing, max_drawable) on init and resize so macOS's
// Display Coprocessor scales display_res -> Retina at zero GPU cost while XnHud NSView stays native Retina.
// Passing 0 for either axis leaves that axis uncapped. The cap follows xnWindowPictureSize: first the shape, then the cap. Main thread, after xnWindowCreate.
void xnWindowSetMaxDrawableSize(XnWindow *win, uint32_t max_w, uint32_t max_h);

static inline void xnWindowClampDrawableSize(uint32_t backing_w, uint32_t backing_h,
                                             uint32_t max_w, uint32_t max_h,
                                             uint32_t *out_w, uint32_t *out_h) {
  uint32_t w = (max_w > 0u && backing_w > max_w) ? max_w : backing_w;
  uint32_t h = (max_h > 0u && backing_h > max_h) ? max_h : backing_h;
  if (out_w) *out_w = w;
  if (out_h) *out_h = h;
}

// The game draws 16:9. A view within 2 percent of that (3456x1976, a window that macOS made a little lower) is filled: nobody sees the stretch, but would see hair-thin bars.
static inline int xnWindowNearShape(double view_w, double view_h) {
  const double w = view_w * 9.0, h = view_h * 16.0, off = w > h ? w - h : h - w;
  return off <= h * 0.02;
}
// Where the picture goes in a view, in the view's own unit: all of it when it is near enough, otherwise the largest 16:9 rectangle; the rest of the view stays black.
static inline void xnWindowFitShape(double view_w, double view_h, double *out_w, double *out_h) {
  if (xnWindowNearShape(view_w, view_h)) { *out_w = view_w; *out_h = view_h; return; }
  const int wide = view_w * 9.0 > view_h * 16.0;
  *out_w = wide ? view_h * 16.0 / 9.0 : view_w;
  *out_h = wide ? view_h : view_w * 9.0 / 16.0;
}

// The size of the pictures for a view of so many pixels: the shape first, then the cap. keep_shape 0: the whole view, each axis capped alone, and the layer stretches it.
static inline void xnWindowPictureSize(uint32_t view_w, uint32_t view_h, uint32_t max_w, uint32_t max_h, int keep_shape,
                                       uint32_t *out_w, uint32_t *out_h) {
  if (keep_shape) {
    double w, h;
    xnWindowFitShape(view_w, view_h, &w, &h);
    view_w = (uint32_t)(w + 0.5);
    view_h = (uint32_t)(h + 0.5);
  }
  xnWindowClampDrawableSize(view_w, view_h, max_w, max_h, out_w, out_h);
}

void xnWindowPresentSink(void *ctx,
                         void *mtl_tex /* id<MTLTexture> BGRA8Unorm */,
                         uint64_t frame_no,
                         void (*release_fn)(void *),
                         void *release_ctx);
void xnWindowPresentPairSink(void *ctx,
                             void *interp_mtl_tex /* id<MTLTexture> or NULL */,
                             void *real_mtl_tex /* id<MTLTexture> */,
                             uint64_t frame_no,
                             uint64_t real_frame_ns,
                             void (*release_fn)(void *),
                             void *release_ctx);
// XNATIVE_HDR=1 and a screen that can: how many times brighter than white it can go (more than 1). 0: the window is SDR.
double xnWindowHdrHeadroom(const XnWindow *win);
void xnWindowBackingSize(void *ctx, uint32_t *out_w, uint32_t *out_h);

// Sampled on the main thread at 4 Hz while the window is open.
// inflight: pipelines being prepared, most of them only loaded from the cache on disk. compiling: real compiles under way; compiles_begun: this session.
typedef struct { uint64_t real_frames, inflight, completed, compiling, compiles_begun; } XnOverlayStats;
typedef XnOverlayStats (*XnOverlaySource)(void *ctx);

// What the overlay asks for, on the main thread, four times a second and only while it needs it: frames in both modes, facts in debug mode.
// report: key B, in every mode. Makes a folder, writes text into it and gives its path; the window adds the picture. 0: failed.
typedef struct {
  uint32_t (*frames)(void *ctx, XnHudFrame *out, uint32_t cap);
  void (*facts)(void *ctx, XnHudFacts *out);
  int (*report)(void *ctx, char *dir, size_t cap);
} XnHudSource;
void xnWindowSetHudSource(XnWindow *win, const XnHudSource *src, void *ctx);
// What the overlay cost the processor since the last question (main thread): asking for its numbers, and drawing. Showing it on the screen is not in it.
typedef struct { uint64_t ask_ns, asks, draw_ns, draws; } XnHudCost;
XnHudCost xnWindowHudCost(void);
void xnWindowNote(XnWindow *win, const char *text);   // main thread: a line at the lower right for a few seconds
void xnWindowReport(XnWindow *win);   // main thread: as key B

// Runs the AppKit event loop on the main thread until the window closes or *stopping becomes non-zero.
void xnWindowRunLoop(XnWindow *win, XnOverlaySource source, void *ctx);

// The in-game graphics menu (xn_gfx_menu.h). view: copies the state and returns its counter; out may be NULL. key: G was pressed. Both on the main thread.
typedef struct { uint32_t (*view)(void *ctx, void *out_XnGm); void (*key)(void *ctx); void (*counter)(void *ctx, int mode /* F3 changed it to this XN_HUD_ */); } XnMenuSource;
void xnWindowMenuShot(XnWindow *win, const char *path);   // tests: writes the open menu as it is drawn to a PNG, soon after
void xnWindowSetMenu(XnWindow *win, const XnMenuSource *src, void *ctx, int kept /* choices are written to a file */);

// Destroys window resources (call on main thread after xnWindowRunLoop returns).
void xnWindowDestroy(XnWindow *win);

#ifdef __cplusplus
}
#endif

#endif
