// x87 coverage: float/double arithmetic, conversions, comparisons and transcendental builtins.

int _fltused; // MSVC ABI marker for floating-point use

static double poly(double x) { return ((0.25 * x - 1.5) * x + 3.0) * x - 7.0; }

static float lerp(float a, float b, float t) { return a + (b - a) * t; }

static unsigned mix(unsigned h, double v) {
    long long q = (long long)(v * 4096.0);
    return (h ^ (unsigned)q ^ (unsigned)(q >> 32)) * 16777619u;
}

int __stdcall entry(void) {
    volatile double seed = 1.75;
    unsigned h = 2166136261u;
    double x = seed;
    float f = 0.5f;
    for (int i = 0; i < 40; i++) {
        x = poly(x / 3.0) + __builtin_sqrt(x * x + 1.0);
        f = lerp(f, (float)x, 0.125f);
        h = mix(h, x);
        h = mix(h, f);
        if (x > 100.0)
            x -= 90.0;
        else if (x < -100.0)
            x = -x * 0.5;
        int n = (int)x;
        h ^= (unsigned)n;
        h = mix(h, __builtin_fabs(x) < 3.0 ? 1.0 : (double)(unsigned)(n & 0xFF));
    }
    return (int)h;
}
