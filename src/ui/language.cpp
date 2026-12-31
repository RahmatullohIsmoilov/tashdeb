#include "ui/language.hpp"

#include "ui/safe_text.hpp"
#include "ui/text_order.hpp"

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <tuple>
#include <utility>

namespace tashdeb {
namespace {

constexpr std::array<std::string_view, kTextCount> kNames = {
#define TASHDEB_TEXT_STRING(name, values) #name,
    TASHDEB_TEXTS(TASHDEB_TEXT_STRING)
#undef TASHDEB_TEXT_STRING
};
constexpr std::array kMessages = {
    Text::stopped_early,
    Text::cannot_run,
    Text::no_such_file,
    Text::is_a_folder,
    Text::in_use,
    Text::network_unreachable,
    Text::loader_missing,
    Text::library_missing,
    Text::library_failed,
    Text::access_denied,
    Text::not_a_program,
    Text::needs_administrator,
    Text::not_x86_64,
    Text::cannot_start_process,
    Text::cannot_attach,
    Text::ended_before_start,
    Text::launch_cancelled,
    Text::stopped_by_user,
    Text::exited,
    Text::replaced_itself,
    Text::no_target,
    Text::no_such_thread,
    Text::registers_unreadable,
    Text::cannot_place_breakpoint,
    Text::cannot_remove_breakpoint,
    Text::crash_signal,
    Text::crash,
    Text::access_violation,
    Text::page_not_loaded,
    Text::illegal_instruction,
    Text::privileged_instruction,
    Text::division_by_zero,
    Text::integer_overflow,
    Text::stack_overflow,
    Text::int3,
    Text::unhandled_exception,
    Text::buffer_overrun,
    Text::heap_corruption,
    Text::other_exception,
    Text::segmentation_fault,
    Text::bus_error,
    Text::arithmetic_error,
    Text::aborted,
};
constexpr std::string_view kNameOfLanguage = "language";
constexpr std::size_t kMaxFileSize = 256 * 1024;
constexpr std::size_t kMaxNameSize = 60;
constexpr std::size_t kMaxProblems = 50;
constexpr std::size_t kMaxValues = 8;

// In a loaded text, the character U+E000 + i stands for value i. Files cannot contain it.
constexpr std::string_view kValueMark = "\xEE\x80";
constexpr char kFirstValue = '\x80';

using ValueNames = std::vector<std::string_view>;

struct LoadedText {
    std::uint32_t begin = 0;  // in `storage`; followed by a zero, then by the label
    std::uint32_t label = 0;
};
struct LoadedLanguage {
    std::string storage;
    std::array<LoadedText, kTextCount> texts{};
};

std::string_view trimmed(std::string_view text) {
    const std::size_t first = text.find_first_not_of(" \t\r");
    return first == std::string_view::npos
               ? std::string_view{}
               : text.substr(first, text.find_last_not_of(" \t\r") - first + 1);
}

bool is_inside_letter(char c) { return (static_cast<unsigned char>(c) & 0xC0U) == 0x80; }

// Calls use(line number, name, text) for every line that holds a text, and
// complain(line number, problem) for one that cannot be read.
template <typename Use, typename Complain>
void read_lines(std::string_view content, Use use, Complain complain) {
    if (content.size() > kMaxFileSize) {
        complain(0, "the file is too large");
        return;
    }
    if (content.starts_with("\xEF\xBB\xBF")) {  // Windows editors like to put this in front
        content.remove_prefix(3);
    }
    for (int number = 1; !content.empty(); ++number) {
        const std::size_t end = std::min(content.find('\n'), content.size());
        const std::string_view line = trimmed(content.substr(0, end));
        content.remove_prefix(std::min(end + 1, content.size()));
        if (line.empty() || line.front() == '#') {
            continue;
        }
        const std::size_t equals = line.find('=');
        if (equals == std::string_view::npos) {
            complain(number, "there is no \"=\"");
            continue;
        }
        use(number, trimmed(line.substr(0, equals)), trimmed(line.substr(equals + 1)));
    }
}

bool is_safe(std::string_view text) {
    std::array<char, kMaxTextSize + 1> safe;
    return text.size() <= kMaxTextSize &&
           std::string_view(safe.data(), safe_text(text, safe)) == text;
}

// Turns a text of a file into its loaded form. `names` are the values it must contain, or
// null for English, which defines them. Returns what is wrong, or nothing.
std::string load_text(std::string_view text, const ValueNames* names, ValueNames& found,
                      std::string& out) {
    out.clear();
    found.clear();
    if (text.size() > kMaxTextSize) {
        return "the text is too long";
    }
    if (text.find("##") != std::string_view::npos) {
        return "\"##\" cannot be used";
    }
    if (text.find('\xEE') != std::string_view::npos || !is_safe(text)) {
        return "there is a character that is invisible, broken or not allowed";
    }
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '\\') {
            if (i + 1 >= text.size() || text[i + 1] != 'n') {
                return "after \"\\\" only \"n\" is possible, for a new line";
            }
            out += '\n';
            ++i;
        } else if (c == '{') {
            const std::size_t end = text.find('}', i);
            if (end == std::string_view::npos) {
                return "a \"}\" is missing";
            }
            const std::string_view name = text.substr(i + 1, end - i - 1);
            if (std::ranges::find(found, name) != found.end()) {
                return "{" + std::string(name) + "} is there twice";
            }
            found.push_back(name);
            std::size_t index = found.size() - 1;
            if (names != nullptr) {
                const auto known = std::ranges::find(*names, name);
                if (known == names->end()) {
                    return "{" + std::string(name) + "} is not in the English text";
                }
                index = static_cast<std::size_t>(known - names->begin());
            }
            if (index >= kMaxValues) {
                return "there are too many values";
            }
            out += kValueMark;
            out += static_cast<char>(kFirstValue + static_cast<char>(index));
            i = end;
        } else if (c == '}') {
            return "a \"{\" is missing";
        } else {
            out += c;
        }
    }
    if (names != nullptr) {
        for (const std::string_view name : *names) {
            if (std::ranges::find(found, name) == found.end()) {
                return "{" + std::string(name) + "} is missing";
            }
        }
    }
    return {};
}

// Calls text(part) for the words and value(index) for the places of values.
template <typename OnText, typename OnValue>
void split(std::string_view pattern, OnText on_text, OnValue on_value) {
    while (!pattern.empty()) {
        const std::size_t mark = std::min(pattern.find(kValueMark), pattern.size());
        on_text(pattern.substr(0, mark));
        pattern.remove_prefix(mark);
        if (pattern.size() > kValueMark.size()) {
            on_value(static_cast<std::size_t>(pattern[kValueMark.size()] - kFirstValue));
            pattern.remove_prefix(kValueMark.size() + 1);
        }
    }
}

class Catalog {
public:
    Catalog() {
        for (const LanguageFile& file : embedded_languages()) {
            add(std::string(file.code), std::string(file.content));
        }
        std::string text;
        std::array<std::string, kTextCount> texts;
        for (std::size_t i = 0; i < kTextCount; ++i) {
            texts[i] = kNames[i];  // what a text shows that en.txt forgot
        }
        const auto files = embedded_languages();
        const auto english = std::ranges::find(files, "en", &LanguageFile::code);
        if (english != files.end()) {
            read_lines(
                english->content,
                [&](int, std::string_view name, std::string_view value) {
                    const auto known = std::ranges::find(kNames, name);
                    const auto index = static_cast<std::size_t>(known - kNames.begin());
                    if (known != kNames.end() &&
                        load_text(value, nullptr, values_[index], text).empty()) {
                        texts[index] = text;
                    }
                },
                [](int, const char*) {});
        }
        english_ = std::move(texts);
        current_ = "en";
        loaded_ = store(english_);
    }

    LanguageReport load(std::string_view content, std::array<std::string, kTextCount>& texts) const {
        LanguageReport report;
        texts = english_;
        std::array<bool, kTextCount> is_known{};
        bool has_name = false;
        std::string text;
        ValueNames found;
        const auto complain = [&](int line, std::string_view problem) {
            if (report.problems.size() < kMaxProblems) {
                report.problems.push_back("line " + std::to_string(line) + ": " +
                                          std::string(problem));
            }
        };
        read_lines(
            content,
            [&](int line, std::string_view name, std::string_view value) {
                if (name == kNameOfLanguage) {
                    has_name = is_name(value);
                    if (!has_name) {
                        complain(line, "this cannot be the name of a language");
                    }
                    return;
                }
                const auto known = std::ranges::find(kNames, name);
                if (known == kNames.end()) {
                    complain(line, "Tashdeb has no text \"" + printable(name) + "\"");
                    return;
                }
                const auto index = static_cast<std::size_t>(known - kNames.begin());
                if (value.empty()) {
                    return;  // not translated yet
                }
                if (std::exchange(is_known[index], true)) {
                    complain(line, "\"" + std::string(name) + "\" is there twice");
                    return;
                }
                const std::string problem = load_text(value, &values_[index], found, text);
                if (problem.empty()) {
                    texts[index] = text;
                } else {
                    complain(line, std::string(name) + ": " + problem);
                }
            },
            complain);
        if (!has_name) {
            report.problems.emplace_back("the line \"language = ...\" is missing");
        }
        for (std::size_t i = 0; i < kTextCount; ++i) {
            if (!is_known[i]) {
                report.missing.push_back(kNames[i]);
            }
        }
        return report;
    }

    void add(std::string code, std::string content) {
        std::string name = code;
        read_lines(
            content,
            [&](int, std::string_view key, std::string_view value) {
                if (key == kNameOfLanguage && is_name(value)) {
                    name = value;
                }
            },
            [](int, const char*) {});
        const auto same = std::ranges::find(languages_, code, &Language::code);
        if (same != languages_.end()) {
            same->name = std::move(name);
            contents_[static_cast<std::size_t>(same - languages_.begin())] = std::move(content);
        } else {
            languages_.push_back({std::move(code), std::move(name)});
            contents_.push_back(std::move(content));
        }
    }

    bool use(std::string_view code, bool (*has_glyph)(unsigned int)) {
        const auto found = std::ranges::find(languages_, code, &Language::code);
        if (found == languages_.end()) {
            return false;
        }
        std::array<std::string, kTextCount> texts;
        if (code == "en") {
            texts = english_;
        } else {
            (void)load(content_of(*found), texts);
            const bool right_to_left = has_right_to_left(found->name);
            for (std::string& text : texts) {
                text = ordered(text, right_to_left, has_glyph);
            }
        }
        loaded_ = store(texts);
        current_ = found->code;
        return true;
    }

    [[nodiscard]] std::string letters(std::string_view code) const {
        std::string result;
        const auto found = std::ranges::find(languages_, code, &Language::code);
        if (found == languages_.end()) {
            return result;
        }
        read_lines(
            content_of(*found),
            [&](int, std::string_view, std::string_view text) {
                for (std::size_t i = 0; i < text.size();) {
                    std::size_t end = i + 1;
                    while (end < text.size() && is_inside_letter(text[end])) {
                        ++end;
                    }
                    const std::string_view letter = text.substr(i, end - i);
                    if (letter.size() > 1 && result.find(letter) == std::string::npos) {
                        result += letter;
                    }
                    i = end;
                }
            },
            [](int, const char*) {});
        return result;
    }

    [[nodiscard]] const std::vector<Language>& all() const { return languages_; }
    [[nodiscard]] const Language& current() const {
        return *std::ranges::find(languages_, current_, &Language::code);
    }
    [[nodiscard]] const LoadedLanguage& loaded() const { return loaded_; }

    // Takes a message apart with the English texts and puts it together in this language.
    // A value can be a message as well, such as the reason why a program did not start.
    [[nodiscard]] std::string translate(std::string_view message, bool (*has_glyph)(unsigned int),
                                        int depth = 0) const {
        std::array<std::string_view, kMaxValues> values;
        for (const Text text : kMessages) {
            const auto index = static_cast<std::size_t>(text);
            if (depth > 2 || !take_apart(message, english_[index], values)) {
                continue;
            }
            std::string result;
            split(
                loaded_.storage.data() + loaded_.texts[index].begin,
                [&](std::string_view part) { result += part; },
                [&](std::size_t value) { result += translate(values[value], has_glyph, depth + 1); });
            return result;
        }
        std::array<char, 1024> safe;
        const std::size_t length = safe_text(message, safe);
        return ordered({safe.data(), length}, false, has_glyph);
    }

private:
    [[nodiscard]] const std::string& content_of(const Language& language) const {
        return contents_[static_cast<std::size_t>(&language - languages_.data())];
    }

    static std::string ordered(std::string_view text, bool right_to_left,
                               bool (*has_glyph)(unsigned int)) {
        std::string result;
        std::array<char, 1536> line;  // for 1024 bytes, more than any text has
        for (;;) {
            const std::size_t end = std::min(text.find('\n'), text.size());
            result.append(line.data(),
                          order_text(text.substr(0, end), line, has_glyph, right_to_left));
            if (end == text.size()) {
                return result;
            }
            result += '\n';
            text.remove_prefix(end + 1);
        }
    }

    // True if the message is this English text. Finds the values that were put into it.
    static bool take_apart(std::string_view message, std::string_view pattern,
                           std::array<std::string_view, kMaxValues>& values) {
        std::size_t mark = pattern.rfind(kValueMark);
        if (mark == std::string_view::npos) {
            return message == pattern;
        }
        const std::string_view ending = pattern.substr(mark + kValueMark.size() + 1);
        if (!message.ends_with(ending)) {
            return false;
        }
        message.remove_suffix(ending.size());
        // From the end, because the path in front can hold anything, even ": ".
        for (;;) {
            std::string_view& value =
                values[static_cast<std::size_t>(pattern[mark + kValueMark.size()] - kFirstValue)];
            pattern = pattern.substr(0, mark);
            mark = pattern.rfind(kValueMark);
            if (mark == std::string_view::npos) {
                if (!message.starts_with(pattern)) {
                    return false;
                }
                value = message.substr(pattern.size());
                return true;
            }
            const std::string_view words = pattern.substr(mark + kValueMark.size() + 1);
            const std::size_t at = message.rfind(words);
            if (at == std::string_view::npos) {
                return false;
            }
            value = message.substr(at + words.size());
            message = message.substr(0, at);
        }
    }

    static bool is_name(std::string_view text) {
        return !text.empty() && text.size() <= kMaxNameSize && is_safe(text) &&
               text.find("##") == std::string_view::npos;
    }

    // For the terminal, which obeys control characters.
    static std::string printable(std::string_view text) {
        std::array<char, 64> safe;
        return {safe.data(), safe_text(text, safe)};
    }

    static LoadedLanguage store(const std::array<std::string, kTextCount>& texts) {
        LoadedLanguage result;
        std::size_t size = 0;
        for (std::size_t i = 0; i < kTextCount; ++i) {
            size += texts[i].size() * 2 + kNames[i].size() + 5;
        }
        result.storage.reserve(size);
        for (std::size_t i = 0; i < kTextCount; ++i) {
            result.texts[i].begin = static_cast<std::uint32_t>(result.storage.size());
            result.storage += texts[i];
            result.storage += '\0';
            result.texts[i].label = static_cast<std::uint32_t>(result.storage.size());
            result.storage += texts[i];
            result.storage += "###";
            result.storage += kNames[i];
            result.storage += '\0';
        }
        return result;
    }

    std::vector<Language> languages_;
    std::vector<std::string> contents_;  // of the same language in languages_
    std::array<std::string, kTextCount> english_;
    std::array<ValueNames, kTextCount> values_;  // views into the embedded file
    std::string current_;
    LoadedLanguage loaded_;
};

Catalog& catalog() {
    static Catalog instance;
    return instance;
}

// Never leaves a part of a letter at the end.
class Writer {
public:
    explicit Writer(FilledText& out) : out_(out) { out_[0] = '\0'; }

    void add(std::string_view text) {
        if (is_full_) {
            return;
        }
        std::size_t count = std::min(text.size(), out_.size() - 1 - size_);
        if (count < text.size()) {
            is_full_ = true;
            while (count > 0 && is_inside_letter(text[count])) {
                --count;
            }
        }
        std::copy_n(text.data(), count, out_.data() + size_);
        size_ += count;
        out_[size_] = '\0';
    }

private:
    FilledText& out_;
    std::size_t size_ = 0;
    bool is_full_ = false;
};

}  // namespace

const std::vector<Language>& languages() { return catalog().all(); }
const Language& current_language() { return catalog().current(); }

LanguageReport check_language(std::string_view content) {
    std::array<std::string, kTextCount> texts;
    return catalog().load(content, texts);
}

void add_language(std::string code, std::string content) {
    if (code != "en") {  // every other language falls back to this one
        catalog().add(std::move(code), std::move(content));
    }
}

std::string language_letters(std::string_view code) { return catalog().letters(code); }

bool use_language(std::string_view code, bool (*has_glyph)(unsigned int)) {
    return catalog().use(code, has_glyph);
}

std::string translate_message(std::string_view message, bool (*has_glyph)(unsigned int)) {
    return catalog().translate(message, has_glyph);
}

const char* tr(Text text) {
    const LoadedLanguage& loaded = catalog().loaded();
    return loaded.storage.data() + loaded.texts[static_cast<std::size_t>(text)].begin;
}

const char* tr_label(Text text) {
    const LoadedLanguage& loaded = catalog().loaded();
    return loaded.storage.data() + loaded.texts[static_cast<std::size_t>(text)].label;
}

template <typename... Values>
void TextValue::print(const char* format, Values... values) {
    const int length = std::snprintf(digits_.data(), digits_.size(), format, values...);
    size_ = std::min(static_cast<std::size_t>(std::max(length, 0)), digits_.size() - 1);
}

TextValue::TextValue(int number) { print("%d", number); }
TextValue::TextValue(std::int64_t number) { print("%" PRId64, number); }
TextValue::TextValue(std::uint32_t number) { print("%" PRIu32, number); }
TextValue::TextValue(std::uint64_t number) { print("%" PRIu64, number); }
TextValue::TextValue(double number, int decimals) { print("%.*f", decimals, number); }

TextValue TextValue::hex(std::uint64_t number, bool with_prefix) {
    TextValue value(0);
    value.print(with_prefix ? "0x%" PRIx64 : "%" PRIx64, number);
    return value;
}

FilledText fill_text(Text text, std::initializer_list<TextValue> values) {
    FilledText result;
    Writer writer(result);
    split(
        tr(text), [&](std::string_view part) { writer.add(part); },
        [&](std::size_t index) {
            if (index < values.size()) {
                writer.add(values.begin()[index].view());
            }
        });
    return result;
}

FilledText make_slider_format(Text text, const char* number_format) {
    // Twice the longest text and a number always fit, so no "%%" is ever cut in half.
    static_assert(std::tuple_size_v<FilledText> > kMaxTextSize * 2 + 32);
    FilledText result;
    Writer writer(result);
    split(
        tr(text),
        [&](std::string_view part) {
            for (const char& c : part) {
                writer.add(c == '%' ? std::string_view("%%") : std::string_view(&c, 1));
            }
        },
        [&](std::size_t) { writer.add(number_format); });
    return result;
}

}  // namespace tashdeb
