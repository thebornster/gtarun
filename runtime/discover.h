// Static code discovery in a mapped PE image, for compiling blocks before the guest first runs them.
#pragma once

#include <cstdint>
#include <vector>

namespace rt {

// Block starts reachable from the entry point and exports and from code addresses found in data
// sections, instruction operands and jump tables, entry point first. Pointers are only taken as code in
// executable sections holding the entry point or an export and in sections named _rwcseg; direct jumps
// and calls are followed into any executable section.
std::vector<uint32_t> discover_blocks(uint32_t image_base, uint32_t entry, const std::vector<uint32_t> &exports = {});

struct Discovered {
    std::vector<uint32_t> blocks;    // as discover_blocks returns them
    std::vector<uint32_t> functions; // the blocks reached through a direct call or a code pointer
};
Discovered discover_code(uint32_t image_base, uint32_t entry, const std::vector<uint32_t> &exports = {});

} // namespace rt
