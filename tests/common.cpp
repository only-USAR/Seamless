#include "common.h"

#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "fragment.h"
#include "pe_image.h"

using namespace patch;

uint8_t* loadImage(const wchar_t* path) {
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return nullptr;
    HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    const auto* raw = mapping ? static_cast<const uint8_t*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0)) : nullptr;
    if (!raw) return nullptr;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(raw + reinterpret_cast<const IMAGE_DOS_HEADER*>(raw)->e_lfanew);

    // A fixed address makes different runs comparable.
    void* const kAddress = reinterpret_cast<void*>(0x2A5D00000000);
    auto* image = static_cast<uint8_t*>(VirtualAlloc(kAddress, nt->OptionalHeader.SizeOfImage, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!image) return nullptr;
    std::memcpy(image, raw, nt->OptionalHeader.SizeOfHeaders);
    const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        const DWORD size = section[i].SizeOfRawData < section[i].Misc.VirtualSize ? section[i].SizeOfRawData : section[i].Misc.VirtualSize;
        std::memcpy(image + section[i].VirtualAddress, raw + section[i].PointerToRawData, size);
    }
    PeImage view;
    if (PeImage::open(image, view)) {
        const uint64_t delta = uint64_t(image) - nt->OptionalHeader.ImageBase;
        view.forEachPointer([&](uint32_t rva) { *reinterpret_cast<uint64_t*>(image + rva) += delta; });
    }
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        DWORD old;
        if (!(section[i].Characteristics & IMAGE_SCN_MEM_WRITE))
            VirtualProtect(image + section[i].VirtualAddress, section[i].Misc.VirtualSize, PAGE_READONLY, &old);
    }
    UnmapViewOfFile(raw);
    CloseHandle(mapping);
    CloseHandle(file);
    return image;
}

CpuFeatures cpuNamed(const std::wstring& name) {
    CpuFeatures cpu;
    cpu.avx = true;
    cpu.f16c = name == L"ivybridge" || name == L"piledriver";
    cpu.lzcnt = name == L"bulldozer" || name == L"piledriver";
    cpu.fma = cpu.bmi1 = name == L"piledriver";
    if (!cpu.f16c && !cpu.lzcnt && name != L"sandybridge") {
        std::puts("unknown processor");
        std::exit(2);
    }
    return cpu;
}

std::string disassemble(const uint8_t* code, size_t size, size_t maxLines) {
    static InstructionDecoder decoder;
    static ZydisFormatter formatter;
    static bool ready = false;
    if (!ready) {
        ZydisFormatterInit(&formatter, ZYDIS_FORMATTER_STYLE_INTEL);
        ready = true;
    }
    std::string text;
    const uint8_t* end = code + size;
    Instruction ins;
    for (size_t line = 0; code < end && decoder.decode(code, end, ins); ++line) {
        if (line == maxLines) return text + "      ...\n";
        char buffer[160];
        ZydisFormatterFormatInstruction(&formatter, &ins.info, ins.operands, ins.info.operand_count_visible, buffer, sizeof buffer,
                                        ZyanU64(code), nullptr);
        text += "      ";
        text += buffer;
        text += '\n';
        code += ins.info.length;
    }
    return text;
}

int emitExit(uint8_t* p) {
    const uint8_t jump[] = {0xFF, 0x25, 0, 0, 0, 0};  // jmp [rip+0]
    std::memcpy(p, jump, sizeof jump);
    const auto target = reinterpret_cast<uint64_t>(&fragmentExit);
    std::memcpy(p + sizeof jump, &target, 8);
    return sizeof jump + 8;
}
