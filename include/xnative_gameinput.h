// GameInput (gameinput.dll): COM ABI and lock-free reading ring, from the public GameInput specification (Win64 COM vtable order).
#ifndef XNATIVE_GAMEINPUT_H
#define XNATIVE_GAMEINPUT_H

#include "xnative_com.h"

#ifdef __cplusplus
extern "C" {
#endif

// Public GameInput IIDs
extern const GUID IID_IGameInput;
extern const GUID IID_IGameInputReading;
extern const GUID IID_IGameInputDevice;

// Public GameInput HRESULTs
#define GAMEINPUT_E_DEVICE_NOT_FOUND          ((HRESULT)0x838A0002u)
#define GAMEINPUT_E_READING_NOT_FOUND         ((HRESULT)0x838A0003u)
#define GAMEINPUT_E_REFERENCE_READING_TOO_OLD ((HRESULT)0x838A0004u)
#define GAMEINPUT_E_FEEDBACK_NOT_SUPPORTED    ((HRESULT)0x838A0007u)

// Public GameInput Enums
typedef enum GameInputKind {
  GameInputKindUnknown          = 0x00000000,
  GameInputKindRawDeviceReport  = 0x00000001,
  GameInputKindControllerAxis   = 0x00000002,
  GameInputKindControllerButton = 0x00000004,
  GameInputKindControllerSwitch = 0x00000008,
  GameInputKindController       = 0x0000000E,
  GameInputKindKeyboard         = 0x00000010,
  GameInputKindMouse            = 0x00000020,
  GameInputKindTouch            = 0x00000100,
  GameInputKindMotion           = 0x00001000,
  GameInputKindArcadeStick      = 0x00010000,
  GameInputKindFlightStick      = 0x00020000,
  GameInputKindGamepad          = 0x00040000,
  GameInputKindRacingWheel      = 0x00080000,
  GameInputKindUiNavigation     = 0x01000000
} GameInputKind;

typedef enum GameInputGamepadButtons {
  GameInputGamepadNone            = 0x00000000,
  GameInputGamepadMenu            = 0x00000001,
  GameInputGamepadView            = 0x00000002,
  GameInputGamepadA               = 0x00000004,
  GameInputGamepadB               = 0x00000008,
  GameInputGamepadX               = 0x00000010,
  GameInputGamepadY               = 0x00000020,
  GameInputGamepadDPadUp          = 0x00000040,
  GameInputGamepadDPadDown        = 0x00000080,
  GameInputGamepadDPadLeft        = 0x00000100,
  GameInputGamepadDPadRight       = 0x00000200,
  GameInputGamepadLeftShoulder    = 0x00000400,
  GameInputGamepadRightShoulder   = 0x00000800,
  GameInputGamepadLeftThumbstick  = 0x00001000,
  GameInputGamepadRightThumbstick = 0x00002000
} GameInputGamepadButtons;

typedef enum GameInputDeviceStatus {
  GameInputDeviceNoStatus      = 0x00000000,
  GameInputDeviceConnected     = 0x00000001,
  GameInputDeviceInputEnabled  = 0x00000002,
  GameInputDeviceOutputEnabled = 0x00000004,
  GameInputDeviceAnyStatus     = 0x00FFFFFF
} GameInputDeviceStatus;

typedef enum GameInputEnumerationKind {
  GameInputNoEnumeration       = 0,
  GameInputAsyncEnumeration    = 1,
  GameInputBlockingEnumeration = 2
} GameInputEnumerationKind;

typedef uint64_t GameInputCallbackToken;

// Public Structs
typedef struct GameInputGamepadState {
  uint32_t buttons;
  float leftTrigger;
  float rightTrigger;
  float leftThumbstickX;
  float leftThumbstickY;
  float rightThumbstickX;
  float rightThumbstickY;
} GameInputGamepadState;

_Static_assert(sizeof(GameInputGamepadState) == 28, "GameInputGamepadState");

typedef struct GameInputKeyState {
  uint32_t scanCode;
  uint32_t codePoint;
  uint8_t virtualKey;
  uint8_t isDeadKey;
  uint8_t _pad[2];
} GameInputKeyState;

_Static_assert(sizeof(GameInputKeyState) == 12, "GameInputKeyState");

typedef struct GameInputMouseState {
  uint32_t buttons;
  int64_t positionX;
  int64_t positionY;
  int64_t wheelX;
  int64_t wheelY;
} GameInputMouseState;

_Static_assert(sizeof(GameInputMouseState) == 40, "GameInputMouseState");

typedef struct GameInputRumbleParams {
  float lowFrequency;
  float highFrequency;
  float leftTrigger;
  float rightTrigger;
} GameInputRumbleParams;

typedef struct GameInputDeviceInfo {
  uint32_t infoSize;
  uint16_t vendorId;
  uint16_t productId;
  uint16_t revisionNumber;
  uint8_t interfaceNumber;
  uint8_t collectionNumber;
  uint32_t deviceFamily;
  uint32_t capabilities;
  uint32_t supportedInput;
  uint32_t supportedRumbleMotors;
  uint8_t deviceId[32];
  uint8_t deviceRootId[32];
} GameInputDeviceInfo;

// Forward Declarations & Callbacks
typedef struct IGameInput IGameInput;
typedef struct IGameInputReading IGameInputReading;
typedef struct IGameInputDevice IGameInputDevice;

typedef void (*GameInputReadingCallback)(
    GameInputCallbackToken callbackToken,
    void *context,
    IGameInputReading *reading,
    uint8_t hasOverrunOccurred);

typedef void (*GameInputDeviceCallback)(
    GameInputCallbackToken callbackToken,
    void *context,
    IGameInputDevice *device,
    uint64_t timestamp,
    uint32_t currentStatus,
    uint32_t previousStatus);

// COM Vtables (Public Win64 GameInput Slot Order)
typedef struct IGameInputReadingVtbl {
  XN_VT_UNKNOWN
  XN_M0(uint32_t, GetInputKind)
  XN_M(uint64_t, GetSequenceNumber, uint32_t)
  XN_M0(uint64_t, GetTimestamp)
  XN_M(void, GetDevice, IGameInputDevice **)
  XN_M(uint8_t, GetRawReport, void **)
  XN_M0(uint32_t, GetControllerAxisCount)
  XN_M(uint32_t, GetControllerAxisState, uint32_t, float *)
  XN_M0(uint32_t, GetControllerButtonCount)
  XN_M(uint32_t, GetControllerButtonState, uint32_t, uint8_t *)
  XN_M0(uint32_t, GetControllerSwitchCount)
  XN_M(uint32_t, GetControllerSwitchState, uint32_t, uint32_t *)
  XN_M0(uint32_t, GetKeyCount)
  XN_M(uint32_t, GetKeyState, uint32_t, GameInputKeyState *)
  XN_M(uint8_t, GetMouseState, GameInputMouseState *)
  XN_M0(uint32_t, GetTouchCount)
  XN_M(uint32_t, GetTouchState, uint32_t, void *)
  XN_M(uint8_t, GetMotionState, void *)
  XN_M(uint8_t, GetArcadeStickState, void *)
  XN_M(uint8_t, GetFlightStickState, void *)
  XN_M(uint8_t, GetGamepadState, GameInputGamepadState *)
  XN_M(uint8_t, GetRacingWheelState, void *)
  XN_M(uint8_t, GetUiNavigationState, void *)
} IGameInputReadingVtbl;

struct IGameInputReading {
  const IGameInputReadingVtbl *v;
};

XN_VT_SLOT(IGameInputReadingVtbl, GetInputKind, 3);
XN_VT_SLOT(IGameInputReadingVtbl, GetTimestamp, 5);
XN_VT_SLOT(IGameInputReadingVtbl, GetKeyState, 15);
XN_VT_SLOT(IGameInputReadingVtbl, GetMouseState, 16);
XN_VT_SLOT(IGameInputReadingVtbl, GetGamepadState, 22);

typedef struct IGameInputDeviceVtbl {
  XN_VT_UNKNOWN
  XN_M0(const GameInputDeviceInfo *, GetDeviceInfo)
  XN_M0(uint32_t, GetDeviceStatus)
  XN_M(void, GetBatteryState, void *)
  XN_M(HRESULT, CreateForceFeedbackEffect, uint32_t, const void *, void **)
  XN_M(uint8_t, IsForceFeedbackMotorPoweredOn, uint32_t)
  XN_M(void, SetForceFeedbackMotorGain, uint32_t, float)
  XN_M(HRESULT, SetHapticMotorState, uint32_t, const void *)
  XN_M(void, SetRumbleState, const GameInputRumbleParams *)
  XN_M(void, SetInputSynchronizationState, uint8_t)
  XN_M0(void, SendInputSynchronizationHint)
  XN_M0(void, PowerOff)
  XN_M(HRESULT, CreateRawDeviceReport, uint32_t, uint32_t, void **)
  XN_M(HRESULT, GetRawDeviceFeature, uint32_t, void **)
  XN_M(HRESULT, SetRawDeviceFeature, void *)
  XN_M(HRESULT, SendRawDeviceOutput, void *)
  XN_M(HRESULT, SendRawDeviceOutputWithResponse, void *, void **)
  XN_M(HRESULT, ExecuteRawDeviceIoControl, uint32_t, size_t, const void *, size_t, void *, size_t *)
  XN_M(uint8_t, AcquireExclusiveRawDeviceAccess, uint64_t)
  XN_M0(void, ReleaseExclusiveRawDeviceAccess)
} IGameInputDeviceVtbl;

struct IGameInputDevice {
  const IGameInputDeviceVtbl *v;
};

XN_VT_SLOT(IGameInputDeviceVtbl, GetDeviceInfo, 3);
XN_VT_SLOT(IGameInputDeviceVtbl, GetDeviceStatus, 4);
XN_VT_SLOT(IGameInputDeviceVtbl, SetRumbleState, 10);

typedef struct IGameInputVtbl {
  XN_VT_UNKNOWN
  XN_M0(uint64_t, GetCurrentTimestamp)
  XN_M(HRESULT, GetCurrentReading, uint32_t, IGameInputDevice *, IGameInputReading **)
  XN_M(HRESULT, GetNextReading, IGameInputReading *, uint32_t, IGameInputDevice *, IGameInputReading **)
  XN_M(HRESULT, GetPreviousReading, IGameInputReading *, uint32_t, IGameInputDevice *, IGameInputReading **)
  XN_M(HRESULT, GetTemporalReading, uint64_t, IGameInputDevice *, IGameInputReading **)
  XN_M(HRESULT, RegisterReadingCallback, IGameInputDevice *, uint32_t, float, void *, GameInputReadingCallback, GameInputCallbackToken *)
  XN_M(HRESULT, RegisterDeviceCallback, IGameInputDevice *, uint32_t, uint32_t, uint32_t, void *, GameInputDeviceCallback, GameInputCallbackToken *)
  XN_M(HRESULT, RegisterSystemButtonCallback, IGameInputDevice *, uint32_t, void *, void *, GameInputCallbackToken *)
  XN_M(HRESULT, RegisterKeyboardLayoutCallback, IGameInputDevice *, void *, void *, GameInputCallbackToken *)
  XN_M(void, StopCallback, GameInputCallbackToken)
  XN_M(uint8_t, UnregisterCallback, GameInputCallbackToken, uint64_t)
  XN_M(HRESULT, CreateDispatcher, void **)
  XN_M(HRESULT, CreateAggregateDevice, uint32_t, IGameInputDevice **)
  XN_M(HRESULT, FindDeviceFromId, const void *, IGameInputDevice **)
  XN_M(HRESULT, FindDeviceFromObject, XnIUnknown *, IGameInputDevice **)
  XN_M(HRESULT, FindDeviceFromPlatformHandle, HANDLE, IGameInputDevice **)
  XN_M(HRESULT, FindDeviceFromPlatformString, const WCHAR *, IGameInputDevice **)
  XN_M(HRESULT, EnableOemDeviceSupport, uint16_t, uint16_t, uint8_t, uint8_t)
  XN_M(void, SetFocusPolicy, uint32_t)
} IGameInputVtbl;

struct IGameInput {
  const IGameInputVtbl *v;
};

XN_VT_SLOT(IGameInputVtbl, GetCurrentTimestamp, 3);
XN_VT_SLOT(IGameInputVtbl, GetCurrentReading, 4);
XN_VT_SLOT(IGameInputVtbl, GetNextReading, 5);
XN_VT_SLOT(IGameInputVtbl, GetPreviousReading, 6);
XN_VT_SLOT(IGameInputVtbl, RegisterReadingCallback, 8);
XN_VT_SLOT(IGameInputVtbl, StopCallback, 12);
XN_VT_SLOT(IGameInputVtbl, UnregisterCallback, 13);

// Public Entry Point (matches GameInput.dll ordinal #1 in imports.tsv)
HRESULT GameInputCreate(IGameInput **gameInput);

// Host events in, and a look at the ring
enum {
  XN_GAMEINPUT_MAX_DEVICES          = 8,
  XN_GAMEINPUT_RING_CAPACITY        = 512 // power of 2
};

// Inject a gamepad state snapshot (device_slot 0..3). If timestamp_us == 0, uses monotonic host clock.
HRESULT xnativeGameInputPushGamepad(IGameInput *gi, uint32_t device_slot,
                                    const GameInputGamepadState *state,
                                    uint64_t timestamp_us);

// Connect/disconnect a virtual host device slot (fires registered device callbacks).
HRESULT xnativeGameInputSetDeviceConnected(IGameInput *gi, uint32_t device_slot,
                                           uint32_t supported_input, uint8_t connected,
                                           IGameInputDevice **out_device);

// Optional macOS GameController.framework bridge (src/app/gameinput_macos.m). Headless tests do not need it.
typedef struct XnMacGameControllerBridge XnMacGameControllerBridge;
XnMacGameControllerBridge *xnativeGameInputMacBridgeStart(IGameInput *gi);
// Sees all pads of a poll, the keyboard already in slot zero, before the game does, and may change them (the in-game menu). Returns 1 when it kept the sample for itself. Set once, before the bridge starts.
typedef int (*XnPadFilter)(void *user, GameInputGamepadState *states, uint32_t n);
void xnativeGameInputSetPadFilter(XnPadFilter fn, void *user);
// Poll with keyboard input on the persistent virtual pad in slot zero. taps: this sample is the game's read, short presses since the last one go in (xn_input_tap.h).
// Returns 1 when the filter kept the sample: the notes of the pads are used up then, those of the keyboard are the caller's.
int xnativeGameInputMacBridgePollMerged(XnMacGameControllerBridge *bridge,
                                        const GameInputGamepadState *keyboard, int taps);
void xnativeGameInputMacBridgeStop(XnMacGameControllerBridge *bridge);

#ifdef __cplusplus
}
#endif

#endif
