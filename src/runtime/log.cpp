#include "log.h"

#include <cstdarg>
#include <cstdio>
#include <cwchar>

namespace patch {
namespace {
HANDLE file = INVALID_HANDLE_VALUE;
}

void openLog(HMODULE module) {
    wchar_t path[1024];
    const DWORD length = GetModuleFileNameW(module, path, 1000);
    if (!length || length >= 1000) return;
    wchar_t* name = std::wcsrchr(path, L'\\');
    if (!name) return;
    wcscpy_s(name + 1, size_t(path + 1024 - (name + 1)), L"seamless.log");
    // Without write access to the folder there is simply no log.
    file = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
}

void log(const char* format, ...) {
    if (file == INVALID_HANDLE_VALUE) return;
    char line[512];
    va_list arguments;
    va_start(arguments, format);
    int length = vsnprintf(line, sizeof line - 2, format, arguments);
    va_end(arguments);
    if (length < 0) return;
    if (length > int(sizeof line) - 3) length = int(sizeof line) - 3;
    line[length++] = '\r';
    line[length++] = '\n';
    DWORD written;
    WriteFile(file, line, DWORD(length), &written, nullptr);
}

}  // namespace patch
