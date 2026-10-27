// Call coverage: recursion, calls through pointers and call chains deeper than the JIT follows.

#define NOINLINE __attribute__((noinline))

static NOINLINE unsigned mix(unsigned a, unsigned b) { return (a ^ (b << 7)) + (b >> 3) * 2654435761u; }

static NOINLINE unsigned depth4(unsigned v) { return mix(v, v + 4); }
static NOINLINE unsigned depth3(unsigned v) { return depth4(v * 3) ^ mix(v, 3); }
static NOINLINE unsigned depth2(unsigned v) { return depth3(v + 2) + depth4(v); }
static NOINLINE unsigned depth1(unsigned v) { return depth2(v ^ 1) - depth3(v); }

static NOINLINE unsigned ackermann(unsigned m, unsigned n) {
    if (!m)
        return n + 1;
    if (!n)
        return ackermann(m - 1, 1);
    return ackermann(m - 1, ackermann(m, n - 1));
}

static NOINLINE unsigned twice(unsigned v) { return v * 2 + 1; }
static NOINLINE unsigned rotate(unsigned v) { return v << 5 | v >> 27; }
static NOINLINE unsigned negate(unsigned v) { return ~v + depth1(v & 15); }

typedef unsigned (*Op)(unsigned);

int __stdcall entry(void) {
    static Op ops[] = {twice, rotate, negate, depth1};
    volatile unsigned seed = 777;
    unsigned acc = ackermann(2, seed % 7);
    for (unsigned i = 0; i < 200; i++) {
        acc = ops[(acc ^ i) & 3](acc + i);
        if (acc & 0x100)
            acc = mix(acc, i);
    }
    return (int)acc;
}
