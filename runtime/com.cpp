#include "com.h"

#include "heap.h"
#include "mem.h"

#include <string>

namespace rt {

uint32_t com_vtable(const char *iface, const std::vector<ComMethod> &methods, int total) {
    uint32_t vt = heap_alloc(uint32_t(4 * total), true);
    for (int i = 0; i < total; i++) {
        std::string name = std::string(iface) + "::";
        if (i < int(methods.size()) && methods[i].fn) {
            name += methods[i].name;
            wr32(vt + 4 * i, hle_thunk_fn(strdup(name.c_str()), methods[i].fn, methods[i].nargs));
        } else {
            name += i < int(methods.size()) ? methods[i].name : ("method" + std::to_string(i));
            wr32(vt + 4 * i, hle_thunk_fn(strdup(name.c_str()), nullptr, 0));
        }
    }
    return vt;
}

uint32_t com_new(uint32_t vtable, uint32_t extra) {
    uint32_t o = heap_alloc(kComHdr + extra, true);
    wr32(o, vtable);
    wr32(o + 4, 1);
    return o;
}

uint32_t com_addref(Ctx &, const uint32_t *a) {
    uint32_t n = rd32(a[0] + 4) + 1;
    wr32(a[0] + 4, n);
    return n;
}

uint32_t com_release(Ctx &, const uint32_t *a) {
    uint32_t n = rd32(a[0] + 4) - 1;
    wr32(a[0] + 4, n);
    return n; // objects are never freed; the guest may still hold stale pointers in 2004-era code
}

uint32_t com_qi_self(Ctx &c, const uint32_t *a) {
    wr32(a[2], a[0]);
    com_addref(c, a);
    return 0;
}

} // namespace rt
