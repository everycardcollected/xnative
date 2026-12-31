// IOHIDManager fallback for Bluetooth/USB HID gamepads that Apple's GameController.framework does not show (e.g. 8BitDo Ultimate 2C Wireless
// 0x2DC8:0x301B BLE).

#import <Foundation/Foundation.h>
#import <IOKit/hid/IOHIDManager.h>
#import <IOKit/hid/IOHIDUsageTables.h>
#include "gameinput_hid_macos.h"
#include "xn_input_tap.h"
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct XnHidAxis {
  uint32_t page;
  uint32_t usage;
  CFIndex lmin;
  CFIndex lmax;
  uint8_t present;
} XnHidAxis;

typedef struct XnHidPad {
  IOHIDDeviceRef dev;
  uint32_t vid;
  uint32_t pid;
  char product[128];
  uint8_t android_layout;

  XnHidAxis ax_lx;
  XnHidAxis ax_ly;
  XnHidAxis ax_rx;
  XnHidAxis ax_ry;
  XnHidAxis ax_lt;
  XnHidAxis ax_rt;
  XnHidAxis ax_hat;

  uint32_t btn_bits;
  uint32_t hat_bits;
  uint32_t dpad_bits;
  uint32_t consumer_bits;
  float lx;
  float ly;
  float rx;
  float ry;
  float analog_lt;
  float analog_rt;
  uint8_t seen_analog_lt;
  uint8_t seen_analog_rt;
  XnInputTaps taps;
} XnHidPad;

float xnHidNormStick(int64_t raw, int64_t lmin, int64_t lmax, int invert) {
  if (lmax <= lmin) return 0.0f;
  double mid = 0.5 * ((double)lmin + (double)lmax);
  double half = 0.5 * ((double)lmax - (double)lmin);
  if (half <= 0.0) return 0.0f;
  float v = (float)(((double)raw - mid) / half);
  if (v < -1.0f) v = -1.0f;
  if (v > 1.0f) v = 1.0f;
  if (invert) v = -v;
  if (fabsf(v) < 0.025f) v = 0.0f;
  return v;
}

float xnHidNormTrigger(int64_t raw, int64_t lmin, int64_t lmax) {
  if (lmax <= lmin) return 0.0f;
  float v = (float)(((double)raw - (double)lmin) / ((double)lmax - (double)lmin));
  if (v < 0.01f) return 0.0f;
  if (v > 1.0f) return 1.0f;
  return v;
}

uint32_t xnHidHatToButtons(int64_t raw, int64_t lmin, int64_t lmax) {
  if (raw < lmin || raw > lmax) return 0u;
  int64_t span = lmax - lmin;
  int64_t dir = raw - lmin;
  if (span == 7) {
    static const uint32_t kHat8[8] = {
      XN_HID_BTN_DPAD_UP,
      XN_HID_BTN_DPAD_UP | XN_HID_BTN_DPAD_RIGHT,
      XN_HID_BTN_DPAD_RIGHT,
      XN_HID_BTN_DPAD_DOWN | XN_HID_BTN_DPAD_RIGHT,
      XN_HID_BTN_DPAD_DOWN,
      XN_HID_BTN_DPAD_DOWN | XN_HID_BTN_DPAD_LEFT,
      XN_HID_BTN_DPAD_LEFT,
      XN_HID_BTN_DPAD_UP | XN_HID_BTN_DPAD_LEFT,
    };
    return kHat8[dir];
  }
  if (span == 3) {
    static const uint32_t kHat4[4] = {
      XN_HID_BTN_DPAD_UP,
      XN_HID_BTN_DPAD_RIGHT,
      XN_HID_BTN_DPAD_DOWN,
      XN_HID_BTN_DPAD_LEFT,
    };
    return kHat4[dir];
  }
  return 0u;
}

uint32_t xnHidMapButtonBits(uint32_t raw_btn_bits, int android_layout,
                            int *out_dig_lt, int *out_dig_rt) {
  uint32_t btns = 0u;
  int dig_lt = 0;
  int dig_rt = 0;

  if (android_layout) {
    // Standard Android / 8BitDo BLE HID layout (15/16-button descriptor, e.g. 8BitDo Ultimate 2C 0x2DC8:0x301B):
    // b0=A, b1=B, (b2=C/paddle), b3=X, b4=Y, (b5=Z/paddle), b6=LB, b7=RB,
    // b8=L2, b9=R2, b10=View, b11=Menu, (b12=Guide), b13=L3, b14=R3.
    if (raw_btn_bits & (1u << 0))  btns |= XN_HID_BTN_A;
    if (raw_btn_bits & (1u << 1))  btns |= XN_HID_BTN_B;
    if (raw_btn_bits & (1u << 3))  btns |= XN_HID_BTN_X;
    if (raw_btn_bits & (1u << 4))  btns |= XN_HID_BTN_Y;
    if (raw_btn_bits & (1u << 6))  btns |= XN_HID_BTN_LEFT_SHOULDER;
    if (raw_btn_bits & (1u << 7))  btns |= XN_HID_BTN_RIGHT_SHOULDER;
    if (raw_btn_bits & (1u << 10)) btns |= XN_HID_BTN_VIEW;
    if (raw_btn_bits & (1u << 11)) btns |= XN_HID_BTN_MENU;
    if (raw_btn_bits & (1u << 13)) btns |= XN_HID_BTN_LEFT_THUMBSTICK;
    if (raw_btn_bits & (1u << 14)) btns |= XN_HID_BTN_RIGHT_THUMBSTICK;
    dig_lt = (raw_btn_bits & (1u << 8)) != 0;
    dig_rt = (raw_btn_bits & (1u << 9)) != 0;
  } else {
    // Classic DirectInput 10-14 button layout.
    if (raw_btn_bits & (1u << 0)) btns |= XN_HID_BTN_A;
    if (raw_btn_bits & (1u << 1)) btns |= XN_HID_BTN_B;
    if (raw_btn_bits & (1u << 2)) btns |= XN_HID_BTN_X;
    if (raw_btn_bits & (1u << 3)) btns |= XN_HID_BTN_Y;
    if (raw_btn_bits & (1u << 4)) btns |= XN_HID_BTN_LEFT_SHOULDER;
    if (raw_btn_bits & (1u << 5)) btns |= XN_HID_BTN_RIGHT_SHOULDER;
    if (raw_btn_bits & (1u << 6)) btns |= XN_HID_BTN_VIEW;
    if (raw_btn_bits & (1u << 7)) btns |= XN_HID_BTN_MENU;
    if (raw_btn_bits & (1u << 8)) btns |= XN_HID_BTN_LEFT_THUMBSTICK;
    if (raw_btn_bits & (1u << 9)) btns |= XN_HID_BTN_RIGHT_THUMBSTICK;
  }

  if (out_dig_lt) *out_dig_lt = dig_lt;
  if (out_dig_rt) *out_dig_rt = dig_rt;
  return btns;
}

static void hid_apply_element_value(XnHidPad *p, uint32_t page, uint32_t usage, CFIndex raw) {
  if (page == kHIDPage_Button) {
    if (usage >= 1u && usage <= 32u) {
      uint32_t bit = 1u << (usage - 1u);
      if (raw != 0) p->btn_bits |= bit;
      else p->btn_bits &= ~bit;
    }
    return;
  }
  if (page == kHIDPage_Consumer && usage == kHIDUsage_Csmr_ACBack) {
    if (raw != 0) p->consumer_bits |= XN_HID_BTN_VIEW;
    else p->consumer_bits &= ~XN_HID_BTN_VIEW;
    return;
  }
  if (page == kHIDPage_GenericDesktop) {
    if (usage == kHIDUsage_GD_DPadUp) {
      if (raw) p->dpad_bits |= XN_HID_BTN_DPAD_UP;
      else p->dpad_bits &= ~XN_HID_BTN_DPAD_UP;
      return;
    }
    if (usage == kHIDUsage_GD_DPadDown) {
      if (raw) p->dpad_bits |= XN_HID_BTN_DPAD_DOWN;
      else p->dpad_bits &= ~XN_HID_BTN_DPAD_DOWN;
      return;
    }
    if (usage == kHIDUsage_GD_DPadLeft) {
      if (raw) p->dpad_bits |= XN_HID_BTN_DPAD_LEFT;
      else p->dpad_bits &= ~XN_HID_BTN_DPAD_LEFT;
      return;
    }
    if (usage == kHIDUsage_GD_DPadRight) {
      if (raw) p->dpad_bits |= XN_HID_BTN_DPAD_RIGHT;
      else p->dpad_bits &= ~XN_HID_BTN_DPAD_RIGHT;
      return;
    }
  }

  if (p->ax_hat.present && page == p->ax_hat.page && usage == p->ax_hat.usage) {
    p->hat_bits = xnHidHatToButtons((int64_t)raw, (int64_t)p->ax_hat.lmin, (int64_t)p->ax_hat.lmax);
    return;
  }
  if (p->ax_lx.present && page == p->ax_lx.page && usage == p->ax_lx.usage) {
    p->lx = xnHidNormStick((int64_t)raw, (int64_t)p->ax_lx.lmin, (int64_t)p->ax_lx.lmax, 0);
    return;
  }
  if (p->ax_ly.present && page == p->ax_ly.page && usage == p->ax_ly.usage) {
    p->ly = xnHidNormStick((int64_t)raw, (int64_t)p->ax_ly.lmin, (int64_t)p->ax_ly.lmax, 1);
    return;
  }
  if (p->ax_rx.present && page == p->ax_rx.page && usage == p->ax_rx.usage) {
    p->rx = xnHidNormStick((int64_t)raw, (int64_t)p->ax_rx.lmin, (int64_t)p->ax_rx.lmax, 0);
    return;
  }
  if (p->ax_ry.present && page == p->ax_ry.page && usage == p->ax_ry.usage) {
    p->ry = xnHidNormStick((int64_t)raw, (int64_t)p->ax_ry.lmin, (int64_t)p->ax_ry.lmax, 1);
    return;
  }
  if (p->ax_lt.present && page == p->ax_lt.page && usage == p->ax_lt.usage) {
    p->analog_lt = xnHidNormTrigger((int64_t)raw, (int64_t)p->ax_lt.lmin, (int64_t)p->ax_lt.lmax);
    if (p->analog_lt > 0.0f) p->seen_analog_lt = 1u;
    return;
  }
  if (p->ax_rt.present && page == p->ax_rt.page && usage == p->ax_rt.usage) {
    p->analog_rt = xnHidNormTrigger((int64_t)raw, (int64_t)p->ax_rt.lmin, (int64_t)p->ax_rt.lmax);
    if (p->analog_rt > 0.0f) p->seen_analog_rt = 1u;
    return;
  }
}

static uint32_t hid_buttons(const XnHidPad *p, int *dig_lt, int *dig_rt) {
  return p->hat_bits | p->dpad_bits | p->consumer_bits | xnHidMapButtonBits(p->btn_bits, (int)p->android_layout, dig_lt, dig_rt);
}

static void hid_build_snapshot(const XnHidPad *p, XnHidPadSnapshot *out) {
  memset(out, 0, sizeof(*out));
  memcpy(out->product, p->product, sizeof(out->product));
  int dig_lt = 0, dig_rt = 0;
  out->buttons = hid_buttons(p, &dig_lt, &dig_rt);
  out->leftThumbstickX = p->lx;
  out->leftThumbstickY = p->ly;
  out->rightThumbstickX = p->rx;
  out->rightThumbstickY = p->ry;
  out->leftTrigger = (p->analog_lt == 0.0f && !p->seen_analog_lt && dig_lt) ? 1.0f : p->analog_lt;
  out->rightTrigger = (p->analog_rt == 0.0f && !p->seen_analog_rt && dig_rt) ? 1.0f : p->analog_rt;
}

static uint32_t hid_get_u32_prop(IOHIDDeviceRef dev, CFStringRef key) {
  CFTypeRef ref = IOHIDDeviceGetProperty(dev, key);
  if (!ref || CFGetTypeID(ref) != CFNumberGetTypeID()) return 0u;
  int64_t val = 0;
  if (!CFNumberGetValue((CFNumberRef)ref, kCFNumberSInt64Type, &val) || val < 0) return 0u;
  return (uint32_t)val;
}

static void hid_get_str_prop(IOHIDDeviceRef dev, CFStringRef key, char *dst, size_t cap) {
  if (!cap) return;
  dst[0] = '\0';
  CFTypeRef ref = IOHIDDeviceGetProperty(dev, key);
  if (!ref || CFGetTypeID(ref) != CFStringGetTypeID()) return;
  (void)CFStringGetCString((CFStringRef)ref, dst, (CFIndex)cap, kCFStringEncodingUTF8);
}

static bool hid_is_input(IOHIDElementRef el) {
  const IOHIDElementType type = IOHIDElementGetType(el);
  return type == kIOHIDElementTypeInput_Misc || type == kIOHIDElementTypeInput_Button || type == kIOHIDElementTypeInput_Axis;
}

static void hid_init_pad(XnHidPad *p, IOHIDDeviceRef dev) {
  memset(p, 0, sizeof(*p));
  p->dev = (IOHIDDeviceRef)CFRetain(dev);
  p->vid = hid_get_u32_prop(dev, CFSTR(kIOHIDVendorIDKey));
  p->pid = hid_get_u32_prop(dev, CFSTR(kIOHIDProductIDKey));
  hid_get_str_prop(dev, CFSTR(kIOHIDProductKey), p->product, sizeof(p->product));

  XnHidAxis raw_x = {0}, raw_y = {0}, raw_z = {0}, raw_rx = {0}, raw_ry = {0}, raw_rz = {0};
  XnHidAxis sim_brake = {0}, sim_accel = {0}, hat = {0};
  uint32_t max_btn_usage = 0u;

  CFArrayRef elems = IOHIDDeviceCopyMatchingElements(dev, NULL, kIOHIDOptionsTypeNone);
  if (elems) {
    CFIndex n = CFArrayGetCount(elems);
    for (CFIndex i = 0; i < n; i++) {
      IOHIDElementRef el = (IOHIDElementRef)CFArrayGetValueAtIndex(elems, i);
      if (!hid_is_input(el)) continue;
      uint32_t page = IOHIDElementGetUsagePage(el);
      uint32_t usage = IOHIDElementGetUsage(el);
      CFIndex lmin = IOHIDElementGetLogicalMin(el);
      CFIndex lmax = IOHIDElementGetLogicalMax(el);

      if (page == kHIDPage_Button) {
        if (usage > max_btn_usage && usage <= 32u) max_btn_usage = usage;
      } else if (page == kHIDPage_GenericDesktop) {
        XnHidAxis a = { page, usage, lmin, lmax, 1u };
        if (usage == kHIDUsage_GD_X && !raw_x.present) raw_x = a;
        else if (usage == kHIDUsage_GD_Y && !raw_y.present) raw_y = a;
        else if (usage == kHIDUsage_GD_Z && !raw_z.present) raw_z = a;
        else if (usage == kHIDUsage_GD_Rx && !raw_rx.present) raw_rx = a;
        else if (usage == kHIDUsage_GD_Ry && !raw_ry.present) raw_ry = a;
        else if (usage == kHIDUsage_GD_Rz && !raw_rz.present) raw_rz = a;
        else if (usage == kHIDUsage_GD_Hatswitch && !hat.present) hat = a;
      } else if (page == kHIDPage_Simulation) {
        XnHidAxis a = { page, usage, lmin, lmax, 1u };
        if (usage == kHIDUsage_Sim_Brake && !sim_brake.present) sim_brake = a;
        else if (usage == kHIDUsage_Sim_Accelerator && !sim_accel.present) sim_accel = a;
      }
    }

    p->android_layout = (p->vid == 0x2DC8u || max_btn_usage >= 15u) ? 1u : 0u;
    p->ax_lx = raw_x;
    p->ax_ly = raw_y;
    p->ax_hat = hat;

    if (sim_brake.present || sim_accel.present) {
      p->ax_lt = sim_brake;
      p->ax_rt = sim_accel;
      p->ax_rx = raw_rx.present ? raw_rx : raw_z;
      p->ax_ry = raw_ry.present ? raw_ry : raw_rz;
    } else if (raw_rx.present && raw_ry.present && (raw_z.present || raw_rz.present)) {
      p->ax_rx = raw_rx;
      p->ax_ry = raw_ry;
      p->ax_lt = raw_z;
      p->ax_rt = raw_rz;
    } else {
      p->ax_rx = raw_z;
      p->ax_ry = raw_rz;
      p->ax_lt = raw_rx;
      p->ax_rt = raw_ry;
    }

    // Seed initial resting values from the device.
    for (CFIndex i = 0; i < n; i++) {
      IOHIDElementRef el = (IOHIDElementRef)CFArrayGetValueAtIndex(elems, i);
      if (!hid_is_input(el)) continue;
      IOHIDValueRef val = NULL;
      if (IOHIDDeviceGetValue(dev, el, &val) == kIOReturnSuccess && val) {
        hid_apply_element_value(p, IOHIDElementGetUsagePage(el),
                                IOHIDElementGetUsage(el),
                                IOHIDValueGetIntegerValue(val));
      }
    }
    CFRelease(elems);
  }
}

@interface XnHidMonitorObj : NSObject {
@public
  IOHIDManagerRef mgr;
  dispatch_queue_t queue;
  dispatch_semaphore_t cancelSem;
  pthread_mutex_t mu;
  XnHidPad pads[XN_HID_MAX_PADS];
  uint32_t padCount;
  BOOL started;
  BOOL opened;
  uint32_t inputLogCount;
}
- (void)start;
- (void)stop;
- (uint32_t)snapshot:(XnHidPadSnapshot *)out cap:(uint32_t)cap taps:(int)taps;
- (void)used:(uint32_t)buttons;
@end

static void hid_on_match(void *ctx, IOReturn res, void *sender, IOHIDDeviceRef dev) {
  (void)res; (void)sender;
  if (!ctx || !dev) return;
  XnHidMonitorObj *hb = (__bridge XnHidMonitorObj *)ctx;
  pthread_mutex_lock(&hb->mu);
  for (uint32_t i = 0; i < hb->padCount; i++) {
    if (hb->pads[i].dev == dev) {
      pthread_mutex_unlock(&hb->mu);
      return;
    }
  }
  if (hb->padCount < XN_HID_MAX_PADS) {
    XnHidPad *slot = &hb->pads[hb->padCount++];
    hid_init_pad(slot, dev);
    fprintf(stderr, "[xnative] HID gamepad connected: '%s' vid=0x%04x pid=0x%04x layout=%s\n",
            slot->product[0] ? slot->product : "(unknown)",
            slot->vid, slot->pid,
            slot->android_layout ? "android/8bitdo" : "dinput");
    fflush(stderr);
  }
  pthread_mutex_unlock(&hb->mu);
}

static void hid_on_remove(void *ctx, IOReturn res, void *sender, IOHIDDeviceRef dev) {
  (void)res; (void)sender;
  if (!ctx || !dev) return;
  XnHidMonitorObj *hb = (__bridge XnHidMonitorObj *)ctx;
  pthread_mutex_lock(&hb->mu);
  for (uint32_t i = 0; i < hb->padCount; i++) {
    if (hb->pads[i].dev == dev) {
      fprintf(stderr, "[xnative] HID gamepad disconnected: '%s'\n",
              hb->pads[i].product[0] ? hb->pads[i].product : "(unknown)");
      fflush(stderr);
      CFRelease(hb->pads[i].dev);
      for (uint32_t j = i + 1u; j < hb->padCount; j++) hb->pads[j - 1u] = hb->pads[j];
      hb->padCount--;
      break;
    }
  }
  pthread_mutex_unlock(&hb->mu);
}

static void hid_on_value(void *ctx, IOReturn res, void *sender, IOHIDValueRef val) {
  (void)res; (void)sender;
  if (!ctx || !val) return;
  IOHIDElementRef el = IOHIDValueGetElement(val);
  if (!el) return;
  IOHIDDeviceRef dev = IOHIDElementGetDevice(el);
  if (!dev) return;
  uint32_t page = IOHIDElementGetUsagePage(el);
  uint32_t usage = IOHIDElementGetUsage(el);
  CFIndex raw = IOHIDValueGetIntegerValue(val);

  XnHidMonitorObj *hb = (__bridge XnHidMonitorObj *)ctx;
  pthread_mutex_lock(&hb->mu);
  for (uint32_t i = 0; i < hb->padCount; i++) {
    if (hb->pads[i].dev == dev) {
      const uint32_t was = hid_buttons(&hb->pads[i], NULL, NULL);
      hid_apply_element_value(&hb->pads[i], page, usage, raw);
      const uint32_t went = hid_buttons(&hb->pads[i], NULL, NULL) & ~was;
      if (went) xnTapDown(&hb->pads[i].taps, went, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
      if (hb->inputLogCount < 8u && (page == kHIDPage_Button ? raw != 0 : 1)) {
        XnHidPadSnapshot snap;
        hid_build_snapshot(&hb->pads[i], &snap);
        if (snap.buttons || snap.leftTrigger > 0.1f || snap.rightTrigger > 0.1f ||
            fabsf(snap.leftThumbstickX) > 0.2f || fabsf(snap.leftThumbstickY) > 0.2f) {
          hb->inputLogCount++;
          fprintf(stderr,
                  "[xnative] HID input #%u: page=0x%02x usage=0x%04x raw=%ld -> btns=0x%x lt=%.2f rt=%.2f L=(%.2f,%.2f)\n",
                  hb->inputLogCount, page, usage, (long)raw, snap.buttons,
                  snap.leftTrigger, snap.rightTrigger, snap.leftThumbstickX, snap.leftThumbstickY);
          fflush(stderr);
        }
      }
      break;
    }
  }
  pthread_mutex_unlock(&hb->mu);
}

@implementation XnHidMonitorObj
- (instancetype)init {
  self = [super init];
  if (self) {
    pthread_mutex_init(&mu, NULL);
    queue = dispatch_queue_create("xnative.hid.gamepad", DISPATCH_QUEUE_SERIAL);
    cancelSem = dispatch_semaphore_create(0);
  }
  return self;
}

- (void)start {
  if (started) return;
  mgr = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
  if (!mgr) return;

  NSArray *matches = @[
    @{ @(kIOHIDDeviceUsagePageKey): @(kHIDPage_GenericDesktop),
       @(kIOHIDDeviceUsageKey):     @(kHIDUsage_GD_GamePad) },
    @{ @(kIOHIDDeviceUsagePageKey): @(kHIDPage_GenericDesktop),
       @(kIOHIDDeviceUsageKey):     @(kHIDUsage_GD_Joystick) },
  ];
  IOHIDManagerSetDeviceMatchingMultiple(mgr, (__bridge CFArrayRef)matches);
  IOHIDManagerRegisterDeviceMatchingCallback(mgr, hid_on_match, (__bridge void *)self);
  IOHIDManagerRegisterDeviceRemovalCallback(mgr, hid_on_remove, (__bridge void *)self);
  IOHIDManagerRegisterInputValueCallback(mgr, hid_on_value, (__bridge void *)self);
  IOHIDManagerSetDispatchQueue(mgr, queue);

  dispatch_semaphore_t sem = cancelSem;
  IOHIDManagerSetCancelHandler(mgr, ^{
    dispatch_semaphore_signal(sem);
  });
  IOReturn kr = IOHIDManagerOpen(mgr, kIOHIDOptionsTypeNone);
  if (kr == kIOReturnSuccess) {
    opened = YES;
  } else {
    fprintf(stderr, "[xnative] HID manager open failed: kr=0x%x\n", (unsigned)kr);
    fflush(stderr);
  }
  started = YES;
  IOHIDManagerActivate(mgr);
}

- (void)stop {
  if (started && mgr) {
    IOHIDManagerCancel(mgr);
    dispatch_semaphore_wait(cancelSem, DISPATCH_TIME_FOREVER);
    if (opened) {
      IOHIDManagerClose(mgr, kIOHIDOptionsTypeNone);
      opened = NO;
    }
    CFRelease(mgr);
    mgr = NULL;
    started = NO;
  } else if (mgr) {
    if (opened) {
      IOHIDManagerClose(mgr, kIOHIDOptionsTypeNone);
      opened = NO;
    }
    CFRelease(mgr);
    mgr = NULL;
  }
  pthread_mutex_lock(&mu);
  for (uint32_t i = 0; i < padCount; i++) {
    if (pads[i].dev) CFRelease(pads[i].dev);
  }
  padCount = 0;
  pthread_mutex_unlock(&mu);
}

- (uint32_t)snapshot:(XnHidPadSnapshot *)out cap:(uint32_t)cap taps:(int)taps {
  pthread_mutex_lock(&mu);
  uint32_t n = padCount < cap ? padCount : cap;
  for (uint32_t i = 0; i < n; i++) {
    hid_build_snapshot(&pads[i], &out[i]);
    if (taps) out[i].buttons = xnTapRead(&pads[i].taps, out[i].buttons, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
  }
  pthread_mutex_unlock(&mu);
  return n;
}
- (void)used:(uint32_t)buttons {
  pthread_mutex_lock(&mu);
  for (uint32_t i = 0; i < padCount; i++) xnTapUsed(&pads[i].taps, buttons);
  pthread_mutex_unlock(&mu);
}

- (void)dealloc {
  [self stop];
  pthread_mutex_destroy(&mu);
}
@end

struct XnHidGamepadMonitor {
  void *obj;
};

XnHidGamepadMonitor *xnHidGamepadStart(void) {
  @autoreleasepool {
    XnHidGamepadMonitor *m = (XnHidGamepadMonitor *)calloc(1, sizeof(*m));
    if (!m) return NULL;
    XnHidMonitorObj *obj = [XnHidMonitorObj new];
    [obj start];
    m->obj = (__bridge_retained void *)obj;
    return m;
  }
}

uint32_t xnHidGamepadSnapshot(XnHidGamepadMonitor *mon, XnHidPadSnapshot *out, uint32_t cap, int taps) {
  if (!mon || !mon->obj || !out || !cap) return 0u;
  @autoreleasepool {
    XnHidMonitorObj *obj = (__bridge XnHidMonitorObj *)mon->obj;
    return [obj snapshot:out cap:cap taps:taps];
  }
}

void xnHidGamepadUsed(XnHidGamepadMonitor *mon, uint32_t buttons) {
  if (!mon || !mon->obj) return;
  @autoreleasepool {
    XnHidMonitorObj *obj = (__bridge XnHidMonitorObj *)mon->obj;
    [obj used:buttons];
  }
}

void xnHidGamepadStop(XnHidGamepadMonitor *mon) {
  if (!mon) return;
  @autoreleasepool {
    if (mon->obj) {
      XnHidMonitorObj *obj = (__bridge_transfer XnHidMonitorObj *)mon->obj;
      mon->obj = NULL;
      [obj stop];
    }
    free(mon);
  }
}
