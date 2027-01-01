#pragma once

// Windows "N" editions come without Media Foundation. Its DLLs are loaded on first use (see CMakeLists.txt),
// so call this before any other Media Foundation function and stop when it fails.

#include <windows.h>
#include <mfapi.h>

namespace rdwallpapers::core {

// Pair each success with MFShutdown().
inline HRESULT start_media_foundation() {
    static const bool present = LoadLibraryExW(L"mfplat.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32) != nullptr &&
                                LoadLibraryExW(L"mfreadwrite.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32) != nullptr;
    return present ? MFStartup(MF_VERSION, MFSTARTUP_LITE) : HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
}

}  // namespace rdwallpapers::core
