// Static code discovery in a mapped PE image, for compiling blocks before the guest first runs them.
#pragma once

#include <cstdint>
#include <vector>

namespace rt {

// Block starts reachable from the entry point and from code addresses found in data sections,
// instruction operands and jump tables, entry point first. Pointers are only taken as code in the
// executable section holding the entry point and in sections named _rwcseg; direct jumps and calls are
// followed into any executable section.
std::vector<uint32_t> discover_blocks(uint32_t image_base, uint32_t entry);

} // namespace rt
