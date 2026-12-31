// Finds the programs in a folder, for the "..." button.
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "backend/folder_listing.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <span>
#include <system_error>
#include <thread>
#include <utility>

namespace tashdeb {
namespace {

namespace fs = std::filesystem;

// Throws if the text cannot be converted, which only happens on Windows.
fs::path to_path(const std::string& text) {
    return fs::path(std::u8string(text.begin(), text.end()));
}

std::string to_text(const fs::path& path) {
    const std::u8string text = path.u8string();
    return std::string(text.begin(), text.end());
}

char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

bool comes_first(const FolderEntry& a, const FolderEntry& b) {
    if (a.is_folder != b.is_folder) {
        return a.is_folder;
    }
    const auto less = [](char x, char y) {
        return static_cast<unsigned char>(lower(x)) < static_cast<unsigned char>(lower(y));
    };
    if (std::ranges::lexicographical_compare(a.name, b.name, less)) {
        return true;
    }
    return !std::ranges::lexicographical_compare(b.name, a.name, less) && a.name < b.name;
}

#ifdef _WIN32

fs::path home_folder() {
    std::array<wchar_t, 32'767> text{};
    const DWORD length = ::GetEnvironmentVariableW(L"USERPROFILE", text.data(),
                                                   static_cast<DWORD>(text.size()));
    return length < text.size() ? fs::path(text.data()) : fs::path();
}

bool is_program(const fs::directory_entry& entry) {
    const std::wstring extension = entry.path().extension().wstring();
    return ::CompareStringOrdinal(extension.c_str(), -1, L".exe", -1, TRUE) == CSTR_EQUAL;
}

FolderListing list_drives() {
    FolderListing listing;
    const DWORD drives = ::GetLogicalDrives();  // does not touch the drives themselves
    for (int i = 0; i < 26; ++i) {
        if ((drives >> i & 1U) != 0) {
            listing.entries.push_back({std::string(1, static_cast<char>('A' + i)) + ":\\", true});
        }
    }
    return listing;
}

#else

fs::path home_folder() {
    const char* home = std::getenv("HOME");
    return home != nullptr ? fs::path(home) : fs::path();
}

// An executable ELF file for x86_64. The permission alone also fits every script, and
// every file on a drive that is shared with Windows.
bool is_program(const fs::directory_entry& entry) {
    std::error_code error;
    const fs::file_status status = entry.status(error);
    constexpr fs::perms kRunnable =
        fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec;
    if (error || !fs::is_regular_file(status) ||
        (status.permissions() & kRunnable) == fs::perms::none) {
        return false;
    }
    const std::unique_ptr<std::FILE, int (*)(std::FILE*)> file(
        std::fopen(entry.path().c_str(), "rb"), &std::fclose);
    if (!file) {
        return false;
    }
    std::array<unsigned char, 20> header{};
    std::setvbuf(file.get(), nullptr, _IONBF, 0);
    if (std::fread(header.data(), 1, header.size(), file.get()) != header.size()) {
        return false;
    }
    constexpr std::array<unsigned char, 5> kElf64 = {0x7F, 'E', 'L', 'F', 2};
    const bool can_run = header[16] == 2 || header[16] == 3;  // ET_EXEC or ET_DYN
    return std::ranges::equal(kElf64, std::span(header).first(kElf64.size())) && can_run &&
           header[18] == 62 && header[19] == 0;  // EM_X86_64
}

#endif

struct Place {
    fs::path folder;
    std::string file;
};

// The folder to show for a path that may name a folder, a file or nothing at all.
Place find_place(const std::string& path) {
    std::error_code error;
    try {
        fs::path wanted = path == kHomeFolder ? home_folder() : fs::absolute(to_path(path), error);
        if (!wanted.empty()) {
            wanted = wanted.lexically_normal();
            if (!wanted.has_filename() && wanted.has_relative_path()) {
                wanted = wanted.parent_path();  // only the separator at the end
            }
            if (fs::is_directory(wanted, error)) {
                return {wanted, {}};
            }
            if (fs::is_directory(wanted.parent_path(), error)) {
                return {wanted.parent_path(), to_text(wanted.filename())};
            }
        }
    } catch (const std::exception&) {
        // Not a possible path.
    }
    return {fs::current_path(error), {}};
}

}  // namespace

std::string join_path(const std::string& folder, const std::string& name) {
    return folder.empty() ? name : to_text(to_path(folder) / to_path(name));
}

FolderListing list_folder(const std::string& path, const std::atomic<bool>& cancelled) {
#ifdef _WIN32
    if (path == kDrives) {
        return list_drives();
    }
    const Place place = find_place(path);
#else
    const Place place = find_place(path == kDrives ? "/" : path);
#endif
    FolderListing listing;
    listing.folder = to_text(place.folder);
    listing.file = place.file;
    if (place.folder.has_relative_path()) {
        listing.parent = to_text(place.folder.parent_path());
    } else {
#ifdef _WIN32
        listing.parent = kDrives;
#endif
    }

    std::error_code error;
    fs::directory_iterator it(place.folder, error);
    for (; !error && it != fs::directory_iterator() && !cancelled; it.increment(error)) {
        try {
            std::error_code ignored;  // of a link that leads nowhere, for example
            const bool is_folder = it->is_directory(ignored);
            if (is_folder || is_program(*it)) {
                listing.entries.push_back({to_text(it->path().filename()), is_folder});
            }
        } catch (const std::system_error&) {
            // Windows allows names that are not valid text. Such a file cannot be shown.
        }
    }
    if (error) {
        listing.error = error == std::errc::permission_denied ? FolderError::AccessDenied
                                                              : FolderError::Unreadable;
    }
    std::ranges::sort(listing.entries, comes_first);
    return listing;
}

void FolderLoader::request(std::string path) {
    cancel();
    request_ = std::make_shared<Request>();
    const auto work = [request = request_, path = std::move(path)]() noexcept {
        try {
            request->listing = list_folder(path, request->cancelled);
        } catch (const std::exception&) {
            request->listing.error = FolderError::Unreadable;
        }
        request->done.store(true, std::memory_order_release);
    };
    try {
        // Detached, because a dead network drive can block it for a minute. It only
        // touches its own request, so neither the next one nor the exit has to wait.
        std::thread(work).detach();
    } catch (const std::system_error&) {
        request_->listing.error = FolderError::Unreadable;
        request_->done.store(true, std::memory_order_release);
    }
}

void FolderLoader::cancel() noexcept {
    if (request_) {
        request_->cancelled = true;
        request_.reset();
    }
}

std::optional<FolderListing> FolderLoader::take() {
    if (!request_ || !request_->done.load(std::memory_order_acquire)) {
        return std::nullopt;
    }
    FolderListing listing = std::move(request_->listing);
    request_.reset();
    return listing;
}

}  // namespace tashdeb
