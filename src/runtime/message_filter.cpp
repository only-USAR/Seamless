#include "message_filter.h"

#include <cwchar>

#include "log.h"

namespace patch {
namespace {

decltype(&MessageBoxW) showMessageBox;

int WINAPI filteredMessageBox(HWND owner, LPCWSTR text, LPCWSTR caption, UINT type) {
    // "8002: This game requires a CPU with AVX2 support, and may not run on this
    // machine." 8003 has the same text and is about support by Windows.
    const bool aboutAvx2 = text && (!std::wcsncmp(text, L"8002:", 5) || !std::wcsncmp(text, L"8003:", 5)) && std::wcsstr(text, L"AVX2");
    if (!aboutAvx2) return showMessageBox(owner, text, caption, type);
    log("skipped the launcher's warning about AVX2");
    return IDOK;
}

}  // namespace

bool installMessageFilter(const PeImage& program) {
    void** slot = program.findImport("USER32.dll", "MessageBoxW");
    if (!slot) return false;
    DWORD old;
    if (!VirtualProtect(slot, sizeof *slot, PAGE_READWRITE, &old)) return false;
    showMessageBox = reinterpret_cast<decltype(showMessageBox)>(*slot);
    *slot = reinterpret_cast<void*>(&filteredMessageBox);
    VirtualProtect(slot, sizeof *slot, old, &old);
    return true;
}

}  // namespace patch
