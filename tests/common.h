// Helpers shared by the test programs.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "cpu.h"
#include "decoder.h"

// Loads an executable the way Windows does, but without running it and without
// resolving its imports. The file itself is only read.
uint8_t* loadImage(const wchar_t* path);

// The instruction sets of ivybridge, sandybridge, bulldozer or piledriver. Ends the
// program if the name is something else.
patch::CpuFeatures cpuNamed(const std::wstring& name);

// Intel syntax, one instruction per line.
std::string disassemble(const uint8_t* code, size_t size, size_t maxLines = 200);

// Writes a jump to fragmentExit (see fragment.h); returns its size.
int emitExit(uint8_t* p);
