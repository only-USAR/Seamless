// A small program that is compiled for AVX2 like the game and imports version.dll.
// With the patch next to it, it has to run on an old CPU and print the same as on a
// new one (or under the SDE emulator without the patch).
//
// Besides arithmetic it checks what the patch must not break: exceptions, stack
// traces and threads.

#include <windows.h>
#include <immintrin.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <thread>
#include <vector>

#pragma comment(lib, "version.lib")

#define KEEP __declspec(noinline)

namespace {

uint64_t hash = 0xCBF29CE484222325ull;
void add(const void* data, size_t n) {
    for (size_t i = 0; i < n; ++i) hash = (hash ^ static_cast<const uint8_t*>(data)[i]) * 0x100000001B3ull;
}
void report(const char* name) {
    std::printf("%-12s %016llx\n", name, static_cast<unsigned long long>(hash));
    hash = 0xCBF29CE484222325ull;
}

struct Matrix { double m[4][4]; };

KEEP void multiply(Matrix& out, const Matrix& a, const Matrix& b) {
    for (int i = 0; i < 4; ++i) {
        __m256d row = _mm256_mul_pd(_mm256_broadcast_sd(&a.m[i][0]), _mm256_loadu_pd(b.m[0]));
        for (int k = 1; k < 4; ++k) row = _mm256_fmadd_pd(_mm256_broadcast_sd(&a.m[i][k]), _mm256_loadu_pd(b.m[k]), row);
        _mm256_storeu_pd(out.m[i], row);
    }
}

// Leaf functions: no entry in the function table.
KEEP double leafMadd(double a, double b, double c) { return _mm_cvtsd_f64(_mm_fmadd_sd(_mm_set_sd(a), _mm_set_sd(b), _mm_set_sd(c))); }
KEEP uint32_t leafShift(uint32_t v, uint32_t n) { return v << n | v >> (32 - n); }
KEEP uint64_t leafBits(uint64_t v) { return (v & (0 - v)) ^ _tzcnt_u64(v) ^ _lzcnt_u64(v) << 8 ^ (v & (v - 1)); }
KEEP double leafSwitch(int what, double a, double b) {
    switch (what) {
        case 0: return a + b;
        case 1: return leafMadd(a, b, 1.0);
        case 2: return a * b * b + a;
        case 3: return b;
        case 4: return a * a * b - b;
        case 5: return -a;
        case 6: return b * b + a * a;
        default: return 0.5;
    }
}

KEEP void integers(std::vector<int32_t>& v, int count) {
    for (size_t i = 0; i < v.size(); ++i) v[i] = (v[i] << (count & 7)) ^ (v[i] >> 3) ^ int32_t(i * 7);
    const __m256i order = _mm256_setr_epi32(7, 2, 5, 0, 3, 6, 1, 4);
    for (size_t i = 0; i + 8 <= v.size(); i += 8) {
        __m256i x = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(&v[i]));
        x = _mm256_permutevar8x32_epi32(x, order);
        x = _mm256_add_epi32(x, _mm256_sllv_epi32(x, order));
        x = _mm256_shuffle_epi8(x, _mm256_set1_epi64x(0x0405060700010203));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(&v[i]), x);
    }
}

volatile double sink;
int depth;

KEEP void checkTrace(int expected) {
    void* frames[32];
    const int n = CaptureStackBackTrace(0, 32, frames, nullptr);
    // All frames have to be found, up to the start of the thread in ntdll.
    HMODULE last = nullptr;
    if (n > 0) GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, LPCWSTR(frames[n - 1]), &last);
    const bool complete = n > expected && last == GetModuleHandleW(L"ntdll.dll");
    if (!complete) std::printf("incomplete stack trace: %d frames\n", n);
}

// Multiply-adds directly before and after calls, registers that live across them.
KEEP double recurse(int n, double a, double b) {
    double c = _mm_cvtsd_f64(_mm_fmadd_sd(_mm_set_sd(a), _mm_set_sd(b), _mm_set_sd(double(n))));
    if (n == 0) {
        checkTrace(depth);
        if (b == 0.5) throw std::runtime_error("expected");
        return c;
    }
    const double d = recurse(n - 1, b, a);
    c = _mm_cvtsd_f64(_mm_fmadd_sd(_mm_set_sd(d), _mm_set_sd(0.5), _mm_set_sd(c)));
    sink = c;
    return c + d * a;
}

struct Guard {
    double& target;
    double value;
    ~Guard() { target = target * 0.5 + value; }
};

KEEP double tryCatch(double a, double b) {
    double total = a;
    for (int i = 0; i < 4; ++i) {
        try {
            Guard guard{total, double(i)};
            total = total * b + a;
            total += recurse(i, a, b);
        } catch (const std::runtime_error&) {
            total = total * 2 + b;
        }
    }
    return total;
}

KEEP int structured(const int* p, double a, double b) {
    int result = 0;
    double c = a * b;
    __try {
        c = c * a + b;
        result = *p;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        result = int(c * 4) + 1;
    }
    return result;
}

// A crash in the middle of a calculation, caught by the caller of the caller.
// Windows has to find its way through a function with saved registers and with
// old return addresses in its uninitialised stack memory.
KEEP double crash(const double* p, double a, double b, int n) {
    volatile uint64_t unused[40];
    unused[n & 7] = uint64_t(n);
    double c = leafMadd(a, b, 1.0), d = leafMadd(b, a, 2.0), e = leafMadd(a, a, 3.0);
    for (int i = 0; i < n; ++i) {
        c = _mm_cvtsd_f64(_mm_fmadd_sd(_mm_set_sd(c), _mm_set_sd(0.5), _mm_set_sd(d)));
        d = _mm_cvtsd_f64(_mm_fmadd_sd(_mm_set_sd(e), _mm_set_sd(0.25), _mm_load_sd(p + i)));
        e = leafMadd(c, 0.5, d);
    }
    return c + d + e + double(unused[n & 7]);
}

int framesBetween;
const void* expectedCaller;

LONG inspect(const EXCEPTION_POINTERS* info) {
    CONTEXT context = *info->ContextRecord;
    for (framesBetween = 0; framesBetween < 20 && context.Rip; ++framesBetween) {
        DWORD64 base = 0, frame = 0;
        void* handlerData = nullptr;
        RUNTIME_FUNCTION* function = RtlLookupFunctionEntry(context.Rip, &base, nullptr);
        if (!function) break;
        if (framesBetween && reinterpret_cast<const void*>(base + function->BeginAddress) == expectedCaller) return EXCEPTION_EXECUTE_HANDLER;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, context.Rip, function, &context, &handlerData, &frame, nullptr);
    }
    framesBetween = -1;
    return EXCEPTION_EXECUTE_HANDLER;
}

KEEP double callCrash(const double* p, double a, double b, int n) { return crash(p, a, b, n) * 2 + b; }

KEEP double crashes(int count) {
    static const double numbers[4] = {1, 2, 3, 4};
    double total = 0;
    for (int i = 0; i < count; ++i) {
        const double before = total;
        __try {
            total += callCrash(i % 3 ? numbers : nullptr, i, 0.25, i % 4);
        } __except (inspect(GetExceptionInformation())) {
            total = before * 0.5 + framesBetween;
        }
    }
    return total;
}

void work(int seed, uint64_t* result) {
    Matrix a, b, c;
    for (int i = 0; i < 16; ++i) {
        a.m[i / 4][i % 4] = double((i * seed) % 17 - 8) * 0.25;
        b.m[i / 4][i % 4] = double((i + seed) % 13 - 6) * 0.5;
    }
    for (int i = 0; i < 2000; ++i) {
        multiply(c, a, b);
        // Multiples of 1/4 have exact products, so fused and separate rounding agree.
        for (int k = 0; k < 16; ++k) a.m[k / 4][k % 4] = std::floor(std::fmod(c.m[k / 4][k % 4], 8.0) * 4) / 4;
    }
    uint64_t h = 1469598103934665603ull;
    for (int k = 0; k < 16; ++k) {
        uint64_t bits;
        memcpy(&bits, &a.m[k / 4][k % 4], 8);
        h = (h ^ bits) * 0x100000001B3ull;
    }
    *result = h;
}

}  // namespace

int main() {
    std::printf("version.dll  %lu\n", GetFileVersionInfoSizeW(L"C:\\Windows\\System32\\kernel32.dll", nullptr) ? 1ul : 0ul);

    uint64_t r = 0;
    work(3, &r);
    add(&r, 8);
    report("matrix");

    for (int i = 0; i < 200; ++i) {
        const double d = leafSwitch(i % 9, i * 0.25, 3 - i * 0.5) + leafMadd(i, 0.5, 2);
        const uint64_t v = leafBits(uint64_t(i) * 0x123456789ull) + leafShift(uint32_t(i) * 77, uint32_t(i % 31 + 1));
        add(&d, 8);
        add(&v, 8);
    }
    const uint64_t zero = leafBits(0);
    add(&zero, 8);
    report("leaf");

    std::vector<int32_t> numbers(1003);
    for (size_t i = 0; i < numbers.size(); ++i) numbers[i] = int32_t(i * i * 31);
    for (int i = 0; i < 20; ++i) integers(numbers, i);
    add(numbers.data(), numbers.size() * 4);
    report("integers");

    for (depth = 1; depth < 9; ++depth) {
        const double d = recurse(depth, 0.25, 1.5);
        add(&d, 8);
    }
    report("calls");

    depth = 0;
    const double caught = tryCatch(1.5, 0.5) + tryCatch(0.5, 1.25);
    add(&caught, 8);
    report("exceptions");

    const int value = 41;
    const int s = structured(&value, 1.5, 2.5) + structured(nullptr, 1.5, 2.5);
    add(&s, 4);
    report("structured");

    // The table entry of callCrash() tells where this function starts.
    DWORD64 base = 0;
    if (const RUNTIME_FUNCTION* f = RtlLookupFunctionEntry(DWORD64(&callCrash), &base, nullptr))
        expectedCaller = reinterpret_cast<const void*>(base + f->BeginAddress);
    const double survived = crashes(40);
    std::printf("frames from a crash to its caller: %d\n", framesBetween);
    add(&survived, 8);
    report("crashes");

    std::vector<std::thread> threads;
    std::vector<uint64_t> results(8);
    for (int i = 0; i < 8; ++i) threads.emplace_back(work, i + 1, &results[size_t(i)]);
    for (std::thread& t : threads) t.join();
    add(results.data(), results.size() * 8);
    report("threads");
    return 0;
}
