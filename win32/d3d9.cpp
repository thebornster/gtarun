// Direct3D 9 bridge: guest COM objects whose methods call a native d3d9 (DXVK on MoltenVK), loaded at
// runtime. Struct layouts match between the 32-bit guest and the host except where they hold pointers or
// window handles; those are translated here. Locked memory is shadowed in guest memory.
#include "win32.h"

#include "com.h"
#include "heap.h"

#include <d3d9.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <vector>
#include <map>
#include <mutex>
#include <unordered_map>

namespace w32 {

using namespace rt;

namespace {

enum Kind {
    K_D3D, K_DEVICE, K_SWAPCHAIN, K_TEXTURE, K_CUBE, K_VOLUME, K_SURFACE, K_VB, K_IB, K_DECL, K_VS, K_PS,
    K_STATEBLOCK, K_QUERY, K_COUNT
};

struct LockScratch {
    uint32_t guest = 0, size = 0;
    void *host = nullptr;
    uint32_t bytes = 0, flags = 0;
};

// Native side of a guest object, referenced from the guest object at kComHdr.
struct Wrap {
    IUnknown *host = nullptr;
    uint32_t guest = 0;
    Kind kind = K_D3D;
    uint32_t shadow = 0, shadow_size = 0;          // vertex/index buffers: persistent guest copy
    uint32_t lock_off = 0, lock_len = 0, lock_flags = 0;
    void *lock_host = nullptr;
    std::map<uint32_t, LockScratch> scratch;        // surfaces and texture levels, by face << 16 | level
};

std::recursive_mutex g_m;
std::unordered_map<void *, Wrap *> g_by_host;
uint32_t g_vt[K_COUNT];
uint32_t g_device_hwnd; // guest focus window passed to CreateDevice

Wrap *W(uint32_t g) {
    uint64_t p;
    std::memcpy(&p, ptr(g + kComHdr), 8);
    return reinterpret_cast<Wrap *>(p);
}
template <class T> T *H(uint32_t g) { return g ? static_cast<T *>(W(g)->host) : nullptr; }
template <class T> T *P(uint32_t g) { return g ? reinterpret_cast<T *>(ptr(g)) : nullptr; }
float F(uint32_t bits) {
    float f;
    std::memcpy(&f, &bits, 4);
    return f;
}

// Guest object for a host interface, reusing the existing one so pointers compare equal. Wrappers are
// never freed: the guest keeps using objects whose public refcount it dropped to zero while the device
// still holds them (render targets, back buffers). A host address reused by another interface gets a new
// wrapper.
uint32_t wrap(void *host, Kind kind) {
    if (!host)
        return 0;
    std::lock_guard<std::recursive_mutex> l(g_m);
    auto it = g_by_host.find(host);
    if (it != g_by_host.end() && it->second->kind == kind)
        return it->second->guest;
    uint32_t g = com_new(g_vt[kind], 8);
    auto *w = new Wrap();
    w->host = static_cast<IUnknown *>(host);
    w->guest = g;
    w->kind = kind;
    uint64_t p = reinterpret_cast<uint64_t>(w);
    std::memcpy(ptr(g + kComHdr), &p, 8);
    g_by_host[host] = w;
    return g;
}

uint32_t put_obj(uint32_t out, HRESULT hr, void *host, Kind kind) {
    if (out)
        wr32(out, SUCCEEDED(hr) ? wrap(host, kind) : 0);
    return uint32_t(hr);
}

Kind texture_kind(IDirect3DBaseTexture9 *t) {
    switch (t->GetType()) {
    case D3DRTYPE_CUBETEXTURE: return K_CUBE;
    case D3DRTYPE_VOLUMETEXTURE: return K_VOLUME;
    default: return K_TEXTURE;
    }
}

// --- IUnknown ------------------------------------------------------------------------------------------

W32(Unk_QueryInterface) {
    static const uint32_t iids[K_COUNT] = {
        0x81BDCBCA, 0xD0223B96, 0x794950F2, 0x85C31227, 0xFFF32F81, 0x2518526C, 0x0CFBAF3A, 0xB64BB1B5,
        0x7C9DD65E, 0xDD13C59C, 0xEFC5557E, 0x6D3BDBDC, 0xB07C4FE5, 0xD9771460};
    uint32_t iid = rd32(a[1]);
    Wrap *w = W(a[0]);
    // IUnknown, the object's own interface, or a base (IDirect3DResource9, IDirect3DBaseTexture9).
    if (iid == 0 || iid == iids[w->kind] || iid == 0x05EEC05D || iid == 0x580CA87E) {
        w->host->AddRef();
        wr32(a[2], a[0]);
        return 0;
    }
    log("d3d9: QueryInterface %08x on kind %d unsupported", iid, w->kind);
    wr32(a[2], 0);
    return uint32_t(E_NOINTERFACE);
}

W32(Unk_AddRef) { return W(a[0])->host->AddRef(); }

W32(Unk_Release) {
    Wrap *w = W(a[0]);
    ULONG n = w->host->Release();
    if (n == 0) {
        // Lock copies are recreated on the next lock if the object is still alive.
        std::lock_guard<std::recursive_mutex> l(g_m);
        if (w->shadow)
            heap_free(w->shadow);
        w->shadow = w->shadow_size = 0;
        for (auto &[k, s] : w->scratch)
            heap_free(s.guest);
        w->scratch.clear();
    }
    return n;
}

// --- IDirect3DResource9 (shared by surfaces, textures and buffers) -------------------------------------

W32(Res_GetDevice) {
    IDirect3DDevice9 *d = nullptr;
    HRESULT hr = H<IDirect3DResource9>(a[0])->GetDevice(&d);
    return put_obj(a[1], hr, d, K_DEVICE);
}
W32(Res_SetPrivateData) {
    return H<IDirect3DResource9>(a[0])->SetPrivateData(*P<GUID>(a[1]), P<void>(a[2]), a[3], a[4] & ~1u);
}
W32(Res_GetPrivateData) { return H<IDirect3DResource9>(a[0])->GetPrivateData(*P<GUID>(a[1]), P<void>(a[2]), P<DWORD>(a[3])); }
W32(Res_FreePrivateData) { return H<IDirect3DResource9>(a[0])->FreePrivateData(*P<GUID>(a[1])); }
W32(Res_SetPriority) { return H<IDirect3DResource9>(a[0])->SetPriority(a[1]); }
W32(Res_GetPriority) { return H<IDirect3DResource9>(a[0])->GetPriority(); }
W32(Res_PreLoad) {
    H<IDirect3DResource9>(a[0])->PreLoad();
    return 0;
}
W32(Res_GetType) { return H<IDirect3DResource9>(a[0])->GetType(); }

const std::vector<ComMethod> kResource = {
    {"QueryInterface", Unk_QueryInterface, 3}, {"AddRef", Unk_AddRef, 1},
    {"Release", Unk_Release, 1},               {"GetDevice", Res_GetDevice, 2},
    {"SetPrivateData", Res_SetPrivateData, 5}, {"GetPrivateData", Res_GetPrivateData, 4},
    {"FreePrivateData", Res_FreePrivateData, 2}, {"SetPriority", Res_SetPriority, 2},
    {"GetPriority", Res_GetPriority, 1},       {"PreLoad", Res_PreLoad, 1},
    {"GetType", Res_GetType, 1},
};

std::vector<ComMethod> operator+(std::vector<ComMethod> a, const std::vector<ComMethod> &b) {
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

// --- locking ---------------------------------------------------------------------------------------------

bool block_compressed(D3DFORMAT f) {
    return f == D3DFMT_DXT1 || f == D3DFMT_DXT2 || f == D3DFMT_DXT3 || f == D3DFMT_DXT4 || f == D3DFMT_DXT5;
}

// Guest-visible LockRect: the host locks the requested rect; the guest gets a scratch copy with the same
// pitch, written back on unlock.
uint32_t lock_rect(Wrap *w, uint32_t key, const D3DSURFACE_DESC &desc, uint32_t out, const RECT *rect,
                   uint32_t flags, HRESULT hr, const D3DLOCKED_RECT &lr) {
    if (FAILED(hr))
        return uint32_t(hr);
    uint32_t h = rect ? uint32_t(rect->bottom - rect->top) : desc.Height;
    uint32_t rows = block_compressed(desc.Format) ? (h + 3) / 4 : h;
    uint32_t bytes = uint32_t(lr.Pitch) * rows;
    std::lock_guard<std::recursive_mutex> l(g_m);
    LockScratch &s = w->scratch[key];
    if (s.size < bytes) {
        if (s.guest)
            heap_free(s.guest);
        s.guest = heap_alloc(bytes, false);
        s.size = bytes;
    }
    s.host = lr.pBits;
    s.bytes = bytes;
    s.flags = flags;
    if (!(flags & D3DLOCK_DISCARD))
        std::memcpy(ptr(s.guest), lr.pBits, bytes);
    wr32(out, uint32_t(lr.Pitch));
    wr32(out + 4, s.guest);
    return 0;
}

void unlock_rect(Wrap *w, uint32_t key) {
    std::lock_guard<std::recursive_mutex> l(g_m);
    auto it = w->scratch.find(key);
    if (it == w->scratch.end() || !it->second.host)
        return;
    LockScratch &s = it->second;
    if (!(s.flags & D3DLOCK_READONLY))
        std::memcpy(s.host, ptr(s.guest), s.bytes);
    s.host = nullptr;
}

// --- IDirect3DSurface9 ------------------------------------------------------------------------------------

W32(Surf_GetContainer) {
    void *container = nullptr;
    HRESULT hr = H<IDirect3DSurface9>(a[0])->GetContainer(*P<GUID>(a[1]), &container);
    if (FAILED(hr)) {
        wr32(a[2], 0);
        return uint32_t(hr);
    }
    std::lock_guard<std::recursive_mutex> l(g_m);
    auto it = g_by_host.find(container);
    wr32(a[2], it != g_by_host.end() ? it->second->guest : 0);
    return 0;
}
W32(Surf_GetDesc) { return H<IDirect3DSurface9>(a[0])->GetDesc(P<D3DSURFACE_DESC>(a[1])); }
W32(Surf_LockRect) {
    auto *s = H<IDirect3DSurface9>(a[0]);
    D3DSURFACE_DESC d;
    s->GetDesc(&d);
    D3DLOCKED_RECT lr{};
    HRESULT hr = s->LockRect(&lr, P<RECT>(a[2]), a[3]);
    return lock_rect(W(a[0]), 0, d, a[1], P<RECT>(a[2]), a[3], hr, lr);
}
W32(Surf_UnlockRect) {
    unlock_rect(W(a[0]), 0);
    return H<IDirect3DSurface9>(a[0])->UnlockRect();
}

// --- textures ---------------------------------------------------------------------------------------------

W32(Tex_SetLOD) { return H<IDirect3DBaseTexture9>(a[0])->SetLOD(a[1]); }
W32(Tex_GetLOD) { return H<IDirect3DBaseTexture9>(a[0])->GetLOD(); }
W32(Tex_GetLevelCount) { return H<IDirect3DBaseTexture9>(a[0])->GetLevelCount(); }
W32(Tex_SetAutoGenFilterType) { return H<IDirect3DBaseTexture9>(a[0])->SetAutoGenFilterType(D3DTEXTUREFILTERTYPE(a[1])); }
W32(Tex_GetAutoGenFilterType) { return H<IDirect3DBaseTexture9>(a[0])->GetAutoGenFilterType(); }
W32(Tex_GenerateMipSubLevels) {
    H<IDirect3DBaseTexture9>(a[0])->GenerateMipSubLevels();
    return 0;
}

const std::vector<ComMethod> kBaseTexture = {
    {"SetLOD", Tex_SetLOD, 2},
    {"GetLOD", Tex_GetLOD, 1},
    {"GetLevelCount", Tex_GetLevelCount, 1},
    {"SetAutoGenFilterType", Tex_SetAutoGenFilterType, 2},
    {"GetAutoGenFilterType", Tex_GetAutoGenFilterType, 1},
    {"GenerateMipSubLevels", Tex_GenerateMipSubLevels, 1},
};

W32(Tex2_GetLevelDesc) { return H<IDirect3DTexture9>(a[0])->GetLevelDesc(a[1], P<D3DSURFACE_DESC>(a[2])); }
W32(Tex2_GetSurfaceLevel) {
    IDirect3DSurface9 *s = nullptr;
    HRESULT hr = H<IDirect3DTexture9>(a[0])->GetSurfaceLevel(a[1], &s);
    return put_obj(a[2], hr, s, K_SURFACE);
}
W32(Tex2_LockRect) {
    auto *t = H<IDirect3DTexture9>(a[0]);
    D3DSURFACE_DESC d;
    t->GetLevelDesc(a[1], &d);
    D3DLOCKED_RECT lr{};
    HRESULT hr = t->LockRect(a[1], &lr, P<RECT>(a[3]), a[4]);
    return lock_rect(W(a[0]), a[1], d, a[2], P<RECT>(a[3]), a[4], hr, lr);
}
W32(Tex2_UnlockRect) {
    unlock_rect(W(a[0]), a[1]);
    return H<IDirect3DTexture9>(a[0])->UnlockRect(a[1]);
}
W32(Tex2_AddDirtyRect) { return H<IDirect3DTexture9>(a[0])->AddDirtyRect(P<RECT>(a[1])); }

W32(Cube_GetLevelDesc) { return H<IDirect3DCubeTexture9>(a[0])->GetLevelDesc(a[1], P<D3DSURFACE_DESC>(a[2])); }
W32(Cube_GetCubeMapSurface) {
    IDirect3DSurface9 *s = nullptr;
    HRESULT hr = H<IDirect3DCubeTexture9>(a[0])->GetCubeMapSurface(D3DCUBEMAP_FACES(a[1]), a[2], &s);
    return put_obj(a[3], hr, s, K_SURFACE);
}
W32(Cube_LockRect) {
    auto *t = H<IDirect3DCubeTexture9>(a[0]);
    D3DSURFACE_DESC d;
    t->GetLevelDesc(a[2], &d);
    D3DLOCKED_RECT lr{};
    HRESULT hr = t->LockRect(D3DCUBEMAP_FACES(a[1]), a[2], &lr, P<RECT>(a[4]), a[5]);
    return lock_rect(W(a[0]), a[1] << 16 | a[2], d, a[3], P<RECT>(a[4]), a[5], hr, lr);
}
W32(Cube_UnlockRect) {
    unlock_rect(W(a[0]), a[1] << 16 | a[2]);
    return H<IDirect3DCubeTexture9>(a[0])->UnlockRect(D3DCUBEMAP_FACES(a[1]), a[2]);
}
W32(Cube_AddDirtyRect) { return H<IDirect3DCubeTexture9>(a[0])->AddDirtyRect(D3DCUBEMAP_FACES(a[1]), P<RECT>(a[2])); }

// --- vertex and index buffers ------------------------------------------------------------------------------

// The guest writes into a persistent shadow; unlock copies the locked range to the host buffer.
template <class T, class Desc> uint32_t buf_lock(const uint32_t *a) {
    Wrap *w = W(a[0]);
    T *b = static_cast<T *>(w->host);
    Desc d;
    b->GetDesc(&d);
    uint32_t off = a[1], len = a[2] ? a[2] : d.Size - std::min(a[1], d.Size);
    void *hp = nullptr;
    HRESULT hr = b->Lock(off, a[2], &hp, a[4]);
    if (FAILED(hr))
        return uint32_t(hr);
    std::lock_guard<std::recursive_mutex> l(g_m);
    if (!w->shadow) {
        w->shadow = heap_alloc(d.Size, true);
        w->shadow_size = d.Size;
    }
    w->lock_off = off;
    w->lock_len = len;
    w->lock_flags = a[4];
    w->lock_host = hp;
    wr32(a[3], w->shadow + off);
    return 0;
}

template <class T> uint32_t buf_unlock(const uint32_t *a) {
    Wrap *w = W(a[0]);
    {
        std::lock_guard<std::recursive_mutex> l(g_m);
        if (w->lock_host && !(w->lock_flags & D3DLOCK_READONLY))
            std::memcpy(w->lock_host, ptr(w->shadow + w->lock_off), w->lock_len);
        w->lock_host = nullptr;
    }
    return static_cast<T *>(w->host)->Unlock();
}

W32(VB_Lock) { return buf_lock<IDirect3DVertexBuffer9, D3DVERTEXBUFFER_DESC>(a); }
W32(VB_Unlock) { return buf_unlock<IDirect3DVertexBuffer9>(a); }
W32(VB_GetDesc) { return H<IDirect3DVertexBuffer9>(a[0])->GetDesc(P<D3DVERTEXBUFFER_DESC>(a[1])); }
W32(IB_Lock) { return buf_lock<IDirect3DIndexBuffer9, D3DINDEXBUFFER_DESC>(a); }
W32(IB_Unlock) { return buf_unlock<IDirect3DIndexBuffer9>(a); }
W32(IB_GetDesc) { return H<IDirect3DIndexBuffer9>(a[0])->GetDesc(P<D3DINDEXBUFFER_DESC>(a[1])); }

// --- small interfaces --------------------------------------------------------------------------------------

template <class T> uint32_t get_device(const uint32_t *a) {
    IDirect3DDevice9 *d = nullptr;
    HRESULT hr = H<T>(a[0])->GetDevice(&d);
    return put_obj(a[1], hr, d, K_DEVICE);
}

W32(Decl_GetDevice) { return get_device<IDirect3DVertexDeclaration9>(a); }
W32(Decl_GetDeclaration) {
    return H<IDirect3DVertexDeclaration9>(a[0])->GetDeclaration(P<D3DVERTEXELEMENT9>(a[1]), P<UINT>(a[2]));
}
W32(VS_GetDevice) { return get_device<IDirect3DVertexShader9>(a); }
W32(VS_GetFunction) { return H<IDirect3DVertexShader9>(a[0])->GetFunction(P<void>(a[1]), P<UINT>(a[2])); }
W32(PS_GetDevice) { return get_device<IDirect3DPixelShader9>(a); }
W32(PS_GetFunction) { return H<IDirect3DPixelShader9>(a[0])->GetFunction(P<void>(a[1]), P<UINT>(a[2])); }
W32(SB_GetDevice) { return get_device<IDirect3DStateBlock9>(a); }
W32(SB_Capture) { return H<IDirect3DStateBlock9>(a[0])->Capture(); }
W32(SB_Apply) { return H<IDirect3DStateBlock9>(a[0])->Apply(); }
W32(Q_GetDevice) { return get_device<IDirect3DQuery9>(a); }
W32(Q_GetType) { return H<IDirect3DQuery9>(a[0])->GetType(); }
W32(Q_GetDataSize) { return H<IDirect3DQuery9>(a[0])->GetDataSize(); }
W32(Q_Issue) { return H<IDirect3DQuery9>(a[0])->Issue(a[1]); }
W32(Q_GetData) { return H<IDirect3DQuery9>(a[0])->GetData(P<void>(a[1]), a[2], a[3]); }

// --- present parameters ------------------------------------------------------------------------------------

// Guest D3DPRESENT_PARAMETERS is 56 bytes with a 4-byte HWND at offset 28. macOS has no exclusive
// fullscreen, so fullscreen requests become a window of the back buffer size.
D3DPRESENT_PARAMETERS pp_in(uint32_t g) {
    D3DPRESENT_PARAMETERS p{};
    p.BackBufferWidth = rd32(g);
    p.BackBufferHeight = rd32(g + 4);
    p.BackBufferFormat = D3DFORMAT(rd32(g + 8));
    p.BackBufferCount = rd32(g + 12);
    p.MultiSampleType = D3DMULTISAMPLE_TYPE(rd32(g + 16));
    p.MultiSampleQuality = rd32(g + 20);
    p.SwapEffect = D3DSWAPEFFECT(rd32(g + 24));
    p.hDeviceWindow = HWND(sdl_window(rd32(g + 28) ? rd32(g + 28) : g_device_hwnd));
    p.Windowed = BOOL(rd32(g + 32));
    p.EnableAutoDepthStencil = BOOL(rd32(g + 36));
    p.AutoDepthStencilFormat = D3DFORMAT(rd32(g + 40));
    p.Flags = rd32(g + 44);
    p.FullScreen_RefreshRateInHz = rd32(g + 48);
    p.PresentationInterval = rd32(g + 52);
    if (!p.Windowed) {
        p.Windowed = TRUE;
        p.FullScreen_RefreshRateInHz = 0;
        window_resize(rd32(g + 28) ? rd32(g + 28) : g_device_hwnd, int(p.BackBufferWidth), int(p.BackBufferHeight));
    }
    return p;
}

void pp_out(uint32_t g, const D3DPRESENT_PARAMETERS &p) {
    wr32(g, p.BackBufferWidth);
    wr32(g + 4, p.BackBufferHeight);
    wr32(g + 8, uint32_t(p.BackBufferFormat));
    wr32(g + 12, p.BackBufferCount);
}

W32(SC_Present) {
    return H<IDirect3DSwapChain9>(a[0])->Present(P<RECT>(a[1]), P<RECT>(a[2]), HWND(a[3] ? sdl_window(a[3]) : nullptr),
                                                nullptr, a[5]);
}
W32(SC_GetFrontBufferData) { return H<IDirect3DSwapChain9>(a[0])->GetFrontBufferData(H<IDirect3DSurface9>(a[1])); }
W32(SC_GetBackBuffer) {
    IDirect3DSurface9 *s = nullptr;
    HRESULT hr = H<IDirect3DSwapChain9>(a[0])->GetBackBuffer(a[1], D3DBACKBUFFER_TYPE(a[2]), &s);
    return put_obj(a[3], hr, s, K_SURFACE);
}
W32(SC_GetRasterStatus) { return H<IDirect3DSwapChain9>(a[0])->GetRasterStatus(P<D3DRASTER_STATUS>(a[1])); }
W32(SC_GetDisplayMode) { return H<IDirect3DSwapChain9>(a[0])->GetDisplayMode(P<D3DDISPLAYMODE>(a[1])); }
W32(SC_GetDevice) { return get_device<IDirect3DSwapChain9>(a); }
W32(SC_GetPresentParameters) {
    D3DPRESENT_PARAMETERS p{};
    HRESULT hr = H<IDirect3DSwapChain9>(a[0])->GetPresentParameters(&p);
    if (SUCCEEDED(hr)) {
        pp_out(a[1], p);
        for (uint32_t o = 16; o < 56; o += 4)
            wr32(a[1] + o, 0);
        wr32(a[1] + 16, p.MultiSampleType);
        wr32(a[1] + 20, p.MultiSampleQuality);
        wr32(a[1] + 24, p.SwapEffect);
        wr32(a[1] + 28, g_device_hwnd);
        wr32(a[1] + 32, uint32_t(p.Windowed));
        wr32(a[1] + 36, uint32_t(p.EnableAutoDepthStencil));
        wr32(a[1] + 40, p.AutoDepthStencilFormat);
        wr32(a[1] + 44, p.Flags);
        wr32(a[1] + 48, p.FullScreen_RefreshRateInHz);
        wr32(a[1] + 52, p.PresentationInterval);
    }
    return uint32_t(hr);
}

// --- IDirect3DDevice9 ----------------------------------------------------------------------------------------

IDirect3DDevice9 *D(uint32_t g) { return H<IDirect3DDevice9>(g); }

W32(Dev_TestCooperativeLevel) { return D(a[0])->TestCooperativeLevel(); }
W32(Dev_GetAvailableTextureMem) { return D(a[0])->GetAvailableTextureMem(); }
W32(Dev_EvictManagedResources) { return D(a[0])->EvictManagedResources(); }
W32(Dev_GetDirect3D) {
    IDirect3D9 *d = nullptr;
    HRESULT hr = D(a[0])->GetDirect3D(&d);
    return put_obj(a[1], hr, d, K_D3D);
}
W32(Dev_GetDeviceCaps) { return D(a[0])->GetDeviceCaps(P<D3DCAPS9>(a[1])); }
W32(Dev_GetDisplayMode) { return D(a[0])->GetDisplayMode(a[1], P<D3DDISPLAYMODE>(a[2])); }
W32(Dev_GetCreationParameters) {
    D3DDEVICE_CREATION_PARAMETERS p{};
    HRESULT hr = D(a[0])->GetCreationParameters(&p);
    wr32(a[1], p.AdapterOrdinal);
    wr32(a[1] + 4, p.DeviceType);
    wr32(a[1] + 8, g_device_hwnd);
    wr32(a[1] + 12, p.BehaviorFlags);
    return uint32_t(hr);
}
W32(Dev_SetCursorProperties) { return D(a[0])->SetCursorProperties(a[1], a[2], H<IDirect3DSurface9>(a[3])); }
W32(Dev_SetCursorPosition) {
    D(a[0])->SetCursorPosition(int(a[1]), int(a[2]), a[3]);
    return 0;
}
W32(Dev_ShowCursor) { return D(a[0])->ShowCursor(BOOL(a[1])); }
W32(Dev_CreateAdditionalSwapChain) {
    D3DPRESENT_PARAMETERS p = pp_in(a[1]);
    IDirect3DSwapChain9 *s = nullptr;
    HRESULT hr = D(a[0])->CreateAdditionalSwapChain(&p, &s);
    pp_out(a[1], p);
    return put_obj(a[2], hr, s, K_SWAPCHAIN);
}
W32(Dev_GetSwapChain) {
    IDirect3DSwapChain9 *s = nullptr;
    HRESULT hr = D(a[0])->GetSwapChain(a[1], &s);
    return put_obj(a[2], hr, s, K_SWAPCHAIN);
}
W32(Dev_GetNumberOfSwapChains) { return D(a[0])->GetNumberOfSwapChains(); }
W32(Dev_Reset) {
    D3DPRESENT_PARAMETERS p = pp_in(a[1]);
    HRESULT hr = D(a[0])->Reset(&p);
    pp_out(a[1], p);
    log("d3d9: Reset %ux%u -> %08x", p.BackBufferWidth, p.BackBufferHeight, uint32_t(hr));
    return uint32_t(hr);
}
// GTARUN_SHOT=<dir> writes every 300th frame there as a BMP, for checking output without the window.
void screenshot(IDirect3DDevice9 *d) {
    static const char *dir = getenv("GTARUN_SHOT");
    static uint32_t frame = 0;
    if (!dir || frame++ % 300)
        return;
    IDirect3DSurface9 *bb = nullptr, *copy = nullptr;
    D3DSURFACE_DESC desc;
    D3DLOCKED_RECT lr;
    if (FAILED(d->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)))
        return;
    bb->GetDesc(&desc);
    if (SUCCEEDED(d->CreateOffscreenPlainSurface(desc.Width, desc.Height, desc.Format, D3DPOOL_SYSTEMMEM, &copy,
                                                 nullptr)) &&
        SUCCEEDED(d->GetRenderTargetData(bb, copy)) && SUCCEEDED(copy->LockRect(&lr, nullptr, D3DLOCK_READONLY))) {
        uint32_t w = desc.Width, h = desc.Height, size = w * h * 4;
        uint8_t hdr[54] = {'B', 'M'};
        auto put = [&](int off, uint32_t v) { std::memcpy(hdr + off, &v, 4); };
        put(2, 54 + size);
        put(10, 54);
        put(14, 40);
        put(18, w);
        put(22, uint32_t(-int32_t(h)));
        put(26, 1 | 32 << 16);
        put(34, size);
        std::string path = std::string(dir) + "/frame" + std::to_string(frame - 1) + ".bmp";
        if (FILE *f = std::fopen(path.c_str(), "wb")) {
            std::fwrite(hdr, 1, sizeof(hdr), f);
            for (uint32_t y = 0; y < h; y++)
                std::fwrite(static_cast<uint8_t *>(lr.pBits) + y * lr.Pitch, 1, w * 4, f);
            std::fclose(f);
            log("d3d9: wrote %s", path.c_str());
        }
        copy->UnlockRect();
    }
    if (copy)
        copy->Release();
    bb->Release();
}

// GTARUN_WATCH=<file>:<addr>:<len>[,<addr>:<len>...] (hex) appends those guest bytes to the file each frame.
// An address can follow pointers: B7CD98@58C@494 reads the pointer at B7CD98, adds 58C, reads that pointer
// and adds 494. A null pointer prints "-".
void watch_memory() {
    static FILE *out = nullptr;
    static std::vector<std::pair<std::vector<uint32_t>, uint32_t>> ranges;
    static uint32_t frame = 0;
    static const bool on = [] {
        const char *e = getenv("GTARUN_WATCH");
        if (!e)
            return false;
        std::string s = e;
        size_t colon = s.find(':');
        if (colon == std::string::npos || !(out = std::fopen(s.substr(0, colon).c_str(), "w")))
            return false;
        for (size_t p = colon + 1; p < s.size();) {
            size_t end = s.find(',', p);
            std::string r = s.substr(p, end - p);
            size_t c = r.find(':');
            if (c != std::string::npos) {
                std::vector<uint32_t> path;
                for (size_t q = 0; q < c;) {
                    size_t at = std::min(r.find('@', q), c);
                    path.push_back(uint32_t(std::stoul(r.substr(q, at - q), nullptr, 16)));
                    q = at + 1;
                }
                ranges.push_back({path, uint32_t(std::stoul(r.substr(c + 1), nullptr, 16))});
            }
            p = end == std::string::npos ? s.size() : end + 1;
        }
        return true;
    }();
    if (!on)
        return;
    std::fprintf(out, "%u", frame++);
    for (auto &[path, len] : ranges) {
        uint32_t addr = path[0];
        for (size_t i = 1; i < path.size() && addr; i++)
            addr = rd32(addr) ? rd32(addr) + path[i] : 0;
        std::fprintf(out, " %08x:", addr);
        if (!addr)
            std::fputc('-', out);
        for (uint32_t i = 0; addr && i < len; i++)
            std::fprintf(out, "%02x", ptr(addr)[i]);
    }
    std::fputc('\n', out);
    std::fflush(out);
}

// Average FPS and the slowest frame of each second, in the window title (and on stderr with GTARUN_FPS).
void count_frame() {
    using clock = std::chrono::steady_clock;
    static const bool print = getenv("GTARUN_FPS");
    static clock::time_point start = clock::now(), last = start;
    static uint32_t frames = 0;
    static double worst = 0;
    auto now = clock::now();
    worst = std::max(worst, std::chrono::duration<double, std::milli>(now - last).count());
    last = now;
    frames++;
    double secs = std::chrono::duration<double>(now - start).count();
    if (secs < 1)
        return;
    char buf[64];
    std::snprintf(buf, sizeof(buf), " - %.0f fps, worst %.1f ms", frames / secs, worst);
    window_status(g_device_hwnd, buf);
    if (print)
        std::fprintf(stderr, "fps %.1f worst %.1f ms\n", frames / secs, worst);
    start = now;
    frames = 0;
    worst = 0;
}

W32(Dev_Present) {
    count_frame();
    screenshot(D(a[0]));
    watch_memory();
    const RECT *dst = P<RECT>(a[2]);
    int32_t r[4];
    RECT box;
    if (!dst && window_present_rect(a[3] ? a[3] : g_device_hwnd, r)) {
        box = {r[0], r[1], r[2], r[3]};
        dst = &box;
    }
    return D(a[0])->Present(P<RECT>(a[1]), dst, HWND(a[3] ? sdl_window(a[3]) : nullptr), nullptr);
}
W32(Dev_GetBackBuffer) {
    IDirect3DSurface9 *s = nullptr;
    HRESULT hr = D(a[0])->GetBackBuffer(a[1], a[2], D3DBACKBUFFER_TYPE(a[3]), &s);
    return put_obj(a[4], hr, s, K_SURFACE);
}
W32(Dev_GetRasterStatus) { return D(a[0])->GetRasterStatus(a[1], P<D3DRASTER_STATUS>(a[2])); }
W32(Dev_SetDialogBoxMode) { return D(a[0])->SetDialogBoxMode(BOOL(a[1])); }
W32(Dev_SetGammaRamp) {
    D(a[0])->SetGammaRamp(a[1], a[2], P<D3DGAMMARAMP>(a[3]));
    return 0;
}
W32(Dev_GetGammaRamp) {
    D(a[0])->GetGammaRamp(a[1], P<D3DGAMMARAMP>(a[2]));
    return 0;
}
W32(Dev_CreateTexture) {
    IDirect3DTexture9 *t = nullptr;
    HRESULT hr = D(a[0])->CreateTexture(a[1], a[2], a[3], a[4], D3DFORMAT(a[5]), D3DPOOL(a[6]), &t, nullptr);
    return put_obj(a[7], hr, t, K_TEXTURE);
}
W32(Dev_CreateVolumeTexture) {
    IDirect3DVolumeTexture9 *t = nullptr;
    HRESULT hr =
        D(a[0])->CreateVolumeTexture(a[1], a[2], a[3], a[4], a[5], D3DFORMAT(a[6]), D3DPOOL(a[7]), &t, nullptr);
    return put_obj(a[8], hr, t, K_VOLUME);
}
W32(Dev_CreateCubeTexture) {
    IDirect3DCubeTexture9 *t = nullptr;
    HRESULT hr = D(a[0])->CreateCubeTexture(a[1], a[2], a[3], D3DFORMAT(a[4]), D3DPOOL(a[5]), &t, nullptr);
    return put_obj(a[6], hr, t, K_CUBE);
}
W32(Dev_CreateVertexBuffer) {
    IDirect3DVertexBuffer9 *b = nullptr;
    HRESULT hr = D(a[0])->CreateVertexBuffer(a[1], a[2], a[3], D3DPOOL(a[4]), &b, nullptr);
    return put_obj(a[5], hr, b, K_VB);
}
W32(Dev_CreateIndexBuffer) {
    IDirect3DIndexBuffer9 *b = nullptr;
    HRESULT hr = D(a[0])->CreateIndexBuffer(a[1], a[2], D3DFORMAT(a[3]), D3DPOOL(a[4]), &b, nullptr);
    return put_obj(a[5], hr, b, K_IB);
}
W32(Dev_CreateRenderTarget) {
    IDirect3DSurface9 *s = nullptr;
    HRESULT hr = D(a[0])->CreateRenderTarget(a[1], a[2], D3DFORMAT(a[3]), D3DMULTISAMPLE_TYPE(a[4]), a[5], BOOL(a[6]),
                                             &s, nullptr);
    return put_obj(a[7], hr, s, K_SURFACE);
}
W32(Dev_CreateDepthStencilSurface) {
    IDirect3DSurface9 *s = nullptr;
    HRESULT hr = D(a[0])->CreateDepthStencilSurface(a[1], a[2], D3DFORMAT(a[3]), D3DMULTISAMPLE_TYPE(a[4]), a[5],
                                                    BOOL(a[6]), &s, nullptr);
    return put_obj(a[7], hr, s, K_SURFACE);
}
W32(Dev_UpdateSurface) {
    return D(a[0])->UpdateSurface(H<IDirect3DSurface9>(a[1]), P<RECT>(a[2]), H<IDirect3DSurface9>(a[3]),
                                  P<POINT>(a[4]));
}
W32(Dev_UpdateTexture) {
    return D(a[0])->UpdateTexture(H<IDirect3DBaseTexture9>(a[1]), H<IDirect3DBaseTexture9>(a[2]));
}
W32(Dev_GetRenderTargetData) {
    return D(a[0])->GetRenderTargetData(H<IDirect3DSurface9>(a[1]), H<IDirect3DSurface9>(a[2]));
}
W32(Dev_GetFrontBufferData) { return D(a[0])->GetFrontBufferData(a[1], H<IDirect3DSurface9>(a[2])); }
W32(Dev_StretchRect) {
    return D(a[0])->StretchRect(H<IDirect3DSurface9>(a[1]), P<RECT>(a[2]), H<IDirect3DSurface9>(a[3]), P<RECT>(a[4]),
                                D3DTEXTUREFILTERTYPE(a[5]));
}
W32(Dev_ColorFill) { return D(a[0])->ColorFill(H<IDirect3DSurface9>(a[1]), P<RECT>(a[2]), a[3]); }
W32(Dev_CreateOffscreenPlainSurface) {
    IDirect3DSurface9 *s = nullptr;
    HRESULT hr = D(a[0])->CreateOffscreenPlainSurface(a[1], a[2], D3DFORMAT(a[3]), D3DPOOL(a[4]), &s, nullptr);
    return put_obj(a[5], hr, s, K_SURFACE);
}
W32(Dev_SetRenderTarget) { return D(a[0])->SetRenderTarget(a[1], H<IDirect3DSurface9>(a[2])); }
W32(Dev_GetRenderTarget) {
    IDirect3DSurface9 *s = nullptr;
    HRESULT hr = D(a[0])->GetRenderTarget(a[1], &s);
    return put_obj(a[2], hr, s, K_SURFACE);
}
W32(Dev_SetDepthStencilSurface) { return D(a[0])->SetDepthStencilSurface(H<IDirect3DSurface9>(a[1])); }
W32(Dev_GetDepthStencilSurface) {
    IDirect3DSurface9 *s = nullptr;
    HRESULT hr = D(a[0])->GetDepthStencilSurface(&s);
    return put_obj(a[1], hr, s, K_SURFACE);
}
W32(Dev_BeginScene) { return D(a[0])->BeginScene(); }
W32(Dev_EndScene) { return D(a[0])->EndScene(); }
W32(Dev_Clear) { return D(a[0])->Clear(a[1], P<D3DRECT>(a[2]), a[3], a[4], F(a[5]), a[6]); }
W32(Dev_SetTransform) { return D(a[0])->SetTransform(D3DTRANSFORMSTATETYPE(a[1]), P<D3DMATRIX>(a[2])); }
W32(Dev_GetTransform) { return D(a[0])->GetTransform(D3DTRANSFORMSTATETYPE(a[1]), P<D3DMATRIX>(a[2])); }
W32(Dev_MultiplyTransform) { return D(a[0])->MultiplyTransform(D3DTRANSFORMSTATETYPE(a[1]), P<D3DMATRIX>(a[2])); }
W32(Dev_SetViewport) { return D(a[0])->SetViewport(P<D3DVIEWPORT9>(a[1])); }
W32(Dev_GetViewport) { return D(a[0])->GetViewport(P<D3DVIEWPORT9>(a[1])); }
W32(Dev_SetMaterial) { return D(a[0])->SetMaterial(P<D3DMATERIAL9>(a[1])); }
W32(Dev_GetMaterial) { return D(a[0])->GetMaterial(P<D3DMATERIAL9>(a[1])); }
W32(Dev_SetLight) { return D(a[0])->SetLight(a[1], P<D3DLIGHT9>(a[2])); }
W32(Dev_GetLight) { return D(a[0])->GetLight(a[1], P<D3DLIGHT9>(a[2])); }
W32(Dev_LightEnable) { return D(a[0])->LightEnable(a[1], BOOL(a[2])); }
W32(Dev_GetLightEnable) { return D(a[0])->GetLightEnable(a[1], P<BOOL>(a[2])); }
W32(Dev_SetClipPlane) { return D(a[0])->SetClipPlane(a[1], P<float>(a[2])); }
W32(Dev_GetClipPlane) { return D(a[0])->GetClipPlane(a[1], P<float>(a[2])); }
W32(Dev_SetRenderState) { return D(a[0])->SetRenderState(D3DRENDERSTATETYPE(a[1]), a[2]); }
W32(Dev_GetRenderState) { return D(a[0])->GetRenderState(D3DRENDERSTATETYPE(a[1]), P<DWORD>(a[2])); }
W32(Dev_CreateStateBlock) {
    IDirect3DStateBlock9 *s = nullptr;
    HRESULT hr = D(a[0])->CreateStateBlock(D3DSTATEBLOCKTYPE(a[1]), &s);
    return put_obj(a[2], hr, s, K_STATEBLOCK);
}
W32(Dev_BeginStateBlock) { return D(a[0])->BeginStateBlock(); }
W32(Dev_EndStateBlock) {
    IDirect3DStateBlock9 *s = nullptr;
    HRESULT hr = D(a[0])->EndStateBlock(&s);
    return put_obj(a[1], hr, s, K_STATEBLOCK);
}
W32(Dev_SetClipStatus) { return D(a[0])->SetClipStatus(P<D3DCLIPSTATUS9>(a[1])); }
W32(Dev_GetClipStatus) { return D(a[0])->GetClipStatus(P<D3DCLIPSTATUS9>(a[1])); }
W32(Dev_GetTexture) {
    IDirect3DBaseTexture9 *t = nullptr;
    HRESULT hr = D(a[0])->GetTexture(a[1], &t);
    return put_obj(a[2], hr, t, t ? texture_kind(t) : K_TEXTURE);
}
W32(Dev_SetTexture) { return D(a[0])->SetTexture(a[1], H<IDirect3DBaseTexture9>(a[2])); }
W32(Dev_GetTextureStageState) {
    return D(a[0])->GetTextureStageState(a[1], D3DTEXTURESTAGESTATETYPE(a[2]), P<DWORD>(a[3]));
}
W32(Dev_SetTextureStageState) { return D(a[0])->SetTextureStageState(a[1], D3DTEXTURESTAGESTATETYPE(a[2]), a[3]); }
W32(Dev_GetSamplerState) { return D(a[0])->GetSamplerState(a[1], D3DSAMPLERSTATETYPE(a[2]), P<DWORD>(a[3])); }
W32(Dev_SetSamplerState) { return D(a[0])->SetSamplerState(a[1], D3DSAMPLERSTATETYPE(a[2]), a[3]); }
W32(Dev_ValidateDevice) { return D(a[0])->ValidateDevice(P<DWORD>(a[1])); }
W32(Dev_SetPaletteEntries) { return D(a[0])->SetPaletteEntries(a[1], P<PALETTEENTRY>(a[2])); }
W32(Dev_GetPaletteEntries) { return D(a[0])->GetPaletteEntries(a[1], P<PALETTEENTRY>(a[2])); }
W32(Dev_SetCurrentTexturePalette) { return D(a[0])->SetCurrentTexturePalette(a[1]); }
W32(Dev_GetCurrentTexturePalette) { return D(a[0])->GetCurrentTexturePalette(P<UINT>(a[1])); }
W32(Dev_SetScissorRect) { return D(a[0])->SetScissorRect(P<RECT>(a[1])); }
W32(Dev_GetScissorRect) { return D(a[0])->GetScissorRect(P<RECT>(a[1])); }
W32(Dev_SetSoftwareVertexProcessing) { return D(a[0])->SetSoftwareVertexProcessing(BOOL(a[1])); }
W32(Dev_GetSoftwareVertexProcessing) { return uint32_t(D(a[0])->GetSoftwareVertexProcessing()); }
W32(Dev_SetNPatchMode) { return D(a[0])->SetNPatchMode(F(a[1])); }
W32(Dev_DrawPrimitive) { return D(a[0])->DrawPrimitive(D3DPRIMITIVETYPE(a[1]), a[2], a[3]); }
W32(Dev_DrawIndexedPrimitive) {
    return D(a[0])->DrawIndexedPrimitive(D3DPRIMITIVETYPE(a[1]), INT(a[2]), a[3], a[4], a[5], a[6]);
}
W32(Dev_DrawPrimitiveUP) { return D(a[0])->DrawPrimitiveUP(D3DPRIMITIVETYPE(a[1]), a[2], P<void>(a[3]), a[4]); }
W32(Dev_DrawIndexedPrimitiveUP) {
    return D(a[0])->DrawIndexedPrimitiveUP(D3DPRIMITIVETYPE(a[1]), a[2], a[3], a[4], P<void>(a[5]), D3DFORMAT(a[6]),
                                           P<void>(a[7]), a[8]);
}
W32(Dev_ProcessVertices) {
    return D(a[0])->ProcessVertices(a[1], a[2], a[3], H<IDirect3DVertexBuffer9>(a[4]),
                                    H<IDirect3DVertexDeclaration9>(a[5]), a[6]);
}
W32(Dev_CreateVertexDeclaration) {
    IDirect3DVertexDeclaration9 *d = nullptr;
    HRESULT hr = D(a[0])->CreateVertexDeclaration(P<D3DVERTEXELEMENT9>(a[1]), &d);
    return put_obj(a[2], hr, d, K_DECL);
}
W32(Dev_SetVertexDeclaration) { return D(a[0])->SetVertexDeclaration(H<IDirect3DVertexDeclaration9>(a[1])); }
W32(Dev_GetVertexDeclaration) {
    IDirect3DVertexDeclaration9 *d = nullptr;
    HRESULT hr = D(a[0])->GetVertexDeclaration(&d);
    return put_obj(a[1], hr, d, K_DECL);
}
W32(Dev_SetFVF) { return D(a[0])->SetFVF(a[1]); }
W32(Dev_GetFVF) { return D(a[0])->GetFVF(P<DWORD>(a[1])); }
W32(Dev_CreateVertexShader) {
    IDirect3DVertexShader9 *s = nullptr;
    HRESULT hr = D(a[0])->CreateVertexShader(P<DWORD>(a[1]), &s);
    return put_obj(a[2], hr, s, K_VS);
}
W32(Dev_SetVertexShader) { return D(a[0])->SetVertexShader(H<IDirect3DVertexShader9>(a[1])); }
W32(Dev_GetVertexShader) {
    IDirect3DVertexShader9 *s = nullptr;
    HRESULT hr = D(a[0])->GetVertexShader(&s);
    return put_obj(a[1], hr, s, K_VS);
}
W32(Dev_SetVertexShaderConstantF) { return D(a[0])->SetVertexShaderConstantF(a[1], P<float>(a[2]), a[3]); }
W32(Dev_GetVertexShaderConstantF) { return D(a[0])->GetVertexShaderConstantF(a[1], P<float>(a[2]), a[3]); }
W32(Dev_SetVertexShaderConstantI) { return D(a[0])->SetVertexShaderConstantI(a[1], P<int>(a[2]), a[3]); }
W32(Dev_GetVertexShaderConstantI) { return D(a[0])->GetVertexShaderConstantI(a[1], P<int>(a[2]), a[3]); }
W32(Dev_SetVertexShaderConstantB) { return D(a[0])->SetVertexShaderConstantB(a[1], P<BOOL>(a[2]), a[3]); }
W32(Dev_GetVertexShaderConstantB) { return D(a[0])->GetVertexShaderConstantB(a[1], P<BOOL>(a[2]), a[3]); }
W32(Dev_SetStreamSource) { return D(a[0])->SetStreamSource(a[1], H<IDirect3DVertexBuffer9>(a[2]), a[3], a[4]); }
W32(Dev_GetStreamSource) {
    IDirect3DVertexBuffer9 *b = nullptr;
    HRESULT hr = D(a[0])->GetStreamSource(a[1], &b, P<UINT>(a[3]), P<UINT>(a[4]));
    return put_obj(a[2], hr, b, K_VB);
}
W32(Dev_SetStreamSourceFreq) { return D(a[0])->SetStreamSourceFreq(a[1], a[2]); }
W32(Dev_GetStreamSourceFreq) { return D(a[0])->GetStreamSourceFreq(a[1], P<UINT>(a[2])); }
W32(Dev_SetIndices) { return D(a[0])->SetIndices(H<IDirect3DIndexBuffer9>(a[1])); }
W32(Dev_GetIndices) {
    IDirect3DIndexBuffer9 *b = nullptr;
    HRESULT hr = D(a[0])->GetIndices(&b);
    return put_obj(a[1], hr, b, K_IB);
}
W32(Dev_CreatePixelShader) {
    IDirect3DPixelShader9 *s = nullptr;
    HRESULT hr = D(a[0])->CreatePixelShader(P<DWORD>(a[1]), &s);
    return put_obj(a[2], hr, s, K_PS);
}
W32(Dev_SetPixelShader) { return D(a[0])->SetPixelShader(H<IDirect3DPixelShader9>(a[1])); }
W32(Dev_GetPixelShader) {
    IDirect3DPixelShader9 *s = nullptr;
    HRESULT hr = D(a[0])->GetPixelShader(&s);
    return put_obj(a[1], hr, s, K_PS);
}
W32(Dev_SetPixelShaderConstantF) { return D(a[0])->SetPixelShaderConstantF(a[1], P<float>(a[2]), a[3]); }
W32(Dev_GetPixelShaderConstantF) { return D(a[0])->GetPixelShaderConstantF(a[1], P<float>(a[2]), a[3]); }
W32(Dev_SetPixelShaderConstantI) { return D(a[0])->SetPixelShaderConstantI(a[1], P<int>(a[2]), a[3]); }
W32(Dev_GetPixelShaderConstantI) { return D(a[0])->GetPixelShaderConstantI(a[1], P<int>(a[2]), a[3]); }
W32(Dev_SetPixelShaderConstantB) { return D(a[0])->SetPixelShaderConstantB(a[1], P<BOOL>(a[2]), a[3]); }
W32(Dev_GetPixelShaderConstantB) { return D(a[0])->GetPixelShaderConstantB(a[1], P<BOOL>(a[2]), a[3]); }
W32(Dev_CreateQuery) {
    IDirect3DQuery9 *q = nullptr;
    HRESULT hr = D(a[0])->CreateQuery(D3DQUERYTYPE(a[1]), a[2] ? &q : nullptr);
    return a[2] ? put_obj(a[2], hr, q, K_QUERY) : uint32_t(hr);
}

// --- IDirect3D9 ----------------------------------------------------------------------------------------------

IDirect3D9 *D3(uint32_t g) { return H<IDirect3D9>(g); }

W32(D3_RegisterSoftwareDevice) { return uint32_t(D3DERR_INVALIDCALL); }
W32(D3_GetAdapterCount) { return D3(a[0])->GetAdapterCount(); }
W32(D3_GetAdapterIdentifier) {
    return D3(a[0])->GetAdapterIdentifier(a[1], a[2], P<D3DADAPTER_IDENTIFIER9>(a[3]));
}
// The classic resolutions plus the display's own mode, since all of them run windowed. The list must not depend
// on the current display: gta_sa.set stores the chosen mode as an index into it, and if a smaller display shrinks
// the list, the saved index is out of range, RwEngineSetVideoMode fails and WinMain silently exits with 0.
std::vector<D3DDISPLAYMODE> modes(IDirect3D9 *d, uint32_t adapter, D3DFORMAT fmt) {
    std::vector<D3DDISPLAYMODE> out;
    if (!d->GetAdapterModeCount(adapter, fmt))
        return out;
    D3DDISPLAYMODE desk{};
    d->GetAdapterDisplayMode(adapter, &desk);
    static const uint32_t sizes[][2] = {{640, 480},   {800, 600},   {1024, 768},  {1152, 864},  {1280, 720},
                                        {1280, 800},  {1280, 960},  {1280, 1024}, {1366, 768},  {1440, 900},
                                        {1600, 900},  {1600, 1200}, {1680, 1050}, {1920, 1080}, {1920, 1200},
                                        {2560, 1440}, {2560, 1600}};
    for (auto &s : sizes)
        out.push_back({s[0], s[1], 60, fmt});
    bool has_desk = false;
    for (auto &m : out)
        has_desk |= m.Width == desk.Width && m.Height == desk.Height;
    if (!has_desk)
        out.push_back({desk.Width, desk.Height, 60, fmt});
    return out;
}

W32(D3_GetAdapterModeCount) { return uint32_t(modes(D3(a[0]), a[1], D3DFORMAT(a[2])).size()); }
W32(D3_EnumAdapterModes) {
    auto m = modes(D3(a[0]), a[1], D3DFORMAT(a[2]));
    if (a[3] >= m.size())
        return uint32_t(D3DERR_INVALIDCALL);
    *P<D3DDISPLAYMODE>(a[4]) = m[a[3]];
    return 0;
}
W32(D3_GetAdapterDisplayMode) { return D3(a[0])->GetAdapterDisplayMode(a[1], P<D3DDISPLAYMODE>(a[2])); }
W32(D3_CheckDeviceType) {
    return D3(a[0])->CheckDeviceType(a[1], D3DDEVTYPE(a[2]), D3DFORMAT(a[3]), D3DFORMAT(a[4]), BOOL(a[5]));
}
W32(D3_CheckDeviceFormat) {
    return D3(a[0])->CheckDeviceFormat(a[1], D3DDEVTYPE(a[2]), D3DFORMAT(a[3]), a[4], D3DRESOURCETYPE(a[5]),
                                       D3DFORMAT(a[6]));
}
W32(D3_CheckDeviceMultiSampleType) {
    return D3(a[0])->CheckDeviceMultiSampleType(a[1], D3DDEVTYPE(a[2]), D3DFORMAT(a[3]), BOOL(a[4]),
                                                D3DMULTISAMPLE_TYPE(a[5]), P<DWORD>(a[6]));
}
W32(D3_CheckDepthStencilMatch) {
    return D3(a[0])->CheckDepthStencilMatch(a[1], D3DDEVTYPE(a[2]), D3DFORMAT(a[3]), D3DFORMAT(a[4]), D3DFORMAT(a[5]));
}
W32(D3_CheckDeviceFormatConversion) {
    return D3(a[0])->CheckDeviceFormatConversion(a[1], D3DDEVTYPE(a[2]), D3DFORMAT(a[3]), D3DFORMAT(a[4]));
}
W32(D3_GetDeviceCaps) { return D3(a[0])->GetDeviceCaps(a[1], D3DDEVTYPE(a[2]), P<D3DCAPS9>(a[3])); }
W32(D3_GetAdapterMonitor) { return 0x00030001 + a[1]; }
W32(D3_CreateDevice) {
    g_device_hwnd = a[3];
    D3DPRESENT_PARAMETERS p = pp_in(a[5]);
    IDirect3DDevice9 *d = nullptr;
    HRESULT hr = D3(a[0])->CreateDevice(a[1], D3DDEVTYPE(a[2]), HWND(sdl_window(a[3])), a[4], &p, &d);
    pp_out(a[5], p);
    // As on Windows: without D3DCREATE_FPU_PRESERVE the caller's x87 gets single precision, round to nearest
    // and all exceptions masked. DXVK only does this natively on x86.
    if (SUCCEEDED(hr) && !(a[4] & D3DCREATE_FPU_PRESERVE))
        c.fpu_cw = uint16_t((c.fpu_cw & 0xF0C0) | 0x003F);
    log("d3d9: CreateDevice %ux%u fmt=%u windowed=%d -> %08x", p.BackBufferWidth, p.BackBufferHeight,
        uint32_t(p.BackBufferFormat), int(p.Windowed), uint32_t(hr));
    return put_obj(a[6], hr, d, K_DEVICE);
}

void build_vtables() {
    const std::vector<ComMethod> unk = {
        {"QueryInterface", Unk_QueryInterface, 3}, {"AddRef", Unk_AddRef, 1}, {"Release", Unk_Release, 1}};
    g_vt[K_D3D] = com_vtable("IDirect3D9",
                             unk + std::vector<ComMethod>{
                                       {"RegisterSoftwareDevice", D3_RegisterSoftwareDevice, 2},
                                       {"GetAdapterCount", D3_GetAdapterCount, 1},
                                       {"GetAdapterIdentifier", D3_GetAdapterIdentifier, 4},
                                       {"GetAdapterModeCount", D3_GetAdapterModeCount, 3},
                                       {"EnumAdapterModes", D3_EnumAdapterModes, 5},
                                       {"GetAdapterDisplayMode", D3_GetAdapterDisplayMode, 3},
                                       {"CheckDeviceType", D3_CheckDeviceType, 6},
                                       {"CheckDeviceFormat", D3_CheckDeviceFormat, 7},
                                       {"CheckDeviceMultiSampleType", D3_CheckDeviceMultiSampleType, 7},
                                       {"CheckDepthStencilMatch", D3_CheckDepthStencilMatch, 6},
                                       {"CheckDeviceFormatConversion", D3_CheckDeviceFormatConversion, 5},
                                       {"GetDeviceCaps", D3_GetDeviceCaps, 4},
                                       {"GetAdapterMonitor", D3_GetAdapterMonitor, 2},
                                       {"CreateDevice", D3_CreateDevice, 7},
                                   },
                             17);
#define M(name, n) {#name, Dev_##name, n}
    g_vt[K_DEVICE] = com_vtable(
        "IDirect3DDevice9",
        unk + std::vector<ComMethod>{
                  M(TestCooperativeLevel, 1), M(GetAvailableTextureMem, 1), M(EvictManagedResources, 1),
                  M(GetDirect3D, 2), M(GetDeviceCaps, 2), M(GetDisplayMode, 3), M(GetCreationParameters, 2),
                  M(SetCursorProperties, 4), M(SetCursorPosition, 4), M(ShowCursor, 2),
                  M(CreateAdditionalSwapChain, 3), M(GetSwapChain, 3), M(GetNumberOfSwapChains, 1), M(Reset, 2),
                  M(Present, 5), M(GetBackBuffer, 5), M(GetRasterStatus, 3), M(SetDialogBoxMode, 2),
                  M(SetGammaRamp, 4), M(GetGammaRamp, 3), M(CreateTexture, 9), M(CreateVolumeTexture, 10),
                  M(CreateCubeTexture, 8), M(CreateVertexBuffer, 7), M(CreateIndexBuffer, 7),
                  M(CreateRenderTarget, 9), M(CreateDepthStencilSurface, 9), M(UpdateSurface, 5),
                  M(UpdateTexture, 3), M(GetRenderTargetData, 3), M(GetFrontBufferData, 3), M(StretchRect, 6),
                  M(ColorFill, 4), M(CreateOffscreenPlainSurface, 7), M(SetRenderTarget, 3), M(GetRenderTarget, 3),
                  M(SetDepthStencilSurface, 2), M(GetDepthStencilSurface, 2), M(BeginScene, 1), M(EndScene, 1),
                  M(Clear, 7), M(SetTransform, 3), M(GetTransform, 3), M(MultiplyTransform, 3), M(SetViewport, 2),
                  M(GetViewport, 2), M(SetMaterial, 2), M(GetMaterial, 2), M(SetLight, 3), M(GetLight, 3),
                  M(LightEnable, 3), M(GetLightEnable, 3), M(SetClipPlane, 3), M(GetClipPlane, 3),
                  M(SetRenderState, 3), M(GetRenderState, 3), M(CreateStateBlock, 3), M(BeginStateBlock, 1),
                  M(EndStateBlock, 2), M(SetClipStatus, 2), M(GetClipStatus, 2), M(GetTexture, 3), M(SetTexture, 3),
                  M(GetTextureStageState, 4), M(SetTextureStageState, 4), M(GetSamplerState, 4),
                  M(SetSamplerState, 4), M(ValidateDevice, 2), M(SetPaletteEntries, 3), M(GetPaletteEntries, 3),
                  M(SetCurrentTexturePalette, 2), M(GetCurrentTexturePalette, 2), M(SetScissorRect, 2),
                  M(GetScissorRect, 2), M(SetSoftwareVertexProcessing, 2), M(GetSoftwareVertexProcessing, 1),
                  M(SetNPatchMode, 2), {"GetNPatchMode", nullptr, 1}, M(DrawPrimitive, 4),
                  M(DrawIndexedPrimitive, 7), M(DrawPrimitiveUP, 5), M(DrawIndexedPrimitiveUP, 9),
                  M(ProcessVertices, 7), M(CreateVertexDeclaration, 3), M(SetVertexDeclaration, 2),
                  M(GetVertexDeclaration, 2), M(SetFVF, 2), M(GetFVF, 2), M(CreateVertexShader, 3),
                  M(SetVertexShader, 2), M(GetVertexShader, 2), M(SetVertexShaderConstantF, 4),
                  M(GetVertexShaderConstantF, 4), M(SetVertexShaderConstantI, 4), M(GetVertexShaderConstantI, 4),
                  M(SetVertexShaderConstantB, 4), M(GetVertexShaderConstantB, 4), M(SetStreamSource, 5),
                  M(GetStreamSource, 5), M(SetStreamSourceFreq, 3), M(GetStreamSourceFreq, 3), M(SetIndices, 2),
                  M(GetIndices, 2), M(CreatePixelShader, 3), M(SetPixelShader, 2), M(GetPixelShader, 2),
                  M(SetPixelShaderConstantF, 4), M(GetPixelShaderConstantF, 4), M(SetPixelShaderConstantI, 4),
                  M(GetPixelShaderConstantI, 4), M(SetPixelShaderConstantB, 4), M(GetPixelShaderConstantB, 4),
                  {"DrawRectPatch", nullptr, 4}, {"DrawTriPatch", nullptr, 4}, {"DeletePatch", nullptr, 2},
                  M(CreateQuery, 3),
              },
        119);
#undef M
    g_vt[K_SWAPCHAIN] = com_vtable("IDirect3DSwapChain9",
                                   unk + std::vector<ComMethod>{
                                             {"Present", SC_Present, 6},
                                             {"GetFrontBufferData", SC_GetFrontBufferData, 2},
                                             {"GetBackBuffer", SC_GetBackBuffer, 4},
                                             {"GetRasterStatus", SC_GetRasterStatus, 2},
                                             {"GetDisplayMode", SC_GetDisplayMode, 2},
                                             {"GetDevice", SC_GetDevice, 2},
                                             {"GetPresentParameters", SC_GetPresentParameters, 2},
                                         },
                                   10);
    g_vt[K_TEXTURE] = com_vtable("IDirect3DTexture9",
                                 kResource + kBaseTexture +
                                     std::vector<ComMethod>{
                                         {"GetLevelDesc", Tex2_GetLevelDesc, 3},
                                         {"GetSurfaceLevel", Tex2_GetSurfaceLevel, 3},
                                         {"LockRect", Tex2_LockRect, 5},
                                         {"UnlockRect", Tex2_UnlockRect, 2},
                                         {"AddDirtyRect", Tex2_AddDirtyRect, 2},
                                     },
                                 22);
    g_vt[K_CUBE] = com_vtable("IDirect3DCubeTexture9",
                              kResource + kBaseTexture +
                                  std::vector<ComMethod>{
                                      {"GetLevelDesc", Cube_GetLevelDesc, 3},
                                      {"GetCubeMapSurface", Cube_GetCubeMapSurface, 4},
                                      {"LockRect", Cube_LockRect, 6},
                                      {"UnlockRect", Cube_UnlockRect, 3},
                                      {"AddDirtyRect", Cube_AddDirtyRect, 3},
                                  },
                              22);
    g_vt[K_VOLUME] = com_vtable("IDirect3DVolumeTexture9", kResource + kBaseTexture, 22);
    g_vt[K_SURFACE] = com_vtable("IDirect3DSurface9",
                                 kResource + std::vector<ComMethod>{
                                                 {"GetContainer", Surf_GetContainer, 3},
                                                 {"GetDesc", Surf_GetDesc, 2},
                                                 {"LockRect", Surf_LockRect, 4},
                                                 {"UnlockRect", Surf_UnlockRect, 1},
                                                 {"GetDC", nullptr, 2},
                                                 {"ReleaseDC", nullptr, 2},
                                             },
                                 17);
    g_vt[K_VB] = com_vtable("IDirect3DVertexBuffer9",
                            kResource + std::vector<ComMethod>{
                                            {"Lock", VB_Lock, 5}, {"Unlock", VB_Unlock, 1}, {"GetDesc", VB_GetDesc, 2}},
                            14);
    g_vt[K_IB] = com_vtable("IDirect3DIndexBuffer9",
                            kResource + std::vector<ComMethod>{
                                            {"Lock", IB_Lock, 5}, {"Unlock", IB_Unlock, 1}, {"GetDesc", IB_GetDesc, 2}},
                            14);
    g_vt[K_DECL] = com_vtable(
        "IDirect3DVertexDeclaration9",
        unk + std::vector<ComMethod>{{"GetDevice", Decl_GetDevice, 2}, {"GetDeclaration", Decl_GetDeclaration, 3}}, 5);
    g_vt[K_VS] = com_vtable(
        "IDirect3DVertexShader9",
        unk + std::vector<ComMethod>{{"GetDevice", VS_GetDevice, 2}, {"GetFunction", VS_GetFunction, 3}}, 5);
    g_vt[K_PS] = com_vtable(
        "IDirect3DPixelShader9",
        unk + std::vector<ComMethod>{{"GetDevice", PS_GetDevice, 2}, {"GetFunction", PS_GetFunction, 3}}, 5);
    g_vt[K_STATEBLOCK] = com_vtable(
        "IDirect3DStateBlock9",
        unk + std::vector<ComMethod>{{"GetDevice", SB_GetDevice, 2}, {"Capture", SB_Capture, 1}, {"Apply", SB_Apply, 1}},
        6);
    g_vt[K_QUERY] = com_vtable("IDirect3DQuery9",
                               unk + std::vector<ComMethod>{{"GetDevice", Q_GetDevice, 2},
                                                            {"GetType", Q_GetType, 1},
                                                            {"GetDataSize", Q_GetDataSize, 1},
                                                            {"Issue", Q_Issue, 2},
                                                            {"GetData", Q_GetData, 4}},
                               8);
}

// The native d3d9: GTARUN_D3D9, else the DXVK build next to gtarun.
using CreateFn = IDirect3D9 *(*)(UINT);
CreateFn load_d3d9() {
    std::string path;
    if (const char *e = getenv("GTARUN_D3D9")) {
        path = e;
    } else {
        char exe[4096];
        uint32_t n = sizeof(exe);
        if (_NSGetExecutablePath(exe, &n) == 0)
            path = (std::filesystem::path(exe).parent_path() / "dxvk/src/d3d9/libdxvk_d3d9.dylib").string();
    }
    void *h = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        std::fprintf(stderr, "d3d9: cannot load %s (%s)\n", path.c_str(), dlerror());
        return nullptr;
    }
    return reinterpret_cast<CreateFn>(dlsym(h, "Direct3DCreate9"));
}

W32(Direct3DCreate9) {
    static CreateFn create = load_d3d9();
    if (!create)
        return 0;
    if (!g_vt[K_D3D])
        build_vtables();
    IDirect3D9 *d = create(a[0]);
    log("Direct3DCreate9(%u) -> %p", a[0], static_cast<void *>(d));
    return wrap(d, K_D3D);
}

const HleDef kDefs[] = {
    {"d3d9.dll", "Direct3DCreate9", Direct3DCreate9, 1},
};

} // namespace

void register_d3d9() { hle_register(kDefs, sizeof(kDefs) / sizeof(kDefs[0])); }

} // namespace w32
