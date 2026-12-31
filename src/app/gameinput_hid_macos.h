// C interface to the IOHIDManager gamepad fallback. Kept apart from xnative_com.h because CoreFoundation/CFPlugInCOM.h (pulled by IOKit HID) collides
// with the Win32 COM definitions (REFIID/HRESULT/S_OK).
#ifndef XNATIVE_GAMEINPUT_HID_MACOS_H
#define XNATIVE_GAMEINPUT_HID_MACOS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
  XN_HID_MAX_PADS = 8,
  // Matches GameInputGamepadButtons bit values in include/xnative_gameinput.h.
  XN_HID_BTN_MENU             = 0x00000001u,
  XN_HID_BTN_VIEW             = 0x00000002u,
  XN_HID_BTN_A                = 0x00000004u,
  XN_HID_BTN_B                = 0x00000008u,
  XN_HID_BTN_X                = 0x00000010u,
  XN_HID_BTN_Y                = 0x00000020u,
  XN_HID_BTN_DPAD_UP          = 0x00000040u,
  XN_HID_BTN_DPAD_DOWN        = 0x00000080u,
  XN_HID_BTN_DPAD_LEFT        = 0x00000100u,
  XN_HID_BTN_DPAD_RIGHT       = 0x00000200u,
  XN_HID_BTN_LEFT_SHOULDER    = 0x00000400u,
  XN_HID_BTN_RIGHT_SHOULDER   = 0x00000800u,
  XN_HID_BTN_LEFT_THUMBSTICK  = 0x00001000u,
  XN_HID_BTN_RIGHT_THUMBSTICK = 0x00002000u
};

typedef struct XnHidPadSnapshot {
  char product[128];
  uint32_t buttons;
  float leftTrigger;
  float rightTrigger;
  float leftThumbstickX;
  float leftThumbstickY;
  float rightThumbstickX;
  float rightThumbstickY;
} XnHidPadSnapshot;

typedef struct XnHidGamepadMonitor XnHidGamepadMonitor;

XnHidGamepadMonitor *xnHidGamepadStart(void);
uint32_t xnHidGamepadSnapshot(XnHidGamepadMonitor *mon, XnHidPadSnapshot *out, uint32_t cap, int taps /* the game's read, xn_input_tap.h */);
void xnHidGamepadUsed(XnHidGamepadMonitor *mon, uint32_t buttons);   // the in-game menu acted on these: no longer noted for the game (xnTapUsed)
void xnHidGamepadStop(XnHidGamepadMonitor *mon);

// Pure conversion helpers (exposed for unit tests).
float xnHidNormStick(int64_t raw, int64_t lmin, int64_t lmax, int invert);
float xnHidNormTrigger(int64_t raw, int64_t lmin, int64_t lmax);
uint32_t xnHidHatToButtons(int64_t raw, int64_t lmin, int64_t lmax);
uint32_t xnHidMapButtonBits(uint32_t raw_btn_bits, int android_layout,
                            int *out_dig_lt, int *out_dig_rt);

#ifdef __cplusplus
}
#endif

#endif
