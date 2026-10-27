// DirectSound 8. Buffers live in guest memory and play cursors advance in real time; mixing to CoreAudio
// reads the same state (M4). Until then output is silent.
#include "win32.h"

#include "com.h"
#include "heap.h"

#include <chrono>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>

namespace w32 {

using namespace rt;

namespace {

using Clock = std::chrono::steady_clock;

constexpr uint32_t E_NOINTERFACE = 0x80004002;
constexpr uint32_t DSERR_INVALIDPARAM = 0x80070057;

struct Vec3 {
    float x = 0, y = 0, z = 0;
};

struct Buffer {
    uint32_t data = 0, size = 0, flags = 0;
    uint8_t fmt[18] = {};
    uint32_t freq = 22050, block = 4;
    int32_t volume = 0, pan = 0;
    bool playing = false, looping = false;
    Clock::time_point started;
    uint32_t start_pos = 0, pos = 0;
    uint32_t obj3d = 0;
    // 3D parameters (also used for the listener on the primary buffer).
    Vec3 position, velocity;
    float min_dist = 1.0f, max_dist = 1e9f;
    uint32_t mode = 0;
};

std::mutex g_m;
std::map<uint32_t, std::shared_ptr<Buffer>> g_bufs; // by IDirectSoundBuffer object
std::map<uint32_t, uint32_t> g_3d_owner;           // 3D buffer/listener object -> buffer object
uint32_t g_ds_vt, g_buf_vt, g_3d_vt, g_listener_vt;

std::shared_ptr<Buffer> buf(uint32_t obj) {
    auto it = g_bufs.find(obj);
    if (it != g_bufs.end())
        return it->second;
    auto o = g_3d_owner.find(obj);
    return o == g_3d_owner.end() ? nullptr : g_bufs[o->second];
}

// Current play position; stops one-shot buffers that ran past their end.
uint32_t cursor(Buffer &b) {
    if (!b.playing || !b.size)
        return b.pos;
    double secs = std::chrono::duration<double>(Clock::now() - b.started).count();
    uint64_t adv = uint64_t(secs * b.freq) * b.block;
    uint64_t p = b.start_pos + adv;
    if (b.looping)
        return uint32_t(p % b.size);
    if (p >= b.size) {
        b.playing = false;
        b.pos = 0;
        return 0;
    }
    return uint32_t(p);
}

// --- IDirectSoundBuffer8 ---------------------------------------------------------------------------

W32(BufQueryInterface) {
    uint32_t iid = rd32(a[1]);
    std::lock_guard<std::mutex> l(g_m);
    auto b = buf(a[0]);
    if (!b)
        return E_NOINTERFACE;
    if (iid == 0x279AFA85 || iid == 0x6825A449) {
        wr32(a[2], a[0]);
        wr32(a[0] + 4, rd32(a[0] + 4) + 1);
        return 0;
    }
    bool listener = iid == 0x279AFA84, b3d = iid == 0x279AFA86;
    if ((listener && (b->flags & 1)) || (b3d && !(b->flags & 1))) {
        if (!b->obj3d) {
            b->obj3d = com_new(listener ? g_listener_vt : g_3d_vt, 0);
            g_3d_owner[b->obj3d] = a[0];
        }
        wr32(a[2], b->obj3d);
        return 0;
    }
    log("dsound: buffer QueryInterface %08x unsupported", iid);
    wr32(a[2], 0);
    return E_NOINTERFACE;
}

W32(BufGetCaps) {
    std::lock_guard<std::mutex> l(g_m);
    auto b = buf(a[0]);
    wr32(a[1] + 4, b->flags);
    wr32(a[1] + 8, b->size);
    wr32(a[1] + 12, 0);
    wr32(a[1] + 16, 0);
    return 0;
}

W32(BufGetCurrentPosition) {
    std::lock_guard<std::mutex> l(g_m);
    auto b = buf(a[0]);
    uint32_t p = cursor(*b);
    if (a[1])
        wr32(a[1], p);
    if (a[2]) // write cursor ~15 ms ahead, as hardware reports
        wr32(a[2], b->size ? (p + (b->freq * b->block / 66) / b->block * b->block) % b->size : 0);
    return 0;
}

W32(BufGetFormat) {
    std::lock_guard<std::mutex> l(g_m);
    auto b = buf(a[0]);
    if (a[1])
        std::memcpy(ptr(a[1]), b->fmt, std::min<uint32_t>(a[2], 18));
    if (a[3])
        wr32(a[3], 18);
    return 0;
}

W32(BufGetVolume) {
    std::lock_guard<std::mutex> l(g_m);
    wr32(a[1], uint32_t(buf(a[0])->volume));
    return 0;
}
W32(BufGetPan) {
    std::lock_guard<std::mutex> l(g_m);
    wr32(a[1], uint32_t(buf(a[0])->pan));
    return 0;
}
W32(BufGetFrequency) {
    std::lock_guard<std::mutex> l(g_m);
    wr32(a[1], buf(a[0])->freq);
    return 0;
}
W32(BufGetStatus) {
    std::lock_guard<std::mutex> l(g_m);
    auto b = buf(a[0]);
    cursor(*b);
    wr32(a[1], (b->playing ? 1 : 0) | (b->playing && b->looping ? 4 : 0));
    return 0;
}

W32(BufLock) {
    std::lock_guard<std::mutex> l(g_m);
    auto b = buf(a[0]);
    uint32_t off = a[1], n = a[2], flags = a[7];
    if (flags & 1) // DSBLOCK_FROMWRITECURSOR
        off = cursor(*b);
    if (flags & 2) // DSBLOCK_ENTIREBUFFER
        n = b->size;
    if (!b->size || n > b->size || off >= b->size)
        return DSERR_INVALIDPARAM;
    uint32_t first = std::min(n, b->size - off);
    wr32(a[3], b->data + off);
    wr32(a[4], first);
    if (a[5])
        wr32(a[5], n > first ? b->data : 0);
    if (a[6])
        wr32(a[6], n - first);
    return 0;
}

W32(BufPlay) {
    std::lock_guard<std::mutex> l(g_m);
    auto b = buf(a[0]);
    if (!b->playing) {
        b->start_pos = b->pos;
        b->started = Clock::now();
    }
    b->playing = true;
    b->looping = a[3] & 1;
    return 0;
}

W32(BufSetCurrentPosition) {
    std::lock_guard<std::mutex> l(g_m);
    auto b = buf(a[0]);
    b->pos = b->start_pos = b->size ? a[1] % b->size : 0;
    b->started = Clock::now();
    return 0;
}

W32(BufSetFormat) {
    std::lock_guard<std::mutex> l(g_m);
    auto b = buf(a[0]);
    std::memcpy(b->fmt, ptr(a[1]), 18);
    return 0;
}

W32(BufSetVolume) {
    std::lock_guard<std::mutex> l(g_m);
    buf(a[0])->volume = int32_t(a[1]);
    return 0;
}
W32(BufSetPan) {
    std::lock_guard<std::mutex> l(g_m);
    buf(a[0])->pan = int32_t(a[1]);
    return 0;
}
W32(BufSetFrequency) {
    std::lock_guard<std::mutex> l(g_m);
    auto b = buf(a[0]);
    uint32_t p = cursor(*b);
    b->start_pos = b->pos = p;
    b->started = Clock::now();
    if (a[1]) // 0 means the format's original rate
        b->freq = a[1];
    else
        std::memcpy(&b->freq, b->fmt + 4, 4);
    return 0;
}

W32(BufStop) {
    std::lock_guard<std::mutex> l(g_m);
    auto b = buf(a[0]);
    b->pos = cursor(*b);
    b->playing = false;
    return 0;
}

W32(BufUnlock) { return 0; }
W32(BufRestore) { return 0; }

uint32_t new_buffer(uint32_t desc, std::shared_ptr<Buffer> share);

// --- IDirectSound3DBuffer and IDirectSound3DListener ----------------------------------------------

void put_vec(uint32_t p, const Vec3 &v) {
    std::memcpy(ptr(p), &v.x, 4);
    std::memcpy(ptr(p + 4), &v.y, 4);
    std::memcpy(ptr(p + 8), &v.z, 4);
}
Vec3 vec_args(const uint32_t *a) {
    Vec3 v;
    std::memcpy(&v.x, &a[0], 4);
    std::memcpy(&v.y, &a[1], 4);
    std::memcpy(&v.z, &a[2], 4);
    return v;
}
float f32(uint32_t bits) {
    float f;
    std::memcpy(&f, &bits, 4);
    return f;
}

W32(B3dSetPosition) {
    std::lock_guard<std::mutex> l(g_m);
    buf(a[0])->position = vec_args(a + 1);
    return 0;
}
W32(B3dSetVelocity) {
    std::lock_guard<std::mutex> l(g_m);
    buf(a[0])->velocity = vec_args(a + 1);
    return 0;
}
W32(B3dGetPosition) {
    std::lock_guard<std::mutex> l(g_m);
    put_vec(a[1], buf(a[0])->position);
    return 0;
}
W32(B3dSetMinDistance) {
    std::lock_guard<std::mutex> l(g_m);
    buf(a[0])->min_dist = f32(a[1]);
    return 0;
}
W32(B3dSetMaxDistance) {
    std::lock_guard<std::mutex> l(g_m);
    buf(a[0])->max_dist = f32(a[1]);
    return 0;
}
W32(B3dSetMode) {
    std::lock_guard<std::mutex> l(g_m);
    buf(a[0])->mode = a[1];
    return 0;
}
W32(Ignore2) { return 0; }
W32(Ignore3) { return 0; }
W32(Ignore4) { return 0; }
W32(Ignore5) { return 0; }
W32(Ignore8) { return 0; }

// --- IDirectSound8 ---------------------------------------------------------------------------------

W32(DsQueryInterface) {
    log("dsound: IDirectSound QueryInterface %08x", rd32(a[1]));
    wr32(a[2], a[0]);
    com_addref(c, a);
    return 0;
}

W32(DsCreateSoundBuffer) {
    uint32_t o = new_buffer(a[1], nullptr);
    if (!o)
        return DSERR_INVALIDPARAM;
    wr32(a[2], o);
    return 0;
}

W32(DsGetCaps) {
    uint32_t p = a[1];
    std::memset(ptr(p + 4), 0, 0x5C);
    wr32(p + 4, 0x00000F0F); // primary/secondary mono, stereo, 8 and 16 bit
    wr32(p + 8, 100);
    wr32(p + 12, 200000);
    for (uint32_t o = 0x14; o <= 0x30; o += 4) // max/free hardware mixing and 3D buffer counts
        wr32(p + o, 64);
    return 0;
}

W32(DsDuplicateSoundBuffer) {
    std::shared_ptr<Buffer> src;
    {
        std::lock_guard<std::mutex> l(g_m);
        src = buf(a[1]);
    }
    if (!src)
        return DSERR_INVALIDPARAM;
    wr32(a[2], new_buffer(0, src));
    return 0;
}

W32(DsGetSpeakerConfig) {
    wr32(a[1], 4); // DSSPEAKER_STEREO
    return 0;
}

uint32_t new_buffer(uint32_t desc, std::shared_ptr<Buffer> share) {
    auto b = std::make_shared<Buffer>();
    if (share) {
        *b = *share;
        b->playing = false;
        b->pos = b->start_pos = 0;
        b->obj3d = 0;
    } else {
        b->flags = rd32(desc + 4);
        b->size = rd32(desc + 8);
        uint32_t wfx = rd32(desc + 16);
        if (wfx) {
            std::memcpy(b->fmt, ptr(wfx), 18);
            std::memcpy(&b->freq, b->fmt + 4, 4);
            b->block = std::max<uint32_t>(rd16(wfx + 12), 1);
        }
        if (b->flags & 1) { // primary buffer: a small dummy ring
            b->size = 0x10000;
            b->freq = 22050;
            b->block = 4;
        }
        if (!b->size)
            return 0;
        b->data = heap_alloc(b->size, true);
    }
    uint32_t o = com_new(g_buf_vt, 0);
    std::lock_guard<std::mutex> l(g_m);
    g_bufs[o] = b;
    return o;
}

void build_vtables() {
    if (g_ds_vt)
        return;
    g_ds_vt = com_vtable("IDirectSound8",
                         {{"QueryInterface", DsQueryInterface, 3},
                          {"AddRef", com_addref, 1},
                          {"Release", com_release, 1},
                          {"CreateSoundBuffer", DsCreateSoundBuffer, 4},
                          {"GetCaps", DsGetCaps, 2},
                          {"DuplicateSoundBuffer", DsDuplicateSoundBuffer, 3},
                          {"SetCooperativeLevel", Ignore3, 3},
                          {"Compact", nullptr, 1},
                          {"GetSpeakerConfig", DsGetSpeakerConfig, 2},
                          {"SetSpeakerConfig", Ignore2, 2},
                          {"Initialize", Ignore2, 2},
                          {"VerifyCertification", nullptr, 2}},
                         12);
    g_buf_vt = com_vtable("IDirectSoundBuffer8",
                          {{"QueryInterface", BufQueryInterface, 3},
                           {"AddRef", com_addref, 1},
                           {"Release", com_release, 1},
                           {"GetCaps", BufGetCaps, 2},
                           {"GetCurrentPosition", BufGetCurrentPosition, 3},
                           {"GetFormat", BufGetFormat, 4},
                           {"GetVolume", BufGetVolume, 2},
                           {"GetPan", BufGetPan, 2},
                           {"GetFrequency", BufGetFrequency, 2},
                           {"GetStatus", BufGetStatus, 2},
                           {"Initialize", Ignore3, 3},
                           {"Lock", BufLock, 8},
                           {"Play", BufPlay, 4},
                           {"SetCurrentPosition", BufSetCurrentPosition, 2},
                           {"SetFormat", BufSetFormat, 2},
                           {"SetVolume", BufSetVolume, 2},
                           {"SetPan", BufSetPan, 2},
                           {"SetFrequency", BufSetFrequency, 2},
                           {"Stop", BufStop, 1},
                           {"Unlock", BufUnlock, 5},
                           {"Restore", BufRestore, 1}},
                          24);
    g_3d_vt = com_vtable("IDirectSound3DBuffer",
                         {{"QueryInterface", BufQueryInterface, 3},
                          {"AddRef", com_addref, 1},
                          {"Release", com_release, 1},
                          {"GetAllParameters", nullptr, 2},
                          {"GetConeAngles", nullptr, 3},
                          {"GetConeOrientation", nullptr, 2},
                          {"GetConeOutsideVolume", nullptr, 2},
                          {"GetMaxDistance", nullptr, 2},
                          {"GetMinDistance", nullptr, 2},
                          {"GetMode", nullptr, 2},
                          {"GetPosition", B3dGetPosition, 2},
                          {"GetVelocity", nullptr, 2},
                          {"SetAllParameters", Ignore3, 3},
                          {"SetConeAngles", Ignore4, 4},
                          {"SetConeOrientation", Ignore5, 5},
                          {"SetConeOutsideVolume", Ignore3, 3},
                          {"SetMaxDistance", B3dSetMaxDistance, 3},
                          {"SetMinDistance", B3dSetMinDistance, 3},
                          {"SetMode", B3dSetMode, 3},
                          {"SetPosition", B3dSetPosition, 5},
                          {"SetVelocity", B3dSetVelocity, 5}},
                         21);
    g_listener_vt = com_vtable("IDirectSound3DListener",
                               {{"QueryInterface", BufQueryInterface, 3},
                                {"AddRef", com_addref, 1},
                                {"Release", com_release, 1},
                                {"GetAllParameters", nullptr, 2},
                                {"GetDistanceFactor", nullptr, 2},
                                {"GetDopplerFactor", nullptr, 2},
                                {"GetOrientation", nullptr, 3},
                                {"GetPosition", B3dGetPosition, 2},
                                {"GetRolloffFactor", nullptr, 2},
                                {"GetVelocity", nullptr, 2},
                                {"SetAllParameters", Ignore3, 3},
                                {"SetDistanceFactor", Ignore3, 3},
                                {"SetDopplerFactor", Ignore3, 3},
                                {"SetOrientation", Ignore8, 8},
                                {"SetPosition", B3dSetPosition, 5},
                                {"SetRolloffFactor", Ignore3, 3},
                                {"SetVelocity", B3dSetVelocity, 5},
                                {"CommitDeferredSettings", nullptr, 1}},
                               18);
}

W32(DirectSoundCreate8) {
    build_vtables();
    wr32(a[1], com_new(g_ds_vt, 0));
    log("DirectSoundCreate8");
    return 0;
}

const HleDef kDefs[] = {
    {"dsound.dll", "#11", DirectSoundCreate8, 3},
    {"dsound.dll", "DirectSoundCreate8", DirectSoundCreate8, 3},
    {"dsound.dll", "#1", DirectSoundCreate8, 3},
    {"dsound.dll", "DirectSoundCreate", DirectSoundCreate8, 3},
};

} // namespace

void register_dsound() { hle_register(kDefs, sizeof(kDefs) / sizeof(kDefs[0])); }

} // namespace w32
