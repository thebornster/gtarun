#include "discover.h"

#include "mem.h"

#include <Zydis/Zydis.h>

#include <cstring>
#include <deque>

namespace rt {

namespace {

constexpr uint32_t kScnExecute = 0x20000000;
// lift_block's limit: longer straight-line code continues in a new block.
constexpr int kMaxBlockInsns = 256;
constexpr int kMaxJumpTable = 1024;

struct Range {
    uint32_t lo, hi;
};

const Range *find(const std::vector<Range> &rs, uint32_t a) {
    for (auto &r : rs)
        if (a >= r.lo && a < r.hi)
            return &r;
    return nullptr;
}

} // namespace

Discovered discover_code(uint32_t base, uint32_t entry, const std::vector<uint32_t> &exports) {
    std::vector<Range> exec, seedable, data;
    uint32_t nt = base + rd32(base + 0x3c);
    uint32_t nsec = rd16(nt + 6), sec = nt + 24 + rd16(nt + 20);
    for (uint32_t i = 0; i < nsec; i++, sec += 40) {
        char name[9] = {};
        std::memcpy(name, ptr(sec), 8);
        Range r{base + rd32(sec + 12), base + rd32(sec + 12) + rd32(sec + 8)};
        if (!(rd32(sec + 36) & kScnExecute)) {
            data.push_back(r);
            continue;
        }
        exec.push_back(r);
        bool root = !std::strcmp(name, "_rwcseg") || (entry >= r.lo && entry < r.hi);
        for (uint32_t e : exports)
            root = root || (e >= r.lo && e < r.hi);
        if (root)
            seedable.push_back(r);
    }

    Discovered out;
    uint32_t image_size = rd32(nt + 24 + 56);
    std::vector<bool> queued(image_size), function(image_size);
    std::deque<uint32_t> todo;
    auto add = [&](uint32_t a, bool pointer) {
        if (!find(pointer ? seedable : exec, a) || queued[a - base])
            return;
        queued[a - base] = true;
        todo.push_back(a);
    };
    // Code reached through a pointer or a direct call: what runs as a function, or a switch case.
    auto add_function = [&](uint32_t a, bool pointer) {
        if (!find(pointer ? seedable : exec, a))
            return;
        add(a, pointer);
        if (!function[a - base]) {
            function[a - base] = true;
            out.functions.push_back(a);
        }
    };

    ZydisDecoder dec;
    ZydisDecoderInit(&dec, ZYDIS_MACHINE_MODE_LEGACY_32, ZYDIS_STACK_WIDTH_32);
    auto walk = [&] {
        while (!todo.empty()) {
            uint32_t a = todo.front();
            todo.pop_front();
            out.blocks.push_back(a);
            for (int n = 0;; n++) {
                const Range *r = find(exec, a);
                ZydisDecodedInstruction in;
                ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
                if (!r || !ZYAN_SUCCESS(ZydisDecoderDecodeFull(&dec, ptr(a), r->hi - a, &in, ops)))
                    break;
                if (n == kMaxBlockInsns) {
                    add(a, false);
                    break;
                }
                uint32_t next = a + in.length;
                for (int k = 0; k < in.operand_count_visible; k++) {
                    const ZydisDecodedOperand &op = ops[k];
                    // Function pointers stored or passed as constants (callbacks, vtable setup).
                    if (op.type == ZYDIS_OPERAND_TYPE_IMMEDIATE && !op.imm.is_relative)
                        add_function(uint32_t(op.imm.value.u), true);
                    // Switch tables: jmp [4*reg + table].
                    if (in.mnemonic == ZYDIS_MNEMONIC_JMP && op.type == ZYDIS_OPERAND_TYPE_MEMORY &&
                        op.mem.base == ZYDIS_REGISTER_NONE && op.mem.index != ZYDIS_REGISTER_NONE &&
                        op.mem.scale == 4) {
                        uint32_t t = uint32_t(op.mem.disp.value);
                        for (int e = 0; e < kMaxJumpTable && find(seedable, t) && find(seedable, rd32(t)); e++, t += 4)
                            add_function(rd32(t), true);
                    }
                }
                bool direct = in.operand_count_visible > 0 && ops[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE &&
                              ops[0].imm.is_relative;
                uint32_t target = direct ? next + uint32_t(ops[0].imm.value.s) : 0;
                bool end = true;
                switch (in.meta.category) {
                case ZYDIS_CATEGORY_COND_BR:
                    if (direct)
                        add(target, false);
                    add(next, false);
                    break;
                case ZYDIS_CATEGORY_UNCOND_BR:
                    if (direct)
                        add(target, false);
                    break;
                case ZYDIS_CATEGORY_CALL:
                    if (direct)
                        add_function(target, false);
                    add(next, false); // the return address
                    break;
                case ZYDIS_CATEGORY_RET:
                case ZYDIS_CATEGORY_INTERRUPT: break;
                default: end = in.meta.branch_type != ZYDIS_BRANCH_TYPE_NONE || in.mnemonic == ZYDIS_MNEMONIC_UD2;
                }
                if (end)
                    break;
                a = next;
            }
        }
    };
    // Code reachable from the entry point first: it runs earliest.
    add_function(entry, false);
    for (uint32_t e : exports)
        add_function(e, false);
    walk();
    for (const Range &r : data)
        for (uint32_t a = (r.lo + 3) & ~3u; a + 4 <= r.hi; a += 4)
            add_function(rd32(a), true);
    walk();
    return out;
}

std::vector<uint32_t> discover_blocks(uint32_t base, uint32_t entry, const std::vector<uint32_t> &exports) {
    return discover_code(base, entry, exports).blocks;
}

} // namespace rt
