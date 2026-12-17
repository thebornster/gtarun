// XInput 1.3 on SDL gamepads, for mods such as GInput. Pads open on SDL_EVENT_GAMEPAD_ADDED in the window
// layer's event pump and fill user slots 0-3 in connection order.
#include "win32.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cstring>
#include <mutex>

namespace w32 {

using namespace rt;

namespace {

constexpr uint32_t ERROR_DEVICE_NOT_CONNECTED = 1167;

std::mutex g_m;
SDL_Gamepad *g_pads[4];
uint32_t g_packet[4];
uint8_t g_last[4][12];

SDL_Gamepad *pad(uint32_t user) {
    std::lock_guard<std::mutex> l(g_m);
    return user < 4 ? g_pads[user] : nullptr;
}

int16_t axis(SDL_Gamepad *g, SDL_GamepadAxis a, bool flip) {
    int v = SDL_GetGamepadAxis(g, a);
    return int16_t(flip ? std::clamp(-v, -32768, 32767) : v);
}

// XINPUT_STATE: packet number, then XINPUT_GAMEPAD (buttons, two trigger bytes, four thumb axes).
uint32_t get_state(uint32_t user, uint32_t out, bool guide) {
    SDL_Gamepad *g = pad(user);
    if (!g)
        return ERROR_DEVICE_NOT_CONNECTED;
    static const std::pair<SDL_GamepadButton, uint16_t> map[] = {
        {SDL_GAMEPAD_BUTTON_DPAD_UP, 0x0001},     {SDL_GAMEPAD_BUTTON_DPAD_DOWN, 0x0002},
        {SDL_GAMEPAD_BUTTON_DPAD_LEFT, 0x0004},   {SDL_GAMEPAD_BUTTON_DPAD_RIGHT, 0x0008},
        {SDL_GAMEPAD_BUTTON_START, 0x0010},       {SDL_GAMEPAD_BUTTON_BACK, 0x0020},
        {SDL_GAMEPAD_BUTTON_LEFT_STICK, 0x0040},  {SDL_GAMEPAD_BUTTON_RIGHT_STICK, 0x0080},
        {SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, 0x0100}, {SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, 0x0200},
        {SDL_GAMEPAD_BUTTON_GUIDE, 0x0400},       {SDL_GAMEPAD_BUTTON_SOUTH, 0x1000},
        {SDL_GAMEPAD_BUTTON_EAST, 0x2000},        {SDL_GAMEPAD_BUTTON_WEST, 0x4000},
        {SDL_GAMEPAD_BUTTON_NORTH, 0x8000},
    };
    uint16_t buttons = 0;
    for (auto [b, bit] : map)
        if (SDL_GetGamepadButton(g, b) && (guide || bit != 0x0400))
            buttons |= bit;
    uint8_t s[12];
    std::memcpy(s, &buttons, 2);
    s[2] = uint8_t(SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) >> 7);
    s[3] = uint8_t(SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) >> 7);
    // SDL's stick Y grows downwards, XInput's upwards.
    int16_t thumbs[4] = {axis(g, SDL_GAMEPAD_AXIS_LEFTX, false), axis(g, SDL_GAMEPAD_AXIS_LEFTY, true),
                         axis(g, SDL_GAMEPAD_AXIS_RIGHTX, false), axis(g, SDL_GAMEPAD_AXIS_RIGHTY, true)};
    std::memcpy(s + 4, thumbs, 8);
    {
        std::lock_guard<std::mutex> l(g_m);
        if (std::memcmp(s, g_last[user], 12)) {
            std::memcpy(g_last[user], s, 12);
            g_packet[user]++;
        }
        wr32(out, g_packet[user]);
    }
    std::memcpy(ptr(out + 4), s, 12);
    return 0;
}

W32(XInputGetState) { return get_state(a[0], a[1], false); }
W32(XInputGetStateEx) { return get_state(a[0], a[1], true); }

// XINPUT_VIBRATION: left (low frequency) and right (high frequency) motor speeds. XInput holds them until
// the next call, so the rumble runs for SDL's longest duration.
W32(XInputSetState) {
    SDL_Gamepad *g = pad(a[0]);
    if (!g)
        return ERROR_DEVICE_NOT_CONNECTED;
    uint16_t lo = uint16_t(rd32(a[1])), hi = uint16_t(rd32(a[1]) >> 16);
    bool ok = SDL_RumbleGamepad(g, lo, hi, lo || hi ? 0xFFFF : 0);
    static uint32_t last = ~0u;
    if (rd32(a[1]) != last) {
        last = rd32(a[1]);
        log("xinput: rumble %u %u -> %s", lo, hi, ok ? "ok" : SDL_GetError());
    }
    return 0;
}

// XINPUT_CAPABILITIES: a gamepad with every control and both motors.
W32(XInputGetCapabilities) {
    if (!pad(a[0]))
        return ERROR_DEVICE_NOT_CONNECTED;
    uint32_t p = a[2];
    std::memset(ptr(p), 0, 20);
    ptr(p)[0] = 1; // XINPUT_DEVTYPE_GAMEPAD
    ptr(p)[1] = 1; // XINPUT_DEVSUBTYPE_GAMEPAD
    wr32(p + 4, 0xFFFFF3FF);
    for (uint32_t o = 8; o < 20; o++)
        ptr(p)[o] = 0xFF;
    return 0;
}

W32(XInputEnable) { return 0; }

#define X(dll)                                                                                                 \
    {dll, "XInputGetState", XInputGetState, 2}, {dll, "#2", XInputGetState, 2},                               \
        {dll, "XInputSetState", XInputSetState, 2}, {dll, "#3", XInputSetState, 2},                           \
        {dll, "XInputGetCapabilities", XInputGetCapabilities, 3}, {dll, "#4", XInputGetCapabilities, 3},      \
        {dll, "XInputEnable", XInputEnable, 1}, {dll, "#5", XInputEnable, 1},                                 \
        {dll, "#100", XInputGetStateEx, 2}

const HleDef kDefs[] = {X("xinput1_3.dll"), X("xinput1_4.dll"), X("xinput9_1_0.dll")};

} // namespace

void xinput_device_event(const SDL_Event &e) {
    std::lock_guard<std::mutex> l(g_m);
    if (e.type == SDL_EVENT_GAMEPAD_ADDED) {
        for (auto *&p : g_pads)
            if (p && SDL_GetGamepadID(p) == e.gdevice.which)
                return;
        for (int i = 0; i < 4; i++)
            if (!g_pads[i]) {
                g_pads[i] = SDL_OpenGamepad(e.gdevice.which);
                log("xinput: pad %d is %s", i, g_pads[i] ? SDL_GetGamepadName(g_pads[i]) : SDL_GetError());
                return;
            }
    } else if (e.type == SDL_EVENT_GAMEPAD_REMOVED) {
        for (int i = 0; i < 4; i++)
            if (g_pads[i] && SDL_GetGamepadID(g_pads[i]) == e.gdevice.which) {
                SDL_CloseGamepad(g_pads[i]);
                g_pads[i] = nullptr;
                log("xinput: pad %d removed", i);
            }
    }
}

void register_xinput() { hle_register(kDefs, sizeof(kDefs) / sizeof(kDefs[0])); }

} // namespace w32
