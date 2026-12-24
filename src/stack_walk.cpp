#include "stack_walk.h"

#include <cstring>
#include <unordered_map>

namespace patch {
namespace {

// The steps at the beginning of a function, as Windows describes them.
enum UnwindOperation {
    PushRegister, AllocateLarge, AllocateSmall, SetFrameRegister, SaveRegister, SaveRegisterFar, SaveXmm = 8, SaveXmmFar, PushMachineFrame
};

int operationOf(uint16_t code) { return code >> 8 & 15; }

// Number of 16-bit units that describe the operation, 0 if it is unknown.
int unitsOf(uint16_t code) {
    switch (operationOf(code)) {
        case PushRegister:
        case AllocateSmall:
        case SetFrameRegister:
        case PushMachineFrame: return 1;
        case SaveRegister:
        case SaveXmm: return 2;
        case SaveRegisterFar:
        case SaveXmmFar: return 3;
        case AllocateLarge: return code >> 12 ? 3 : 2;
        default: return 0;
    }
}

// All addresses in the tables count from the beginning of the pool.
class TableWriter {
public:
    TableWriter(const PeImage& image, CodePool& pool) : image_(image), pool_(pool) {}

    bool write(const std::vector<Location>& movedCode) {
        const uint32_t codeEnd = uint32_t(pool_.used());
        std::vector<RUNTIME_FUNCTION> table;
        for (size_t i = 0; i < movedCode.size(); ++i) {
            const int index = image_.findFunction(movedCode[i].rva);
            if (index < 0) continue;  // functions without a stack frame need no information
            const RUNTIME_FUNCTION& function = image_.functions[index];
            RUNTIME_FUNCTION entry;
            entry.BeginAddress = movedCode[i].offset;
            entry.EndAddress = i + 1 < movedCode.size() ? movedCode[i + 1].offset : codeEnd;
            entry.UnwindInfoAddress = copy(function.UnwindInfoAddress, movedCode[i].rva - function.BeginAddress);
            if (!entry.UnwindInfoAddress) return false;
            if (!table.empty() && table.back().EndAddress == entry.BeginAddress && table.back().UnwindInfoAddress == entry.UnwindInfoAddress)
                table.back().EndAddress = entry.EndAddress;
            else
                table.push_back(entry);
        }
        if (table.empty()) return true;
        const uint32_t position = append(table.data(), table.size() * sizeof table[0]);
        return position && RtlAddFunctionTable(reinterpret_cast<RUNTIME_FUNCTION*>(pool_.begin() + position), DWORD(table.size()),
                                               uint64_t(pool_.begin()));
    }

private:
    uint32_t append(const void* data, size_t bytes) {
        pool_.align(4);
        if (!pool_.ensure(bytes)) return 0;
        const uint32_t position = uint32_t(pool_.used());
        std::memcpy(pool_.cursor(), data, bytes);
        pool_.advance(pool_.cursor() + bytes);
        return position;
    }

    // Copies the unwind information at `rva` for code that is `distance` bytes
    // behind the start of the function. The copy only has the steps that have been
    // executed there. Returns 0 if that is not possible.
    uint32_t copy(uint32_t rva, uint32_t distance) {
        if (rva & 3) return 0;
        const UnwindInfo& info = image_.at<UnwindInfo>(rva);
        if (info.version() != 1) return 0;
        const auto* codes = reinterpret_cast<const uint16_t*>(&info + 1);  // the last step comes first
        bool hasFrameRegister = info.frameRegister != 0;
        int first = 0;
        while (first < info.codeCount && (codes[first] & 0xFFu) > distance) {
            if (operationOf(codes[first]) == SetFrameRegister) hasFrameRegister = false;
            const int units = unitsOf(codes[first]);
            if (!units) return 0;
            first += units;
        }
        uint32_t& known = copies_[uint64_t(rva) << 8 | uint32_t(first)];
        if (known) return known;

        uint8_t buffer[sizeof info + 256 * sizeof(uint16_t) + sizeof(RUNTIME_FUNCTION)] = {};
        auto& result = *reinterpret_cast<UnwindInfo*>(buffer);
        auto* resultCodes = reinterpret_cast<uint16_t*>(&result + 1);
        const bool chained = (info.flags() & UNW_FLAG_CHAININFO) != 0;
        // Exception handlers compare addresses with tables of the original code, so
        // they cannot be used here.
        result.versionAndFlags = uint8_t(1 | (chained ? UNW_FLAG_CHAININFO << 3 : 0));
        result.codeCount = uint8_t(info.codeCount - first);
        result.frameRegister = hasFrameRegister ? info.frameRegister : 0;
        for (int i = first; i < info.codeCount;) {
            const int units = unitsOf(codes[i]);
            if (!units || i + units > info.codeCount) return 0;
            for (int k = 0; k < units; ++k) resultCodes[i - first + k] = codes[i + k];
            resultCodes[i - first] &= 0xFF00;  // done before the moved code starts
            i += units;
        }
        size_t bytes = result.codesEnd();
        if (chained) {
            RUNTIME_FUNCTION parent;
            std::memcpy(&parent, info.extra(), sizeof parent);
            const uint32_t toImage = uint32_t(image_.base - pool_.begin());
            parent.BeginAddress += toImage;
            parent.EndAddress += toImage;
            parent.UnwindInfoAddress = copy(parent.UnwindInfoAddress, ~0u);
            if (!parent.UnwindInfoAddress) return 0;
            std::memcpy(buffer + bytes, &parent, sizeof parent);
            bytes += sizeof parent;
        }
        known = append(buffer, bytes);
        return known;
    }

    const PeImage& image_;
    CodePool& pool_;
    std::unordered_map<uint64_t, uint32_t> copies_;
};

}  // namespace

bool describeMovedCode(const PeImage& image, CodePool& pool, const std::vector<Location>& movedCode) {
    return TableWriter(image, pool).write(movedCode);
}

}  // namespace patch
