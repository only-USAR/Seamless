#include "code_pool.h"

#include <windows.h>

#include <algorithm>
#include <cstring>

namespace patch {
namespace {

constexpr uint64_t kGranularity = 0x10000;       // of VirtualAlloc
constexpr uint64_t kReach = 0x7FF00000;          // a bit less than 2 GB
constexpr size_t kCommitStep = 0x100000;

// The first block in [address, address + size) that is in use, or an info with
// State == MEM_FREE if there is none.
MEMORY_BASIC_INFORMATION findObstacle(uint64_t address, uint64_t size) {
    MEMORY_BASIC_INFORMATION info = {};
    for (uint64_t at = address; at < address + size; at = uint64_t(info.BaseAddress) + info.RegionSize) {
        if (!VirtualQuery(reinterpret_cast<void*>(at), &info, sizeof info)) break;
        if (info.State != MEM_FREE) break;
    }
    return info;
}

}  // namespace

bool CodePool::reserve(const uint8_t* image, size_t imageSize, size_t capacity) {
    const uint64_t imageBegin = uint64_t(image), imageEnd = imageBegin + imageSize;
    capacity = (capacity + kGranularity - 1) & ~(kGranularity - 1);
    const uint64_t lowest = imageEnd > kReach ? imageEnd - kReach : kGranularity;
    const uint64_t highest = imageBegin + kReach - capacity;
    const auto tryAt = [&](uint64_t address) {
        begin_ = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(address), capacity, MEM_RESERVE, PAGE_READWRITE));
    };

    // Take the free space nearest to the image, first below it, then above.
    uint64_t end = imageBegin & ~(kGranularity - 1);
    while (!begin_ && end >= lowest + capacity) {
        const MEMORY_BASIC_INFORMATION obstacle = findObstacle(end - capacity, capacity);
        if (obstacle.State == MEM_FREE) {
            tryAt(end - capacity);
            end -= kGranularity;
        } else {
            end = uint64_t(obstacle.AllocationBase) & ~(kGranularity - 1);
        }
    }
    uint64_t start = (imageEnd + kGranularity - 1) & ~(kGranularity - 1);
    while (!begin_ && start <= highest) {
        const MEMORY_BASIC_INFORMATION obstacle = findObstacle(start, capacity);
        if (obstacle.State == MEM_FREE) {
            tryAt(start);
            start += kGranularity;
        } else {
            start = (uint64_t(obstacle.BaseAddress) + obstacle.RegionSize + kGranularity - 1) & ~(kGranularity - 1);
        }
    }
    if (!begin_) return false;
    cursor_ = committed_ = begin_;
    end_ = begin_ + capacity;
    return true;
}

bool CodePool::ensure(size_t bytes) {
    if (size_t(committed_ - cursor_) >= bytes) return true;
    if (size_t(end_ - cursor_) < bytes) return false;
    const size_t missing = bytes - size_t(committed_ - cursor_);
    const size_t step = std::min(size_t(end_ - committed_), (missing + kCommitStep - 1) & ~(kCommitStep - 1));
    if (!VirtualAlloc(committed_, step, MEM_COMMIT, PAGE_READWRITE)) return false;
    committed_ += step;
    return true;
}

void CodePool::align(size_t alignment) {
    uint8_t* aligned = reinterpret_cast<uint8_t*>((uint64_t(cursor_) + alignment - 1) & ~uint64_t(alignment - 1));
    if (!ensure(size_t(aligned - cursor_))) return;
    std::memset(cursor_, 0xCC, size_t(aligned - cursor_));
    cursor_ = aligned;
}

bool CodePool::seal() {
    if (committed_ == begin_) return true;
    DWORD old;
    if (!VirtualProtect(begin_, size_t(committed_ - begin_), PAGE_EXECUTE_READ, &old)) return false;
    return FlushInstructionCache(GetCurrentProcess(), begin_, used()) != 0;
}

void CodePool::release() {
    if (begin_) VirtualFree(begin_, 0, MEM_RELEASE);
    begin_ = cursor_ = committed_ = end_ = nullptr;
}

}  // namespace patch
