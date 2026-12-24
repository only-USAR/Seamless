// Windows can only walk the stack through code that it has unwind information for.
// Calls never happen in moved code, so this matters in one case only: when the
// game crashes there. With this information, exception handlers and crash reports
// of the game work as usual.
#pragma once

#include <vector>

#include "code_pool.h"
#include "pe_image.h"
#include "translator.h"

namespace patch {

// Writes the tables to the end of the pool and registers them. The pool must stay
// valid until the process ends.
bool describeMovedCode(const PeImage& image, CodePool& pool, const std::vector<Location>& movedCode);

}  // namespace patch
