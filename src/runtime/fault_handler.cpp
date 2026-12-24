#include "fault_handler.h"

#include <algorithm>
#include <atomic>

#include "log.h"

namespace patch {
namespace {

constexpr size_t kPage = 4096;
constexpr uint32_t kMaxLate = 1024;

// Translations made after the start, one memory page each.
struct Late {
    uint32_t rva;
    const uint8_t* code;
};

const FaultHandlerData* data;
CodePool latePool;
Late late[kMaxLate];
std::atomic<uint32_t> lateCount;
std::atomic<uint32_t> faults;
SRWLOCK lock = SRWLOCK_INIT;
InstructionDecoder decoder;

const uint8_t* findLate(uint32_t rva) {
    for (uint32_t i = lateCount.load(std::memory_order_acquire); i-- > 0;)
        if (late[i].rva == rva) return late[i].code;
    return nullptr;
}

// Translates a single instruction in code that was not recognised as such before.
const uint8_t* translateNow(uint32_t rva) {
    AcquireSRWLockExclusive(&lock);
    const uint8_t* result = findLate(rva);  // maybe another thread was faster
    static Instruction ins;
    const uint8_t* address = data->image.base + rva;
    if (!result && lateCount < kMaxLate && decoder.decode(address, data->image.base + data->image.textEnd, ins) &&
        isMissing(ins.info, data->cpu)) {
        uint8_t* page = latePool.begin() + size_t(lateCount) * kPage;
        DWORD old;
        if (VirtualAlloc(page, kPage, MEM_COMMIT, PAGE_READWRITE)) {
            Assembler as(page, page + kPage, page);
            const bool translated = lower(as, ins, AllRegs, *data->constants);
            as.jmp(ins.next());
            if (translated && !as.failed() && VirtualProtect(page, kPage, PAGE_EXECUTE_READ, &old)) {
                FlushInstructionCache(GetCurrentProcess(), page, kPage);
                const uint32_t index = lateCount;
                late[index] = {rva, page};
                lateCount.store(index + 1, std::memory_order_release);
                result = page;
                log("translated %s at %x when it was reached", ZydisMnemonicGetString(ins.info.mnemonic), rva);
            }
        }
    }
    ReleaseSRWLockExclusive(&lock);
    return result;
}

LONG CALLBACK onException(EXCEPTION_POINTERS* info) {
    if (info->ExceptionRecord->ExceptionCode != EXCEPTION_ILLEGAL_INSTRUCTION) return EXCEPTION_CONTINUE_SEARCH;
    const uint64_t offset = info->ContextRecord->Rip - uint64_t(data->image.base);
    if (offset >= data->image.size || !data->image.inText(uint32_t(offset))) return EXCEPTION_CONTINUE_SEARCH;
    const uint32_t rva = uint32_t(offset);

    const uint8_t* code = nullptr;
    const auto it = std::lower_bound(data->translations.begin(), data->translations.end(), rva,
                                     [](const Location& l, uint32_t v) { return l.rva < v; });
    if (it != data->translations.end() && it->rva == rva) code = data->pool.begin() + it->offset;
    if (!code) code = findLate(rva);
    if (!code) code = translateNow(rva);
    if (!code) {
        log("illegal instruction at %x cannot be translated", rva);
        return EXCEPTION_CONTINUE_SEARCH;
    }
    // Report the 1st, 2nd, 4th, 8th ... time, to show whether this happens often.
    const uint32_t count = ++faults;
    if ((count & (count - 1)) == 0) log("illegal instruction number %u, at %x", count, rva);
    info->ContextRecord->Rip = DWORD64(code);
    return EXCEPTION_CONTINUE_EXECUTION;
}

}  // namespace

bool installFaultHandler(const FaultHandlerData* handlerData) {
    data = handlerData;
    if (!latePool.reserve(data->image.base, data->image.size, kMaxLate * kPage)) return false;
    return AddVectoredExceptionHandler(1, onException) != nullptr;
}

}  // namespace patch
