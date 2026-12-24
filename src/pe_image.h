// Read-only view of a loaded executable: code section, function table,
// relocations and imports.
#pragma once

#include <windows.h>

#include <cstdint>

namespace patch {

// Describes how to undo what the beginning of a function did to the stack.
struct UnwindInfo {
    uint8_t versionAndFlags;
    uint8_t prologSize;
    uint8_t codeCount;
    uint8_t frameRegister;
    // Followed by 16-bit codes, then a handler address or a chained entry.

    int version() const { return versionAndFlags & 7; }
    int flags() const { return versionAndFlags >> 3; }
    size_t codesEnd() const { return 4 + 2 * size_t((codeCount + 1) & ~1); }
    const uint8_t* extra() const { return &versionAndFlags + codesEnd(); }
};

class PeImage {
public:
    // `base` points to an image that is laid out as in memory.
    static bool open(uint8_t* base, PeImage& out);

    uint8_t* base = nullptr;
    uint32_t size = 0;
    uint32_t textBegin = 0, textEnd = 0;  // RVAs of the ".text" section

    // The .pdata table, sorted by address. Every function that is not a leaf has
    // at least one entry.
    const RUNTIME_FUNCTION* functions = nullptr;
    uint32_t functionCount = 0;

    bool inText(uint32_t rva) const { return rva >= textBegin && rva < textEnd; }
    template <class T> const T& at(uint32_t rva) const { return *reinterpret_cast<const T*>(base + rva); }

    // Index of the function table entry that contains `rva`, or -1.
    int findFunction(uint32_t rva) const;
    // True when the entry continues the function described by the entry before it.
    bool isContinuation(int index) const;
    // Size of the code that sets up the stack frame.
    uint32_t prologSize(int index) const {
        const uint32_t info = functions[index].UnwindInfoAddress;
        return info & 1 ? 0 : at<UnwindInfo>(info).prologSize;
    }
    // True when the function may resume in the middle of its code after an
    // exception (try/catch, __try/__except).
    bool hasExceptionHandler(int index) const;

    // Calls `visit(rva)` for the location of every absolute 64-bit pointer.
    template <class Visit> void forEachPointer(Visit&& visit) const {
        const uint8_t* p = base + relocBegin_;
        const uint8_t* end = p + relocSize_;
        while (p + sizeof(IMAGE_BASE_RELOCATION) <= end) {
            const auto* block = reinterpret_cast<const IMAGE_BASE_RELOCATION*>(p);
            if (block->SizeOfBlock < sizeof *block || p + block->SizeOfBlock > end) break;
            const auto* entry = reinterpret_cast<const uint16_t*>(block + 1);
            const size_t count = (block->SizeOfBlock - sizeof *block) / 2;
            for (size_t i = 0; i < count; ++i)
                if (entry[i] >> 12 == IMAGE_REL_BASED_DIR64) visit(block->VirtualAddress + (entry[i] & 0xFFFu));
            p += block->SizeOfBlock;
        }
    }

    // The slot through which the image calls an imported function, or nullptr.
    void** findImport(const char* dll, const char* name) const;

private:
    uint32_t relocBegin_ = 0, relocSize_ = 0;
    uint32_t importBegin_ = 0;
};

}  // namespace patch
