#pragma once

#include <cstddef>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace tashdeb {

struct SystemFont {
    std::string file;   // UTF-8
    float scale = 1.0F;  // Chinese fonts leave much room between lines and look small
};

// Font files that this system usually has, for letters that the built-in font lacks. The
// better choice comes first. Some may not exist.
[[nodiscard]] std::vector<SystemFont> system_fonts();

// A file that is read in place. Only the parts that are used take memory, and the system
// shares them with other programs and takes them back when it needs the room.
class MappedFile {
public:
    MappedFile() = default;
    explicit MappedFile(const std::string& path);  // empty if that fails
    ~MappedFile();
    MappedFile(MappedFile&& other) noexcept : bytes_(std::exchange(other.bytes_, {})) {}
    MappedFile& operator=(MappedFile&& other) noexcept {
        std::swap(bytes_, other.bytes_);
        return *this;
    }

    [[nodiscard]] std::span<const std::byte> bytes() const noexcept { return bytes_; }

private:
    std::span<const std::byte> bytes_;
};

}  // namespace tashdeb
