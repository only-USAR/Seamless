#include "cpu.h"

#include <immintrin.h>
#include <intrin.h>

namespace patch {

CpuFeatures CpuFeatures::detect() {
    CpuFeatures f;
    int r[4];
    __cpuid(r, 0);
    const int maxLeaf = r[0];
    if (maxLeaf < 1) return f;

    __cpuid(r, 1);
    const int ecx1 = r[2];
    const bool osxsave = ecx1 >> 27 & 1;
    const bool ymmState = osxsave && (_xgetbv(0) & 6) == 6;
    f.avx = ymmState && (ecx1 >> 28 & 1);
    f.fma = f.avx && (ecx1 >> 12 & 1);
    f.f16c = f.avx && (ecx1 >> 29 & 1);
    f.movbe = ecx1 >> 22 & 1;

    if (maxLeaf >= 7) {
        __cpuidex(r, 7, 0);
        f.bmi1 = r[1] >> 3 & 1;
        f.avx2 = f.avx && (r[1] >> 5 & 1);
        f.bmi2 = r[1] >> 8 & 1;
    }

    __cpuid(r, int(0x80000000));
    if (unsigned(r[0]) >= 0x80000001u) {
        __cpuid(r, int(0x80000001));
        f.lzcnt = r[2] >> 5 & 1;
    }
    return f;
}

}  // namespace patch
