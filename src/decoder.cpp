#include "decoder.h"

#include <intrin.h>

#include <algorithm>
#include <cstring>

namespace patch {

InstructionDecoder::InstructionDecoder() {
    ZydisDecoderInit(&decoder_, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64);
}

bool InstructionDecoder::decode(const uint8_t* p, const uint8_t* end, Instruction& out) const {
    if (p >= end) return false;
    out.address = p;
    return ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder_, p, ZyanUSize(end - p), &out.info, out.operands));
}

bool isMissing(const ZydisDecodedInstruction& info, const CpuFeatures& cpu) {
    switch (info.meta.isa_set) {
        case ZYDIS_ISA_SET_AVX2:
        case ZYDIS_ISA_SET_AVX2GATHER: return !cpu.avx2;
        case ZYDIS_ISA_SET_FMA: return !cpu.fma;
        case ZYDIS_ISA_SET_BMI1: return !cpu.bmi1;
        case ZYDIS_ISA_SET_BMI2: return !cpu.bmi2;
        case ZYDIS_ISA_SET_LZCNT: return !cpu.lzcnt;
        case ZYDIS_ISA_SET_MOVBE: return !cpu.movbe;
        case ZYDIS_ISA_SET_F16C: return !cpu.f16c;
        default: return false;
    }
}

bool usesAvx512(const ZydisDecodedInstruction& info) {
    return info.encoding == ZYDIS_INSTRUCTION_ENCODING_EVEX ||
           info.meta.category == ZYDIS_CATEGORY_KMASK;
}

Flow flowOf(const Instruction& ins) {
    switch (ins.info.meta.category) {
        case ZYDIS_CATEGORY_COND_BR: return Flow::CondJump;
        case ZYDIS_CATEGORY_UNCOND_BR:
            return ins.operands[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE ? Flow::Jump : Flow::IndirectJump;
        case ZYDIS_CATEGORY_CALL: return Flow::Call;
        case ZYDIS_CATEGORY_RET: return Flow::Return;
        default: break;
    }
    switch (ins.info.mnemonic) {
        case ZYDIS_MNEMONIC_INT3:
        case ZYDIS_MNEMONIC_UD0:
        case ZYDIS_MNEMONIC_UD1:
        case ZYDIS_MNEMONIC_UD2:
        case ZYDIS_MNEMONIC_HLT: return Flow::Stop;
        default: return Flow::Next;
    }
}

const uint8_t* branchTarget(const Instruction& ins) {
    ZyanU64 target = 0;
    if (ins.operands[0].type != ZYDIS_OPERAND_TYPE_IMMEDIATE || !ins.operands[0].imm.is_relative) return nullptr;
    if (!ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&ins.info, &ins.operands[0], ZyanU64(ins.address), &target))) return nullptr;
    return reinterpret_cast<const uint8_t*>(target);
}

const uint8_t* ripTarget(const Instruction& ins) {
    for (int i = 0; i < ins.info.operand_count_visible; ++i) {
        const ZydisDecodedOperand& o = ins.operands[i];
        if (o.type == ZYDIS_OPERAND_TYPE_MEMORY && o.mem.base == ZYDIS_REGISTER_RIP)
            return ins.next() + o.mem.disp.value;
    }
    return nullptr;
}

namespace {

// "xor eax, eax" and friends do not depend on the old value.
bool isZeroIdiom(const Instruction& ins) {
    switch (ins.info.mnemonic) {
        case ZYDIS_MNEMONIC_XOR:
        case ZYDIS_MNEMONIC_SUB:
        case ZYDIS_MNEMONIC_XORPS:
        case ZYDIS_MNEMONIC_XORPD:
        case ZYDIS_MNEMONIC_PXOR:
            return ins.operands[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                   ins.operands[1].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                   ins.operands[0].size >= 32 && ins.operands[0].reg.value == ins.operands[1].reg.value;
        case ZYDIS_MNEMONIC_VXORPS:
        case ZYDIS_MNEMONIC_VXORPD:
        case ZYDIS_MNEMONIC_VPXOR:
        case ZYDIS_MNEMONIC_VPCMPEQB:
        case ZYDIS_MNEMONIC_VPCMPEQW:
        case ZYDIS_MNEMONIC_VPCMPEQD:
        case ZYDIS_MNEMONIC_VPCMPEQQ:
            return ins.operands[2].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                   ins.operands[1].reg.value == ins.operands[2].reg.value;
        default: return false;
    }
}

bool isShift(const Instruction& ins) {
    switch (ins.info.mnemonic) {
        case ZYDIS_MNEMONIC_SHL:
        case ZYDIS_MNEMONIC_SHR:
        case ZYDIS_MNEMONIC_SAR:
        case ZYDIS_MNEMONIC_ROL:
        case ZYDIS_MNEMONIC_ROR:
        case ZYDIS_MNEMONIC_RCL:
        case ZYDIS_MNEMONIC_RCR:
        case ZYDIS_MNEMONIC_SHLD:
        case ZYDIS_MNEMONIC_SHRD: return true;
        default: return false;
    }
}

// Repeated instructions and shifts leave the flags alone when the count is zero.
bool mayKeepFlags(const Instruction& ins) {
    if (ins.info.attributes & (ZYDIS_ATTRIB_HAS_REP | ZYDIS_ATTRIB_HAS_REPE | ZYDIS_ATTRIB_HAS_REPNE)) return true;
    if (!isShift(ins)) return false;
    const ZydisDecodedOperand& count = ins.operands[ins.info.operand_count_visible - 1];
    return count.type != ZYDIS_OPERAND_TYPE_IMMEDIATE || (count.imm.value.u & 31) == 0;
}

RegMask flagMask(ZydisAccessedFlagsMask f) {
    RegMask m = 0;
    if (f & ZYDIS_CPUFLAG_CF) m |= FlagC;
    if (f & ZYDIS_CPUFLAG_PF) m |= FlagP;
    if (f & ZYDIS_CPUFLAG_AF) m |= FlagA;
    if (f & ZYDIS_CPUFLAG_ZF) m |= FlagZ;
    if (f & ZYDIS_CPUFLAG_SF) m |= FlagS;
    if (f & ZYDIS_CPUFLAG_OF) m |= FlagO;
    return m;
}

RegMask addressRegister(ZydisRegister r) {
    switch (ZydisRegisterGetClass(r)) {
        case ZYDIS_REGCLASS_GPR32:
        case ZYDIS_REGCLASS_GPR64: return gprBit(registerId(r));
        case ZYDIS_REGCLASS_XMM:
        case ZYDIS_REGCLASS_YMM: return vecBits(ZydisRegisterGetId(r));
        default: return 0;
    }
}

}  // namespace

void registerUse(const Instruction& ins, RegMask& use, RegMask& def) {
    use = def = 0;
    const bool vex = ins.info.encoding != ZYDIS_INSTRUCTION_ENCODING_LEGACY;

    for (int i = 0; i < ins.info.operand_count; ++i) {
        const ZydisDecodedOperand& o = ins.operands[i];
        if (o.type == ZYDIS_OPERAND_TYPE_MEMORY) {
            use |= addressRegister(o.mem.base) | addressRegister(o.mem.index);
            continue;
        }
        if (o.type != ZYDIS_OPERAND_TYPE_REGISTER) continue;

        const bool reads = (o.actions & ZYDIS_OPERAND_ACTION_MASK_READ) != 0;
        const bool writes = (o.actions & ZYDIS_OPERAND_ACTION_WRITE) != 0;
        const bool mayWrite = (o.actions & ZYDIS_OPERAND_ACTION_CONDWRITE) != 0;
        switch (ZydisRegisterGetClass(o.reg.value)) {
            case ZYDIS_REGCLASS_GPR8:
            case ZYDIS_REGCLASS_GPR16:
                use |= gprBit(registerId(o.reg.value));  // the rest of the register is kept
                break;
            case ZYDIS_REGCLASS_GPR32:
            case ZYDIS_REGCLASS_GPR64: {
                const RegMask bit = gprBit(registerId(o.reg.value));
                if (reads || mayWrite) use |= bit;
                if (writes) def |= bit;
                break;
            }
            case ZYDIS_REGCLASS_XMM: {
                const int id = ZydisRegisterGetId(o.reg.value);
                if (reads || mayWrite) use |= xmmBit(id);
                if (writes) {
                    if (vex) def |= vecBits(id);
                    else if (o.size == 128) def |= xmmBit(id);
                    else use |= xmmBit(id);
                }
                break;
            }
            case ZYDIS_REGCLASS_YMM: {
                const RegMask bits = vecBits(ZydisRegisterGetId(o.reg.value));
                if (reads || mayWrite) use |= bits;
                if (writes) def |= bits;
                break;
            }
            default: break;
        }
    }

    if (const ZydisAccessedFlags* f = ins.info.cpu_flags) {
        use |= flagMask(f->tested);
        if (!mayKeepFlags(ins)) def |= flagMask(f->modified | f->set_0 | f->set_1);
    }

    switch (ins.info.mnemonic) {
        case ZYDIS_MNEMONIC_BSF:
        case ZYDIS_MNEMONIC_BSR:
            // The destination keeps its value when the source is zero.
            use |= gprBit(registerId(ins.operands[0].reg.value));
            break;
        case ZYDIS_MNEMONIC_VZEROUPPER: def |= AllYmmHigh; break;
        case ZYDIS_MNEMONIC_VZEROALL: def |= AllXmm | AllYmmHigh; break;
        case ZYDIS_MNEMONIC_SYSCALL:
        case ZYDIS_MNEMONIC_INT:
        case ZYDIS_MNEMONIC_XSAVE:
        case ZYDIS_MNEMONIC_XSAVE64:
        case ZYDIS_MNEMONIC_XSAVEC:
        case ZYDIS_MNEMONIC_XSAVEC64:
        case ZYDIS_MNEMONIC_XSAVEOPT:
        case ZYDIS_MNEMONIC_XSAVEOPT64:
        case ZYDIS_MNEMONIC_XRSTOR:
        case ZYDIS_MNEMONIC_XRSTOR64:
        case ZYDIS_MNEMONIC_FXSAVE:
        case ZYDIS_MNEMONIC_FXSAVE64:
        case ZYDIS_MNEMONIC_FXRSTOR:
        case ZYDIS_MNEMONIC_FXRSTOR64: use |= AllRegs; break;
        default: break;
    }

    if (isZeroIdiom(ins)) {
        const RegMask self = ins.info.encoding == ZYDIS_INSTRUCTION_ENCODING_LEGACY
                                 ? def & ~AllFlags
                                 : vecBits(ZydisRegisterGetId(ins.operands[1].reg.value));
        use &= ~self;
    }
}

namespace {
constexpr RegMask kVolatileGpr = gprBit(0) | gprBit(1) | gprBit(2) | gprBit(8) | gprBit(9) | gprBit(10) | gprBit(11);
constexpr RegMask kVectorArguments = 0x3Full << 16 | 0x3Full << 32;  // YMM0-YMM5
constexpr RegMask kVectorResults = 0xFull << 16 | 0xFull << 32;      // YMM0-YMM3
}  // namespace

RegMask liveAtCall() {
    // Flags never survive a call. Callee-saved registers simply pass through.
    return kVolatileGpr | gprBit(4) | kVectorArguments;
}

RegMask liveAtReturn(RegMask written) {
    constexpr RegMask result = gprBit(0) | kVectorResults;
    constexpr RegMask preserved = (AllGpr & ~kVolatileGpr) | 0xFFC0ull << 16;
    const RegMask untouched = (AllGpr | AllXmm | AllYmmHigh) & ~written;
    return result | preserved | untouched;
}

Summary summarize(const Instruction& ins, const CpuFeatures& cpu) {
    Summary s;
    s.length = ins.info.length;
    s.flow = flowOf(ins);
    s.privileged = (ins.info.attributes & ZYDIS_ATTRIB_IS_PRIVILEGED) != 0;
    if (usesAvx512(ins.info)) {
        // Only exists behind a CPU check. Never executed here, never moved.
        s.avx512 = s.barrier = true;
        s.use = AllRegs;
        return s;
    }
    registerUse(ins, s.use, s.def);
    s.missing = isMissing(ins.info, cpu);
    if (ripTarget(ins)) s.ripField = ins.info.raw.disp.offset;
    if (branchTarget(ins)) s.branchField = ins.info.raw.imm[0].offset;

    switch (s.flow) {
        case Flow::CondJump: {
            const int opcode = ins.info.opcode;
            const bool isShort = ins.info.opcode_map == ZYDIS_OPCODE_MAP_DEFAULT && (opcode & 0xF0) == 0x70;
            const bool isNear = ins.info.opcode_map == ZYDIS_OPCODE_MAP_0F && (opcode & 0xF0) == 0x80;
            s.condition = uint8_t(opcode & 15);
            s.barrier = !isShort && !isNear;  // JRCXZ and LOOP have no 32-bit form
            break;
        }
        case Flow::Call:
            // Return addresses must stay in the original code, because Windows and
            // the game look them up in the function table.
            s.barrier = true;
            s.use |= liveAtCall();
            s.def |= AllFlags;
            break;
        case Flow::IndirectJump:
            // Tail calls through a register carry a REX.W prefix, switches do not.
            s.switchJump = ins.operands[0].type == ZYDIS_OPERAND_TYPE_REGISTER && !ins.info.raw.rex.W;
            break;
        default: break;
    }
    return s;
}

namespace {

constexpr int kMaxKeyLength = 7;

uint64_t makeKey(uint64_t bytes, int length) {
    return (bytes & ((1ull << 8 * length) - 1)) | uint64_t(length) << 56;
}

// Number of bytes at the start of the instruction that determine its summary.
int significantBytes(const Instruction& ins) {
    // The immediate value can be a number of shifts, a register or part of the opcode.
    bool valueMatters = isShift(ins) || ins.info.mnemonic == ZYDIS_MNEMONIC_INT || ins.info.encoding == ZYDIS_INSTRUCTION_ENCODING_3DNOW;
    for (int i = 0; i < ins.info.operand_count; ++i) valueMatters |= ins.operands[i].encoding == ZYDIS_OPERAND_ENCODING_IS4;
    int length = ins.info.length;
    if (valueMatters) return length;
    if (ins.info.raw.disp.size) length = std::min<int>(length, ins.info.raw.disp.offset);
    for (const auto& immediate : ins.info.raw.imm)
        if (immediate.size) length = std::min<int>(length, immediate.offset);
    return length;
}

}  // namespace

SummaryCache::SummaryCache(const CpuFeatures& cpu) : cpu_(cpu), entries_(1 << 16), lengths_(1 << 16) {}

size_t SummaryCache::slot(uint64_t key) const {
    size_t i = size_t(key * 0x9E3779B97F4A7C15ull >> 32) & (entries_.size() - 1);
    while (entries_[i].key && entries_[i].key != key) i = (i + 1) & (entries_.size() - 1);
    return i;
}

void SummaryCache::insert(uint64_t key, const Summary& summary) {
    Entry& entry = entries_[slot(key)];
    if (entry.key) return;
    entry.key = key;
    entry.summary = summary;
    if (++count_ * 2 < entries_.size()) return;
    std::vector<Entry> old(entries_.size() * 2);
    old.swap(entries_);
    for (const Entry& e : old)
        if (e.key) entries_[slot(e.key)] = e;
}

const Summary* SummaryCache::find(const uint8_t* p, const uint8_t* end) {
    if (p >= end) return nullptr;
    const size_t available = size_t(end - p);
    uint64_t bytes = 0;
    std::memcpy(&bytes, p, std::min(available, sizeof bytes));

    // A key is never the beginning of another one, so there is at most one match.
    unsigned long length;
    for (unsigned lengths = lengths_[uint16_t(bytes)]; _BitScanForward(&length, lengths); lengths &= lengths - 1) {
        const Entry& entry = entries_[slot(makeKey(bytes, int(length)))];
        if (entry.key) return entry.summary.length <= available ? &entry.summary : nullptr;
    }

    if (!decoder_.decode(p, end, ins_)) return nullptr;
    last_ = summarize(ins_, cpu_);
    const int significant = significantBytes(ins_);
    if (significant <= kMaxKeyLength) {
        insert(makeKey(bytes, significant), last_);
        lengths_[uint16_t(bytes)] |= uint8_t(1u << significant);
    }
    return &last_;
}

}  // namespace patch
