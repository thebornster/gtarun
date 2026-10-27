// Guest heap behind HeapAlloc, LocalAlloc and GlobalAlloc. Blocks are 16-byte aligned with a header
// holding the size, so HeapSize and HeapReAlloc work on any block.
#pragma once

#include <cstdint>

namespace rt {

uint32_t heap_alloc(uint32_t size, bool zero);
uint32_t heap_realloc(uint32_t p, uint32_t size, bool zero);
bool heap_free(uint32_t p);
// Requested size of the block, or 0xFFFFFFFF for an invalid pointer.
uint32_t heap_size(uint32_t p);

} // namespace rt
