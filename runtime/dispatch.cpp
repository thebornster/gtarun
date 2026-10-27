#include "dispatch.h"

#include "hle.h"
#include "interp.h"
#include "jit.h"
#include "mem.h"
#include "modules.h"

#include <mach/mach_time.h>
#include <signal.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace rt {

RunOptions g_run;

namespace {

thread_local int t_raised = -1;
thread_local uint32_t t_block = 0;
std::atomic<uint64_t> g_blocks, g_interp, g_hle;

[[noreturn]] void guest_fault(const Ctx &c, int vec) {
    Module *m = module_at(c.eip);
    std::fprintf(stderr, "guest exception vector %d at %08x (%s+%x)\n", vec, c.eip, m ? m->name.c_str() : "?",
                 m ? c.eip - m->base : 0);
    std::fprintf(stderr, "  eax=%08x ecx=%08x edx=%08x ebx=%08x esp=%08x ebp=%08x esi=%08x edi=%08x\n", c.gpr[0],
                 c.gpr[1], c.gpr[2], c.gpr[3], c.gpr[4], c.gpr[5], c.gpr[6], c.gpr[7]);
    std::fflush(nullptr);
    std::quick_exit(4);
}

void on_signal(int sig, siginfo_t *si, void *) {
    auto a = reinterpret_cast<uintptr_t>(si->si_addr), base = reinterpret_cast<uintptr_t>(g_mem);
    char buf[160];
    int n;
    if (a >= base && a < base + kGuestSpan)
        n = std::snprintf(buf, sizeof(buf), "signal %d: guest access to %08x in block %08x\n", sig, uint32_t(a - base),
                          t_block);
    else
        n = std::snprintf(buf, sizeof(buf), "signal %d: host fault at %p in block %08x\n", sig, si->si_addr, t_block);
    write(2, buf, size_t(n));
    _exit(5);
}

// One guest step: a block, an HLE call or an interpreted instruction.
void step(Ctx &c) {
    if (hle_is_thunk(c.eip)) {
        g_hle++;
        hle_call(c);
        return;
    }
    if (c.eip < kGranule)
        guest_fault(c, 14);
    if (c.eip == g_run.stop_at) {
        auto d = dispatch_stats();
        std::fprintf(stderr, "reached stop address %08x (blocks %llu, interpreted %llu, hle %llu)\n", c.eip,
                     (unsigned long long)d.blocks, (unsigned long long)d.interp, (unsigned long long)d.hle);
        std::fflush(stdout);
        _exit(0);
    }
    t_block = c.eip;
    if (g_run.trace)
        std::fprintf(stderr, "block %08x\n", c.eip);
    GuestFn f = g_run.interp_only ? nullptr : jit_block(c.eip);
    int vec;
    if (f) {
        g_blocks++;
        t_raised = -1;
        f(&c, g_mem);
        vec = t_raised;
    } else {
        g_interp++;
        vec = interp_step(c);
    }
    if (vec >= 0)
        guest_fault(c, vec);
}

} // namespace

} // namespace rt

extern "C" void recomp_raise(Ctx *, uint8_t *, uint32_t vec) { rt::t_raised = int(vec); }

// The guest sees a plain x87-only Pentium Pro class CPU until SSE and MMX are lifted.
extern "C" void recomp_cpuid(uint32_t leaf, uint32_t, uint32_t *out) {
    std::memset(out, 0, 16);
    switch (leaf) {
    case 0:
        out[0] = 1;
        std::memcpy(&out[1], "Genu", 4);
        std::memcpy(&out[3], "ineI", 4);
        std::memcpy(&out[2], "ntel", 4);
        break;
    case 1:
        out[0] = 0x00000633;
        out[3] = (1u << 0) | (1u << 4) | (1u << 5) | (1u << 8) | (1u << 15); // FPU TSC MSR CX8 CMOV
        break;
    case 0x80000000: out[0] = 0x80000000; break;
    default: break;
    }
}

extern "C" uint64_t recomp_rdtsc() {
    static mach_timebase_info_data_t tb = [] {
        mach_timebase_info_data_t t;
        mach_timebase_info(&t);
        return t;
    }();
    // A nominal 2 GHz counter.
    return mach_absolute_time() * tb.numer / tb.denom * 2;
}

namespace rt {

void dispatch_init() {
    struct sigaction sa = {};
    sa.sa_sigaction = on_signal;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGBUS, &sa, nullptr);
    jit_init();
}

void run(Ctx &c) {
    while (c.eip != kSentinel)
        step(c);
}

uint32_t call_guest(Ctx &c, uint32_t fn, std::initializer_list<uint32_t> args) {
    uint32_t saved[8];
    std::memcpy(saved, c.gpr, sizeof(saved));
    uint32_t saved_eip = c.eip, saved_flags = c.eflags;
    uint32_t esp = c.gpr[R_ESP];
    for (auto it = args.end(); it != args.begin();) {
        --it;
        esp -= 4;
        wr32(esp, *it);
    }
    esp -= 4;
    wr32(esp, kSentinel);
    c.gpr[R_ESP] = esp;
    c.eip = fn;
    run(c);
    uint32_t r = c.gpr[R_EAX];
    std::memcpy(c.gpr, saved, sizeof(saved));
    c.eip = saved_eip;
    c.eflags = saved_flags;
    return r;
}

DispatchStats dispatch_stats() { return {g_blocks.load(), g_interp.load(), g_hle.load()}; }

} // namespace rt
