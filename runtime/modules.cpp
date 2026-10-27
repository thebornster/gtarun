#include "modules.h"

#include "hle.h"
#include "mem.h"
#include "pe.h"
#include "thread.h"

#include <cstdio>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>

namespace rt {

namespace {

std::recursive_mutex g_lock;
std::vector<std::unique_ptr<Module>> g_modules;
std::vector<std::string> g_dirs;
std::function<void(Module &)> g_dll_init;
std::deque<Module *> g_pending_init;

std::string base_name(const std::string &p) {
    auto s = p.find_last_of("/\\");
    return s == std::string::npos ? p : p.substr(s + 1);
}

std::string with_ext(std::string n) {
    n = lower(base_name(n));
    if (n.find('.') == std::string::npos)
        n += ".dll";
    return n;
}

// Case-insensitive lookup of a file in the search directories.
std::string find_file(const std::string &name) {
    namespace fs = std::filesystem;
    for (auto &d : g_dirs) {
        std::error_code ec;
        for (auto &e : fs::directory_iterator(d, ec))
            if (lower(e.path().filename().string()) == name)
                return e.path().string();
    }
    return {};
}

void parse_exports(Module &m) {
    uint32_t hdr = m.base + rd32(m.base + 0x3C);
    uint32_t dir_rva = rd32(hdr + 0x78), dir_size = rd32(hdr + 0x7C);
    if (!dir_rva)
        return;
    uint32_t d = m.base + dir_rva;
    uint32_t ord_base = rd32(d + 0x10), nfuncs = rd32(d + 0x14), nnames = rd32(d + 0x18);
    uint32_t funcs = m.base + rd32(d + 0x1C), names = m.base + rd32(d + 0x20), ords = m.base + rd32(d + 0x24);
    for (uint32_t i = 0; i < nfuncs; i++) {
        uint32_t rva = rd32(funcs + 4 * i);
        if (!rva)
            continue;
        if (rva >= dir_rva && rva < dir_rva + dir_size)
            std::fprintf(stderr, "loader: %s: forwarded export #%u ignored\n", m.name.c_str(), ord_base + i);
        m.ordinals[uint16_t(ord_base + i)] = m.base + rva;
    }
    for (uint32_t i = 0; i < nnames; i++) {
        uint16_t idx = rd16(ords + 2 * i);
        uint32_t rva = rd32(funcs + 4 * idx);
        m.exports[cstr(m.base + rd32(names + 4 * i))] = m.base + rva;
    }
}

void relocate(const recomp::PeImage &pe, uint32_t base) {
    int64_t delta = int64_t(base) - pe.image_base();
    auto dir = pe.dir(recomp::DIR_RELOC);
    for (uint32_t off = 0; off + 8 <= dir.size;) {
        uint32_t page = rd32(base + dir.rva + off), block = rd32(base + dir.rva + off + 4);
        if (block < 8)
            break;
        for (uint32_t i = 8; i < block; i += 2) {
            uint16_t e = rd16(base + dir.rva + off + i);
            if ((e >> 12) == 3) {
                uint32_t a = base + page + (e & 0xFFF);
                wr32(a, uint32_t(rd32(a) + delta));
            }
        }
        off += block;
    }
}

uint32_t resolve_import(const std::string &dll, const recomp::Import &imp) {
    Module *dep = load_library(dll);
    if (!dep) {
        std::fprintf(stderr, "loader: missing %s; %s calls will stop\n", dll.c_str(), imp.name.c_str());
        return imp.name.empty() ? hle_thunk_ordinal(dll, imp.ordinal) : hle_thunk(dll, imp.name);
    }
    uint32_t a = imp.name.empty() ? get_proc_ordinal(*dep, imp.ordinal) : get_proc(*dep, imp.name);
    if (!a)
        std::fprintf(stderr, "loader: %s!%s not found\n", dll.c_str(), imp.name.c_str());
    return a;
}

Module *map_image(const std::string &path, bool expect_dll) {
    std::string err;
    auto pe = recomp::PeImage::load(path, &err);
    if (!pe) {
        std::fprintf(stderr, "loader: %s: %s\n", path.c_str(), err.c_str());
        return nullptr;
    }
    std::string name = lower(base_name(path));
    uint32_t base = vm_alloc(pe->image_base(), pe->size_of_image(), true, P_R | P_W | P_X, name.c_str());
    if (!base) {
        if (!pe->dir(recomp::DIR_RELOC).size) {
            std::fprintf(stderr, "loader: %s: preferred base %08x taken and no relocations\n", name.c_str(),
                         pe->image_base());
            return nullptr;
        }
        base = vm_alloc(0, pe->size_of_image(), true, P_R | P_W | P_X, name.c_str());
    }
    const auto &bytes = pe->bytes();
    uint32_t pe_off;
    std::memcpy(&pe_off, bytes.data() + 0x3C, 4);
    uint32_t size_of_headers;
    std::memcpy(&size_of_headers, bytes.data() + pe_off + 0x54, 4);
    std::memcpy(ptr(base), bytes.data(), std::min<size_t>(size_of_headers, bytes.size()));
    for (auto &s : pe->sections()) {
        uint32_t n = std::min(s.raw_size, s.vsize ? s.vsize : s.raw_size);
        if (s.raw_off + uint64_t(n) > bytes.size())
            n = uint32_t(bytes.size() - std::min<size_t>(bytes.size(), s.raw_off));
        std::memcpy(ptr(base + s.vaddr), bytes.data() + s.raw_off, n);
    }
    if (base != pe->image_base()) {
        relocate(*pe, base);
        wr32(base + pe_off + 0x34, base);
    }

    auto m = std::make_unique<Module>();
    m->name = name;
    m->path = path;
    m->base = base;
    m->size = pe->size_of_image();
    m->entry = pe->entry_rva() ? base + pe->entry_rva() : 0;
    m->dll = pe->is_dll();
    if (m->dll != expect_dll)
        std::fprintf(stderr, "loader: %s: unexpected image type\n", name.c_str());
    parse_exports(*m);
    if (auto tls = pe->dir(recomp::DIR_TLS); tls.rva) {
        // IMAGE_TLS_DIRECTORY32 holds addresses, already relocated.
        uint32_t d = base + tls.rva;
        uint32_t start = rd32(d), end = rd32(d + 4), index_addr = rd32(d + 8), callbacks = rd32(d + 12);
        int index = tls_add(start, end - start, rd32(d + 16));
        if (index < 0)
            std::fprintf(stderr, "loader: %s: no implicit TLS slot left\n", name.c_str());
        else if (index_addr)
            wr32(index_addr, uint32_t(index));
        for (uint32_t cb = callbacks; cb && rd32(cb); cb += 4)
            m->tls_callbacks.push_back(rd32(cb));
    }
    Module *raw = m.get();
    g_modules.push_back(std::move(m));

    for (auto &d : pe->imports())
        for (auto &imp : d.funcs)
            wr32(base + imp.iat_rva, resolve_import(lower(d.dll), imp));
    if (raw->dll)
        g_pending_init.push_back(raw);
    return raw;
}

// Native DLLs get a small image with valid MZ/PE headers so handle-based APIs and header walks work.
Module *native_stub(const std::string &name) {
    uint32_t base = vm_alloc(0, kGranule, true, P_R, name.c_str());
    wr16(base, 0x5A4D);
    wr32(base + 0x3C, 0x40);
    wr32(base + 0x40, 0x00004550);
    wr16(base + 0x44, 0x014C);
    wr16(base + 0x56, 0x2102);
    wr32(base + 0x40 + 0x34, base);
    wr32(base + 0x40 + 0x50, kGranule);
    auto m = std::make_unique<Module>();
    m->name = name;
    m->base = base;
    m->size = kGranule;
    m->dll = true;
    m->native = true;
    Module *raw = m.get();
    g_modules.push_back(std::move(m));
    return raw;
}

} // namespace

void set_search_dirs(std::vector<std::string> dirs) { g_dirs = std::move(dirs); }
void set_dll_init(std::function<void(Module &)> fn) { g_dll_init = std::move(fn); }

Module *find_module(const std::string &name) {
    std::lock_guard<std::recursive_mutex> l(g_lock);
    std::string n = with_ext(name);
    for (auto &m : g_modules)
        if (m->name == n)
            return m.get();
    return nullptr;
}

std::vector<Module *> all_modules() {
    std::lock_guard<std::recursive_mutex> l(g_lock);
    std::vector<Module *> r;
    for (auto &m : g_modules)
        r.push_back(m.get());
    return r;
}

Module *module_at(uint32_t addr) {
    std::lock_guard<std::recursive_mutex> l(g_lock);
    for (auto &m : g_modules)
        if (addr >= m->base && addr - m->base < m->size)
            return m.get();
    return nullptr;
}

Module *load_exe(const std::string &path) {
    std::lock_guard<std::recursive_mutex> l(g_lock);
    return map_image(path, false);
}

Module *load_library(const std::string &name) {
    std::lock_guard<std::recursive_mutex> l(g_lock);
    std::string n = with_ext(name);
    if (Module *m = find_module(n))
        return m;
    if (hle_is_native_dll(n))
        return native_stub(n);
    std::string path = find_file(n);
    if (path.empty())
        return nullptr;
    return map_image(path, true);
}

Module *load_library_at(const std::string &host_path) {
    std::lock_guard<std::recursive_mutex> l(g_lock);
    std::string n = with_ext(host_path);
    if (Module *m = find_module(n))
        return m;
    if (hle_is_native_dll(n))
        return native_stub(n);
    return map_image(host_path, true);
}

uint32_t get_proc(Module &m, const std::string &name) {
    if (m.native)
        return hle_thunk(m.name, name);
    auto it = m.exports.find(name);
    return it == m.exports.end() ? 0 : it->second;
}

uint32_t get_proc_ordinal(Module &m, uint16_t ordinal) {
    if (m.native)
        return hle_thunk_ordinal(m.name, ordinal);
    auto it = m.ordinals.find(ordinal);
    return it == m.ordinals.end() ? 0 : it->second;
}

void run_dll_inits() {
    while (true) {
        Module *m;
        {
            std::lock_guard<std::recursive_mutex> l(g_lock);
            if (g_pending_init.empty())
                return;
            // Dependencies were mapped (and queued) before the modules importing them.
            m = g_pending_init.front();
            g_pending_init.pop_front();
        }
        if (g_dll_init && m->entry)
            g_dll_init(*m);
    }
}

} // namespace rt
