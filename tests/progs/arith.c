// Integer and control-flow coverage. Result lands in eax; the harness compares it across backends.

static unsigned fib(unsigned n) {
    unsigned a = 0, b = 1;
    while (n--) {
        unsigned t = a + b;
        a = b;
        b = t;
    }
    return a;
}

static int classify(int v) {
    switch (v & 7) {
    case 0: return 11;
    case 1: return 23;
    case 2: return 37;
    case 3: return 41;
    case 4: return 53;
    case 5: return 67;
    default: return -v;
    }
}

int __stdcall entry(void) {
    volatile unsigned seed = 12345;
    unsigned acc = fib(seed % 40);
    for (int i = 0; i < 64; i++)
        acc = (acc << 3 | acc >> 29) ^ (unsigned)classify((int)(acc + i));
    long long wide = (long long)acc * 0x9E3779B97F4A7C15ll;
    return (int)(wide >> 17) ^ (int)acc;
}
