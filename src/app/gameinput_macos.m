// macOS GameController.framework + IOHIDManager bridge feeding xnativeGameInputPushGamepad.

#import <Foundation/Foundation.h>
#import <GameController/GameController.h>
#include "xnative_gameinput.h"
#include "gameinput_hid_macos.h"
#include "xn_input_tap.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>

_Static_assert(XN_HID_BTN_MENU == GameInputGamepadMenu, "HID menu bit mismatch");
_Static_assert(XN_HID_BTN_VIEW == GameInputGamepadView, "HID view bit mismatch");
_Static_assert(XN_HID_BTN_A == GameInputGamepadA, "HID A bit mismatch");
_Static_assert(XN_HID_BTN_B == GameInputGamepadB, "HID B bit mismatch");
_Static_assert(XN_HID_BTN_X == GameInputGamepadX, "HID X bit mismatch");
_Static_assert(XN_HID_BTN_Y == GameInputGamepadY, "HID Y bit mismatch");
_Static_assert(XN_HID_BTN_DPAD_UP == GameInputGamepadDPadUp, "HID DPadUp bit mismatch");
_Static_assert(XN_HID_BTN_DPAD_DOWN == GameInputGamepadDPadDown, "HID DPadDown bit mismatch");
_Static_assert(XN_HID_BTN_DPAD_LEFT == GameInputGamepadDPadLeft, "HID DPadLeft bit mismatch");
_Static_assert(XN_HID_BTN_DPAD_RIGHT == GameInputGamepadDPadRight, "HID DPadRight bit mismatch");
_Static_assert(XN_HID_BTN_LEFT_SHOULDER == GameInputGamepadLeftShoulder, "HID LB bit mismatch");
_Static_assert(XN_HID_BTN_RIGHT_SHOULDER == GameInputGamepadRightShoulder, "HID RB bit mismatch");
_Static_assert(XN_HID_BTN_LEFT_THUMBSTICK == GameInputGamepadLeftThumbstick, "HID L3 bit mismatch");
_Static_assert(XN_HID_BTN_RIGHT_THUMBSTICK == GameInputGamepadRightThumbstick, "HID R3 bit mismatch");

@interface XnPad : NSObject {
@public
  XnInputTaps taps;
}
@property (nonatomic, strong) GCController *ctrl;
@end
@implementation XnPad
@end

// Notification blocks can outlive observer removal. Publish a snapshot
// without touching the bridge or GameInput from the callback thread.
@interface XnPadList : NSObject
@property (atomic, copy) NSArray<XnPad *> *pads;
@end
@implementation XnPadList
@end

struct XnMacGameControllerBridge {
  void *list;
  XnHidGamepadMonitor *hid;
  uint32_t connected;
  IGameInput *gi;
  void *connect_obs;
  void *disconnect_obs;
};

static XnPadFilter g_pad_filter;
static void *g_pad_filter_user;
void xnativeGameInputSetPadFilter(XnPadFilter fn, void *user) { g_pad_filter_user = user; g_pad_filter = fn; }

static void gi_mac_read(GCController *ctrl, GameInputGamepadState *out) {
  GCExtendedGamepad *gp = ctrl.extendedGamepad;
  if (!gp) return;

  GameInputGamepadState st;
  memset(&st, 0, sizeof(st));
  if (gp.buttonA.pressed)               st.buttons |= GameInputGamepadA;
  if (gp.buttonB.pressed)               st.buttons |= GameInputGamepadB;
  if (gp.buttonX.pressed)               st.buttons |= GameInputGamepadX;
  if (gp.buttonY.pressed)               st.buttons |= GameInputGamepadY;
  if (gp.dpad.up.pressed)               st.buttons |= GameInputGamepadDPadUp;
  if (gp.dpad.down.pressed)             st.buttons |= GameInputGamepadDPadDown;
  if (gp.dpad.left.pressed)             st.buttons |= GameInputGamepadDPadLeft;
  if (gp.dpad.right.pressed)            st.buttons |= GameInputGamepadDPadRight;
  if (gp.leftShoulder.pressed)          st.buttons |= GameInputGamepadLeftShoulder;
  if (gp.rightShoulder.pressed)         st.buttons |= GameInputGamepadRightShoulder;
  if (gp.buttonMenu.pressed)            st.buttons |= GameInputGamepadMenu;
  if (gp.buttonOptions.pressed)         st.buttons |= GameInputGamepadView;
  if (gp.leftThumbstickButton.pressed)  st.buttons |= GameInputGamepadLeftThumbstick;
  if (gp.rightThumbstickButton.pressed) st.buttons |= GameInputGamepadRightThumbstick;

  st.leftTrigger      = gp.leftTrigger.value;
  st.rightTrigger     = gp.rightTrigger.value;
  st.leftThumbstickX  = gp.leftThumbstick.xAxis.value;
  st.leftThumbstickY  = gp.leftThumbstick.yAxis.value;
  st.rightThumbstickX = gp.rightThumbstick.xAxis.value;
  st.rightThumbstickY = gp.rightThumbstick.yAxis.value;

  *out = st;
}

// Notes what goes down, for a press that is over before the game looks. On a queue of its own: the main thread may be busy for a while.
static XnPad *gi_mac_watch(GCController *ctrl) {
  static dispatch_queue_t queue;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    queue = dispatch_queue_create("xnative.pad", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
  });
  XnPad *pad = [XnPad new];
  pad.ctrl = ctrl;
  ctrl.handlerQueue = queue;
  GCExtendedGamepad *gp = ctrl.extendedGamepad;
  __weak XnPad *weak = pad;
  void (^watch)(GCControllerButtonInput *, uint32_t) = ^(GCControllerButtonInput *button, uint32_t bit) {   // a pad without that button: nil
    button.pressedChangedHandler = ^(GCControllerButtonInput *b, float value, BOOL pressed) {
      (void)b; (void)value;
      XnPad *p = weak;
      if (p && pressed) xnTapDown(&p->taps, bit, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
    };
  };
  watch(gp.buttonA, GameInputGamepadA);
  watch(gp.buttonB, GameInputGamepadB);
  watch(gp.buttonX, GameInputGamepadX);
  watch(gp.buttonY, GameInputGamepadY);
  watch(gp.dpad.up, GameInputGamepadDPadUp);
  watch(gp.dpad.down, GameInputGamepadDPadDown);
  watch(gp.dpad.left, GameInputGamepadDPadLeft);
  watch(gp.dpad.right, GameInputGamepadDPadRight);
  watch(gp.leftShoulder, GameInputGamepadLeftShoulder);
  watch(gp.rightShoulder, GameInputGamepadRightShoulder);
  watch(gp.buttonMenu, GameInputGamepadMenu);
  watch(gp.buttonOptions, GameInputGamepadView);
  watch(gp.leftThumbstickButton, GameInputGamepadLeftThumbstick);
  watch(gp.rightThumbstickButton, GameInputGamepadRightThumbstick);
  return pad;
}

static void gi_mac_connect(XnMacGameControllerBridge *b, uint32_t count) {
  while (b->connected < count)
    xnativeGameInputSetDeviceConnected(b->gi, b->connected++, GameInputKindGamepad, 1, NULL);
  while (b->connected > count)
    xnativeGameInputSetDeviceConnected(b->gi, --b->connected, GameInputKindGamepad, 0, NULL);
}

XnMacGameControllerBridge *xnativeGameInputMacBridgeStart(IGameInput *gi) {
  if (!gi) return NULL;
  @autoreleasepool {
    XnMacGameControllerBridge *b = (XnMacGameControllerBridge *)calloc(1, sizeof(*b));
    if (!b) return NULL;
    b->gi = gi;
    gi->v->AddRef(gi);

    GCController.shouldMonitorBackgroundEvents = YES;

    NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
    XnPadList *list = [XnPadList new];
    b->list = (__bridge_retained void *)list;
    void (^refresh)(NSNotification *) = ^(NSNotification *note) {
      (void)note;
      @synchronized (list) {
        NSMutableArray *pads = [NSMutableArray array];
        for (GCController *ctrl in [GCController controllers]) {
          if (!ctrl.extendedGamepad) continue;
          XnPad *pad = nil;
          for (XnPad *known in list.pads) if (known.ctrl == ctrl) pad = known;
          [pads addObject:pad ? pad : gi_mac_watch(ctrl)];
          if (pads.count == 4) break;
        }
        list.pads = pads;
      }
    };
    id conn = [nc addObserverForName:GCControllerDidConnectNotification object:nil queue:nil usingBlock:refresh];
    id disc = [nc addObserverForName:GCControllerDidDisconnectNotification object:nil queue:nil usingBlock:refresh];
    refresh(nil);

    b->hid = xnHidGamepadStart();
    gi_mac_connect(b, (uint32_t)list.pads.count);
    b->connect_obs = (__bridge_retained void *)conn;
    b->disconnect_obs = (__bridge_retained void *)disc;
    return b;
  }
}

int xnativeGameInputMacBridgePollMerged(XnMacGameControllerBridge *b,
                                        const GameInputGamepadState *keyboard, int taps) {
  if (!b) return 0;
  int took = 0;
  @autoreleasepool {
    NSArray<XnPad *> *gcPads = ((__bridge XnPadList *)b->list).pads;

    GameInputGamepadState states[4];
    memset(states, 0, sizeof(states));
    const char *gcNames[4] = { NULL, NULL, NULL, NULL };
    uint8_t gcClaimed[4] = { 0, 0, 0, 0 };
    uint32_t total = 0;

    for (XnPad *pad in gcPads) {
      if (total >= 4u) break;
      gi_mac_read(pad.ctrl, &states[total]);
      if (taps) states[total].buttons = xnTapRead(&pad->taps, states[total].buttons, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
      NSString *vn = pad.ctrl.vendorName;
      gcNames[total] = (vn && vn.length > 0) ? vn.UTF8String : NULL;
      total++;
    }
    uint32_t gcCount = total;

    if (b->hid && total < 4u) {
      XnHidPadSnapshot snaps[XN_HID_MAX_PADS];
      uint32_t hidCount = xnHidGamepadSnapshot(b->hid, snaps, XN_HID_MAX_PADS, taps);
      for (uint32_t i = 0; i < hidCount && total < 4u; i++) {
        int dup = 0;
        if (snaps[i].product[0]) {
          for (uint32_t j = 0; j < gcCount; j++) {
            if (!gcClaimed[j] && gcNames[j] && strcmp(gcNames[j], snaps[i].product) == 0) {
              gcClaimed[j] = 1u;
              dup = 1;
              break;
            }
          }
        }
        if (dup) continue;
        GameInputGamepadState st;
        st.buttons = snaps[i].buttons;
        st.leftTrigger = snaps[i].leftTrigger;
        st.rightTrigger = snaps[i].rightTrigger;
        st.leftThumbstickX = snaps[i].leftThumbstickX;
        st.leftThumbstickY = snaps[i].leftThumbstickY;
        st.rightThumbstickX = snaps[i].rightThumbstickX;
        st.rightThumbstickY = snaps[i].rightThumbstickY;
        states[total++] = st;
      }
    }

    uint32_t count = total;
    if (keyboard && !count) count = 1u; // keep the guest's virtual device on unplug
    gi_mac_connect(b, count);
    if (count && keyboard) {
      GameInputGamepadState *st = &states[0];
      st->buttons |= keyboard->buttons;
      if (keyboard->leftThumbstickX) st->leftThumbstickX = keyboard->leftThumbstickX;
      if (keyboard->leftThumbstickY) st->leftThumbstickY = keyboard->leftThumbstickY;
      if (keyboard->rightThumbstickX) st->rightThumbstickX = keyboard->rightThumbstickX;
      if (keyboard->rightThumbstickY) st->rightThumbstickY = keyboard->rightThumbstickY;
      st->leftTrigger = MAX(st->leftTrigger, keyboard->leftTrigger);
      st->rightTrigger = MAX(st->rightTrigger, keyboard->rightTrigger);
    }
    if (count && g_pad_filter) {
      uint32_t down = 0;
      for (uint32_t i = 0; i < count; i++) down |= states[i].buttons;
      took = g_pad_filter(g_pad_filter_user, states, count);
      if (took && down) {
        for (XnPad *pad in gcPads) xnTapUsed(&pad->taps, down);
        xnHidGamepadUsed(b->hid, down);
      }
    }
    // Slot zero last, so an unfiltered GetCurrentReading sees the primary pad.
    while (count) {
      const uint32_t slot = --count;
      xnativeGameInputPushGamepad(b->gi, slot, &states[slot], 0);
    }
  }
  return took;
}

void xnativeGameInputMacBridgeStop(XnMacGameControllerBridge *b) {
  if (!b) return;
  @autoreleasepool {
    NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
    if (b->connect_obs) {
      id obs = (__bridge_transfer id)b->connect_obs;
      [nc removeObserver:obs];
      b->connect_obs = NULL;
    }
    if (b->disconnect_obs) {
      id obs = (__bridge_transfer id)b->disconnect_obs;
      [nc removeObserver:obs];
      b->disconnect_obs = NULL;
    }
    if (b->hid) {
      xnHidGamepadStop(b->hid);
      b->hid = NULL;
    }
    if (b->list) {
      CFRelease(b->list);
      b->list = NULL;
    }
    if (b->gi) {
      b->gi->v->Release(b->gi);
      b->gi = NULL;
    }
    free(b);
  }
}
