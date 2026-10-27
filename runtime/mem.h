// Guest address space: one 4 GB host reservation; guest address a lives at g_mem + a. The allocator
// mirrors VirtualAlloc's reserve/commit model at 64 KB reservation granularity.
#pragma once

#include <cstdint>
#include <cstring>
#include <string>

namespace rt {

extern uint8_t *g_mem;

constexpr uint32_t kPage = 0x1000;
constexpr uint32_t kGranule = 0x10000;
constexpr uint64_t kGuestSpan = (1ull << 32) + 0x10000;

// Top of the address space holds HLE thunks and sentinels; nothing else is allocated there.
constexpr uint32_t kHleBase = 0xFFF00000;

enum Prot : uint32_t {
    P_NONE = 0,
    P_R = 1,
    P_W = 2,
    P_X = 4,
};

struct Region {
    uint32_t base;      // allocation base
    uint32_t size;      // reserved size
    uint32_t committed; // bytes committed from base (pages are committed as a prefix-free set below)
    uint32_t prot;
    std::string tag;
};

void mem_init();

// Reserves (and optionally commits) size bytes at addr, or anywhere when addr is 0. Returns 0 on failure.
uint32_t vm_alloc(uint32_t addr, uint32_t size, bool commit, uint32_t prot, const char *tag);
bool vm_free(uint32_t addr);
// Finds the reservation containing addr.
const Region *vm_query(uint32_t addr);
void vm_dump();

inline uint8_t *ptr(uint32_t a) { return g_mem + a; }
inline uint32_t rd32(uint32_t a) {
    uint32_t v;
    std::memcpy(&v, g_mem + a, 4);
    return v;
}
inline uint16_t rd16(uint32_t a) {
    uint16_t v;
    std::memcpy(&v, g_mem + a, 2);
    return v;
}
inline void wr32(uint32_t a, uint32_t v) { std::memcpy(g_mem + a, &v, 4); }
inline void wr16(uint32_t a, uint16_t v) { std::memcpy(g_mem + a, &v, 2); }
inline const char *cstr(uint32_t a) { return a ? reinterpret_cast<const char *>(g_mem + a) : nullptr; }
// Host pointer back to guest address. The pointer must lie in the guest span.
inline uint32_t gaddr(const void *p) { return uint32_t(static_cast<const uint8_t *>(p) - g_mem); }

} // namespace rt
