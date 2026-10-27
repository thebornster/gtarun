// Guest CPU state shared by the lifter, runtime and tests. Layout is ABI: translated code
// addresses fields by offset.
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { R_EAX, R_ECX, R_EDX, R_EBX, R_ESP, R_EBP, R_ESI, R_EDI };

// EFLAGS bits we model.
enum {
    F_CF = 1u << 0,
    F_PF = 1u << 2,
    F_AF = 1u << 4,
    F_ZF = 1u << 6,
    F_SF = 1u << 7,
    F_DF = 1u << 10,
    F_OF = 1u << 11,
};
#define F_MODELED (F_CF | F_PF | F_AF | F_ZF | F_SF | F_DF | F_OF)

// x87 status word condition bits.
enum { FSW_C0 = 1u << 8, FSW_C1 = 1u << 9, FSW_C2 = 1u << 10, FSW_C3 = 1u << 14 };

typedef struct Ctx {
    uint32_t gpr[8];
    uint32_t eip;
    uint32_t eflags;
    uint32_t fs_base;
    uint32_t pad;
    // x87, computed in double precision. st holds physical registers; ST(i) is st[(fpu_top + i) & 7].
    double st[8];
    uint32_t fpu_top;
    uint16_t fpu_sw; // TOP bits are kept in fpu_top, not here
    uint16_t fpu_cw;
    uint8_t fpu_valid; // bit i set when physical register i is not empty
    uint8_t pad2[7];
    // SSE state, only touched by the interpreter fallback so far.
    uint8_t xmm[8][16];
    uint32_t mxcsr;
    uint32_t pad3[3];
} Ctx;

// Translated code signature: void f(Ctx *ctx, uint8_t *mem), where guest address a lives at mem + a.
typedef void (*GuestFn)(Ctx *, uint8_t *);

#ifdef __cplusplus
}
#endif
