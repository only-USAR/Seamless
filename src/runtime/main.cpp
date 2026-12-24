// Entry point of the patch. Windows loads this file as "version.dll" together with
// the game, before any code of the game runs.

#include <windows.h>

#include <cstring>

#include "cpu.h"
#include "fault_handler.h"
#include "log.h"
#include "message_filter.h"
#include "pe_image.h"
#include "stack_walk.h"
#include "translator.h"

namespace patch {
namespace {

constexpr size_t kPoolSize = 128u << 20;  // address space, memory is only used as needed

bool applyPatches(const PeImage& image, const std::vector<Patch>& patches) {
    uint8_t* text = image.base + image.textBegin;
    const size_t size = image.textEnd - image.textBegin;
    DWORD old;
    if (!VirtualProtect(text, size, PAGE_READWRITE, &old)) return false;
    for (const Patch& p : patches) std::memcpy(image.base + p.rva, p.bytes, p.size);
    if (!VirtualProtect(text, size, old, &old)) return false;
    return FlushInstructionCache(GetCurrentProcess(), text, size) != 0;
}

void translateProgram(const PeImage& image, const CpuFeatures& cpu) {
    const ULONGLONG started = GetTickCount64();
    // Used until the process ends, therefore never destroyed.
    auto* data = new FaultHandlerData;
    data->image = image;
    data->cpu = cpu;
    if (!data->pool.reserve(image.base, image.size, kPoolSize)) {
        log("cannot reserve memory near the program");
        return;
    }
    Translator translator(data->image, cpu, data->pool);
    if (!translator.run()) {
        log("translation failed: not enough memory");
        return;
    }
    const Statistics& s = translator.statistics();
    log("%u instructions in %u functions need a replacement", s.sites, s.functions);
    if (s.sites) {
        data->translations = translator.translations();
        data->constants = &translator.constants();
        const double megabytes = double(data->pool.used()) / 1048576;
        if (!describeMovedCode(image, data->pool, translator.movedCode())) log("no stack traces from moved code");
        if (!data->pool.seal() || !installFaultHandler(data) || !applyPatches(image, translator.patches())) {
            log("cannot change the program in memory (error %lu)", GetLastError());
            return;
        }
        log("  %u replaced in place, %u moved (%u blocks, %.1f MB)", s.inPlace, s.moved, s.regions, megabytes);
        log("  %u handled when reached, %u without a translation, %u functions skipped", s.leftToHandler, s.unsupported, s.skipped);
    }
    log("done after %.1f s", double(GetTickCount64() - started) / 1000);
}

void start(HMODULE module) {
    const CpuFeatures cpu = CpuFeatures::detect();
    if (cpu.complete()) return;  // nothing to do on this computer

    openLog(module);
    log("Seamless " PATCH_VERSION);
    log("missing CPU features:%s%s%s%s%s%s%s%s", cpu.avx ? "" : " AVX", cpu.avx2 ? "" : " AVX2", cpu.fma ? "" : " FMA3",
        cpu.bmi1 ? "" : " BMI1", cpu.bmi2 ? "" : " BMI2", cpu.lzcnt ? "" : " LZCNT", cpu.movbe ? "" : " MOVBE", cpu.f16c ? "" : " F16C");
    if (!cpu.avx) {
        log("this patch needs a CPU with AVX (2011 or newer)");
        return;
    }
    PeImage image;
    if (!PeImage::open(reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr)), image)) {
        log("unknown program format");
        return;
    }
    if (installMessageFilter(image)) log("watching for the launcher's AVX2 warning");
    translateProgram(image, cpu);
}

}  // namespace
}  // namespace patch

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) patch::start(module);
    return TRUE;
}
