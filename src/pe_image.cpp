#include "pe_image.h"

#include <cstring>

namespace patch {
namespace {

// Is this __GSHandlerCheck? The compiler attaches it to functions with arrays on
// the stack. It verifies the stack cookie and never resumes the function, so such
// functions need no special care. Its code is the same in all recent compilers:
//     sub rsp,28h / mov r8,[r9+38h] / mov rcx,rdx / mov rdx,r9
//     call __GSHandlerCheckCommon / mov eax,1 / add rsp,28h / ret
bool isCookieCheck(const uint8_t* p) {
    static const uint8_t head[] = {0x48, 0x83, 0xEC, 0x28, 0x4D, 0x8B, 0x41, 0x38, 0x48, 0x8B, 0xCA, 0x49, 0x8B, 0xD1, 0xE8};
    static const uint8_t tail[] = {0xB8, 0x01, 0x00, 0x00, 0x00, 0x48, 0x83, 0xC4, 0x28, 0xC3};
    return std::memcmp(p, head, sizeof head) == 0 && std::memcmp(p + sizeof head + 4, tail, sizeof tail) == 0;
}

}  // namespace

bool PeImage::open(uint8_t* base, PeImage& out) {
    out = PeImage();
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return false;

    out.base = base;
    out.size = nt->OptionalHeader.SizeOfImage;
    const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        if (std::strncmp(reinterpret_cast<const char*>(section[i].Name), ".text", IMAGE_SIZEOF_SHORT_NAME) == 0) {
            out.textBegin = section[i].VirtualAddress;
            out.textEnd = out.textBegin + section[i].Misc.VirtualSize;
        }
    }
    if (!out.textBegin || out.textEnd > out.size) return false;

    const auto directory = [&](int index) { return nt->OptionalHeader.DataDirectory[index]; };
    const auto pdata = directory(IMAGE_DIRECTORY_ENTRY_EXCEPTION);
    out.functions = reinterpret_cast<const RUNTIME_FUNCTION*>(base + pdata.VirtualAddress);
    out.functionCount = pdata.VirtualAddress ? pdata.Size / sizeof(RUNTIME_FUNCTION) : 0;
    while (out.functionCount && !out.functions[out.functionCount - 1].BeginAddress) --out.functionCount;
    const auto reloc = directory(IMAGE_DIRECTORY_ENTRY_BASERELOC);
    out.relocBegin_ = reloc.VirtualAddress;
    out.relocSize_ = reloc.VirtualAddress ? reloc.Size : 0;
    out.importBegin_ = directory(IMAGE_DIRECTORY_ENTRY_IMPORT).VirtualAddress;
    return true;
}

int PeImage::findFunction(uint32_t rva) const {
    uint32_t low = 0, high = functionCount;
    while (low < high) {
        const uint32_t middle = (low + high) / 2;
        if (functions[middle].BeginAddress <= rva) low = middle + 1; else high = middle;
    }
    return low && rva < functions[low - 1].EndAddress ? int(low - 1) : -1;
}

bool PeImage::isContinuation(int index) const {
    if (index <= 0 || functions[index].BeginAddress != functions[index - 1].EndAddress) return false;
    if (functions[index].UnwindInfoAddress & 1) return false;
    return (at<UnwindInfo>(functions[index].UnwindInfoAddress).flags() & UNW_FLAG_CHAININFO) != 0;
}

bool PeImage::hasExceptionHandler(int index) const {
    const uint32_t info = functions[index].UnwindInfoAddress;
    if (info & 1) return true;
    const UnwindInfo& unwind = at<UnwindInfo>(info);
    if (unwind.flags() & UNW_FLAG_CHAININFO) return true;  // a detached part: assume the worst
    if (!(unwind.flags() & (UNW_FLAG_EHANDLER | UNW_FLAG_UHANDLER))) return false;
    uint32_t handler;
    std::memcpy(&handler, unwind.extra(), 4);
    return handler + 64 > size || !isCookieCheck(base + handler);
}

void** PeImage::findImport(const char* dll, const char* name) const {
    if (!importBegin_) return nullptr;
    for (auto* d = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + importBegin_); d->Name; ++d) {
        if (_stricmp(reinterpret_cast<const char*>(base + d->Name), dll) != 0 || !d->OriginalFirstThunk) continue;
        const auto* names = reinterpret_cast<const IMAGE_THUNK_DATA64*>(base + d->OriginalFirstThunk);
        auto* slots = reinterpret_cast<void**>(base + d->FirstThunk);
        for (size_t i = 0; names[i].u1.AddressOfData; ++i) {
            if (IMAGE_SNAP_BY_ORDINAL64(names[i].u1.Ordinal)) continue;
            const auto* import = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + names[i].u1.AddressOfData);
            if (std::strcmp(import->Name, name) == 0) return &slots[i];
        }
    }
    return nullptr;
}

}  // namespace patch
