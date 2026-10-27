// DirectDraw, only as far as the game's DirectX version check and video memory query use it.
#include "win32.h"

#include "com.h"

namespace w32 {

using namespace rt;

namespace {

uint32_t g_dd7_vt;

W32(GetAvailableVidMem) {
    // 256 MB, the most 2004-era code can be trusted with.
    if (a[2])
        wr32(a[2], 256u << 20);
    if (a[3])
        wr32(a[3], 240u << 20);
    return 0;
}

W32(DirectDrawCreateEx) {
    if (!g_dd7_vt) {
        std::vector<ComMethod> m(30, ComMethod{"?", nullptr, 0});
        const char *names[30] = {"QueryInterface", "AddRef", "Release", "Compact", "CreateClipper", "CreatePalette",
                                 "CreateSurface", "DuplicateSurface", "EnumDisplayModes", "EnumSurfaces",
                                 "FlipToGDISurface", "GetCaps", "GetDisplayMode", "GetFourCCCodes", "GetGDISurface",
                                 "GetMonitorFrequency", "GetScanLine", "GetVerticalBlankStatus", "Initialize",
                                 "RestoreDisplayMode", "SetCooperativeLevel", "SetDisplayMode",
                                 "WaitForVerticalBlank", "GetAvailableVidMem", "GetSurfaceFromDC",
                                 "RestoreAllSurfaces", "TestCooperativeLevel", "GetDeviceIdentifier", "StartModeTest",
                                 "EvaluateMode"};
        for (int i = 0; i < 30; i++)
            m[i].name = names[i];
        m[0] = {"QueryInterface", com_qi_self, 3};
        m[1] = {"AddRef", com_addref, 1};
        m[2] = {"Release", com_release, 1};
        m[23] = {"GetAvailableVidMem", GetAvailableVidMem, 4};
        g_dd7_vt = com_vtable("IDirectDraw7", m, 30);
    }
    wr32(a[1], com_new(g_dd7_vt, 0));
    log("DirectDrawCreateEx");
    return 0;
}

const HleDef kDefs[] = {
    {"ddraw.dll", "DirectDrawCreateEx", DirectDrawCreateEx, 4},
};

} // namespace

void register_ddraw() { hle_register(kDefs, sizeof(kDefs) / sizeof(kDefs[0])); }

} // namespace w32
