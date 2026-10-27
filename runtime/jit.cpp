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

#include <fcntl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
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
// Tier 2 functions, inlined callees included.
constexpr int kMaxFunctionInsns = 512;
// Executions after which a tier 1 block is recompiled with full optimization in the background.
constexpr uint32_t kHotThreshold = 1000;
constexpr size_t kBatch = 64;
constexpr size_t kOptBatch = 16;

// Tier 1 compiles straight-line blocks on the executing thread with a light IR pipeline and fast
// instruction selection. Tier 2 compiles whole functions (loops and inlined calls) with O2 at both IR and
// machine level, on worker threads: hot tier 1 blocks, and every function found ahead of time.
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

// GTARUN_JIT_TIER=2 compiles everything as tier 2 functions on first use, to test them.
const int g_first_tier = [] {
    const char *e = getenv("GTARUN_JIT_TIER");
    return e && std::atoi(e) == 2 ? 2 : 1;
}();

// Tier 2 code by guest address, which compiled exits continue in without returning to the dispatcher
// (LiftOptions::link). Tier 1 blocks stay out so the dispatcher counts their runs.
GuestFn *g_fn_table;
bool g_link = true;

void publish(uint32_t eip, GuestFn fn) {
    if (g_link)
        __atomic_store_n(&g_fn_table[eip], fn, __ATOMIC_RELEASE);
}

std::atomic<bool> g_track{false};
std::mutex g_track_m;
std::unordered_map<uint32_t, std::vector<uint32_t>> g_insns; // sorted, per block

std::mutex g_q_m;
std::condition_variable g_q_cv;
std::deque<uint32_t> g_queue;

// --- guest code ------------------------------------------------------------------------------------

// Whether [a, a + n) is committed guest memory below the HLE region.
bool readable(uint32_t a, uint32_t n) {
    if (a >= kHleBase || n > kHleBase - a)
        return false;
    const Region *r = vm_query(a);
    return r && a >= r->base && uint64_t(a) + n <= uint64_t(r->base) + r->committed;
}

struct Hasher {
    uint64_t h = 0xcbf29ce484222325ull;
    void add(const uint8_t *p, size_t n) {
        for (size_t i = 0; i < n; i++)
            h = (h ^ p[i]) * 0x100000001b3ull;
    }
};

struct Span {
    uint32_t start, len;
};

// Guest code as of its first read through this, page by page, so lifting and hashing see the same bytes
// even while the guest patches code.
class Snapshot {
public:
    size_t read(uint32_t a, uint8_t *out, size_t n) {
        size_t got = 0;
        while (got < n) {
            uint32_t at = a + uint32_t(got), off = at & (kPage - 1);
            const uint8_t *p = at >= a ? page(at - off) : nullptr;
            if (!p)
                break;
            size_t k = std::min<size_t>(n - got, kPage - off);
            std::memcpy(out + got, p + off, k);
            got += k;
        }
        return got;
    }

    uint64_t hash(const std::vector<Span> &spans) {
        Hasher h;
        uint8_t buf[256];
        for (const Span &s : spans)
            for (uint32_t off = 0; off < s.len;) {
                size_t k = read(s.start + off, buf, std::min<uint32_t>(sizeof(buf), s.len - off));
                if (!k)
                    break;
                h.add(buf, k);
                off += uint32_t(k);
            }
        return h.h;
    }

private:
    const uint8_t *page(uint32_t base) {
        auto it = pages_.find(base);
        if (it == pages_.end()) {
            if (!readable(base, kPage))
                return nullptr;
            it = pages_.emplace(base, std::vector<uint8_t>(ptr(base), ptr(base) + kPage)).first;
        }
        return it->second.data();
    }

    std::unordered_map<uint32_t, std::vector<uint8_t>> pages_;
};

// --- persistent object cache ----------------------------------------------------------------------
//
// File: header {magic, version, cache key}, then records {kRecMagic, module id, n, obj size, n x CacheFn,
// each function's spans, object}. A function is reused only when the guest bytes it was lifted from
// still hash the same, so code patched by mods is recompiled. Records later in the file win.

constexpr uint32_t kFileMagic = 0x504D4352, kFileVersion = 2, kRecMagic = 0x43455242;

struct CacheFn {
    uint32_t eip, len;
    uint64_t hash; // of the bytes in its spans, in order
    uint32_t tier, nspans;
};

// A compiled function as the cache file records it.
struct Compiled {
    CacheFn fn;
    std::vector<Span> spans;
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
    const char *spans; // fn.nspans x Span, possibly unaligned
};

std::mutex g_file_m;
FILE *g_file;
const char *g_file_data; // the file as opened, mapped
std::vector<CachedObj> g_objs;
std::deque<SmallVector<char, 0>> g_owned_objs; // precompiled objects not in g_file_data
std::deque<std::vector<Span>> g_owned_spans;
std::unordered_map<uint32_t, CacheRef> g_index;

// Hash of the live guest bytes a cached function was lifted from; false when they are not all mapped.
bool live_hash(const CacheRef &r, uint64_t *out) {
    Hasher h;
    for (uint32_t i = 0; i < r.fn.nspans; i++) {
        Span s;
        std::memcpy(&s, r.spans + i * sizeof(Span), sizeof(Span));
        if (!readable(s.start, s.len))
            return false;
        h.add(ptr(s.start), s.len);
    }
    *out = h.h;
    return true;
}

// Hash of the lifter and JIT sources (see CMakeLists.txt): rebuilds that leave them alone keep the cache.
void cache_key(uint8_t out[16]) {
    const char *key = JIT_CACHE_KEY;
    for (int i = 0; i < 16; i++)
        out[i] = uint8_t(std::stoul(std::string(key + 2 * i, 2), nullptr, 16));
}

void cache_open(const std::string &path) {
    uint8_t want[24];
    std::memcpy(want, &kFileMagic, 4);
    std::memcpy(want + 4, &kFileVersion, 4);
    cache_key(want + 8);
    size_t size = 0;
    if (int fd = open(path.c_str(), O_RDONLY); fd >= 0) {
        struct stat st;
        if (fstat(fd, &st) == 0 && st.st_size >= 24) {
            void *p = mmap(nullptr, size_t(st.st_size), PROT_READ, MAP_PRIVATE, fd, 0);
            if (p != MAP_FAILED) {
                g_file_data = static_cast<const char *>(p);
                size = size_t(st.st_size);
            }
        }
        close(fd);
    }
    size_t valid = 0;
    if (size >= 24 && !std::memcmp(g_file_data, want, 24)) {
        size_t off = valid = 24;
        uint32_t max_id = 0;
        while (off + 16 <= size) {
            uint32_t r[4];
            std::memcpy(r, g_file_data + off, 16);
            size_t fns = off + 16, spans = fns + size_t(r[2]) * sizeof(CacheFn);
            if (r[0] != kRecMagic || spans > size)
                break;
            std::vector<CacheFn> fn(r[2]);
            std::memcpy(fn.data(), g_file_data + fns, fn.size() * sizeof(CacheFn));
            size_t obj = spans;
            for (auto &f : fn)
                obj += size_t(f.nspans) * sizeof(Span);
            size_t end = obj + r[3];
            if (end > size)
                break;
            uint32_t idx = uint32_t(g_objs.size());
            g_objs.push_back({r[1], g_file_data + obj, r[3]});
            const char *sp = g_file_data + spans;
            for (auto &f : fn) {
                g_index[f.eip] = {idx, f, sp};
                sp += f.nspans * sizeof(Span);
            }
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
            std::fprintf(stderr, "jit: cache %s: %zu functions\n", path.c_str(), g_index.size());
            return;
        }
        if (g_file)
            std::fclose(g_file);
    }
    g_index.clear();
    g_objs.clear();
    g_file = std::fopen(path.c_str(), "wb");
    if (!g_file) {
        std::fprintf(stderr, "jit: cannot write cache %s\n", path.c_str());
        return;
    }
    std::fwrite(want, 1, 24, g_file);
    std::fflush(g_file);
}

void cache_append(uint32_t id, const std::vector<Compiled> &fns, const SmallVectorImpl<char> &obj) {
    std::lock_guard<std::mutex> l(g_file_m);
    if (!g_file)
        return;
    uint32_t r[4] = {kRecMagic, id, uint32_t(fns.size()), uint32_t(obj.size())};
    std::fwrite(r, 1, 16, g_file);
    for (auto &c : fns)
        std::fwrite(&c.fn, sizeof(CacheFn), 1, g_file);
    for (auto &c : fns)
        std::fwrite(c.spans.data(), sizeof(Span), c.spans.size(), g_file);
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

// Lifts the code at eip into m from a snapshot of guest memory, as a tier 1 block or a tier 2 function.
// Returns false when the first instruction is not liftable.
bool lift(Module &m, uint32_t eip, const std::string &name, int tier, Compiled *out, uint32_t *insns) {
    Snapshot snap;
    recomp::LiftOptions opt;
    opt.max_insns = tier == 2 ? kMaxFunctionInsns : kMaxBlockInsns;
    opt.region = opt.inline_calls = tier == 2;
    // Verification compares every flag.
    opt.flag_liveness = !g_track;
    opt.link = true;
    auto read = [&](uint32_t a, uint8_t *o, size_t n) { return snap.read(a, o, n); };
    auto res = recomp::lift_code(m, eip, read, name, opt);
    if (!res.fn && opt.inline_calls) {
        opt.inline_calls = false;
        res = recomp::lift_code(m, eip, read, name, opt);
    }
    if (!res.fn)
        return false;
    if (g_track) {
        std::lock_guard<std::mutex> l(g_track_m);
        g_insns[eip] = std::move(res.addrs);
    }
    out->spans.clear();
    for (auto [a, n] : res.spans)
        out->spans.push_back({a, n});
    out->fn = {eip, res.end - eip, snap.hash(out->spans), uint32_t(tier), uint32_t(out->spans.size())};
    *insns = uint32_t(res.insns);
    return true;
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
    TargetMachine &tm = g_first_tier == 2 ? *g_tm_full : *g_tm_fast;
    auto m = new_module(ctx, tm);
    uint32_t id = g_next_id++, insns = 0;
    Compiled c;
    if (!lift(*m, eip, fn_name(eip, id), g_first_tier, &c, &insns)) {
        *tier = 0;
        *len_out = 0;
        return nullptr;
    }
    *len_out = c.fn.len;
    verify(*m);
    optimize(*m, g_first_tier == 2);
    SmallVector<char, 0> obj;
    emit(tm, *m, obj);
    add_object(StringRef(obj.data(), obj.size()), id, true);
    GuestFn fn = lookup(eip, id);
    cache_append(id, {c}, obj);
    *tier = uint8_t(g_first_tier);
    g_stats.blocks++;
    g_stats.insns += insns;
    g_stats.compile_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return fn;
}

// Under g_compile_lock.
GuestFn from_cache(uint32_t eip, uint8_t *tier, uint32_t *len_out) {
    auto it = g_index.find(eip);
    if (it == g_index.end())
        return nullptr;
    const CacheRef &r = it->second;
    uint64_t h;
    if (!live_hash(r, &h) || h != r.fn.hash)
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

// Lifts eips at `tier` into one object and adds it to the JIT and the cache file. Returns the id to look
// the functions up by, or 0 when none was liftable.
uint32_t compile_object(TargetMachine &tm, const std::vector<uint32_t> &eips, int tier, std::vector<Compiled> &out,
                        SmallVector<char, 0> &obj, bool add) {
    LLVMContext ctx;
    auto m = new_module(ctx, tm);
    uint32_t id = g_next_id++;
    for (uint32_t eip : eips) {
        Compiled c;
        uint32_t insns;
        if (lift(*m, eip, fn_name(eip, id), tier, &c, &insns))
            out.push_back(std::move(c));
    }
    if (out.empty())
        return 0;
    verify(*m);
    optimize(*m, tier == 2);
    emit(tm, *m, obj);
    if (add)
        add_object(StringRef(obj.data(), obj.size()), id, true);
    cache_append(id, out, obj);
    return id;
}

// Recompiles hot tier 1 blocks as tier 2 functions and switches their entries over.
void compile_batch(const std::vector<uint32_t> &eips) {
    std::vector<Compiled> fns;
    SmallVector<char, 0> obj;
    uint32_t id = compile_object(*g_tm_full, eips, 2, fns, obj, true);
    if (!id)
        return;
    std::vector<GuestFn> compiled;
    for (auto &c : fns)
        compiled.push_back(lookup(c.fn.eip, id));
    std::shared_lock<std::shared_mutex> l(g_cache_lock);
    for (size_t i = 0; i < fns.size(); i++) {
        auto it = g_cache.find(fns[i].fn.eip);
        it->second.fn.store(compiled[i], std::memory_order_release);
        it->second.tier = 2;
        publish(fns[i].fn.eip, compiled[i]);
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

// Compiles code ahead of its first run and indexes it like cache file records, so jit_block takes it only
// while the guest bytes still match. Tier 2 functions also replace tier 1 blocks already running.
void precompile_batch(TargetMachine &tm, const std::vector<uint32_t> &eips, int tier) {
    std::vector<Compiled> fns;
    SmallVector<char, 0> obj;
    uint32_t id = compile_object(tm, eips, tier, fns, obj, false);
    if (!id)
        return;
    std::lock_guard<std::mutex> cl(g_compile_lock);
    auto &owned = g_owned_objs.emplace_back(std::move(obj));
    uint32_t idx = uint32_t(g_objs.size());
    g_objs.push_back({id, owned.data(), uint32_t(owned.size())});
    for (auto &c : fns) {
        auto &spans = g_owned_spans.emplace_back(std::move(c.spans));
        g_index[c.fn.eip] = {idx, c.fn, reinterpret_cast<const char *>(spans.data())};
    }
    if (tier < 2)
        return;
    std::shared_lock<std::shared_mutex> l(g_cache_lock);
    for (auto &c : fns) {
        auto it = g_cache.find(c.fn.eip);
        if (it == g_cache.end() || it->second.tier != 1)
            continue;
        uint8_t t;
        uint32_t len;
        if (GuestFn fn = from_cache(c.fn.eip, &t, &len)) {
            it->second.fn.store(fn, std::memory_order_release);
            it->second.tier = 2;
            publish(c.fn.eip, fn);
        }
    }
}

// Precompile queues: tier 1 block starts from jit_precompile, then tier 2 functions from
// jit_precompile_functions, drained by kPreWorkers threads.
constexpr int kPreWorkers = 4;
std::mutex g_pre_m;
std::condition_variable g_pre_cv;
std::deque<uint32_t> g_pre_queue[3];
int g_pre_busy[3];
uint64_t g_pre_done[3]; // since the queue was last empty
std::chrono::steady_clock::time_point g_pre_t0[3];

void precompile_worker() {
    // Utility QoS keeps this on the efficiency cores where possible, away from the game's threads.
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
    auto tm_fast = make_tm(CodeGenOptLevel::None), tm_full = make_tm(CodeGenOptLevel::Default);
    for (;;) {
        std::vector<uint32_t> take;
        int tier;
        {
            std::unique_lock<std::mutex> l(g_pre_m);
            g_pre_cv.wait(l, [] { return !g_pre_queue[1].empty() || !g_pre_queue[2].empty(); });
            tier = g_pre_queue[1].empty() ? 2 : 1;
            auto &q = g_pre_queue[tier];
            while (!q.empty() && take.size() < (tier == 2 ? kOptBatch : kBatch)) {
                take.push_back(q.front());
                q.pop_front();
            }
            g_pre_busy[tier]++;
        }
        std::vector<uint32_t> batch;
        {
            std::lock_guard<std::mutex> cl(g_compile_lock);
            std::shared_lock<std::shared_mutex> l(g_cache_lock);
            for (uint32_t eip : take) {
                auto in = g_index.find(eip);
                auto run = g_cache.find(eip);
                bool have = tier == 1 ? in != g_index.end() || run != g_cache.end()
                                      : (in != g_index.end() && in->second.fn.tier == 2) ||
                                            (run != g_cache.end() && run->second.tier != 1);
                if (!have)
                    batch.push_back(eip);
            }
        }
        if (!batch.empty())
            precompile_batch(tier == 2 ? *tm_full : *tm_fast, batch, tier);
        std::lock_guard<std::mutex> l(g_pre_m);
        g_pre_done[tier] += batch.size();
        if (--g_pre_busy[tier] == 0 && g_pre_queue[tier].empty()) {
            std::fprintf(stderr, "jit: precompiled %llu %s in %.1f s\n", (unsigned long long)g_pre_done[tier],
                         tier == 2 ? "functions at tier 2" : "blocks",
                         std::chrono::duration<double>(std::chrono::steady_clock::now() - g_pre_t0[tier]).count());
            std::lock_guard<std::mutex> sl(g_q_m);
            (tier == 2 ? g_stats.optimized : g_stats.precompiled) += g_pre_done[tier];
            g_pre_done[tier] = 0;
        }
    }
}

void precompile(std::vector<uint32_t> eips, int tier) {
    static std::once_flag started;
    std::call_once(started, [] {
        for (int i = 0; i < kPreWorkers; i++)
            std::thread(precompile_worker).detach();
    });
    std::lock_guard<std::mutex> l(g_pre_m);
    auto &q = g_pre_queue[tier];
    if (q.empty() && !g_pre_busy[tier])
        g_pre_t0[tier] = std::chrono::steady_clock::now();
    q.insert(q.end(), eips.begin(), eips.end());
    g_pre_cv.notify_all();
}

} // namespace

void jit_init() {
    InitializeNativeTarget();
    InitializeNativeTargetAsmPrinter();
    g_jit = cantFail(orc::LLJITBuilder().create()).release();
    g_tm_fast = make_tm(CodeGenOptLevel::None);
    g_tm_full = make_tm(CodeGenOptLevel::Default);
    // One pointer per guest address; only pages holding published code get touched.
    void *table = mmap(nullptr, sizeof(GuestFn) << 32, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (table == MAP_FAILED) {
        std::fprintf(stderr, "jit: cannot reserve the code table\n");
        std::abort();
    }
    g_fn_table = static_cast<GuestFn *>(table);
    auto flags = JITSymbolFlags::Exported | JITSymbolFlags::Callable;
    cantFail(g_jit->getMainJITDylib().define(orc::absoluteSymbols({
        {g_jit->mangleAndIntern("recomp_raise"), {orc::ExecutorAddr::fromPtr(&recomp_raise), flags}},
        {g_jit->mangleAndIntern("recomp_cpuid"), {orc::ExecutorAddr::fromPtr(&recomp_cpuid), flags}},
        {g_jit->mangleAndIntern("recomp_rdtsc"), {orc::ExecutorAddr::fromPtr(&recomp_rdtsc), flags}},
        {g_jit->mangleAndIntern("recomp_fn_table"), {orc::ExecutorAddr::fromPtr(table), JITSymbolFlags::Exported}},
    })));
    std::thread(worker).detach();
}

void jit_no_link() { g_link = false; }

void jit_open_cache(const std::string &path) {
    std::lock_guard<std::mutex> cl(g_compile_lock);
    cache_open(path);
}

void jit_precompile(std::vector<uint32_t> eips) { precompile(std::move(eips), 1); }

void jit_precompile_functions(std::vector<uint32_t> eips) { precompile(std::move(eips), 2); }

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
    if (tier == 2)
        publish(eip, fn);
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
