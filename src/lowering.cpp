#include "lowering.h"

namespace patch {

void Constants::init() {
    const auto fill = [](auto& array, auto value) { for (auto& v : array) v = value; };
    fill(signPs, 0x80000000u);
    fill(signPd, 0x8000000000000000ull);
    fill(signSs, 0u);
    signSs[0] = 0x80000000u;
    signSd[0] = 0x8000000000000000ull;
    signSd[1] = 0;
    fill(int4, 4u);
    fill(half, 0.5f);

    fill(halfAbs, 0x7FFFu);
    fill(halfBias, 112u << 23);
    fill(halfMaxDenormal, 0x03FFu);
    fill(halfMaxFinite, 0x7BFFu);
    fill(halfInf, 0x7C00u);
    fill(halfNan, 0x7E00u);
    fill(quietBit, 0x00400000u);
    fill(denormalScale, 5.9604644775390625e-08f);  // 2^-24
    fill(floatAbs, 0x7FFFFFFFu);
    fill(floatInf, 0x7F800000u);
    fill(floatMinNormalHalf, 113u << 23);          // 2^-14
    fill(floatRoundBias, 13u << 23);
    fill(floatMaxHalf, 0x477FEFFFu);               // everything above rounds to infinity
}

namespace {

constexpr int kNone = -1;

class Lowering {
public:
    Lowering(Assembler& as, const Instruction& ins, RegMask liveOut, const Constants& k) : as(as), ins(ins), live(liveOut), k(k) {}

    bool run();

private:
    Assembler& as;
    const Instruction& ins;
    const RegMask live;
    const Constants& k;

    // Operands by encoding position.
    int reg = kNone, vvvv = kNone, is4 = kNone;
    RM rm;
    int imm = 0;
    int L = 0, W = 0;
    RegMask used = 0, defined = 0;

    // Scratch registers handed out by begin().
    int vt[6] = {}, gt[3] = {};
    int vecSpill[6] = {}, gprSpill[3] = {}, vecSpills = 0, gprSpills = 0, frame = 0;
    bool wideSpill[6] = {};
    bool flagsSaved = false;

    bool readOperands();
    bool begin(int vectors, int gprs, bool breaksFlags, RegMask avoid = 0);
    void end();

    bool deadVec(int r) const { return !(live & vecBits(r)); }
    bool flagsLive(RegMask f) const { return (live & f) != 0; }
    int size() const { return ins.operands[0].size == 64 ? 8 : 4; }

    bool logic(int opcode);
    bool unpack(int pp, int opcode);
    bool laneWise(int immHigh);
    bool laneBlendv();
    bool widen(int highOffset);
    bool broadcast(int elementBytes);
    bool permute64();
    bool permute32();
    bool variableShift(int countOpcode);
    bool gather(bool index64, bool data64);
    bool moveMask();
    bool streamLoad();
    bool allOnes();
    bool fma();
    bool halfToFloat();
    bool floatToHalf();

    template <class Body> void withCountInCl(int count, RegMask busy, Body body);
    bool shiftX(int ext);
    bool rorx();
    bool andn();
    bool blsi();
    bool blsr();
    bool blsmsk();
    bool bzhi();
    bool bitScan(bool leading);
    bool movbe();
};

bool Lowering::readOperands() {
    if (ins.info.address_width != 64) return false;
    for (int i = 0; i < ins.info.operand_count_visible; ++i) {
        const ZydisDecodedOperand& o = ins.operands[i];
        if (o.type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
            imm = int(o.imm.value.u & 0xFF);
        } else if (o.type == ZYDIS_OPERAND_TYPE_REGISTER) {
            const ZydisRegisterClass c = ZydisRegisterGetClass(o.reg.value);
            if (c != ZYDIS_REGCLASS_GPR32 && c != ZYDIS_REGCLASS_GPR64 && c != ZYDIS_REGCLASS_XMM && c != ZYDIS_REGCLASS_YMM)
                return false;
            const int id = ZydisRegisterGetId(o.reg.value);
            // Compilers never write the stack pointer with these instructions.
            const bool gpr = c == ZYDIS_REGCLASS_GPR32 || c == ZYDIS_REGCLASS_GPR64;
            if (gpr && id == RSP && (o.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE)) return false;
            switch (o.encoding) {
                case ZYDIS_OPERAND_ENCODING_MODRM_REG: reg = id; break;
                case ZYDIS_OPERAND_ENCODING_MODRM_RM: rm = RM(id); break;
                case ZYDIS_OPERAND_ENCODING_NDSNDD: vvvv = id; break;
                case ZYDIS_OPERAND_ENCODING_IS4: is4 = id; break;
                default: return false;
            }
        } else if (o.type == ZYDIS_OPERAND_TYPE_MEMORY) {
            if (o.mem.segment == ZYDIS_REGISTER_FS || o.mem.segment == ZYDIS_REGISTER_GS) return false;
            Mem m;
            if (o.mem.base == ZYDIS_REGISTER_RIP) {
                m.rip = ins.next() + o.mem.disp.value;
            } else {
                if (o.mem.base != ZYDIS_REGISTER_NONE) m.base = ZydisRegisterGetId(o.mem.base);
                if (o.mem.index != ZYDIS_REGISTER_NONE) m.index = ZydisRegisterGetId(o.mem.index);
                m.scale = o.mem.scale ? o.mem.scale : 1;
                m.disp = int32_t(o.mem.disp.value);
            }
            rm = RM(m);
        } else {
            return false;
        }
    }
    if (ins.info.encoding == ZYDIS_INSTRUCTION_ENCODING_VEX) {
        L = ins.info.raw.vex.L;
        W = ins.info.raw.vex.W;
    }
    registerUse(ins, used, defined);
    used |= defined;
    return true;
}

// Picks scratch registers: first registers that are known to be dead, then
// others that are saved on the stack around the translated instruction.
bool Lowering::begin(int vectors, int gprs, bool breaksFlags, RegMask avoid) {
    const RegMask taken = used | avoid;
    int n = 0;
    for (int r = 0; r < 16 && n < vectors; ++r)
        if (!(taken & vecBits(r)) && deadVec(r)) vt[n++] = r;
    // A dead upper half lets us save 128 bits only and keeps the upper halves
    // clean, which avoids SSE/AVX transition penalties after VZEROUPPER.
    for (int pass = 0; pass < 2; ++pass) {
        for (int r = 15; r >= 0 && n < vectors; --r) {
            const bool wide = (live & ymmHighBit(r)) != 0;
            if ((taken & vecBits(r)) || deadVec(r) || wide != (pass == 1)) continue;
            wideSpill[vecSpills] = wide;
            vecSpill[vecSpills++] = r;
            vt[n++] = r;
        }
    }
    if (n < vectors) return false;

    n = 0;
    for (int r = 0; r < 16 && n < gprs; ++r)
        if (r != RSP && !((taken | live) & gprBit(r))) gt[n++] = r;
    for (int r = 15; r >= 0 && n < gprs; --r) {
        if (r == RSP || (taken & gprBit(r)) || !(live & gprBit(r))) continue;
        gprSpill[gprSpills++] = r;
        gt[n++] = r;
    }
    if (n < gprs) return false;

    flagsSaved = breaksFlags && flagsLive(AllFlags);
    frame = vecSpills * 32 + (gprSpills * 8 + 15) / 16 * 16;
    if (frame || flagsSaved) {
        // RSP moves, so it must not be an ordinary operand of the instruction.
        if (reg == RSP || vvvv == RSP || rm.isReg(RSP)) {
            const bool gprOperands = ins.info.meta.isa_set != ZYDIS_ISA_SET_AVX2 && ins.info.meta.isa_set != ZYDIS_ISA_SET_FMA &&
                                     ins.info.meta.isa_set != ZYDIS_ISA_SET_AVX2GATHER && ins.info.meta.isa_set != ZYDIS_ISA_SET_F16C;
            if (gprOperands) return false;
        }
    }
    if (frame) {
        as.lea(8, RSP, Mem::at(RSP, -frame));
        as.stackBias = 0;
        for (int i = 0; i < vecSpills; ++i) as.vmovupsStore(wideSpill[i], Mem::at(RSP, i * 32), vecSpill[i]);
        for (int i = 0; i < gprSpills; ++i) as.movStore(8, Mem::at(RSP, vecSpills * 32 + i * 8), gprSpill[i]);
    }
    if (flagsSaved) as.pushfq();
    as.stackBias = frame + (flagsSaved ? 8 : 0);
    return true;
}

void Lowering::end() {
    as.stackBias = 0;
    if (flagsSaved) as.popfq();
    if (frame) {
        for (int i = 0; i < gprSpills; ++i) as.mov(8, gprSpill[i], Mem::at(RSP, vecSpills * 32 + i * 8));
        for (int i = 0; i < vecSpills; ++i) as.vmovupsLoad(wideSpill[i], vecSpill[i], Mem::at(RSP, i * 32));
        as.lea(8, RSP, Mem::at(RSP, frame));
    }
}

// ---------------------------------------------------------------------------
// Vector integer instructions
// ---------------------------------------------------------------------------

// Bitwise operations do not care whether the data is integer or floating point.
bool Lowering::logic(int opcode) {
    as.vex(L, 1, 1, 0, opcode, reg, vvvv, rm);
    return true;
}

bool Lowering::unpack(int pp, int opcode) {
    as.vex(L, pp, 1, 0, opcode, reg, vvvv, rm);
    return true;
}

// Instructions that treat the two 128-bit lanes independently: run the 128-bit
// form of the very same encoding on each half.
bool Lowering::laneWise(int immHigh) {
    const int pp = ins.info.raw.vex.pp, map = ins.info.raw.vex.m_mmmm, opcode = ins.info.opcode;
    const bool shiftImm = map == 1 && opcode >= 0x71 && opcode <= 0x73;
    const bool hasImm = ins.info.raw.imm[0].size != 0;
    // Shifts by an XMM/m128 count use the same count for both lanes.
    const bool sharedCount = map == 1 && (opcode == 0xD1 || opcode == 0xD2 || opcode == 0xD3 || opcode == 0xE1 ||
                                          opcode == 0xE2 || opcode == 0xF1 || opcode == 0xF2 || opcode == 0xF3);
    const int d = shiftImm ? vvvv : reg;
    const int a = shiftImm ? kNone : vvvv;

    const auto op = [&](int dst, int srcA, const RM& srcB, int immediate) {
        const int modrmReg = shiftImm ? ins.info.raw.modrm.reg : dst;
        const int field = shiftImm ? dst : srcA < 0 ? 0 : srcA;
        as.vex(0, pp, map, W, opcode, modrmReg, field, srcB, hasImm);
        if (hasImm) as.u8(immediate);
    };

    const bool twoSources = a >= 0 && !rm.isMem() && !sharedCount && rm.reg != a;
    if (!twoSources) {
        if (!begin(1, 0, false)) return false;
        const int t = vt[0];
        if (a >= 0) {
            as.vextractf128(t, a, 1);
            op(t, t, sharedCount ? rm : rm.isMem() ? rm.offset(16) : RM(t), immHigh);
        } else if (rm.isMem()) {
            op(t, kNone, rm.offset(16), immHigh);
        } else {
            as.vextractf128(t, rm.reg, 1);
            op(t, kNone, t, immHigh);
        }
        op(d, a, rm, imm);
        as.vinsertf128(d, d, t, 1);
        end();
        return true;
    }

    const int b = rm.reg;
    const bool useDest = d != a && d != b;
    const bool useB = !useDest && b != d && deadVec(b);
    if (!begin(useDest || useB ? 1 : 2, 0, false)) return false;
    const int t = vt[0];
    as.vextractf128(t, a, 1);
    if (useB) {
        op(d, a, b, imm);
        as.vextractf128(b, b, 1);
        op(t, t, b, immHigh);
    } else {
        const int u = useDest ? d : vt[1];
        as.vextractf128(u, b, 1);
        op(t, t, u, immHigh);
        op(d, a, b, imm);
    }
    as.vinsertf128(d, d, t, 1);
    end();
    return true;
}

bool Lowering::laneBlendv() {
    if (!begin(3, 0, false)) return false;
    const int t = vt[0], u = vt[1], m = vt[2];
    as.vextractf128(t, vvvv, 1);
    as.vextractf128(m, is4, 1);
    RM high = rm.offset(16);
    if (!rm.isMem()) {
        as.vextractf128(u, rm.reg, 1);
        high = RM(u);
    }
    as.vexImm(0, 1, 3, 0, 0x4C, t, t, high, m << 4);
    as.vexImm(0, 1, 3, 0, 0x4C, reg, vvvv, rm, is4 << 4);
    as.vinsertf128(reg, reg, t, 1);
    end();
    return true;
}

// VPMOVSX / VPMOVZX to 256 bits.
bool Lowering::widen(int highOffset) {
    const int opcode = ins.info.opcode;
    const auto op = [&](int d, const RM& s) { as.vex(0, 1, 2, 0, opcode, d, 0, s); };
    if (!begin(1, 0, false)) return false;
    const int t = vt[0];
    if (rm.isMem()) {
        op(t, rm.offset(highOffset));
    } else {
        as.vpsrldqImm(t, rm.reg, highOffset);
        op(t, t);
    }
    op(reg, rm);
    as.vinsertf128(reg, reg, t, 1);
    end();
    return true;
}

bool Lowering::broadcast(int bytes) {
    const int d = reg;
    if (rm.isMem()) {
        if (bytes == 4) { as.vex(L, 1, 2, 0, 0x18, d, 0, rm); return true; }
        if (bytes == 8 && L) { as.vex(1, 1, 2, 0, 0x19, d, 0, rm); return true; }
        if (bytes == 8) { as.vmovddup(d, rm); return true; }
        as.vpxor(d, d, d);
        if (bytes == 1) {
            as.vexImm(0, 1, 3, 0, 0x20, d, d, rm, 0);  // vpinsrb
            as.vpunpcklbw(d, d, d);
        } else {
            as.vexImm(0, 1, 1, 0, 0xC4, d, d, rm, 0);  // vpinsrw
        }
        as.vpshuflw(d, d, 0);
        as.vpunpcklqdq(d, d, d);
    } else if (bytes == 1) {
        as.vpunpcklbw(d, rm.reg, rm.reg);
        as.vpshuflw(d, d, 0);
        as.vpunpcklqdq(d, d, d);
    } else if (bytes == 2) {
        as.vpshuflw(d, rm, 0);
        as.vpunpcklqdq(d, d, d);
    } else if (bytes == 4) {
        as.vpshufd(d, rm, 0);
    } else {
        as.vmovddup(d, rm);
    }
    if (L) as.vinsertf128(d, d, d, 1);
    return true;
}

// VPERMQ / VPERMPD with an immediate: any qword can go anywhere.
bool Lowering::permute64() {
    const int s[4] = {imm & 3, imm >> 2 & 3, imm >> 4 & 3, imm >> 6 & 3};
    const int inLane = (s[0] & 1) | (s[1] & 1) << 1 | (s[2] & 1) << 2 | (s[3] & 1) << 3;
    const int d = reg;
    if (s[0] < 2 && s[1] < 2 && s[2] >= 2 && s[3] >= 2) {
        as.vexImm(1, 1, 3, 0, 0x05, d, 0, rm, inLane);  // vpermilpd
        return true;
    }
    int b = rm.reg;
    if (rm.isMem()) {
        as.vmovupsLoad(1, d, rm.mem);
        b = d;
    }
    const auto wholeLane = [](int lo, int hi) { return (lo & 1) == 0 && hi == lo + 1; };
    if (wholeLane(s[0], s[1]) && wholeLane(s[2], s[3])) {
        as.vperm2f128(d, b, b, s[0] >> 1 | s[2] >> 1 << 4);
        return true;
    }
    // VSHUFPD takes even elements from X and odd ones from Y, so bring the lanes
    // each of them needs into place first. 0x10 selects "unchanged".
    const int laneX = s[0] >> 1 | s[2] >> 1 << 4;
    const int laneY = s[1] >> 1 | s[3] >> 1 << 4;
    if (laneX == laneY) {
        as.vperm2f128(d, b, b, laneX);
        as.vexImm(1, 1, 3, 0, 0x05, d, 0, d, inLane);
        return true;
    }
    if (laneX == 0x10 || laneY == 0x10) {
        int t = d;
        if (d == b) {
            if (!begin(1, 0, false)) return false;
            t = vt[0];
        }
        as.vperm2f128(t, b, b, laneX == 0x10 ? laneY : laneX);
        if (laneX == 0x10) as.vshufpd(1, d, b, t, inLane); else as.vshufpd(1, d, t, b, inLane);
        if (d == b) end();
        return true;
    }
    if (!begin(1, 0, false)) return false;
    as.vperm2f128(vt[0], b, b, laneX);
    as.vperm2f128(d, b, b, laneY);
    as.vshufpd(1, d, vt[0], d, inLane);
    end();
    return true;
}

// VPERMD / VPERMPS: dst[i] = src[index[i] & 7].
bool Lowering::permute32() {
    const int index = vvvv;
    if (!begin(rm.isMem() ? 4 : 3, 0, false)) return false;
    const int low = vt[0], high = vt[1], mask = vt[2];
    int b = rm.reg;
    if (rm.isMem()) {
        b = vt[3];
        as.vmovupsLoad(1, b, rm.mem);
    }
    as.vperm2f128(low, b, b, 0x00);
    as.vperm2f128(high, b, b, 0x11);
    as.vex(1, 1, 2, 0, 0x0C, low, low, index);  // vpermilps by the low two index bits
    as.vex(1, 1, 2, 0, 0x0C, high, high, index);
    // Index bit 2 selects the lane. Going through an int->float conversion keeps
    // this independent of the denormals-are-zero mode.
    as.vandps(1, mask, index, Mem::absolute(k.int4));
    as.vex(1, 0, 1, 0, 0x5B, mask, 0, mask);  // vcvtdq2ps
    as.vcmpps(1, mask, mask, Mem::absolute(k.half), 0x1E);
    as.vblendvps(1, reg, low, high, mask);
    end();
    return true;
}

// VPSLLV / VPSRLV / VPSRAV: a separate count for every element.
bool Lowering::variableShift(int countOpcode) {
    if (!begin(L ? 5 : 4, 0, false)) return false;
    const int result = vt[0], count = vt[1], part = vt[2], tmp = vt[3];
    const auto shift = [&](int d, int s, int c) { as.vex(0, 1, 1, 0, countOpcode, d, s, c); };
    // Shifts one 128-bit lane; `counts` must not be `tmp` or `part`.
    const auto lane = [&](int d, int s, int counts) {
        if (W) {
            shift(d, s, counts);
            as.vpsrldqImm(tmp, counts, 8);
            shift(part, s, tmp);
            as.vpblendw(d, d, part, 0xF0);
            return;
        }
        as.vpmovzxdq(tmp, counts);
        shift(d, s, tmp);
        as.vpsrlqImm(tmp, counts, 32);
        shift(part, s, tmp);
        as.vpblendw(d, d, part, 0x0C);
        as.vpsrldqImm(tmp, tmp, 8);
        shift(part, s, tmp);
        as.vpblendw(d, d, part, 0xC0);
        as.vpsrldqImm(tmp, counts, 8);
        as.vpmovzxdq(tmp, tmp);
        shift(part, s, tmp);
        as.vpblendw(d, d, part, 0x30);
    };
    const auto loadCounts = [&](bool high) {
        if (rm.isMem()) as.vmovupsLoad(0, count, high ? rm.mem.offset(16) : rm.mem);
        else if (high) as.vextractf128(count, rm.reg, 1);
        else as.vex(0, 0, 1, 0, 0x28, count, 0, rm);
    };
    if (L) {
        const int highResult = vt[4];
        loadCounts(true);
        as.vextractf128(result, vvvv, 1);
        lane(highResult, result, count);
        loadCounts(false);
        lane(result, vvvv, count);
        as.vinsertf128(reg, result, highResult, 1);
    } else {
        loadCounts(false);
        lane(result, vvvv, count);
        as.vex(0, 0, 1, 0, 0x28, reg, 0, result);
    }
    end();
    return true;
}

// Gathers load element by element, honouring the mask.
bool Lowering::gather(bool index64, bool data64) {
    const int d = reg, mask = vvvv;
    const Mem base = rm.mem;
    const int index = base.index;
    // Number of elements and register sizes follow the wider of index and data.
    const int count = (L ? 32 : 16) / (index64 || data64 ? 8 : 4);
    const bool wideData = count * (data64 ? 8 : 4) == 32;
    const bool wideIndex = count * (index64 ? 8 : 4) == 32;

    if (!begin(2, 2, true)) return false;
    const int dataHigh = vt[0], indexHigh = vt[1], maskBits = gt[0], offset = gt[1];
    if (wideIndex) as.vextractf128(indexHigh, index, 1);
    as.vex(wideData, data64 ? 1 : 0, 1, 0, 0x50, maskBits, 0, mask);  // vmovmskps/pd
    if (wideData) as.vextractf128(dataHigh, d, 1);
    else if (count * (data64 ? 8 : 4) < 16) as.vex(0, 2, 1, 0, 0x7E, d, 0, d);  // vmovq: clears bits 64-127
    else as.vex(0, 0, 1, 0, 0x28, d, 0, d);                                     // clears the upper half

    for (int i = 0; i < count; ++i) {
        as.gpr(4, 0xF7, 0, maskBits, 4);  // test maskBits, 1 << i
        as.u32(1u << i);
        uint8_t* skip = as.jccShort(CondZ);
        const int perIndexLane = index64 ? 2 : 4;
        const int indexReg = i / perIndexLane ? indexHigh : index;
        as.vexImm(0, 1, 3, index64, 0x16, indexReg, 0, offset, i % perIndexLane);  // vpextrd/q
        if (!index64) as.gpr(8, 0x63, offset, offset);                              // movsxd
        Mem element = base;
        element.index = int8_t(offset);
        const int perDataLane = data64 ? 2 : 4;
        const int dataReg = i / perDataLane ? dataHigh : d;
        as.vexImm(0, 1, 3, data64, 0x22, dataReg, dataReg, element, i % perDataLane);  // vpinsrd/q
        as.land(skip);
    }
    if (wideData) as.vinsertf128(d, d, dataHigh, 1);
    as.vxorps(0, mask, mask, mask);
    end();
    return true;
}

bool Lowering::moveMask() {
    if (!begin(1, 1, true)) return false;
    as.vextractf128(vt[0], rm.reg, 1);
    as.vex(0, 1, 1, 0, 0xD7, gt[0], 0, vt[0]);
    as.vex(0, 1, 1, 0, 0xD7, reg, 0, rm);
    as.shiftImm(4, 4, gt[0], 16);
    as.or_(4, reg, gt[0]);
    end();
    return true;
}

bool Lowering::streamLoad() {
    if (!begin(1, 0, false)) return false;
    as.vex(0, 1, 2, 0, 0x2A, vt[0], 0, rm.offset(16));
    as.vex(0, 1, 2, 0, 0x2A, reg, 0, rm);
    as.vinsertf128(reg, reg, vt[0], 1);
    end();
    return true;
}

// "vpcmpeqd ymm, a, a" is the usual way to create an all-ones mask.
bool Lowering::allOnes() {
    as.vxorps(1, reg, reg, reg);
    as.vcmpps(1, reg, reg, reg, 0x0F);
    return true;
}

// ---------------------------------------------------------------------------
// FMA3
// ---------------------------------------------------------------------------

// a*b+c becomes a multiplication followed by an addition, which is precisely
// what the compiler emits for the same source when FMA3 is not enabled.
bool Lowering::fma() {
    const int form = ins.info.opcode >> 4, kind = ins.info.opcode & 15;
    const bool scalar = kind >= 9 && (kind & 1);
    const int l = scalar ? 0 : L;
    const int pp = scalar ? (W ? 3 : 2) : (W ? 1 : 0);
    const bool negate = kind >= 0xC;                                  // -(x*y)
    const bool subtract = kind == 0xA || kind == 0xB || kind >= 0xE;  // ... - z
    const bool alternate = kind == 6 || kind == 7;                    // fmaddsub / fmsubadd
    const int d = reg;

    // d = +-(x * y) +- z, where x is always a register.
    int x;
    RM y, z;
    if (form == 0x9) { x = d; y = rm; z = vvvv; }
    else if (form == 0xA) { x = d; y = vvvv; z = rm; }
    else if (form == 0xB) { x = vvvv; y = rm; z = d; }
    else return false;

    const auto op = [&](int opcode, int dst, int a, const RM& b) { as.vex(l, pp, 1, 0, opcode, dst, a, b); };
    const auto flipSign = [&](int r) {
        const void* mask = scalar ? (W ? static_cast<const void*>(k.signSd) : k.signSs)
                                  : (W ? static_cast<const void*>(k.signPd) : k.signPs);
        as.vex(l, W, 1, 0, 0x57, r, r, Mem::absolute(mask));
    };
    constexpr int Mul = 0x59, Add = 0x58, Sub = 0x5C;

    if (alternate) {
        const bool needProduct = z.isReg(d);
        const bool needAddend = kind == 7;
        if (!begin(int(needProduct) + int(needAddend), 0, false)) return false;
        const int t = needProduct ? vt[0] : d;
        op(Mul, t, x, y);
        if (needAddend) {
            const int n = vt[needProduct];
            as.vex(l, 0, 1, 0, 0x10, n, 0, z);
            flipSign(n);
            z = RM(n);
        }
        as.vex(l, W ? 1 : 3, 1, 0, 0xD0, d, t, z);  // vaddsubps/pd
        end();
        return true;
    }

    if (!z.isReg(d)) {
        op(Mul, d, d, x == d ? y : RM(x));
        if (negate) flipSign(d);
        op(subtract ? Sub : Add, d, d, z);
        return true;
    }

    // The addend is the destination itself: the product needs another register.
    // A source that is not needed any more is as good as a scratch register.
    int t = kNone;
    if (x != d && deadVec(x)) t = x;
    else if (!y.isMem() && y.reg != d && deadVec(y.reg)) t = y.reg;
    const bool scratch = t == kNone;
    if (scratch) {
        if (!begin(1, 0, false)) return false;
        t = vt[0];
    }
    op(Mul, t, x, y);
    if (!subtract) {
        op(negate ? Sub : Add, d, d, t);
    } else {
        if (negate) flipSign(t);
        if (scalar) {
            op(Sub, t, t, d);
            as.vex(0, pp, 1, 0, 0x10, d, d, t);  // vmovss/sd: keep the upper elements of d
        } else {
            op(Sub, d, t, d);
        }
    }
    if (scratch) end();
    return true;
}

// ---------------------------------------------------------------------------
// F16C (missing on Sandy Bridge only)
// ---------------------------------------------------------------------------

// VCVTPH2PS. Integer arithmetic for normal numbers; denormals are converted as
// integers and scaled, so the result does not depend on the DAZ/FTZ modes.
bool Lowering::halfToFloat() {
    if (!begin(L ? 5 : 4, 0, false)) return false;
    const int t = vt[0], abs = vt[1], sign = vt[2], tmp = vt[3];
    const auto pand = [&](int d, int a, const void* m) { as.vex(0, 1, 1, 0, 0xDB, d, a, Mem::absolute(m)); };
    const auto paddd = [&](int d, int a, const RM& b) { as.vex(0, 1, 1, 0, 0xFE, d, a, b); };
    const auto por = [&](int d, int a, int b) { as.vex(0, 1, 1, 0, 0xEB, d, a, b); };
    const auto pslld = [&](int d, int a, int n) { as.vexImm(0, 1, 1, 0, 0x72, 6, d, a, n); };
    const auto pcmpgtd = [&](int d, int a, const void* m) { as.vex(0, 1, 1, 0, 0x66, d, a, Mem::absolute(m)); };

    // Converts the four zero-extended halves in t.
    const auto convert = [&] {
        pand(abs, t, k.halfAbs);
        as.vpxor(sign, t, abs);
        pslld(sign, sign, 16);
        pslld(t, abs, 13);
        paddd(t, t, Mem::absolute(k.halfBias));
        pcmpgtd(tmp, abs, k.halfMaxFinite);  // infinity and NaN need the bias twice
        pand(tmp, tmp, k.halfBias);
        paddd(t, t, tmp);
        pcmpgtd(tmp, abs, k.halfInf);        // signalling NaNs become quiet
        pand(tmp, tmp, k.quietBit);
        por(t, t, tmp);
        as.vex(0, 0, 1, 0, 0x5B, tmp, 0, abs);                                    // vcvtdq2ps
        as.vex(0, 0, 1, 0, 0x59, tmp, tmp, Mem::absolute(k.denormalScale));       // vmulps
        pcmpgtd(abs, abs, k.halfMaxDenormal);
        as.vblendvps(0, t, tmp, t, abs);
        por(t, t, sign);
    };
    const auto vpmovzxwd = [&](int d, const RM& b) { as.vex(0, 1, 2, 0, 0x33, d, 0, b); };

    if (L) {
        const int high = vt[4];
        if (rm.isMem()) {
            vpmovzxwd(t, rm.offset(8));
        } else {
            as.vpsrldqImm(t, rm.reg, 8);
            vpmovzxwd(t, t);
        }
        convert();
        as.vex(0, 0, 1, 0, 0x28, high, 0, t);
        vpmovzxwd(t, rm);
        convert();
        as.vinsertf128(reg, t, high, 1);
    } else {
        vpmovzxwd(t, rm);
        convert();
        as.vex(0, 0, 1, 0, 0x28, reg, 0, t);
    }
    end();
    return true;
}

// VCVTPS2PH, round to nearest. Adding a suitable power of two makes the FPU round
// the mantissa at the position where the half precision mantissa ends.
bool Lowering::floatToHalf() {
    if (imm != 0 && imm != 4) return false;  // explicit directed rounding
    if (!begin(L ? 6 : 5, 0, false)) return false;
    const int t = vt[0], abs = vt[1], sign = vt[2], exponent = vt[3], tmp = vt[4];
    const auto memOp = [&](int opcode, int d, int a, const void* m) { as.vex(0, 1, 1, 0, opcode, d, a, Mem::absolute(m)); };
    const auto psrld = [&](int d, int a, int n) { as.vexImm(0, 1, 1, 0, 0x72, 2, d, a, n); };
    constexpr int And = 0xDB, Or = 0xEB, Add = 0xFE, Sub = 0xFA, Greater = 0x66;

    // Converts the four floats in t to zero-extended halves.
    const auto convert = [&] {
        memOp(And, abs, t, k.floatAbs);
        as.vpxor(sign, t, abs);
        memOp(And, exponent, abs, k.floatInf);
        as.vex(0, 1, 2, 0, 0x3D, exponent, exponent, Mem::absolute(k.floatMinNormalHalf));  // vpmaxsd
        memOp(Add, tmp, exponent, k.floatRoundBias);
        as.vex(0, 0, 1, 0, 0x58, t, abs, tmp);       // vaddps: rounds
        as.vex(0, 1, 1, 0, Sub, t, t, tmp);          // mantissa including the implicit bit
        memOp(Sub, exponent, exponent, k.floatMinNormalHalf);
        psrld(exponent, exponent, 13);
        as.vex(0, 1, 1, 0, Add, t, t, exponent);
        memOp(Greater, tmp, abs, k.floatMaxHalf);
        as.vexImm(0, 1, 3, 0, 0x4A, t, t, Mem::absolute(k.halfInf), tmp << 4);  // vblendvps
        memOp(Greater, tmp, abs, k.floatInf);
        psrld(exponent, abs, 13);
        memOp(And, exponent, exponent, k.halfMaxDenormal);
        memOp(Or, exponent, exponent, k.halfNan);
        as.vblendvps(0, t, t, exponent, tmp);
        psrld(sign, sign, 16);
        as.vex(0, 1, 1, 0, Or, t, t, sign);
    };

    const int source = reg;
    int high = t;
    if (L) {
        high = vt[5];
        as.vextractf128(t, source, 1);
        convert();
        as.vex(0, 0, 1, 0, 0x28, high, 0, t);
    }
    as.vex(0, 0, 1, 0, 0x28, t, 0, source);
    convert();
    as.vex(0, 1, 2, 0, 0x2B, t, t, high);  // vpackusdw
    if (L) {
        as.vex(0, 0, 1, 0, rm.isMem() ? 0x11 : 0x29, t, 0, rm);  // vmovups / vmovaps
    } else if (rm.isMem()) {
        as.vex(0, 1, 1, 0, 0xD6, t, 0, rm);      // vmovq m64, xmm
    } else {
        as.vex(0, 2, 1, 0, 0x7E, rm.reg, 0, t);  // vmovq: clears the upper half
    }
    end();
    return true;
}

// ---------------------------------------------------------------------------
// BMI1 / BMI2 / LZCNT / MOVBE
// ---------------------------------------------------------------------------

// Runs `body` with CL = count. `busy` are scratch registers in use; none of them
// may be RCX or `count`.
template <class Body>
void Lowering::withCountInCl(int count, RegMask busy, Body body) {
    if (count == RCX) {
        body();
        return;
    }
    if (!(live & gprBit(RCX)) || (defined & gprBit(RCX))) {
        as.mov(4, RCX, count);
        body();
        return;
    }
    // RCX is still needed: park it in a dead register, or swap it with the count.
    for (int r = 0; r < 16; ++r) {
        if (r == RSP || ((used | live | busy) & gprBit(r))) continue;
        as.mov(8, r, RCX);
        as.mov(4, RCX, count);
        body();
        as.mov(8, RCX, r);
        return;
    }
    as.xchg(RCX, count);
    body();
    as.xchg(RCX, count);
}

// SHLX / SHRX / SARX
bool Lowering::shiftX(int ext) {
    const int s = size(), d = reg, count = vvvv;
    if (d == RSP || count == RSP) return false;
    const bool direct = d != RCX && d != count;
    if (!begin(0, direct ? 0 : 1, true, gprBit(RCX))) return false;
    const int t = direct ? d : gt[0];
    as.mov(s, t, rm);
    withCountInCl(count, gprBit(t), [&] { as.shiftCl(s, ext, t); });
    as.mov(s, d, t);
    end();
    return true;
}

bool Lowering::rorx() {
    const int s = size();
    if (flagsLive(FlagC | FlagO)) {
        if (!begin(0, 0, true)) return false;
    }
    as.mov(s, reg, rm);
    as.shiftImm(s, 1, reg, imm & (s == 8 ? 63 : 31));
    end();
    return true;
}

// ANDN: d = ~a & b. The final AND/XOR leaves the same flags as ANDN.
bool Lowering::andn() {
    const int s = size(), d = reg, a = vvvv;
    if (rm.isMem()) {
        const bool direct = !rm.mem.uses(d);
        if (!begin(0, direct ? 0 : 1, false)) return false;
        const int t = direct ? d : gt[0];
        as.mov(s, t, a);
        as.not_(s, t);
        as.and_(s, t, rm);
        as.mov(s, d, t);
        end();
    } else if (rm.isReg(d)) {
        if (a == d) {
            as.xor_(s, d, d);
        } else {
            as.or_(s, d, a);
            as.xor_(s, d, a);
        }
    } else {
        as.mov(s, d, a);
        as.not_(s, d);
        as.and_(s, d, rm);
    }
    return true;
}

// BLSI: d = b & -b, CF = (b != 0)
bool Lowering::blsi() {
    const int s = size(), d = vvvv;
    const bool direct = !rm.isMem() && rm.reg != d;
    if (!begin(0, direct ? 0 : 1, false)) return false;
    const int b = direct ? rm.reg : gt[0];
    if (!direct) as.mov(s, b, rm);
    as.mov(s, d, b);
    as.neg(s, d);
    as.and_(s, d, b);
    if (flagsLive(FlagC)) {
        uint8_t* zero = as.jccShort(CondZ);
        as.stc();
        as.land(zero);
    }
    end();
    return true;
}

// BLSR: d = b & (b - 1), CF = (b == 0)
bool Lowering::blsr() {
    const int s = size(), d = vvvv;
    const bool direct = !rm.isMem() && rm.reg != d;
    if (!begin(0, direct ? 0 : 1, false)) return false;
    const int b = direct ? rm.reg : gt[0];
    if (!direct) as.mov(s, b, rm);
    as.lea(s, d, Mem::at(b, -1));
    as.and_(s, d, b);
    if (flagsLive(FlagC)) {
        uint8_t* done1 = as.jccShort(CondNZ);
        as.test(s, b, b);
        uint8_t* single = as.jccShort(CondNZ);
        as.stc();
        uint8_t* done2 = as.jmpShort();
        as.land(single);
        as.test(s, d, d);
        as.land(done1);
        as.land(done2);
    }
    end();
    return true;
}

// BLSMSK: d = b ^ (b - 1), CF = (b == 0)
bool Lowering::blsmsk() {
    const int s = size(), d = vvvv;
    const bool direct = !rm.isMem() && rm.reg != d;
    if (!begin(0, direct ? 0 : 1, false)) return false;
    const int b = direct ? rm.reg : gt[0];
    if (!direct) as.mov(s, b, rm);
    as.lea(s, d, Mem::at(b, -1));
    as.xor_(s, d, b);
    if (flagsLive(FlagC)) {
        as.test(s, b, b);
        uint8_t* nonzero = as.jccShort(CondNZ);
        as.test(s, d, d);
        as.stc();
        uint8_t* done = as.jmpShort();
        as.land(nonzero);
        as.test(s, d, d);
        as.land(done);
    }
    end();
    return true;
}

// BZHI: keep the low n bits, CF = (n > size - 1)
bool Lowering::bzhi() {
    const int s = size(), d = reg, count = vvvv, bits = s * 8;
    if (d == RSP || count == RSP) return false;
    if (!begin(0, 2, false, gprBit(RCX))) return false;
    const int value = gt[0], mask = gt[1];
    as.mov(s, value, rm);
    as.gpr(s, 0xC7, 0, mask, 4);  // mov mask, -1
    as.u32(0xFFFFFFFFu);
    withCountInCl(count, gprBit(value) | gprBit(mask), [&] {
        as.u8(0x80);  // cmp cl, bits
        as.u8(0xF9);
        as.u8(bits);
        uint8_t* all = as.jccShort(CondAE);
        as.shiftCl(s, 4, mask);
        as.not_(s, mask);
        as.land(all);
    });
    if (flagsLive(FlagC)) {
        as.cmpImm8(s, mask, 0xFF);  // all ones: the count was out of range
        uint8_t* inRange = as.jccShort(CondNZ);
        as.and_(s, value, mask);
        as.stc();
        uint8_t* done = as.jmpShort();
        as.land(inRange);
        as.and_(s, value, mask);
        as.land(done);
    } else {
        as.and_(s, value, mask);
    }
    as.mov(s, d, value);
    end();
    return true;
}

// TZCNT / LZCNT. Old CPUs silently execute these as BSF / BSR.
bool Lowering::bitScan(bool leading) {
    const int s = size(), d = reg, bits = s * 8;
    if (ins.operands[0].size == 16) return false;
    if (!flagsLive(FlagC | FlagZ)) {
        if (!begin(0, 1, false)) return false;
        as.movImm(gt[0], leading ? 2 * bits - 1 : bits);
        if (leading) as.bsr(s, d, rm); else as.bsf(s, d, rm);
        as.cmov(s, CondZ, d, gt[0]);
        if (leading) as.xorImm8(s, d, bits - 1);
        end();
        return true;
    }
    // CF = (source == 0), ZF = (result == 0)
    if (leading) as.bsr(s, d, rm); else as.bsf(s, d, rm);
    uint8_t* zero = as.jccShort(CondZ);
    if (leading) as.xorImm8(s, d, bits - 1); else as.test(s, d, d);
    uint8_t* done = as.jmpShort();
    as.land(zero);
    as.movImm(d, bits);
    as.cmpImm8(4, d, bits + 1);
    as.land(done);
    return true;
}

bool Lowering::movbe() {
    if (ins.operands[0].size == 16) return false;
    if (ins.operands[0].type == ZYDIS_OPERAND_TYPE_REGISTER) {
        const int s = size();
        as.mov(s, reg, rm);
        as.bswap(s, reg);
        return true;
    }
    const int s = ins.operands[1].size == 64 ? 8 : 4;
    if (!begin(0, 1, false)) return false;
    as.mov(s, gt[0], reg);
    as.bswap(s, gt[0]);
    Mem m = rm.mem;
    as.movStore(s, m, gt[0]);
    end();
    return true;
}

bool Lowering::run() {
    if (!readOperands()) return false;
    if (ins.info.meta.isa_set == ZYDIS_ISA_SET_FMA) return fma();

    switch (ins.info.mnemonic) {
        // Same operation, floating point flavour.
        case ZYDIS_MNEMONIC_VPAND: return logic(0x54);
        case ZYDIS_MNEMONIC_VPANDN: return logic(0x55);
        case ZYDIS_MNEMONIC_VPOR: return logic(0x56);
        case ZYDIS_MNEMONIC_VPXOR: return logic(0x57);
        case ZYDIS_MNEMONIC_VPUNPCKLDQ: return unpack(0, 0x14);
        case ZYDIS_MNEMONIC_VPUNPCKHDQ: return unpack(0, 0x15);
        case ZYDIS_MNEMONIC_VPUNPCKLQDQ: return unpack(1, 0x14);
        case ZYDIS_MNEMONIC_VPUNPCKHQDQ: return unpack(1, 0x15);
        case ZYDIS_MNEMONIC_VPBLENDD: as.vexImm(L, 1, 3, 0, 0x0C, reg, vvvv, rm, imm); return true;
        case ZYDIS_MNEMONIC_VINSERTI128: as.vinsertf128(reg, vvvv, rm, imm); return true;
        case ZYDIS_MNEMONIC_VEXTRACTI128: as.vexImm(1, 1, 3, 0, 0x19, reg, 0, rm, imm); return true;
        case ZYDIS_MNEMONIC_VPERM2I128: as.vperm2f128(reg, vvvv, rm, imm); return true;
        case ZYDIS_MNEMONIC_VBROADCASTI128: as.vex(1, 1, 2, 0, 0x1A, reg, 0, rm); return true;
        case ZYDIS_MNEMONIC_VPMASKMOVD: as.vex(L, 1, 2, 0, ins.info.opcode == 0x8C ? 0x2C : 0x2E, reg, vvvv, rm); return true;
        case ZYDIS_MNEMONIC_VPMASKMOVQ: as.vex(L, 1, 2, 0, ins.info.opcode == 0x8C ? 0x2D : 0x2F, reg, vvvv, rm); return true;

        // The two 128-bit lanes are independent.
        case ZYDIS_MNEMONIC_VPCMPEQB:
        case ZYDIS_MNEMONIC_VPCMPEQW:
        case ZYDIS_MNEMONIC_VPCMPEQD:
        case ZYDIS_MNEMONIC_VPCMPEQQ: return rm.isReg(vvvv) ? allOnes() : laneWise(0);
        case ZYDIS_MNEMONIC_VMPSADBW: return laneWise(imm >> 3);
        case ZYDIS_MNEMONIC_VPABSB:
        case ZYDIS_MNEMONIC_VPABSW:
        case ZYDIS_MNEMONIC_VPABSD:
        case ZYDIS_MNEMONIC_VPACKSSWB:
        case ZYDIS_MNEMONIC_VPACKSSDW:
        case ZYDIS_MNEMONIC_VPACKUSWB:
        case ZYDIS_MNEMONIC_VPACKUSDW:
        case ZYDIS_MNEMONIC_VPADDB:
        case ZYDIS_MNEMONIC_VPADDW:
        case ZYDIS_MNEMONIC_VPADDD:
        case ZYDIS_MNEMONIC_VPADDQ:
        case ZYDIS_MNEMONIC_VPADDSB:
        case ZYDIS_MNEMONIC_VPADDSW:
        case ZYDIS_MNEMONIC_VPADDUSB:
        case ZYDIS_MNEMONIC_VPADDUSW:
        case ZYDIS_MNEMONIC_VPALIGNR:
        case ZYDIS_MNEMONIC_VPAVGB:
        case ZYDIS_MNEMONIC_VPAVGW:
        case ZYDIS_MNEMONIC_VPBLENDW:
        case ZYDIS_MNEMONIC_VPCMPGTB:
        case ZYDIS_MNEMONIC_VPCMPGTW:
        case ZYDIS_MNEMONIC_VPCMPGTD:
        case ZYDIS_MNEMONIC_VPCMPGTQ:
        case ZYDIS_MNEMONIC_VPHADDW:
        case ZYDIS_MNEMONIC_VPHADDD:
        case ZYDIS_MNEMONIC_VPHADDSW:
        case ZYDIS_MNEMONIC_VPHSUBW:
        case ZYDIS_MNEMONIC_VPHSUBD:
        case ZYDIS_MNEMONIC_VPHSUBSW:
        case ZYDIS_MNEMONIC_VPMADDUBSW:
        case ZYDIS_MNEMONIC_VPMADDWD:
        case ZYDIS_MNEMONIC_VPMAXSB:
        case ZYDIS_MNEMONIC_VPMAXSW:
        case ZYDIS_MNEMONIC_VPMAXSD:
        case ZYDIS_MNEMONIC_VPMAXUB:
        case ZYDIS_MNEMONIC_VPMAXUW:
        case ZYDIS_MNEMONIC_VPMAXUD:
        case ZYDIS_MNEMONIC_VPMINSB:
        case ZYDIS_MNEMONIC_VPMINSW:
        case ZYDIS_MNEMONIC_VPMINSD:
        case ZYDIS_MNEMONIC_VPMINUB:
        case ZYDIS_MNEMONIC_VPMINUW:
        case ZYDIS_MNEMONIC_VPMINUD:
        case ZYDIS_MNEMONIC_VPMULDQ:
        case ZYDIS_MNEMONIC_VPMULUDQ:
        case ZYDIS_MNEMONIC_VPMULHRSW:
        case ZYDIS_MNEMONIC_VPMULHUW:
        case ZYDIS_MNEMONIC_VPMULHW:
        case ZYDIS_MNEMONIC_VPMULLW:
        case ZYDIS_MNEMONIC_VPMULLD:
        case ZYDIS_MNEMONIC_VPSADBW:
        case ZYDIS_MNEMONIC_VPSHUFB:
        case ZYDIS_MNEMONIC_VPSHUFD:
        case ZYDIS_MNEMONIC_VPSHUFHW:
        case ZYDIS_MNEMONIC_VPSHUFLW:
        case ZYDIS_MNEMONIC_VPSIGNB:
        case ZYDIS_MNEMONIC_VPSIGNW:
        case ZYDIS_MNEMONIC_VPSIGND:
        case ZYDIS_MNEMONIC_VPSLLDQ:
        case ZYDIS_MNEMONIC_VPSRLDQ:
        case ZYDIS_MNEMONIC_VPSLLW:
        case ZYDIS_MNEMONIC_VPSLLD:
        case ZYDIS_MNEMONIC_VPSLLQ:
        case ZYDIS_MNEMONIC_VPSRLW:
        case ZYDIS_MNEMONIC_VPSRLD:
        case ZYDIS_MNEMONIC_VPSRLQ:
        case ZYDIS_MNEMONIC_VPSRAW:
        case ZYDIS_MNEMONIC_VPSRAD:
        case ZYDIS_MNEMONIC_VPSUBB:
        case ZYDIS_MNEMONIC_VPSUBW:
        case ZYDIS_MNEMONIC_VPSUBD:
        case ZYDIS_MNEMONIC_VPSUBQ:
        case ZYDIS_MNEMONIC_VPSUBSB:
        case ZYDIS_MNEMONIC_VPSUBSW:
        case ZYDIS_MNEMONIC_VPSUBUSB:
        case ZYDIS_MNEMONIC_VPSUBUSW:
        case ZYDIS_MNEMONIC_VPUNPCKLBW:
        case ZYDIS_MNEMONIC_VPUNPCKHBW:
        case ZYDIS_MNEMONIC_VPUNPCKLWD:
        case ZYDIS_MNEMONIC_VPUNPCKHWD: return laneWise(imm);
        case ZYDIS_MNEMONIC_VPBLENDVB: return laneBlendv();

        // Data moves between lanes.
        case ZYDIS_MNEMONIC_VPMOVSXBW:
        case ZYDIS_MNEMONIC_VPMOVSXWD:
        case ZYDIS_MNEMONIC_VPMOVSXDQ:
        case ZYDIS_MNEMONIC_VPMOVZXBW:
        case ZYDIS_MNEMONIC_VPMOVZXWD:
        case ZYDIS_MNEMONIC_VPMOVZXDQ: return widen(8);
        case ZYDIS_MNEMONIC_VPMOVSXBD:
        case ZYDIS_MNEMONIC_VPMOVSXWQ:
        case ZYDIS_MNEMONIC_VPMOVZXBD:
        case ZYDIS_MNEMONIC_VPMOVZXWQ: return widen(4);
        case ZYDIS_MNEMONIC_VPMOVSXBQ:
        case ZYDIS_MNEMONIC_VPMOVZXBQ: return widen(2);
        case ZYDIS_MNEMONIC_VPBROADCASTB: return broadcast(1);
        case ZYDIS_MNEMONIC_VPBROADCASTW: return broadcast(2);
        case ZYDIS_MNEMONIC_VPBROADCASTD:
        case ZYDIS_MNEMONIC_VBROADCASTSS: return broadcast(4);
        case ZYDIS_MNEMONIC_VPBROADCASTQ:
        case ZYDIS_MNEMONIC_VBROADCASTSD: return broadcast(8);
        case ZYDIS_MNEMONIC_VPERMQ:
        case ZYDIS_MNEMONIC_VPERMPD: return permute64();
        case ZYDIS_MNEMONIC_VPERMD:
        case ZYDIS_MNEMONIC_VPERMPS: return permute32();
        case ZYDIS_MNEMONIC_VPMOVMSKB: return moveMask();
        case ZYDIS_MNEMONIC_VMOVNTDQA: return streamLoad();

        case ZYDIS_MNEMONIC_VPSLLVD: return variableShift(0xF2);
        case ZYDIS_MNEMONIC_VPSLLVQ: return variableShift(0xF3);
        case ZYDIS_MNEMONIC_VPSRLVD: return variableShift(0xD2);
        case ZYDIS_MNEMONIC_VPSRLVQ: return variableShift(0xD3);
        case ZYDIS_MNEMONIC_VPSRAVD: return variableShift(0xE2);

        case ZYDIS_MNEMONIC_VGATHERDPS:
        case ZYDIS_MNEMONIC_VPGATHERDD: return gather(false, false);
        case ZYDIS_MNEMONIC_VGATHERDPD:
        case ZYDIS_MNEMONIC_VPGATHERDQ: return gather(false, true);
        case ZYDIS_MNEMONIC_VGATHERQPS:
        case ZYDIS_MNEMONIC_VPGATHERQD: return gather(true, false);
        case ZYDIS_MNEMONIC_VGATHERQPD:
        case ZYDIS_MNEMONIC_VPGATHERQQ: return gather(true, true);

        case ZYDIS_MNEMONIC_VCVTPH2PS: return halfToFloat();
        case ZYDIS_MNEMONIC_VCVTPS2PH: return floatToHalf();

        // General purpose registers.
        case ZYDIS_MNEMONIC_SHLX: return shiftX(4);
        case ZYDIS_MNEMONIC_SHRX: return shiftX(5);
        case ZYDIS_MNEMONIC_SARX: return shiftX(7);
        case ZYDIS_MNEMONIC_RORX: return rorx();
        case ZYDIS_MNEMONIC_ANDN: return andn();
        case ZYDIS_MNEMONIC_BLSI: return blsi();
        case ZYDIS_MNEMONIC_BLSR: return blsr();
        case ZYDIS_MNEMONIC_BLSMSK: return blsmsk();
        case ZYDIS_MNEMONIC_BZHI: return bzhi();
        case ZYDIS_MNEMONIC_TZCNT: return bitScan(false);
        case ZYDIS_MNEMONIC_LZCNT: return bitScan(true);
        case ZYDIS_MNEMONIC_MOVBE: return movbe();
        default: return false;
    }
}

}  // namespace

bool lower(Assembler& as, const Instruction& ins, RegMask liveOut, const Constants& k) {
    Lowering l(as, ins, liveOut, k);
    return l.run() && !as.failed();
}

}  // namespace patch
