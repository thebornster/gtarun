#include "heap.h"

#include "mem.h"

#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

namespace rt {

namespace {

constexpr uint32_t kHdr = 16;
constexpr uint32_t kMagic = 0x48454150;   // live block
constexpr uint32_t kFreeMagic = 0x46524545;
constexpr uint32_t kArena = 4u << 20;
constexpr uint32_t kLarge = 256u << 10; // blocks this big get their own reservation

// Header: [0] requested size, [4] class index or 0xFFFF for large, [8] magic, [12] next free (when free).
std::mutex g_m;
std::vector<uint32_t> g_free; // per class head
uint32_t g_arena_cur = 0, g_arena_end = 0;

uint32_t class_of(uint32_t n) {
    // 16-byte steps to 512, then 8 steps per power of two.
    if (n <= 512)
        return (n + 15) / 16;
    uint32_t lg = 31 - __builtin_clz(n - 1); // n in (2^lg, 2^(lg+1)]
    uint32_t step = 1u << (lg - 3);
    return 33 + (lg - 9) * 8 + ((n - 1 - (1u << lg)) / step);
}

uint32_t class_size(uint32_t c) {
    if (c <= 32)
        return c * 16;
    uint32_t k = c - 33, lg = 9 + k / 8, step = 1u << (lg - 3);
    return (1u << lg) + (k % 8 + 1) * step;
}

uint32_t carve(uint32_t bytes) {
    if (g_arena_cur + bytes > g_arena_end) {
        g_arena_cur = vm_alloc(0, kArena, true, P_R | P_W, "heap");
        if (!g_arena_cur)
            return 0;
        g_arena_end = g_arena_cur + kArena;
    }
    uint32_t p = g_arena_cur;
    g_arena_cur += bytes;
    return p;
}

} // namespace

uint32_t heap_alloc(uint32_t size, bool zero) {
    uint32_t n = size ? size : 1;
    if (n >= kLarge) {
        uint32_t b = vm_alloc(0, n + kHdr, true, P_R | P_W, "heap-large");
        if (!b)
            return 0;
        wr32(b, size);
        wr32(b + 4, 0xFFFF);
        wr32(b + 8, kMagic);
        return b + kHdr; // fresh pages are already zero
    }
    uint32_t c = class_of(n);
    uint32_t b;
    {
        std::lock_guard<std::mutex> l(g_m);
        if (g_free.size() <= c)
            g_free.resize(c + 1, 0);
        if (g_free[c]) {
            b = g_free[c];
            g_free[c] = rd32(b + 12);
        } else {
            b = carve(kHdr + class_size(c));
            if (!b)
                return 0;
        }
    }
    wr32(b, size);
    wr32(b + 4, c);
    wr32(b + 8, kMagic);
    wr32(b + 12, 0);
    if (zero)
        std::memset(ptr(b + kHdr), 0, class_size(c));
    return b + kHdr;
}

uint32_t heap_size(uint32_t p) {
    if (p < kGranule + kHdr || rd32(p - kHdr + 8) != kMagic)
        return 0xFFFFFFFF;
    return rd32(p - kHdr);
}

bool heap_free(uint32_t p) {
    if (!p)
        return true;
    uint32_t b = p - kHdr;
    if (heap_size(p) == 0xFFFFFFFF) {
        std::fprintf(stderr, "heap: bad free %08x\n", p);
        return false;
    }
    uint32_t c = rd32(b + 4);
    wr32(b + 8, kFreeMagic);
    if (c == 0xFFFF)
        return vm_free(b);
    std::lock_guard<std::mutex> l(g_m);
    wr32(b + 12, g_free[c]);
    g_free[c] = b;
    return true;
}

uint32_t heap_realloc(uint32_t p, uint32_t size, bool zero) {
    if (!p)
        return heap_alloc(size, zero);
    uint32_t old = heap_size(p);
    if (old == 0xFFFFFFFF)
        return 0;
    uint32_t c = rd32(p - kHdr + 4);
    uint32_t cap = c == 0xFFFF ? old : class_size(c);
    // Shrinking stays in place, as on Windows: the game shrinks its effects pool and keeps pointers into it.
    if (size <= cap) {
        if (zero && size > old)
            std::memset(ptr(p + old), 0, size - old);
        wr32(p - kHdr, size);
        return p;
    }
    uint32_t q = heap_alloc(size, zero);
    if (!q)
        return 0;
    std::memcpy(ptr(q), ptr(p), std::min(old, size));
    heap_free(p);
    return q;
}

} // namespace rt
