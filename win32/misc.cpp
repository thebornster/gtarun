// Small DLLs: advapi32 (registry), winmm, gdi32, ole32, ws2_32.
#include "win32.h"

#include <mach/mach_time.h>

#include <cstring>
#include <map>
#include <mutex>

namespace w32 {

using namespace rt;

namespace {

// Registry: an in-memory tree seeded with the few values the game reads.
struct Key {
    std::string path;
    std::map<std::string, std::pair<uint32_t, std::string>> values; // name -> (type, data)
};

std::mutex g_m;
std::map<std::string, Key> g_keys;
std::map<uint32_t, std::string> g_open;
uint32_t g_next_key = 0x1000;

std::string root_name(uint32_t h) {
    switch (h) {
    case 0x80000000: return "HKCR";
    case 0x80000001: return "HKCU";
    case 0x80000002: return "HKLM";
    case 0x80000003: return "HKU";
    default: {
        auto it = g_open.find(h);
        return it == g_open.end() ? "" : it->second;
    }
    }
}

uint32_t open_key(uint32_t parent, uint32_t sub, uint32_t out, bool create) {
    std::lock_guard<std::mutex> l(g_m);
    std::string p = root_name(parent);
    if (p.empty())
        return 6;
    if (sub && *cstr(sub))
        p += "\\" + lower(cstr(sub));
    bool exists = g_keys.count(p);
    log("Reg%sKey %s%s", create ? "Create" : "Open", p.c_str(), exists || create ? "" : " (missing)");
    if (!exists && !create)
        return 2;
    g_keys[p].path = p;
    uint32_t h = g_next_key += 4;
    g_open[h] = p;
    wr32(out, h);
    return 0;
}

W32(RegOpenKeyExA) { return open_key(a[0], a[1], a[4], false); }
W32(RegOpenKeyA) { return open_key(a[0], a[1], a[2], false); }
W32(RegCreateKeyExA) {
    uint32_t r = open_key(a[0], a[1], a[7], true);
    if (!r && a[8])
        wr32(a[8], 1); // REG_CREATED_NEW_KEY
    return r;
}
W32(RegCloseKey) {
    std::lock_guard<std::mutex> l(g_m);
    g_open.erase(a[0]);
    return 0;
}

W32(RegQueryValueExA) {
    std::lock_guard<std::mutex> l(g_m);
    auto k = g_keys.find(root_name(a[0]));
    std::string name = a[1] ? cstr(a[1]) : "";
    if (k == g_keys.end() || !k->second.values.count(name)) {
        log("RegQueryValue %s\\%s (missing)", root_name(a[0]).c_str(), name.c_str());
        return 2;
    }
    auto &[type, data] = k->second.values[name];
    if (a[3])
        wr32(a[3], type);
    if (a[5]) {
        uint32_t cap = rd32(a[5]);
        wr32(a[5], uint32_t(data.size()));
        if (a[4]) {
            if (cap < data.size())
                return 234; // ERROR_MORE_DATA
            std::memcpy(ptr(a[4]), data.data(), data.size());
        }
    }
    return 0;
}

W32(RegSetValueExA) {
    std::lock_guard<std::mutex> l(g_m);
    auto k = g_keys.find(root_name(a[0]));
    if (k == g_keys.end())
        return 6;
    k->second.values[a[1] ? cstr(a[1]) : ""] = {a[3], std::string(reinterpret_cast<char *>(ptr(a[4])), a[5])};
    return 0;
}

// --- winmm -----------------------------------------------------------------------------------------

W32(timeGetTime) {
    static mach_timebase_info_data_t tb = [] {
        mach_timebase_info_data_t t;
        mach_timebase_info(&t);
        return t;
    }();
    return uint32_t(mach_absolute_time() * tb.numer / tb.denom / 1000000);
}
W32(timeBeginPeriod) { return 0; }
W32(timeEndPeriod) { return 0; }
W32(timeGetDevCaps) {
    wr32(a[0], 1);
    wr32(a[0] + 4, 1000000);
    return 0;
}

// --- gdi32, ole32 ----------------------------------------------------------------------------------

W32(DeleteObject) { return 1; }
W32(CoInitialize) { return 0; }
W32(CoUninitialize) { return 0; }
W32(CoCreateInstance) {
    static const uint8_t kDirectSound8[16] = {0x3F, 0xCC, 0x01, 0x39, 0xB5, 0x84, 0xA4, 0x4F,
                                              0xBA, 0x35, 0xAA, 0x81, 0x72, 0xB8, 0xA0, 0x9B};
    if (std::memcmp(ptr(a[0]), kDirectSound8, 16) == 0) {
        wr32(a[4], dsound_create());
        log("CoCreateInstance DirectSound8");
        return 0;
    }
    uint32_t r = dshow_create(c, a[0], a[3], a[4]);
    log("CoCreateInstance %08x -> %08x", rd32(a[0]), r);
    if (r && a[4])
        wr32(a[4], 0);
    return r;
}

// --- ws2_32: networking is not provided -------------------------------------------------------------

W32(WSAStartup) {
    std::memset(ptr(a[1]), 0, 400);
    wr16(a[1], 0x0202);
    wr16(a[1] + 2, 0x0202);
    return 0;
}
W32(WSACleanup) { return 0; }
W32(WSAGetLastError) { return 10050; } // WSAENETDOWN
W32(sock_fail) { return 0xFFFFFFFF; }
W32(ws_htons) { return ((a[0] & 0xFF) << 8) | ((a[0] >> 8) & 0xFF); }
W32(ws_inet_addr) { return 0xFFFFFFFF; }

const HleDef kDefs[] = {
    {"advapi32.dll", "RegOpenKeyExA", RegOpenKeyExA, 5},
    {"advapi32.dll", "RegOpenKeyA", RegOpenKeyA, 3},
    {"advapi32.dll", "RegCreateKeyExA", RegCreateKeyExA, 9},
    {"advapi32.dll", "RegCloseKey", RegCloseKey, 1},
    {"advapi32.dll", "RegQueryValueExA", RegQueryValueExA, 6},
    {"advapi32.dll", "RegSetValueExA", RegSetValueExA, 6},
    {"winmm.dll", "timeGetTime", timeGetTime, 0},
    {"winmm.dll", "timeBeginPeriod", timeBeginPeriod, 1},
    {"winmm.dll", "timeEndPeriod", timeEndPeriod, 1},
    {"winmm.dll", "timeGetDevCaps", timeGetDevCaps, 2},
    {"gdi32.dll", "DeleteObject", DeleteObject, 1},
    {"ole32.dll", "CoInitialize", CoInitialize, 1},
    {"ole32.dll", "CoUninitialize", CoUninitialize, 0},
    {"ole32.dll", "CoCreateInstance", CoCreateInstance, 5},
    {"ws2_32.dll", "#115", WSAStartup, 2},
    {"ws2_32.dll", "#116", WSACleanup, 0},
    {"ws2_32.dll", "#111", WSAGetLastError, 0},
    {"ws2_32.dll", "#9", ws_htons, 1},
    {"ws2_32.dll", "#11", ws_inet_addr, 1},
    {"ws2_32.dll", "#23", sock_fail, 3},
    {"ws2_32.dll", "#3", sock_fail, 1},
    {"ws2_32.dll", "#4", sock_fail, 3},
    {"ws2_32.dll", "#16", sock_fail, 4},
    {"ws2_32.dll", "#19", sock_fail, 4},
};

} // namespace

void register_misc() {
    hle_register(kDefs, sizeof(kDefs) / sizeof(kDefs[0]));
    // User files (saves, settings) go to "My Documents\GTA San Andreas User Files".
    std::string folders = "HKCU\\software\\microsoft\\windows\\currentversion\\explorer\\shell folders";
    g_keys[folders].path = folders;
    g_keys[folders].values["Personal"] = {1, std::string("C:\\My Documents") + '\0'};
}

} // namespace w32
