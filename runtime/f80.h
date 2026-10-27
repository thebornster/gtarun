// 80-bit extended <-> double conversion for the x87 registers of the Unicorn interpreter.
#pragma once

#include <cmath>
#include <cstdint>
#include <cstring>

inline void to_f80(double d, uint8_t out[10]) {
    uint64_t bits;
    std::memcpy(&bits, &d, 8);
    uint64_t exp = (bits >> 52) & 0x7FF, frac = bits & ((1ull << 52) - 1), m;
    uint16_t e;
    if (exp == 0x7FF) {
        e = 0x7FFF;
        m = (1ull << 63) | (frac << 11);
    } else if (exp == 0) {
        if (frac == 0) {
            e = 0;
            m = 0;
        } else {
            int s = __builtin_clzll(frac);
            m = frac << s;
            e = uint16_t(15372 - s);
        }
    } else {
        e = uint16_t(exp + 16383 - 1023);
        m = (1ull << 63) | (frac << 11);
    }
    e |= uint16_t((bits >> 63) << 15);
    std::memcpy(out, &m, 8);
    std::memcpy(out + 8, &e, 2);
}

// Returns false when the value has no exact-range double equivalent (outside double's normal range).
inline bool from_f80(const uint8_t in[10], double *out) {
    uint64_t m;
    uint16_t se;
    std::memcpy(&m, in, 8);
    std::memcpy(&se, in + 8, 2);
    int e = se & 0x7FFF;
    double v;
    if (e == 0x7FFF)
        v = (m << 1) ? NAN : INFINITY;
    else
        v = std::ldexp(double(m), e - 16446);
    *out = (se & 0x8000) ? -v : v;
    if (e == 0x7FFF || m == 0)
        return true;
    return e > 16383 - 1022 && e < 16383 + 1024;
}
