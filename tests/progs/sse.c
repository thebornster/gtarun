// SSE/SSE2 coverage, built with SSE codegen like modern MSVC mods: scalar and packed float math,
// conversions, compares, shuffles and packed integer ops.
#include <emmintrin.h>

int _fltused; // MSVC ABI marker for floating-point use

static unsigned mix(unsigned h, unsigned v) { return (h ^ v) * 16777619u; }

static unsigned mix_vec(unsigned h, __m128i v) {
    h = mix(h, (unsigned)_mm_cvtsi128_si32(v));
    h = mix(h, (unsigned)_mm_cvtsi128_si32(_mm_srli_si128(v, 4)));
    h = mix(h, (unsigned)_mm_cvtsi128_si32(_mm_srli_si128(v, 8)));
    return mix(h, (unsigned)_mm_cvtsi128_si32(_mm_srli_si128(v, 12)));
}

static float lerp(float a, float b, float t) { return a + (b - a) * t; }

int __stdcall entry(void) {
    volatile float seed = 1.75f;
    volatile double dseed = -2.5;
    unsigned h = 2166136261u;
    float f = seed;
    double d = dseed;
    __m128 acc = _mm_set_ps(1.0f, -2.0f, 0.5f, 3.0f);
    __m128i ints = _mm_set_epi32(7, -9, 300, -40000);
    for (int i = 0; i < 40; i++) {
        f = lerp(f, (float)i * 0.75f, 0.25f) + __builtin_sqrtf(f * f + 1.0f);
        d = d * 1.0625 - (double)f / 3.0;
        if (f > 50.0f)
            f -= 45.0f;
        if (d < -1000.0)
            d = -d * 0.125;
        h = mix(h, (unsigned)(int)f);
        h = mix(h, (unsigned)(long)(d * 16.0));
        h = mix(h, f < (float)d ? 1u : 2u);

        __m128 v = _mm_set_ps(f, (float)d, (float)i, -f);
        acc = _mm_add_ps(_mm_mul_ps(acc, _mm_set1_ps(0.5f)), v);
        acc = _mm_max_ps(_mm_min_ps(acc, _mm_set1_ps(1000.0f)), _mm_set1_ps(-1000.0f));
        acc = _mm_shuffle_ps(acc, _mm_sqrt_ps(_mm_andnot_ps(_mm_set1_ps(-0.0f), acc)), _MM_SHUFFLE(1, 3, 0, 2));
        h = mix(h, (unsigned)_mm_movemask_ps(_mm_cmplt_ps(acc, v)));
        h = mix_vec(h, _mm_cvtps_epi32(acc));
        h = mix_vec(h, _mm_cvttps_epi32(_mm_div_ps(acc, _mm_set1_ps(3.0f))));

        __m128d pd = _mm_set_pd(d, (double)f);
        pd = _mm_unpackhi_pd(_mm_add_pd(pd, _mm_set1_pd(0.25)), _mm_mul_pd(pd, pd));
        h = mix_vec(h, _mm_cvttpd_epi32(pd));
        h = mix(h, (unsigned)_mm_movemask_pd(_mm_cmpge_pd(pd, _mm_set1_pd(2.0))));
        h = mix_vec(h, _mm_castps_si128(_mm_cvtpd_ps(pd)));

        __m128i a = _mm_add_epi32(ints, _mm_set1_epi32(i * 1000));
        __m128i b = _mm_shuffle_epi32(a, _MM_SHUFFLE(0, 1, 2, 3));
        __m128i w = _mm_packs_epi32(a, b);
        h = mix_vec(h, w);
        h = mix_vec(h, _mm_madd_epi16(w, _mm_set1_epi16(-3)));
        h = mix_vec(h, _mm_mulhi_epi16(w, _mm_set1_epi16(12345)));
        h = mix_vec(h, _mm_mul_epu32(a, b));
        __m128i by = _mm_packus_epi16(w, _mm_srai_epi16(w, 3));
        h = mix_vec(h, _mm_sad_epu8(by, _mm_set1_epi8(100)));
        h = mix_vec(h, _mm_avg_epu8(by, _mm_unpacklo_epi8(by, _mm_setzero_si128())));
        h = mix(h, (unsigned)_mm_movemask_epi8(_mm_cmpgt_epi8(by, _mm_set1_epi8(10))));
        h = mix_vec(h, _mm_subs_epu8(by, _mm_set1_epi8(64)));
        h = mix_vec(h, _mm_sll_epi32(a, _mm_cvtsi32_si128(i % 40)));
        h = mix_vec(h, _mm_srl_epi64(a, _mm_cvtsi32_si128(i)));
        h = mix(h, (unsigned)_mm_extract_epi16(_mm_insert_epi16(w, i * 7, 3), (3)));
        ints = _mm_xor_si128(b, _mm_slli_si128(a, 3));
    }
    return (int)h;
}
