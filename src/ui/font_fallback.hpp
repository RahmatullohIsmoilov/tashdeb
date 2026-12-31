#pragma once

#include "backend/system_fonts.hpp"

#include <imgui.h>

#include <cstddef>
#include <string_view>
#include <vector>

namespace tashdeb {

// Adds a font of the system to the built-in one as soon as a text needs it, for example
// for a Cyrillic file name. The font files are read in place, so that even the large ones
// for Chinese take little memory. Must outlive the last frame.
class FontFallback {
public:
    // For every text that comes from outside. Cheap enough for the visible ones per frame.
    void need(std::string_view text);
    // Call this between two frames. True if the characters that were drawn before are
    // gone, because of a new font or because they took too much memory.
    bool load();

private:
    bool discard_old_letters();

    std::vector<MappedFile> files_;
    std::vector<ImWchar> missing_;
    std::size_t next_file_ = 0;
    bool is_exhausted_ = false;
    double last_cleaned_ = 0;
};

}  // namespace tashdeb
