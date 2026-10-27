#include "interp.h"

#include "f80.h"
#include "mem.h"

#include <unicorn/unicorn.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace rt {

namespace {

// Unicorn-only page in the HLE region holding the GDT that gives FS its base.
constexpr uint32_t kGdt = kHleBase + 0xF0000;
constexpr int kFlatIndex = 2;
constexpr int kFsIndex = 3;

const int kUcGpr[8] = {UC_X86_REG_EAX, UC_X86_REG_ECX, UC_X86_REG_EDX, UC_X86_REG_EBX,
                       UC_X86_REG_ESP, UC_X86_REG_EBP, UC_X86_REG_ESI, UC_X86_REG_EDI};

struct Engine {
    uc_engine *uc = nullptr;
    int vector = -1;
    uint32_t fs_base = ~0u;
    std::vector<WriteRec> *log = nullptr;
};

thread_local Engine t_eng;

bool hook_bad(uc_engine *, uc_mem_type t, uint64_t addr, int size, int64_t, void *) {
    std::fprintf(stderr, "interp: bad access type %d at %llx size %d\n", int(t), (unsigned long long)addr, size);
    return false;
}

void hook_write(uc_engine *, uc_mem_type, uint64_t addr, int size, int64_t, void *) {
    if (!t_eng.log)
        return;
    WriteRec r{uint32_t(addr), uint32_t(size), {}};
    std::memcpy(r.old, ptr(r.addr), std::min<size_t>(size_t(size), sizeof(r.old)));
    t_eng.log->push_back(r);
}

void hook_intr(uc_engine *uc, uint32_t intno, void *) {
    t_eng.vector = int(intno);
    uc_emu_stop(uc);
}

uint64_t descriptor(uint32_t base, uint32_t limit, uint8_t access) {
    uint64_t d = (limit & 0xFFFF) | (uint64_t(base & 0xFFFFFF) << 16) | (uint64_t(access) << 40) |
                 (uint64_t((limit >> 16) & 0xF) << 48) | (uint64_t(0xC) << 52) | (uint64_t(base >> 24) << 56);
    return d;
}

void set_fs(uint32_t base) {
    uint64_t d = descriptor(base, 0xFFFFF, 0x93); // present, ring 0 (Unicorn's CPL), data rw, 32-bit
    uc_mem_write(t_eng.uc, kGdt + 8 * kFsIndex, &d, 8);
    uint32_t sel = kFsIndex << 3;
    uc_reg_write(t_eng.uc, UC_X86_REG_FS, &sel);
    t_eng.fs_base = base;
}

Engine &engine() {
    if (t_eng.uc)
        return t_eng;
    if (uc_open(UC_ARCH_X86, UC_MODE_32, &t_eng.uc) != UC_ERR_OK) {
        std::fprintf(stderr, "interp: uc_open failed\n");
        std::abort();
    }
    // All of guest memory except the null guard, shared with translated code. The HLE region is included
    // because Unicorn prefetches the next instruction, which is a thunk after a call or ret into one.
    uc_err err = uc_mem_map_ptr(t_eng.uc, kGranule, kGdt - kGranule, UC_PROT_ALL, ptr(kGranule));
    if (err != UC_ERR_OK) {
        std::fprintf(stderr, "interp: mapping guest memory: %s\n", uc_strerror(err));
        std::abort();
    }
    uc_hook h, h2, h3;
    uc_hook_add(t_eng.uc, &h, UC_HOOK_INTR, (void *)hook_intr, nullptr, 1, 0);
    uc_hook_add(t_eng.uc, &h3, UC_HOOK_MEM_WRITE, (void *)hook_write, nullptr, 1, 0);
    uc_hook_add(t_eng.uc, &h2, UC_HOOK_MEM_INVALID, (void *)hook_bad, nullptr, 1, 0);
    uc_mem_map(t_eng.uc, kGdt, kPage, UC_PROT_READ | UC_PROT_WRITE);
    uc_x86_mmr gdtr = {0, kGdt, 8 * 8 - 1, 0};
    uc_reg_write(t_eng.uc, UC_X86_REG_GDTR, &gdtr);
    // Once a GDT exists, segment loads consult it, so the flat data segments need real descriptors too.
    uint64_t flat = descriptor(0, 0xFFFFF, 0x93);
    uc_mem_write(t_eng.uc, kGdt + 8 * kFlatIndex, &flat, 8);
    uint32_t sel = kFlatIndex << 3;
    for (int r : {UC_X86_REG_SS, UC_X86_REG_DS, UC_X86_REG_ES, UC_X86_REG_GS})
        uc_reg_write(t_eng.uc, r, &sel);
    return t_eng;
}

} // namespace

void interp_record_writes(std::vector<WriteRec> *log) { t_eng.log = log; }

int interp_step(Ctx &c) {
    Engine &e = engine();
    uc_engine *uc = e.uc;
    if (c.fs_base != e.fs_base)
        set_fs(c.fs_base);
    for (int i = 0; i < 8; i++)
        uc_reg_write(uc, kUcGpr[i], &c.gpr[i]);
    uc_reg_write(uc, UC_X86_REG_EFLAGS, &c.eflags);
    for (int i = 0; i < 8; i++) {
        uint8_t f80[16] = {};
        to_f80(c.st[i], f80);
        uc_reg_write(uc, UC_X86_REG_FP0 + i, f80);
    }
    uint16_t sw = uint16_t(c.fpu_sw | (c.fpu_top << 11)), cw = c.fpu_cw, tag = 0;
    for (int i = 0; i < 8; i++)
        if (!(c.fpu_valid & (1 << i)))
            tag |= 3 << (2 * i);
    uc_reg_write(uc, UC_X86_REG_FPCW, &cw);
    uc_reg_write(uc, UC_X86_REG_FPSW, &sw);
    uc_reg_write(uc, UC_X86_REG_FPTAG, &tag);
    for (int i = 0; i < 8; i++)
        uc_reg_write(uc, UC_X86_REG_XMM0 + i, c.xmm[i]);
    uc_reg_write(uc, UC_X86_REG_MXCSR, &c.mxcsr);

    // The instruction bytes may have changed since Unicorn last translated them.
    uc_ctl_remove_cache(uc, c.eip, c.eip + 16);
    e.vector = -1;
    uc_err err = uc_emu_start(uc, c.eip, 0xFFFFFFFFull, 0, 1);
    int vec = e.vector;
    if (err == UC_ERR_INSN_INVALID)
        vec = 6;
    else if (err != UC_ERR_OK) {
        // Memory faults: report as #PF; eip stays at the faulting instruction.
        std::fprintf(stderr, "interp: %s at %08x\n", uc_strerror(err), c.eip);
        vec = 14;
    }
    if (vec >= 0 && vec != 3)
        return vec; // state is left as before the instruction (int3 reports after it, like hardware)

    for (int i = 0; i < 8; i++)
        uc_reg_read(uc, kUcGpr[i], &c.gpr[i]);
    uc_reg_read(uc, UC_X86_REG_EIP, &c.eip);
    uc_reg_read(uc, UC_X86_REG_EFLAGS, &c.eflags);
    for (int i = 0; i < 8; i++) {
        uint8_t f80[16] = {};
        uc_reg_read(uc, UC_X86_REG_FP0 + i, f80);
        from_f80(f80, &c.st[i]);
    }
    uc_reg_read(uc, UC_X86_REG_FPSW, &sw);
    uc_reg_read(uc, UC_X86_REG_FPCW, &cw);
    uc_reg_read(uc, UC_X86_REG_FPTAG, &tag);
    c.fpu_top = (sw >> 11) & 7;
    c.fpu_sw = sw & ~0x3800;
    c.fpu_cw = cw;
    c.fpu_valid = 0;
    for (int i = 0; i < 8; i++)
        if (((tag >> (2 * i)) & 3) != 3)
            c.fpu_valid |= 1 << i;
    for (int i = 0; i < 8; i++)
        uc_reg_read(uc, UC_X86_REG_XMM0 + i, c.xmm[i]);
    uc_reg_read(uc, UC_X86_REG_MXCSR, &c.mxcsr);
    return vec;
}

} // namespace rt
