// Tier 0: executes single guest instructions in Unicorn, sharing guest memory with translated code.
#pragma once

#include "cpu.h"

namespace rt {

// Runs the instruction at c.eip. Returns the raised exception vector, or -1 when none.
int interp_step(Ctx &c);

} // namespace rt
