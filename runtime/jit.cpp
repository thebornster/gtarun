#include "jit.h"

#include "lift.h"
#include "mem.h"

#include <llvm/ExecutionEngine/Orc/JITTargetMachineBuilder.h>
#include <llvm/ExecutionEngine/Orc/LLJIT.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/MC/MCContext.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/Transforms/InstCombine/InstCombine.h>
#include <llvm/Transforms/Scalar/DeadStoreElimination.h>
#include <llvm/Transforms/Scalar/EarlyCSE.h>
#include <llvm/Transforms/Scalar/SROA.h>
#include <llvm/Transforms/Scalar/SimplifyCFG.h>

#include <pthread.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <unordered_map>
#include <vector>

extern "C" void recomp_raise(Ctx *, uint8_t *, uint32_t);
extern "C" void recomp_cpuid(uint32_t, uint32_t, uint32_t *);
extern "C" uint64_t recomp_rdtsc();

using namespace llvm;

namespace rt {

namespace {

constexpr int kMaxBlockInsns = 256;
// Executions after which a tier 1 block is recompiled with full optimization in the background.
constexpr uint32_t kHotThreshold = 1000;
constexpr size_t kBatch = 64;

// Tier 1 compiles on the executing thread with a light IR pipeline and fast instruction selection.
// Tier 2 recompiles hot blocks in batches on a worker thread with O2 at both IR and machine level.
struct Entry {
    std::atomic<GuestFn> fn{nullptr};
    std::atomic<uint32_t> hits{0};
    std::atomic<uint8_t> tier{0};
    uint32_t len = 0; // guest bytes covered
};

orc::LLJIT *g_jit; // leaked: the worker may still be using it during static destruction
std::unique_ptr<TargetMachine> g_tm_fast, g_tm_full;
std::shared_mutex g_cache_lock;
std::mutex g_compile_lock;
std::unordered_map<uint32_t, Entry> g_cache; // null fn with tier 0: interpret

// Per-thread direct-mapped front for g_cache, so running a known block takes no lock. Entries are never
// erased and unordered_map nodes do not move, so the pointers stay valid.
struct Slot {
    uint32_t eip;
    Entry *e;
};
constexpr uint32_t kSlots = 1 << 13;
thread_local Slot t_slots[kSlots];
Slot &slot(uint32_t eip) { return t_slots[(eip ^ (eip >> 13)) & (kSlots - 1)]; }
std::atomic<uint32_t> g_next_id{1};
JitStats g_stats;

std::atomic<bool> g_track{false};
std::mutex g_track_m;
std::unordered_map<uint32_t, std::vector<uint32_t>> g_insns; // sorted, per block

std::mutex g_q_m;
std::condition_variable g_q_cv;
std::deque<uint32_t> g_queue;

// --- persistent object cache ----------------------------------------------------------------------
//
// File: header {magic, version, cache key}, then records {kRecMagic, module id, n, obj size, n x CacheFn,
// object}. A block is reused only when the guest bytes it was lifted from still hash the same, so code
// patched by mods is recompiled. Records later in the file win.

constexpr uint32_t kFileMagic = 0x504D4352, kFileVersion = 1, kRecMagic = 0x43455242;

struct CacheFn {
    uint32_t eip, len;
    uint64_t hash;
    uint32_t tier, pad;
};

struct CachedObj {
    uint32_t id;
    const char *obj;
    uint32_t size;
    bool added = false;
};

struct CacheRef {
    uint32_t obj;
    CacheFn fn;
};

std::mutex g_file_m;
FILE *g_file;
std::vector<char> g_file_data;
std::vector<CachedObj> g_objs;
std::deque<SmallVector<char, 0>> g_owned_objs; // precompiled objects not in g_file_data
std::unordered_map<uint32_t, CacheRef> g_index;

uint64_t bytes_hash(const uint8_t *p, uint32_t len) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (uint32_t i = 0; i < len; i++)
        h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

uint64_t code_hash(uint32_t eip, uint32_t len) { return bytes_hash(ptr(eip), len); }

// Hash of the lifter and JIT sources (see CMakeLists.txt): rebuilds that leave them alone keep the cache.
void cache_key(uint8_t out[16]) {
    const char *key = JIT_CACHE_KEY;
    for (int i = 0; i < 16; i++)
        out[i] = uint8_t(std::stoul(std::string(key + 2 * i, 2), nullptr, 16));
}

void cache_open(const std::string &path) {
    uint8_t hdr[24], want[24];
    std::memcpy(want, &kFileMagic, 4);
    std::memcpy(want + 4, &kFileVersion, 4);
    cache_key(want + 8);
    {
        std::ifstream in(path, std::ios::binary);
        g_file_data.assign(std::istreambuf_iterator<char>(in), {});
    }
    size_t valid = 0;
    if (g_file_data.size() >= 24 && !std::memcmp(g_file_data.data(), want, 24)) {
        size_t off = valid = 24;
        uint32_t max_id = 0;
        while (off + 16 <= g_file_data.size()) {
            uint32_t r[4];
            std::memcpy(r, &g_file_data[off], 16);
            size_t end = off + 16 + size_t(r[2]) * sizeof(CacheFn) + r[3];
            if (r[0] != kRecMagic || end > g_file_data.size())
                break;
            auto *fns = reinterpret_cast<const CacheFn *>(&g_file_data[off + 16]);
            uint32_t idx = uint32_t(g_objs.size());
            g_objs.push_back({r[1], &g_file_data[off + 16 + r[2] * sizeof(CacheFn)], r[3]});
            for (uint32_t i = 0; i < r[2]; i++)
                g_index[fns[i].eip] = {idx, fns[i]};
            max_id = std::max(max_id, r[1]);
            off = valid = end;
        }
        g_next_id = max_id + 1;
    }
    if (valid) {
        // Drop a torn record left by an abrupt exit.
        g_file = std::fopen(path.c_str(), "r+b");
        if (g_file && ftruncate(fileno(g_file), off_t(valid)) == 0) {
            std::fseek(g_file, 0, SEEK_END);
            std::fprintf(stderr, "jit: cache %s: %zu blocks\n", path.c_str(), g_index.size());
            return;
        }
        if (g_file)
            std::fclose(g_file);
    }
    g_file = std::fopen(path.c_str(), "wb");
    if (!g_file) {
        std::fprintf(stderr, "jit: cannot write cache %s\n", path.c_str());
        return;
    }
    std::memcpy(hdr, want, 24);
    std::fwrite(hdr, 1, 24, g_file);
    std::fflush(g_file);
}

void cache_append(uint32_t id, const std::vector<CacheFn> &fns, const SmallVectorImpl<char> &obj) {
    std::lock_guard<std::mutex> l(g_file_m);
    if (!g_file)
        return;
    uint32_t r[4] = {kRecMagic, id, uint32_t(fns.size()), uint32_t(obj.size())};
    std::fwrite(r, 1, 16, g_file);
    std::fwrite(fns.data(), sizeof(CacheFn), fns.size(), g_file);
    std::fwrite(obj.data(), 1, obj.size(), g_file);
    std::fflush(g_file);
}

// --- compilation -----------------------------------------------------------------------------------

std::string fn_name(uint32_t eip, uint32_t id) {
    char name[32];
    std::snprintf(name, sizeof(name), "b%08x_%x", eip, id);
    return name;
}

void optimize(Module &m, bool full) {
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
    if (full) {
        pb.buildPerModuleDefaultPipeline(OptimizationLevel::O2).run(m, mam);
        return;
    }
    FunctionPassManager fpm;
    fpm.addPass(SROAPass(SROAOptions::ModifyCFG));
    fpm.addPass(EarlyCSEPass(true));
    fpm.addPass(InstCombinePass());
    fpm.addPass(DSEPass());
    fpm.addPass(SimplifyCFGPass());
    ModulePassManager mpm;
    mpm.addPass(createModuleToFunctionPassAdaptor(std::move(fpm)));
    mpm.run(m, mam);
}

void emit(TargetMachine &tm, Module &m, SmallVectorImpl<char> &out) {
    raw_svector_ostream os(out);
    legacy::PassManager pm;
    MCContext *mc;
    if (tm.addPassesToEmitMC(pm, mc, os)) {
        std::fprintf(stderr, "jit: target cannot emit objects\n");
        std::abort();
    }
    pm.run(m);
}

void add_object(StringRef data, uint32_t id, bool copy) {
    std::string name = "obj" + std::to_string(id);
    auto buf = copy ? MemoryBuffer::getMemBufferCopy(data, name) : MemoryBuffer::getMemBuffer(data, name, false);
    cantFail(g_jit->addObjectFile(std::move(buf)));
}

GuestFn lookup(uint32_t eip, uint32_t id) { return cantFail(g_jit->lookup(fn_name(eip, id))).toPtr<GuestFn>(); }

// Lifts the block at eip into m. Returns the guest byte length, or 0 when the first instruction is not
// liftable. Tier 1 lifts straight-line code, which compiles fast; hot code gets the whole region, so its
// loops run without returning.
uint32_t lift(Module &m, uint32_t eip, const std::string &name, uint32_t *insns, bool region) {
    // Decode window: up to the HLE region, which holds no guest code.
    size_t avail = eip < kHleBase ? std::min<size_t>(kHleBase - eip, 16 * kMaxBlockInsns) : 0;
    auto res = region ? recomp::lift_region(m, eip, ptr(eip), avail, name, kMaxBlockInsns)
                      : recomp::lift_block(m, eip, ptr(eip), avail, name, kMaxBlockInsns);
    if (!res.fn)
        return 0;
    if (g_track) {
        std::lock_guard<std::mutex> l(g_track_m);
        g_insns[eip] = std::move(res.addrs);
    }
    *insns = uint32_t(res.insns);
    return res.end - eip;
}

std::unique_ptr<Module> new_module(LLVMContext &ctx, const TargetMachine &tm) {
    auto m = std::make_unique<Module>("b", ctx);
    m->setDataLayout(tm.createDataLayout());
    m->setTargetTriple(tm.getTargetTriple());
    return m;
}

void verify(Module &m) {
    if (verifyModule(m, &errs())) {
        std::fprintf(stderr, "jit: invalid IR\n");
        std::abort();
    }
}

// Tier 1 under g_compile_lock. Sets *tier to 0 when the block must be interpreted.
GuestFn compile_fast(uint32_t eip, uint8_t *tier, uint32_t *len_out) {
    auto t0 = std::chrono::steady_clock::now();
    LLVMContext ctx;
    auto m = new_module(ctx, *g_tm_fast);
    uint32_t id = g_next_id++, insns = 0;
    uint32_t len = lift(*m, eip, fn_name(eip, id), &insns, false);
    *len_out = len;
    if (!len) {
        *tier = 0;
        return nullptr;
    }
    verify(*m);
    optimize(*m, false);
    SmallVector<char, 0> obj;
    emit(*g_tm_fast, *m, obj);
    add_object(StringRef(obj.data(), obj.size()), id, true);
    GuestFn fn = lookup(eip, id);
    cache_append(id, {{eip, len, code_hash(eip, len), 1, 0}}, obj);
    *tier = 1;
    g_stats.blocks++;
    g_stats.insns += insns;
    g_stats.compile_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return fn;
}

GuestFn from_cache(uint32_t eip, uint8_t *tier, uint32_t *len_out) {
    auto it = g_index.find(eip);
    if (it == g_index.end())
        return nullptr;
    const CacheRef &r = it->second;
    if (r.fn.eip + r.fn.len > kHleBase || code_hash(eip, r.fn.len) != r.fn.hash)
        return nullptr;
    CachedObj &o = g_objs[r.obj];
    if (!o.added) {
        add_object(StringRef(o.obj, o.size), o.id, false);
        o.added = true;
    }
    *tier = uint8_t(r.fn.tier);
    *len_out = r.fn.len;
    g_stats.cached++;
    return lookup(eip, o.id);
}

void compile_batch(const std::vector<uint32_t> &eips) {
    LLVMContext ctx;
    auto m = new_module(ctx, *g_tm_full);
    uint32_t id = g_next_id++;
    std::vector<CacheFn> fns;
    for (uint32_t eip : eips) {
        uint32_t insns = 0, len = lift(*m, eip, fn_name(eip, id), &insns, true);
        if (len)
            fns.push_back({eip, len, code_hash(eip, len), 2, 0});
    }
    if (fns.empty())
        return;
    verify(*m);
    optimize(*m, true);
    SmallVector<char, 0> obj;
    emit(*g_tm_full, *m, obj);
    add_object(StringRef(obj.data(), obj.size()), id, true);
    std::vector<GuestFn> compiled;
    for (auto &f : fns)
        compiled.push_back(lookup(f.eip, id));
    cache_append(id, fns, obj);
    std::shared_lock<std::shared_mutex> l(g_cache_lock);
    for (size_t i = 0; i < fns.size(); i++) {
        auto it = g_cache.find(fns[i].eip);
        it->second.fn.store(compiled[i], std::memory_order_release);
        it->second.tier = 2;
    }
}

void worker() {
    for (;;) {
        std::vector<uint32_t> batch;
        {
            std::unique_lock<std::mutex> l(g_q_m);
            g_q_cv.wait(l, [] { return !g_queue.empty(); });
            while (!g_queue.empty() && batch.size() < kBatch) {
                batch.push_back(g_queue.front());
                g_queue.pop_front();
            }
        }
        auto t0 = std::chrono::steady_clock::now();
        compile_batch(batch);
        std::lock_guard<std::mutex> l(g_q_m);
        g_stats.hot += batch.size();
        g_stats.hot_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    }
}

std::unique_ptr<TargetMachine> make_tm(CodeGenOptLevel level) {
    auto b = cantFail(orc::JITTargetMachineBuilder::detectHost());
    b.setCodeGenOptLevel(level);
    return cantFail(b.createTargetMachine());
}

// Compiles blocks at tier 1 into one object and indexes them like cache file records, so jit_block takes
// them only while the guest bytes still match.
void precompile_batch(TargetMachine &tm, const std::vector<uint32_t> &eips) {
    LLVMContext ctx;
    auto m = new_module(ctx, tm);
    uint32_t id = g_next_id++;
    std::vector<CacheFn> fns;
    std::vector<uint8_t> code;
    for (uint32_t eip : eips) {
        // Lift and hash one snapshot: a mod may patch this code meanwhile.
        const Region *r = vm_query(eip);
        if (!r || eip >= r->base + r->committed)
            continue;
        uint32_t avail = std::min<uint32_t>(r->base + r->committed - eip, 16 * kMaxBlockInsns);
        code.assign(ptr(eip), ptr(eip) + avail);
        auto res = recomp::lift_block(*m, eip, code.data(), avail, fn_name(eip, id), kMaxBlockInsns);
        if (res.fn)
            fns.push_back({eip, res.end - eip, bytes_hash(code.data(), res.end - eip), 1, 0});
    }
    if (fns.empty())
        return;
    verify(*m);
    optimize(*m, false);
    SmallVector<char, 0> obj;
    emit(tm, *m, obj);
    cache_append(id, fns, obj);
    std::lock_guard<std::mutex> cl(g_compile_lock);
    auto &owned = g_owned_objs.emplace_back(std::move(obj));
    uint32_t idx = uint32_t(g_objs.size());
    g_objs.push_back({id, owned.data(), uint32_t(owned.size())});
    for (auto &f : fns)
        g_index.emplace(f.eip, CacheRef{idx, f});
}

// Precompile queue: block starts from every jit_precompile call, drained by kPreWorkers threads.
constexpr int kPreWorkers = 4;
std::mutex g_pre_m;
std::condition_variable g_pre_cv;
std::deque<uint32_t> g_pre_queue;
int g_pre_busy = 0;
uint64_t g_pre_done = 0; // since the queue was last empty
std::chrono::steady_clock::time_point g_pre_t0;

void precompile_worker() {
    // Utility QoS keeps this on the efficiency cores where possible, away from the game's threads.
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
    auto tm = make_tm(CodeGenOptLevel::None);
    for (;;) {
        std::vector<uint32_t> take;
        {
            std::unique_lock<std::mutex> l(g_pre_m);
            g_pre_cv.wait(l, [] { return !g_pre_queue.empty(); });
            while (!g_pre_queue.empty() && take.size() < kBatch) {
                take.push_back(g_pre_queue.front());
                g_pre_queue.pop_front();
            }
            g_pre_busy++;
        }
        std::vector<uint32_t> batch;
        {
            std::lock_guard<std::mutex> cl(g_compile_lock);
            std::shared_lock<std::shared_mutex> l(g_cache_lock);
            for (uint32_t eip : take)
                if (!g_index.count(eip) && !g_cache.count(eip))
                    batch.push_back(eip);
        }
        if (!batch.empty())
            precompile_batch(*tm, batch);
        std::lock_guard<std::mutex> l(g_pre_m);
        g_pre_done += batch.size();
        if (--g_pre_busy == 0 && g_pre_queue.empty()) {
            std::fprintf(stderr, "jit: precompiled %llu blocks in %.1f s\n", (unsigned long long)g_pre_done,
                         std::chrono::duration<double>(std::chrono::steady_clock::now() - g_pre_t0).count());
            std::lock_guard<std::mutex> sl(g_q_m);
            g_stats.precompiled += g_pre_done;
            g_pre_done = 0;
        }
    }
}

} // namespace

void jit_init() {
    InitializeNativeTarget();
    InitializeNativeTargetAsmPrinter();
    g_jit = cantFail(orc::LLJITBuilder().create()).release();
    g_tm_fast = make_tm(CodeGenOptLevel::None);
    g_tm_full = make_tm(CodeGenOptLevel::Default);
    auto flags = JITSymbolFlags::Exported | JITSymbolFlags::Callable;
    cantFail(g_jit->getMainJITDylib().define(orc::absoluteSymbols({
        {g_jit->mangleAndIntern("recomp_raise"), {orc::ExecutorAddr::fromPtr(&recomp_raise), flags}},
        {g_jit->mangleAndIntern("recomp_cpuid"), {orc::ExecutorAddr::fromPtr(&recomp_cpuid), flags}},
        {g_jit->mangleAndIntern("recomp_rdtsc"), {orc::ExecutorAddr::fromPtr(&recomp_rdtsc), flags}},
    })));
    std::thread(worker).detach();
}

void jit_open_cache(const std::string &path) {
    std::lock_guard<std::mutex> cl(g_compile_lock);
    cache_open(path);
}

void jit_precompile(std::vector<uint32_t> eips) {
    static std::once_flag started;
    std::call_once(started, [] {
        for (int i = 0; i < kPreWorkers; i++)
            std::thread(precompile_worker).detach();
    });
    std::lock_guard<std::mutex> l(g_pre_m);
    if (g_pre_queue.empty() && !g_pre_busy)
        g_pre_t0 = std::chrono::steady_clock::now();
    g_pre_queue.insert(g_pre_queue.end(), eips.begin(), eips.end());
    g_pre_cv.notify_all();
}

GuestFn jit_block(uint32_t eip) {
    Slot &sl = slot(eip);
    Entry *e = sl.eip == eip ? sl.e : nullptr;
    if (!e) {
        std::shared_lock<std::shared_mutex> l(g_cache_lock);
        auto it = g_cache.find(eip);
        if (it != g_cache.end())
            e = sl.e = &it->second;
        sl.eip = e ? eip : 0;
    }
    if (e) {
        if (e->tier.load(std::memory_order_relaxed) == 1 &&
            e->hits.fetch_add(1, std::memory_order_relaxed) + 1 == kHotThreshold) {
            std::lock_guard<std::mutex> l(g_q_m);
            g_queue.push_back(eip);
            g_q_cv.notify_one();
        }
        return e->fn.load(std::memory_order_acquire);
    }
    std::lock_guard<std::mutex> cl(g_compile_lock);
    {
        std::shared_lock<std::shared_mutex> l(g_cache_lock);
        auto it = g_cache.find(eip);
        if (it != g_cache.end())
            return it->second.fn.load(std::memory_order_acquire);
    }
    uint8_t tier = 0;
    uint32_t len = 0;
    GuestFn fn = from_cache(eip, &tier, &len);
    if (!fn)
        fn = compile_fast(eip, &tier, &len);
    if (!fn)
        g_stats.interp_sites++;
    std::unique_lock<std::shared_mutex> l(g_cache_lock);
    Entry &n = g_cache[eip];
    n.fn.store(fn, std::memory_order_release);
    n.tier = tier;
    n.len = len;
    sl = {eip, &n};
    return fn;
}

uint32_t jit_block_len(uint32_t eip) {
    std::shared_lock<std::shared_mutex> l(g_cache_lock);
    auto it = g_cache.find(eip);
    return it == g_cache.end() ? 0 : it->second.len;
}

void jit_track_insns() { g_track = true; }

int jit_block_has(uint32_t eip, uint32_t addr) {
    std::lock_guard<std::mutex> l(g_track_m);
    auto it = g_insns.find(eip);
    if (it == g_insns.end())
        return -1;
    return std::binary_search(it->second.begin(), it->second.end(), addr);
}

JitStats jit_stats() {
    std::lock_guard<std::mutex> cl(g_compile_lock);
    std::lock_guard<std::mutex> l(g_q_m);
    return g_stats;
}

} // namespace rt
