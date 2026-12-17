// Small DLLs: advapi32 (registry), winmm, gdi32, ole32, ws2_32, shlwapi, shell32, and the few msvcrt and
// msacm32 functions BASS imports.
#include "win32.h"
#include "dispatch.h"
#include "heap.h"

#include <mach/mach_time.h>

#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <vector>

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
W32(GetStockObject) { return 0x00030000 + a[0]; }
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

// RtlGenRandom, which rand_s and std::random_device use.
W32(SystemFunction036) {
    arc4random_buf(ptr(a[0]), a[1]);
    return 1;
}

// --- shlwapi path and string helpers -----------------------------------------------------------------

constexpr uint32_t kMaxPath = 260;

std::string get_str(uint32_t p, bool wide) { return p ? wide ? get_wstr(p) : std::string(cstr(p)) : std::string(); }
void set_str(uint32_t p, const std::string &s, bool wide) { wide ? put_wstr(p, kMaxPath, s) : put_str(p, kMaxPath, s); }

// Offset of the extension's dot in the last path component, or npos.
size_t extension_at(const std::string &s) {
    size_t dot = s.find_last_of('.'), sep = s.find_last_of("\\/ ");
    return dot != std::string::npos && (sep == std::string::npos || dot > sep) ? dot : std::string::npos;
}

std::string path_append(std::string dir, std::string more) {
    while (!more.empty() && (more[0] == '\\' || more[0] == '/'))
        more.erase(0, 1);
    if (!dir.empty() && dir.back() != '\\' && dir.back() != '/' && !more.empty())
        dir += '\\';
    return dir + more;
}

uint32_t path_append_fn(const uint32_t *a, bool wide) {
    std::string r = path_append(get_str(a[0], wide), get_str(a[1], wide));
    if (r.size() >= kMaxPath)
        return 0;
    set_str(a[0], r, wide);
    return 1;
}
W32(PathAppendA) { return path_append_fn(a, false); }
W32(PathAppendW) { return path_append_fn(a, true); }

uint32_t path_combine_fn(const uint32_t *a, bool wide) {
    std::string more = get_str(a[2], wide);
    bool absolute = more.size() >= 2 && (more[1] == ':' || (more[0] == '\\' && more[1] == '\\'));
    std::string r = absolute ? more : path_append(get_str(a[1], wide), more);
    if (r.size() >= kMaxPath)
        return 0;
    set_str(a[0], r, wide);
    return a[0];
}
W32(PathCombineA) { return path_combine_fn(a, false); }
W32(PathCombineW) { return path_combine_fn(a, true); }

uint32_t path_remove_file_spec_fn(uint32_t p, bool wide) {
    std::string s = get_str(p, wide);
    size_t sep = s.find_last_of("\\/");
    std::string r = sep == std::string::npos ? std::string() : s.substr(0, sep == 2 && s[1] == ':' ? 3 : sep);
    set_str(p, r, wide);
    return r != s;
}
W32(PathRemoveFileSpecA) { return path_remove_file_spec_fn(a[0], false); }
W32(PathRemoveFileSpecW) { return path_remove_file_spec_fn(a[0], true); }

uint32_t path_rename_extension_fn(const uint32_t *a, bool wide) {
    std::string s = get_str(a[0], wide);
    size_t dot = extension_at(s);
    std::string r = (dot == std::string::npos ? s : s.substr(0, dot)) + get_str(a[1], wide);
    if (r.size() >= kMaxPath)
        return 0;
    set_str(a[0], r, wide);
    return 1;
}
W32(PathRenameExtensionA) { return path_rename_extension_fn(a, false); }
W32(PathRenameExtensionW) { return path_rename_extension_fn(a, true); }

W32(PathFindFileNameW) {
    uint32_t name = a[0];
    for (uint32_t p = a[0]; uint16_t ch = rd16(p); p += 2)
        if ((ch == '\\' || ch == '/' || ch == ':') && rd16(p + 2))
            name = p + 2;
    return name;
}
W32(PathIsRelativeA) {
    const char *p = cstr(a[0]);
    return !p || !(p[0] == '\\' || (p[0] && p[1] == ':'));
}
W32(SHSetValueA) { return 0; } // settings are not persisted

W32(StrStrIA) {
    if (!a[0] || !a[1])
        return 0;
    std::string h = lower(cstr(a[0])), n = lower(cstr(a[1]));
    size_t at = h.find(n);
    return at == std::string::npos ? 0 : a[0] + uint32_t(at);
}

// --- shell32 ----------------------------------------------------------------------------------------

// Special folders under the stand-in C: drive; the documents folder matches the registry's Personal value.
uint32_t folder_path(uint32_t csidl, uint32_t out, bool wide) {
    std::string p;
    switch (csidl & 0xFF) {
    case 0x05: p = "C:\\My Documents"; break;                            // CSIDL_PERSONAL
    case 0x1A: case 0x1C: case 0x23: p = "C:\\Application Data"; break; // CSIDL_(LOCAL_|COMMON_)APPDATA
    case 0x24: p = "C:\\WINDOWS"; break;                                 // CSIDL_WINDOWS
    case 0x25: p = "C:\\WINDOWS\\system32"; break;                     // CSIDL_SYSTEM
    default: return 0x80070057;                                          // E_INVALIDARG
    }
    set_str(out, p, wide);
    return 0;
}
W32(SHGetFolderPathA) { return folder_path(a[1], a[4], false); }
W32(SHGetFolderPathW) { return folder_path(a[1], a[4], true); }

// One LocalAlloc block: the argv pointers, then the strings. Quotes group, \" is a literal quote.
W32(CommandLineToArgvW) {
    std::string cmd = get_wstr(a[0]);
    std::vector<std::string> args;
    size_t i = 0;
    while (i < cmd.size()) {
        while (i < cmd.size() && (cmd[i] == ' ' || cmd[i] == '\t'))
            i++;
        if (i == cmd.size())
            break;
        std::string arg;
        bool quoted = false;
        for (; i < cmd.size() && (quoted || (cmd[i] != ' ' && cmd[i] != '\t')); i++) {
            if (cmd[i] == '\\' && i + 1 < cmd.size() && cmd[i + 1] == '"')
                arg += cmd[++i];
            else if (cmd[i] == '"')
                quoted = !quoted;
            else
                arg += cmd[i];
        }
        args.push_back(arg);
    }
    uint32_t size = 4 * uint32_t(args.size() + 1);
    for (auto &s : args)
        size += 2 * uint32_t(s.size() + 1);
    uint32_t block = heap_alloc(size, true), str = block + 4 * uint32_t(args.size() + 1);
    for (size_t k = 0; k < args.size(); k++) {
        wr32(block + 4 * uint32_t(k), str);
        put_wstr(str, uint32_t(args[k].size() + 1), args[k]);
        str += 2 * uint32_t(args[k].size() + 1);
    }
    wr32(a[1], uint32_t(args.size()));
    return block;
}

W32(msvcrt_atoi) { return uint32_t(std::atoi(cstr(a[0]))); }
// CRT startup of MinGW DLLs: static initializers, atexit registration (never run) and memory basics.
W32(msvcrt_initterm) {
    for (uint32_t p = a[0]; p < a[1]; p += 4)
        if (uint32_t fn = rd32(p))
            call_guest(c, fn, {});
    return 0;
}
W32(msvcrt_onexit) { return a[0]; }
W32(msvcrt_lock) { return 0; }
W32(msvcrt_errno) {
    static uint32_t err = heap_alloc(4, true);
    return err;
}
W32(msvcrt_getenv) { return 0; }
W32(msvcrt_malloc) { return heap_alloc(a[0], false); }
W32(msvcrt_calloc) { return heap_alloc(a[0] * a[1], true); }
W32(msvcrt_free) {
    if (a[0])
        heap_free(a[0]);
    return 0;
}
W32(msvcrt_memcpy) {
    std::memmove(ptr(a[0]), ptr(a[1]), a[2]);
    return a[0];
}
W32(msvcrt_memset) {
    std::memset(ptr(a[0]), int(a[1]), a[2]);
    return a[0];
}
W32(msvcrt_memchr) {
    auto *p = static_cast<const uint8_t *>(std::memchr(ptr(a[0]), int(a[1]), a[2]));
    return p ? uint32_t(p - ptr(0)) : 0;
}
W32(msvcrt_strlen) { return uint32_t(std::strlen(cstr(a[0]))); }
W32(msvcrt_strchr) {
    const char *p = std::strchr(cstr(a[0]), int(a[1]));
    return p ? uint32_t(p - cstr(a[0])) + a[0] : 0;
}
W32(msvcrt_strncmp) { return uint32_t(std::strncmp(cstr(a[0]), cstr(a[1]), a[2])); }
W32(msvcrt_wcslen) {
    uint32_t n = 0;
    while (rd16(a[0] + 2 * n))
        n++;
    return n;
}
W32(InitCommonControls) { return 0; }
W32(mixerOpen) { return 6; }      // MMSYSERR_NODRIVER
W32(acmStreamSize) { return 5; }  // MMSYSERR_INVALHANDLE: no ACM codecs

const HleDef kDefs[] = {
    {"advapi32.dll", "RegOpenKeyExA", RegOpenKeyExA, 5},
    {"advapi32.dll", "RegOpenKeyA", RegOpenKeyA, 3},
    {"advapi32.dll", "RegCreateKeyExA", RegCreateKeyExA, 9},
    {"advapi32.dll", "RegCloseKey", RegCloseKey, 1},
    {"advapi32.dll", "RegQueryValueExA", RegQueryValueExA, 6},
    {"advapi32.dll", "RegSetValueExA", RegSetValueExA, 6},
    {"advapi32.dll", "SystemFunction036", SystemFunction036, 2},
    {"winmm.dll", "timeGetTime", timeGetTime, 0},
    {"winmm.dll", "timeBeginPeriod", timeBeginPeriod, 1},
    {"winmm.dll", "timeEndPeriod", timeEndPeriod, 1},
    {"winmm.dll", "timeGetDevCaps", timeGetDevCaps, 2},
    {"gdi32.dll", "DeleteObject", DeleteObject, 1},
    {"gdi32.dll", "GetStockObject", GetStockObject, 1},
    {"ole32.dll", "CoInitialize", CoInitialize, 1},
    {"ole32.dll", "CoUninitialize", CoUninitialize, 0},
    {"ole32.dll", "CoCreateInstance", CoCreateInstance, 5},
    {"shlwapi.dll", "PathAppendA", PathAppendA, 2},
    {"shlwapi.dll", "PathAppendW", PathAppendW, 2},
    {"shlwapi.dll", "PathCombineA", PathCombineA, 3},
    {"shlwapi.dll", "PathCombineW", PathCombineW, 3},
    {"shlwapi.dll", "PathRemoveFileSpecA", PathRemoveFileSpecA, 1},
    {"shlwapi.dll", "PathRemoveFileSpecW", PathRemoveFileSpecW, 1},
    {"shlwapi.dll", "PathRenameExtensionA", PathRenameExtensionA, 2},
    {"shlwapi.dll", "PathRenameExtensionW", PathRenameExtensionW, 2},
    {"shlwapi.dll", "StrStrIA", StrStrIA, 2},
    {"shlwapi.dll", "PathFindFileNameW", PathFindFileNameW, 1},
    {"shlwapi.dll", "PathIsRelativeA", PathIsRelativeA, 1},
    {"shlwapi.dll", "SHSetValueA", SHSetValueA, 6},
    {"msvcrt.dll", "atoi", msvcrt_atoi, kCdecl},
    {"msvcrt.dll", "_initterm", msvcrt_initterm, kCdecl},
    {"msvcrt.dll", "_onexit", msvcrt_onexit, kCdecl},
    {"msvcrt.dll", "__dllonexit", msvcrt_onexit, kCdecl},
    {"msvcrt.dll", "_lock", msvcrt_lock, kCdecl},
    {"msvcrt.dll", "_unlock", msvcrt_lock, kCdecl},
    {"msvcrt.dll", "_errno", msvcrt_errno, kCdecl},
    {"msvcrt.dll", "getenv", msvcrt_getenv, kCdecl},
    {"msvcrt.dll", "malloc", msvcrt_malloc, kCdecl},
    {"msvcrt.dll", "calloc", msvcrt_calloc, kCdecl},
    {"msvcrt.dll", "free", msvcrt_free, kCdecl},
    {"msvcrt.dll", "memcpy", msvcrt_memcpy, kCdecl},
    {"msvcrt.dll", "memset", msvcrt_memset, kCdecl},
    {"msvcrt.dll", "memchr", msvcrt_memchr, kCdecl},
    {"msvcrt.dll", "strlen", msvcrt_strlen, kCdecl},
    {"msvcrt.dll", "strchr", msvcrt_strchr, kCdecl},
    {"msvcrt.dll", "strncmp", msvcrt_strncmp, kCdecl},
    {"msvcrt.dll", "wcslen", msvcrt_wcslen, kCdecl},
    {"winmm.dll", "mixerOpen", mixerOpen, 5},
    {"comctl32.dll", "#17", InitCommonControls, 0},
    {"msacm32.dll", "acmStreamSize", acmStreamSize, 4},
    {"shell32.dll", "SHGetFolderPathA", SHGetFolderPathA, 5},
    {"shell32.dll", "SHGetFolderPathW", SHGetFolderPathW, 5},
    {"shell32.dll", "CommandLineToArgvW", CommandLineToArgvW, 2},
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
