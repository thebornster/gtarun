#include "mem.h"

#include <sys/mman.h>

#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>

namespace rt {

uint8_t *g_mem;

namespace {

std::mutex g_lock;
std::map<uint32_t, Region> g_regions; // keyed by base

uint32_t round_up(uint64_t v, uint32_t a) { return uint32_t((v + a - 1) & ~uint64_t(a - 1)); }

bool overlaps(uint32_t base, uint32_t size) {
    auto it = g_regions.upper_bound(base);
    if (it != g_regions.end() && it->first < uint64_t(base) + size)
        return true;
    if (it != g_regions.begin()) {
        --it;
        if (uint64_t(it->first) + it->second.size > base)
            return true;
    }
    return false;
}

// Zero-fills a range by replacing its pages.
void zero_range(uint32_t base, uint32_t size) {
    if (mmap(g_mem + base, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == MAP_FAILED) {
        std::perror("mmap");
        std::abort();
    }
}

} // namespace

void mem_init() {
    void *p = mmap(nullptr, kGuestSpan, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) {
        std::perror("mmap guest span");
        std::exit(1);
    }
    g_mem = static_cast<uint8_t *>(p);
    // Null-pointer guard, as on Windows.
    mprotect(g_mem, kGranule, PROT_NONE);
}

uint32_t vm_alloc(uint32_t addr, uint32_t size, bool commit, uint32_t prot, const char *tag) {
    if (!size)
        return 0;
    std::lock_guard<std::mutex> l(g_lock);
    uint32_t base;
    if (addr) {
        base = addr & ~(kGranule - 1);
        uint64_t end = round_up(uint64_t(addr) + size, kPage);
        size = uint32_t(end - base);
        if (end > kHleBase || base < kGranule || overlaps(base, size))
            return 0;
    } else {
        size = round_up(size, kPage);
        uint32_t span = round_up(size, kGranule);
        // First fit from the bottom, like Windows.
        base = kGranule;
        for (auto &[b, r] : g_regions) {
            if (uint64_t(base) + span <= b)
                break;
            base = std::max(base, round_up(uint64_t(b) + r.size, kGranule));
        }
        if (uint64_t(base) + span > kHleBase)
            return 0;
    }
    g_regions[base] = Region{base, size, commit ? size : 0, prot, tag ? tag : ""};
    return addr ? addr & ~(kPage - 1) : base;
}

bool vm_free(uint32_t addr) {
    std::lock_guard<std::mutex> l(g_lock);
    auto it = g_regions.find(addr);
    if (it == g_regions.end())
        return false;
    zero_range(it->first, it->second.size);
    g_regions.erase(it);
    return true;
}

const Region *vm_query(uint32_t addr) {
    std::lock_guard<std::mutex> l(g_lock);
    auto it = g_regions.upper_bound(addr);
    if (it == g_regions.begin())
        return nullptr;
    --it;
    if (uint64_t(it->first) + it->second.size <= addr)
        return nullptr;
    return &it->second;
}

void vm_dump() {
    std::lock_guard<std::mutex> l(g_lock);
    for (auto &[b, r] : g_regions)
        std::fprintf(stderr, "  %08x-%08x %c%c%c %s\n", b, b + r.size, r.prot & P_R ? 'r' : '-', r.prot & P_W ? 'w' : '-',
                     r.prot & P_X ? 'x' : '-', r.tag.c_str());
}

} // namespace rt
