#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace tashdeb {

struct FolderEntry {
    std::string name;  // UTF-8, as the system gives it: it may hold any character
    std::string key;   // the name in small letters, to search and to sort
    bool is_folder = false;
};

enum class FolderError : std::uint8_t { None, AccessDenied, Unreadable };

// The folders and the x86_64 programs in one folder. Folders come first, then both are
// sorted by name.
struct FolderListing {
    std::string folder;                 // absolute; empty = the list of drives (Windows)
    std::optional<std::string> parent;  // empty = there is nothing above
    std::string file;                   // the requested path named this file in the folder
    std::vector<FolderEntry> entries;
    bool is_cut = false;  // there are more than the limit
    FolderError error = FolderError::None;
};

// Keeps a folder with millions of entries from taking all memory.
inline constexpr std::size_t kMaxEntries = 20'000;

// Asks for the list of drives. On Linux that is the root folder.
inline constexpr const char* kDrives = "";
// Asks for the folder of the current user.
inline constexpr const char* kHomeFolder = "~";

// Reads the folder at `path`, or the folder around it if it is a file or does not exist.
// Without that folder either, reads the working directory. May take long, for example
// on a network drive. Returns early once `cancelled` is set.
[[nodiscard]] FolderListing list_folder(const std::string& path,
                                        const std::atomic<bool>& cancelled,
                                        std::size_t max_entries = kMaxEntries);

// Latin, Greek and Cyrillic capital letters become small ones. Other bytes stay.
[[nodiscard]] std::string small_letters(std::string text);

[[nodiscard]] std::string join_path(const std::string& folder, const std::string& name);

// Runs list_folder() on a thread of its own. No member function waits for the disk.
class FolderLoader {
public:
    FolderLoader() = default;
    ~FolderLoader() { cancel(); }
    FolderLoader(const FolderLoader&) = delete;
    FolderLoader& operator=(const FolderLoader&) = delete;

    void request(std::string path);  // replaces a request that is still running
    void cancel() noexcept;
    [[nodiscard]] bool is_loading() const noexcept { return request_ != nullptr; }
    // The requested listing, once, as soon as it is there.
    [[nodiscard]] std::optional<FolderListing> take();

private:
    struct Request {
        std::atomic<bool> cancelled{false};
        std::atomic<bool> done{false};
        FolderListing listing;  // belongs to the thread until `done` is set
    };
    std::shared_ptr<Request> request_;
};

// What a path leads to.
enum class PathKind : std::uint8_t {
    Unknown,      // only a launch can tell, for example because permission is missing
    Program,
    Missing,
    Folder,
    OtherFile,
    Damaged,      // the end of the program is missing
    NoLoader,     // it needs a program loader that is not installed (Linux)
    Busy,         // another program does not let anybody read it (Windows)
    Unreachable,  // the server does not answer (Windows)
};

struct PathState {
    PathKind kind = PathKind::Unknown;
    bool is_remote = false;  // looking at it means asking another computer
};

// A path that begins with two separators, as \\server\share does. Windows contacts that
// computer as soon as anybody looks at the path, and may send it sign-in data. So nobody
// should look while the name is half typed. Always false on Linux.
[[nodiscard]] bool is_network_path(const std::string& path);

// Looks at the file without starting it. May take long, as list_folder() may.
[[nodiscard]] PathKind find_path_kind(const std::string& path);

// Runs find_path_kind() on a thread of its own. No member function waits for the disk.
class PathChecker {
public:
    // Replaces a request that is still running. False if too many of them still wait for a
    // drive that does not answer: try again later.
    [[nodiscard]] bool request(const std::string& path);
    void cancel() noexcept { request_.reset(); }
    [[nodiscard]] bool is_checking() const noexcept { return request_ != nullptr; }
    // The answer, once, as soon as it is there.
    [[nodiscard]] std::optional<PathState> take();

private:
    struct Request {
        std::atomic<bool> done{false};
        PathState state;  // belongs to the thread until `done` is set
    };
    std::shared_ptr<Request> request_;
};

}  // namespace tashdeb
