// Tier 0: executes single guest instructions in Unicorn, sharing guest memory with translated code.
#pragma once

#include "cpu.h"

#include <vector>

namespace rt {

// Runs the instruction at c.eip. Returns the raised exception vector, or -1 when none.
int interp_step(Ctx &c);

// A guest write seen by interp_step: where, and the bytes it replaced.
struct WriteRec {
    uint32_t addr, size;
    uint8_t old[16];
};
// While log is set, interp_step on this thread appends every guest write to it.
void interp_record_writes(std::vector<WriteRec> *log);

} // namespace rt
