#pragma once

#include "ui/font_fallback.hpp"

#include <imgui.h>

#include <array>
#include <cstddef>
#include <string_view>

namespace tashdeb {

// Text that comes from outside, such as a file name, ready to draw: safe, in any alphabet
// of the system fonts, and in the direction in which it is read. Allocates nothing.
class OutsideText {
public:
    OutsideText(std::string_view text, FontFallback& fonts);
    // For a text that is safe and in order already, as from translate_message().
    static OutsideText ready(std::string_view text, FontFallback& fonts);

    [[nodiscard]] float width() const;
    void draw(ImVec2 position, ImU32 color) const;
    void item(ImU32 color) const;  // like ImGui::TextUnformatted()

private:
    OutsideText() = default;

    // Calls draw_piece(offset, begin, end) for letters, and for every mark with the offset
    // that puts it over its letter. Returns the width.
    template <typename DrawPiece>
    float for_each_piece(DrawPiece draw_piece) const;

    static constexpr std::size_t kSize = 1024;  // no system allows longer names
    std::array<char, kSize / 2 * 3> text_;
    std::size_t length_ = 0;
};

}  // namespace tashdeb
