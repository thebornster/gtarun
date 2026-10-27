#include "jit.h"

#include "lift.h"
#include "mem.h"

#include <llvm/ExecutionEngine/Orc/LLJIT.h>
#include <llvm/ExecutionEngine/Orc/ThreadSafeModule.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/raw_ostream.h>

#include <chrono>
#include <cstdio>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>

extern "C" void recomp_raise(Ctx *, uint8_t *, uint32_t);
extern "C" void recomp_cpuid(uint32_t, uint32_t, uint32_t *);
extern "C" uint64_t recomp_rdtsc();

using namespace llvm;

namespace rt {

namespace {

constexpr int kMaxBlockInsns = 256;

std::unique_ptr<orc::LLJIT> g_jit;
std::shared_mutex g_cache_lock;
std::mutex g_compile_lock;
std::unordered_map<uint32_t, GuestFn> g_cache; // nullptr value: interpret
JitStats g_stats;

void optimize(Module &m) {
    LoopAnalysisManager lam;
    FunctionAnalysisManager fam;
    CGSCCAnalysisManager cgam;
    ModuleAnalysisManager mam;
    PassBuilder pb;
    pb.registerModuleAnalyses(mam);
    pb.registerCGSCCAnalyses(cgam);
    pb.registerFunctionAnalyses(fam);
    pb.registerLoopAnalyses(lam);
    pb.crossRegisterProxies(lam, fam, cgam, mam);
    pb.buildPerModuleDefaultPipeline(OptimizationLevel::O2).run(m, mam);
}

GuestFn compile(uint32_t eip) {
    auto t0 = std::chrono::steady_clock::now();
    auto llctx = std::make_unique<LLVMContext>();
    auto mod = std::make_unique<Module>("b", *llctx);
    char name[16];
    std::snprintf(name, sizeof(name), "b_%08x", eip);
    // Decode window: up to the HLE region, which holds no guest code.
    size_t avail = eip < kHleBase ? std::min<size_t>(kHleBase - eip, 16 * kMaxBlockInsns) : 0;
    auto res = recomp::lift_block(*mod, eip, ptr(eip), avail, name, kMaxBlockInsns);
    // Stop the block before the first unsupported instruction; the dispatcher interprets that one.
    if (!res.fn && res.insns > 0)
        res = recomp::lift_block(*mod, eip, ptr(eip), avail, name, res.insns);
    if (!res.fn)
        return nullptr;
    if (verifyModule(*mod, &errs())) {
        std::fprintf(stderr, "jit: invalid IR for block %08x\n", eip);
        std::abort();
    }
    optimize(*mod);
    cantFail(g_jit->addIRModule(orc::ThreadSafeModule(std::move(mod), orc::ThreadSafeContext(std::move(llctx)))));
    auto fn = cantFail(g_jit->lookup(name)).toPtr<GuestFn>();
    g_stats.blocks++;
    g_stats.insns += res.insns;
    g_stats.compile_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return fn;
}

} // namespace

void jit_init() {
    InitializeNativeTarget();
    InitializeNativeTargetAsmPrinter();
    g_jit = cantFail(orc::LLJITBuilder().create());
    auto flags = JITSymbolFlags::Exported | JITSymbolFlags::Callable;
    cantFail(g_jit->getMainJITDylib().define(orc::absoluteSymbols({
        {g_jit->mangleAndIntern("recomp_raise"), {orc::ExecutorAddr::fromPtr(&recomp_raise), flags}},
        {g_jit->mangleAndIntern("recomp_cpuid"), {orc::ExecutorAddr::fromPtr(&recomp_cpuid), flags}},
        {g_jit->mangleAndIntern("recomp_rdtsc"), {orc::ExecutorAddr::fromPtr(&recomp_rdtsc), flags}},
    })));
}

GuestFn jit_block(uint32_t eip) {
    {
        std::shared_lock<std::shared_mutex> l(g_cache_lock);
        auto it = g_cache.find(eip);
        if (it != g_cache.end())
            return it->second;
    }
    std::lock_guard<std::mutex> cl(g_compile_lock);
    {
        std::shared_lock<std::shared_mutex> l(g_cache_lock);
        auto it = g_cache.find(eip);
        if (it != g_cache.end())
            return it->second;
    }
    GuestFn fn = compile(eip);
    if (!fn)
        g_stats.interp_sites++;
    std::unique_lock<std::shared_mutex> l(g_cache_lock);
    g_cache[eip] = fn;
    return fn;
}

JitStats jit_stats() {
    std::lock_guard<std::mutex> cl(g_compile_lock);
    return g_stats;
}

} // namespace rt
