#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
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
    // Every guest byte range the code was lifted from, as {start, length}: the result holds for as long as
    // these bytes do not change.
    std::vector<std::pair<uint32_t, uint32_t>> spans;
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

// Copies up to n bytes of guest code at addr to out; returns how many could be read.
using CodeReader = std::function<size_t(uint32_t addr, uint8_t *out, size_t n)>;

struct LiftOptions {
    int max_insns = 256;
    // Direct jumps and conditional branches forward of the start stay in the function (lift_region).
    bool region = false;
    // With region: direct calls continue in the callee too, and its return to the call site stays in the
    // function when the return address on the stack is still that one.
    bool inline_calls = false;
    // Exits to a known address skip computing the flags the code there overwrites before reading.
    bool flag_liveness = false;
    // Exits continue straight in the compiled code found in `void *recomp_fn_table[1ull << 32]` at the
    // next eip, and return only when that is null.
    bool link = false;
};

LiftResult lift_code(llvm::Module &m, uint32_t addr, const CodeReader &read, const std::string &name,
                     const LiftOptions &opt);

} // namespace recomp
