// DirectInput 8: system keyboard and mouse fed from g_input. No game controllers are enumerated yet.
#include "win32.h"

#include "com.h"
#include "input.h"

#include <cstring>

namespace w32 {

using namespace rt;

InputState g_input;

namespace {

constexpr uint32_t DIERR_NOTFOUND = 0x80070002;

uint32_t g_di_vt, g_dev_vt;

// Device object extra field at kComHdr: 0 keyboard, 1 mouse.
enum Kind : uint32_t { KEYBOARD = 0, MOUSE = 1 };
uint32_t kind(uint32_t dev) { return rd32(dev + kComHdr); }

W32(DevGetDeviceState) {
    uint32_t n = a[1], out = a[2];
    if (kind(a[0]) == KEYBOARD) {
        for (uint32_t i = 0; i < n && i < 256; i++)
            ptr(out)[i] = g_input.keys[i].load();
        return 0;
    }
    std::memset(ptr(out), 0, n);
    if (n >= 12) {
        wr32(out, uint32_t(g_input.mouse_dx.exchange(0)));
        wr32(out + 4, uint32_t(g_input.mouse_dy.exchange(0)));
        wr32(out + 8, uint32_t(g_input.mouse_dz.exchange(0)));
    }
    for (uint32_t i = 0; i < 8 && 12 + i < n; i++)
        ptr(out)[12 + i] = g_input.mouse_buttons[i].load();
    return 0;
}

W32(DevGetDeviceData) {
    if (a[3])
        wr32(a[3], 0); // no buffered events
    return 0;
}

W32(DevGetCapabilities) {
    uint32_t p = a[1];
    std::memset(ptr(p + 4), 0, rd32(p) - 4);
    wr32(p + 4, 0x5); // DIDC_ATTACHED | DIDC_EMULATED
    wr32(p + 8, kind(a[0]) == KEYBOARD ? 0x13 : 0x12); // DI8DEVTYPE_KEYBOARD / MOUSE
    wr32(p + 12, kind(a[0]) == KEYBOARD ? 0 : 3);       // axes
    wr32(p + 16, kind(a[0]) == KEYBOARD ? 128 : 5);     // buttons
    return 0;
}

W32(DevOk) { return 0; }

W32(DiCreateDevice) {
    uint32_t g = rd32(a[1]);
    uint32_t k;
    if (g == 0x6F1D2B61)
        k = KEYBOARD;
    else if (g == 0x6F1D2B60)
        k = MOUSE;
    else {
        log("dinput: CreateDevice %08x not found", g);
        return DIERR_NOTFOUND;
    }
    uint32_t dev = com_new(g_dev_vt, 4);
    wr32(dev + kComHdr, k);
    wr32(a[2], dev);
    log("dinput: CreateDevice %s", k == KEYBOARD ? "keyboard" : "mouse");
    return 0;
}

W32(DiEnumDevices) { return 0; }
W32(DiGetDeviceStatus) { return 0; }

void build_vtables() {
    if (g_di_vt)
        return;
    g_di_vt = com_vtable("IDirectInput8A",
                         {{"QueryInterface", com_qi_self, 3},
                          {"AddRef", com_addref, 1},
                          {"Release", com_release, 1},
                          {"CreateDevice", DiCreateDevice, 4},
                          {"EnumDevices", DiEnumDevices, 5},
                          {"GetDeviceStatus", DiGetDeviceStatus, 2}},
                         11);
    std::vector<ComMethod> m = {
        {"QueryInterface", com_qi_self, 3},
        {"AddRef", com_addref, 1},
        {"Release", com_release, 1},
        {"GetCapabilities", DevGetCapabilities, 2},
        {"EnumObjects", DevOk, 4},
        {"GetProperty", nullptr, 3},
        {"SetProperty", DevOk, 3},
        {"Acquire", DevOk, 1},
        {"Unacquire", DevOk, 1},
        {"GetDeviceState", DevGetDeviceState, 3},
        {"GetDeviceData", DevGetDeviceData, 5},
        {"SetDataFormat", DevOk, 2},
        {"SetEventNotification", DevOk, 2},
        {"SetCooperativeLevel", DevOk, 3},
        {"GetObjectInfo", nullptr, 4},
        {"GetDeviceInfo", nullptr, 2},
        {"RunControlPanel", DevOk, 3},
        {"Initialize", DevOk, 4},
        {"CreateEffect", nullptr, 5},
        {"EnumEffects", DevOk, 4},
        {"GetEffectInfo", nullptr, 3},
        {"GetForceFeedbackState", nullptr, 2},
        {"SendForceFeedbackCommand", DevOk, 2},
        {"EnumCreatedEffectObjects", DevOk, 4},
        {"Escape", nullptr, 2},
        {"Poll", DevOk, 1},
    };
    g_dev_vt = com_vtable("IDirectInputDevice8A", m, 32);
}

W32(DirectInput8Create) {
    build_vtables();
    wr32(a[3], com_new(g_di_vt, 0));
    log("DirectInput8Create");
    return 0;
}

const HleDef kDefs[] = {
    {"dinput8.dll", "DirectInput8Create", DirectInput8Create, 5},
};

} // namespace

void register_dinput8() { hle_register(kDefs, sizeof(kDefs) / sizeof(kDefs[0])); }

} // namespace w32
