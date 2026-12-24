// Safety net: when the CPU reaches a missing instruction that was not replaced
// ahead of time, it reports an "illegal instruction". The handler then sends it to
// a translation and the game continues as if nothing had happened. This is slow
// compared to the normal way, but it is only needed for a few rare places.
#pragma once

#include <vector>

#include "code_pool.h"
#include "lowering.h"
#include "pe_image.h"
#include "translator.h"

namespace patch {

struct FaultHandlerData {
    PeImage image;
    CpuFeatures cpu;
    CodePool pool;                       // translated code
    std::vector<Location> translations;  // sorted by address
    const Constants* constants = nullptr;
};

// `data` must stay valid until the process ends.
bool installFaultHandler(const FaultHandlerData* data);

}  // namespace patch
