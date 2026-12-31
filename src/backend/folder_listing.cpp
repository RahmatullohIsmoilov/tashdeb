// Finds the programs in a folder, for the "..." button.
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "backend/folder_listing.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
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

// The C library would need the language of the system for this. Every letter here takes
// two bytes in UTF-8, before and after.
unsigned int to_small(unsigned int c) {
    const auto in = [c](unsigned int first, unsigned int last) { return c >= first && c <= last; };
    if ((in(0xC0, 0xDE) && c != 0xD7) || in(0x391, 0x3AB) || in(0x410, 0x42F)) {
        return c + 0x20;
    }
    if (in(0x400, 0x40F)) {
        return c + 0x50;
    }
    // In these ranges every capital letter stands in front of its small one.
    if (in(0x100, 0x12F) || in(0x14A, 0x177) || in(0x460, 0x481) || in(0x48A, 0x4BF) ||
        in(0x4D0, 0x52F)) {
        return c | 1U;
    }
    return in(0x4C1, 0x4CE) ? c + (c & 1U) : c;
}

bool comes_first(const FolderEntry& a, const FolderEntry& b) {
    if (a.is_folder != b.is_folder) {
        return a.is_folder;
    }
    return a.key != b.key ? a.key < b.key : a.name < b.name;
}

void add_entry(FolderListing& listing, std::string name, bool is_folder) {
    std::string key = small_letters(name);
    listing.entries.push_back({std::move(name), std::move(key), is_folder});
}

// Reads the header of a regular file: a program for x86_64 on this system, or not.
PathKind read_kind(const fs::path& path) {
    std::ifstream file;
    file.rdbuf()->pubsetbuf(nullptr, 0);  // a folder can hold thousands of programs
    file.open(path, std::ios::binary);
    if (!file) {
        return PathKind::Unknown;  // some programs can be started, but not read
    }
    std::array<unsigned char, 64> header{};
    const auto read = [&](std::size_t size) {
        return static_cast<bool>(file.read(reinterpret_cast<char*>(header.data()),
                                           static_cast<std::streamsize>(size)));
    };
#ifdef _WIN32
    if (!read(64) || header[0] != 'M' || header[1] != 'Z') {
        return PathKind::OtherFile;
    }
    const std::uint32_t offset = header[60] | header[61] << 8U | header[62] << 16U |
                                 static_cast<std::uint32_t>(header[63]) << 24U;
    constexpr std::array<unsigned char, 6> kAmd64 = {'P', 'E', 0, 0, 0x64, 0x86};
    const bool is_native = file.seekg(offset) && read(24) &&
                           std::ranges::equal(kAmd64, std::span(header).first(kAmd64.size()));
    const bool is_library = (header[23] & 0x20U) != 0;  // IMAGE_FILE_DLL
    return is_native && !is_library ? PathKind::Program : PathKind::OtherFile;
#else
    constexpr std::array<unsigned char, 5> kElf64 = {0x7F, 'E', 'L', 'F', 2};
    const bool is_native = read(20) &&
                           std::ranges::equal(kElf64, std::span(header).first(kElf64.size())) &&
                           (header[16] == 2 || header[16] == 3) &&  // ET_EXEC or ET_DYN
                           header[18] == 62 && header[19] == 0;     // EM_X86_64
    return is_native ? PathKind::Program : PathKind::OtherFile;
#endif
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

// Without this, Windows can open a message box about an empty disc drive.
void allow_no_message_box() { ::SetThreadErrorMode(SEM_FAILCRITICALERRORS, nullptr); }

bool may_run(const fs::path&) { return true; }  // only a launch can tell

// While somebody types such a path, it can name the wrong computer.
bool is_on_network(const std::string& path) {
    const auto is_separator = [](char c) { return c == '\\' || c == '/'; };
    return path.size() >= 2 && is_separator(path[0]) && is_separator(path[1]);
}

FolderListing list_drives() {
    FolderListing listing;
    const DWORD drives = ::GetLogicalDrives();  // does not touch the drives themselves
    for (int i = 0; i < 26; ++i) {
        if ((drives >> i & 1U) != 0) {
            add_entry(listing, std::string(1, static_cast<char>('A' + i)) + ":\\", true);
        }
    }
    return listing;
}

#else

fs::path home_folder() {
    const char* home = std::getenv("HOME");
    return home != nullptr ? fs::path(home) : fs::path();
}

// The permission alone also fits every script, and every file on a drive that is shared
// with Windows.
bool is_program(const fs::directory_entry& entry) {
    std::error_code error;
    const fs::file_status status = entry.status(error);
    constexpr fs::perms kRunnable =
        fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec;
    return !error && fs::is_regular_file(status) &&
           (status.permissions() & kRunnable) != fs::perms::none &&
           read_kind(entry.path()) == PathKind::Program;
}

// An empty disc drive only opens a message box on Windows.
void allow_no_message_box() {}

bool may_run(const fs::path& path) { return ::access(path.c_str(), X_OK) == 0; }

bool is_on_network(const std::string&) { return false; }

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

std::string small_letters(std::string text) {
    for (std::size_t i = 0; i < text.size(); ++i) {
        const auto first = static_cast<unsigned char>(text[i]);
        if (first >= 'A' && first <= 'Z') {
            text[i] = static_cast<char>(first - 'A' + 'a');
        } else if (first >= 0xC3 && first <= 0xD4 && i + 1 < text.size() &&
                   (static_cast<unsigned char>(text[i + 1]) & 0xC0U) == 0x80) {
            const unsigned int second = static_cast<unsigned char>(text[i + 1]);
            const unsigned int code = to_small((first & 0x1FU) << 6U | (second & 0x3FU));
            text[i] = static_cast<char>(0xC0U | code >> 6U);
            text[++i] = static_cast<char>(0x80U | (code & 0x3FU));
        }
    }
    return text;
}

std::string join_path(const std::string& folder, const std::string& name) {
    return folder.empty() ? name : to_text(to_path(folder) / to_path(name));
}

FolderListing list_folder(const std::string& path, const std::atomic<bool>& cancelled,
                          std::size_t max_entries) {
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
                if (listing.entries.size() == max_entries) {
                    listing.is_cut = true;
                    break;
                }
                add_entry(listing, to_text(it->path().filename()), is_folder);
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
        allow_no_message_box();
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

PathKind find_path_kind(const std::string& path) {
    if (is_on_network(path)) {
        return PathKind::Unknown;
    }
    try {
        const fs::path file = to_path(path);
        std::error_code error;
        const fs::file_status status = fs::status(file, error);
        switch (status.type()) {
            case fs::file_type::not_found: return PathKind::Missing;
            case fs::file_type::directory: return PathKind::Folder;
            case fs::file_type::none:
                return error == std::errc::permission_denied ? PathKind::Denied
                                                             : PathKind::Unknown;
            case fs::file_type::regular: break;
            default: return PathKind::OtherFile;
        }
        const PathKind kind = read_kind(file);
        return kind == PathKind::Program && !may_run(file) ? PathKind::Denied : kind;
    } catch (const std::system_error&) {
        return PathKind::Missing;  // not a possible path
    }
}

bool PathChecker::request(const std::string& path) {
    static std::atomic<int> running = 0;
    constexpr int kMostThreads = 4;
    cancel();
    if (running >= kMostThreads) {
        return false;
    }
    request_ = std::make_shared<Request>();
    const auto work = [request = request_, path]() noexcept {
        allow_no_message_box();
        try {
            request->kind = find_path_kind(path);
        } catch (const std::exception&) {
            // Stays unknown.
        }
        request->done.store(true, std::memory_order_release);
        --running;
    };
    ++running;
    try {
        std::thread(work).detach();  // for the same reason as in FolderLoader
    } catch (const std::system_error&) {
        --running;
        request_->done.store(true, std::memory_order_release);
    }
    return true;
}

std::optional<PathKind> PathChecker::take() {
    if (!request_ || !request_->done.load(std::memory_order_acquire)) {
        return std::nullopt;
    }
    const PathKind kind = request_->kind;
    request_.reset();
    return kind;
}

}  // namespace tashdeb
