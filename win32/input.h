// Host input state shared between the window layer (writer) and DirectInput/user32 (readers).
#pragma once

#include <atomic>
#include <cstdint>

namespace w32 {

struct InputState {
    std::atomic<uint8_t> keys[256]; // DirectInput scan codes (DIK_*), 0x80 when down
    std::atomic<int32_t> mouse_dx{0}, mouse_dy{0}, mouse_dz{0};
    std::atomic<uint8_t> mouse_buttons[8];
};

extern InputState g_input;

} // namespace w32
