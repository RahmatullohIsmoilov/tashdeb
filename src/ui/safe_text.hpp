#pragma once

#include <cstddef>
#include <span>
#include <string_view>

namespace tashdeb {

// Copies text that comes from outside, such as a file name, in a form that is safe to
// draw on one line, and ends it with a zero. A "?" stands for everything that could hide
// something or break the line: control characters, invisible ones, those that change the
// direction, invalid bytes, and stacks of marks on one letter. A text that does not fit
// ends in "...". Returns the length without the zero.
std::size_t safe_text(std::string_view text, std::span<char> out);

// True for accents and other marks that are drawn over the letter in front of them.
[[nodiscard]] bool is_mark(unsigned int code);

}  // namespace tashdeb
