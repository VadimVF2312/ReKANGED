// The Switch's pads through libnx: one polled PadState, read under a lock because guest threads call input::Poll
// from several host threads. Buttons are mapped by position, not by their printed label: the Switch's bottom face
// button is the Xbox A, the right one is B, the left one X and the top one Y.
#include <switch.h>

#include <array>
#include <mutex>

#include "app/app.h"
#include "core/input.h"
#include "core/log.h"

namespace app {
bool RumbleOn();  // switch_app.cpp
}

namespace input {

namespace {

std::mutex g_lock;
PadState g_pad;
bool g_initialized = false;
std::array<Pad, 4> g_snapshot{};

// vibration: the handheld console, a pair of Joy-Con or a Pro Controller as player 1
enum Style { kHandheld, kJoyDual, kFullKey, kStyles };
HidVibrationDeviceHandle g_motors[kStyles][2] = {};
bool g_motors_ready[kStyles] = {};
uint32_t g_rumble_sent = 0;
int g_rumble_style = -1;

void Setup() {
    if (g_initialized) return;
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&g_pad);
    g_motors_ready[kHandheld] = R_SUCCEEDED(
        hidInitializeVibrationDevices(g_motors[kHandheld], 2, HidNpadIdType_Handheld, HidNpadStyleTag_NpadHandheld));
    g_motors_ready[kJoyDual] =
        R_SUCCEEDED(hidInitializeVibrationDevices(g_motors[kJoyDual], 2, HidNpadIdType_No1, HidNpadStyleTag_NpadJoyDual));
    g_motors_ready[kFullKey] =
        R_SUCCEEDED(hidInitializeVibrationDevices(g_motors[kFullKey], 2, HidNpadIdType_No1, HidNpadStyleTag_NpadFullKey));
    g_initialized = true;
}

Pad ReadPad() {
    Pad p;
    p.connected = padIsConnected(&g_pad);
    if (!p.connected) return p;
    const u64 b = padGetButtons(&g_pad);
    if (b & HidNpadButton_Up) p.buttons |= 1 << 0;
    if (b & HidNpadButton_Down) p.buttons |= 1 << 1;
    if (b & HidNpadButton_Left) p.buttons |= 1 << 2;
    if (b & HidNpadButton_Right) p.buttons |= 1 << 3;
    if (b & HidNpadButton_Plus) p.buttons |= 1 << 4;
    if (b & HidNpadButton_Minus) p.buttons |= 1 << 5;
    if (b & HidNpadButton_StickL) p.buttons |= 1 << 6;
    if (b & HidNpadButton_StickR) p.buttons |= 1 << 7;
    // Xbox face order: A bottom, B right, X left, Y top
    if (b & HidNpadButton_B) p.analog[0] = 0xFF;
    if (b & HidNpadButton_A) p.analog[1] = 0xFF;
    if (b & HidNpadButton_Y) p.analog[2] = 0xFF;
    if (b & HidNpadButton_X) p.analog[3] = 0xFF;
    if (b & HidNpadButton_R) p.analog[4] = 0xFF;   // black
    if (b & HidNpadButton_L) p.analog[5] = 0xFF;   // white
    if (b & HidNpadButton_ZL) p.analog[6] = 0xFF;
    if (b & HidNpadButton_ZR) p.analog[7] = 0xFF;
    HidAnalogStickState l = padGetStickPos(&g_pad, 0);
    HidAnalogStickState r = padGetStickPos(&g_pad, 1);
    p.lx = int16_t(l.x);
    p.ly = int16_t(l.y);
    p.rx = int16_t(r.x);
    p.ry = int16_t(r.y);
    return p;
}

}  // namespace

void Init() {
    std::lock_guard<std::mutex> lock(g_lock);
    Setup();
    LOGI("input: libnx pad ready");
}

Pad Poll(int port) {
    std::lock_guard<std::mutex> lock(g_lock);
    Setup();
    padUpdate(&g_pad);
    g_snapshot[0] = ReadPad();
    Pad p = (port >= 0 && port < 4) ? g_snapshot[size_t(port)] : Pad{};
    if (app::kGame.pad) app::kGame.pad(port, p);
    return p;
}

uint16_t HeldOnAnyController() {
    std::lock_guard<std::mutex> lock(g_lock);
    const Pad& p = g_snapshot[0];
    uint16_t held = 0;
    if (p.analog[0] > 128) held |= 0x1000;
    if (p.analog[1] > 128) held |= 0x2000;
    if (p.analog[2] > 128) held |= 0x4000;
    if (p.analog[3] > 128) held |= 0x8000;
    return held;
}

void Rumble(int port, uint16_t left, uint16_t right) {
    if (app::kGame.rumble) app::kGame.rumble(port, left, right);
    if (port != 0) return;
    if (!app::RumbleOn()) left = right = 0;
    std::lock_guard<std::mutex> lock(g_lock);
    if (!g_initialized) return;
    const u32 styles = padGetStyleSet(&g_pad);
    const int style = padIsHandheld(&g_pad)                     ? kHandheld
                      : (styles & HidNpadStyleTag_NpadFullKey) ? kFullKey
                                                               : kJoyDual;
    const uint32_t want = uint32_t(left) << 16 | right;
    if (want == g_rumble_sent && style == g_rumble_style) return;  // each send is a call to the hid service
    g_rumble_sent = want;
    g_rumble_style = style;
    if (!g_motors_ready[style]) return;
    // the Xbox pad's left motor is the slow heavy one, the right the quick light one: the low and high bands here
    HidVibrationValue v{};
    v.amp_low = float(left) / 65535.0f;
    v.freq_low = 160.0f;
    v.amp_high = float(right) / 65535.0f;
    v.freq_high = 320.0f;
    const HidVibrationValue both[2] = {v, v};
    hidSendVibrationValues(g_motors[style], both, 2);
}

}  // namespace input
