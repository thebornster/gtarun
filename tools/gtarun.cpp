// Runs a guest PE image: the test programs and the game.
#include "discover.h"
#include "dispatch.h"
#include "jit.h"
#include "mem.h"
#include "modules.h"
#include "thread.h"
#include "vfs.h"
#include "win32.h"

#include <mach-o/dyld.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>

using namespace rt;

// Compiles a guest module's code in the background, ahead of its first use.
static void precompile_module(const Module &m) {
    if (m.native)
        return;
    std::vector<uint32_t> exports;
    for (auto &[name, addr] : m.exports)
        exports.push_back(addr);
    for (auto &[ord, addr] : m.ordinals)
        exports.push_back(addr);
    std::thread([base = m.base, entry = m.entry, exports] {
        Discovered code = discover_code(base, entry, exports);
        jit_precompile(std::move(code.blocks));
        jit_precompile_functions(std::move(code.functions));
    }).detach();
}

static void print_stats() {
    auto d = dispatch_stats();
    auto j = jit_stats();
    std::fprintf(stderr, "blocks run %llu, interpreted %llu, hle %llu | compiled %llu blocks (%llu insns) in %.1f ms, "
                         "%llu interp sites, %llu cached, %llu hot (%.1f ms in background), %llu precompiled, %llu optimized ahead\n",
                 (unsigned long long)d.blocks, (unsigned long long)d.interp, (unsigned long long)d.hle,
                 (unsigned long long)j.blocks, (unsigned long long)j.insns, j.compile_ms,
                 (unsigned long long)j.interp_sites, (unsigned long long)j.cached, (unsigned long long)j.hot,
                 j.hot_ms, (unsigned long long)j.precompiled, (unsigned long long)j.optimized);
}

static int usage() {
    std::fprintf(stderr, "usage: gtarun [--interp] [--trace] [--stats] [--no-cache] [--stop-at hex] <image.exe>\n");
    return 2;
}

// DXVK opens libvulkan and libSDL3 by bare name, which dyld resolves only through the fallback path it
// reads at launch, so set it and start over once.
static void ensure_library_path(char **argv) {
    if (getenv("DYLD_FALLBACK_LIBRARY_PATH"))
        return;
    setenv("DYLD_FALLBACK_LIBRARY_PATH", "/opt/homebrew/lib:/usr/local/lib:/usr/lib", 1);
    char self[4096];
    uint32_t n = sizeof(self);
    if (_NSGetExecutablePath(self, &n) == 0)
        execv(self, argv);
}

int main(int argc, char **argv) {
    ensure_library_path(argv);
    std::string exe;
    bool stats = false, cache = true;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--interp")
            g_run.interp_only = true;
        else if (a == "--trace")
            g_run.trace = true;
        else if (a == "--stats")
            stats = true;
        else if (a == "--no-cache")
            cache = false;
        else if (a == "--stop-at" && i + 1 < argc)
            g_run.stop_at = uint32_t(std::strtoul(argv[++i], nullptr, 16));
        else if (a[0] == '-' || !exe.empty())
            return usage();
        else
            exe = a;
    }
    if (exe.empty())
        return usage();
    if (stats)
        std::at_quick_exit(print_stats);

    namespace fs = std::filesystem;
    std::string dir = fs::absolute(exe).parent_path().string();
    mem_init();
    dispatch_init();
    if (cache && !g_run.interp_only)
        jit_open_cache(fs::absolute(exe).string() + ".jitcache");
    w32::register_kernel32();
    w32::register_user32();
    w32::register_misc();
    w32::register_ddraw();
    w32::register_dsound();
    w32::register_dinput8();
    w32::register_xinput();
    w32::register_d3d9();
    w32::vfs_init(dir, (fs::path(dir).parent_path() / "drive_c").string());
    set_search_dirs({dir});

    Module *m = load_exe(exe);
    if (!m)
        return 1;
    process_init(m->base);
    GuestThread *main_thread = thread_adopt(1 << 20);
    w32::kernel32_init(m->base, std::string(w32::kGameDirWin) + "\\" + fs::path(exe).filename().string());
    bool precompile = cache && !g_run.interp_only;
    set_dll_init([precompile](Module &d) {
        if (precompile)
            precompile_module(d);
        for (uint32_t cb : d.tls_callbacks)
            call_guest(thread_current()->ctx, cb, {d.base, 1, 0});
        call_guest(thread_current()->ctx, d.entry, {d.base, 1, 0});
    });
    if (precompile)
        precompile_module(*m);
    run_dll_inits();

    uint32_t r = call_guest(main_thread->ctx, m->entry, {});
    std::printf("eax=%08x\n", r);
    // Skip static destructors: the background compiler may still be running.
    std::fflush(nullptr);
    std::quick_exit(0);
}
