// SteeringFix.asi: makes steering respond the same at any frame rate as it does at 30 fps.
//
// Cars, bikes and boats ease the steering towards the stick with raw += (target - raw) * k * timestep, which
// at high frame rates settles up to ~20% slower than at 30 fps. Each of the timestep loads feeding that
// product is replaced with a call that returns timestep scaled so the per-frame step matches 30 fps:
// 1 - (1 - k * T30)^(timestep / T30), divided by k.
//
// SteeringFix.ini next to the plugin can set [Steering] Response=<percent>: 100 is the 30 fps feel, higher
// follows the stick faster, lower is gentler.
//
// Build: tools/modding/build_steeringfix.sh
#include <stdint.h>

int _fltused; // MSVC targets reference this whenever floats are used

#define TIMESTEP (*(volatile float *)0xB7CB5C)
#define T30 (50.0f / 30.0f)

static float response = 1.0f;

static float exp_neg(float x) { // e^-x for 0 <= x, accurate to float precision for the small x used here
    int halvings = 0;
    while (x > 0.5f) {
        x *= 0.5f;
        halvings++;
    }
    float term = 1.0f, sum = 1.0f;
    for (int i = 1; i < 12; i++) {
        term *= -x / (float)i;
        sum += term;
    }
    while (halvings--)
        sum *= sum;
    return sum;
}

static float ln_approx(float y) { // ln(y) for 0 < y < 1 via atanh series
    float z = (y - 1.0f) / (y + 1.0f), z2 = z * z, term = z, sum = 0.0f;
    for (int i = 1; i < 40; i += 2) {
        sum += term / (float)i;
        term *= z2;
    }
    return 2.0f * sum;
}

static uint32_t scaled(float k) {
    float ts = TIMESTEP, r = ts;
    float keep = 1.0f - k * response * T30; // fraction left after one 30 fps frame
    if (ts > 0.0f && keep > 0.0f && keep < 1.0f)
        r = (1.0f - exp_neg(-ln_approx(keep) * ts / T30)) / k;
    union {
        float f;
        uint32_t u;
    } v = {r};
    return v.u;
}

static uint32_t __attribute__((used)) car(void) { return scaled(*(float *)0x871058); }
static uint32_t __attribute__((used)) bike(void) { return scaled(*(float *)0x871300); }
static uint32_t __attribute__((used)) boat(void) { return scaled(*(float *)0x87218C); }

// Each stub replaces a "mov reg, [timestep]" and keeps every other register.
#define STUB(name, fn, reg)                                                                                    \
    __attribute__((naked)) static void name(void) {                                                           \
        __asm__ volatile(STUB_BODY_##reg(fn));                                                                 \
    }
#define STUB_BODY_ecx(fn) "push %%eax\n push %%edx\n call _" #fn "\n mov %%eax, %%ecx\n pop %%edx\n pop %%eax\n ret" ::
#define STUB_BODY_eax(fn) "push %%ecx\n push %%edx\n call _" #fn "\n pop %%edx\n pop %%ecx\n ret" ::
STUB(car_ecx, car, ecx)
STUB(car_eax, car, eax)
STUB(bike_ecx, bike, ecx)
STUB(bike_eax, bike, eax)
STUB(boat_ecx, boat, ecx)

__declspec(dllimport) int __stdcall VirtualProtect(void *, unsigned long, unsigned long, unsigned long *);
__declspec(dllimport) unsigned long __stdcall GetModuleFileNameA(void *, char *, unsigned long);
__declspec(dllimport) unsigned __stdcall GetPrivateProfileIntA(const char *, const char *, int, const char *);

static void read_settings(void *inst) {
    char ini[260];
    unsigned long n = GetModuleFileNameA(inst, ini, sizeof(ini));
    if (n < 4 || n >= sizeof(ini))
        return;
    volatile char *ext = ini + n - 3; // byte stores: gtarun's cached JIT code faults on the merged 16-bit store
    ext[0] = 'i';
    ext[1] = 'n';
    ext[2] = 'i';
    int percent = (int)GetPrivateProfileIntA("Steering", "Response", 100, ini);
    if (percent < 25)
        percent = 25;
    if (percent > 250) // past this a 30 fps frame would overshoot the stick
        percent = 250;
    response = (float)percent / 100.0f;
}

static void patch(uint32_t at, uint32_t len, void (*to)(void)) {
    unsigned long old;
    uint8_t *p = (uint8_t *)at;
    VirtualProtect(p, len, 0x40, &old);
    p[0] = 0xE8;
    *(int32_t *)(p + 1) = (int32_t)((uint32_t)to - (at + 5));
    for (uint32_t i = 5; i < len; i++)
        p[i] = 0x90;
    VirtualProtect(p, len, old, &old);
}

static int expect(uint32_t at, const uint8_t *bytes, uint32_t len) {
    for (uint32_t i = 0; i < len; i++)
        if (((uint8_t *)at)[i] != bytes[i])
            return 0;
    return 1;
}

int __stdcall DllMain(void *inst, unsigned long reason, void *reserved) {
    static const uint8_t mov_ecx[] = {0x8B, 0x0D, 0x5C, 0xCB, 0xB7, 0x00};
    static const uint8_t mov_eax[] = {0xA1, 0x5C, 0xCB, 0xB7, 0x00};
    static const struct {
        uint32_t at;
        int ecx;
        void (*to)(void);
    } sites[] = {
        {0x6AD831, 1, car_ecx},  {0x6AD8F0, 0, car_eax}, // CAutomobile::ProcessControlInputs
        {0x6BE46A, 0, bike_eax}, {0x6BE5C4, 1, bike_ecx}, // CBike::ProcessControlInputs
        {0x6F0C27, 1, boat_ecx},                          // CBoat::ProcessControlInputs
    };
    if (reason != 1)
        return 1;
    read_settings(inst);
    for (unsigned i = 0; i < sizeof(sites) / sizeof(sites[0]); i++) // only patch the 1.0 US code we expect
        if (!expect(sites[i].at, sites[i].ecx ? mov_ecx : mov_eax, sites[i].ecx ? 6 : 5))
            return 1;
    for (unsigned i = 0; i < sizeof(sites) / sizeof(sites[0]); i++)
        patch(sites[i].at, sites[i].ecx ? 6 : 5, sites[i].to);
    return 1;
}
