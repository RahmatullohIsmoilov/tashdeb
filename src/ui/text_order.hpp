#pragma once

#include <cstddef>
#include <span>
#include <string_view>

namespace tashdeb {

// True if the text has letters that are written from right to left.
[[nodiscard]] bool has_right_to_left(std::string_view text);

// True if the invisible character that keeps two Arabic letters apart (U+200C) makes a
// difference between these two. Persian uses it inside of words.
[[nodiscard]] bool keeps_non_joiner(unsigned int before, unsigned int after);

// Turns text from safe_text() into the order in which it stands on the screen, from left
// to right: Arabic letters get their joined forms, and Arabic and Hebrew run from right to
// left. Folder names in a path keep their order. This covers what names need of the
// Unicode bidirectional algorithm. `has_glyph` tells if the font has a joined form.
// Writes a zero at the end and returns the length without it. `out` needs room for 3
// bytes for every 2 of the text, and at most kMaxOrdered characters are kept.
inline constexpr std::size_t kMaxOrdered = 1024;
//
// `is_right_to_left` is for whole sentences in such a language: they start at the right,
// numbers and Latin words in them keep their own order, and "/" separates nothing.
std::size_t order_text(std::string_view text, std::span<char> out,
                       bool (*has_glyph)(unsigned int code), bool is_right_to_left = false);

}  // namespace tashdeb
