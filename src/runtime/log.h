// A short text file next to the patch. It helps with bug reports and contains
// nothing about the user: no paths, no names.
#pragma once

#include <windows.h>

namespace patch {

void openLog(HMODULE module);
void log(const char* format, ...);

}  // namespace patch
