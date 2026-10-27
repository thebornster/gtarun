// DirectSound 8. Buffers live in guest memory; a mixer on the SDL audio thread (CoreAudio) reads them and
// drives the play cursors, so the game's streaming writes stay in step with what is heard.
#include "win32.h"

#include "com.h"
#include "heap.h"

#include <SDL3/SDL.h>

#include <chrono>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace w32 {

using namespace rt;

namespace {

constexpr int kOutRate = 48000;

constexpr uint32_t E_NOINTERFACE = 0x80004002;
constexpr uint32_t DSERR_INVALIDPARAM = 0x80070057;
constexpr uint32_t DSERR_CONTROLUNAVAIL = 0x8878001E;

struct Vec3 {
    float x = 0, y = 0, z = 0;
};

struct Buffer {
    uint32_t data = 0, size = 0, flags = 0;
    uint8_t fmt[18] = {};
    uint32_t freq = 22050, block = 4, channels = 2, bits = 16;
    int32_t volume = 0, pan = 0;
    bool playing = false, looping = false;
    double frame = 0; // play position in frames, advanced by the mixer
    uint32_t obj3d = 0;
    // 3D parameters (also used for the listener on the primary buffer).
    Vec3 position, velocity, front{0, 0, 1}, top{0, 1, 0};
    float min_dist = 1.0f, max_dist = 1e9f;
    uint32_t mode = 0;
};

std::mutex g_m;
std::map<uint32_t, std::shared_ptr<Buffer>> g_bufs; // by IDirectSoundBuffer object
std::map<uint32_t, uint32_t> g_3d_owner;           // 3D buffer/listener object -> buffer object
std::shared_ptr<Buffer> g_primary;
uint32_t g_ds_vt, g_buf_vt, g_3d_vt, g_listener_vt;

void set_format(Buffer &b, const uint8_t *wfx) {
    std::memcpy(b.fmt, wfx, 18);
    uint16_t ch, align, bits;
    std::memcpy(&ch, wfx + 2, 2);
    std::memcpy(&b.freq, wfx + 4, 4);
    std::memcpy(&align, wfx + 12, 2);
    std::memcpy(&bits, wfx + 14, 2);
    b.channels = std::clamp<uint32_t>(ch, 1, 2);
    b.bits = bits == 8 ? 8 : 16;
    b.block = std::max<uint32_t>(align, 1);
}

// --- mixer -------------------------------------------------------------------------------------------

float db100(int32_t v) { return std::pow(10.0f, float(std::clamp(v, -10000, 0)) / 2000.0f); }

Vec3 sub(const Vec3 &a, const Vec3 &b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
float dot(const Vec3 &a, const Vec3 &b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 cross(const Vec3 &a, const Vec3 &b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }

void gains(const Buffer &b, float master, float *l, float *r) {
    float g = master * db100(b.volume);
    float gl = b.pan > 0 ? db100(-b.pan) : 1.0f, gr = b.pan < 0 ? db100(b.pan) : 1.0f;
    if ((b.flags & 0x10) && b.mode != 2 && g_primary) { // DSBCAPS_CTRL3D, not DS3DMODE_DISABLE
        const Buffer &li = *g_primary;
        Vec3 d = b.mode == 1 ? b.position : sub(b.position, li.position);
        float dist = std::sqrt(dot(d, d));
        g *= b.min_dist / std::max(std::min(dist, b.max_dist), b.min_dist);
        if (dist > 1e-4f) {
            Vec3 right = cross(li.top, li.front);
            float rl = std::sqrt(dot(right, right));
            float x = rl > 0 ? std::clamp(dot(d, right) / (dist * rl), -1.0f, 1.0f) : 0.0f;
            float a = (x + 1) * float(M_PI) / 4; // equal power
            gl *= std::cos(a) * float(M_SQRT2);
            gr *= std::sin(a) * float(M_SQRT2);
        }
    }
    *l = g * gl;
    *r = g * gr;
}

float sample(const Buffer &b, const uint8_t *p, uint32_t ch) {
    if (b.bits == 8)
        return (float(p[ch]) - 128.0f) / 128.0f;
    int16_t v;
    std::memcpy(&v, p + ch * 2, 2);
    return float(v) / 32768.0f;
}

void mix_one(Buffer &b, float *out, int frames, float master) {
    uint32_t total = b.size / b.block;
    if (!total)
        return;
    float gl, gr;
    gains(b, master, &gl, &gr);
    const uint8_t *data = ptr(b.data);
    double step = double(b.freq) / kOutRate;
    for (int i = 0; i < frames; i++) {
        uint32_t f0 = uint32_t(b.frame);
        uint32_t f1 = f0 + 1 < total ? f0 + 1 : (b.looping ? 0 : f0);
        float t = float(b.frame - f0);
        const uint8_t *p0 = data + f0 * b.block, *p1 = data + f1 * b.block;
        float l = sample(b, p0, 0) * (1 - t) + sample(b, p1, 0) * t;
        float r = b.channels == 2 ? sample(b, p0, 1) * (1 - t) + sample(b, p1, 1) * t : l;
        out[2 * i] += l * gl;
        out[2 * i + 1] += r * gr;
        b.frame += step;
        if (b.frame >= total) {
            if (!b.looping) {
                b.playing = false;
                b.frame = 0;
                return;
            }
            b.frame = std::fmod(b.frame, double(total));
        }
    }
}

void mix(float *out, int frames) {
    std::memset(out, 0, size_t(frames) * 2 * sizeof(float));
    std::lock_guard<std::mutex> l(g_m);
    float master = g_primary ? db100(g_primary->volume) : 1.0f;
    for (auto &[o, b] : g_bufs)
        if (b->playing && !(b->flags & 1) && b->data)
            mix_one(*b, out, frames, master);
    for (int i = 0; i < frames * 2; i++)
        out[i] = std::clamp(out[i], -1.0f, 1.0f);
}

void SDLCALL audio_cb(void *, SDL_AudioStream *stream, int additional, int) {
    static std::vector<float> buf;
    int frames = additional / int(2 * sizeof(float));
    if (frames <= 0)
        return;
    buf.resize(size_t(frames) * 2);
    mix(buf.data(), frames);
    SDL_PutAudioStreamData(stream, buf.data(), frames * int(2 * sizeof(float)));
}

// Without an output device a thread still advances the cursors in real time.
void start_mixer() {
    static bool started = false;
    if (started)
        return;
    started = true;
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "512");
    if (SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        SDL_AudioSpec spec{SDL_AUDIO_F32, 2, kOutRate};
        if (SDL_AudioStream *s = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, audio_cb, nullptr)) {
            SDL_ResumeAudioStreamDevice(s);
            return;
        }
    }
    std::fprintf(stderr, "dsound: no audio output (%s); mixing silently\n", SDL_GetError());
    std::thread([] {
        std::vector<float> buf(480 * 2);
        auto next = std::chrono::steady_clock::now();
        for (;;) {
            mix(buf.data(), 480);
            next += std::chrono::milliseconds(10);
            std::this_thread::sleep_until(next);
        }
    }).detach();
}

std::shared_ptr<Buffer> buf(uint32_t obj) {
    auto it = g_bufs.find(obj);
    if (it != g_bufs.end())
        return it->second;
    auto o = g_3d_owner.find(obj);
    return o == g_3d_owner.end() ? nullptr : g_bufs[o->second];
}

uint32_t cursor(const Buffer &b) { return uint32_t(b.frame) * b.block; }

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
    b->playing = true;
    b->looping = a[3] & 1;
    return 0;
}

W32(BufSetCurrentPosition) {
    std::lock_guard<std::mutex> l(g_m);
    auto b = buf(a[0]);
    b->frame = b->size ? double(a[1] % b->size / b->block) : 0;
    return 0;
}

W32(BufSetFormat) {
    std::lock_guard<std::mutex> l(g_m);
    auto b = buf(a[0]);
    std::memcpy(b->fmt, ptr(a[1]), 18); // the primary buffer's format only affects the device, which mixes at 48 kHz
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
    if (a[1]) // 0 means the format's original rate
        b->freq = a[1];
    else
        std::memcpy(&b->freq, b->fmt + 4, 4);
    return 0;
}

W32(BufStop) {
    std::lock_guard<std::mutex> l(g_m);
    buf(a[0])->playing = false;
    return 0;
}

W32(BufUnlock) { return 0; }
W32(BufRestore) { return 0; }

// No effects are supported: clearing them succeeds, adding any fails as for a buffer without DSBCAPS_CTRLFX.
W32(BufSetFX) { return a[1] ? DSERR_CONTROLUNAVAIL : 0; }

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
W32(ListenerSetOrientation) {
    std::lock_guard<std::mutex> l(g_m);
    auto b = buf(a[0]);
    b->front = vec_args(a + 1);
    b->top = vec_args(a + 4);
    return 0;
}
W32(B3dGetVelocity) {
    std::lock_guard<std::mutex> l(g_m);
    put_vec(a[1], buf(a[0])->velocity);
    return 0;
}
W32(B3dGetMinDistance) {
    std::lock_guard<std::mutex> l(g_m);
    std::memcpy(ptr(a[1]), &buf(a[0])->min_dist, 4);
    return 0;
}
W32(B3dGetMaxDistance) {
    std::lock_guard<std::mutex> l(g_m);
    std::memcpy(ptr(a[1]), &buf(a[0])->max_dist, 4);
    return 0;
}
W32(B3dGetMode) {
    std::lock_guard<std::mutex> l(g_m);
    wr32(a[1], buf(a[0])->mode);
    return 0;
}
W32(B3dGetConeAngles) {
    wr32(a[1], 360);
    wr32(a[2], 360);
    return 0;
}
W32(B3dGetConeOrientation) {
    put_vec(a[1], Vec3{0, 0, 1});
    return 0;
}
W32(B3dGetConeOutsideVolume) {
    wr32(a[1], 0);
    return 0;
}
W32(ListenerGetOrientation) {
    std::lock_guard<std::mutex> l(g_m);
    put_vec(a[1], buf(a[0])->front);
    put_vec(a[2], buf(a[0])->top);
    return 0;
}
W32(GetUnitFactor) {
    float one = 1.0f;
    std::memcpy(ptr(a[1]), &one, 4);
    return 0;
}
W32(Ignore1) { return 0; }
W32(Ignore2) { return 0; }
W32(Ignore3) { return 0; }
W32(Ignore4) { return 0; }
W32(Ignore5) { return 0; }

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
        b->frame = 0;
        b->obj3d = 0;
    } else {
        b->flags = rd32(desc + 4);
        b->size = rd32(desc + 8);
        uint32_t wfx = rd32(desc + 16);
        if (wfx)
            set_format(*b, ptr(wfx));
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
    if (b->flags & 1)
        g_primary = b;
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
                           {"Restore", BufRestore, 1},
                           {"SetFX", BufSetFX, 4}},
                          24);
    g_3d_vt = com_vtable("IDirectSound3DBuffer",
                         {{"QueryInterface", BufQueryInterface, 3},
                          {"AddRef", com_addref, 1},
                          {"Release", com_release, 1},
                          {"GetAllParameters", nullptr, 2},
                          {"GetConeAngles", B3dGetConeAngles, 3},
                          {"GetConeOrientation", B3dGetConeOrientation, 2},
                          {"GetConeOutsideVolume", B3dGetConeOutsideVolume, 2},
                          {"GetMaxDistance", B3dGetMaxDistance, 2},
                          {"GetMinDistance", B3dGetMinDistance, 2},
                          {"GetMode", B3dGetMode, 2},
                          {"GetPosition", B3dGetPosition, 2},
                          {"GetVelocity", B3dGetVelocity, 2},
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
                                {"GetDistanceFactor", GetUnitFactor, 2},
                                {"GetDopplerFactor", GetUnitFactor, 2},
                                {"GetOrientation", ListenerGetOrientation, 3},
                                {"GetPosition", B3dGetPosition, 2},
                                {"GetRolloffFactor", GetUnitFactor, 2},
                                {"GetVelocity", B3dGetVelocity, 2},
                                {"SetAllParameters", Ignore3, 3},
                                {"SetDistanceFactor", Ignore3, 3},
                                {"SetDopplerFactor", Ignore3, 3},
                                {"SetOrientation", ListenerSetOrientation, 8},
                                {"SetPosition", B3dSetPosition, 5},
                                {"SetRolloffFactor", Ignore3, 3},
                                {"SetVelocity", B3dSetVelocity, 5},
                                {"CommitDeferredSettings", Ignore1, 1}},
                               18);
}

uint32_t new_device() {
    build_vtables();
    start_mixer();
    return com_new(g_ds_vt, 0);
}

W32(DirectSoundCreate8) {
    wr32(a[1], new_device());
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

uint32_t dsound_create() { return new_device(); }

} // namespace w32
