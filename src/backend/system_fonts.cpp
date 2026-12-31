#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "backend/system_fonts.hpp"

#include <array>
#include <cstdint>

namespace tashdeb {

#ifdef _WIN32

std::vector<SystemFont> system_fonts() {
    std::array<wchar_t, MAX_PATH> wide{};
    std::array<char, MAX_PATH * 3> folder{};
    const UINT length = ::GetWindowsDirectoryW(wide.data(), static_cast<UINT>(wide.size()));
    if (length == 0 || length >= wide.size() ||
        ::WideCharToMultiByte(CP_UTF8, 0, wide.data(), -1, folder.data(),
                              static_cast<int>(folder.size()), nullptr, nullptr) == 0) {
        return {};
    }
    const std::string fonts = std::string(folder.data()) + "\\Fonts\\";
    constexpr float kLarger = 1.2F;
    return {{fonts + "consola.ttf"},  // Cyrillic, Greek
            {fonts + "segoeui.ttf"},  // Arabic, Hebrew
            {fonts + "msyh.ttc", kLarger},      // Chinese, Japanese
            {fonts + "malgun.ttf", kLarger},    // Korean
            {fonts + "msgothic.ttc", kLarger},  // Japanese
            {fonts + "simsun.ttc", kLarger}};
}

MappedFile::MappedFile(const std::string& path) {
    std::wstring wide(path.size() + 1, L'\0');
    if (::MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wide.data(),
                              static_cast<int>(wide.size())) == 0) {
        return;
    }
    const HANDLE file = ::CreateFileW(wide.c_str(), GENERIC_READ,
                                      FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return;
    }
    LARGE_INTEGER size{};
    if (::GetFileSizeEx(file, &size) && size.QuadPart > 0 && size.QuadPart <= INT32_MAX) {
        if (const HANDLE mapping =
                ::CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr)) {
            if (const void* data = ::MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0)) {
                bytes_ = {static_cast<const std::byte*>(data),
                          static_cast<std::size_t>(size.QuadPart)};
            }
            ::CloseHandle(mapping);  // the view keeps it alive
        }
    }
    ::CloseHandle(file);
}

MappedFile::~MappedFile() {
    if (!bytes_.empty()) {
        ::UnmapViewOfFile(bytes_.data());
    }
}

#else

std::vector<SystemFont> system_fonts() {
    // Each on Debian and Ubuntu, then Fedora, then Arch.
    constexpr float kLarger = 1.3F;
    return {{"/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf"},
            {"/usr/share/fonts/dejavu-sans-mono-fonts/DejaVuSansMono.ttf"},
            {"/usr/share/fonts/TTF/DejaVuSansMono.ttf"},
            {"/usr/share/fonts/truetype/noto/NotoSansMono-Regular.ttf"},
            {"/usr/share/fonts/truetype/liberation/LiberationMono-Regular.ttf"},
            {"/usr/share/fonts/liberation-mono/LiberationMono-Regular.ttf"},
            {"/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf"},  // Hebrew
            {"/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf"},
            {"/usr/share/fonts/TTF/DejaVuSans.ttf"},
            // Chinese, Japanese and Korean
            {"/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc", kLarger},
            {"/usr/share/fonts/google-noto-cjk/NotoSansCJK-Regular.ttc", kLarger},
            {"/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc", kLarger},
            {"/usr/share/fonts/truetype/wqy/wqy-zenhei.ttc", kLarger},
            {"/usr/share/fonts/truetype/wqy/wqy-microhei.ttc", kLarger},
            {"/usr/share/fonts/truetype/droid/DroidSansFallbackFull.ttf", kLarger}};
}

MappedFile::MappedFile(const std::string& path) {
    const int file = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (file < 0) {
        return;
    }
    struct stat info{};
    if (::fstat(file, &info) == 0 && S_ISREG(info.st_mode) && info.st_size > 0 &&
        info.st_size <= INT32_MAX) {
        const auto size = static_cast<std::size_t>(info.st_size);
        void* data = ::mmap(nullptr, size, PROT_READ, MAP_PRIVATE, file, 0);
        if (data != MAP_FAILED) {
            bytes_ = {static_cast<const std::byte*>(data), size};
        }
    }
    ::close(file);  // the mapping stays
}

MappedFile::~MappedFile() {
    if (!bytes_.empty()) {
        ::munmap(const_cast<std::byte*>(bytes_.data()), bytes_.size());
    }
}

#endif

}  // namespace tashdeb
