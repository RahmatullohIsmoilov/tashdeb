#pragma once

#include "ui/text_list.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace tashdeb {

// The texts of the window in the chosen language. Only the UI thread uses all this.
//
// Language files are written by many people, so nothing in them is trusted: a text that
// is missing or broken is shown in English, and no text ever reaches printf.

enum class Text : std::uint16_t {
#define TASHDEB_TEXT_NAME(name, values) name,
    TASHDEB_TEXTS(TASHDEB_TEXT_NAME)
#undef TASHDEB_TEXT_NAME
};

inline constexpr std::array kTextValues = {  // how many values are inserted
#define TASHDEB_TEXT_VALUES(name, values) std::uint8_t{values},
    TASHDEB_TEXTS(TASHDEB_TEXT_VALUES)
#undef TASHDEB_TEXT_VALUES
};
inline constexpr std::size_t kTextCount = kTextValues.size();

// The longest text in a file, in bytes. English needs up to 160.
inline constexpr std::size_t kMaxTextSize = 480;

struct LanguageFile {
    std::string_view code;     // "uz", or "pt_BR" for one country
    std::string_view content;  // UTF-8
};
// The files in languages/ at the time of the build.
[[nodiscard]] std::span<const LanguageFile> embedded_languages();

struct Language {
    std::string code;
    std::string name;  // in the language itself
};
[[nodiscard]] const std::vector<Language>& languages();
[[nodiscard]] const Language& current_language();

// What is wrong with a language file, for its translator.
struct LanguageReport {
    std::vector<std::string> problems;       // each with its line. These texts stay English.
    std::vector<std::string_view> missing;   // names without a line
};
// Checks a file without using it.
[[nodiscard]] LanguageReport check_language(std::string_view content);
// Adds a language, or replaces the one with this code.
void add_language(std::string code, std::string content);

// Every letter of the language that is not ASCII, once, to load a font for them.
[[nodiscard]] std::string language_letters(std::string_view code);
// Pointers from tr() and tr_label() are invalid afterwards, so call it between two frames.
// False if there is no such language; the current one stays then. `has_glyph` is the one
// of order_text(), so the font has to be loaded before.
bool use_language(std::string_view code, bool (*has_glyph)(unsigned int code));
// A text without values.
[[nodiscard]] const char* tr(Text text);
// The same for a button or a window: an invisible end gives it an ID that is unique and
// does not change with the language.
[[nodiscard]] const char* tr_label(Text text);

// Translates a message of the debugger, which is always one of the English texts at the end
// of en.txt. What it does not know, such as an error text of the system, stays as it is.
// The result is ready to draw, as from order_text().
[[nodiscard]] std::string translate_message(std::string_view message,
                                            bool (*has_glyph)(unsigned int code));

// A value that is inserted into a text.
class TextValue {
public:
    TextValue(const char* text) : text_(text) {}
    TextValue(std::string_view text) : text_(text) {}
    TextValue(int number);
    TextValue(std::int64_t number);
    TextValue(std::uint32_t number);
    TextValue(std::uint64_t number);
    TextValue(double number, int decimals);
    static TextValue hex(std::uint64_t number, bool with_prefix = true);

    [[nodiscard]] std::string_view view() const noexcept {
        return text_.data() != nullptr ? text_ : std::string_view(digits_.data(), size_);
    }

private:
    template <typename... Values>
    void print(const char* format, Values... values);

    std::string_view text_;  // null: the digits are used
    std::array<char, 40> digits_{};
    std::size_t size_ = 0;
};

using FilledText = std::array<char, 1024>;
// Texts that do not fit are cut between two letters.
[[nodiscard]] FilledText fill_text(Text text, std::initializer_list<TextValue> values);
[[nodiscard]] FilledText make_slider_format(Text text, const char* number_format);

// A text with its values, in the order in which they appear in English.
template <Text text, typename... Values>
[[nodiscard]] FilledText filled(const Values&... values) {
    static_assert(kTextValues[static_cast<std::size_t>(text)] == sizeof...(Values));
    return fill_text(text, {TextValue(values)...});
}

// The format string for a slider of Dear ImGui. `number_format` is, for example, "%.1f".
template <Text text>
[[nodiscard]] FilledText slider_format(const char* number_format) {
    static_assert(kTextValues[static_cast<std::size_t>(text)] == 1);
    return make_slider_format(text, number_format);
}

}  // namespace tashdeb
