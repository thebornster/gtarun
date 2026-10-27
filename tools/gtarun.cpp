// Runs a guest PE image: the test programs and the game.
#include "dispatch.h"
#include "jit.h"
#include "mem.h"
#include "modules.h"
#include "thread.h"
#include "vfs.h"
#include "win32.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>

using namespace rt;

static int usage() {
    std::fprintf(stderr, "usage: gtarun [--interp] [--trace] [--stats] [--stop-at hex] <image.exe>\n");
    return 2;
}

int main(int argc, char **argv) {
    std::string exe;
    bool stats = false;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--interp")
            g_run.interp_only = true;
        else if (a == "--trace")
            g_run.trace = true;
        else if (a == "--stats")
            stats = true;
        else if (a == "--stop-at" && i + 1 < argc)
            g_run.stop_at = uint32_t(std::strtoul(argv[++i], nullptr, 16));
        else if (a[0] == '-' || !exe.empty())
            return usage();
        else
            exe = a;
    }
    if (exe.empty())
        return usage();

    namespace fs = std::filesystem;
    std::string dir = fs::absolute(exe).parent_path().string();
    mem_init();
    dispatch_init();
    w32::register_kernel32();
    w32::register_user32();
    w32::register_misc();
    w32::register_ddraw();
    w32::register_dsound();
    w32::register_dinput8();
    w32::vfs_init(dir, (fs::path(dir).parent_path() / "drive_c").string());
    set_search_dirs({dir});

    Module *m = load_exe(exe);
    if (!m)
        return 1;
    process_init(m->base);
    GuestThread *main_thread = thread_adopt(1 << 20);
    w32::kernel32_init(m->base, std::string(w32::kGameDirWin) + "\\" + fs::path(exe).filename().string());
    set_dll_init([](Module &d) { call_guest(thread_current()->ctx, d.entry, {d.base, 1, 0}); });
    run_dll_inits();

    uint32_t r = call_guest(main_thread->ctx, m->entry, {});
    std::printf("eax=%08x\n", r);
    if (stats) {
        auto d = dispatch_stats();
        auto j = jit_stats();
        std::fprintf(stderr, "blocks run %llu, interpreted %llu, hle %llu | compiled %llu blocks (%llu insns) in %.1f ms, "
                             "%llu interp sites\n",
                     (unsigned long long)d.blocks, (unsigned long long)d.interp, (unsigned long long)d.hle,
                     (unsigned long long)j.blocks, (unsigned long long)j.insns, j.compile_ms,
                     (unsigned long long)j.interp_sites);
    }
    return 0;
}
