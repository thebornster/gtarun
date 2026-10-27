// Block JIT: lifts guest code at an address on first use and caches the compiled host function.
#pragma once

#include "cpu.h"

#include <cstdint>

namespace rt {

void jit_init();
// Compiled block starting at eip, or nullptr when its first instruction is not liftable and must be
// interpreted.
GuestFn jit_block(uint32_t eip);

struct JitStats {
    uint64_t blocks = 0;
    uint64_t insns = 0;
    uint64_t interp_sites = 0;
    double compile_ms = 0;
};
JitStats jit_stats();

} // namespace rt
