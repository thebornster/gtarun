// Native COM objects visible to the guest: a guest-memory object whose first field points at a guest
// vtable of HLE thunks. Mods that hook vtable slots patch the guest table like on Windows.
#pragma once

#include "hle.h"

#include <cstdint>
#include <vector>

namespace rt {

struct ComMethod {
    const char *name;
    HleFn fn; // nullptr: calling it stops with a report
    int nargs; // including this
};

// Builds a vtable once; methods after the given list up to total are unimplemented stubs.
uint32_t com_vtable(const char *iface, const std::vector<ComMethod> &methods, int total);
// Allocates an object with refcount 1 and extra zeroed bytes after the header ([0] vtable, [4] refcount).
uint32_t com_new(uint32_t vtable, uint32_t extra);
// Default IUnknown methods operating on the header refcount.
uint32_t com_addref(Ctx &c, const uint32_t *a);
uint32_t com_release(Ctx &c, const uint32_t *a);
uint32_t com_qi_self(Ctx &c, const uint32_t *a);

constexpr uint32_t kComHdr = 8;

} // namespace rt
