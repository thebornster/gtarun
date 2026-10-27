// Block JIT: lifts guest code at an address on first use and caches the compiled host function.
#pragma once

#include "cpu.h"

#include <cstdint>
#include <string>
#include <vector>

namespace rt {

void jit_init();
// Loads compiled blocks from a cache file and appends new ones to it. Call before running guest code.
void jit_open_cache(const std::string &path);
// Compiles the blocks at eips on background threads before the guest first runs them. They join the
// cache file and are used like its blocks, only while the guest bytes still match.
void jit_precompile(std::vector<uint32_t> eips);
// Compiles the functions at eips like hot code, with full optimization, once jit_precompile's blocks are
// done. They replace those blocks, also where the guest already runs them.
void jit_precompile_functions(std::vector<uint32_t> eips);
// Compiled code returns to the dispatcher after every block instead of continuing in the next one, so it
// sees each block (tracing, verification, stop addresses). Call before jit_block.
void jit_no_link();
// Compiled block starting at eip, or nullptr when its first instruction is not liftable and must be
// interpreted.
GuestFn jit_block(uint32_t eip);
// Guest bytes covered by the block at eip, once jit_block has compiled it.
uint32_t jit_block_len(uint32_t eip);
// Remembers the instructions of each block lifted from now on, for jit_block_has.
void jit_track_insns();
// Whether the block at eip runs the instruction at addr itself: 1 or 0, or -1 when not tracked.
int jit_block_has(uint32_t eip, uint32_t addr);

struct JitStats {
    uint64_t blocks = 0;
    uint64_t insns = 0;
    uint64_t interp_sites = 0;
    double compile_ms = 0;
    uint64_t cached = 0;   // blocks loaded from the cache file
    uint64_t hot = 0;      // blocks recompiled at tier 2
    double hot_ms = 0;     // background compile time
    uint64_t precompiled = 0; // blocks compiled ahead of first use
    uint64_t optimized = 0;   // functions compiled at tier 2 ahead of first use
};
JitStats jit_stats();

} // namespace rt
