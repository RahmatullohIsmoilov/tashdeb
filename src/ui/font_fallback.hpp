#pragma once

#include <imgui.h>

#include <cstddef>
#include <string_view>
#include <vector>

namespace tashdeb {

// Adds a font of the system to the built-in one as soon as a text needs it, for example
// for a Cyrillic file name. Until then it costs neither time nor memory.
class FontFallback {
public:
    // For every text that comes from outside. Cheap enough for the visible ones per frame.
    void need(std::string_view text);
    // Call this between two frames. True if there is a new font, which discards all
    // characters that were drawn before.
    bool load();

private:
    std::vector<ImWchar> missing_;
    std::size_t next_file_ = 0;
    bool is_exhausted_ = false;
};

}  // namespace tashdeb
