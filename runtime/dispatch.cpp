#include "dispatch.h"

#include "hle.h"
#include "interp.h"
#include "jit.h"
#include "mem.h"
#include "modules.h"

#include <mach/mach_time.h>
#include <signal.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace rt {

RunOptions g_run;

namespace {

thread_local int t_raised = -1;
thread_local uint32_t t_block = 0;
thread_local const Ctx *t_ctx;
// Per-thread step counters: each has one writer, so counting needs no atomic read-modify-write.
struct alignas(64) Counters {
    std::atomic<uint64_t> blocks{0}, interp{0}, hle{0};
};
constexpr int kMaxCounters = 64;
Counters g_counters[kMaxCounters];
std::atomic<int> g_ncounters{0};
thread_local Counters *t_counters;

void bump(std::atomic<uint64_t> Counters::*field) {
    if (!t_counters)
        t_counters = &g_counters[std::min(g_ncounters++, kMaxCounters - 1)];
    auto &v = t_counters->*field;
    v.store(v.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
}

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
        n = std::snprintf(buf, sizeof(buf), "signal %d: guest access to %08x in block %08x (in %s)\n", sig,
                          uint32_t(a - base), t_block, hle_current() ? hle_current() : "guest code");
    else
        n = std::snprintf(buf, sizeof(buf), "signal %d: host fault at %p in block %08x (in %s)\n", sig, si->si_addr,
                          t_block, hle_current() ? hle_current() : "guest code");
    write(2, buf, size_t(n));
    if (t_ctx) {
        const Ctx &c = *t_ctx;
        n = std::snprintf(buf, sizeof(buf), "  eax=%08x ecx=%08x edx=%08x ebx=%08x esp=%08x ebp=%08x esi=%08x edi=%08x fs=%08x\n",
                          c.gpr[0], c.gpr[1], c.gpr[2], c.gpr[3], c.gpr[4], c.gpr[5], c.gpr[6], c.gpr[7], c.fs_base);
        write(2, buf, size_t(n));
        auto rd = [&](uint32_t g) { return g < kGuestSpan - 4 ? *reinterpret_cast<uint32_t *>(g_mem + g) : 0u; };
        n = std::snprintf(buf, sizeof(buf), "  [ecx+20]=%08x stack: %08x %08x %08x %08x %08x %08x %08x %08x\n",
                          rd(c.gpr[1] + 0x20), rd(c.gpr[4]), rd(c.gpr[4] + 4), rd(c.gpr[4] + 8), rd(c.gpr[4] + 12),
                          rd(c.gpr[4] + 16), rd(c.gpr[4] + 20), rd(c.gpr[4] + 24), rd(c.gpr[4] + 28));
        write(2, buf, size_t(n));
    }
    _exit(5);
}

int run_block(Ctx &c, GuestFn f) {
    t_raised = -1;
    f(&c, g_mem);
    return t_raised;
}

// GTARUN_VERIFY=N: the first N runs of each block also execute in Unicorn, from the same state, and any
// difference in registers, x87 state or the memory Unicorn wrote is reported once per block.
const int g_verify = [] {
    const char *e = getenv("GTARUN_VERIFY");
    return e ? std::atoi(e) : 0;
}();
std::mutex g_verify_m;
std::unordered_map<uint32_t, int> g_verify_runs;

bool verify_due(uint32_t eip) {
    std::lock_guard<std::mutex> l(g_verify_m);
    return g_verify_runs[eip]++ < g_verify;
}

void verify_report(uint32_t eip, const Ctx &in, const Ctx &u, const Ctx &j, const std::vector<WriteRec> &log,
                   const std::vector<WriteRec> &after) {
    static const char *names[8] = {"eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"};
    std::string d;
    char b[128];
    auto add = [&](const char *fmt, auto... v) {
        std::snprintf(b, sizeof(b), fmt, v...);
        d += b;
    };
    for (int i = 0; i < 8; i++)
        if (u.gpr[i] != j.gpr[i])
            add(" %s=%08x/%08x", names[i], u.gpr[i], j.gpr[i]);
    if (u.eip != j.eip)
        add(" eip=%08x/%08x", u.eip, j.eip);
    constexpr uint32_t kFlags = 0xCC5; // CF PF ZF SF DF OF
    if ((u.eflags ^ j.eflags) & kFlags)
        add(" flags=%03x/%03x", u.eflags & kFlags, j.eflags & kFlags);
    if (u.fpu_top != j.fpu_top || u.fpu_valid != j.fpu_valid)
        add(" fpu top=%u/%u valid=%02x/%02x", u.fpu_top, j.fpu_top, u.fpu_valid, j.fpu_valid);
    if ((u.fpu_sw ^ j.fpu_sw) & 0x4700)
        add(" fsw=%04x/%04x", u.fpu_sw & 0x4700, j.fpu_sw & 0x4700);
    for (int i = 0; i < 8; i++) {
        double x = u.st[i], y = j.st[i];
        bool same = x == y || (std::isnan(x) && std::isnan(y)) ||
                    std::fabs(x - y) <= 1e-12 * std::max(std::fabs(x), std::fabs(y));
        if ((u.fpu_valid & j.fpu_valid & (1 << i)) && !same)
            add(" st%d=%.17g/%.17g", i, x, y);
    }
    for (size_t i = 0; i < log.size(); i++) {
        uint32_t n = std::min<uint32_t>(log[i].size, 16);
        if (std::memcmp(ptr(log[i].addr), after[i].old, n) == 0)
            continue;
        uint64_t x = 0, y = 0;
        std::memcpy(&x, after[i].old, std::min<uint32_t>(n, 8));
        std::memcpy(&y, ptr(log[i].addr), std::min<uint32_t>(n, 8));
        add(" [%08x]:%u=%llx/%llx", log[i].addr, n, (unsigned long long)x, (unsigned long long)y);
    }
    if (d.empty())
        return;
    std::fprintf(stderr, "verify %08x (unicorn/jit):%s\n  at %08x, in: eax=%08x ecx=%08x edx=%08x ebx=%08x esp=%08x ebp=%08x "
                         "esi=%08x edi=%08x flags=%08x\n",
                 eip, d.c_str(), j.eip, in.gpr[0], in.gpr[1], in.gpr[2], in.gpr[3], in.gpr[4], in.gpr[5], in.gpr[6],
                 in.gpr[7], in.eflags);
}

// Indirect calls and jumps always leave a compiled block.
bool indirect(uint32_t eip) {
    const uint8_t *p = ptr(eip);
    unsigned ext = (p[1] >> 3) & 7;
    return p[0] == 0xFF && ext >= 2 && ext <= 5;
}

// Runs the block in Unicorn while logging its writes, undoes them, then runs the compiled block.
int verify_block(Ctx &c, GuestFn f) {
    uint32_t start = c.eip;
    // Blocks loaded from the cache file were not tracked.
    if (jit_block_has(start, start) != 1)
        return run_block(c, f);
    Ctx in = c, u = c;
    std::vector<WriteRec> log;
    interp_record_writes(&log);
    int uvec = -1;
    // Return addresses of the calls the block followed into callees.
    std::vector<uint32_t> rets;
    // Unicorn's state after each step and the writes logged by then.
    std::vector<std::pair<Ctx, size_t>> hist;
    for (int n = 0; n < 1 << 20; n++) {
        uint32_t pre = u.eip;
        uint8_t op = *ptr(pre);
        bool leaves = indirect(pre);
        uvec = interp_step(u);
        if (hist.size() < 1 << 16)
            hist.push_back({u, log.size()});
        // The block runs until it reaches an instruction it did not lift, takes an indirect jump or call,
        // or returns other than to a call it followed; a rep instruction repeating stays.
        if (uvec >= 0 || leaves || (u.eip != pre && jit_block_has(start, u.eip) != 1))
            break;
        if (op == 0xE8)
            rets.push_back(pre + 5);
        if (op == 0xC3 || op == 0xC2) {
            if (rets.empty() || rets.back() != u.eip)
                break;
            rets.pop_back();
        }
    }
    interp_record_writes(nullptr);
    std::vector<WriteRec> after = log;
    for (auto &r : after)
        std::memcpy(r.old, ptr(r.addr), std::min<uint32_t>(r.size, 16));
    for (auto it = log.rbegin(); it != log.rend(); ++it)
        std::memcpy(ptr(it->addr), it->old, std::min<uint32_t>(it->size, 16));
    c = in;
    int vec = run_block(c, f);
    if (uvec != vec)
        std::fprintf(stderr, "verify %08x: exception %d in unicorn, %d in jit\n", start, uvec, vec);
    else if (vec < 0) {
        // The block may leave earlier than Unicorn stopped (where it did not follow a call, or at a loop
        // back to its start): compare with the step it left at.
        for (auto &[h, nlog] : hist) {
            if (u.eip == c.eip || h.eip != c.eip || std::memcmp(h.gpr, c.gpr, sizeof(c.gpr)))
                continue;
            u = h;
            // Memory then: the final values with the later writes undone, last first.
            for (size_t i = 0; i < nlog; i++)
                for (size_t j = log.size(); j-- > nlog;)
                    for (uint32_t b = 0; b < std::min<uint32_t>(log[j].size, 16); b++) {
                        uint32_t off = log[j].addr + b - log[i].addr;
                        if (off < std::min<uint32_t>(log[i].size, 16))
                            after[i].old[off] = log[j].old[b];
                    }
            log.resize(nlog);
            after.resize(nlog);
            break;
        }
        verify_report(start, in, u, c, log, after);
    }
    return vec;
}

// One guest step: a block, an HLE call or an interpreted instruction.
void step(Ctx &c) {
    if (hle_is_thunk(c.eip)) {
        bump(&Counters::hle);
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
    t_ctx = &c;
    if (g_run.trace)
        std::fprintf(stderr, "block %08x\n", c.eip);
    GuestFn f = g_run.interp_only ? nullptr : jit_block(c.eip);
    int vec;
    if (f) {
        bump(&Counters::blocks);
        vec = g_verify && verify_due(c.eip) ? verify_block(c, f) : run_block(c, f);
    } else {
        bump(&Counters::interp);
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
    if (g_verify)
        jit_track_insns();
    if (g_verify || g_run.trace || g_run.stop_at)
        jit_no_link();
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

DispatchStats dispatch_stats() {
    DispatchStats d;
    for (int i = 0; i < std::min(g_ncounters.load(), kMaxCounters); i++) {
        d.blocks += g_counters[i].blocks.load(std::memory_order_relaxed);
        d.interp += g_counters[i].interp.load(std::memory_order_relaxed);
        d.hle += g_counters[i].hle.load(std::memory_order_relaxed);
    }
    return d;
}

} // namespace rt
