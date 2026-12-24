// Which of the instruction sets that the game was compiled for does this CPU have?
#pragma once

namespace patch {

struct CpuFeatures {
    bool avx = false;    // including operating system support for YMM registers
    bool avx2 = false;
    bool fma = false;
    bool bmi1 = false;
    bool bmi2 = false;
    bool lzcnt = false;
    bool movbe = false;
    bool f16c = false;

    // Everything an "AVX2" build of Unreal Engine takes for granted.
    bool complete() const { return avx && avx2 && fma && bmi1 && bmi2 && lzcnt && movbe && f16c; }

    static CpuFeatures detect();
};

}  // namespace patch
