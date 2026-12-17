#include "lift.h"
#include "cpu.h"

#include <Zydis/Zydis.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/Module.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <functional>
#include <map>
#include <set>
#include <tuple>
#include <vector>

using namespace llvm;

namespace recomp {
namespace {

enum Flag { CF, PF, AF, ZF, SF, DF, OF, NFLAGS };
const uint32_t kFlagBit[NFLAGS] = {F_CF, F_PF, F_AF, F_ZF, F_SF, F_DF, F_OF};

enum Vector : uint32_t { VEC_DE = 0, VEC_BP = 3, VEC_UD = 6 };

struct Unsupported {
    std::string what;
};

uint64_t mask_bits(unsigned bits) { return bits >= 64 ? ~0ull : (1ull << bits) - 1; }

using Decode = std::function<bool(uint32_t, ZydisDecodedInstruction &, ZydisDecodedOperand *)>;

// Code is addressed per inlining frame: frame 0 is the function itself, others are inlined calls.
uint64_t key(int frame, uint32_t a) { return uint64_t(frame) << 32 | a; }

// What to lift: the instructions and the branch targets that stay in the function, and the calls
// followed into their callee's frame.
struct Scan {
    struct Frame {
        int parent;
        uint32_t ret, entry;
        int depth;
    };
    std::set<uint64_t> insns, leaders;
    std::map<uint64_t, int> calls; // call instruction -> callee frame
    std::vector<Frame> frames;
};

class FnLifter {
public:
    FnLifter(Module &m, Function *fn) : m_(m), fn_(fn), b_(m.getContext()) {
        ctx_ = fn->getArg(0);
        mem_ = fn->getArg(1);
        auto *entry = BasicBlock::Create(ctx(), "entry", fn);
        body_ = BasicBlock::Create(ctx(), "body", fn);
        b_.SetInsertPoint(entry);
        for (int i = 0; i < 8; i++) {
            gpr_[i] = b_.CreateAlloca(i32());
            b_.CreateStore(b_.CreateLoad(i32(), ctx_field(offsetof(Ctx, gpr) + 4 * i)), gpr_[i]);
        }
        eip_ = b_.CreateAlloca(i32());
        eflags_ = b_.CreateAlloca(i32());
        Value *ef = b_.CreateLoad(i32(), ctx_field(offsetof(Ctx, eflags)));
        b_.CreateStore(ef, eflags_);
        for (int f = 0; f < NFLAGS; f++) {
            flag_[f] = b_.CreateAlloca(b_.getInt1Ty());
            b_.CreateStore(b_.CreateICmpNE(b_.CreateAnd(ef, kFlagBit[f]), b_.getInt32(0)), flag_[f]);
        }
        // State only some blocks touch (x87) is loaded lazily in front of this branch.
        prologue_end_ = b_.CreateBr(body_);
        b_.SetInsertPoint(body_);
    }

    // Lifts one instruction. Returns false when it ended the block (control transfer or fault).
    bool lift(const ZydisDecodedInstruction &in, const ZydisDecodedOperand *ops, uint32_t addr);

    // Lifts the code at `addr` that `scan` lists. Branches to a scanned leader stay in the function; every
    // other path leaves with eip at the next instruction. Returns the instructions lifted.
    int lift_region(uint32_t addr, const Scan &scan, const LiftOptions &opt, const Decode &decode) {
        scan_ = &scan;
        opt_ = &opt;
        decode_ = &decode;
        labels_[key(0, addr)] = {body_, 0};
        std::vector<uint64_t> todo{key(0, addr)};
        int n = 0;
        while (!todo.empty()) {
            uint64_t k = todo.back();
            todo.pop_back();
            b_.SetInsertPoint(labels_[k].bb);
            depth_ = labels_[k].depth;
            frame_ = int(k >> 32);
            uint32_t a = uint32_t(k);
            for (;;) {
                ZydisDecodedInstruction in;
                ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
                if (!scan.insns.count(key(frame_, a)) || !decode(a, in, ops)) {
                    exit_to(b_.getInt32(a));
                    break;
                }
                failed_at_ = a;
                n++;
                if (!lift(in, ops, a))
                    break;
                a += in.length;
                if (scan.leaders.count(key(frame_, a))) {
                    go(a, frame_);
                    break;
                }
            }
            for (; pending_ < labels_order_.size(); pending_++)
                todo.push_back(labels_order_[pending_]);
        }
        finish();
        return n;
    }

    // Address of the instruction being lifted, for an Unsupported thrown from lift_region.
    uint32_t failed_at() const { return failed_at_; }

private:
    LLVMContext &ctx() { return m_.getContext(); }
    IntegerType *i32() { return b_.getInt32Ty(); }
    IntegerType *ity(unsigned bits) { return b_.getIntNTy(bits); }
    Constant *cint(unsigned bits, uint64_t v) { return ConstantInt::get(ity(bits), v & mask_bits(bits)); }

    Value *ctx_field(size_t off) { return b_.CreateConstInBoundsGEP1_32(b_.getInt8Ty(), ctx_, off); }

    // Flags outside `live` keep their value from entry.
    Value *pack_eflags(uint32_t live = F_MODELED) {
        Value *v = b_.CreateAnd(b_.CreateLoad(i32(), eflags_), ~live);
        for (int f = 0; f < NFLAGS; f++)
            if (live & kFlagBit[f])
                v = b_.CreateOr(v, b_.CreateSelect(b_.CreateLoad(b_.getInt1Ty(), flag_[f]), b_.getInt32(kFlagBit[f]),
                                               b_.getInt32(0)));
        return v;
    }

    // --- registers ---------------------------------------------------------------------------
    struct RegRef {
        int idx;
        unsigned bits;
        unsigned shift;
    };

    static RegRef reg_ref(ZydisRegister r) {
        if (r >= ZYDIS_REGISTER_EAX && r <= ZYDIS_REGISTER_EDI)
            return {r - ZYDIS_REGISTER_EAX, 32, 0};
        if (r >= ZYDIS_REGISTER_AX && r <= ZYDIS_REGISTER_DI)
            return {r - ZYDIS_REGISTER_AX, 16, 0};
        if (r >= ZYDIS_REGISTER_AL && r <= ZYDIS_REGISTER_BL)
            return {r - ZYDIS_REGISTER_AL, 8, 0};
        if (r >= ZYDIS_REGISTER_AH && r <= ZYDIS_REGISTER_BH)
            return {r - ZYDIS_REGISTER_AH, 8, 8};
        throw Unsupported{std::string("register ") + ZydisRegisterGetString(r)};
    }

    Value *gpr(int i) { return b_.CreateLoad(i32(), gpr_[i]); }
    void set_gpr(int i, Value *v) { b_.CreateStore(v, gpr_[i]); }

    Value *read_reg(ZydisRegister r) {
        RegRef ref = reg_ref(r);
        Value *v = gpr(ref.idx);
        if (ref.shift)
            v = b_.CreateLShr(v, ref.shift);
        return ref.bits == 32 ? v : b_.CreateTrunc(v, ity(ref.bits));
    }

    void write_reg(ZydisRegister r, Value *v) {
        RegRef ref = reg_ref(r);
        if (ref.bits == 32)
            return set_gpr(ref.idx, v);
        uint32_t mask = uint32_t(mask_bits(ref.bits)) << ref.shift;
        Value *old = b_.CreateAnd(gpr(ref.idx), ~mask);
        Value *nv = b_.CreateShl(b_.CreateZExt(v, i32()), ref.shift);
        set_gpr(ref.idx, b_.CreateOr(old, nv));
    }

    // Accumulator of the given width (al/ax/eax) and the matching high half (ah/dx/edx).
    static ZydisRegister acc(unsigned bits) {
        return bits == 8 ? ZYDIS_REGISTER_AL : bits == 16 ? ZYDIS_REGISTER_AX : ZYDIS_REGISTER_EAX;
    }
    static ZydisRegister acc_hi(unsigned bits) {
        return bits == 8 ? ZYDIS_REGISTER_AH : bits == 16 ? ZYDIS_REGISTER_DX : ZYDIS_REGISTER_EDX;
    }

    // --- flags -------------------------------------------------------------------------------
    Value *flag(Flag f) { return b_.CreateLoad(b_.getInt1Ty(), flag_[f]); }
    void set_flag(Flag f, Value *v) { b_.CreateStore(v, flag_[f]); }
    void set_flag(Flag f, bool v) { set_flag(f, b_.getInt1(v)); }

    Value *msb(Value *v) { return b_.CreateICmpSLT(v, ConstantInt::get(v->getType(), 0)); }
    Value *bit(Value *v, unsigned n) { return b_.CreateTrunc(b_.CreateLShr(v, n), b_.getInt1Ty()); }

    void set_szp(Value *res) {
        set_flag(ZF, b_.CreateICmpEQ(res, ConstantInt::get(res->getType(), 0)));
        set_flag(SF, msb(res));
        Value *lo = res->getType()->getIntegerBitWidth() == 8 ? res : b_.CreateTrunc(res, b_.getInt8Ty());
        Value *pop = b_.CreateUnaryIntrinsic(Intrinsic::ctpop, lo);
        set_flag(PF, b_.CreateICmpEQ(b_.CreateAnd(pop, b_.getInt8(1)), b_.getInt8(0)));
    }

    void set_af(Value *a, Value *b, Value *res) { set_flag(AF, bit(b_.CreateXor(b_.CreateXor(a, b), res), 4)); }

    Value *do_add(Value *a, Value *b, Value *carry) {
        unsigned n = a->getType()->getIntegerBitWidth();
        Value *res;
        if (carry) {
            IntegerType *w = ity(2 * n);
            Value *wide = b_.CreateAdd(b_.CreateAdd(b_.CreateZExt(a, w), b_.CreateZExt(b, w)), b_.CreateZExt(carry, w));
            res = b_.CreateTrunc(wide, a->getType());
            set_flag(CF, bit(wide, n));
        } else {
            res = b_.CreateAdd(a, b);
            set_flag(CF, b_.CreateICmpULT(res, a));
        }
        set_flag(OF, msb(b_.CreateAnd(b_.CreateXor(a, res), b_.CreateXor(b, res))));
        set_af(a, b, res);
        set_szp(res);
        return res;
    }

    Value *do_sub(Value *a, Value *b, Value *borrow) {
        unsigned n = a->getType()->getIntegerBitWidth();
        Value *res;
        if (borrow) {
            IntegerType *w = ity(2 * n);
            Value *bb = b_.CreateAdd(b_.CreateZExt(b, w), b_.CreateZExt(borrow, w));
            res = b_.CreateSub(b_.CreateSub(a, b), b_.CreateZExt(borrow, a->getType()));
            set_flag(CF, b_.CreateICmpULT(b_.CreateZExt(a, w), bb));
        } else {
            res = b_.CreateSub(a, b);
            set_flag(CF, b_.CreateICmpULT(a, b));
        }
        set_flag(OF, msb(b_.CreateAnd(b_.CreateXor(a, b), b_.CreateXor(a, res))));
        set_af(a, b, res);
        set_szp(res);
        return res;
    }

    Value *do_logic(Value *res) {
        set_flag(CF, false);
        set_flag(OF, false);
        set_szp(res);
        return res;
    }

    // x86 condition code 0..15 (O NO B AE E NE BE A S NS P NP L GE LE G).
    Value *cond(unsigned cc) {
        Value *v;
        switch (cc >> 1) {
        case 0: v = flag(OF); break;
        case 1: v = flag(CF); break;
        case 2: v = flag(ZF); break;
        case 3: v = b_.CreateOr(flag(CF), flag(ZF)); break;
        case 4: v = flag(SF); break;
        case 5: v = flag(PF); break;
        case 6: v = b_.CreateXor(flag(SF), flag(OF)); break;
        default: v = b_.CreateOr(flag(ZF), b_.CreateXor(flag(SF), flag(OF))); break;
        }
        return (cc & 1) ? b_.CreateNot(v) : v;
    }

    // --- memory ------------------------------------------------------------------------------
    Value *ptr(Value *addr) { return b_.CreateInBoundsGEP(b_.getInt8Ty(), mem_, b_.CreateZExt(addr, b_.getInt64Ty())); }
    Value *load(Value *addr, unsigned bits) { return b_.CreateAlignedLoad(ity(bits), ptr(addr), Align(1)); }
    void store(Value *addr, Value *v) { b_.CreateAlignedStore(v, ptr(addr), Align(1)); }

    Value *seg_base(ZydisRegister seg) {
        switch (seg) {
        case ZYDIS_REGISTER_NONE:
        case ZYDIS_REGISTER_CS:
        case ZYDIS_REGISTER_DS:
        case ZYDIS_REGISTER_ES:
        case ZYDIS_REGISTER_SS: return nullptr;
        case ZYDIS_REGISTER_FS: return b_.CreateLoad(i32(), ctx_field(offsetof(Ctx, fs_base)));
        default: throw Unsupported{std::string("segment ") + ZydisRegisterGetString(seg)};
        }
    }

    // Effective address without the segment base (what lea computes).
    Value *ea(const ZydisDecodedOperand &op) {
        const auto &mm = op.mem;
        unsigned aw = in_->address_width;
        Value *a = cint(aw, uint64_t(mm.disp.value));
        if (mm.base != ZYDIS_REGISTER_NONE)
            a = b_.CreateAdd(a, read_reg(mm.base));
        if (mm.index != ZYDIS_REGISTER_NONE)
            a = b_.CreateAdd(a, b_.CreateMul(read_reg(mm.index), cint(aw, mm.scale)));
        return aw == 32 ? a : b_.CreateZExt(a, i32());
    }

    Value *mem_addr(const ZydisDecodedOperand &op) {
        Value *a = ea(op);
        if (Value *base = seg_base(op.mem.segment))
            a = b_.CreateAdd(a, base);
        return a;
    }

    Value *read(const ZydisDecodedOperand &op, unsigned bits) {
        switch (op.type) {
        case ZYDIS_OPERAND_TYPE_REGISTER: return read_reg(op.reg.value);
        case ZYDIS_OPERAND_TYPE_MEMORY: return load(mem_addr(op), bits);
        case ZYDIS_OPERAND_TYPE_IMMEDIATE: return cint(bits, op.imm.value.u);
        default: throw Unsupported{"operand type"};
        }
    }
    Value *read(const ZydisDecodedOperand &op) { return read(op, op.size); }

    void write(const ZydisDecodedOperand &op, Value *v) {
        if (op.type == ZYDIS_OPERAND_TYPE_REGISTER)
            return write_reg(op.reg.value, v);
        if (op.type == ZYDIS_OPERAND_TYPE_MEMORY)
            return store(mem_addr(op), v);
        throw Unsupported{"write operand type"};
    }

    bool locked() const { return in_->attributes & ZYDIS_ATTRIB_HAS_LOCK; }

    // Splits on whether a memory access of `bits` at addr is naturally aligned. arm64 atomics fault on
    // misaligned addresses where x86 would take a split lock; those take the non-atomic path.
    Value *aligned(Value *addr, unsigned bits) {
        return b_.CreateICmpEQ(b_.CreateAnd(addr, bits / 8 - 1), b_.getInt32(0));
    }

    // dst = f(dst); returns the old value. f may return nullptr to skip the write. Locked memory
    // destinations run f in a cmpxchg loop, so f must not branch; flags from the successful iteration win.
    Value *rmw(const ZydisDecodedOperand &dst, const std::function<Value *(Value *)> &f) {
        if (dst.type != ZYDIS_OPERAND_TYPE_MEMORY) {
            Value *old = read(dst);
            if (Value *nv = f(old))
                write(dst, nv);
            return old;
        }
        Value *addr = mem_addr(dst);
        auto plain = [&]() {
            Value *old = load(addr, dst.size);
            if (Value *nv = f(old))
                store(addr, nv);
            return old;
        };
        if (!locked())
            return plain();

        Value *p = ptr(addr);
        Align al(dst.size / 8);
        auto *loop = BasicBlock::Create(ctx(), "lock", fn_);
        auto *slow = BasicBlock::Create(ctx(), "lock.split", fn_);
        auto *done = BasicBlock::Create(ctx(), "locked", fn_);
        b_.CreateCondBr(aligned(addr, dst.size), loop, slow);

        b_.SetInsertPoint(loop);
        auto *old = b_.CreateAlignedLoad(ity(dst.size), p, al);
        old->setAtomic(AtomicOrdering::Monotonic);
        Value *nv = f(old);
        if (!nv)
            nv = old;
        auto *cx = b_.CreateAtomicCmpXchg(p, old, nv, al, AtomicOrdering::SequentiallyConsistent,
                                          AtomicOrdering::SequentiallyConsistent);
        b_.CreateCondBr(b_.CreateExtractValue(cx, 1), done, loop);
        BasicBlock *loop_end = b_.GetInsertBlock();

        b_.SetInsertPoint(slow);
        Value *old2 = plain();
        b_.CreateBr(done);
        BasicBlock *slow_end = b_.GetInsertBlock();

        b_.SetInsertPoint(done);
        PHINode *phi = b_.CreatePHI(ity(dst.size), 2);
        phi->addIncoming(old, loop_end);
        phi->addIncoming(old2, slow_end);
        return phi;
    }

    // --- stack and control flow --------------------------------------------------------------
    void push(Value *v) {
        unsigned bits = v->getType()->getIntegerBitWidth();
        Value *esp = b_.CreateSub(gpr(R_ESP), b_.getInt32(bits / 8));
        store(esp, v);
        set_gpr(R_ESP, esp);
    }

    Value *pop(unsigned bits) {
        Value *esp = gpr(R_ESP);
        Value *v = load(esp, bits);
        set_gpr(R_ESP, b_.CreateAdd(esp, b_.getInt32(bits / 8)));
        return v;
    }

    // Block for a branch to `t` in inlining frame `frame`, or nullptr when the branch leaves the function. A
    // target is entered with one x87 stack depth; a branch arriving with another leaves instead.
    BasicBlock *label(uint32_t t, int frame) {
        uint64_t k = key(frame, t);
        if (!scan_ || !scan_->leaders.count(k) || !scan_->insns.count(k))
            return nullptr;
        auto it = labels_.find(k);
        if (it != labels_.end())
            return it->second.depth == depth_ ? it->second.bb : nullptr;
        auto *bb = BasicBlock::Create(ctx(), "", fn_);
        labels_[k] = {bb, depth_};
        labels_order_.push_back(k);
        return bb;
    }

    // Continues at guest address t, inside the function when possible.
    void go(uint32_t t, int frame) {
        BasicBlock *bb = label(t, frame);
        if (!bb)
            return exit_to(b_.getInt32(t));
        // Loops re-read guest memory each iteration: another thread may be what ends them.
        if (frame == frame_ && t <= addr_)
            b_.CreateFence(AtomicOrdering::SequentiallyConsistent, SyncScope::SingleThread);
        b_.CreateBr(bb);
    }

    void jump(Value *target) {
        if (auto *k = dyn_cast<ConstantInt>(target))
            return go(uint32_t(k->getZExtValue()), frame_);
        exit_to(target);
    }

    // Leaves the function with eip = target. The state flush is shared by all exits with one x87 depth and
    // set of live flags, and emitted by finish(), once every block that may touch x87 slots has been lifted.
    void exit_to(Value *target) {
        uint32_t live = F_MODELED;
        auto *k = dyn_cast<ConstantInt>(target);
        if (k && opt_->flag_liveness)
            live = live_flags(uint32_t(k->getZExtValue()));
        b_.CreateStore(target, eip_);
        b_.CreateBr(tail(depth_, -1, live));
    }

    BasicBlock *tail(int depth, int vec, uint32_t live) {
        BasicBlock *&bb = tails_[{depth, vec, live}];
        if (!bb)
            bb = BasicBlock::Create(ctx(), vec < 0 ? "exit" : "fault", fn_);
        return bb;
    }

    // Flags the code at `t` may read before overwriting them. Straight-line code is followed through direct
    // jumps and calls; past anything else, every flag not yet overwritten counts as read. DF always does.
    uint32_t live_flags(uint32_t t) {
        auto [it, fresh] = live_.try_emplace(t, F_MODELED);
        if (!fresh)
            return it->second;
        uint32_t live = F_DF, written = 0;
        for (int n = 0; n < 16; n++) {
            ZydisDecodedInstruction in;
            ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
            if (!(*decode_)(t, in, ops))
                break;
            live |= in.cpu_flags->tested & F_MODELED & ~written;
            uint32_t w = in.cpu_flags->modified | in.cpu_flags->set_0 | in.cpu_flags->set_1;
            switch (in.mnemonic) {
            // A count of zero leaves the flags alone.
            case ZYDIS_MNEMONIC_SHL:
            case ZYDIS_MNEMONIC_SHR:
            case ZYDIS_MNEMONIC_SAR:
            case ZYDIS_MNEMONIC_ROL:
            case ZYDIS_MNEMONIC_ROR:
                if (ops[1].type != ZYDIS_OPERAND_TYPE_IMMEDIATE || !(ops[1].imm.value.u & 31))
                    w = 0;
                break;
            case ZYDIS_MNEMONIC_RCL:
            case ZYDIS_MNEMONIC_RCR:
            case ZYDIS_MNEMONIC_SHLD:
            case ZYDIS_MNEMONIC_SHRD: w = 0; break;
            default: break;
            }
            written |= w & F_MODELED & ~live;
            if ((written | live) == F_MODELED)
                break;
            bool direct = in.operand_count_visible > 0 && ops[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE &&
                          ops[0].imm.is_relative && in.operand_width == 32;
            uint32_t next = t + in.length;
            if (in.meta.branch_type == ZYDIS_BRANCH_TYPE_NONE)
                t = next;
            else if (direct && (in.meta.category == ZYDIS_CATEGORY_UNCOND_BR || in.meta.category == ZYDIS_CATEGORY_CALL))
                t = next + uint32_t(ops[0].imm.value.s);
            else
                break;
        }
        return it->second = F_MODELED & ~written;
    }

    void finish() {
        FunctionCallee raise = m_.getOrInsertFunction("recomp_raise", b_.getVoidTy(), b_.getPtrTy(), b_.getPtrTy(), i32());
        for (auto &[k, bb] : tails_) {
            auto [depth, vec, live] = k;
            b_.SetInsertPoint(bb);
            depth_ = depth;
            Value *eip = b_.CreateLoad(i32(), eip_);
            flush(eip, live);
            // A fault hands the handler the pre-instruction state; it owns ctx then (it may redirect eip).
            if (vec >= 0)
                b_.CreateCall(raise, {ctx_, mem_, b_.getInt32(vec)});
            else if (opt_->link)
                link(eip);
            b_.CreateRetVoid();
        }
    }

    // Continues in the compiled code recomp_fn_table holds for eip, if any; otherwise falls through to the
    // return to the dispatcher.
    void link(Value *eip) {
        auto *table = m_.getOrInsertGlobal("recomp_fn_table", ArrayType::get(b_.getPtrTy(), 0));
        Value *slot = b_.CreateInBoundsGEP(b_.getPtrTy(), table, b_.CreateZExt(eip, b_.getInt64Ty()));
        Value *fn = b_.CreateLoad(b_.getPtrTy(), slot);
        auto *call = BasicBlock::Create(ctx(), "link", fn_), *ret = BasicBlock::Create(ctx(), "", fn_);
        b_.CreateCondBr(b_.CreateIsNotNull(fn), call, ret);
        b_.SetInsertPoint(call);
        b_.CreateCall(fn_->getFunctionType(), fn, {ctx_, mem_})->setTailCallKind(CallInst::TCK_MustTail);
        b_.CreateRetVoid();
        b_.SetInsertPoint(ret);
    }

    // Writes all lifted state back to ctx.
    void flush(Value *eip, uint32_t live) {
        for (int i = 0; i < 8; i++)
            b_.CreateStore(gpr(i), ctx_field(offsetof(Ctx, gpr) + 4 * i));
        b_.CreateStore(eip, ctx_field(offsetof(Ctx, eip)));
        b_.CreateStore(pack_eflags(live), ctx_field(offsetof(Ctx, eflags)));
        if (x87_)
            flush_x87();
        for (int i = 0; i < 8; i++)
            if (xmm_[i])
                b_.CreateStore(b_.CreateLoad(b_.getInt128Ty(), xmm_[i]), ctx_field(offsetof(Ctx, xmm) + 16 * i));
    }

    void fault(Vector vec) {
        b_.CreateStore(b_.getInt32(addr_), eip_);
        b_.CreateBr(tail(depth_, vec, F_MODELED));
    }

    // Branches to a fault block when `bad` holds and continues in a fresh block otherwise.
    void fault_if(Value *bad, Vector vec) {
        auto *fb = BasicBlock::Create(ctx(), "fault", fn_);
        auto *ok = BasicBlock::Create(ctx(), "ok", fn_);
        b_.CreateCondBr(bad, fb, ok);
        b_.SetInsertPoint(fb);
        fault(vec);
        b_.SetInsertPoint(ok);
    }

    uint32_t branch_target(const ZydisDecodedOperand &op) {
        ZyanU64 t;
        if (!ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(in_, &op, addr_, &t)))
            throw Unsupported{"branch target"};
        return uint32_t(t);
    }

    // --- x87 ---------------------------------------------------------------------------------
    // The register stack is tracked relative to TOP at block entry: slot k is physical register
    // (top0 + k) & 7 and depth_ is the static TOP offset, so every ST(i) access has a constant slot.
    // Slots are loaded on first use and written back on exit.
    Type *f64() { return b_.getDoubleTy(); }

    template <class F> void in_prologue(F f) {
        IRBuilderBase::InsertPointGuard g(b_);
        b_.SetInsertPoint(prologue_end_);
        f();
    }

    void x87_init() {
        if (x87_)
            return;
        x87_ = true;
        in_prologue([&] {
            top0_ = b_.CreateLoad(i32(), ctx_field(offsetof(Ctx, fpu_top)));
            Value *sw = b_.CreateLoad(b_.getInt16Ty(), ctx_field(offsetof(Ctx, fpu_sw)));
            fsw_ = b_.CreateAlloca(b_.getInt16Ty());
            b_.CreateStore(sw, fsw_);
            fcw_ = b_.CreateAlloca(b_.getInt16Ty());
            b_.CreateStore(b_.CreateLoad(b_.getInt16Ty(), ctx_field(offsetof(Ctx, fpu_cw))), fcw_);
            const uint32_t cbits[4] = {FSW_C0, FSW_C1, FSW_C2, FSW_C3};
            for (int i = 0; i < 4; i++) {
                fc_[i] = b_.CreateAlloca(b_.getInt1Ty());
                b_.CreateStore(b_.CreateICmpNE(b_.CreateAnd(sw, uint16_t(cbits[i])), b_.getInt16(0)), fc_[i]);
            }
            valid_in_ = b_.CreateLoad(b_.getInt8Ty(), ctx_field(offsetof(Ctx, fpu_valid)));
        });
    }

    Value *phys_ptr(int slot) {
        Value *idx = b_.CreateAnd(b_.CreateAdd(top0_, b_.getInt32(slot)), 7);
        Value *base = ctx_field(offsetof(Ctx, st));
        return b_.CreateInBoundsGEP(f64(), base, b_.CreateZExt(idx, b_.getInt64Ty()));
    }

    int slot_of(int i) { return (depth_ + i) & 7; }

    void touch(int slot) {
        if (st_[slot])
            return;
        in_prologue([&] {
            st_[slot] = b_.CreateAlloca(f64());
            b_.CreateStore(b_.CreateLoad(f64(), phys_ptr(slot)), st_[slot]);
            stv_[slot] = b_.CreateAlloca(b_.getInt1Ty());
            Value *phys = b_.CreateTrunc(b_.CreateAnd(b_.CreateAdd(top0_, b_.getInt32(slot)), 7), b_.getInt8Ty());
            b_.CreateStore(b_.CreateTrunc(b_.CreateLShr(valid_in_, phys), b_.getInt1Ty()), stv_[slot]);
        });
    }

    Value *st(int i) {
        int s = slot_of(i);
        touch(s);
        return b_.CreateLoad(f64(), st_[s]);
    }
    // Only push and pop change tags; code never writes an empty ST(i) (that is a stack fault).
    void set_st(int i, Value *v) {
        int s = slot_of(i);
        touch(s);
        b_.CreateStore(v, st_[s]);
    }
    void fpush(Value *v) {
        depth_ = (depth_ - 1) & 7;
        set_st(0, v);
        b_.CreateStore(b_.getTrue(), stv_[slot_of(0)]);
    }
    void fpop() {
        int s = slot_of(0);
        touch(s);
        b_.CreateStore(b_.getFalse(), stv_[s]);
        depth_ = (depth_ + 1) & 7;
    }

    Value *fc(int i) { return b_.CreateLoad(b_.getInt1Ty(), fc_[i]); }
    void set_fc(int i, Value *v) { b_.CreateStore(v, fc_[i]); }
    void set_fcc(Value *c3, Value *c2, Value *c0) {
        set_fc(3, c3);
        set_fc(2, c2);
        set_fc(0, c0);
        set_fc(1, b_.getFalse());
    }

    Value *fpu_top() { return b_.CreateAnd(b_.CreateAdd(top0_, b_.getInt32(depth_)), 7); }

    Value *fpu_sw() {
        Value *sw = b_.CreateAnd(b_.CreateLoad(b_.getInt16Ty(), fsw_), uint16_t(~(0x3800 | FSW_C0 | FSW_C1 | FSW_C2 | FSW_C3)));
        const uint32_t cbits[4] = {FSW_C0, FSW_C1, FSW_C2, FSW_C3};
        for (int i = 0; i < 4; i++)
            sw = b_.CreateOr(sw, b_.CreateSelect(fc(i), b_.getInt16(cbits[i]), b_.getInt16(0)));
        return b_.CreateOr(sw, b_.CreateShl(b_.CreateTrunc(fpu_top(), b_.getInt16Ty()), 11));
    }

    void flush_x87() {
        Value *touched = b_.getInt8(0), *valid = b_.getInt8(0);
        for (int s = 0; s < 8; s++) {
            if (!st_[s])
                continue;
            b_.CreateStore(b_.CreateLoad(f64(), st_[s]), phys_ptr(s));
            touched = b_.CreateOr(touched, b_.getInt8(1 << s));
            valid = b_.CreateOr(valid, b_.CreateShl(b_.CreateZExt(b_.CreateLoad(b_.getInt1Ty(), stv_[s]), b_.getInt8Ty()), s));
        }
        // Rotate the slot masks into physical register positions.
        Value *rot = b_.CreateTrunc(top0_, b_.getInt8Ty());
        touched = b_.CreateIntrinsic(Intrinsic::fshl, {b_.getInt8Ty()}, {touched, touched, rot});
        valid = b_.CreateIntrinsic(Intrinsic::fshl, {b_.getInt8Ty()}, {valid, valid, rot});
        b_.CreateStore(b_.CreateOr(b_.CreateAnd(valid_in_, b_.CreateNot(touched)), valid),
                       ctx_field(offsetof(Ctx, fpu_valid)));
        b_.CreateStore(fpu_top(), ctx_field(offsetof(Ctx, fpu_top)));
        b_.CreateStore(b_.CreateAnd(fpu_sw(), uint16_t(~0x3800)), ctx_field(offsetof(Ctx, fpu_sw)));
        b_.CreateStore(b_.CreateLoad(b_.getInt16Ty(), fcw_), ctx_field(offsetof(Ctx, fpu_cw)));
    }

    // --- SSE ---------------------------------------------------------------------------------
    // XMM registers are i128 slots, loaded on first use and written back on exit.
    void xmm_touch(int i) {
        if (xmm_[i])
            return;
        in_prologue([&] {
            xmm_[i] = b_.CreateAlloca(b_.getInt128Ty());
            b_.CreateStore(b_.CreateLoad(b_.getInt128Ty(), ctx_field(offsetof(Ctx, xmm) + 16 * i)), xmm_[i]);
        });
    }
    Value *xmm(int i, Type *ty) {
        xmm_touch(i);
        return b_.CreateBitCast(b_.CreateLoad(b_.getInt128Ty(), xmm_[i]), ty);
    }
    void set_xmm(int i, Value *v) {
        xmm_touch(i);
        b_.CreateStore(b_.CreateBitCast(v, b_.getInt128Ty()), xmm_[i]);
    }
    static int xreg(const ZydisDecodedOperand &o) {
        if (o.type != ZYDIS_OPERAND_TYPE_REGISTER || o.reg.value < ZYDIS_REGISTER_XMM0 || o.reg.value > ZYDIS_REGISTER_XMM7)
            throw Unsupported{"sse operand"};
        return o.reg.value - ZYDIS_REGISTER_XMM0;
    }
    static FixedVectorType *vec(Type *et, unsigned n) { return FixedVectorType::get(et, n); }
    // A full 128-bit source operand as ty.
    Value *xsrc(const ZydisDecodedOperand &o, Type *ty) {
        if (o.type == ZYDIS_OPERAND_TYPE_MEMORY)
            return b_.CreateBitCast(load(mem_addr(o), 128), ty);
        return xmm(xreg(o), ty);
    }
    // The low `bits` of a source operand as an integer.
    Value *xlow(const ZydisDecodedOperand &o, unsigned bits) {
        if (o.type == ZYDIS_OPERAND_TYPE_MEMORY)
            return load(mem_addr(o), bits);
        if (o.type == ZYDIS_OPERAND_TYPE_REGISTER && (o.reg.value < ZYDIS_REGISTER_XMM0 || o.reg.value > ZYDIS_REGISTER_XMM7))
            return read_reg(o.reg.value);
        return b_.CreateTrunc(xmm(xreg(o), b_.getInt128Ty()), ity(bits));
    }
    Value *mxcsr() { return b_.CreateLoad(i32(), ctx_field(offsetof(Ctx, mxcsr))); }
    // Float to int32 the x86 way: rounded per MXCSR (or truncated), out of range and NaN give 0x80000000.
    Value *cvt_i32(Value *v, bool truncate);

    Function *helper(const char *name, FunctionType *ty, const std::function<void(Function *)> &build) {
        if (Function *f = m_.getFunction(name))
            return f;
        Function *f = Function::Create(ty, Function::LinkOnceODRLinkage, name, m_);
        f->setVisibility(GlobalValue::HiddenVisibility);
        IRBuilderBase::InsertPointGuard g(b_);
        build(f);
        return f;
    }

    Value *f80_to_f64(Value *addr);
    void f64_to_f80(Value *addr, Value *v);
    Value *fload(const ZydisDecodedOperand &op);
    Value *fround(Value *v); // per the control word's rounding mode
    Value *fprec(Value *v);  // per the control word's precision; extended is kept as double
    void fcompare(Value *a, Value *b, bool eflags);
    bool lift_x87(const ZydisDecodedInstruction &in, const ZydisDecodedOperand *ops, unsigned nops);
    bool lift_sse(const ZydisDecodedInstruction &in, const ZydisDecodedOperand *ops, unsigned nops);

    // --- instruction groups ------------------------------------------------------------------
    void lift_shift(ZydisMnemonic mn, const ZydisDecodedOperand &dst, const ZydisDecodedOperand &cnt_op);
    void lift_muldiv(ZydisMnemonic mn, const ZydisDecodedOperand *ops, unsigned nops);
    void lift_bt(ZydisMnemonic mn, const ZydisDecodedOperand &dst, const ZydisDecodedOperand &src);
    void lift_string(ZydisMnemonic mn);

    Module &m_;
    Function *fn_;
    IRBuilder<> b_;
    Value *ctx_, *mem_;
    AllocaInst *gpr_[8], *flag_[NFLAGS], *eip_, *eflags_;
    BasicBlock *body_;
    Instruction *prologue_end_;

    const Scan *scan_ = nullptr;
    const LiftOptions *opt_ = nullptr;
    const Decode *decode_ = nullptr;
    struct Label {
        BasicBlock *bb;
        int depth;
    };
    std::map<uint64_t, Label> labels_;
    std::vector<uint64_t> labels_order_;
    size_t pending_ = 0;
    // {x87 depth, fault vector or -1, live flags}: shared exits
    std::map<std::tuple<int, int, uint32_t>, BasicBlock *> tails_;
    std::map<uint32_t, uint32_t> live_;
    uint32_t failed_at_ = 0;
    int frame_ = 0;

    bool x87_ = false;
    int depth_ = 0;
    Value *top0_ = nullptr, *valid_in_ = nullptr;
    AllocaInst *st_[8] = {}, *stv_[8] = {}, *fc_[4] = {}, *fsw_ = nullptr, *fcw_ = nullptr;
    AllocaInst *xmm_[8] = {};

    const ZydisDecodedInstruction *in_ = nullptr;
    uint32_t addr_ = 0, next_ = 0;
};

void FnLifter::lift_shift(ZydisMnemonic mn, const ZydisDecodedOperand &dst, const ZydisDecodedOperand &cnt_op) {
    unsigned n = dst.size;
    Value *c = b_.CreateAnd(b_.CreateZExt(read(cnt_op, 8), i32()), 31);
    Value *nz = b_.CreateICmpNE(c, b_.getInt32(0));
    Value *c64 = b_.CreateZExt(c, b_.getInt64Ty());
    Value *cm1 = b_.CreateAnd(b_.CreateSub(c64, b_.getInt64(1)), 63);
    IntegerType *t = ity(n);

    // Flags only change when the masked count is nonzero.
    auto keep = [&](Flag f, Value *nv) { set_flag(f, b_.CreateSelect(nz, nv, flag(f))); };

    rmw(dst, [&](Value *a) -> Value * {
        Value *res, *cf, *of;
        bool szp = true;
        switch (mn) {
        case ZYDIS_MNEMONIC_SHL: {
            Value *w = b_.CreateShl(b_.CreateZExt(a, b_.getInt64Ty()), c64);
            res = b_.CreateTrunc(w, t);
            cf = bit(w, n);
            of = b_.CreateXor(msb(res), cf);
            break;
        }
        case ZYDIS_MNEMONIC_SHR: {
            Value *w = b_.CreateZExt(a, b_.getInt64Ty());
            res = b_.CreateTrunc(b_.CreateLShr(w, c64), t);
            cf = b_.CreateTrunc(b_.CreateLShr(w, cm1), b_.getInt1Ty());
            of = msb(a);
            break;
        }
        case ZYDIS_MNEMONIC_SAR: {
            Value *w = b_.CreateSExt(a, b_.getInt64Ty());
            res = b_.CreateTrunc(b_.CreateAShr(w, c64), t);
            cf = b_.CreateTrunc(b_.CreateAShr(w, cm1), b_.getInt1Ty());
            of = b_.getFalse();
            break;
        }
        case ZYDIS_MNEMONIC_ROL:
        case ZYDIS_MNEMONIC_ROR: {
            Value *r = b_.CreateTrunc(b_.CreateURem(c, b_.getInt32(n)), t);
            bool left = mn == ZYDIS_MNEMONIC_ROL;
            res = b_.CreateIntrinsic(left ? Intrinsic::fshl : Intrinsic::fshr, {t}, {a, a, r});
            cf = left ? b_.CreateTrunc(res, b_.getInt1Ty()) : msb(res);
            of = left ? b_.CreateXor(msb(res), cf) : b_.CreateXor(msb(res), bit(res, n - 2));
            szp = false;
            break;
        }
        default: throw Unsupported{ZydisMnemonicGetString(mn)};
        }
        keep(CF, cf);
        keep(OF, of);
        if (szp) {
            Value *zf = flag(ZF), *sf = flag(SF), *pf = flag(PF);
            set_szp(res);
            set_flag(ZF, b_.CreateSelect(nz, flag(ZF), zf));
            set_flag(SF, b_.CreateSelect(nz, flag(SF), sf));
            set_flag(PF, b_.CreateSelect(nz, flag(PF), pf));
        }
        return res;
    });
}

void FnLifter::lift_muldiv(ZydisMnemonic mn, const ZydisDecodedOperand *ops, unsigned nops) {
    if (mn == ZYDIS_MNEMONIC_IMUL && nops >= 2) {
        const auto &dst = ops[0];
        unsigned n = dst.size;
        Value *a = read(nops == 3 ? ops[1] : ops[0], n);
        Value *bv = read(nops == 3 ? ops[2] : ops[1], n);
        IntegerType *w = ity(2 * n);
        Value *full = b_.CreateMul(b_.CreateSExt(a, w), b_.CreateSExt(bv, w));
        Value *res = b_.CreateTrunc(full, ity(n));
        Value *ov = b_.CreateICmpNE(b_.CreateSExt(res, w), full);
        set_flag(CF, ov);
        set_flag(OF, ov);
        write(dst, res);
        return;
    }

    unsigned n = ops[0].size;
    IntegerType *t = ity(n), *w = ity(2 * n);
    Value *src = read(ops[0], n);
    bool is_signed = mn == ZYDIS_MNEMONIC_IMUL || mn == ZYDIS_MNEMONIC_IDIV;
    auto ext = [&](Value *v) { return is_signed ? b_.CreateSExt(v, w) : b_.CreateZExt(v, w); };

    // Double-width accumulator: ax for 8-bit, dx:ax / edx:eax otherwise.
    Value *lo = read_reg(acc(n));
    Value *wide_acc = n == 8 ? read_reg(ZYDIS_REGISTER_AX)
                             : b_.CreateOr(b_.CreateShl(b_.CreateZExt(read_reg(acc_hi(n)), w), n), b_.CreateZExt(lo, w));
    auto write_pair = [&](Value *l, Value *h) {
        if (n == 8) {
            write_reg(ZYDIS_REGISTER_AX, b_.CreateOr(b_.CreateShl(b_.CreateZExt(h, w), 8), b_.CreateZExt(l, w)));
        } else {
            write_reg(acc(n), l);
            write_reg(acc_hi(n), h);
        }
    };

    if (mn == ZYDIS_MNEMONIC_MUL || mn == ZYDIS_MNEMONIC_IMUL) {
        Value *full = b_.CreateMul(ext(lo), ext(src));
        Value *rl = b_.CreateTrunc(full, t);
        Value *rh = b_.CreateTrunc(b_.CreateLShr(full, n), t);
        Value *ov = is_signed ? b_.CreateICmpNE(b_.CreateSExt(rl, w), full) : b_.CreateICmpNE(rh, cint(n, 0));
        set_flag(CF, ov);
        set_flag(OF, ov);
        write_pair(rl, rh);
        return;
    }

    // div/idiv: #DE on a zero divisor or a quotient that doesn't fit. Check before dividing; both are UB in IR.
    Value *d = ext(src);
    Value *bad = b_.CreateICmpEQ(src, cint(n, 0));
    if (is_signed) {
        Value *minw = ConstantInt::get(w, APInt::getSignedMinValue(2 * n));
        bad = b_.CreateOr(bad, b_.CreateAnd(b_.CreateICmpEQ(src, cint(n, ~0ull)), b_.CreateICmpEQ(wide_acc, minw)));
    }
    fault_if(bad, VEC_DE);
    Value *q = is_signed ? b_.CreateSDiv(wide_acc, d) : b_.CreateUDiv(wide_acc, d);
    Value *r = is_signed ? b_.CreateSRem(wide_acc, d) : b_.CreateURem(wide_acc, d);
    Value *ql = b_.CreateTrunc(q, t);
    fault_if(b_.CreateICmpNE(is_signed ? b_.CreateSExt(ql, w) : b_.CreateZExt(ql, w), q), VEC_DE);
    write_pair(ql, b_.CreateTrunc(r, t));
}

void FnLifter::lift_bt(ZydisMnemonic mn, const ZydisDecodedOperand &dst, const ZydisDecodedOperand &src) {
    unsigned n = dst.size;
    Value *off = read(src, n);
    ZydisDecodedOperand d = dst;
    Value *bitn;
    if (dst.type == ZYDIS_OPERAND_TYPE_MEMORY && src.type == ZYDIS_OPERAND_TYPE_REGISTER) {
        // Bit-string addressing: the signed register offset selects the word relative to the operand.
        Value *word = b_.CreateAShr(off, int(Log2_32(n)));
        Value *addr = b_.CreateAdd(mem_addr(dst), b_.CreateMul(b_.CreateSExt(word, i32()), b_.getInt32(n / 8)));
        bitn = b_.CreateAnd(off, cint(n, n - 1));
        Value *v = load(addr, n);
        set_flag(CF, b_.CreateTrunc(b_.CreateLShr(v, bitn), b_.getInt1Ty()));
        Value *m = b_.CreateShl(cint(n, 1), bitn);
        Value *nv = mn == ZYDIS_MNEMONIC_BTS   ? b_.CreateOr(v, m)
                    : mn == ZYDIS_MNEMONIC_BTR ? b_.CreateAnd(v, b_.CreateNot(m))
                    : mn == ZYDIS_MNEMONIC_BTC ? b_.CreateXor(v, m)
                                               : nullptr;
        if (locked())
            throw Unsupported{"lock bt* with register offset"};
        if (nv)
            store(addr, nv);
        return;
    }
    bitn = b_.CreateAnd(off, cint(n, n - 1));
    rmw(d, [&](Value *v) -> Value * {
        set_flag(CF, b_.CreateTrunc(b_.CreateLShr(v, bitn), b_.getInt1Ty()));
        Value *m = b_.CreateShl(cint(n, 1), bitn);
        switch (mn) {
        case ZYDIS_MNEMONIC_BTS: return b_.CreateOr(v, m);
        case ZYDIS_MNEMONIC_BTR: return b_.CreateAnd(v, b_.CreateNot(m));
        case ZYDIS_MNEMONIC_BTC: return b_.CreateXor(v, m);
        default: return nullptr;
        }
    });
}

void FnLifter::lift_string(ZydisMnemonic mn) {
    unsigned n = in_->operand_width;
    // Zydis reports the element size through the mnemonic suffix; operand_width matches it.
    bool rep = in_->attributes & (ZYDIS_ATTRIB_HAS_REP | ZYDIS_ATTRIB_HAS_REPE | ZYDIS_ATTRIB_HAS_REPNE);
    bool repne = in_->attributes & ZYDIS_ATTRIB_HAS_REPNE;
    bool f2 = false, f3 = false;
    for (unsigned i = 0; i < in_->raw.prefix_count; i++) {
        f2 |= in_->raw.prefixes[i].value == 0xF2;
        f3 |= in_->raw.prefixes[i].value == 0xF3;
    }
    if (f2 && f3)
        throw Unsupported{"conflicting rep prefixes"};
    bool cmp = mn == ZYDIS_MNEMONIC_CMPSB || mn == ZYDIS_MNEMONIC_CMPSW || mn == ZYDIS_MNEMONIC_CMPSD ||
               mn == ZYDIS_MNEMONIC_SCASB || mn == ZYDIS_MNEMONIC_SCASW || mn == ZYDIS_MNEMONIC_SCASD;

    ZydisRegister seg = ZYDIS_REGISTER_NONE;
    for (unsigned i = 0; i < in_->raw.prefix_count; i++) {
        switch (in_->raw.prefixes[i].value) {
        case 0x64: seg = ZYDIS_REGISTER_FS; break;
        case 0x65: seg = ZYDIS_REGISTER_GS; break;
        }
    }
    Value *src_seg = seg_base(seg);

    BasicBlock *head = nullptr, *body = nullptr, *done = nullptr;
    if (rep) {
        head = BasicBlock::Create(ctx(), "rep", fn_);
        body = BasicBlock::Create(ctx(), "rep.body", fn_);
        done = BasicBlock::Create(ctx(), "rep.done", fn_);
        b_.CreateBr(head);
        b_.SetInsertPoint(head);
        b_.CreateCondBr(b_.CreateICmpEQ(gpr(R_ECX), b_.getInt32(0)), done, body);
        b_.SetInsertPoint(body);
    }

    Value *step = b_.CreateSelect(flag(DF), b_.getInt32(-int(n / 8)), b_.getInt32(n / 8));
    auto src_addr = [&]() {
        Value *a = gpr(R_ESI);
        return src_seg ? b_.CreateAdd(a, src_seg) : a;
    };
    bool uses_esi = true, uses_edi = true;
    switch (mn) {
    case ZYDIS_MNEMONIC_MOVSB:
    case ZYDIS_MNEMONIC_MOVSW:
    case ZYDIS_MNEMONIC_MOVSD: store(gpr(R_EDI), load(src_addr(), n)); break;
    case ZYDIS_MNEMONIC_STOSB:
    case ZYDIS_MNEMONIC_STOSW:
    case ZYDIS_MNEMONIC_STOSD:
        store(gpr(R_EDI), read_reg(acc(n)));
        uses_esi = false;
        break;
    case ZYDIS_MNEMONIC_LODSB:
    case ZYDIS_MNEMONIC_LODSW:
    case ZYDIS_MNEMONIC_LODSD:
        write_reg(acc(n), load(src_addr(), n));
        uses_edi = false;
        break;
    case ZYDIS_MNEMONIC_CMPSB:
    case ZYDIS_MNEMONIC_CMPSW:
    case ZYDIS_MNEMONIC_CMPSD: do_sub(load(src_addr(), n), load(gpr(R_EDI), n), nullptr); break;
    default: // scas
        do_sub(read_reg(acc(n)), load(gpr(R_EDI), n), nullptr);
        uses_esi = false;
        break;
    }
    if (uses_esi)
        set_gpr(R_ESI, b_.CreateAdd(gpr(R_ESI), step));
    if (uses_edi)
        set_gpr(R_EDI, b_.CreateAdd(gpr(R_EDI), step));

    if (rep) {
        set_gpr(R_ECX, b_.CreateSub(gpr(R_ECX), b_.getInt32(1)));
        if (cmp)
            b_.CreateCondBr(repne ? flag(ZF) : b_.CreateNot(flag(ZF)), done, head);
        else
            b_.CreateBr(head);
        b_.SetInsertPoint(done);
    }
}

Value *FnLifter::f80_to_f64(Value *addr) {
    auto *ty = FunctionType::get(f64(), {b_.getPtrTy()}, false);
    Function *f = helper("recomp.f80_to_f64", ty, [&](Function *f) {
        b_.SetInsertPoint(BasicBlock::Create(ctx(), "", f));
        Value *p = f->getArg(0);
        Value *m = b_.CreateAlignedLoad(b_.getInt64Ty(), p, Align(1));
        Value *se = b_.CreateAlignedLoad(b_.getInt16Ty(), b_.CreateConstGEP1_32(b_.getInt8Ty(), p, 8), Align(1));
        Value *e = b_.CreateZExt(b_.CreateAnd(se, 0x7FFF), i32());
        // Finite: significand * 2^(e - 16383 - 63); uitofp rounds the 64-bit significand to nearest.
        Value *fin = b_.CreateIntrinsic(Intrinsic::ldexp, {f64(), i32()},
                                        {b_.CreateUIToFP(m, f64()), b_.CreateSub(e, b_.getInt32(16446))});
        // Inf/NaN: keep the top fraction bits and keep NaNs NaN.
        Value *frac = b_.CreateLShr(b_.CreateShl(m, 1), 12);
        Value *quiet = b_.CreateSelect(b_.CreateICmpNE(frac, b_.getInt64(0)), b_.getInt64(1ull << 51), b_.getInt64(0));
        Value *special = b_.CreateBitCast(b_.CreateOr(b_.CreateOr(b_.getInt64(0x7FF0000000000000ull), frac), quiet), f64());
        Value *v = b_.CreateSelect(b_.CreateICmpEQ(e, b_.getInt32(0x7FFF)), special, fin);
        b_.CreateRet(b_.CreateSelect(msb(se), b_.CreateFNeg(v), v));
    });
    return b_.CreateCall(f, {ptr(addr)});
}

void FnLifter::f64_to_f80(Value *addr, Value *v) {
    auto *ty = FunctionType::get(b_.getVoidTy(), {b_.getPtrTy(), f64()}, false);
    Function *f = helper("recomp.f64_to_f80", ty, [&](Function *f) {
        b_.SetInsertPoint(BasicBlock::Create(ctx(), "", f));
        Value *p = f->getArg(0);
        IntegerType *i64 = b_.getInt64Ty();
        Value *bits = b_.CreateBitCast(f->getArg(1), i64);
        Value *exp = b_.CreateAnd(b_.CreateLShr(bits, 52), 0x7FF);
        Value *frac = b_.CreateAnd(bits, (1ull << 52) - 1);
        // Normal and inf/nan: explicit integer bit plus the fraction.
        Value *m = b_.CreateOr(b_.getInt64(1ull << 63), b_.CreateShl(frac, 11));
        Value *e = b_.CreateSelect(b_.CreateICmpEQ(exp, b_.getInt64(0x7FF)), b_.getInt64(0x7FFF),
                                   b_.CreateAdd(exp, b_.getInt64(16383 - 1023)));
        // Double denormals are normal in 80-bit: normalize the fraction.
        Value *s = b_.CreateIntrinsic(Intrinsic::ctlz, {i64}, {frac, b_.getFalse()});
        Value *dm = b_.CreateShl(frac, b_.CreateAnd(s, 63));
        Value *de = b_.CreateSub(b_.getInt64(15372), s);
        Value *zero_exp = b_.CreateICmpEQ(exp, b_.getInt64(0));
        Value *is_zero = b_.CreateAnd(zero_exp, b_.CreateICmpEQ(frac, b_.getInt64(0)));
        m = b_.CreateSelect(zero_exp, dm, m);
        e = b_.CreateSelect(zero_exp, de, e);
        m = b_.CreateSelect(is_zero, b_.getInt64(0), m);
        e = b_.CreateSelect(is_zero, b_.getInt64(0), e);
        Value *se = b_.CreateOr(b_.CreateTrunc(e, b_.getInt16Ty()),
                                b_.CreateShl(b_.CreateTrunc(b_.CreateLShr(bits, 63), b_.getInt16Ty()), 15));
        b_.CreateAlignedStore(m, p, Align(1));
        b_.CreateAlignedStore(se, b_.CreateConstGEP1_32(b_.getInt8Ty(), p, 8), Align(1));
        b_.CreateRetVoid();
    });
    b_.CreateCall(f, {ptr(addr), v});
}

Value *FnLifter::fload(const ZydisDecodedOperand &op) {
    Value *addr = mem_addr(op);
    switch (op.size) {
    case 32: return b_.CreateFPExt(b_.CreateAlignedLoad(b_.getFloatTy(), ptr(addr), Align(1)), f64());
    case 64: return b_.CreateAlignedLoad(f64(), ptr(addr), Align(1));
    case 80: return f80_to_f64(addr);
    default: throw Unsupported{"x87 operand size"};
    }
}

Value *FnLifter::fround(Value *v) {
    Value *rc = b_.CreateAnd(b_.CreateLShr(b_.CreateLoad(b_.getInt16Ty(), fcw_), 10), 3);
    auto un = [&](Intrinsic::ID id) { return b_.CreateUnaryIntrinsic(id, v); };
    Value *r = b_.CreateSelect(b_.CreateICmpEQ(rc, b_.getInt16(2)), un(Intrinsic::ceil), un(Intrinsic::trunc));
    r = b_.CreateSelect(b_.CreateICmpEQ(rc, b_.getInt16(1)), un(Intrinsic::floor), r);
    return b_.CreateSelect(b_.CreateICmpEQ(rc, b_.getInt16(0)), un(Intrinsic::roundeven), r);
}

// Direct3D 9 sets single precision, and code like CWeather::Update relies on results matching stored floats.
Value *FnLifter::fprec(Value *v) {
    Value *pc = b_.CreateAnd(b_.CreateLoad(b_.getInt16Ty(), fcw_), 0x300);
    Value *single = b_.CreateFPExt(b_.CreateFPTrunc(v, b_.getFloatTy()), v->getType());
    return b_.CreateSelect(b_.CreateICmpEQ(pc, b_.getInt16(0)), single, v);
}

void FnLifter::fcompare(Value *a, Value *bv, bool eflags) {
    Value *uno = b_.CreateFCmpUNO(a, bv);
    Value *lt = b_.CreateOr(b_.CreateFCmpOLT(a, bv), uno);
    Value *eq = b_.CreateOr(b_.CreateFCmpOEQ(a, bv), uno);
    if (!eflags)
        return set_fcc(eq, uno, lt);
    set_flag(ZF, eq);
    set_flag(PF, uno);
    set_flag(CF, lt);
    set_flag(OF, false);
    set_flag(SF, false);
    set_flag(AF, false);
    set_fc(1, b_.getFalse());
}

bool FnLifter::lift_x87(const ZydisDecodedInstruction &in, const ZydisDecodedOperand *ops, unsigned nops) {
    ZydisMnemonic mn = in.mnemonic;
    if (in.meta.isa_ext != ZYDIS_ISA_EXT_X87 && mn != ZYDIS_MNEMONIC_FISTTP)
        return false;
    if (mn == ZYDIS_MNEMONIC_FWAIT || mn == ZYDIS_MNEMONIC_FNOP)
        return true;
    x87_init();

    auto sti = [](const ZydisDecodedOperand &o) {
        if (o.type != ZYDIS_OPERAND_TYPE_REGISTER || o.reg.value < ZYDIS_REGISTER_ST0 || o.reg.value > ZYDIS_REGISTER_ST7)
            throw Unsupported{"x87 operand"};
        return int(o.reg.value - ZYDIS_REGISTER_ST0);
    };
    const ZydisDecodedOperand *memop = nops >= 1 && ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY ? &ops[0] : nullptr;
    auto fconst = [&](double d) { return ConstantFP::get(f64(), d); };
    auto libm = [&](const char *name, std::initializer_list<Value *> args) {
        std::vector<Type *> tys(args.size(), f64());
        return b_.CreateCall(m_.getOrInsertFunction(name, FunctionType::get(f64(), tys, false)), args);
    };
    auto int_load = [&](const ZydisDecodedOperand &op) { return b_.CreateSIToFP(read(op), f64()); };

    switch (mn) {
    case ZYDIS_MNEMONIC_FLD: {
        Value *v = memop ? fload(*memop) : st(sti(ops[0]));
        fpush(v);
        set_fc(1, b_.getFalse());
        return true;
    }
    case ZYDIS_MNEMONIC_FILD: fpush(int_load(*memop)); set_fc(1, b_.getFalse()); return true;
    case ZYDIS_MNEMONIC_FLD1: fpush(fconst(1.0)); return true;
    case ZYDIS_MNEMONIC_FLDZ: fpush(fconst(0.0)); return true;
    case ZYDIS_MNEMONIC_FLDPI: fpush(fconst(3.14159265358979323846)); return true;
    case ZYDIS_MNEMONIC_FLDL2E: fpush(fconst(1.44269504088896340736)); return true;
    case ZYDIS_MNEMONIC_FLDL2T: fpush(fconst(3.32192809488736234787)); return true;
    case ZYDIS_MNEMONIC_FLDLG2: fpush(fconst(0.301029995663981195214)); return true;
    case ZYDIS_MNEMONIC_FLDLN2: fpush(fconst(0.693147180559945309417)); return true;

    case ZYDIS_MNEMONIC_FST:
    case ZYDIS_MNEMONIC_FSTP: {
        Value *v = st(0);
        if (memop) {
            Value *addr = mem_addr(*memop);
            if (memop->size == 32)
                b_.CreateAlignedStore(b_.CreateFPTrunc(v, b_.getFloatTy()), ptr(addr), Align(1));
            else if (memop->size == 64)
                b_.CreateAlignedStore(v, ptr(addr), Align(1));
            else
                f64_to_f80(addr, v);
        } else {
            set_st(sti(ops[0]), v);
        }
        set_fc(1, b_.getFalse());
        if (mn == ZYDIS_MNEMONIC_FSTP)
            fpop();
        return true;
    }
    case ZYDIS_MNEMONIC_FIST:
    case ZYDIS_MNEMONIC_FISTP:
    case ZYDIS_MNEMONIC_FISTTP: {
        unsigned n = memop->size;
        Value *r = mn == ZYDIS_MNEMONIC_FISTTP ? b_.CreateUnaryIntrinsic(Intrinsic::trunc, st(0)) : fround(st(0));
        // Out of range or NaN stores the integer indefinite value (only the sign bit set).
        Value *ok = b_.CreateAnd(b_.CreateFCmpOGE(r, fconst(-std::ldexp(1.0, n - 1))),
                                 b_.CreateFCmpOLT(r, fconst(std::ldexp(1.0, n - 1))));
        Value *iv = b_.CreateFreeze(b_.CreateFPToSI(r, ity(n)));
        store(mem_addr(*memop), b_.CreateSelect(ok, iv, cint(n, 1ull << (n - 1))));
        set_fc(1, b_.getFalse());
        if (mn != ZYDIS_MNEMONIC_FIST)
            fpop();
        return true;
    }

    case ZYDIS_MNEMONIC_FADD:
    case ZYDIS_MNEMONIC_FADDP:
    case ZYDIS_MNEMONIC_FIADD:
    case ZYDIS_MNEMONIC_FSUB:
    case ZYDIS_MNEMONIC_FSUBP:
    case ZYDIS_MNEMONIC_FISUB:
    case ZYDIS_MNEMONIC_FSUBR:
    case ZYDIS_MNEMONIC_FSUBRP:
    case ZYDIS_MNEMONIC_FISUBR:
    case ZYDIS_MNEMONIC_FMUL:
    case ZYDIS_MNEMONIC_FMULP:
    case ZYDIS_MNEMONIC_FIMUL:
    case ZYDIS_MNEMONIC_FDIV:
    case ZYDIS_MNEMONIC_FDIVP:
    case ZYDIS_MNEMONIC_FIDIV:
    case ZYDIS_MNEMONIC_FDIVR:
    case ZYDIS_MNEMONIC_FDIVRP:
    case ZYDIS_MNEMONIC_FIDIVR: {
        bool pop = mn == ZYDIS_MNEMONIC_FADDP || mn == ZYDIS_MNEMONIC_FSUBP || mn == ZYDIS_MNEMONIC_FSUBRP ||
                   mn == ZYDIS_MNEMONIC_FMULP || mn == ZYDIS_MNEMONIC_FDIVP || mn == ZYDIS_MNEMONIC_FDIVRP;
        bool is_int = mn == ZYDIS_MNEMONIC_FIADD || mn == ZYDIS_MNEMONIC_FISUB || mn == ZYDIS_MNEMONIC_FISUBR ||
                      mn == ZYDIS_MNEMONIC_FIMUL || mn == ZYDIS_MNEMONIC_FIDIV || mn == ZYDIS_MNEMONIC_FIDIVR;
        auto op = [&](Value *a, Value *bv) -> Value * {
            switch (mn) {
            case ZYDIS_MNEMONIC_FADD:
            case ZYDIS_MNEMONIC_FADDP:
            case ZYDIS_MNEMONIC_FIADD: return b_.CreateFAdd(a, bv);
            case ZYDIS_MNEMONIC_FSUB:
            case ZYDIS_MNEMONIC_FSUBP:
            case ZYDIS_MNEMONIC_FISUB: return b_.CreateFSub(a, bv);
            case ZYDIS_MNEMONIC_FSUBR:
            case ZYDIS_MNEMONIC_FSUBRP:
            case ZYDIS_MNEMONIC_FISUBR: return b_.CreateFSub(bv, a);
            case ZYDIS_MNEMONIC_FMUL:
            case ZYDIS_MNEMONIC_FMULP:
            case ZYDIS_MNEMONIC_FIMUL: return b_.CreateFMul(a, bv);
            case ZYDIS_MNEMONIC_FDIV:
            case ZYDIS_MNEMONIC_FDIVP:
            case ZYDIS_MNEMONIC_FIDIV: return b_.CreateFDiv(a, bv);
            default: return b_.CreateFDiv(bv, a);
            }
        };
        if (memop) {
            set_st(0, fprec(op(st(0), is_int ? int_load(*memop) : fload(*memop))));
        } else {
            int dst = nops == 2 ? sti(ops[0]) : 1, src = nops == 2 ? sti(ops[1]) : 0;
            set_st(dst, fprec(op(st(dst), st(src))));
        }
        set_fc(1, b_.getFalse());
        if (pop)
            fpop();
        return true;
    }

    case ZYDIS_MNEMONIC_FCOM:
    case ZYDIS_MNEMONIC_FCOMP:
    case ZYDIS_MNEMONIC_FCOMPP:
    case ZYDIS_MNEMONIC_FUCOM:
    case ZYDIS_MNEMONIC_FUCOMP:
    case ZYDIS_MNEMONIC_FUCOMPP:
    case ZYDIS_MNEMONIC_FICOM:
    case ZYDIS_MNEMONIC_FICOMP: {
        Value *src = memop                                 ? (mn == ZYDIS_MNEMONIC_FICOM || mn == ZYDIS_MNEMONIC_FICOMP
                                                                  ? int_load(*memop)
                                                                  : fload(*memop))
                     : nops == 0                           ? st(1)
                                                           : st(sti(ops[nops - 1]));
        fcompare(st(0), src, false);
        int pops = (mn == ZYDIS_MNEMONIC_FCOMPP || mn == ZYDIS_MNEMONIC_FUCOMPP) ? 2
                   : (mn == ZYDIS_MNEMONIC_FCOM || mn == ZYDIS_MNEMONIC_FUCOM || mn == ZYDIS_MNEMONIC_FICOM) ? 0
                                                                                                        : 1;
        for (int i = 0; i < pops; i++)
            fpop();
        return true;
    }
    case ZYDIS_MNEMONIC_FCOMI:
    case ZYDIS_MNEMONIC_FCOMIP:
    case ZYDIS_MNEMONIC_FUCOMI:
    case ZYDIS_MNEMONIC_FUCOMIP:
        fcompare(st(0), st(sti(ops[nops - 1])), true);
        if (mn == ZYDIS_MNEMONIC_FCOMIP || mn == ZYDIS_MNEMONIC_FUCOMIP)
            fpop();
        return true;
    case ZYDIS_MNEMONIC_FTST: fcompare(st(0), fconst(0.0), false); return true;
    case ZYDIS_MNEMONIC_FXAM: {
        Value *v = st(0);
        touch(slot_of(0));
        Value *empty = b_.CreateNot(b_.CreateLoad(b_.getInt1Ty(), stv_[slot_of(0)]));
        Value *nan = b_.CreateFCmpUNO(v, v);
        Value *inf = b_.CreateFCmpOEQ(b_.CreateUnaryIntrinsic(Intrinsic::fabs, v), fconst(INFINITY));
        Value *zero = b_.CreateFCmpOEQ(v, fconst(0.0));
        // Classes as C3 C2 C0. Double denormals are normal in 80-bit, so there is no denormal class here.
        Value *c3 = b_.CreateOr(empty, zero);
        Value *c2 = b_.CreateAnd(b_.CreateNot(empty), b_.CreateNot(b_.CreateOr(nan, zero)));
        Value *c0 = b_.CreateOr(empty, b_.CreateOr(nan, inf));
        set_fcc(c3, c2, c0);
        set_fc(1, msb(b_.CreateBitCast(v, b_.getInt64Ty())));
        return true;
    }

    case ZYDIS_MNEMONIC_FCHS: set_st(0, b_.CreateFNeg(st(0))); set_fc(1, b_.getFalse()); return true;
    case ZYDIS_MNEMONIC_FABS:
        set_st(0, b_.CreateUnaryIntrinsic(Intrinsic::fabs, st(0)));
        set_fc(1, b_.getFalse());
        return true;
    case ZYDIS_MNEMONIC_FSQRT: set_st(0, fprec(b_.CreateUnaryIntrinsic(Intrinsic::sqrt, st(0)))); return true;
    case ZYDIS_MNEMONIC_FRNDINT: set_st(0, fround(st(0))); return true;
    case ZYDIS_MNEMONIC_FSIN:
    case ZYDIS_MNEMONIC_FCOS:
        set_st(0, b_.CreateUnaryIntrinsic(mn == ZYDIS_MNEMONIC_FSIN ? Intrinsic::sin : Intrinsic::cos, st(0)));
        set_fc(2, b_.getFalse());
        return true;
    case ZYDIS_MNEMONIC_FSINCOS: {
        Value *x = st(0);
        set_st(0, b_.CreateUnaryIntrinsic(Intrinsic::sin, x));
        fpush(b_.CreateUnaryIntrinsic(Intrinsic::cos, x));
        set_fc(2, b_.getFalse());
        return true;
    }
    case ZYDIS_MNEMONIC_FPTAN:
        set_st(0, libm("tan", {st(0)}));
        fpush(fconst(1.0));
        set_fc(2, b_.getFalse());
        return true;
    case ZYDIS_MNEMONIC_FPATAN: {
        Value *r = libm("atan2", {st(1), st(0)});
        set_st(1, r);
        fpop();
        return true;
    }
    case ZYDIS_MNEMONIC_FYL2X:
    case ZYDIS_MNEMONIC_FYL2XP1: {
        Value *l = mn == ZYDIS_MNEMONIC_FYL2X
                       ? b_.CreateUnaryIntrinsic(Intrinsic::log2, st(0))
                       : b_.CreateFMul(libm("log1p", {st(0)}), fconst(1.44269504088896340736));
        set_st(1, b_.CreateFMul(st(1), l));
        fpop();
        return true;
    }
    case ZYDIS_MNEMONIC_F2XM1:
        set_st(0, libm("expm1", {b_.CreateFMul(st(0), fconst(0.693147180559945309417))}));
        return true;
    case ZYDIS_MNEMONIC_FSCALE: {
        Value *x = st(0), *y = st(1);
        Value *t = b_.CreateUnaryIntrinsic(Intrinsic::trunc, y);
        t = b_.CreateSelect(b_.CreateFCmpOGT(t, fconst(65536)), fconst(65536), t);
        t = b_.CreateSelect(b_.CreateFCmpOLT(t, fconst(-65536)), fconst(-65536), t);
        Value *r = b_.CreateIntrinsic(Intrinsic::ldexp, {f64(), i32()}, {x, b_.CreateFreeze(b_.CreateFPToSI(t, i32()))});
        set_st(0, b_.CreateSelect(b_.CreateFCmpUNO(x, y), b_.CreateFAdd(x, y), r));
        return true;
    }
    case ZYDIS_MNEMONIC_FPREM:
    case ZYDIS_MNEMONIC_FPREM1: {
        Value *x = st(0), *y = st(1);
        Value *r = mn == ZYDIS_MNEMONIC_FPREM ? b_.CreateFRem(x, y) : libm("remainder", {x, y});
        // C0, C3, C1 take the low bits of the quotient's magnitude.
        Value *qf = b_.CreateUnaryIntrinsic(Intrinsic::roundeven, b_.CreateFDiv(b_.CreateFSub(x, r), y));
        Value *q = b_.CreateFreeze(b_.CreateFPToSI(b_.CreateUnaryIntrinsic(Intrinsic::fabs, qf), b_.getInt64Ty()));
        set_fc(0, bit(q, 2));
        set_fc(3, bit(q, 1));
        set_fc(1, bit(q, 0));
        set_fc(2, b_.getFalse());
        set_st(0, r);
        return true;
    }

    case ZYDIS_MNEMONIC_FXCH: {
        int i = nops ? sti(ops[0]) : 1;
        Value *a = st(0), *bv = st(i);
        set_st(0, bv);
        set_st(i, a);
        set_fc(1, b_.getFalse());
        return true;
    }
    case ZYDIS_MNEMONIC_FCMOVB:
    case ZYDIS_MNEMONIC_FCMOVE:
    case ZYDIS_MNEMONIC_FCMOVBE:
    case ZYDIS_MNEMONIC_FCMOVU:
    case ZYDIS_MNEMONIC_FCMOVNB:
    case ZYDIS_MNEMONIC_FCMOVNE:
    case ZYDIS_MNEMONIC_FCMOVNBE:
    case ZYDIS_MNEMONIC_FCMOVNU: {
        Value *c;
        switch (mn) {
        case ZYDIS_MNEMONIC_FCMOVB:
        case ZYDIS_MNEMONIC_FCMOVNB: c = flag(CF); break;
        case ZYDIS_MNEMONIC_FCMOVE:
        case ZYDIS_MNEMONIC_FCMOVNE: c = flag(ZF); break;
        case ZYDIS_MNEMONIC_FCMOVBE:
        case ZYDIS_MNEMONIC_FCMOVNBE: c = b_.CreateOr(flag(CF), flag(ZF)); break;
        default: c = flag(PF); break;
        }
        if (mn == ZYDIS_MNEMONIC_FCMOVNB || mn == ZYDIS_MNEMONIC_FCMOVNE || mn == ZYDIS_MNEMONIC_FCMOVNBE ||
            mn == ZYDIS_MNEMONIC_FCMOVNU)
            c = b_.CreateNot(c);
        set_st(0, b_.CreateSelect(c, st(sti(ops[nops - 1])), st(0)));
        return true;
    }

    case ZYDIS_MNEMONIC_FNSTSW:
        if (ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER)
            write_reg(ZYDIS_REGISTER_AX, fpu_sw());
        else
            store(mem_addr(ops[0]), fpu_sw());
        return true;
    case ZYDIS_MNEMONIC_FNSTCW: store(mem_addr(ops[0]), b_.CreateLoad(b_.getInt16Ty(), fcw_)); return true;
    case ZYDIS_MNEMONIC_FLDCW: b_.CreateStore(load(mem_addr(ops[0]), 16), fcw_); return true;
    case ZYDIS_MNEMONIC_FNCLEX:
        b_.CreateStore(b_.CreateAnd(b_.CreateLoad(b_.getInt16Ty(), fsw_), uint16_t(~0x80FF)), fsw_);
        return true;
    case ZYDIS_MNEMONIC_FFREE: {
        int s = slot_of(sti(ops[0]));
        touch(s);
        b_.CreateStore(b_.getFalse(), stv_[s]);
        return true;
    }
    case ZYDIS_MNEMONIC_FDECSTP: depth_ = (depth_ - 1) & 7; set_fc(1, b_.getFalse()); return true;
    case ZYDIS_MNEMONIC_FINCSTP: depth_ = (depth_ + 1) & 7; set_fc(1, b_.getFalse()); return true;

    default: throw Unsupported{ZydisMnemonicGetString(mn)};
    }
}

Value *FnLifter::cvt_i32(Value *v, bool truncate) {
    Type *ty = v->getType();
    if (!truncate) {
        // MXCSR.RC: nearest even, down, up, toward zero.
        Value *rc = b_.CreateAnd(b_.CreateLShr(mxcsr(), 13), 3);
        Value *r = b_.CreateUnaryIntrinsic(Intrinsic::roundeven, v);
        r = b_.CreateSelect(b_.CreateICmpEQ(rc, b_.getInt32(1)), b_.CreateUnaryIntrinsic(Intrinsic::floor, v), r);
        r = b_.CreateSelect(b_.CreateICmpEQ(rc, b_.getInt32(2)), b_.CreateUnaryIntrinsic(Intrinsic::ceil, v), r);
        v = b_.CreateSelect(b_.CreateICmpEQ(rc, b_.getInt32(3)), b_.CreateUnaryIntrinsic(Intrinsic::trunc, v), r);
    }
    Type *it = ty->isVectorTy() ? (Type *)vec(i32(), cast<FixedVectorType>(ty)->getNumElements()) : i32();
    Value *lo = ty->getScalarType()->isDoubleTy() ? b_.CreateFCmpOGT(v, ConstantFP::get(ty, -2147483649.0))
                                                  : b_.CreateFCmpOGE(v, ConstantFP::get(ty, -2147483648.0));
    Value *ok = b_.CreateAnd(lo, b_.CreateFCmpOLT(v, ConstantFP::get(ty, 2147483648.0)));
    Value *n = b_.CreateIntrinsic(Intrinsic::fptosi_sat, {it, ty}, {v});
    return b_.CreateSelect(ok, n, ConstantInt::get(it, 0x80000000u));
}

bool FnLifter::lift_sse(const ZydisDecodedInstruction &in, const ZydisDecodedOperand *ops, unsigned nops) {
    if (in.meta.isa_ext != ZYDIS_ISA_EXT_SSE && in.meta.isa_ext != ZYDIS_ISA_EXT_SSE2)
        return false;
    ZydisMnemonic mn = in.mnemonic;
    Type *f32 = b_.getFloatTy(), *i64 = ity(64), *i128 = b_.getInt128Ty();
    FixedVectorType *ps = vec(f32, 4), *pd = vec(f64(), 2), *b16 = vec(ity(8), 16), *w8 = vec(ity(16), 8),
                    *d4 = vec(i32(), 4), *q2 = vec(i64, 2);
    const ZydisDecodedOperand &dst = ops[0], &src = ops[1];
    bool mem_dst = nops > 0 && dst.type == ZYDIS_OPERAND_TYPE_MEMORY;
    uint32_t imm = nops > 0 && ops[nops - 1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE ? uint32_t(ops[nops - 1].imm.value.u & 0xFF) : 0;
    using Op = std::function<Value *(Value *, Value *)>;
    // Arithmetic rounds to nearest; only the int conversions follow MXCSR's rounding control.

    // Scalar forms: the low element of dst becomes f(dst, src); the rest of dst stays.
    auto scalar = [&](bool dbl, const Op &f) {
        int d = xreg(dst);
        Value *dv = xmm(d, dbl ? pd : ps);
        Value *a = b_.CreateExtractElement(dv, uint64_t(0));
        Value *b = b_.CreateBitCast(xlow(src, dbl ? 64 : 32), dbl ? f64() : f32);
        set_xmm(d, b_.CreateInsertElement(dv, f(a, b), uint64_t(0)));
    };
    auto packed = [&](Type *vt, const Op &f) {
        int d = xreg(dst);
        Value *a = xmm(d, vt);
        set_xmm(d, f(a, xsrc(src, vt)));
    };
    // Replaces `bits` bits of a 128-bit value at `shift`.
    auto merge = [&](Value *old, Value *part, unsigned bits, unsigned shift) {
        APInt m = APInt::getBitsSet(128, shift, shift + bits);
        return b_.CreateOr(b_.CreateAnd(old, ConstantInt::get(ctx(), ~m)), b_.CreateShl(b_.CreateZExt(part, i128), shift));
    };
    auto shuffle = [&](Value *a, Value *b, std::vector<int> m) { return b_.CreateShuffleVector(a, b, m); };
    auto bin = [&](Intrinsic::ID id) { return Op([this, id](Value *a, Value *b) { return b_.CreateBinaryIntrinsic(id, a, b); }); };
    // Elementwise f on a and b widened to twice their element size, truncated back.
    auto widened = [&](FixedVectorType *vt, bool sign, const Op &f) {
        return Op([=](Value *a, Value *b) {
            auto *wt = vec(ity(vt->getScalarSizeInBits() * 2), vt->getNumElements());
            a = sign ? b_.CreateSExt(a, wt) : b_.CreateZExt(a, wt);
            b = sign ? b_.CreateSExt(b, wt) : b_.CreateZExt(b, wt);
            return b_.CreateTrunc(f(a, b), vt);
        });
    };
    auto elem_type = [&](char c) -> FixedVectorType * { return c == 'b' ? b16 : c == 'w' ? w8 : c == 'd' ? d4 : q2; };
    auto fcmp = [&](Value *a, Value *b) {
        static const CmpInst::Predicate pred[8] = {CmpInst::FCMP_OEQ, CmpInst::FCMP_OLT, CmpInst::FCMP_OLE,
                                                   CmpInst::FCMP_UNO, CmpInst::FCMP_UNE, CmpInst::FCMP_UGE,
                                                   CmpInst::FCMP_UGT, CmpInst::FCMP_ORD};
        Value *c = b_.CreateFCmp(pred[imm & 7], a, b);
        Type *it = a->getType()->isVectorTy() ? (a->getType()->getScalarType()->isDoubleTy() ? (Type *)q2 : d4)
                                              : ity(a->getType()->getPrimitiveSizeInBits());
        return b_.CreateBitCast(b_.CreateSExt(c, it), a->getType());
    };

    struct FArith {
        ZydisMnemonic ss, sd, ps, pd;
        int k;
    };
    static const FArith farith[] = {
        {ZYDIS_MNEMONIC_ADDSS, ZYDIS_MNEMONIC_ADDSD, ZYDIS_MNEMONIC_ADDPS, ZYDIS_MNEMONIC_ADDPD, 0},
        {ZYDIS_MNEMONIC_SUBSS, ZYDIS_MNEMONIC_SUBSD, ZYDIS_MNEMONIC_SUBPS, ZYDIS_MNEMONIC_SUBPD, 1},
        {ZYDIS_MNEMONIC_MULSS, ZYDIS_MNEMONIC_MULSD, ZYDIS_MNEMONIC_MULPS, ZYDIS_MNEMONIC_MULPD, 2},
        {ZYDIS_MNEMONIC_DIVSS, ZYDIS_MNEMONIC_DIVSD, ZYDIS_MNEMONIC_DIVPS, ZYDIS_MNEMONIC_DIVPD, 3},
        {ZYDIS_MNEMONIC_MINSS, ZYDIS_MNEMONIC_MINSD, ZYDIS_MNEMONIC_MINPS, ZYDIS_MNEMONIC_MINPD, 4},
        {ZYDIS_MNEMONIC_MAXSS, ZYDIS_MNEMONIC_MAXSD, ZYDIS_MNEMONIC_MAXPS, ZYDIS_MNEMONIC_MAXPD, 5},
        {ZYDIS_MNEMONIC_SQRTSS, ZYDIS_MNEMONIC_SQRTSD, ZYDIS_MNEMONIC_SQRTPS, ZYDIS_MNEMONIC_SQRTPD, 6},
        // Exact where x86 approximates to 12 bits.
        {ZYDIS_MNEMONIC_RCPSS, ZYDIS_MNEMONIC_INVALID, ZYDIS_MNEMONIC_RCPPS, ZYDIS_MNEMONIC_INVALID, 7},
        {ZYDIS_MNEMONIC_RSQRTSS, ZYDIS_MNEMONIC_INVALID, ZYDIS_MNEMONIC_RSQRTPS, ZYDIS_MNEMONIC_INVALID, 8},
        {ZYDIS_MNEMONIC_CMPSS, ZYDIS_MNEMONIC_CMPSD, ZYDIS_MNEMONIC_CMPPS, ZYDIS_MNEMONIC_CMPPD, 9},
    };
    for (const FArith &fa : farith) {
        if (mn != fa.ss && mn != fa.sd && mn != fa.ps && mn != fa.pd)
            continue;
        // Predicates past 7 are AVX only.
        if (fa.k == 9 && imm > 7)
            throw Unsupported{"cmp predicate"};
        Op f = [&, k = fa.k](Value *a, Value *b) -> Value * {
            switch (k) {
            case 0: return b_.CreateFAdd(a, b);
            case 1: return b_.CreateFSub(a, b);
            case 2: return b_.CreateFMul(a, b);
            case 3: return b_.CreateFDiv(a, b);
            // x86 min/max return the source when either is NaN or both are zero.
            case 4: return b_.CreateSelect(b_.CreateFCmpOLT(a, b), a, b);
            case 5: return b_.CreateSelect(b_.CreateFCmpOGT(a, b), a, b);
            case 6: return b_.CreateUnaryIntrinsic(Intrinsic::sqrt, b);
            case 7: return b_.CreateFDiv(ConstantFP::get(b->getType(), 1.0), b);
            case 8: return b_.CreateFDiv(ConstantFP::get(b->getType(), 1.0), b_.CreateUnaryIntrinsic(Intrinsic::sqrt, b));
            default: return fcmp(a, b);
            }
        };
        if (mn == fa.ss || mn == fa.sd)
            scalar(mn == fa.sd, f);
        else
            packed(mn == fa.pd ? pd : ps, f);
        return true;
    }

    switch (mn) {
    // --- logic ---
    case ZYDIS_MNEMONIC_ANDPS:
    case ZYDIS_MNEMONIC_ANDPD:
    case ZYDIS_MNEMONIC_PAND: packed(i128, [&](Value *a, Value *b) { return b_.CreateAnd(a, b); }); return true;
    case ZYDIS_MNEMONIC_ANDNPS:
    case ZYDIS_MNEMONIC_ANDNPD:
    case ZYDIS_MNEMONIC_PANDN: packed(i128, [&](Value *a, Value *b) { return b_.CreateAnd(b_.CreateNot(a), b); }); return true;
    case ZYDIS_MNEMONIC_ORPS:
    case ZYDIS_MNEMONIC_ORPD:
    case ZYDIS_MNEMONIC_POR: packed(i128, [&](Value *a, Value *b) { return b_.CreateOr(a, b); }); return true;
    case ZYDIS_MNEMONIC_XORPS:
    case ZYDIS_MNEMONIC_XORPD:
    case ZYDIS_MNEMONIC_PXOR:
        if (src.type == ZYDIS_OPERAND_TYPE_REGISTER && src.reg.value == dst.reg.value) {
            set_xmm(xreg(dst), ConstantInt::get(i128, 0));
            return true;
        }
        packed(i128, [&](Value *a, Value *b) { return b_.CreateXor(a, b); });
        return true;

    case ZYDIS_MNEMONIC_COMISS:
    case ZYDIS_MNEMONIC_UCOMISS:
    case ZYDIS_MNEMONIC_COMISD:
    case ZYDIS_MNEMONIC_UCOMISD: {
        bool dbl = mn == ZYDIS_MNEMONIC_COMISD || mn == ZYDIS_MNEMONIC_UCOMISD;
        Type *et = dbl ? f64() : f32;
        Value *a = b_.CreateBitCast(xlow(dst, dbl ? 64 : 32), et), *b = b_.CreateBitCast(xlow(src, dbl ? 64 : 32), et);
        set_flag(ZF, b_.CreateFCmpUEQ(a, b));
        set_flag(PF, b_.CreateFCmpUNO(a, b));
        set_flag(CF, b_.CreateFCmpULT(a, b));
        set_flag(OF, false);
        set_flag(SF, false);
        set_flag(AF, false);
        return true;
    }

    // --- moves ---
    case ZYDIS_MNEMONIC_MOVSS:
    case ZYDIS_MNEMONIC_MOVSD: {
        unsigned bits = mn == ZYDIS_MNEMONIC_MOVSS ? 32 : 64;
        if (mem_dst) {
            store(mem_addr(dst), xlow(src, bits));
        } else if (src.type == ZYDIS_OPERAND_TYPE_MEMORY) {
            set_xmm(xreg(dst), b_.CreateZExt(xlow(src, bits), i128));
        } else {
            int d = xreg(dst);
            set_xmm(d, merge(xmm(d, i128), xlow(src, bits), bits, 0));
        }
        return true;
    }
    case ZYDIS_MNEMONIC_MOVAPS:
    case ZYDIS_MNEMONIC_MOVUPS:
    case ZYDIS_MNEMONIC_MOVAPD:
    case ZYDIS_MNEMONIC_MOVUPD:
    case ZYDIS_MNEMONIC_MOVDQA:
    case ZYDIS_MNEMONIC_MOVDQU:
    case ZYDIS_MNEMONIC_MOVNTPS:
    case ZYDIS_MNEMONIC_MOVNTPD:
    case ZYDIS_MNEMONIC_MOVNTDQ:
        if (mem_dst)
            store(mem_addr(dst), xsrc(src, i128));
        else
            set_xmm(xreg(dst), xsrc(src, i128));
        return true;
    case ZYDIS_MNEMONIC_MOVNTI: write(dst, read(src)); return true;
    case ZYDIS_MNEMONIC_MOVD:
    case ZYDIS_MNEMONIC_MOVQ: {
        unsigned bits = mn == ZYDIS_MNEMONIC_MOVD ? 32 : 64;
        if (dst.type == ZYDIS_OPERAND_TYPE_REGISTER && dst.reg.value >= ZYDIS_REGISTER_XMM0 && dst.reg.value <= ZYDIS_REGISTER_XMM7)
            set_xmm(xreg(dst), b_.CreateZExt(xlow(src, bits), i128));
        else
            write(dst, xlow(src, bits));
        return true;
    }
    case ZYDIS_MNEMONIC_MOVLPS:
    case ZYDIS_MNEMONIC_MOVLPD:
    case ZYDIS_MNEMONIC_MOVHPS:
    case ZYDIS_MNEMONIC_MOVHPD: {
        unsigned shift = mn == ZYDIS_MNEMONIC_MOVHPS || mn == ZYDIS_MNEMONIC_MOVHPD ? 64 : 0;
        if (mem_dst) {
            store(mem_addr(dst), b_.CreateTrunc(b_.CreateLShr(xmm(xreg(src), i128), shift), i64));
        } else {
            int d = xreg(dst);
            set_xmm(d, merge(xmm(d, i128), xlow(src, 64), 64, shift));
        }
        return true;
    }
    case ZYDIS_MNEMONIC_MOVHLPS:
    case ZYDIS_MNEMONIC_MOVLHPS: {
        int d = xreg(dst);
        Value *s = xmm(xreg(src), i128);
        if (mn == ZYDIS_MNEMONIC_MOVHLPS)
            set_xmm(d, merge(xmm(d, i128), b_.CreateTrunc(b_.CreateLShr(s, 64), i64), 64, 0));
        else
            set_xmm(d, merge(xmm(d, i128), b_.CreateTrunc(s, i64), 64, 64));
        return true;
    }
    case ZYDIS_MNEMONIC_MOVMSKPS:
    case ZYDIS_MNEMONIC_MOVMSKPD:
    case ZYDIS_MNEMONIC_PMOVMSKB: {
        FixedVectorType *vt = mn == ZYDIS_MNEMONIC_MOVMSKPS ? d4 : mn == ZYDIS_MNEMONIC_MOVMSKPD ? q2 : b16;
        Value *sign = b_.CreateICmpSLT(xmm(xreg(src), vt), ConstantInt::get(vt, 0));
        write(dst, b_.CreateZExt(b_.CreateBitCast(sign, ity(vt->getNumElements())), i32()));
        return true;
    }

    // --- conversions ---
    case ZYDIS_MNEMONIC_CVTSI2SS:
    case ZYDIS_MNEMONIC_CVTSI2SD: {
        bool dbl = mn == ZYDIS_MNEMONIC_CVTSI2SD;
        int d = xreg(dst);
        Value *v = b_.CreateSIToFP(read(src, 32), dbl ? f64() : f32);
        set_xmm(d, b_.CreateInsertElement(xmm(d, dbl ? pd : ps), v, uint64_t(0)));
        return true;
    }
    case ZYDIS_MNEMONIC_CVTSS2SD: {
        int d = xreg(dst);
        Value *v = b_.CreateFPExt(b_.CreateBitCast(xlow(src, 32), f32), f64());
        set_xmm(d, b_.CreateInsertElement(xmm(d, pd), v, uint64_t(0)));
        return true;
    }
    case ZYDIS_MNEMONIC_CVTSD2SS: {
        int d = xreg(dst);
        Value *v = b_.CreateFPTrunc(b_.CreateBitCast(xlow(src, 64), f64()), f32);
        set_xmm(d, b_.CreateInsertElement(xmm(d, ps), v, uint64_t(0)));
        return true;
    }
    case ZYDIS_MNEMONIC_CVTSS2SI:
    case ZYDIS_MNEMONIC_CVTTSS2SI:
        write(dst, cvt_i32(b_.CreateBitCast(xlow(src, 32), f32), mn == ZYDIS_MNEMONIC_CVTTSS2SI));
        return true;
    case ZYDIS_MNEMONIC_CVTSD2SI:
    case ZYDIS_MNEMONIC_CVTTSD2SI:
        write(dst, cvt_i32(b_.CreateBitCast(xlow(src, 64), f64()), mn == ZYDIS_MNEMONIC_CVTTSD2SI));
        return true;
    case ZYDIS_MNEMONIC_CVTDQ2PS: set_xmm(xreg(dst), b_.CreateSIToFP(xsrc(src, d4), ps)); return true;
    case ZYDIS_MNEMONIC_CVTPS2DQ:
    case ZYDIS_MNEMONIC_CVTTPS2DQ: set_xmm(xreg(dst), cvt_i32(xsrc(src, ps), mn == ZYDIS_MNEMONIC_CVTTPS2DQ)); return true;
    case ZYDIS_MNEMONIC_CVTDQ2PD:
        set_xmm(xreg(dst), b_.CreateSIToFP(b_.CreateBitCast(xlow(src, 64), vec(i32(), 2)), pd));
        return true;
    case ZYDIS_MNEMONIC_CVTPD2DQ:
    case ZYDIS_MNEMONIC_CVTTPD2DQ: {
        Value *v = cvt_i32(xsrc(src, pd), mn == ZYDIS_MNEMONIC_CVTTPD2DQ);
        set_xmm(xreg(dst), shuffle(v, ConstantInt::get(v->getType(), 0), {0, 1, 2, 3}));
        return true;
    }
    case ZYDIS_MNEMONIC_CVTPS2PD:
        set_xmm(xreg(dst), b_.CreateFPExt(b_.CreateBitCast(xlow(src, 64), vec(f32, 2)), pd));
        return true;
    case ZYDIS_MNEMONIC_CVTPD2PS: {
        Value *v = b_.CreateFPTrunc(xsrc(src, pd), vec(f32, 2));
        set_xmm(xreg(dst), shuffle(v, ConstantFP::get(v->getType(), 0.0), {0, 1, 2, 3}));
        return true;
    }

    // --- shuffles ---
    case ZYDIS_MNEMONIC_SHUFPS:
        packed(ps, [&](Value *a, Value *b) {
            return shuffle(a, b, {int(imm & 3), int(imm >> 2 & 3), 4 + int(imm >> 4 & 3), 4 + int(imm >> 6 & 3)});
        });
        return true;
    case ZYDIS_MNEMONIC_SHUFPD:
        packed(pd, [&](Value *a, Value *b) { return shuffle(a, b, {int(imm & 1), 2 + int(imm >> 1 & 1)}); });
        return true;
    case ZYDIS_MNEMONIC_UNPCKLPS:
    case ZYDIS_MNEMONIC_UNPCKHPS:
    case ZYDIS_MNEMONIC_UNPCKLPD:
    case ZYDIS_MNEMONIC_UNPCKHPD:
    case ZYDIS_MNEMONIC_PUNPCKLBW:
    case ZYDIS_MNEMONIC_PUNPCKHBW:
    case ZYDIS_MNEMONIC_PUNPCKLWD:
    case ZYDIS_MNEMONIC_PUNPCKHWD:
    case ZYDIS_MNEMONIC_PUNPCKLDQ:
    case ZYDIS_MNEMONIC_PUNPCKHDQ:
    case ZYDIS_MNEMONIC_PUNPCKLQDQ:
    case ZYDIS_MNEMONIC_PUNPCKHQDQ: {
        std::string name = ZydisMnemonicGetString(mn);
        bool high = name.find('h') != std::string::npos;
        FixedVectorType *vt = name == "unpcklps" || name == "unpckhps" ? d4
                            : name.compare(0, 5, "unpck") == 0     ? q2
                            : name.size() > 10                      ? q2
                                                                    : elem_type(name[7]);
        int n = vt->getNumElements(), base = high ? n / 2 : 0;
        std::vector<int> m;
        for (int i = 0; i < n / 2; i++) {
            m.push_back(base + i);
            m.push_back(n + base + i);
        }
        packed(vt, [&](Value *a, Value *b) { return shuffle(a, b, m); });
        return true;
    }
    case ZYDIS_MNEMONIC_PSHUFD:
    case ZYDIS_MNEMONIC_PSHUFLW:
    case ZYDIS_MNEMONIC_PSHUFHW: {
        FixedVectorType *vt = mn == ZYDIS_MNEMONIC_PSHUFD ? d4 : w8;
        std::vector<int> m;
        for (int i = 0; i < int(vt->getNumElements()); i++)
            m.push_back(i);
        int base = mn == ZYDIS_MNEMONIC_PSHUFHW ? 4 : 0;
        for (int i = 0; i < 4; i++)
            m[base + i] = base + int(imm >> (2 * i) & 3);
        Value *s = xsrc(src, vt);
        set_xmm(xreg(dst), shuffle(s, s, m));
        return true;
    }
    case ZYDIS_MNEMONIC_PACKSSWB:
    case ZYDIS_MNEMONIC_PACKUSWB:
    case ZYDIS_MNEMONIC_PACKSSDW: {
        FixedVectorType *vt = mn == ZYDIS_MNEMONIC_PACKSSDW ? d4 : w8;
        unsigned n = vt->getNumElements(), out = vt->getScalarSizeInBits() / 2;
        int64_t lo = mn == ZYDIS_MNEMONIC_PACKUSWB ? 0 : -(int64_t(1) << (out - 1));
        int64_t hi = mn == ZYDIS_MNEMONIC_PACKUSWB ? (int64_t(1) << out) - 1 : (int64_t(1) << (out - 1)) - 1;
        packed(vt, [&](Value *a, Value *b) {
            std::vector<int> m;
            for (unsigned i = 0; i < 2 * n; i++)
                m.push_back(int(i));
            Value *v = shuffle(a, b, m);
            v = b_.CreateBinaryIntrinsic(Intrinsic::smax, v, ConstantInt::get(v->getType(), uint64_t(lo)));
            v = b_.CreateBinaryIntrinsic(Intrinsic::smin, v, ConstantInt::get(v->getType(), uint64_t(hi)));
            return b_.CreateTrunc(v, vec(ity(out), 2 * n));
        });
        return true;
    }
    case ZYDIS_MNEMONIC_PSLLDQ:
    case ZYDIS_MNEMONIC_PSRLDQ: {
        int d = xreg(dst);
        Value *v = xmm(d, i128);
        if (imm > 15)
            v = ConstantInt::get(i128, 0);
        else
            v = mn == ZYDIS_MNEMONIC_PSLLDQ ? b_.CreateShl(v, imm * 8) : b_.CreateLShr(v, imm * 8);
        set_xmm(d, v);
        return true;
    }
    case ZYDIS_MNEMONIC_PEXTRW:
        write(dst, b_.CreateZExt(b_.CreateExtractElement(xmm(xreg(src), w8), uint64_t(imm & 7)), i32()));
        return true;
    case ZYDIS_MNEMONIC_PINSRW: {
        int d = xreg(dst);
        Value *v = b_.CreateZExtOrTrunc(read(src), ity(16));
        set_xmm(d, b_.CreateInsertElement(xmm(d, w8), v, uint64_t(imm & 7)));
        return true;
    }

    // --- packed integer ---
    case ZYDIS_MNEMONIC_PADDB:
    case ZYDIS_MNEMONIC_PADDW:
    case ZYDIS_MNEMONIC_PADDD:
    case ZYDIS_MNEMONIC_PADDQ:
        packed(elem_type(ZydisMnemonicGetString(mn)[4]), [&](Value *a, Value *b) { return b_.CreateAdd(a, b); });
        return true;
    case ZYDIS_MNEMONIC_PSUBB:
    case ZYDIS_MNEMONIC_PSUBW:
    case ZYDIS_MNEMONIC_PSUBD:
    case ZYDIS_MNEMONIC_PSUBQ:
        packed(elem_type(ZydisMnemonicGetString(mn)[4]), [&](Value *a, Value *b) { return b_.CreateSub(a, b); });
        return true;
    case ZYDIS_MNEMONIC_PADDSB: packed(b16, bin(Intrinsic::sadd_sat)); return true;
    case ZYDIS_MNEMONIC_PADDSW: packed(w8, bin(Intrinsic::sadd_sat)); return true;
    case ZYDIS_MNEMONIC_PADDUSB: packed(b16, bin(Intrinsic::uadd_sat)); return true;
    case ZYDIS_MNEMONIC_PADDUSW: packed(w8, bin(Intrinsic::uadd_sat)); return true;
    case ZYDIS_MNEMONIC_PSUBSB: packed(b16, bin(Intrinsic::ssub_sat)); return true;
    case ZYDIS_MNEMONIC_PSUBSW: packed(w8, bin(Intrinsic::ssub_sat)); return true;
    case ZYDIS_MNEMONIC_PSUBUSB: packed(b16, bin(Intrinsic::usub_sat)); return true;
    case ZYDIS_MNEMONIC_PSUBUSW: packed(w8, bin(Intrinsic::usub_sat)); return true;
    case ZYDIS_MNEMONIC_PMINUB: packed(b16, bin(Intrinsic::umin)); return true;
    case ZYDIS_MNEMONIC_PMAXUB: packed(b16, bin(Intrinsic::umax)); return true;
    case ZYDIS_MNEMONIC_PMINSW: packed(w8, bin(Intrinsic::smin)); return true;
    case ZYDIS_MNEMONIC_PMAXSW: packed(w8, bin(Intrinsic::smax)); return true;
    case ZYDIS_MNEMONIC_PMULLW: packed(w8, [&](Value *a, Value *b) { return b_.CreateMul(a, b); }); return true;
    case ZYDIS_MNEMONIC_PMULHW:
    case ZYDIS_MNEMONIC_PMULHUW:
        packed(w8, widened(w8, mn == ZYDIS_MNEMONIC_PMULHW,
                           [&](Value *a, Value *b) { return b_.CreateLShr(b_.CreateMul(a, b), 16); }));
        return true;
    case ZYDIS_MNEMONIC_PAVGB:
    case ZYDIS_MNEMONIC_PAVGW: {
        FixedVectorType *vt = mn == ZYDIS_MNEMONIC_PAVGB ? b16 : w8;
        packed(vt, widened(vt, false, [&](Value *a, Value *b) {
                   Value *s = b_.CreateAdd(b_.CreateAdd(a, b), ConstantInt::get(a->getType(), 1));
                   return b_.CreateLShr(s, 1);
               }));
        return true;
    }
    case ZYDIS_MNEMONIC_PMULUDQ:
        packed(q2, [&](Value *a, Value *b) {
            Value *m = ConstantInt::get(q2, 0xFFFFFFFFull);
            return b_.CreateMul(b_.CreateAnd(a, m), b_.CreateAnd(b, m));
        });
        return true;
    case ZYDIS_MNEMONIC_PMADDWD:
        packed(w8, [&](Value *a, Value *b) {
            auto *wt = vec(i32(), 8);
            Value *p = b_.CreateMul(b_.CreateSExt(a, wt), b_.CreateSExt(b, wt));
            Value *s = b_.CreateAdd(shuffle(p, p, {0, 2, 4, 6}), shuffle(p, p, {1, 3, 5, 7}));
            return b_.CreateBitCast(s, w8);
        });
        return true;
    case ZYDIS_MNEMONIC_PSADBW:
        packed(b16, [&](Value *a, Value *b) {
            Value *diff = b_.CreateSub(b_.CreateBinaryIntrinsic(Intrinsic::umax, a, b),
                                       b_.CreateBinaryIntrinsic(Intrinsic::umin, a, b));
            Value *w = b_.CreateZExt(diff, vec(ity(16), 16));
            Value *lo = b_.CreateZExt(b_.CreateAddReduce(shuffle(w, w, {0, 1, 2, 3, 4, 5, 6, 7})), i64);
            Value *hi = b_.CreateZExt(b_.CreateAddReduce(shuffle(w, w, {8, 9, 10, 11, 12, 13, 14, 15})), i64);
            Value *r = b_.CreateInsertElement(ConstantInt::get(q2, 0), lo, uint64_t(0));
            return b_.CreateBitCast(b_.CreateInsertElement(r, hi, uint64_t(1)), b16);
        });
        return true;
    case ZYDIS_MNEMONIC_PCMPEQB:
    case ZYDIS_MNEMONIC_PCMPEQW:
    case ZYDIS_MNEMONIC_PCMPEQD:
    case ZYDIS_MNEMONIC_PCMPGTB:
    case ZYDIS_MNEMONIC_PCMPGTW:
    case ZYDIS_MNEMONIC_PCMPGTD: {
        std::string name = ZydisMnemonicGetString(mn);
        FixedVectorType *vt = elem_type(name[6]);
        bool eq = name[4] == 'e';
        packed(vt, [&](Value *a, Value *b) {
            return b_.CreateSExt(eq ? b_.CreateICmpEQ(a, b) : b_.CreateICmpSGT(a, b), vt);
        });
        return true;
    }
    case ZYDIS_MNEMONIC_PSLLW:
    case ZYDIS_MNEMONIC_PSLLD:
    case ZYDIS_MNEMONIC_PSLLQ:
    case ZYDIS_MNEMONIC_PSRLW:
    case ZYDIS_MNEMONIC_PSRLD:
    case ZYDIS_MNEMONIC_PSRLQ:
    case ZYDIS_MNEMONIC_PSRAW:
    case ZYDIS_MNEMONIC_PSRAD: {
        std::string name = ZydisMnemonicGetString(mn);
        FixedVectorType *vt = elem_type(name[4]);
        unsigned w = vt->getScalarSizeInBits();
        int d = xreg(dst);
        Value *cnt = src.type == ZYDIS_OPERAND_TYPE_IMMEDIATE ? (Value *)b_.getInt64(imm) : xlow(src, 64);
        Value *v = xmm(d, vt);
        // Counts past the element width clear the element, or fill it with the sign for psra.
        Value *amt = b_.CreateBinaryIntrinsic(Intrinsic::umin, cnt, b_.getInt64(w - 1));
        Value *splat = b_.CreateVectorSplat(vt->getNumElements(), b_.CreateTrunc(amt, vt->getScalarType()));
        Value *r;
        if (name[3] == 'a') {
            r = b_.CreateAShr(v, splat);
        } else {
            r = name[2] == 'l' ? b_.CreateShl(v, splat) : b_.CreateLShr(v, splat);
            r = b_.CreateSelect(b_.CreateICmpUGE(cnt, b_.getInt64(w)), ConstantInt::get(vt, 0), r);
        }
        set_xmm(d, r);
        return true;
    }

    // --- state and hints ---
    case ZYDIS_MNEMONIC_LDMXCSR: b_.CreateStore(read(dst, 32), ctx_field(offsetof(Ctx, mxcsr))); return true;
    case ZYDIS_MNEMONIC_STMXCSR: store(mem_addr(dst), mxcsr()); return true;
    case ZYDIS_MNEMONIC_LFENCE:
    case ZYDIS_MNEMONIC_MFENCE:
    case ZYDIS_MNEMONIC_SFENCE: b_.CreateFence(AtomicOrdering::SequentiallyConsistent); return true;
    case ZYDIS_MNEMONIC_PREFETCHNTA:
    case ZYDIS_MNEMONIC_PREFETCHT0:
    case ZYDIS_MNEMONIC_PREFETCHT1:
    case ZYDIS_MNEMONIC_PREFETCHT2: return mem_dst;
    default: return false;
    }
}

bool FnLifter::lift(const ZydisDecodedInstruction &in, const ZydisDecodedOperand *ops, uint32_t addr) {
    in_ = &in;
    addr_ = addr;
    next_ = addr + in.length;
    unsigned nops = in.operand_count_visible;
    ZydisMnemonic mn = in.mnemonic;
    unsigned ow = in.operand_width;

    if (locked() && (nops == 0 || ops[0].type != ZYDIS_OPERAND_TYPE_MEMORY))
        throw Unsupported{"lock without memory destination"};

    if (in.meta.branch_type == ZYDIS_BRANCH_TYPE_FAR)
        throw Unsupported{std::string("far ") + ZydisMnemonicGetString(mn)};

    switch (mn) {
    case ZYDIS_MNEMONIC_NOP:
        // Prefetch/hint space (0F 0D, 0F 18-1E) #UDs or is reserved with a register operand.
        if (in.opcode_map == ZYDIS_OPCODE_MAP_0F && in.opcode != 0x1F && (in.opcode == 0x0D || in.raw.modrm.mod == 3))
            break;
        return true;
    case ZYDIS_MNEMONIC_PAUSE: return true;

    case ZYDIS_MNEMONIC_MOV:
        write(ops[0], read(ops[1], ops[0].size));
        return true;
    case ZYDIS_MNEMONIC_MOVZX: write(ops[0], b_.CreateZExt(read(ops[1]), ity(ops[0].size))); return true;
    case ZYDIS_MNEMONIC_MOVSX: write(ops[0], b_.CreateSExt(read(ops[1]), ity(ops[0].size))); return true;
    case ZYDIS_MNEMONIC_LEA: {
        Value *a = ea(ops[1]);
        write(ops[0], ops[0].size == 32 ? a : b_.CreateTrunc(a, ity(ops[0].size)));
        return true;
    }

    case ZYDIS_MNEMONIC_ADD:
    case ZYDIS_MNEMONIC_ADC:
    case ZYDIS_MNEMONIC_SUB:
    case ZYDIS_MNEMONIC_SBB:
    case ZYDIS_MNEMONIC_AND:
    case ZYDIS_MNEMONIC_OR:
    case ZYDIS_MNEMONIC_XOR:
    case ZYDIS_MNEMONIC_CMP:
    case ZYDIS_MNEMONIC_TEST: {
        // Read the source first; for the cmpxchg loop it must stay loop-invariant.
        Value *src = read(ops[1], ops[0].size);
        Value *cin = (mn == ZYDIS_MNEMONIC_ADC || mn == ZYDIS_MNEMONIC_SBB) ? flag(CF) : nullptr;
        rmw(ops[0], [&](Value *a) -> Value * {
            switch (mn) {
            case ZYDIS_MNEMONIC_ADD:
            case ZYDIS_MNEMONIC_ADC: return do_add(a, src, cin);
            case ZYDIS_MNEMONIC_SUB:
            case ZYDIS_MNEMONIC_SBB: return do_sub(a, src, cin);
            case ZYDIS_MNEMONIC_CMP: do_sub(a, src, nullptr); return nullptr;
            case ZYDIS_MNEMONIC_AND: return do_logic(b_.CreateAnd(a, src));
            case ZYDIS_MNEMONIC_OR: return do_logic(b_.CreateOr(a, src));
            case ZYDIS_MNEMONIC_XOR: return do_logic(b_.CreateXor(a, src));
            default: do_logic(b_.CreateAnd(a, src)); return nullptr;
            }
        });
        return true;
    }
    case ZYDIS_MNEMONIC_INC:
    case ZYDIS_MNEMONIC_DEC: {
        Value *cf = flag(CF);
        rmw(ops[0], [&](Value *a) -> Value * {
            Value *one = cint(ops[0].size, 1);
            Value *r = mn == ZYDIS_MNEMONIC_INC ? do_add(a, one, nullptr) : do_sub(a, one, nullptr);
            set_flag(CF, cf);
            return r;
        });
        return true;
    }
    case ZYDIS_MNEMONIC_NEG:
        rmw(ops[0], [&](Value *a) -> Value * { return do_sub(cint(ops[0].size, 0), a, nullptr); });
        return true;
    case ZYDIS_MNEMONIC_NOT:
        rmw(ops[0], [&](Value *a) -> Value * { return b_.CreateNot(a); });
        return true;

    case ZYDIS_MNEMONIC_SHL:
    case ZYDIS_MNEMONIC_SHR:
    case ZYDIS_MNEMONIC_SAR:
    case ZYDIS_MNEMONIC_ROL:
    case ZYDIS_MNEMONIC_ROR: lift_shift(mn, ops[0], ops[1]); return true;

    case ZYDIS_MNEMONIC_SHLD:
    case ZYDIS_MNEMONIC_SHRD: {
        unsigned n = ops[0].size;
        if (n != 32)
            throw Unsupported{"16-bit shld/shrd"};
        Value *src = read(ops[1]);
        Value *c = b_.CreateAnd(b_.CreateZExt(read(ops[2], 8), i32()), 31);
        Value *nz = b_.CreateICmpNE(c, b_.getInt32(0));
        bool left = mn == ZYDIS_MNEMONIC_SHLD;
        rmw(ops[0], [&](Value *a) -> Value * {
            Value *res = left ? b_.CreateIntrinsic(Intrinsic::fshl, {i32()}, {a, src, c})
                              : b_.CreateIntrinsic(Intrinsic::fshr, {i32()}, {src, a, c});
            Value *cm1 = b_.CreateAnd(b_.CreateSub(c, b_.getInt32(1)), 31);
            Value *cf = left ? b_.CreateTrunc(b_.CreateLShr(a, b_.CreateSub(b_.getInt32(32), c)), b_.getInt1Ty())
                             : b_.CreateTrunc(b_.CreateLShr(a, cm1), b_.getInt1Ty());
            // lshr by 32 is poison when c == 0, but the select below discards it.
            cf = b_.CreateFreeze(cf);
            Value *of = b_.CreateXor(msb(res), msb(a));
            Value *old[NFLAGS];
            for (int f = 0; f < NFLAGS; f++)
                old[f] = flag(Flag(f));
            set_flag(CF, cf);
            set_flag(OF, of);
            set_szp(res);
            for (Flag f : {CF, OF, ZF, SF, PF})
                set_flag(f, b_.CreateSelect(nz, flag(f), old[f]));
            return res;
        });
        return true;
    }

    case ZYDIS_MNEMONIC_MUL:
    case ZYDIS_MNEMONIC_IMUL:
    case ZYDIS_MNEMONIC_DIV:
    case ZYDIS_MNEMONIC_IDIV: lift_muldiv(mn, ops, nops); return true;

    case ZYDIS_MNEMONIC_BT:
    case ZYDIS_MNEMONIC_BTS:
    case ZYDIS_MNEMONIC_BTR:
    case ZYDIS_MNEMONIC_BTC: lift_bt(mn, ops[0], ops[1]); return true;

    case ZYDIS_MNEMONIC_BSF:
    case ZYDIS_MNEMONIC_BSR: {
        unsigned n = ops[0].size;
        Value *src = read(ops[1], n);
        Value *zero = b_.CreateICmpEQ(src, cint(n, 0));
        set_flag(ZF, zero);
        Value *r = mn == ZYDIS_MNEMONIC_BSF
                       ? b_.CreateIntrinsic(Intrinsic::cttz, {ity(n)}, {src, b_.getTrue()})
                       : b_.CreateSub(cint(n, n - 1), b_.CreateIntrinsic(Intrinsic::ctlz, {ity(n)}, {src, b_.getTrue()}));
        // Hardware leaves the destination unchanged for a zero source.
        write(ops[0], b_.CreateSelect(zero, read(ops[0], n), b_.CreateFreeze(r)));
        return true;
    }
    case ZYDIS_MNEMONIC_BSWAP:
        if (ops[0].size != 32)
            break; // undefined for 16-bit operands
        write(ops[0], b_.CreateUnaryIntrinsic(Intrinsic::bswap, read(ops[0]))); return true;

    case ZYDIS_MNEMONIC_XCHG: {
        if (ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY || ops[1].type == ZYDIS_OPERAND_TYPE_MEMORY) {
            const auto &m = ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY ? ops[0] : ops[1];
            const auto &r = ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY ? ops[1] : ops[0];
            Value *addr = mem_addr(m), *v = read(r);
            auto *fast = BasicBlock::Create(ctx(), "xchg", fn_);
            auto *slow = BasicBlock::Create(ctx(), "xchg.split", fn_);
            auto *done = BasicBlock::Create(ctx(), "xchg.done", fn_);
            b_.CreateCondBr(aligned(addr, m.size), fast, slow);
            b_.SetInsertPoint(fast);
            Value *old = b_.CreateAtomicRMW(AtomicRMWInst::Xchg, ptr(addr), v, Align(m.size / 8),
                                            AtomicOrdering::SequentiallyConsistent);
            b_.CreateBr(done);
            b_.SetInsertPoint(slow);
            Value *old2 = load(addr, m.size);
            store(addr, v);
            b_.CreateBr(done);
            b_.SetInsertPoint(done);
            PHINode *phi = b_.CreatePHI(ity(m.size), 2);
            phi->addIncoming(old, fast);
            phi->addIncoming(old2, slow);
            write(r, phi);
            return true;
        }
        Value *a = read(ops[0]), *bv = read(ops[1]);
        write(ops[0], bv);
        write(ops[1], a);
        return true;
    }
    case ZYDIS_MNEMONIC_XADD: {
        Value *src = read(ops[1]);
        if (ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER) {
            Value *old = read(ops[0]);
            Value *sum = do_add(old, src, nullptr);
            write(ops[1], old);
            write(ops[0], sum);
            return true;
        }
        Value *old = rmw(ops[0], [&](Value *a) -> Value * { return do_add(a, src, nullptr); });
        write(ops[1], old);
        return true;
    }
    case ZYDIS_MNEMONIC_CMPXCHG: {
        unsigned n = ops[0].size;
        Value *src = read(ops[1]);
        Value *accv = read_reg(acc(n));
        Value *old = rmw(ops[0], [&](Value *a) -> Value * {
            do_sub(accv, a, nullptr);
            return b_.CreateSelect(flag(ZF), src, a);
        });
        // Re-read: the destination may be the accumulator itself.
        write_reg(acc(n), b_.CreateSelect(flag(ZF), read_reg(acc(n)), old));
        return true;
    }

    case ZYDIS_MNEMONIC_CBW: write_reg(ZYDIS_REGISTER_AX, b_.CreateSExt(read_reg(ZYDIS_REGISTER_AL), ity(16))); return true;
    case ZYDIS_MNEMONIC_CWDE: write_reg(ZYDIS_REGISTER_EAX, b_.CreateSExt(read_reg(ZYDIS_REGISTER_AX), i32())); return true;
    case ZYDIS_MNEMONIC_CWD:
        write_reg(ZYDIS_REGISTER_DX, b_.CreateAShr(read_reg(ZYDIS_REGISTER_AX), 15));
        return true;
    case ZYDIS_MNEMONIC_CDQ: set_gpr(R_EDX, b_.CreateAShr(gpr(R_EAX), 31)); return true;

    case ZYDIS_MNEMONIC_SETB:
    case ZYDIS_MNEMONIC_SETBE:
    case ZYDIS_MNEMONIC_SETL:
    case ZYDIS_MNEMONIC_SETLE:
    case ZYDIS_MNEMONIC_SETNB:
    case ZYDIS_MNEMONIC_SETNBE:
    case ZYDIS_MNEMONIC_SETNL:
    case ZYDIS_MNEMONIC_SETNLE:
    case ZYDIS_MNEMONIC_SETNO:
    case ZYDIS_MNEMONIC_SETNP:
    case ZYDIS_MNEMONIC_SETNS:
    case ZYDIS_MNEMONIC_SETNZ:
    case ZYDIS_MNEMONIC_SETO:
    case ZYDIS_MNEMONIC_SETP:
    case ZYDIS_MNEMONIC_SETS:
    case ZYDIS_MNEMONIC_SETZ: write(ops[0], b_.CreateZExt(cond(in.opcode & 15), ity(8))); return true;

    case ZYDIS_MNEMONIC_CMOVB:
    case ZYDIS_MNEMONIC_CMOVBE:
    case ZYDIS_MNEMONIC_CMOVL:
    case ZYDIS_MNEMONIC_CMOVLE:
    case ZYDIS_MNEMONIC_CMOVNB:
    case ZYDIS_MNEMONIC_CMOVNBE:
    case ZYDIS_MNEMONIC_CMOVNL:
    case ZYDIS_MNEMONIC_CMOVNLE:
    case ZYDIS_MNEMONIC_CMOVNO:
    case ZYDIS_MNEMONIC_CMOVNP:
    case ZYDIS_MNEMONIC_CMOVNS:
    case ZYDIS_MNEMONIC_CMOVNZ:
    case ZYDIS_MNEMONIC_CMOVO:
    case ZYDIS_MNEMONIC_CMOVP:
    case ZYDIS_MNEMONIC_CMOVS:
    case ZYDIS_MNEMONIC_CMOVZ: {
        Value *src = read(ops[1]);
        write(ops[0], b_.CreateSelect(cond(in.opcode & 15), src, read(ops[0])));
        return true;
    }

    case ZYDIS_MNEMONIC_CLC: set_flag(CF, false); return true;
    case ZYDIS_MNEMONIC_STC: set_flag(CF, true); return true;
    case ZYDIS_MNEMONIC_CMC: set_flag(CF, b_.CreateNot(flag(CF))); return true;
    case ZYDIS_MNEMONIC_CLD: set_flag(DF, false); return true;
    case ZYDIS_MNEMONIC_STD: set_flag(DF, true); return true;
    case ZYDIS_MNEMONIC_LAHF: {
        Value *v = b_.getInt8(2);
        for (Flag f : {CF, PF, AF, ZF, SF})
            v = b_.CreateOr(v, b_.CreateShl(b_.CreateZExt(flag(f), ity(8)), Log2_32(kFlagBit[f])));
        write_reg(ZYDIS_REGISTER_AH, v);
        return true;
    }
    case ZYDIS_MNEMONIC_SAHF: {
        Value *ah = read_reg(ZYDIS_REGISTER_AH);
        for (Flag f : {CF, PF, AF, ZF, SF})
            set_flag(f, bit(ah, Log2_32(kFlagBit[f])));
        return true;
    }

    case ZYDIS_MNEMONIC_PUSH: push(read(ops[0], ow)); return true;
    case ZYDIS_MNEMONIC_POP: {
        Value *v = pop(ow);
        write(ops[0], v);
        return true;
    }
    case ZYDIS_MNEMONIC_PUSHAD: {
        if (ow != 32)
            break;
        Value *esp = gpr(R_ESP);
        for (int i = 0; i < 8; i++)
            push(i == R_ESP ? esp : gpr(i));
        return true;
    }
    case ZYDIS_MNEMONIC_POPAD: {
        if (ow != 32)
            break;
        Value *vals[8];
        for (int i = 7; i >= 0; i--)
            vals[i] = pop(32);
        for (int i = 0; i < 8; i++)
            if (i != R_ESP)
                set_gpr(i, vals[i]);
        return true;
    }
    case ZYDIS_MNEMONIC_PUSHFD: {
        if (ow != 32)
            break;
        // The VM and RF bits read as zero.
        push(b_.CreateAnd(pack_eflags(), ~uint32_t(0x30000)));
        return true;
    }
    case ZYDIS_MNEMONIC_POPFD: {
        if (ow != 32)
            break;
        Value *v = pop(32);
        // User mode cannot change IOPL, IF, VM, VIP, VIF; reserved bit 1 always reads as 1.
        const uint32_t user = 0x00244CD5;
        Value *old = b_.CreateLoad(i32(), eflags_);
        b_.CreateStore(b_.CreateOr(b_.CreateAnd(old, ~user), b_.CreateAnd(v, user)), eflags_);
        for (int f = 0; f < NFLAGS; f++)
            set_flag(Flag(f), b_.CreateICmpNE(b_.CreateAnd(v, kFlagBit[f]), b_.getInt32(0)));
        return true;
    }
    case ZYDIS_MNEMONIC_LEAVE: {
        if (ow != 32)
            break;
        set_gpr(R_ESP, gpr(R_EBP));
        set_gpr(R_EBP, pop(32));
        return true;
    }

    case ZYDIS_MNEMONIC_MOVSB:
    case ZYDIS_MNEMONIC_MOVSW:
    case ZYDIS_MNEMONIC_MOVSD:
    case ZYDIS_MNEMONIC_STOSB:
    case ZYDIS_MNEMONIC_STOSW:
    case ZYDIS_MNEMONIC_STOSD:
    case ZYDIS_MNEMONIC_LODSB:
    case ZYDIS_MNEMONIC_LODSW:
    case ZYDIS_MNEMONIC_LODSD:
    case ZYDIS_MNEMONIC_CMPSB:
    case ZYDIS_MNEMONIC_CMPSW:
    case ZYDIS_MNEMONIC_CMPSD:
    case ZYDIS_MNEMONIC_SCASB:
    case ZYDIS_MNEMONIC_SCASW:
    case ZYDIS_MNEMONIC_SCASD:
        // movsd/cmpsd also name SSE instructions in the 0F map.
        if (in.opcode_map != ZYDIS_OPCODE_MAP_DEFAULT || in.address_width != 32)
            break;
        lift_string(mn);
        return true;

    // --- control transfer ------------------------------------------------------------------
    case ZYDIS_MNEMONIC_JMP:
        if (ow != 32)
            break;
        if (ops[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
            jump(b_.getInt32(branch_target(ops[0])));
        else if (ops[0].type == ZYDIS_OPERAND_TYPE_POINTER)
            break;
        else
            jump(read(ops[0], 32));
        return false;
    case ZYDIS_MNEMONIC_CALL: {
        if (ow != 32 || ops[0].type == ZYDIS_OPERAND_TYPE_POINTER)
            break;
        Value *t = ops[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE ? b_.getInt32(branch_target(ops[0])) : read(ops[0], 32);
        push(b_.getInt32(next_));
        auto callee = scan_->calls.find(key(frame_, addr_));
        if (callee != scan_->calls.end())
            go(uint32_t(cast<ConstantInt>(t)->getZExtValue()), callee->second);
        else
            jump(t);
        return false;
    }
    case ZYDIS_MNEMONIC_RET: {
        if (ow != 32)
            break;
        Value *t = pop(32);
        if (nops == 1)
            set_gpr(R_ESP, b_.CreateAdd(gpr(R_ESP), b_.getInt32(ops[0].imm.value.u & 0xFFFF)));
        // An inlined callee returning where it was called from continues in the caller's frame.
        if (frame_) {
            const Scan::Frame &f = scan_->frames[frame_];
            auto *back = BasicBlock::Create(ctx(), "", fn_), *other = BasicBlock::Create(ctx(), "", fn_);
            b_.CreateCondBr(b_.CreateICmpEQ(t, b_.getInt32(f.ret)), back, other);
            b_.SetInsertPoint(back);
            go(f.ret, f.parent);
            b_.SetInsertPoint(other);
        }
        jump(t);
        return false;
    }
    case ZYDIS_MNEMONIC_JB:
    case ZYDIS_MNEMONIC_JBE:
    case ZYDIS_MNEMONIC_JL:
    case ZYDIS_MNEMONIC_JLE:
    case ZYDIS_MNEMONIC_JNB:
    case ZYDIS_MNEMONIC_JNBE:
    case ZYDIS_MNEMONIC_JNL:
    case ZYDIS_MNEMONIC_JNLE:
    case ZYDIS_MNEMONIC_JNO:
    case ZYDIS_MNEMONIC_JNP:
    case ZYDIS_MNEMONIC_JNS:
    case ZYDIS_MNEMONIC_JNZ:
    case ZYDIS_MNEMONIC_JO:
    case ZYDIS_MNEMONIC_JP:
    case ZYDIS_MNEMONIC_JS:
    case ZYDIS_MNEMONIC_JZ:
    case ZYDIS_MNEMONIC_JECXZ:
    case ZYDIS_MNEMONIC_LOOP: {
        if (ow != 32 || in.address_width != 32)
            break;
        Value *c;
        if (mn == ZYDIS_MNEMONIC_JECXZ) {
            c = b_.CreateICmpEQ(gpr(R_ECX), b_.getInt32(0));
        } else if (mn == ZYDIS_MNEMONIC_LOOP) {
            Value *ecx = b_.CreateSub(gpr(R_ECX), b_.getInt32(1));
            set_gpr(R_ECX, ecx);
            c = b_.CreateICmpNE(ecx, b_.getInt32(0));
        } else {
            c = cond(in.opcode & 15);
        }
        auto *taken = BasicBlock::Create(ctx(), "", fn_), *fall = BasicBlock::Create(ctx(), "", fn_);
        b_.CreateCondBr(c, taken, fall);
        b_.SetInsertPoint(taken);
        go(branch_target(ops[0]), frame_);
        b_.SetInsertPoint(fall);
        go(next_, frame_);
        return false;
    }

    // The runtime decides which CPU features the guest sees.
    case ZYDIS_MNEMONIC_CPUID: {
        FunctionCallee f = m_.getOrInsertFunction("recomp_cpuid", b_.getVoidTy(), i32(), i32(), b_.getPtrTy());
        Value *out = b_.CreateAlloca(ArrayType::get(i32(), 4));
        b_.CreateCall(f, {gpr(R_EAX), gpr(R_ECX), out});
        const int dst[4] = {R_EAX, R_EBX, R_ECX, R_EDX};
        for (int i = 0; i < 4; i++)
            set_gpr(dst[i], b_.CreateLoad(i32(), b_.CreateConstGEP1_32(i32(), out, i)));
        return true;
    }
    case ZYDIS_MNEMONIC_RDTSC: {
        FunctionCallee f = m_.getOrInsertFunction("recomp_rdtsc", b_.getInt64Ty());
        Value *t = b_.CreateCall(f, {});
        set_gpr(R_EAX, b_.CreateTrunc(t, i32()));
        set_gpr(R_EDX, b_.CreateTrunc(b_.CreateLShr(t, 32), i32()));
        return true;
    }

    case ZYDIS_MNEMONIC_INT3: fault(VEC_BP); return false;
    case ZYDIS_MNEMONIC_UD2: fault(VEC_UD); return false;

    default:
        if (lift_x87(in, ops, nops))
            return true;
        break;
    }
    if (lift_sse(in, ops, nops))
        return true;
    throw Unsupported{ZydisMnemonicGetString(mn)};
}

// Deepest chain of calls followed into callees.
constexpr int kMaxInlineDepth = 3;

// Finds the code to lift from addr into s; see LiftOptions. Returns the address after the furthest
// instruction found outside callees.
uint32_t scan_code(uint32_t addr, const LiftOptions &opt, const Decode &decode, const std::set<uint32_t> &stops,
                   Scan &s) {
    s.frames = {{-1, 0, addr, 0}};
    auto recursive = [&](int f, uint32_t t) {
        for (; f >= 0; f = s.frames[f].parent)
            if (s.frames[f].entry == t)
                return true;
        return false;
    };
    uint32_t end = addr;
    std::vector<uint64_t> todo{key(0, addr)};
    s.leaders.insert(key(0, addr));
    while (!todo.empty()) {
        int f = int(todo.back() >> 32);
        uint32_t a = uint32_t(todo.back());
        todo.pop_back();
        ZydisDecodedInstruction in;
        ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
        while (!s.insns.count(key(f, a)) && int(s.insns.size()) < opt.max_insns && !stops.count(a) &&
               decode(a, in, ops)) {
            uint32_t at = a;
            s.insns.insert(key(f, a));
            a += in.length;
            if (!f)
                end = std::max(end, a);
            if (in.meta.branch_type == ZYDIS_BRANCH_TYPE_NONE)
                continue;
            if (!opt.region)
                break;
            bool direct = ops[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE && in.operand_width == 32;
            uint32_t t = a + uint32_t(ops[0].imm.value.s);
            if (in.meta.category == ZYDIS_CATEGORY_CALL) {
                if (!direct || !opt.inline_calls || s.frames[f].depth == kMaxInlineDepth || recursive(f, t))
                    break;
                int callee = int(s.frames.size());
                s.frames.push_back({f, a, t, s.frames[f].depth + 1});
                s.calls[key(f, at)] = callee;
                s.leaders.insert(key(callee, t));
                todo.push_back(key(callee, t));
                // The callee returns here.
                s.leaders.insert(key(f, a));
                continue;
            }
            // Direct jumps and conditional branches stay in the function.
            bool cond = in.meta.category == ZYDIS_CATEGORY_COND_BR;
            if ((!cond && in.meta.category != ZYDIS_CATEGORY_UNCOND_BR) || !direct)
                break;
            if (t >= s.frames[f].entry) {
                s.leaders.insert(key(f, t));
                todo.push_back(key(f, t));
            }
            if (!cond)
                break;
            s.leaders.insert(key(f, a));
        }
    }
    return end;
}

CodeReader buffer_reader(uint32_t addr, const uint8_t *code, size_t len) {
    return [=](uint32_t a, uint8_t *out, size_t n) -> size_t {
        if (a < addr || a - addr >= len)
            return 0;
        n = std::min(n, len - (a - addr));
        std::memcpy(out, code + (a - addr), n);
        return n;
    };
}

} // namespace

LiftResult lift_code(Module &m, uint32_t addr, const CodeReader &read, const std::string &name,
                     const LiftOptions &opt) {
    LiftResult res;
    ZydisDecoder dec;
    ZydisDecoderInit(&dec, ZYDIS_MACHINE_MODE_LEGACY_32, ZYDIS_STACK_WIDTH_32);
    std::vector<std::pair<uint32_t, uint32_t>> seen;
    Decode decode = [&](uint32_t a, ZydisDecodedInstruction &in, ZydisDecodedOperand *ops) {
        uint8_t buf[ZYDIS_MAX_INSTRUCTION_LENGTH];
        size_t n = read(a, buf, sizeof(buf));
        if (!n || !ZYAN_SUCCESS(ZydisDecoderDecodeFull(&dec, buf, n, &in, ops)))
            return false;
        seen.push_back({a, in.length});
        return true;
    };

    std::set<uint32_t> stops;
    // Each unsupported instruction found ends the paths before it; give up after a few.
    for (int attempt = 0; attempt < 8; attempt++) {
        seen.clear();
        Scan s;
        res.end = scan_code(addr, opt, decode, stops, s);

        LLVMContext &c = m.getContext();
        auto *fty = FunctionType::get(Type::getVoidTy(c), {PointerType::getUnqual(c), PointerType::getUnqual(c)}, false);
        Function *fn = Function::Create(fty, Function::ExternalLinkage, name, m);
        fn->addParamAttr(0, Attribute::NoAlias);
        fn->addParamAttr(1, Attribute::NoAlias);
        fn->addFnAttr(Attribute::NoUnwind);
        FnLifter fl(m, fn);
        try {
            res.insns = fl.lift_region(addr, s, opt, decode);
            res.addrs.clear();
            for (uint64_t k : s.insns)
                res.addrs.push_back(uint32_t(k));
            std::sort(res.addrs.begin(), res.addrs.end());
            res.addrs.erase(std::unique(res.addrs.begin(), res.addrs.end()), res.addrs.end());
            std::sort(seen.begin(), seen.end());
            res.spans.clear();
            for (auto [a, n] : seen) {
                if (!res.spans.empty() && a <= res.spans.back().first + res.spans.back().second)
                    res.spans.back().second = std::max(res.spans.back().second, a + n - res.spans.back().first);
                else
                    res.spans.push_back({a, n});
            }
            res.fn = fn;
            res.err.clear();
            return res;
        } catch (const Unsupported &u) {
            fn->eraseFromParent();
            res.err = u.what;
            res.insns = 0;
            if (fl.failed_at() == addr)
                break;
            stops.insert(fl.failed_at());
        }
    }
    res.fn = nullptr;
    return res;
}

LiftResult lift_block(Module &m, uint32_t addr, const uint8_t *code, size_t len, const std::string &name,
                      int max_insns) {
    LiftOptions opt;
    opt.max_insns = max_insns;
    return lift_code(m, addr, buffer_reader(addr, code, len), name, opt);
}

LiftResult lift_region(Module &m, uint32_t addr, const uint8_t *code, size_t len, const std::string &name,
                       int max_insns) {
    LiftOptions opt;
    opt.max_insns = max_insns;
    opt.region = true;
    return lift_code(m, addr, buffer_reader(addr, code, len), name, opt);
}

} // namespace recomp
