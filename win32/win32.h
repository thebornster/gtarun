// Shared helpers for the native Win32 implementations.
#pragma once

#include "cpu.h"
#include "hle.h"
#include "mem.h"
#include "thread.h"

#include <cstdio>
#include <string>

union SDL_Event;

namespace w32 {


// Handler definition: a is the guest argument array.
#define W32(name) static uint32_t name([[maybe_unused]] Ctx &c, [[maybe_unused]] const uint32_t *a)

enum : uint32_t {
    ERROR_SUCCESS = 0,
    ERROR_FILE_NOT_FOUND = 2,
    ERROR_PATH_NOT_FOUND = 3,
    ERROR_ACCESS_DENIED = 5,
    ERROR_INVALID_HANDLE = 6,
    ERROR_NOT_ENOUGH_MEMORY = 8,
    ERROR_NO_MORE_FILES = 18,
    ERROR_GEN_FAILURE = 31,
    ERROR_HANDLE_EOF = 38,
    ERROR_NOT_SUPPORTED = 50,
    ERROR_FILE_EXISTS = 80,
    ERROR_INVALID_PARAMETER = 87,
    ERROR_INSUFFICIENT_BUFFER = 122,
    ERROR_ALREADY_EXISTS = 183,
    ERROR_IO_PENDING = 997,
    ERROR_TIMEOUT = 1460,
};

// Copies s with a terminator into a guest buffer of n bytes. Returns the length written (without the
// terminator), or the required size including the terminator when it does not fit.
uint32_t put_str(uint32_t dst, uint32_t n, const std::string &s);
std::string get_wstr(uint32_t src);
// Latin-1 narrowing/widening; the game only needs ASCII through these.
uint32_t put_wstr(uint32_t dst, uint32_t n, const std::string &s);

void log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
bool log_enabled();

void register_kernel32();
void kernel32_init(uint32_t exe_base, const std::string &cmdline);
void register_user32();
void register_misc();
void register_ddraw();
void register_dsound();
void register_dinput8();
void register_d3d9();
void register_xinput();
// Opens and closes XInput pads on SDL gamepad hotplug events.
void xinput_device_event(const ::SDL_Event &e);
// IDirectSound8 for CoCreateInstance(CLSID_DirectSound8).
uint32_t dsound_create();
// CoCreateInstance for the DirectShow filter graph; REGDB_E_CLASSNOTREG for other classes.
uint32_t dshow_create(Ctx &c, uint32_t clsid, uint32_t iid, uint32_t out);

// Host SDL_Window behind a guest window handle, or nullptr.
void *sdl_window(uint32_t hwnd);
// Queues a message for a guest window, like PostMessage.
void post_message(uint32_t hwnd, uint32_t msg, uint32_t wparam, uint32_t lparam);
// Sets a guest window's client size.
void window_resize(uint32_t hwnd, int w, int h);
// In fullscreen, the rect in window pixels that shows the client area at its own aspect ratio, as
// left, top, right, bottom. False when the window is not fullscreen.
bool window_present_rect(uint32_t hwnd, int32_t *ltrb);
// Shows status text after a guest window's own title.
void window_status(uint32_t hwnd, const std::string &status);

} // namespace w32
