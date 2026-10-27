// Guest execution loop: runs translated blocks, HLE thunks and interpreted instructions.
#pragma once

#include "cpu.h"

#include <cstdint>
#include <initializer_list>

namespace rt {

// Address guest code returns to when a native caller's guest call is done.
constexpr uint32_t kSentinel = 0xFFF00000u;

struct RunOptions {
    bool interp_only = false; // tier 0 for everything (reference mode for tests)
    bool trace = false;       // log every block entry
    uint32_t stop_at = 0;     // exit when execution reaches this address
};
extern RunOptions g_run;

void dispatch_init();
// Calls guest function fn with stdcall/cdecl args and returns eax. All other registers are restored.
uint32_t call_guest(Ctx &c, uint32_t fn, std::initializer_list<uint32_t> args);
// Runs until the guest returns to kSentinel.
void run(Ctx &c);

struct DispatchStats {
    uint64_t blocks = 0;
    uint64_t interp = 0;
    uint64_t hle = 0;
};
DispatchStats dispatch_stats();

} // namespace rt
