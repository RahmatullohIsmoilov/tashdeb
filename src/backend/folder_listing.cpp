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
#include <elf.h>
#include <limits.h>
#include <sys/vfs.h>
#endif

#include "backend/folder_listing.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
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

// Reads parts of a file without a buffer, because a folder can hold thousands of programs.
class HeaderReader {
public:
    explicit HeaderReader(const fs::path& path) {
        file_.rdbuf()->pubsetbuf(nullptr, 0);
        file_.open(path, std::ios::binary);
    }
    [[nodiscard]] bool is_open() const { return file_.is_open(); }
    template <typename T>
    [[nodiscard]] bool read(std::uint64_t offset, T& value) {
        file_.clear();
        return file_.seekg(static_cast<std::streamoff>(offset)) &&
               file_.read(reinterpret_cast<char*>(&value), sizeof(value));
    }
    [[nodiscard]] std::uint64_t size() {
        file_.clear();
        file_.seekg(0, std::ios::end);
        const std::streamoff end = file_.tellg();
        return end < 0 ? 0 : static_cast<std::uint64_t>(end);
    }

private:
    std::ifstream file_;
};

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

bool is_separator(char c) { return c == '\\' || c == '/'; }

// \\server alone. No file can be there, so there is no reason to contact the server.
bool has_no_share(const std::string& path) {
    const auto server_end = std::find_if(path.begin() + 2, path.end(), is_separator);
    return std::all_of(server_end, path.end(), is_separator);
}

bool is_unreachable(const std::error_code& error) {
    const int code = error.value();
    return code == ERROR_BAD_NETPATH || code == ERROR_BAD_NET_NAME ||
           code == ERROR_NETWORK_UNREACHABLE || code == ERROR_HOST_UNREACHABLE;
}

bool is_remote(const std::string& path) {
    return is_network_path(path) ||
           ::GetDriveTypeW(fs::absolute(to_path(path)).root_path().c_str()) == DRIVE_REMOTE;
}

// Looks for everything in a regular file that keeps Windows from starting it.
PathKind read_kind(const fs::path& path) {
    HeaderReader file(path);
    if (!file.is_open()) {
        unsigned long error = 0;
        ::_get_doserrno(&error);
        return error == ERROR_SHARING_VIOLATION ? PathKind::Busy : PathKind::Unknown;
    }
    IMAGE_DOS_HEADER dos{};
    DWORD signature = 0;
    if (!file.read(0, dos) || dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew < 0 ||
        !file.read(static_cast<std::uint64_t>(dos.e_lfanew), signature) ||
        signature != IMAGE_NT_SIGNATURE) {
        return PathKind::OtherFile;
    }
    const auto start = static_cast<std::uint64_t>(dos.e_lfanew);
    IMAGE_NT_HEADERS64 nt{};
    if (!file.read(start, nt)) {
        return PathKind::Damaged;
    }
    const WORD subsystem = nt.OptionalHeader.Subsystem;
    if (nt.FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 ||
        (nt.FileHeader.Characteristics & IMAGE_FILE_DLL) != 0 ||
        nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
        nt.OptionalHeader.AddressOfEntryPoint == 0 ||
        (subsystem != IMAGE_SUBSYSTEM_WINDOWS_GUI && subsystem != IMAGE_SUBSYSTEM_WINDOWS_CUI)) {
        return PathKind::OtherFile;
    }
    const std::uint64_t size = file.size();
    std::uint64_t at = start + offsetof(IMAGE_NT_HEADERS64, OptionalHeader) +
                       nt.FileHeader.SizeOfOptionalHeader;
    for (WORD i = 0; i < nt.FileHeader.NumberOfSections; ++i, at += sizeof(IMAGE_SECTION_HEADER)) {
        IMAGE_SECTION_HEADER section{};
        if (!file.read(at, section) ||
            (section.PointerToRawData != 0 && section.SizeOfRawData != 0 &&
             std::uint64_t{section.PointerToRawData} + section.SizeOfRawData > size)) {
            return PathKind::Damaged;
        }
    }
    return PathKind::Program;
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

bool is_native(const Elf64_Ehdr& header) {
    return std::equal(header.e_ident, header.e_ident + SELFMAG, ELFMAG) &&
           header.e_ident[EI_CLASS] == ELFCLASS64 && header.e_machine == EM_X86_64 &&
           (header.e_type == ET_EXEC || header.e_type == ET_DYN);
}

// The permission alone also fits every script, and every file on a drive that is shared
// with Windows.
bool is_program(const fs::directory_entry& entry) {
    std::error_code error;
    const fs::file_status status = entry.status(error);
    constexpr fs::perms kRunnable =
        fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec;
    if (error || !fs::is_regular_file(status) ||
        (status.permissions() & kRunnable) == fs::perms::none) {
        return false;
    }
    HeaderReader file(entry.path());
    Elf64_Ehdr header{};
    return file.is_open() && file.read(0, header) && is_native(header);
}

void allow_no_message_box() {}

bool has_no_share(const std::string&) { return false; }

bool is_unreachable(const std::error_code&) { return false; }

bool is_remote(const std::string& path) {
    struct statfs info{};
    fs::path place = fs::absolute(to_path(path));
    while (::statfs(place.c_str(), &info) != 0) {  // of a file that is missing, for example
        if (!place.has_relative_path()) {
            return false;
        }
        place = place.parent_path();
    }
    switch (static_cast<std::uint32_t>(info.f_type)) {
        case 0x6969:      // NFS
        case 0x517B:      // SMB
        case 0xFE534D42:  // SMB 2
        case 0xFF534D42:  // CIFS
        case 0x65735546:  // FUSE, such as sshfs
            return true;
        default: return false;
    }
}

// Looks for everything in a regular file that keeps Linux from starting it.
PathKind read_kind(const fs::path& path) {
    HeaderReader file(path);
    if (!file.is_open()) {
        return PathKind::Unknown;  // some programs can be started, but not read
    }
    Elf64_Ehdr header{};
    if (!file.read(0, header) || !is_native(header) || header.e_entry == 0) {
        return PathKind::OtherFile;
    }
    const std::uint64_t size = file.size();
    for (std::uint64_t i = 0; i < header.e_phnum; ++i) {
        Elf64_Phdr part{};
        if (!file.read(header.e_phoff + i * sizeof(part), part) ||
            (part.p_type == PT_LOAD && part.p_filesz > 0 &&
             (part.p_offset > size || part.p_filesz > size - part.p_offset))) {
            return PathKind::Damaged;
        }
        if (part.p_type == PT_INTERP) {
            std::array<char, PATH_MAX> loader{};
            for (std::size_t at = 0; at + 1 < std::min<std::uint64_t>(part.p_filesz, loader.size());
                 ++at) {
                if (!file.read(part.p_offset + at, loader[at])) {
                    return PathKind::Damaged;
                }
            }
            std::error_code error;
            if (fs::status(loader.data(), error).type() == fs::file_type::not_found) {
                return PathKind::NoLoader;
            }
        }
    }
    return PathKind::Program;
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

bool is_network_path([[maybe_unused]] const std::string& path) {
#ifdef _WIN32
    return path.size() >= 2 && is_separator(path[0]) && is_separator(path[1]);
#else
    return false;
#endif
}

PathKind find_path_kind(const std::string& path) {
    if (is_network_path(path) && has_no_share(path)) {
        return PathKind::Missing;
    }
    try {
        const fs::path file = to_path(path);
        std::error_code error;
        const fs::file_status status = fs::status(file, error);
        switch (status.type()) {
            case fs::file_type::not_found: return PathKind::Missing;
            case fs::file_type::directory: return PathKind::Folder;
            case fs::file_type::none:
                return is_unreachable(error) ? PathKind::Unreachable : PathKind::Unknown;
            case fs::file_type::regular: break;
            default: return PathKind::OtherFile;
        }
        return read_kind(file);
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
            request->state.kind = find_path_kind(path);
            request->state.is_remote = is_remote(path);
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

std::optional<PathState> PathChecker::take() {
    if (!request_ || !request_->done.load(std::memory_order_acquire)) {
        return std::nullopt;
    }
    const PathState state = request_->state;
    request_.reset();
    return state;
}

}  // namespace tashdeb
