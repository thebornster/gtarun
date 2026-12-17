// Window and message functions. Guest windows are SDL3 windows; SDL events become window messages and
// feed the DirectInput state.
#include "win32.h"

#include "dispatch.h"
#include "input.h"

#include <SDL3/SDL.h>
#include <crt_externs.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <thread>

namespace w32 {

using namespace rt;

namespace {

enum : uint32_t {
    WM_DESTROY = 0x02, WM_SIZE = 0x05, WM_ACTIVATE = 0x06, WM_SETFOCUS = 0x07, WM_KILLFOCUS = 0x08,
    WM_CLOSE = 0x10, WM_QUIT = 0x12, WM_ACTIVATEAPP = 0x1C, WM_KEYDOWN = 0x100, WM_KEYUP = 0x101,
    WM_CHAR = 0x102, WM_SYSKEYDOWN = 0x104, WM_SYSKEYUP = 0x105, WM_MOUSEMOVE = 0x200,
    WM_LBUTTONDOWN = 0x201, WM_LBUTTONUP = 0x202, WM_RBUTTONDOWN = 0x204, WM_RBUTTONUP = 0x205,
    WM_MBUTTONDOWN = 0x207, WM_MBUTTONUP = 0x208, WM_MOUSEWHEEL = 0x20A,
};

struct Window {
    uint32_t wndproc = 0;
    uint32_t style = 0, exstyle = 0;
    int x = 0, y = 0, w = 640, h = 480;
    std::map<int32_t, uint32_t> longs;
    std::string title, status; // the window shows title + status
    SDL_Window *sdl = nullptr;
    // Borderless fullscreen over the desktop: w and h stay the game's resolution, which is scaled to fit.
    bool fullscreen = false;
};

struct Msg {
    uint32_t hwnd, message, wparam, lparam, time, x, y;
};

std::mutex g_m;
std::map<std::string, uint32_t> g_classes; // class name -> wndproc
std::map<uint32_t, Window> g_windows;
std::map<SDL_WindowID, uint32_t> g_by_sdl;
uint32_t g_next_hwnd = 0x00010010;
std::deque<Msg> g_queue;
bool g_sdl = false;
int g_cursor_count = 0;
std::atomic<uint8_t> g_vk[256]; // 0x80 when down

Window *window(uint32_t h) {
    auto it = g_windows.find(h);
    return it == g_windows.end() ? nullptr : &it->second;
}

uint32_t msg_time() { return uint32_t(SDL_GetTicks()); }

void post(uint32_t hwnd, uint32_t message, uint32_t wparam, uint32_t lparam) {
    float x = 0, y = 0;
    if (g_sdl)
        SDL_GetGlobalMouseState(&x, &y);
    std::lock_guard<std::mutex> l(g_m);
    g_queue.push_back({hwnd, message, wparam, lparam, msg_time(), uint32_t(int(x)), uint32_t(int(y))});
}

// SDL scancode -> {DirectInput/set 1 scan code (0x80 bit: E0 extended), virtual key}.
struct KeyMap {
    uint8_t dik, vk;
};

KeyMap key_map(SDL_Scancode sc) {
    static const uint8_t letters[26] = {0x1E, 0x30, 0x2E, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32,
                                        0x31, 0x18, 0x19, 0x10, 0x13, 0x1F, 0x14, 0x16, 0x2F, 0x11, 0x2D, 0x15, 0x2C};
    if (sc >= SDL_SCANCODE_A && sc <= SDL_SCANCODE_Z)
        return {letters[sc - SDL_SCANCODE_A], uint8_t('A' + (sc - SDL_SCANCODE_A))};
    if (sc >= SDL_SCANCODE_1 && sc <= SDL_SCANCODE_0) {
        int i = sc - SDL_SCANCODE_1; // 1..9, 0
        return {uint8_t(0x02 + i), uint8_t(i == 9 ? '0' : '1' + i)};
    }
    if (sc >= SDL_SCANCODE_F1 && sc <= SDL_SCANCODE_F10)
        return {uint8_t(0x3B + (sc - SDL_SCANCODE_F1)), uint8_t(0x70 + (sc - SDL_SCANCODE_F1))};
    switch (sc) {
    case SDL_SCANCODE_RETURN: return {0x1C, 0x0D};
    case SDL_SCANCODE_ESCAPE: return {0x01, 0x1B};
    case SDL_SCANCODE_BACKSPACE: return {0x0E, 0x08};
    case SDL_SCANCODE_TAB: return {0x0F, 0x09};
    case SDL_SCANCODE_SPACE: return {0x39, 0x20};
    case SDL_SCANCODE_MINUS: return {0x0C, 0xBD};
    case SDL_SCANCODE_EQUALS: return {0x0D, 0xBB};
    case SDL_SCANCODE_LEFTBRACKET: return {0x1A, 0xDB};
    case SDL_SCANCODE_RIGHTBRACKET: return {0x1B, 0xDD};
    case SDL_SCANCODE_BACKSLASH: return {0x2B, 0xDC};
    case SDL_SCANCODE_SEMICOLON: return {0x27, 0xBA};
    case SDL_SCANCODE_APOSTROPHE: return {0x28, 0xDE};
    case SDL_SCANCODE_GRAVE: return {0x29, 0xC0};
    case SDL_SCANCODE_COMMA: return {0x33, 0xBC};
    case SDL_SCANCODE_PERIOD: return {0x34, 0xBE};
    case SDL_SCANCODE_SLASH: return {0x35, 0xBF};
    case SDL_SCANCODE_CAPSLOCK: return {0x3A, 0x14};
    case SDL_SCANCODE_F11: return {0x57, 0x7A};
    case SDL_SCANCODE_F12: return {0x58, 0x7B};
    case SDL_SCANCODE_PRINTSCREEN: return {0xB7, 0x2C};
    case SDL_SCANCODE_SCROLLLOCK: return {0x46, 0x91};
    case SDL_SCANCODE_PAUSE: return {0xC5, 0x13};
    case SDL_SCANCODE_INSERT: return {0xD2, 0x2D};
    case SDL_SCANCODE_HOME: return {0xC7, 0x24};
    case SDL_SCANCODE_PAGEUP: return {0xC9, 0x21};
    case SDL_SCANCODE_DELETE: return {0xD3, 0x2E};
    case SDL_SCANCODE_END: return {0xCF, 0x23};
    case SDL_SCANCODE_PAGEDOWN: return {0xD1, 0x22};
    case SDL_SCANCODE_RIGHT: return {0xCD, 0x27};
    case SDL_SCANCODE_LEFT: return {0xCB, 0x25};
    case SDL_SCANCODE_DOWN: return {0xD0, 0x28};
    case SDL_SCANCODE_UP: return {0xC8, 0x26};
    case SDL_SCANCODE_NUMLOCKCLEAR: return {0x45, 0x90};
    case SDL_SCANCODE_KP_DIVIDE: return {0xB5, 0x6F};
    case SDL_SCANCODE_KP_MULTIPLY: return {0x37, 0x6A};
    case SDL_SCANCODE_KP_MINUS: return {0x4A, 0x6D};
    case SDL_SCANCODE_KP_PLUS: return {0x4E, 0x6B};
    case SDL_SCANCODE_KP_ENTER: return {0x9C, 0x0D};
    case SDL_SCANCODE_KP_1: return {0x4F, 0x61};
    case SDL_SCANCODE_KP_2: return {0x50, 0x62};
    case SDL_SCANCODE_KP_3: return {0x51, 0x63};
    case SDL_SCANCODE_KP_4: return {0x4B, 0x64};
    case SDL_SCANCODE_KP_5: return {0x4C, 0x65};
    case SDL_SCANCODE_KP_6: return {0x4D, 0x66};
    case SDL_SCANCODE_KP_7: return {0x47, 0x67};
    case SDL_SCANCODE_KP_8: return {0x48, 0x68};
    case SDL_SCANCODE_KP_9: return {0x49, 0x69};
    case SDL_SCANCODE_KP_0: return {0x52, 0x60};
    case SDL_SCANCODE_KP_PERIOD: return {0x53, 0x6E};
    case SDL_SCANCODE_LCTRL: return {0x1D, 0xA2};
    case SDL_SCANCODE_LSHIFT: return {0x2A, 0xA0};
    case SDL_SCANCODE_LALT: return {0x38, 0xA4};
    case SDL_SCANCODE_LGUI: return {0xDB, 0x5B};
    case SDL_SCANCODE_RCTRL: return {0x9D, 0xA3};
    case SDL_SCANCODE_RSHIFT: return {0x36, 0xA1};
    case SDL_SCANCODE_RALT: return {0xB8, 0xA5};
    case SDL_SCANCODE_RGUI: return {0xDC, 0x5C};
    default: return {0, 0};
    }
}

// Left/right modifier keys arrive in messages as the generic VK_SHIFT/VK_CONTROL/VK_MENU.
uint8_t generic_vk(uint8_t vk) {
    switch (vk) {
    case 0xA0: case 0xA1: return 0x10;
    case 0xA2: case 0xA3: return 0x11;
    case 0xA4: case 0xA5: return 0x12;
    default: return vk;
    }
}

void update_generic_vk() {
    g_vk[0x10] = (g_vk[0xA0] | g_vk[0xA1]) & 0x80;
    g_vk[0x11] = (g_vk[0xA2] | g_vk[0xA3]) & 0x80;
    g_vk[0x12] = (g_vk[0xA4] | g_vk[0xA5]) & 0x80;
}

void release_all_keys() {
    for (auto &k : g_input.keys)
        k = 0;
    for (auto &b : g_input.mouse_buttons)
        b = 0;
    for (auto &v : g_vk)
        v = 0;
}

uint32_t mouse_wparam() {
    uint32_t w = 0;
    if (g_input.mouse_buttons[0]) w |= 0x01;
    if (g_input.mouse_buttons[1]) w |= 0x02;
    if (g_vk[0x10]) w |= 0x04;
    if (g_vk[0x11]) w |= 0x08;
    if (g_input.mouse_buttons[2]) w |= 0x10;
    return w;
}

void apply_mouse_mode(Window &w) {
    if (w.sdl)
        SDL_SetWindowRelativeMouseMode(w.sdl, g_cursor_count < 0 && (SDL_GetWindowFlags(w.sdl) & SDL_WINDOW_INPUT_FOCUS));
}

// Under g_m.
void letterbox(const Window &w, int r[4]) {
    int pw = w.w, ph = w.h;
    SDL_GetWindowSizeInPixels(w.sdl, &pw, &ph);
    double s = std::min(double(pw) / w.w, double(ph) / w.h);
    int dw = int(w.w * s + 0.5), dh = int(w.h * s + 0.5);
    r[0] = (pw - dw) / 2;
    r[1] = (ph - dh) / 2;
    r[2] = r[0] + dw;
    r[3] = r[1] + dh;
}

// Window position in points to client coordinates of the game's resolution. Under g_m.
uint32_t client_lparam(const Window *w, float x, float y) {
    if (w && w->sdl && w->fullscreen) {
        int r[4];
        letterbox(*w, r);
        float d = SDL_GetWindowPixelDensity(w->sdl);
        x = (x * d - float(r[0])) * float(w->w) / float(r[2] - r[0]);
        y = (y * d - float(r[1])) * float(w->h) / float(r[3] - r[1]);
    }
    return (uint32_t(int(y)) << 16) | (uint32_t(int(x)) & 0xFFFF);
}

uint32_t client_lparam(uint32_t hwnd, float x, float y) {
    std::lock_guard<std::mutex> l(g_m);
    return client_lparam(window(hwnd), x, y);
}

// Under g_m.
void set_fullscreen(Window &w, bool on) {
    if (!w.sdl || w.fullscreen == on)
        return;
    w.fullscreen = on;
    bool ok = SDL_SetWindowFullscreen(w.sdl, on);
    log("fullscreen %s%s", on ? "on" : "off", ok ? "" : " failed");
}

uint32_t hwnd_of(SDL_WindowID id) {
    std::lock_guard<std::mutex> l(g_m);
    auto it = g_by_sdl.find(id);
    return it == g_by_sdl.end() ? 0 : it->second;
}

// GTARUN_PROFILE=<dir>: F11 records 15 s of this process with sample(1) into that directory.
void capture_profile() {
    static const char *dir = getenv("GTARUN_PROFILE");
    if (!dir)
        return;
    std::string pid = std::to_string(getpid());
    std::string file = std::string(dir) + "/gtarun-" + pid + "-" + std::to_string(time(nullptr)) + ".txt";
    const char *argv[] = {"/usr/bin/sample", pid.c_str(), "15", "-file", file.c_str(), nullptr};
    pid_t child;
    if (posix_spawn(&child, argv[0], nullptr, nullptr, const_cast<char **>(argv), *_NSGetEnviron()) != 0)
        return;
    std::fprintf(stderr, "profiling to %s\n", file.c_str());
    std::thread([child] { waitpid(child, nullptr, 0); }).detach();
}

void translate(const SDL_Event &e) {
    switch (e.type) {
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP: {
        bool down = e.type == SDL_EVENT_KEY_DOWN;
        if (down && !e.key.repeat && e.key.scancode == SDL_SCANCODE_F11)
            capture_profile();
        // Cmd+Enter (or Alt+Enter, as on Windows) toggles fullscreen and does not reach the game.
        if ((e.key.scancode == SDL_SCANCODE_RETURN || e.key.scancode == SDL_SCANCODE_KP_ENTER) &&
            (e.key.mod & (SDL_KMOD_GUI | SDL_KMOD_ALT))) {
            if (down && !e.key.repeat) {
                uint32_t h = hwnd_of(e.key.windowID);
                std::lock_guard<std::mutex> l(g_m);
                if (Window *w = window(h))
                    set_fullscreen(*w, !w->fullscreen);
            }
            return;
        }
        KeyMap k = key_map(e.key.scancode);
        if (!k.dik)
            return;
        g_input.keys[k.dik] = down ? 0x80 : 0;
        bool was_down = g_vk[k.vk] & 0x80;
        g_vk[k.vk] = down ? 0x80 : 0;
        update_generic_vk();
        bool alt = g_vk[0x12] & 0x80;
        uint32_t lp = 1 | uint32_t(k.dik & 0x7F) << 16 | (k.dik & 0x80 ? 1u << 24 : 0) | (alt ? 1u << 29 : 0) |
                      (down ? (was_down ? 1u << 30 : 0) : 3u << 30);
        bool sys = alt || k.vk == 0x79; // F10
        post(hwnd_of(e.key.windowID), down ? (sys ? WM_SYSKEYDOWN : WM_KEYDOWN) : (sys ? WM_SYSKEYUP : WM_KEYUP),
             generic_vk(k.vk), lp);
        break;
    }
    case SDL_EVENT_MOUSE_MOTION:
        g_input.mouse_dx += int32_t(e.motion.xrel);
        g_input.mouse_dy += int32_t(e.motion.yrel);
        post(hwnd_of(e.motion.windowID), WM_MOUSEMOVE, mouse_wparam(),
             client_lparam(hwnd_of(e.motion.windowID), e.motion.x, e.motion.y));
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP: {
        bool down = e.type == SDL_EVENT_MOUSE_BUTTON_DOWN;
        static const int8_t di_index[6] = {-1, 0, 2, 1, 3, 4}; // SDL button -> DIMOUSESTATE index
        if (e.button.button > 5)
            return;
        int i = di_index[e.button.button];
        g_input.mouse_buttons[i] = down ? 0x80 : 0;
        static const uint32_t msgs[3][2] = {{WM_LBUTTONUP, WM_LBUTTONDOWN}, {WM_RBUTTONUP, WM_RBUTTONDOWN},
                                            {WM_MBUTTONUP, WM_MBUTTONDOWN}};
        if (i < 3)
            post(hwnd_of(e.button.windowID), msgs[i][down], mouse_wparam(),
                 client_lparam(hwnd_of(e.button.windowID), e.button.x, e.button.y));
        break;
    }
    case SDL_EVENT_MOUSE_WHEEL: {
        int32_t d = int32_t(e.wheel.y * 120);
        g_input.mouse_dz += d;
        post(hwnd_of(e.wheel.windowID), WM_MOUSEWHEEL, uint32_t(d) << 16 | mouse_wparam(), 0);
        break;
    }
    case SDL_EVENT_WINDOW_FOCUS_GAINED:
    case SDL_EVENT_WINDOW_FOCUS_LOST: {
        bool on = e.type == SDL_EVENT_WINDOW_FOCUS_GAINED;
        uint32_t h = hwnd_of(e.window.windowID);
        log("focus %s %08x", on ? "gained" : "lost", h);
        if (!on)
            release_all_keys();
        // GTARUN_BACKGROUND keeps the game running unfocused; it pauses itself on WM_ACTIVATEAPP(0).
        static bool background = getenv("GTARUN_BACKGROUND") != nullptr;
        if (!on && background)
            break;
        post(h, WM_ACTIVATEAPP, on, 0);
        post(h, WM_ACTIVATE, on, 0);
        post(h, on ? WM_SETFOCUS : WM_KILLFOCUS, 0, 0);
        std::lock_guard<std::mutex> l(g_m);
        if (Window *w = window(h)) {
            apply_mouse_mode(*w);
            // The first focused window goes fullscreen unless GTARUN_FULLSCREEN=0. Switching before the app is
            // active leaves macOS sending the keyboard to the terminal.
            static bool start_fullscreen = !getenv("GTARUN_FULLSCREEN") || *getenv("GTARUN_FULLSCREEN") != '0';
            if (on && start_fullscreen) {
                start_fullscreen = false;
                set_fullscreen(*w, true);
            }
        }
        break;
    }
    case SDL_EVENT_WINDOW_RESIZED: {
        uint32_t h = hwnd_of(e.window.windowID);
        {
            // In fullscreen the game keeps its resolution and is scaled, so it does not see the size.
            std::lock_guard<std::mutex> l(g_m);
            Window *w = window(h);
            if (w && (w->fullscreen || (SDL_GetWindowFlags(w->sdl) & SDL_WINDOW_FULLSCREEN)))
                break;
            if (w) {
                w->w = e.window.data1;
                w->h = e.window.data2;
            }
        }
        post(h, WM_SIZE, 0, uint32_t(e.window.data2) << 16 | (uint32_t(e.window.data1) & 0xFFFF));
        break;
    }
    case SDL_EVENT_WINDOW_ENTER_FULLSCREEN:
    case SDL_EVENT_WINDOW_LEAVE_FULLSCREEN: { // also when changed from the window's own controls
        uint32_t h = hwnd_of(e.window.windowID);
        std::lock_guard<std::mutex> l(g_m);
        if (Window *w = window(h)) {
            w->fullscreen = e.type == SDL_EVENT_WINDOW_ENTER_FULLSCREEN;
            int r[4] = {};
            if (w->fullscreen)
                letterbox(*w, r);
            log("fullscreen entered=%d client %dx%d shown at %d,%d-%d,%d", int(w->fullscreen), w->w, w->h, r[0],
                r[1], r[2], r[3]);
        }
        break;
    }
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED: post(hwnd_of(e.window.windowID), WM_CLOSE, 0, 0); break;
    case SDL_EVENT_GAMEPAD_ADDED:
    case SDL_EVENT_GAMEPAD_REMOVED: xinput_device_event(e); break;
    default: break;
    }
}

// SDL video and its events belong to the host main thread, which is also the guest main thread.
void pump() {
    if (!g_sdl || !SDL_IsMainThread())
        return;
    SDL_Event e;
    while (SDL_PollEvent(&e))
        translate(e);
}

bool sdl_init() {
    if (g_sdl)
        return true;
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        std::fprintf(stderr, "user32: SDL_Init failed (%s); windows are not shown\n", SDL_GetError());
        return false;
    }
    g_sdl = true;
    return true;
}

W32(RegisterClassA) {
    uint32_t wc = a[0];
    uint32_t name = rd32(wc + 36);
    std::string n = name < 0x10000 ? "#" + std::to_string(name) : cstr(name);
    std::lock_guard<std::mutex> l(g_m);
    g_classes[n] = rd32(wc + 4);
    log("RegisterClass %s wndproc=%08x", n.c_str(), rd32(wc + 4));
    return 0xC000 + uint32_t(g_classes.size());
}

W32(CreateWindowExA) {
    std::string cls = a[1] < 0x10000 ? "#" + std::to_string(a[1]) : cstr(a[1]);
    std::string title = a[2] ? cstr(a[2]) : "";
    int w = int32_t(a[6]) > 0 ? int32_t(a[6]) : 640, h = int32_t(a[7]) > 0 ? int32_t(a[7]) : 480;
    SDL_Window *sdl = nullptr;
    if (SDL_IsMainThread() && sdl_init()) {
        // DXVK presents through a Vulkan surface; fall back to a plain window without a Vulkan loader.
        sdl = SDL_CreateWindow(title.c_str(), w, h, SDL_WINDOW_HIDDEN | SDL_WINDOW_VULKAN);
        if (!sdl)
            sdl = SDL_CreateWindow(title.c_str(), w, h, SDL_WINDOW_HIDDEN);
        if (!sdl)
            std::fprintf(stderr, "user32: SDL_CreateWindow failed: %s\n", SDL_GetError());
    }
    uint32_t hwnd;
    {
        std::lock_guard<std::mutex> l(g_m);
        hwnd = g_next_hwnd;
        g_next_hwnd += 0x10;
        Window &win = g_windows[hwnd];
        win.wndproc = g_classes.count(cls) ? g_classes[cls] : 0;
        win.exstyle = a[0];
        win.style = a[3];
        win.x = int32_t(a[4]);
        win.y = int32_t(a[5]);
        win.w = w;
        win.h = h;
        win.title = title;
        win.sdl = sdl;
        if (sdl)
            g_by_sdl[SDL_GetWindowID(sdl)] = hwnd;
    }
    log("CreateWindowEx class=%s title=%s %dx%d -> %08x%s", cls.c_str(), title.c_str(), w, h, hwnd,
        sdl ? "" : " (no host window)");
    return hwnd;
}

W32(DestroyWindow) {
    SDL_Window *sdl = nullptr;
    uint32_t proc = 0;
    {
        std::lock_guard<std::mutex> l(g_m);
        if (Window *w = window(a[0])) {
            sdl = w->sdl;
            proc = w->wndproc;
            w->sdl = nullptr;
        }
    }
    if (proc)
        call_guest(c, proc, {a[0], WM_DESTROY, 0, 0});
    if (sdl) {
        std::lock_guard<std::mutex> l(g_m);
        g_by_sdl.erase(SDL_GetWindowID(sdl));
        SDL_DestroyWindow(sdl);
    }
    return 1;
}

W32(DefWindowProcA) {
    if (a[1] == WM_CLOSE)
        return DestroyWindow(c, a);
    return 0;
}

uint32_t send(Ctx &c, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp);

// Showing a window activates it on Windows, which the game relies on to start running frames.
W32(ShowWindow) {
    bool was;
    {
        std::lock_guard<std::mutex> l(g_m);
        Window *w = window(a[0]);
        if (!w || !w->sdl)
            return 0;
        was = !(SDL_GetWindowFlags(w->sdl) & SDL_WINDOW_HIDDEN);
        if (a[1] == 0) {
            SDL_HideWindow(w->sdl);
            return was;
        }
        SDL_ShowWindow(w->sdl);
        SDL_RaiseWindow(w->sdl);
    }
    log("ShowWindow %08x %u", a[0], a[1]);
    if (!was && a[1] != 7 && a[1] != 8 && a[1] != 4) { // not SW_SHOWMINNOACTIVE/SHOWNA/SHOWNOACTIVATE
        send(c, a[0], WM_ACTIVATEAPP, 1, 0);
        send(c, a[0], WM_ACTIVATE, 1, 0);
        send(c, a[0], WM_SETFOCUS, 0, 0);
    }
    return was;
}

W32(UpdateWindow) { return 1; }
W32(SetWindowTextA) {
    std::lock_guard<std::mutex> l(g_m);
    if (Window *w = window(a[0])) {
        w->title = a[1] ? cstr(a[1]) : "";
        if (w->sdl)
            SDL_SetWindowTitle(w->sdl, (w->title + w->status).c_str());
    }
    return 1;
}
W32(IsIconic) {
    std::lock_guard<std::mutex> l(g_m);
    Window *w = window(a[0]);
    return w && w->sdl && (SDL_GetWindowFlags(w->sdl) & SDL_WINDOW_MINIMIZED);
}
W32(GetMenu) { return 0; }
W32(SetForegroundWindow) {
    std::lock_guard<std::mutex> l(g_m);
    if (Window *w = window(a[0]); w && w->sdl)
        SDL_RaiseWindow(w->sdl);
    return 1;
}
W32(SetFocus) { return a[0]; }
W32(FindWindowA) { return 0; }
W32(GetWindowLongA) {
    std::lock_guard<std::mutex> l(g_m);
    Window *w = window(a[0]);
    if (!w)
        return 0;
    switch (int32_t(a[1])) {
    case -4: return w->wndproc;
    case -16: return w->style;
    case -20: return w->exstyle;
    default: return w->longs[int32_t(a[1])];
    }
}

W32(SetWindowLongA) {
    std::lock_guard<std::mutex> l(g_m);
    Window *w = window(a[0]);
    if (!w)
        return 0;
    uint32_t prev;
    switch (int32_t(a[1])) {
    case -4: prev = w->wndproc; w->wndproc = a[2]; break;
    case -16: prev = w->style; w->style = a[2]; break;
    case -20: prev = w->exstyle; w->exstyle = a[2]; break;
    default: prev = w->longs[int32_t(a[1])]; w->longs[int32_t(a[1])] = a[2]; break;
    }
    return prev;
}

void put_rect(uint32_t p, int l, int t, int r, int b) {
    wr32(p, uint32_t(l));
    wr32(p + 4, uint32_t(t));
    wr32(p + 8, uint32_t(r));
    wr32(p + 12, uint32_t(b));
}

constexpr uint32_t kDesktop = 0x00010000;

void desktop_size(int *w, int *h) {
    *w = 1920;
    *h = 1080;
    if (!g_sdl)
        return;
    if (const SDL_DisplayMode *m = SDL_GetDesktopDisplayMode(SDL_GetPrimaryDisplay())) {
        *w = m->w;
        *h = m->h;
    }
}

W32(GetDesktopWindow) { return kDesktop; }

// Only the desktop mode is listed, at index 0 and as the current and registry settings. The fields after
// the device name start 32 bytes later in DEVMODEW, and again after the form name.
uint32_t enum_display_settings(uint32_t index, uint32_t dm, bool wide) {
    if (index != 0 && index != 0xFFFFFFFF && index != 0xFFFFFFFE)
        return 0;
    int w, h, hz = 60;
    desktop_size(&w, &h);
    if (g_sdl)
        if (const SDL_DisplayMode *m = SDL_GetDesktopDisplayMode(SDL_GetPrimaryDisplay()); m && m->refresh_rate > 0)
            hz = int(m->refresh_rate + 0.5f);
    uint32_t name = wide ? 64 : 32, form = wide ? 64 : 32;
    wr32(dm + name + 8, 0x40000 | 0x80000 | 0x100000 | 0x200000 | 0x400000); // dmFields
    uint32_t pels = dm + name + 38 + form + 2;
    wr32(pels, 32);
    wr32(pels + 4, uint32_t(w));
    wr32(pels + 8, uint32_t(h));
    wr32(pels + 12, 0);
    wr32(pels + 16, uint32_t(hz));
    return 1;
}

W32(EnumDisplaySettingsA) { return enum_display_settings(a[1], a[2], false); }
W32(EnumDisplaySettingsW) { return enum_display_settings(a[1], a[2], true); }

W32(GetClientRect) {
    if (a[0] == kDesktop) {
        int w, h;
        desktop_size(&w, &h);
        put_rect(a[1], 0, 0, w, h);
        return 1;
    }
    std::lock_guard<std::mutex> l(g_m);
    Window *w = window(a[0]);
    put_rect(a[1], 0, 0, w ? w->w : 640, w ? w->h : 480);
    return 1;
}

// One monitor: the desktop, which is also the work area.
constexpr uint32_t kMonitor = 0x00020000;
W32(MonitorFromWindow) { return kMonitor; }
W32(GetMonitorInfoW) {
    int w, h;
    desktop_size(&w, &h);
    put_rect(a[1] + 4, 0, 0, w, h);
    put_rect(a[1] + 20, 0, 0, w, h);
    wr32(a[1] + 36, 1); // MONITORINFOF_PRIMARY
    if (rd32(a[1]) >= 104) // MONITORINFOEXW
        put_wstr(a[1] + 40, 32, "\\\\.\\DISPLAY1");
    return 1;
}
W32(BeginPaint) {
    std::memset(ptr(a[1]), 0, 64);
    return 1;
}
W32(EndPaint) { return 1; }
W32(FillRect) { return 1; }
W32(InvalidateRect) { return 1; }

W32(GetWindowRect) {
    if (a[0] == kDesktop)
        return GetClientRect(c, a);
    std::lock_guard<std::mutex> l(g_m);
    Window *w = window(a[0]);
    if (w)
        put_rect(a[1], w->x, w->y, w->x + w->w, w->y + w->h);
    else
        put_rect(a[1], 0, 0, 640, 480);
    return 1;
}

W32(SetWindowPos) {
    std::lock_guard<std::mutex> l(g_m);
    if (Window *w = window(a[0])) {
        if (!(a[6] & 0x2)) { // SWP_NOMOVE
            w->x = int32_t(a[2]);
            w->y = int32_t(a[3]);
        }
        if (!(a[6] & 0x1)) { // SWP_NOSIZE
            w->w = int32_t(a[4]);
            w->h = int32_t(a[5]);
            if (w->sdl && w->w > 0 && w->h > 0)
                SDL_SetWindowSize(w->sdl, w->w, w->h);
        }
    }
    return 1;
}

W32(GetWindowPlacement) {
    std::memset(ptr(a[1] + 4), 0, 40);
    wr32(a[1] + 8, 1); // SW_SHOWNORMAL
    return 1;
}

W32(AdjustWindowRect) { return 1; }
W32(AdjustWindowRectEx) { return 1; }

// Screen position of a window's client area; the desktop and unknown windows are at 0, 0. Under g_m.
void client_origin(uint32_t hwnd, int *x, int *y) {
    *x = *y = 0;
    if (Window *w = window(hwnd); w && w->sdl)
        SDL_GetWindowPosition(w->sdl, x, y);
}

W32(ClientToScreen) {
    std::lock_guard<std::mutex> l(g_m);
    int x, y;
    client_origin(a[0], &x, &y);
    wr32(a[1], rd32(a[1]) + uint32_t(x));
    wr32(a[1] + 4, rd32(a[1] + 4) + uint32_t(y));
    return 1;
}

W32(ScreenToClient) {
    std::lock_guard<std::mutex> l(g_m);
    int x, y;
    client_origin(a[0], &x, &y);
    wr32(a[1], rd32(a[1]) - uint32_t(x));
    wr32(a[1] + 4, rd32(a[1] + 4) - uint32_t(y));
    return 1;
}

W32(MapWindowPoints) {
    std::lock_guard<std::mutex> l(g_m);
    int fx, fy, tx, ty;
    client_origin(a[0], &fx, &fy);
    client_origin(a[1], &tx, &ty);
    int dx = fx - tx, dy = fy - ty;
    for (uint32_t i = 0; i < a[3]; i++) {
        uint32_t p = a[2] + 8 * i;
        wr32(p, rd32(p) + uint32_t(dx));
        wr32(p + 4, rd32(p + 4) + uint32_t(dy));
    }
    return (uint32_t(uint16_t(dy)) << 16) | uint16_t(dx);
}

// The guest window with keyboard focus, or 0 when another app is in front.
W32(GetForegroundWindow) {
    std::lock_guard<std::mutex> l(g_m);
    for (auto &[h, w] : g_windows)
        if (w.sdl && (SDL_GetWindowFlags(w.sdl) & SDL_WINDOW_INPUT_FOCUS))
            return h;
    return 0;
}

// The game's windows all belong to one thread, so its active window is the focused one.
W32(GetActiveWindow) { return GetForegroundWindow(c, a); }

W32(IsWindow) {
    std::lock_guard<std::mutex> l(g_m);
    return window(a[0]) != nullptr;
}

W32(GetCursorPos) {
    float x = 0, y = 0;
    if (g_sdl)
        SDL_GetGlobalMouseState(&x, &y);
    wr32(a[0], uint32_t(int(x)));
    wr32(a[0] + 4, uint32_t(int(y)));
    return 1;
}

W32(GetKeyboardState) {
    for (int i = 0; i < 256; i++)
        ptr(a[0])[i] = g_vk[i].load();
    return 1;
}

// MSG: hwnd, message, wParam, lParam, time, pt.x, pt.y
bool take_message(uint32_t out, uint32_t hwnd, uint32_t lo, uint32_t hi, bool remove) {
    std::lock_guard<std::mutex> l(g_m);
    for (auto it = g_queue.begin(); it != g_queue.end(); ++it) {
        if (hwnd && it->hwnd != hwnd)
            continue;
        if ((lo || hi) && (it->message < lo || it->message > hi))
            continue;
        uint32_t m[7] = {it->hwnd, it->message, it->wparam, it->lparam, it->time, it->x, it->y};
        std::memcpy(ptr(out), m, sizeof(m));
        if (remove)
            g_queue.erase(it);
        return true;
    }
    return false;
}

W32(PeekMessageA) {
    pump();
    return take_message(a[0], a[1], a[2], a[3], a[4] & 1);
}

W32(GetMessageA) {
    for (;;) {
        pump();
        if (take_message(a[0], a[1], a[2], a[3], true))
            return rd32(a[0] + 4) != WM_QUIT;
        if (g_sdl && SDL_IsMainThread())
            SDL_WaitEventTimeout(nullptr, 10);
        else
            SDL_Delay(10);
    }
}

W32(TranslateMessage) { return 0; }

uint32_t send(Ctx &c, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
    uint32_t proc;
    {
        std::lock_guard<std::mutex> l(g_m);
        Window *w = window(hwnd);
        proc = w ? w->wndproc : 0;
    }
    return proc ? call_guest(c, proc, {hwnd, msg, wp, lp}) : 0;
}

W32(DispatchMessageA) { return send(c, rd32(a[0]), rd32(a[0] + 4), rd32(a[0] + 8), rd32(a[0] + 12)); }
W32(SendMessageA) { return send(c, a[0], a[1], a[2], a[3]); }
W32(PostMessageA) {
    post(a[0], a[1], a[2], a[3]);
    return 1;
}
W32(PostQuitMessage) {
    post(0, WM_QUIT, a[0], 0);
    return 0;
}
W32(SetTimer) { return a[1] ? a[1] : 1; }

W32(LoadIconA) { return 0x00020001; }
W32(LoadCursorA) { return 0x00020003; }
W32(SetCursor) { return 0; }
// A hidden cursor means the game wants raw mouse movement: use relative mode while focused.
W32(ShowCursor) {
    std::lock_guard<std::mutex> l(g_m);
    g_cursor_count += a[0] ? 1 : -1;
    for (auto &[h, w] : g_windows)
        apply_mouse_mode(w);
    return uint32_t(g_cursor_count);
}
W32(SetCursorPos) { return 1; }
W32(ClipCursor) { return 1; }
W32(SetCapture) { return 0; }
W32(ReleaseCapture) { return 1; }

W32(GetKeyState) { return g_vk[a[0] & 0xFF] ? 0xFF80 : 0; }
W32(GetAsyncKeyState) { return g_vk[a[0] & 0xFF] ? 0x8000 : 0; }
W32(GetKeyboardLayout) { return 0x04090409; }
// MAPVK_VK_TO_VSC (0) and MAPVK_VSC_TO_VK (1) over the keys the window layer produces.
W32(MapVirtualKeyA) {
    if (a[1] == 2) { // MAPVK_VK_TO_CHAR, US layout; the game translates every non-special key with it
        uint32_t vk = a[0];
        if ((vk >= '0' && vk <= '9') || (vk >= 'A' && vk <= 'Z'))
            return vk;
        static const std::pair<uint8_t, char> chars[] = {
            {0x08, '\b'}, {0x09, '\t'}, {0x0D, '\r'}, {0x1B, 0x1B}, {0x20, ' '},  {0x6A, '*'}, {0x6B, '+'},
            {0x6D, '-'},  {0x6E, '.'},  {0x6F, '/'},  {0xBA, ';'},  {0xBB, '='},  {0xBC, ','}, {0xBD, '-'},
            {0xBE, '.'},  {0xBF, '/'},  {0xC0, '`'},  {0xDB, '['},  {0xDC, '\\'}, {0xDD, ']'}, {0xDE, '\''}};
        for (auto [v, c] : chars)
            if (v == vk)
                return uint32_t(uint8_t(c));
        return 0;
    }
    for (int sc = 0; sc < SDL_SCANCODE_COUNT; sc++) {
        KeyMap k = key_map(SDL_Scancode(sc));
        if (!k.dik)
            continue;
        if (a[1] == 0 && (k.vk == a[0] || generic_vk(k.vk) == a[0]))
            return k.dik & 0x7F;
        if (a[1] == 1 && (k.dik & 0x7F) == a[0] && !(k.dik & 0x80))
            return generic_vk(k.vk);
    }
    return 0;
}

W32(SystemParametersInfoA) {
    log("SystemParametersInfo action=%x", a[0]);
    if (a[0] == 0x30 && a[2]) // SPI_GETWORKAREA
        put_rect(a[2], 0, 0, 1280, 800);
    return 1;
}

W32(MessageBoxA) {
    std::fprintf(stderr, "MessageBox [%s]: %s\n", a[2] ? cstr(a[2]) : "", a[1] ? cstr(a[1]) : "");
    return 1; // IDOK
}
W32(MessageBoxW) {
    std::fprintf(stderr, "MessageBox [%s]: %s\n", get_wstr(a[2]).c_str(), get_wstr(a[1]).c_str());
    return 1; // IDOK
}

W32(DialogBoxParamA) {
    std::fprintf(stderr, "DialogBoxParam template=%x not supported; returning IDOK\n", a[1]);
    return 1;
}
W32(EndDialog) { return 1; }
W32(GetDlgItem) { return 0; }

// wsprintfA: cdecl varargs with a subset of printf conversions.
W32(wsprintfA) {
    const char *f = cstr(a[1]);
    const uint32_t *arg = a + 2;
    std::string out;
    while (*f) {
        if (*f != '%') {
            out += *f++;
            continue;
        }
        const char *start = f++;
        if (*f == '%') {
            out += '%';
            f++;
            continue;
        }
        while (*f && std::strchr("-+ #0", *f))
            f++;
        while (*f >= '0' && *f <= '9')
            f++;
        if (*f == '.')
            for (f++; *f >= '0' && *f <= '9'; f++) {
            }
        while (*f == 'l' || *f == 'h')
            f++;
        std::string spec(start, f + 1);
        spec.erase(std::remove(spec.begin(), spec.end(), 'l'), spec.end());
        spec.erase(std::remove(spec.begin(), spec.end(), 'h'), spec.end());
        char buf[512];
        switch (*f) {
        case 's': std::snprintf(buf, sizeof(buf), spec.c_str(), *arg ? cstr(*arg) : "(null)"); break;
        case 'c': std::snprintf(buf, sizeof(buf), spec.c_str(), int(*arg)); break;
        case 'd':
        case 'i': std::snprintf(buf, sizeof(buf), spec.c_str(), int32_t(*arg)); break;
        default: std::snprintf(buf, sizeof(buf), spec.c_str(), *arg); break;
        }
        arg++;
        out += buf;
        if (*f)
            f++;
    }
    std::memcpy(ptr(a[0]), out.c_str(), out.size() + 1);
    return uint32_t(out.size());
}

#define D(name, n) {"user32.dll", #name, name, n}

const HleDef kDefs[] = {
    D(RegisterClassA, 1), D(CreateWindowExA, 12), D(DefWindowProcA, 4), D(DestroyWindow, 1), D(ShowWindow, 2),
    D(UpdateWindow, 1), D(SetWindowTextA, 2), D(IsIconic, 1), D(GetMenu, 1), D(SetForegroundWindow, 1),
    D(SetFocus, 1), D(FindWindowA, 2), D(GetWindowLongA, 2), D(SetWindowLongA, 3), D(GetClientRect, 2),
    D(GetWindowRect, 2), D(MonitorFromWindow, 2), D(GetMonitorInfoW, 2), D(BeginPaint, 2), D(EndPaint, 2), D(FillRect, 3), D(InvalidateRect, 3), D(GetDesktopWindow, 0), D(SetWindowPos, 7), D(GetWindowPlacement, 2), D(AdjustWindowRect, 3),
    D(AdjustWindowRectEx, 4), D(ClientToScreen, 2), D(ScreenToClient, 2), D(MapWindowPoints, 4), D(GetCursorPos, 1),
    D(GetKeyboardState, 1), D(GetForegroundWindow, 0), D(GetActiveWindow, 0), D(IsWindow, 1), D(MessageBoxW, 4), {"user32.dll", "GetWindowLongW", GetWindowLongA, 2},
    {"user32.dll", "SetWindowLongW", SetWindowLongA, 3}, {"user32.dll", "LoadIconW", LoadIconA, 2},
    {"user32.dll", "LoadCursorW", LoadCursorA, 2}, D(PeekMessageA, 5), D(TranslateMessage, 1),
    D(DispatchMessageA, 1), D(SendMessageA, 4), D(PostMessageA, 4), D(GetMessageA, 4), D(PostQuitMessage, 1), D(SetTimer, 4), D(LoadIconA, 2),
    D(LoadCursorA, 2), D(SetCursor, 1), D(ShowCursor, 1), D(SetCursorPos, 2), D(ClipCursor, 1), D(SetCapture, 1),
    D(ReleaseCapture, 0), D(GetKeyState, 1), D(GetAsyncKeyState, 1), D(GetKeyboardLayout, 1), D(EnumDisplaySettingsA, 3), D(EnumDisplaySettingsW, 3), D(MapVirtualKeyA, 2),
    D(SystemParametersInfoA, 4), D(MessageBoxA, 4), D(DialogBoxParamA, 5), D(EndDialog, 2), D(GetDlgItem, 2),
    {"user32.dll", "wsprintfA", wsprintfA, kCdecl},
};

} // namespace

void register_user32() { hle_register(kDefs, sizeof(kDefs) / sizeof(kDefs[0])); }

void post_message(uint32_t hwnd, uint32_t msg, uint32_t wparam, uint32_t lparam) { post(hwnd, msg, wparam, lparam); }

void window_resize(uint32_t hwnd, int w, int h) {
    std::lock_guard<std::mutex> l(g_m);
    Window *win = window(hwnd);
    if (!win || w <= 0 || h <= 0)
        return;
    win->w = w;
    win->h = h;
    if (win->sdl)
        SDL_SetWindowSize(win->sdl, w, h);
}

bool window_present_rect(uint32_t hwnd, int32_t *ltrb) {
    std::lock_guard<std::mutex> l(g_m);
    Window *w = window(hwnd);
    if (!w || !w->sdl || !w->fullscreen)
        return false;
    int r[4];
    letterbox(*w, r);
    for (int i = 0; i < 4; i++)
        ltrb[i] = r[i];
    return true;
}

void window_status(uint32_t hwnd, const std::string &status) {
    std::lock_guard<std::mutex> l(g_m);
    Window *win = window(hwnd);
    if (!win)
        return;
    win->status = status;
    if (win->sdl)
        SDL_SetWindowTitle(win->sdl, (win->title + status).c_str());
}

void *sdl_window(uint32_t hwnd) {
    std::lock_guard<std::mutex> l(g_m);
    Window *w = window(hwnd);
    return w ? w->sdl : nullptr;
}

} // namespace w32
