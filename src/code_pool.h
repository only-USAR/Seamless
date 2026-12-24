// Executable memory close to the game's image, so that both can reach each other
// with 32-bit relative jumps and addresses.
#pragma once

#include <cstddef>
#include <cstdint>

namespace patch {

class CodePool {
public:
    // Reserves `capacity` bytes so that every byte of the pool can address every
    // byte of the image.
    bool reserve(const uint8_t* image, size_t imageSize, size_t capacity);

    uint8_t* begin() const { return begin_; }
    uint8_t* cursor() const { return cursor_; }
    size_t used() const { return size_t(cursor_ - begin_); }

    // Makes sure that `bytes` can be written at the cursor.
    bool ensure(size_t bytes);
    void advance(uint8_t* cursor) { cursor_ = cursor; }
    void align(size_t alignment);

    // Turns the memory from writable to executable. Nothing can be added later.
    bool seal();
    void release();

private:
    uint8_t* begin_ = nullptr;
    uint8_t* cursor_ = nullptr;
    uint8_t* committed_ = nullptr;
    uint8_t* end_ = nullptr;
};

}  // namespace patch
