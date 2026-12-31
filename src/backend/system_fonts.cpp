#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "backend/system_fonts.hpp"

#include <array>

namespace tashdeb {

std::vector<std::string> system_font_files() {
#ifdef _WIN32
    std::array<wchar_t, MAX_PATH> wide{};
    std::array<char, MAX_PATH * 3> folder{};
    const UINT length = ::GetWindowsDirectoryW(wide.data(), static_cast<UINT>(wide.size()));
    if (length == 0 || length >= wide.size() ||
        ::WideCharToMultiByte(CP_UTF8, 0, wide.data(), -1, folder.data(),
                              static_cast<int>(folder.size()), nullptr, nullptr) == 0) {
        return {};
    }
    const std::string fonts = std::string(folder.data()) + "\\Fonts\\";
    return {fonts + "consola.ttf", fonts + "segoeui.ttf"};
#else
    // Debian and Ubuntu, then Fedora, then Arch.
    return {"/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
            "/usr/share/fonts/dejavu-sans-mono-fonts/DejaVuSansMono.ttf",
            "/usr/share/fonts/TTF/DejaVuSansMono.ttf",
            "/usr/share/fonts/truetype/noto/NotoSansMono-Regular.ttf",
            "/usr/share/fonts/truetype/liberation/LiberationMono-Regular.ttf",
            "/usr/share/fonts/liberation-mono/LiberationMono-Regular.ttf",
            "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
            "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf",
            "/usr/share/fonts/TTF/DejaVuSans.ttf"};
#endif
}

}  // namespace tashdeb
