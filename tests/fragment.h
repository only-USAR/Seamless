// Runs a piece of machine code with a fully controlled register state.
#pragma once

#include <cstdint>

struct CpuState {
    uint64_t gpr[16];       // indexed by register number, RSP included
    uint64_t flags;
    uint64_t reserved[3];
    alignas(32) uint8_t ymm[16][32];
};

// `code` has to end with a jump to fragmentExit.
extern "C" void runFragment(CpuState* state, const void* code);
extern "C" void fragmentExit();
