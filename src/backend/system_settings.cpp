#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__linux__)
#include <malloc.h>
#endif

#include "backend/system_settings.hpp"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <system_error>

namespace tashdeb {
namespace {

// SDL_GetPrefPath() finds the same folder, but on Windows it asks the shell, which takes
// memory in every start.
std::filesystem::path settings_folder() {
#ifdef _WIN32
    std::wstring value(::GetEnvironmentVariableW(L"APPDATA", nullptr, 0), L'\0');
    const DWORD length =
        ::GetEnvironmentVariableW(L"APPDATA", value.data(), static_cast<DWORD>(value.size()));
    if (length == 0 || length >= value.size()) {
        return {};
    }
    value.resize(length);
    return std::filesystem::path(value) / "tashdeb";
#else
    const char* data = std::getenv("XDG_DATA_HOME");
    if (data != nullptr && *data != '\0') {
        return std::filesystem::path(data) / "tashdeb";
    }
    const char* home = std::getenv("HOME");
    return home != nullptr && *home != '\0'
               ? std::filesystem::path(home) / ".local" / "share" / "tashdeb"
               : std::filesystem::path();
#endif
}

}  // namespace

std::string language_setting() {
    const std::filesystem::path folder = settings_folder();
    if (folder.empty()) {
        return {};
    }
    const std::u8string path = (folder / "language.txt").u8string();
    return {path.begin(), path.end()};
}

bool make_settings_folder() {
    const std::filesystem::path folder = settings_folder();
    std::error_code error;
    std::filesystem::create_directories(folder, error);
    return !folder.empty() && !error;
}

void release_unused_memory() {
#ifdef _WIN32
    HEAP_OPTIMIZE_RESOURCES_INFORMATION request{HEAP_OPTIMIZE_RESOURCES_CURRENT_VERSION, 0};
    (void)::HeapSetInformation(nullptr, HeapOptimizeResources, &request, sizeof(request));
#elif defined(__GLIBC__)
    (void)::malloc_trim(0);
#endif
}

void hand_back_memory() {
#ifdef _WIN32
    constexpr auto kAsLittleAsPossible = static_cast<SIZE_T>(-1);
    (void)::SetProcessWorkingSetSize(::GetCurrentProcess(), kAsLittleAsPossible,
                                     kAsLittleAsPossible);
#endif
}

void close_own_console() {
#ifdef _WIN32
    std::array<DWORD, 2> processes{};
    if (::GetConsoleProcessList(processes.data(), static_cast<DWORD>(processes.size())) != 1) {
        return;  // there is none, or a shell uses it too
    }
    // Text goes nowhere from now on, unless it goes to a file or a pipe.
    struct Stream {
        std::FILE* file;
        const char* mode;
        DWORD id;
    };
    for (const auto& [file, mode, id] : {Stream{stdin, "r", STD_INPUT_HANDLE},
                                         Stream{stdout, "w", STD_OUTPUT_HANDLE},
                                         Stream{stderr, "w", STD_ERROR_HANDLE}}) {
        DWORD console_mode = 0;
        if (::GetConsoleMode(::GetStdHandle(id), &console_mode) != FALSE) {
            std::FILE* reopened = nullptr;
            (void)::freopen_s(&reopened, "NUL", mode, file);
            // Otherwise a target would write there too, and not to its own console.
            ::SetStdHandle(id, nullptr);
        }
    }
    ::FreeConsole();
#endif
}

}  // namespace tashdeb
