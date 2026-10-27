// Window and message functions. Until the SDL3 window lands (M3) these keep a single fake window.
#include "win32.h"

#include "dispatch.h"

#include <cstring>
#include <map>
#include <mutex>

namespace w32 {

using namespace rt;

namespace {

struct Window {
    uint32_t wndproc = 0;
    uint32_t style = 0, exstyle = 0;
    int x = 0, y = 0, w = 640, h = 480;
    std::map<int32_t, uint32_t> longs;
    std::string title;
};

std::mutex g_m;
std::map<std::string, uint32_t> g_classes; // class name -> wndproc
std::map<uint32_t, Window> g_windows;
uint32_t g_next_hwnd = 0x00010010;

Window *window(uint32_t h) {
    auto it = g_windows.find(h);
    return it == g_windows.end() ? nullptr : &it->second;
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
    uint32_t h;
    {
        std::lock_guard<std::mutex> l(g_m);
        h = g_next_hwnd;
        g_next_hwnd += 0x10;
        Window &w = g_windows[h];
        w.wndproc = g_classes.count(cls) ? g_classes[cls] : 0;
        w.exstyle = a[0];
        w.style = a[3];
        w.x = int32_t(a[4]);
        w.y = int32_t(a[5]);
        w.w = int32_t(a[6]) > 0 ? int32_t(a[6]) : 640;
        w.h = int32_t(a[7]) > 0 ? int32_t(a[7]) : 480;
        w.title = a[2] ? cstr(a[2]) : "";
    }
    log("CreateWindowEx class=%s title=%s %dx%d -> %08x", cls.c_str(), a[2] ? cstr(a[2]) : "", int32_t(a[6]),
        int32_t(a[7]), h);
    return h;
}

W32(DefWindowProcA) { return 0; }
W32(DestroyWindow) { return 1; }
W32(ShowWindow) { return 0; }
W32(UpdateWindow) { return 1; }
W32(SetWindowTextA) { return 1; }
W32(IsIconic) { return 0; }
W32(GetMenu) { return 0; }
W32(SetForegroundWindow) { return 1; }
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

W32(GetClientRect) {
    std::lock_guard<std::mutex> l(g_m);
    Window *w = window(a[0]);
    put_rect(a[1], 0, 0, w ? w->w : 640, w ? w->h : 480);
    return 1;
}

W32(GetWindowRect) {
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

W32(ClientToScreen) { return 1; }

W32(PeekMessageA) { return 0; }
W32(TranslateMessage) { return 0; }
W32(DispatchMessageA) { return 0; }
W32(SendMessageA) {
    uint32_t proc;
    {
        std::lock_guard<std::mutex> l(g_m);
        Window *w = window(a[0]);
        proc = w ? w->wndproc : 0;
    }
    return proc ? call_guest(c, proc, {a[0], a[1], a[2], a[3]}) : 0;
}
W32(PostQuitMessage) { return 0; }
W32(SetTimer) { return a[1] ? a[1] : 1; }

W32(LoadIconA) { return 0x00020001; }
W32(LoadCursorA) { return 0x00020003; }
W32(SetCursor) { return 0; }
W32(ShowCursor) {
    static int count = 0;
    count += a[0] ? 1 : -1;
    return uint32_t(count);
}
W32(SetCursorPos) { return 1; }
W32(ClipCursor) { return 1; }
W32(SetCapture) { return 0; }
W32(ReleaseCapture) { return 1; }

W32(GetKeyState) { return 0; }
W32(GetKeyboardLayout) { return 0x04090409; }
W32(MapVirtualKeyA) { return 0; }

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
    D(GetWindowRect, 2), D(SetWindowPos, 7), D(GetWindowPlacement, 2), D(AdjustWindowRect, 3),
    D(AdjustWindowRectEx, 4), D(ClientToScreen, 2), D(PeekMessageA, 5), D(TranslateMessage, 1),
    D(DispatchMessageA, 1), D(SendMessageA, 4), D(PostQuitMessage, 1), D(SetTimer, 4), D(LoadIconA, 2),
    D(LoadCursorA, 2), D(SetCursor, 1), D(ShowCursor, 1), D(SetCursorPos, 2), D(ClipCursor, 1), D(SetCapture, 1),
    D(ReleaseCapture, 0), D(GetKeyState, 1), D(GetKeyboardLayout, 1), D(MapVirtualKeyA, 2),
    D(SystemParametersInfoA, 4), D(MessageBoxA, 4), D(DialogBoxParamA, 5), D(EndDialog, 2), D(GetDlgItem, 2),
    {"user32.dll", "wsprintfA", wsprintfA, kCdecl},
};

} // namespace

void register_user32() { hle_register(kDefs, sizeof(kDefs) / sizeof(kDefs[0])); }

} // namespace w32
