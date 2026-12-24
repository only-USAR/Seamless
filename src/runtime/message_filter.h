// The launcher shows a warning about missing AVX2 support and starts the game
// when it is closed. With this patch the warning is wrong, so it is skipped.
#pragma once

#include "pe_image.h"

namespace patch {

// Returns true if the program can show such a warning.
bool installMessageFilter(const PeImage& program);

}  // namespace patch
