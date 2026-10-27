// Native implementations of OS DLL functions. Guest imports of these resolve to thunk addresses in the
// HLE region; the dispatcher calls the native function when execution reaches one.
#pragma once

#include "cpu.h"

#include <cstdint>
#include <string>

namespace rt {

// args points at the first stack argument (just above the return address).
using HleFn = uint32_t (*)(Ctx &c, const uint32_t *args);

constexpr int kCdecl = -1;

struct HleDef {
    const char *dll; // lowercase, with .dll
    const char *name;
    HleFn fn;
    int nargs; // stdcall argument count, or kCdecl when the caller cleans up
};

void hle_register(const HleDef *defs, size_t n);
// Thunk for dll!name; unknown functions get a stub that reports the call and stops.
uint32_t hle_thunk(const std::string &dll, const std::string &name);
uint32_t hle_thunk_ordinal(const std::string &dll, uint16_t ordinal);
// True when dll!name (or "#ordinal") has a native implementation.
bool hle_has(const std::string &dll, const std::string &name);
// Thunk for a native function that is not exported by any DLL (COM methods, internal callbacks).
uint32_t hle_thunk_fn(const char *name, HleFn fn, int nargs);
// True when dll is implemented natively rather than loaded as a guest image.
bool hle_is_native_dll(const std::string &dll);

inline bool hle_is_thunk(uint32_t eip) { return eip >= 0xFFF00000u && eip < 0xFFFF0000u; }
// Executes the HLE call at c.eip and returns to the guest caller.
void hle_call(Ctx &c);
// Name of the native function running on this thread, or nullptr.
const char *hle_current();

std::string lower(std::string s);

} // namespace rt
