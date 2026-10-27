// Block JIT: lifts guest code at an address on first use and caches the compiled host function.
#pragma once

#include "cpu.h"

#include <cstdint>
#include <string>

namespace rt {

void jit_init();
// Loads compiled blocks from a cache file and appends new ones to it. Call before running guest code.
void jit_open_cache(const std::string &path);
// Compiled block starting at eip, or nullptr when its first instruction is not liftable and must be
// interpreted.
GuestFn jit_block(uint32_t eip);
// Guest bytes covered by the block at eip, once jit_block has compiled it.
uint32_t jit_block_len(uint32_t eip);

struct JitStats {
    uint64_t blocks = 0;
    uint64_t insns = 0;
    uint64_t interp_sites = 0;
    double compile_ms = 0;
    uint64_t cached = 0;   // blocks loaded from the cache file
    uint64_t hot = 0;      // blocks recompiled at tier 2
    double hot_ms = 0;     // background compile time
};
JitStats jit_stats();

} // namespace rt
