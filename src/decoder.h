// Thin layer over Zydis: decodes one instruction and answers the questions the
// translator asks about it (is it missing on this CPU, where does it continue,
// which registers and flags does it read and write).
#pragma once

#include <cstdint>
#include <vector>

#include <Zydis.h>

#include "cpu.h"

namespace patch {

// One bit per architectural resource. Lower and upper halves of the YMM
// registers are tracked separately because VEX.128 instructions clear the upper
// half and the Windows ABI only preserves the lower half of XMM6-XMM15.
using RegMask = uint64_t;

constexpr RegMask gprBit(int r) { return 1ull << r; }
constexpr RegMask xmmBit(int r) { return 1ull << (16 + r); }
constexpr RegMask ymmHighBit(int r) { return 1ull << (32 + r); }
constexpr RegMask vecBits(int r) { return xmmBit(r) | ymmHighBit(r); }

constexpr RegMask FlagC = 1ull << 48;
constexpr RegMask FlagP = 1ull << 49;
constexpr RegMask FlagA = 1ull << 50;
constexpr RegMask FlagZ = 1ull << 51;
constexpr RegMask FlagS = 1ull << 52;
constexpr RegMask FlagO = 1ull << 53;

constexpr RegMask AllGpr = 0xFFFFull;
constexpr RegMask AllXmm = 0xFFFFull << 16;
constexpr RegMask AllYmmHigh = 0xFFFFull << 32;
constexpr RegMask AllFlags = 0x3Full << 48;
constexpr RegMask AllRegs = AllGpr | AllXmm | AllYmmHigh | AllFlags;

struct Instruction {
    const uint8_t* address = nullptr;
    ZydisDecodedInstruction info;
    ZydisDecodedOperand operands[ZYDIS_MAX_OPERAND_COUNT];

    const uint8_t* next() const { return address + info.length; }
};

enum class Flow : uint8_t {
    Next,          // continues with the following instruction
    CondJump,      // relative conditional jump
    Jump,          // relative unconditional jump
    IndirectJump,  // jmp reg / jmp [mem]
    Call,
    Return,
    Stop           // int3, ud2: execution does not continue
};

class InstructionDecoder {
public:
    InstructionDecoder();
    // `end` limits how many bytes may be read.
    bool decode(const uint8_t* p, const uint8_t* end, Instruction& out) const;

private:
    ZydisDecoder decoder_;
};

// True when the instruction needs a feature this CPU does not have, but that the
// translator is meant to provide.
bool isMissing(const ZydisDecodedInstruction& info, const CpuFeatures& cpu);
bool usesAvx512(const ZydisDecodedInstruction& info);

Flow flowOf(const Instruction& ins);
const uint8_t* branchTarget(const Instruction& ins);

// Absolute address of the RIP-relative memory operand, or nullptr.
const uint8_t* ripTarget(const Instruction& ins);

// `use`: everything whose previous value may influence the instruction (this
// includes partially or conditionally overwritten registers).
// `def`: everything that is overwritten completely in all cases.
void registerUse(const Instruction& ins, RegMask& use, RegMask& def);

// What calls and returns may read according to the Windows x64 ABI, including
// __vectorcall. `written` are the registers the function itself overwrites; only
// those may be treated as scratch at a return, because the compiler may have told
// callers that all other registers survive the call.
RegMask liveAtCall();
RegMask liveAtReturn(RegMask written);

// Everything the translator needs to know about an instruction that it does not
// replace.
struct Summary {
    RegMask use = 0, def = 0;  // see registerUse()
    Flow flow = Flow::Next;
    uint8_t length = 0;
    uint8_t ripField = 0;      // position of a displacement that is relative to RIP, or 0
    uint8_t branchField = 0;   // position of the distance of a relative branch, or 0
    uint8_t condition = 0;     // of a conditional jump
    bool missing = false;      // see isMissing()
    bool avx512 = false;       // see usesAvx512()
    bool privileged = false;
    bool barrier = false;      // cannot be moved to another address
    bool switchJump = false;   // indirect jump inside a function
};

Summary summarize(const Instruction& ins, const CpuFeatures& cpu);

// Decoding millions of instructions takes seconds. But all of the above follows
// from the bytes in front of the displacement and the immediate value, and these
// repeat all the time. So every such sequence is decoded only once.
class SummaryCache {
public:
    explicit SummaryCache(const CpuFeatures& cpu);
    // Returns nullptr if there is no valid instruction. The result can be used
    // until the next call.
    const Summary* find(const uint8_t* p, const uint8_t* end);

private:
    struct Entry {
        uint64_t key = 0;
        Summary summary;
    };
    size_t slot(uint64_t key) const;  // where the key is or belongs
    void insert(uint64_t key, const Summary& summary);

    const CpuFeatures cpu_;
    const InstructionDecoder decoder_;
    Instruction ins_;
    Summary last_;
    std::vector<Entry> entries_;    // hash table, the size is a power of two
    size_t count_ = 0;
    std::vector<uint8_t> lengths_;  // for the first two bytes: set of key lengths in use
};

inline int registerId(ZydisRegister r) {
    return ZydisRegisterGetId(ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, r));
}

}  // namespace patch
