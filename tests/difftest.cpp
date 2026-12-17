// Differential test: lifts single random x86 instructions and compares the JIT-compiled result against
// Unicorn from random register and memory states.
#include "cpu.h"
#include "f80.h"
#include "lift.h"

#include <Zydis/Zydis.h>
#include <llvm/ExecutionEngine/Orc/LLJIT.h>
#include <llvm/ExecutionEngine/Orc/ThreadSafeModule.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Support/TargetSelect.h>
#include <unicorn/unicorn.h>

#include <sys/mman.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

using namespace llvm;

namespace {

constexpr uint32_t kCode = 0x00401000;
constexpr uint32_t kPage = 0x1000;
constexpr uint64_t kGuestSpan = (1ull << 32) + 0x10000;
constexpr int kMaxPages = 64;

struct Rng {
    uint64_t s;
    uint64_t next() {
        uint64_t z = (s += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }
    uint32_t u32() { return uint32_t(next()); }
    uint32_t below(uint32_t n) { return uint32_t(next() % n); }
};

struct Case {
    std::vector<uint8_t> bytes;
    std::string text;
    std::string mnemonic;
    ZydisDecodedInstruction in;
    ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
    GuestFn fn = nullptr;
};

double interesting_fp(Rng &r) {
    static const double vals[] = {0.0, -0.0, 1.0, -1.0, 0.5, 2.0, 3.0, 10.0, 1e-3, 123.456, -7.25, 1.5, 2.5, -2.5,
                                  0.49999999999999994, 2147483647.0, -2147483648.0, 2147483648.0, 32767.5,
                                  9.2233720368547758e18, 1e300, 1e-300, INFINITY, -INFINITY, NAN};
    switch (r.below(3)) {
    case 0: return vals[r.below(sizeof(vals) / sizeof(vals[0]))];
    case 1: return (double(int32_t(r.u32())) / 65536.0);
    default: return std::ldexp(double(r.u32()) - 2147483648.0, int(r.below(80)) - 40);
    }
}

// Deterministic page contents so both sides see the same memory.
void fill_page(uint32_t page, uint64_t seed, uint8_t *out) {
    Rng r{seed ^ (uint64_t(page) * 0x2545F4914F6CDD1Dull)};
    for (uint32_t i = 0; i < kPage; i += 8) {
        uint64_t v = r.next();
        std::memcpy(out + i, &v, 8);
    }
}

uint32_t interesting(Rng &r) {
    static const uint32_t vals[] = {0, 1, 2, 7, 8, 15, 16, 31, 32, 0x7F, 0x80, 0xFF, 0x7FFF, 0x8000, 0xFFFF,
                                    0x7FFFFFFF, 0x80000000, 0xFFFFFFFF, 0xFFFFFFFE, 0x00010000};
    switch (r.below(4)) {
    case 0: return vals[r.below(sizeof(vals) / sizeof(vals[0]))];
    case 1: return r.below(64);
    default: return r.u32();
    }
}

// --- Unicorn side -------------------------------------------------------------------------------

struct UcRun {
    uint64_t seed;
    std::map<uint32_t, std::vector<uint8_t>> pages; // initial contents
    int vector = -1;
    int hits = 0;
    int max_hits = 1;
    bool overflow = false;
};

bool uc_map_page(uc_engine *uc, UcRun *run, uint32_t page) {
    if (run->pages.count(page))
        return true;
    if ((int)run->pages.size() >= kMaxPages) {
        run->overflow = true;
        return false;
    }
    std::vector<uint8_t> data(kPage);
    fill_page(page, run->seed, data.data());
    if (uc_mem_map(uc, page, kPage, UC_PROT_ALL) != UC_ERR_OK)
        return false;
    uc_mem_write(uc, page, data.data(), kPage);
    run->pages[page] = std::move(data);
    return true;
}

bool hook_unmapped(uc_engine *uc, uc_mem_type type, uint64_t addr, int size, int64_t, void *user) {
    auto *run = static_cast<UcRun *>(user);
    if (type == UC_MEM_FETCH_UNMAPPED)
        return false;
    uint64_t first = addr & ~uint64_t(kPage - 1);
    uint64_t last = (addr + std::max(size, 1) - 1) & ~uint64_t(kPage - 1);
    for (uint64_t p = first; p <= last; p += kPage)
        if (!uc_map_page(uc, run, uint32_t(p)))
            return false;
    return true;
}

void hook_code(uc_engine *uc, uint64_t addr, uint32_t, void *user) {
    auto *run = static_cast<UcRun *>(user);
    if (addr != kCode || ++run->hits > run->max_hits)
        uc_emu_stop(uc);
}

void hook_intr(uc_engine *uc, uint32_t intno, void *user) {
    static_cast<UcRun *>(user)->vector = int(intno);
    uc_emu_stop(uc);
}

const int kUcGpr[8] = {UC_X86_REG_EAX, UC_X86_REG_ECX, UC_X86_REG_EDX, UC_X86_REG_EBX,
                       UC_X86_REG_ESP, UC_X86_REG_EBP, UC_X86_REG_ESI, UC_X86_REG_EDI};

struct Outcome {
    Ctx ctx;
    int vector;
    uint16_t sw_raw;
    bool exact; // every x87 register is within double range
};

// Returns false when the state is unusable (too many pages, emulator error).
bool run_unicorn(const Case &c, Ctx &st, UcRun &run, Outcome &out) {
    uc_engine *uc;
    if (uc_open(UC_ARCH_X86, UC_MODE_32, &uc) != UC_ERR_OK)
        return false;
    uc_map_page(uc, &run, kCode);
    uc_mem_write(uc, kCode, c.bytes.data(), c.bytes.size());
    std::memcpy(run.pages[kCode].data(), c.bytes.data(), c.bytes.size());

    uc_hook h1, h2, h3;
    uc_hook_add(uc, &h1, UC_HOOK_MEM_UNMAPPED, (void *)hook_unmapped, &run, 1, 0);
    uc_hook_add(uc, &h2, UC_HOOK_CODE, (void *)hook_code, &run, 1, 0);
    uc_hook_add(uc, &h3, UC_HOOK_INTR, (void *)hook_intr, &run, 1, 0);

    for (int i = 0; i < 8; i++) {
        uint32_t v = st.gpr[i];
        uc_reg_write(uc, kUcGpr[i], &v);
    }
    uint32_t ef = st.eflags;
    uc_reg_write(uc, UC_X86_REG_EFLAGS, &ef);
    uc_reg_read(uc, UC_X86_REG_EFLAGS, &ef);
    st.eflags = ef;

    for (int i = 0; i < 8; i++) {
        uint8_t f80[16] = {};
        to_f80(st.st[i], f80);
        uc_reg_write(uc, UC_X86_REG_FP0 + i, f80);
    }
    uint16_t sw = uint16_t(st.fpu_sw | (st.fpu_top << 11)), cw = st.fpu_cw, tag = 0;
    for (int i = 0; i < 8; i++)
        if (!(st.fpu_valid & (1 << i)))
            tag |= 3 << (2 * i);
    uc_reg_write(uc, UC_X86_REG_FPCW, &cw);
    uc_reg_write(uc, UC_X86_REG_FPSW, &sw);
    uc_reg_write(uc, UC_X86_REG_FPTAG, &tag);
    for (int i = 0; i < 8; i++)
        uc_reg_write(uc, UC_X86_REG_XMM0 + i, st.xmm[i]);
    uc_reg_write(uc, UC_X86_REG_MXCSR, &st.mxcsr);

    uc_err err = uc_emu_start(uc, kCode, 0xFFFFFFFF, 0, 0);
    bool ok = !run.overflow;
    if (err == UC_ERR_INSN_INVALID)
        run.vector = 6;
    else if (err != UC_ERR_OK && err != UC_ERR_FETCH_UNMAPPED)
        ok = false;
    out.vector = run.vector;
    for (int i = 0; i < 8; i++)
        uc_reg_read(uc, kUcGpr[i], &out.ctx.gpr[i]);
    uc_reg_read(uc, UC_X86_REG_EIP, &out.ctx.eip);
    uc_reg_read(uc, UC_X86_REG_EFLAGS, &out.ctx.eflags);
    out.exact = true;
    for (int i = 0; i < 8; i++) {
        uint8_t f80[16] = {};
        uc_reg_read(uc, UC_X86_REG_FP0 + i, f80);
        out.exact &= from_f80(f80, &out.ctx.st[i]);
    }
    uc_reg_read(uc, UC_X86_REG_FPSW, &sw);
    uc_reg_read(uc, UC_X86_REG_FPCW, &cw);
    uc_reg_read(uc, UC_X86_REG_FPTAG, &tag);
    for (int i = 0; i < 8; i++)
        uc_reg_read(uc, UC_X86_REG_XMM0 + i, out.ctx.xmm[i]);
    uc_reg_read(uc, UC_X86_REG_MXCSR, &out.ctx.mxcsr);
    out.sw_raw = sw;
    out.ctx.fpu_top = (sw >> 11) & 7;
    out.ctx.fpu_sw = sw & ~0x3800;
    out.ctx.fpu_cw = cw;
    out.ctx.fpu_valid = 0;
    for (int i = 0; i < 8; i++)
        if (((tag >> (2 * i)) & 3) != 3)
            out.ctx.fpu_valid |= 1 << i;

    // Stash final page contents in place of the initial ones' copies.
    if (ok) {
        for (auto &[page, data] : run.pages) {
            std::vector<uint8_t> fin(kPage);
            uc_mem_read(uc, page, fin.data(), kPage);
            data.insert(data.end(), fin.begin(), fin.end());
        }
    }
    uc_close(uc);
    return ok;
}

// --- host side ----------------------------------------------------------------------------------

uint8_t *g_mem;
int g_raised = -1;

void reset_mem() {
    void *p = mmap(g_mem, kGuestSpan, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
    if (p != g_mem) {
        std::perror("mmap");
        std::exit(1);
    }
}

} // namespace

extern "C" void recomp_raise(Ctx *, uint8_t *, uint32_t vec) { g_raised = int(vec); }

namespace {

// Flags whose value after this instruction is architecturally undefined for this state.
uint32_t undefined_flags(const Case &c, const Ctx &st) {
    uint32_t undef = c.in.cpu_flags ? c.in.cpu_flags->undefined : 0;
    switch (c.in.mnemonic) {
    case ZYDIS_MNEMONIC_FCOMI:
    case ZYDIS_MNEMONIC_FCOMIP:
    case ZYDIS_MNEMONIC_FUCOMI:
    case ZYDIS_MNEMONIC_FUCOMIP:
        // Hardware clears OF, SF, AF; Unicorn leaves them.
        undef |= F_OF | F_SF | F_AF;
        break;
    case ZYDIS_MNEMONIC_SHL:
    case ZYDIS_MNEMONIC_SHR:
    case ZYDIS_MNEMONIC_SAR:
    case ZYDIS_MNEMONIC_ROL:
    case ZYDIS_MNEMONIC_ROR:
    case ZYDIS_MNEMONIC_SHLD:
    case ZYDIS_MNEMONIC_SHRD: {
        const auto &cnt = c.ops[c.in.operand_count_visible - 1];
        uint32_t n = (cnt.type == ZYDIS_OPERAND_TYPE_IMMEDIATE ? uint32_t(cnt.imm.value.u) : st.gpr[R_ECX]) & 31;
        if (n != 1)
            undef |= F_OF;
        if (n >= c.ops[0].size && c.in.mnemonic != ZYDIS_MNEMONIC_ROL && c.in.mnemonic != ZYDIS_MNEMONIC_ROR)
            undef |= F_CF;
        if (n)
            undef |= F_AF;
        break;
    }
    default: break;
    }
    return undef;
}

void optimize(Module &m) {
    LoopAnalysisManager lam;
    FunctionAnalysisManager fam;
    CGSCCAnalysisManager cgam;
    ModuleAnalysisManager mam;
    PassBuilder pb;
    pb.registerModuleAnalyses(mam);
    pb.registerCGSCCAnalyses(cgam);
    pb.registerFunctionAnalyses(fam);
    pb.registerLoopAnalyses(lam);
    pb.crossRegisterProxies(lam, fam, cgam, mam);
    pb.buildPerModuleDefaultPipeline(OptimizationLevel::O2).run(m, mam);
}

void print_state(const char *tag, const Ctx &c, int vec, bool x87) {
    std::printf("      %s eax=%08x ecx=%08x edx=%08x ebx=%08x esp=%08x ebp=%08x esi=%08x edi=%08x eip=%08x fl=%03x",
                tag, c.gpr[0], c.gpr[1], c.gpr[2], c.gpr[3], c.gpr[4], c.gpr[5], c.gpr[6], c.gpr[7], c.eip,
                c.eflags & F_MODELED);
    if (vec >= 0)
        std::printf(" #%d", vec);
    std::printf("\n");
    if (x87) {
        std::printf("           top=%u sw=%04x cw=%04x valid=%02x st:", c.fpu_top, c.fpu_sw, c.fpu_cw, c.fpu_valid);
        for (int i = 0; i < 8; i++)
            std::printf(" %.17g", c.st[i]);
        std::printf("\n");
    }
}

bool is_x87(const Case &c) {
    return c.in.meta.isa_ext == ZYDIS_ISA_EXT_X87 || c.in.mnemonic == ZYDIS_MNEMONIC_FISTTP;
}

bool fp_equal(double a, double b, double rel, bool zero_sign) {
    if (std::isnan(a) || std::isnan(b))
        return std::isnan(a) && std::isnan(b);
    if (rel == 0)
        return std::memcmp(&a, &b, 8) == 0 || (!zero_sign && a == 0 && b == 0);
    return a == b || std::fabs(a - b) <= rel * std::max(std::fabs(a), std::fabs(b)) + 1e-290;
}

bool is_sse(const Case &c) {
    return c.in.meta.isa_ext == ZYDIS_ISA_EXT_SSE || c.in.meta.isa_ext == ZYDIS_ISA_EXT_SSE2;
}

// Lanes may differ only in which NaN they hold: the default NaN's sign differs between x86 and arm64.
bool lanes_equal(const uint8_t *a, const uint8_t *b, bool f64, double rel) {
    for (int i = 0; i < 16; i += f64 ? 8 : 4) {
        double x, y;
        if (f64) {
            std::memcpy(&x, a + i, 8);
            std::memcpy(&y, b + i, 8);
        } else {
            float fx, fy;
            std::memcpy(&fx, a + i, 4);
            std::memcpy(&fy, b + i, 4);
            x = fx, y = fy;
        }
        if (std::memcmp(a + i, b + i, f64 ? 8 : 4) != 0 && !(std::isnan(x) && std::isnan(y)) &&
            !(rel > 0 && fp_equal(x, y, rel, true)))
            return false;
    }
    return true;
}

// Returns true when the states differ in XMM registers or MXCSR (exception flags aren't modeled).
bool sse_differs(const Case &c, const Outcome &want, const Ctx &got) {
    ZydisMnemonic mn = c.in.mnemonic;
    // rcp/rsqrt approximate to 12 bits on x86; the lifter computes them exactly.
    bool approx = mn == ZYDIS_MNEMONIC_RCPSS || mn == ZYDIS_MNEMONIC_RCPPS || mn == ZYDIS_MNEMONIC_RSQRTSS ||
                  mn == ZYDIS_MNEMONIC_RSQRTPS;
    if ((got.mxcsr & ~0x3Fu) != (want.ctx.mxcsr & ~0x3Fu))
        return true;
    for (int i = 0; i < 8; i++)
        if (!lanes_equal(got.xmm[i], want.ctx.xmm[i], false, approx ? 1.0 / 2048 : 0) &&
            !lanes_equal(got.xmm[i], want.ctx.xmm[i], true, 0))
            return true;
    return false;
}

void print_xmm(const char *tag, const Ctx &c) {
    std::printf("      %s mxcsr=%04x", tag, c.mxcsr);
    for (int i = 0; i < 8; i++) {
        std::printf(" x%d=", i);
        for (int j = 15; j >= 0; j--)
            std::printf("%02x", c.xmm[i][j]);
    }
    std::printf("\n");
}

// Returns true when the states differ in modeled x87 state.
bool x87_differs(const Case &c, const Outcome &want, const Ctx &got) {
    ZydisMnemonic mn = c.in.mnemonic;
    bool transcendental = mn == ZYDIS_MNEMONIC_FSIN || mn == ZYDIS_MNEMONIC_FCOS || mn == ZYDIS_MNEMONIC_FSINCOS ||
                          mn == ZYDIS_MNEMONIC_FPTAN || mn == ZYDIS_MNEMONIC_FPATAN || mn == ZYDIS_MNEMONIC_FYL2X ||
                          mn == ZYDIS_MNEMONIC_FYL2XP1 || mn == ZYDIS_MNEMONIC_F2XM1;
    // C1 is only meaningful for these; elsewhere it reports rounding direction, which isn't modeled.
    bool prem = mn == ZYDIS_MNEMONIC_FPREM || mn == ZYDIS_MNEMONIC_FPREM1;
    bool c1 = mn == ZYDIS_MNEMONIC_FXAM || prem;
    // Unicorn returns +0 for an exact fprem remainder; Intel keeps the dividend's sign (zero_sign off).
    uint16_t swmask = FSW_C0 | FSW_C2 | FSW_C3 | (c1 ? FSW_C1 : 0);
    const uint32_t zbits[4] = {FSW_C0, FSW_C1, FSW_C2, FSW_C3};
    for (int i = 0; i < 4; i++)
        if (c.in.fpu_flags && (c.in.fpu_flags->undefined & (1u << i)))
            swmask &= ~zbits[i];
    if (got.fpu_top != want.ctx.fpu_top || (got.fpu_sw & swmask) != (want.ctx.fpu_sw & swmask) ||
        (got.fpu_cw & 0x0F3F) != (want.ctx.fpu_cw & 0x0F3F) || got.fpu_valid != want.ctx.fpu_valid)
        return true;
    for (int i = 0; i < 8; i++)
        if ((want.ctx.fpu_valid & (1 << i)) &&
            !fp_equal(got.st[i], want.ctx.st[i], transcendental ? 1e-9 : 0, !prem))
            return true;
    return false;
}

int usage() {
    std::fprintf(stderr, "usage: difftest [--seed N] [--cases N] [--states N] [--only MNEMONIC] [--per-mnemonic N]\n");
    return 2;
}

} // namespace

int main(int argc, char **argv) {
    uint64_t seed = 1;
    int ncases = 4000, nstates = 32, per_mn = 24;
    std::string only;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (i + 1 >= argc)
            return usage();
        if (a == "--seed")
            seed = std::strtoull(argv[++i], nullptr, 0);
        else if (a == "--cases")
            ncases = std::atoi(argv[++i]);
        else if (a == "--states")
            nstates = std::atoi(argv[++i]);
        else if (a == "--only")
            only = argv[++i];
        else if (a == "--per-mnemonic")
            per_mn = std::atoi(argv[++i]);
        else
            return usage();
    }

    InitializeNativeTarget();
    InitializeNativeTargetAsmPrinter();
    auto jit = cantFail(orc::LLJITBuilder().create());
    auto &jd = jit->getMainJITDylib();
    cantFail(jd.define(orc::absoluteSymbols(
        {{jit->mangleAndIntern("recomp_raise"),
          {orc::ExecutorAddr::fromPtr(&recomp_raise), JITSymbolFlags::Exported | JITSymbolFlags::Callable}}})));

    void *p = mmap(nullptr, kGuestSpan, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) {
        std::perror("mmap");
        return 1;
    }
    g_mem = static_cast<uint8_t *>(p);

    ZydisDecoder dec;
    ZydisDecoderInit(&dec, ZYDIS_MACHINE_MODE_LEGACY_32, ZYDIS_STACK_WIDTH_32);
    ZydisFormatter fmt;
    ZydisFormatterInit(&fmt, ZYDIS_FORMATTER_STYLE_INTEL);

    // Generate cases from random bytes, keeping whatever the lifter accepts.
    Rng rng{seed};
    std::vector<Case> cases;
    std::map<std::string, int> per_count, unsupported;
    std::map<std::vector<uint8_t>, bool> seen;
    auto llctx = std::make_unique<LLVMContext>();
    auto mod = std::make_unique<Module>("difftest", *llctx);
    mod->setDataLayout(jit->getDataLayout());
    for (int attempt = 0; attempt < ncases * 400 && (int)cases.size() < ncases; attempt++) {
        uint8_t buf[16];
        int n = 0;
        uint32_t pr = rng.below(100);
        if (pr < 10)
            buf[n++] = 0x66;
        else if (pr < 13)
            buf[n++] = 0xF0;
        else if (pr < 18)
            buf[n++] = rng.below(2) ? 0xF3 : 0xF2;
        uint32_t op = rng.below(100);
        if (op < 25)
            buf[n++] = 0x0F;
        else if (op < 40)
            buf[n++] = uint8_t(0xD8 + rng.below(8));
        while (n < 16)
            buf[n++] = uint8_t(rng.u32());

        Case c;
        if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&dec, buf, sizeof(buf), &c.in, c.ops)))
            continue;
        c.mnemonic = ZydisMnemonicGetString(c.in.mnemonic);
        if (!only.empty() && strcasecmp(only.c_str(), c.mnemonic.c_str()) != 0)
            continue;
        c.bytes.assign(buf, buf + c.in.length);
        auto pc = per_count.find(c.mnemonic);
        if (seen.count(c.bytes) || (pc != per_count.end() && pc->second >= per_mn))
            continue;
        seen[c.bytes] = true;
        // Unicorn's FS/GS bases need a GDT; FS addressing is covered by the runtime tests instead.
        bool seg = false;
        for (int i = 0; i < c.in.operand_count; i++)
            if (c.ops[i].type == ZYDIS_OPERAND_TYPE_MEMORY &&
                (c.ops[i].mem.segment == ZYDIS_REGISTER_FS || c.ops[i].mem.segment == ZYDIS_REGISTER_GS))
                seg = true;
        if (seg)
            continue;
        // Unicorn quirks: ret's imm16 is sign-extended (Intel zero-extends; compilers never emit >= 0x8000),
        // the F6/F7 /1 test alias raises #UD, and lock neg computes wrong flags.
        if (c.in.mnemonic == ZYDIS_MNEMONIC_RET && c.in.operand_count_visible == 1 && c.ops[0].imm.value.u >= 0x8000)
            continue;
        if (c.in.mnemonic == ZYDIS_MNEMONIC_TEST && (c.in.opcode & 0xFE) == 0xF6 && c.in.raw.modrm.reg == 1)
            continue;
        if (c.in.mnemonic == ZYDIS_MNEMONIC_NEG && (c.in.attributes & ZYDIS_ATTRIB_HAS_LOCK))
            continue;
        // A branch to itself loops forever in translated code; Unicorn only stops it by counting.
        if (c.in.meta.branch_type != ZYDIS_BRANCH_TYPE_NONE && c.ops[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE &&
            c.ops[0].imm.is_relative && int64_t(c.ops[0].imm.value.s) == -int64_t(c.in.length))
            continue;
        // These report the runtime's chosen values, not Unicorn's.
        if (c.in.mnemonic == ZYDIS_MNEMONIC_CPUID || c.in.mnemonic == ZYDIS_MNEMONIC_RDTSC)
            continue;

        std::string name = "t" + std::to_string(cases.size());
        auto res = recomp::lift_block(*mod, kCode, c.bytes.data(), c.bytes.size(), name, 1);
        if (!res.fn) {
            unsupported[res.err]++;
            continue;
        }
        char text[256];
        ZydisFormatterFormatInstruction(&fmt, &c.in, c.ops, c.in.operand_count_visible, text, sizeof(text), kCode,
                                        nullptr);
        c.text = text;
        per_count[c.mnemonic]++;
        cases.push_back(std::move(c));
    }

    if (verifyModule(*mod, &errs())) {
        std::fprintf(stderr, "difftest: lifted module failed verification\n");
        return 1;
    }
    optimize(*mod);
    cantFail(jit->addIRModule(orc::ThreadSafeModule(std::move(mod), orc::ThreadSafeContext(std::move(llctx)))));
    for (size_t i = 0; i < cases.size(); i++)
        cases[i].fn = cantFail(jit->lookup("t" + std::to_string(i))).toPtr<GuestFn>();

    // Run.
    std::map<std::string, int> fails, runs;
    int total_fail = 0, skipped = 0;
    for (auto &c : cases) {
        int shown = 0;
        bool rep = c.in.attributes & (ZYDIS_ATTRIB_HAS_REP | ZYDIS_ATTRIB_HAS_REPE | ZYDIS_ATTRIB_HAS_REPNE);
        for (int s = 0; s < nstates; s++) {
            Ctx st{};
            for (int i = 0; i < 8; i++)
                st.gpr[i] = interesting(rng);
            if (rep)
                st.gpr[R_ECX] = rng.below(48);
            // A plausible stack: real code never runs with esp near the ends of the address space.
            st.gpr[R_ESP] = 0x00100000 + (rng.below(0x01000000) & ~3u);
            st.eflags = 0x2 | (rng.u32() & F_MODELED);
            st.eip = kCode;
            // x87: a stack of k valid registers from TOP; double precision control so results match f64.
            st.fpu_top = rng.below(8);
            int k = int(rng.below(9));
            for (int i = 0; i < 8; i++)
                st.st[i] = interesting_fp(rng);
            for (int i = 0; i < k; i++)
                st.fpu_valid |= uint8_t(1 << ((st.fpu_top + i) & 7));
            st.fpu_sw = uint16_t(rng.u32() & (FSW_C0 | FSW_C1 | FSW_C2 | FSW_C3));
            st.fpu_cw = uint16_t(0x027F | (rng.below(4) == 0 ? rng.below(4) << 10 : 0));
            for (int i = 0; i < 8; i++) {
                for (int j = 0; j < 16; j += 8) {
                    uint64_t v = rng.next();
                    switch (rng.below(3)) {
                    case 0: {
                        double d = interesting_fp(rng);
                        std::memcpy(&v, &d, 8);
                        break;
                    }
                    case 1: {
                        float f[2] = {float(interesting_fp(rng)), float(interesting_fp(rng))};
                        std::memcpy(&v, f, 8);
                        break;
                    }
                    default: break;
                    }
                    std::memcpy(st.xmm[i] + j, &v, 8);
                }
            }
            st.mxcsr = 0x1F80 | (rng.below(4) == 0 ? rng.below(4) << 13 : 0);

            UcRun run;
            run.seed = rng.next();
            run.max_hits = rep ? int(st.gpr[R_ECX]) + 2 : 1;
            Outcome want;
            // Accesses that wrap past 4 GB differ by design: the host mapping is flat, not modular.
            if (!run_unicorn(c, st, run, want) || (run.pages.count(0) && run.pages.count(0xFFFFF000))) {
                skipped++;
                continue;
            }

            reset_mem();
            for (auto &[page, data] : run.pages)
                std::memcpy(g_mem + page, data.data(), kPage);
            // x87 cases the model leaves out: stack faults, values outside double range, partial fprem
            // and out-of-range trig (C2 set), and rounding modes other than nearest outside fist/frndint.
            if (is_x87(c)) {
                ZydisMnemonic mn = c.in.mnemonic;
                bool rounds = mn == ZYDIS_MNEMONIC_FIST || mn == ZYDIS_MNEMONIC_FISTP || mn == ZYDIS_MNEMONIC_FRNDINT;
                // Unicorn also sets C2 and skips the pop for fyl2x outside its domain.
                bool c2_partial = (mn == ZYDIS_MNEMONIC_FPREM || mn == ZYDIS_MNEMONIC_FPREM1 || mn == ZYDIS_MNEMONIC_FSIN ||
                                   mn == ZYDIS_MNEMONIC_FCOS || mn == ZYDIS_MNEMONIC_FSINCOS || mn == ZYDIS_MNEMONIC_FPTAN ||
                                   mn == ZYDIS_MNEMONIC_FYL2X || mn == ZYDIS_MNEMONIC_FYL2XP1) &&
                                  (want.sw_raw & FSW_C2);
                // Unicorn saturates out-of-range fisttp instead of storing the integer indefinite value.
                double st0 = st.st[st.fpu_top];
                if (mn == ZYDIS_MNEMONIC_FISTTP && !(std::fabs(st0) < std::ldexp(1.0, c.ops[0].size - 1)))
                    c2_partial = true;
                // Unicorn computes fprem/fprem1 in inexact double arithmetic (and leaves st0 alone for fprem1
                // when |st0| < |st1|); only trust it where it agrees with the exact libm result.
                double st1 = st.st[(st.fpu_top + 1) & 7];
                double want0 = want.ctx.st[want.ctx.fpu_top];
                if (mn == ZYDIS_MNEMONIC_FPREM && !fp_equal(want0, std::fmod(st0, st1), 0, false))
                    c2_partial = true;
                if (mn == ZYDIS_MNEMONIC_FPREM1 && !fp_equal(want0, std::remainder(st0, st1), 0, false))
                    c2_partial = true;
                // It also loses precision for log2(1+x) and 2^x-1 near zero.
                if ((mn == ZYDIS_MNEMONIC_FYL2XP1 || mn == ZYDIS_MNEMONIC_F2XM1) && std::fabs(st0) < 0x1p-30)
                    c2_partial = true;
                if ((want.sw_raw & 0x40) || !want.exact || c2_partial || (!rounds && (st.fpu_cw & 0x0C00))) {
                    skipped++;
                    continue;
                }
            }
            // SSE arithmetic is modeled for round to nearest only.
            if (is_sse(c) && (st.mxcsr & 0x6000)) {
                ZydisMnemonic mn = c.in.mnemonic;
                if (mn != ZYDIS_MNEMONIC_CVTSS2SI && mn != ZYDIS_MNEMONIC_CVTSD2SI && mn != ZYDIS_MNEMONIC_CVTPS2DQ &&
                    mn != ZYDIS_MNEMONIC_CVTPD2DQ) {
                    skipped++;
                    continue;
                }
            }
            Ctx got = st;
            g_raised = -1;
            c.fn(&got, g_mem);

            uint32_t fmask = F_MODELED & ~undefined_flags(c, st);
            bool bad = (is_x87(c) && x87_differs(c, want, got)) || (is_sse(c) && sse_differs(c, want, got)) ||
                       std::memcmp(got.gpr, want.ctx.gpr, sizeof(got.gpr)) != 0 ||
                       (got.eflags & fmask) != (want.ctx.eflags & fmask) || g_raised != want.vector ||
                       (want.vector < 0 && got.eip != want.ctx.eip);
            uint32_t bad_page = 0;
            for (auto &[page, data] : run.pages) {
                if (std::memcmp(g_mem + page, data.data() + kPage, kPage) != 0) {
                    bad = true;
                    bad_page = page;
                }
            }
            runs[c.mnemonic]++;
            if (!bad)
                continue;
            fails[c.mnemonic]++;
            total_fail++;
            if (shown++ < 2) {
                std::printf("MISMATCH %-40s [", c.text.c_str());
                for (uint8_t b : c.bytes)
                    std::printf(" %02x", b);
                std::printf(" ] flagmask=%03x\n", fmask);
                print_state("in  ", st, -1, is_x87(c));
                print_state("want", want.ctx, want.vector, is_x87(c));
                print_state("got ", got, g_raised, is_x87(c));
                if (is_sse(c)) {
                    print_xmm("in  ", st);
                    print_xmm("want", want.ctx);
                    print_xmm("got ", got);
                }
                if (bad_page) {
                    const uint8_t *w = run.pages[bad_page].data() + kPage, *g = g_mem + bad_page;
                    uint32_t off = 0;
                    while (off < kPage && w[off] == g[off])
                        off++;
                    std::printf("      memory differs at %08x: want", bad_page + off);
                    for (uint32_t i = off; i < off + 8 && i < kPage; i++)
                        std::printf(" %02x", w[i]);
                    std::printf(" got");
                    for (uint32_t i = off; i < off + 8 && i < kPage; i++)
                        std::printf(" %02x", g[i]);
                    std::printf("\n");
                }
            }
        }
    }

    std::printf("\n%zu instruction forms, %zu mnemonics, %d states skipped\n", cases.size(), per_count.size(), skipped);
    if (!fails.empty()) {
        std::printf("failing mnemonics:\n");
        for (auto &[mn, n] : fails)
            std::printf("  %-12s %d/%d\n", mn.c_str(), n, runs[mn]);
    }
    std::vector<std::pair<int, std::string>> un;
    for (auto &[e, n] : unsupported)
        un.push_back({n, e});
    std::sort(un.rbegin(), un.rend());
    std::printf("top unsupported (random-byte frequency):");
    for (size_t i = 0; i < un.size() && i < 20; i++)
        std::printf(" %s(%d)", un[i].second.c_str(), un[i].first);
    std::printf("\n%s: %d mismatches\n", total_fail ? "FAIL" : "PASS", total_fail);
    return total_fail ? 1 : 0;
}
