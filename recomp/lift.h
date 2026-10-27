#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace llvm {
class Function;
class Module;
} // namespace llvm

namespace recomp {

struct LiftResult {
    llvm::Function *fn = nullptr; // nullptr on failure
    uint32_t end = 0;             // guest address after the last lifted instruction
    int insns = 0;
    std::vector<uint32_t> addrs; // the instructions lifted
    std::string err;
};

// Lifts straight-line guest code at `addr` into `void name(Ctx *, uint8_t *mem)`. Lifting stops after
// the first control transfer, after max_insns, or at the end of `code`. On return ctx->eip holds the
// next guest address. Faults call `void recomp_raise(Ctx *, uint8_t *, uint32_t vector)` with eip at
// the faulting instruction and no state modified by it.
LiftResult lift_block(llvm::Module &m, uint32_t addr, const uint8_t *code, size_t len, const std::string &name,
                      int max_insns);

// Like lift_block, but direct jumps and conditional branches to addresses in [addr, addr + len) stay in
// the function, so loops run without returning. Up to max_insns instructions in all; an unsupported
// instruction ends the paths that reach it.
LiftResult lift_region(llvm::Module &m, uint32_t addr, const uint8_t *code, size_t len, const std::string &name,
                       int max_insns);

} // namespace recomp
