// Translation of a single AVX2 / FMA3 / BMI / LZCNT / MOVBE / F16C instruction
// into an equivalent sequence that only needs AVX1 and SSE4.2.
#pragma once

#include "assembler.h"
#include "decoder.h"

namespace patch {

// Constants referenced by translated code. Lives next to that code so that it can
// be reached with RIP-relative addressing.
struct alignas(32) Constants {
    uint32_t signPs[8];
    uint64_t signPd[4];
    uint32_t signSs[4];    // sign of the lowest element only
    uint64_t signSd[2];
    uint32_t int4[8];
    float half[8];

    // Half <-> single precision conversion.
    uint32_t halfAbs[4];
    uint32_t halfBias[4];
    uint32_t halfMaxDenormal[4];
    uint32_t halfMaxFinite[4];
    uint32_t halfInf[4];
    uint32_t halfNan[4];
    uint32_t quietBit[4];
    float denormalScale[4];
    uint32_t floatAbs[4];
    uint32_t floatInf[4];
    uint32_t floatMinNormalHalf[4];
    uint32_t floatRoundBias[4];
    uint32_t floatMaxHalf[4];

    void init();
};

// Emits the translation of `ins`. `liveOut` lists everything that may still be
// read afterwards; all of it is preserved. Returns false (output undefined) when
// the instruction is not supported.
bool lower(Assembler& as, const Instruction& ins, RegMask liveOut, const Constants& k);

}  // namespace patch
