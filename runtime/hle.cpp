#include "hle.h"

#include "mem.h"

#include <cstdio>
#include <cstdlib>
#include <map>
#include <deque>
#include <mutex>
#include <set>
#include <vector>

namespace rt {

namespace {

constexpr uint32_t kThunkSize = 16;
// kHleBase itself is reserved for the dispatcher's sentinel.
constexpr uint32_t kFirstThunk = kHleBase + 0x100;

struct Thunk {
    std::string name; // dll!function
    HleFn fn;
    int nargs;
};

std::mutex g_lock;
std::map<std::string, HleDef> g_defs; // "dll!name"
std::map<std::string, uint32_t> g_by_name;
std::deque<Thunk> g_thunks; // references stay valid as thunks are added
thread_local const char *t_current;

uint32_t make_thunk(const std::string &key, HleFn fn, int nargs) {
    uint32_t addr = kFirstThunk + uint32_t(g_thunks.size()) * kThunkSize;
    g_thunks.push_back({key, fn, nargs});
    // Code that inspects import targets sees int3.
    std::memset(ptr(addr), 0xCC, kThunkSize);
    return addr;
}

} // namespace

std::string lower(std::string s) {
    for (auto &ch : s)
        ch = char(std::tolower((unsigned char)ch));
    return s;
}

void hle_register(const HleDef *defs, size_t n) {
    std::lock_guard<std::mutex> l(g_lock);
    for (size_t i = 0; i < n; i++)
        g_defs[std::string(defs[i].dll) + "!" + defs[i].name] = defs[i];
}

uint32_t hle_thunk(const std::string &dll, const std::string &name) {
    std::string key = lower(dll) + "!" + name;
    std::lock_guard<std::mutex> l(g_lock);
    auto it = g_by_name.find(key);
    if (it != g_by_name.end())
        return it->second;
    auto d = g_defs.find(key);
    uint32_t a = d != g_defs.end() ? make_thunk(key, d->second.fn, d->second.nargs) : make_thunk(key, nullptr, 0);
    g_by_name[key] = a;
    return a;
}

bool hle_has(const std::string &dll, const std::string &name) {
    std::lock_guard<std::mutex> l(g_lock);
    return g_defs.count(lower(dll) + "!" + name) != 0;
}

uint32_t hle_thunk_ordinal(const std::string &dll, uint16_t ordinal) {
    return hle_thunk(dll, "#" + std::to_string(ordinal));
}

uint32_t hle_thunk_fn(const char *name, HleFn fn, int nargs) {
    std::lock_guard<std::mutex> l(g_lock);
    return make_thunk(name, fn, nargs);
}

bool hle_is_native_dll(const std::string &dll) {
    static const std::set<std::string> native = {
        "kernel32.dll", "ntdll.dll", "user32.dll", "gdi32.dll", "advapi32.dll", "winmm.dll", "ws2_32.dll",
        "wsock32.dll",  "ole32.dll", "oleaut32.dll", "shell32.dll", "shlwapi.dll", "version.dll", "d3d9.dll",
        "dinput8.dll", "dsound.dll", "imm32.dll",  "comctl32.dll", "comdlg32.dll", "d3dx9_25.dll",
        "ddraw.dll",   "d3d8.dll",  "dpnhpast.dll", "msvcrt.dll", "msacm32.dll", "psapi.dll",
        "xinput1_3.dll", "xinput1_4.dll", "xinput9_1_0.dll",
    };
    return native.count(lower(dll)) != 0;
}

void hle_call(Ctx &c) {
    uint32_t idx = (c.eip - kFirstThunk) / kThunkSize;
    const Thunk *tp;
    {
        std::lock_guard<std::mutex> l(g_lock);
        if (c.eip < kFirstThunk || idx >= g_thunks.size()) {
            std::fprintf(stderr, "hle: jump to bad thunk address %08x\n", c.eip);
            std::abort();
        }
        tp = &g_thunks[idx];
    }
    const Thunk &t = *tp;
    uint32_t esp = c.gpr[R_ESP];
    uint32_t ret = rd32(esp);
    if (!t.fn) {
        std::fprintf(stderr, "hle: unimplemented %s called from %08x\n", t.name.c_str(), ret);
        std::fflush(nullptr);
        std::quick_exit(3);
    }
    const auto *args = reinterpret_cast<const uint32_t *>(ptr(esp + 4));
    // The handler may move eip itself (e.g. to enter guest code); then it owns the stack too.
    c.eip = 0;
    const char *outer = t_current;
    t_current = t.name.c_str();
    uint32_t r = t.fn(c, args);
    t_current = outer;
    if (c.eip)
        return;
    c.gpr[R_EAX] = r;
    c.gpr[R_ESP] = esp + 4 + (t.nargs > 0 ? 4 * uint32_t(t.nargs) : 0);
    c.eip = ret;
}

const char *hle_current() { return t_current; }

} // namespace rt
