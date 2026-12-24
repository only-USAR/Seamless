// Runs the translator on the game's executable without starting the game.
//
//     game_check <game.exe>              prints statistics
//     game_check <game.exe> --decoder    compares the results of SummaryCache with
//                                        fully decoded instructions, everywhere
//     game_check <game.exe> --stack      checks that Windows gets from any moved
//                                        instruction to the same caller as from the
//                                        original one
// Option: --cpu name    translate for another processor than Ivy Bridge (see common.h)
//
// The file is only read, never changed.

#include <windows.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <tuple>
#include <vector>

#include "common.h"
#include "stack_walk.h"
#include "translator.h"

using namespace patch;

namespace {

auto fields(const Summary& s) {
    return std::tie(s.use, s.def, s.flow, s.length, s.ripField, s.branchField, s.condition, s.missing, s.avx512, s.privileged, s.barrier,
                    s.switchJump);
}

int checkDecoder(const PeImage& image, const CpuFeatures& cpu) {
    static Instruction ins;
    const InstructionDecoder decoder;
    SummaryCache cache(cpu);
    uint64_t total = 0, wrong = 0;
    for (uint32_t f = 0; f < image.functionCount; ++f) {
        const uint8_t* p = image.base + image.functions[f].BeginAddress;
        const uint8_t* const end = image.base + image.functions[f].EndAddress;
        while (p < end) {
            const bool valid = decoder.decode(p, end, ins);
            const Summary* s = cache.find(p, end);
            ++total;
            if (valid != (s != nullptr) || (valid && fields(*s) != fields(summarize(ins, cpu)))) {
                if (++wrong <= 10) std::printf("different result at %x\n", uint32_t(p - image.base));
            }
            p += valid ? ins.info.length : 1;
        }
    }
    std::printf("%llu instructions compared, %llu different\n", static_cast<unsigned long long>(total), static_cast<unsigned long long>(wrong));
    return wrong ? 1 : 0;
}

// Undoes one stack frame like Windows does when it looks for exception handlers.
bool unwind(uint64_t pc, CONTEXT& context) {
    DWORD64 base = 0, frame = 0;
    void* handlerData = nullptr;
    context.Rip = pc;
    RUNTIME_FUNCTION* function = RtlLookupFunctionEntry(pc, &base, nullptr);
    if (!function) return false;
    RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, pc, function, &context, &handlerData, &frame, nullptr);
    context.Dr0 = frame;  // compared together with the registers
    return true;
}

int checkStack(const PeImage& image, CodePool& pool, const Translator& translator) {
    // The executable is not loaded as a program here, so its table has to be registered.
    if (!RtlAddFunctionTable(const_cast<RUNTIME_FUNCTION*>(image.functions), image.functionCount, uint64_t(image.base)) ||
        !describeMovedCode(image, pool, translator.movedCode())) {
        std::puts("cannot register the function tables");
        return 1;
    }
    constexpr size_t kStack = 64u << 20;
    auto* stack = static_cast<uint64_t*>(VirtualAlloc(nullptr, kStack, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!stack) return 2;
    for (size_t i = 0; i < kStack / 8; ++i) stack[i] = 0x1000000000 + i;  // every value tells where it was
    static CONTEXT start, a, b;
    auto* registers = &start.Rax;
    for (int i = 0; i < 16; ++i) registers[i] = uint64_t(stack) + kStack / 4 + uint64_t(i) * 0x1000;
    size_t frames = 0, leaves = 0, wrong = 0;
    for (const Location& site : translator.translations()) {
        a = b = start;
        const bool known = unwind(uint64_t(image.base) + site.rva, a), knownMoved = unwind(uint64_t(pool.begin()) + site.offset, b);
        if (!known && !knownMoved) { ++leaves; continue; }
        ++frames;
        if (known == knownMoved && a.Rip == b.Rip && a.Dr0 == b.Dr0 && std::memcmp(&a.Rax, &b.Rax, 16 * 8) == 0 &&
            std::memcmp(&a.Xmm0, &b.Xmm0, 16 * sizeof a.Xmm0) == 0) continue;
        if (++wrong <= 10) std::printf("different caller at %x\n", site.rva);
    }
    std::printf("%zu moved instructions lead to the same caller, %zu to another one; %zu in functions without a stack frame\n", frames - wrong, wrong, leaves);
    return wrong ? 1 : 0;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    CpuFeatures cpu = cpuNamed(L"ivybridge");
    bool decoderCheck = false, stackCheck = false, valid = argc >= 2;
    for (int i = 2; i < argc; ++i) {
        const std::wstring option = argv[i];
        if (option == L"--cpu" && i + 1 < argc) cpu = cpuNamed(argv[++i]);
        else if (option == L"--decoder") decoderCheck = true;
        else if (option == L"--stack") stackCheck = true;
        else valid = false;
    }
    if (!valid) {
        std::puts("usage: game_check <game.exe> [--cpu <name>] [--decoder | --stack]");
        return 2;
    }

    uint8_t* base = loadImage(argv[1]);
    PeImage image;
    if (!base || !PeImage::open(base, image)) {
        std::puts("cannot load the executable");
        return 2;
    }

    if (decoderCheck) return checkDecoder(image, cpu);

    CodePool pool;
    if (!pool.reserve(image.base, image.size, 256u << 20)) {
        std::puts("cannot reserve memory");
        return 2;
    }
    const auto started = std::chrono::steady_clock::now();
    Translator translator(image, cpu, pool);
    uint64_t instructions = 0, moved = 0;
    translator.observer = [&](const CodeUnit& unit) {
        instructions += unit.insns.size();
        for (const Region& r : unit.regions) moved += r.last - r.first + 1;
    };
    if (!translator.run()) {
        std::puts("translation failed");
        return 1;
    }
    if (stackCheck) return checkStack(image, pool, translator);
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();

    const Statistics& s = translator.statistics();
    std::printf("time                 %.2f s\n", seconds);
    std::printf("functions            %u (%llu instructions)\n", s.functions, static_cast<unsigned long long>(instructions));
    std::printf("missing instructions %u\n", s.sites);
    std::printf("  replaced in place  %u\n", s.inPlace);
    std::printf("  moved              %u in %u regions (%llu instructions)\n", s.moved, s.regions, static_cast<unsigned long long>(moved));
    std::printf("  left to handler    %u\n", s.leftToHandler);
    std::printf("  unsupported        %u\n", s.unsupported);
    std::printf("skipped functions    %u\n", s.skipped);
    std::printf("code pool            %.1f MB\n", double(pool.used()) / 1048576);
    return 0;
}
