#include "ui/text_order.hpp"

#include "ui/safe_text.hpp"

#include <imgui.h>
#include <imgui_internal.h>  // ImTextCharFromUtf8

#include <algorithm>
#include <array>
#include <cstdint>
#include <utility>

namespace tashdeb {
namespace {

// ---------------------------------------------------------------------------
// Joined Arabic letters
// ---------------------------------------------------------------------------

struct JoinedLetter {
    std::uint16_t letter;
    std::uint16_t alone;  // followed by: at the end, at the start, in the middle of a word
    std::uint8_t forms;   // 4, or 2 if it never joins the next letter, or 1 if it never joins
};

constexpr std::array<JoinedLetter, 64> kJoined = {{
    {0x0621, 0xFE80, 1}, {0x0622, 0xFE81, 2}, {0x0623, 0xFE83, 2}, {0x0624, 0xFE85, 2},
    {0x0625, 0xFE87, 2}, {0x0626, 0xFE89, 4}, {0x0627, 0xFE8D, 2}, {0x0628, 0xFE8F, 4},
    {0x0629, 0xFE93, 2}, {0x062A, 0xFE95, 4}, {0x062B, 0xFE99, 4}, {0x062C, 0xFE9D, 4},
    {0x062D, 0xFEA1, 4}, {0x062E, 0xFEA5, 4}, {0x062F, 0xFEA9, 2}, {0x0630, 0xFEAB, 2},
    {0x0631, 0xFEAD, 2}, {0x0632, 0xFEAF, 2}, {0x0633, 0xFEB1, 4}, {0x0634, 0xFEB5, 4},
    {0x0635, 0xFEB9, 4}, {0x0636, 0xFEBD, 4}, {0x0637, 0xFEC1, 4}, {0x0638, 0xFEC5, 4},
    {0x0639, 0xFEC9, 4}, {0x063A, 0xFECD, 4}, {0x0641, 0xFED1, 4}, {0x0642, 0xFED5, 4},
    {0x0643, 0xFED9, 4}, {0x0644, 0xFEDD, 4}, {0x0645, 0xFEE1, 4}, {0x0646, 0xFEE5, 4},
    {0x0647, 0xFEE9, 4}, {0x0648, 0xFEED, 2}, {0x0649, 0xFEEF, 2}, {0x064A, 0xFEF1, 4},
    {0x0671, 0xFB50, 2}, {0x0679, 0xFB66, 4}, {0x067A, 0xFB5E, 4}, {0x067B, 0xFB52, 4},
    {0x067E, 0xFB56, 4}, {0x0686, 0xFB7A, 4}, {0x0688, 0xFB88, 2}, {0x0691, 0xFB8C, 2},
    {0x0698, 0xFB8A, 2}, {0x06A4, 0xFB6A, 4}, {0x06A9, 0xFB8E, 4}, {0x06AD, 0xFBD3, 4},
    {0x06AF, 0xFB92, 4}, {0x06BA, 0xFB9E, 2}, {0x06BB, 0xFBA0, 4}, {0x06BE, 0xFBAA, 4},
    {0x06C0, 0xFBA4, 2}, {0x06C1, 0xFBA6, 4}, {0x06C5, 0xFBE0, 2}, {0x06C6, 0xFBD9, 2},
    {0x06C7, 0xFBD7, 2}, {0x06C8, 0xFBDB, 2}, {0x06C9, 0xFBE2, 2}, {0x06CB, 0xFBDE, 2},
    {0x06CC, 0xFBFC, 4}, {0x06D0, 0xFBE4, 4}, {0x06D2, 0xFBAE, 2}, {0x06D3, 0xFBB0, 2},
}};

constexpr unsigned int kStretch = 0x0640;    // joins on both sides, looks the same
constexpr unsigned int kNonJoiner = 0x200C;  // safe_text() keeps it only where it shows

const JoinedLetter* find_letter(unsigned int code) {
    const auto found = std::ranges::lower_bound(kJoined, code, {}, &JoinedLetter::letter);
    return found != kJoined.end() && found->letter == code ? &*found : nullptr;
}

bool joins_previous(unsigned int code) {
    const JoinedLetter* letter = find_letter(code);
    return code == kStretch || (letter != nullptr && letter->forms > 1);
}

// The one form that LAM and ALEF share, when ALEF comes right behind.
unsigned int lam_alef(unsigned int alef) {
    switch (alef) {
        case 0x0622: return 0xFEF5;
        case 0x0623: return 0xFEF7;
        case 0x0625: return 0xFEF9;
        case 0x0627: return 0xFEFB;
        default: return 0;
    }
}

// ---------------------------------------------------------------------------
// Direction
// ---------------------------------------------------------------------------

enum class Kind : std::uint8_t { Left, Right, Arabic, Number, ArabicNumber, Neutral };

Kind kind_of(unsigned int code) {
    const auto in = [code](unsigned int first, unsigned int last) {
        return code >= first && code <= last;
    };
    if (in('0', '9') || in(0x06F0, 0x06F9)) {
        return Kind::Number;
    }
    if (in(0x0660, 0x0669) || in(0x066B, 0x066C)) {
        return Kind::ArabicNumber;
    }
    if (in(0x0590, 0x05FF) || in(0x07C0, 0x085F) || in(0xFB1D, 0xFB4F)) {
        return Kind::Right;
    }
    if (in(0x0600, 0x07BF) || in(0x0860, 0x08FF) || in(0xFB50, 0xFDFF) || in(0xFE70, 0xFEFE)) {
        return Kind::Arabic;
    }
    if (code < 0x80) {
        return in('A', 'Z') || in('a', 'z') ? Kind::Left : Kind::Neutral;
    }
    const bool is_sign = in(0x80, 0xA9) || in(0xAB, 0xB4) || in(0xB6, 0xB9) || in(0xBB, 0xBF) ||
                         code == 0xD7 || code == 0xF7 || in(0x2000, 0x2BFF) ||
                         in(0x3000, 0x3004) || in(0x3008, 0x3020) || in(0xFF01, 0xFF0F);
    return is_sign ? Kind::Neutral : Kind::Left;
}

unsigned int mirrored(unsigned int code) {
    constexpr std::string_view kPairs = "()[]{}<>";
    const std::size_t index = code < 0x80 ? kPairs.find(static_cast<char>(code)) : kPairs.npos;
    return index == kPairs.npos ? code : static_cast<unsigned char>(kPairs[index ^ 1U]);
}

struct Letter {
    std::uint32_t code = 0;
    Kind kind = Kind::Neutral;
    std::uint8_t level = 0;  // odd runs from right to left
};

bool is_opening(unsigned int code) { return code == '(' || code == '[' || code == '{'; }

// The bracket that closes the one at `opening`, or the size of the name.
std::size_t find_closing(std::span<const Letter> name, std::size_t opening) {
    std::array<unsigned int, 63> awaited;
    std::size_t depth = 0;
    for (std::size_t i = opening; i < name.size(); ++i) {
        const unsigned int code = name[i].code;
        if (name[i].kind == Kind::Neutral && is_opening(code)) {
            if (depth == awaited.size()) {
                break;
            }
            awaited[depth++] = mirrored(code);
            continue;
        }
        for (std::size_t k = depth; k-- > 0;) {
            if (awaited[k] == code) {
                if (k == 0) {
                    return i;
                }
                depth = k;  // brackets in between that nobody closed
                break;
            }
        }
    }
    return name.size();
}

// A name between two separators, or a sentence. What it holds never moves out of it.
// `base` is the direction of the whole: Left or Right.
void order_name(std::span<Letter> name, Kind base) {
    // Marks belong to their letter. Digits behind an Arabic letter are Arabic ones, and
    // behind a Latin letter they are part of its word.
    Kind strong = base;
    for (std::size_t i = 0; i < name.size(); ++i) {
        Kind& kind = name[i].kind;
        if (is_mark(name[i].code)) {
            kind = i > 0 ? name[i - 1].kind : Kind::Neutral;
        } else if (kind == Kind::Number && strong == Kind::Arabic) {
            kind = Kind::ArabicNumber;
        }
        if (kind <= Kind::Arabic) {
            strong = kind;
        }
    }
    // One separator between two numbers of a kind is part of the number.
    for (std::size_t i = 1; i + 1 < name.size(); ++i) {
        const std::uint32_t code = name[i].code;
        const Kind before = name[i - 1].kind;
        const bool both = code == '.' || code == ',' || code == ':';
        const bool plain = code == '-' || code == '+';
        if (name[i + 1].kind == before &&
            ((before == Kind::Number && (both || plain)) ||
             (before == Kind::ArabicNumber && both))) {
            name[i].kind = before;
        }
    }
    strong = base;
    for (Letter& letter : name) {
        if (letter.kind <= Kind::Arabic) {
            strong = letter.kind;
        } else if (letter.kind == Kind::Number && strong == Kind::Left) {
            letter.kind = Kind::Left;
        }
    }
    // A pair of brackets stays a pair. It goes with the text inside, if that has the
    // direction of the whole name or if the text in front agrees.
    for (std::size_t i = 0; i < name.size(); ++i) {
        if (name[i].kind != Kind::Neutral || !is_opening(name[i].code)) {
            continue;
        }
        const std::size_t end = find_closing(name, i);
        if (end == name.size()) {
            continue;
        }
        const auto inside = name.subspan(i + 1, end - i - 1);
        const auto is_left = [](const Letter& letter) { return letter.kind == Kind::Left; };
        const auto is_other = [](const Letter& letter) {
            return letter.kind != Kind::Left && letter.kind != Kind::Neutral;
        };
        const bool has_left = std::ranges::any_of(inside, is_left);
        const bool has_right = std::ranges::any_of(inside, is_other);
        if (base == Kind::Left ? has_left : has_right) {
            name[i].kind = name[end].kind = base;
        } else if (has_left || has_right) {
            const Kind opposite = base == Kind::Left ? Kind::Right : Kind::Left;
            std::size_t before = i;
            while (before > 0 && name[before - 1].kind == Kind::Neutral) {
                --before;
            }
            const bool agrees = before > 0 && (base == Kind::Left ? is_other(name[before - 1])
                                                                  : is_left(name[before - 1]));
            name[i].kind = name[end].kind = agrees ? opposite : base;
        }
    }
    // Signs and spaces between two pieces that run against the whole go along with them.
    for (std::size_t i = 0; i < name.size();) {
        std::size_t end = i;
        while (end < name.size() && name[end].kind == Kind::Neutral) {
            ++end;
        }
        Kind kind = base;
        if (i > 0 && end < name.size() &&
            (name[i - 1].kind == Kind::Left) == (name[end].kind == Kind::Left)) {
            kind = name[end].kind == Kind::Left ? Kind::Left : Kind::Right;
        }
        for (std::size_t k = i; k < end; ++k) {
            name[k].kind = kind;
        }
        i = std::max(end, i + 1);
    }
    for (Letter& letter : name) {
        const bool is_number = letter.kind == Kind::Number || letter.kind == Kind::ArabicNumber;
        const std::uint8_t left_level = base == Kind::Left ? 0 : 2;
        letter.level = letter.kind == Kind::Left ? left_level : (is_number ? 2 : 1);
        if (letter.level == 1) {
            letter.code = mirrored(letter.code);
        }
    }
    for (const int level : {2, 1}) {
        for (std::size_t i = 0; i < name.size();) {
            std::size_t end = i;
            while (end < name.size() && name[end].level >= level) {
                ++end;
            }
            std::ranges::reverse(name.subspan(i, end - i));
            i = std::max(end, i + 1);
        }
    }
    // Where the order was turned an odd number of times, marks stand in front of their
    // letter now. They are drawn over the one before them.
    for (std::size_t i = 0; i < name.size();) {
        std::size_t end = i;
        while (end < name.size() && name[end].level == 1 && is_mark(name[end].code)) {
            ++end;
        }
        if (end > i && end < name.size() && name[end].level == 1) {
            std::ranges::reverse(name.subspan(i, end - i + 1));
        }
        i = std::max(end, i) + 1;
    }
}

bool is_separator(unsigned int code) { return code == '/' || code == '\\'; }

}  // namespace

bool keeps_non_joiner(unsigned int before, unsigned int after) {
    const JoinedLetter* letter = find_letter(before);
    return letter != nullptr && letter->forms == 4 && joins_previous(after);
}

bool has_right_to_left(std::string_view text) {
    const char* const end = text.data() + text.size();
    for (const char* at = text.data(); at < end;) {
        if (static_cast<unsigned char>(*at) < 0x80) {
            ++at;
            continue;
        }
        unsigned int code = 0;
        at += std::max(ImTextCharFromUtf8(&code, at, end), 1);
        const Kind kind = kind_of(code);
        if (kind == Kind::Right || kind == Kind::Arabic || kind == Kind::ArabicNumber) {
            return true;
        }
    }
    return false;
}

std::size_t order_text(std::string_view text, std::span<char> out,
                       bool (*has_glyph)(unsigned int code), bool is_right_to_left) {
    if (out.empty()) {
        return 0;
    }
    if (!has_right_to_left(text)) {
        const std::size_t length = std::min(text.size(), out.size() - 1);
        std::ranges::copy(text.substr(0, length), out.begin());
        out[length] = '\0';
        return length;
    }
    std::array<Letter, kMaxOrdered> letters;
    std::size_t count = 0;
    const char* const end = text.data() + text.size();
    for (const char* at = text.data(); at < end && count < letters.size(); ++count) {
        unsigned int code = 0;
        at += std::max(ImTextCharFromUtf8(&code, at, end), 1);
        letters[count].code = code;
    }

    // Join the letters, from the first to the last. Marks in between do not matter.
    std::size_t kept = 0;
    bool previous_joins = false;
    for (std::size_t i = 0; i < count; ++i) {
        unsigned int code = letters[i].code;
        if (code == kNonJoiner) {
            previous_joins = false;
            continue;  // seen as the gap that it makes
        }
        if (!is_mark(code)) {
            const JoinedLetter* letter = find_letter(code);
            std::size_t next = i + 1;
            while (next < count && is_mark(letters[next].code)) {
                ++next;
            }
            const unsigned int following = next < count ? letters[next].code : 0;
            const bool joins_before = previous_joins && joins_previous(code);
            const unsigned int both = code == 0x0644 && next == i + 1 ? lam_alef(following) : 0;
            if (both != 0 && has_glyph(both + (joins_before ? 1U : 0U))) {
                code = both + (joins_before ? 1U : 0U);
                previous_joins = false;
                ++i;
            } else {
                const bool can_join = code == kStretch || (letter != nullptr && letter->forms == 4);
                const bool joins_after = can_join && joins_previous(following);
                if (letter != nullptr) {
                    const unsigned int form =
                        letter->alone + (joins_before ? 1U : 0U) + (joins_after ? 2U : 0U);
                    code = has_glyph(form) ? form : code;
                }
                previous_joins = joins_after;
            }
        }
        letters[kept++].code = code;
    }
    for (Letter& letter : std::span(letters).first(kept)) {
        letter.kind = kind_of(letter.code);
    }

    std::size_t start = 0;
    for (std::size_t i = 0; i <= kept; ++i) {
        if (i == kept || (!is_right_to_left && is_separator(letters[i].code))) {
            order_name(std::span(letters).subspan(start, i - start),
                       is_right_to_left ? Kind::Right : Kind::Left);
            start = i + 1;
        }
    }

    std::size_t length = 0;
    for (const Letter& letter : std::span(letters).first(kept)) {
        std::array<char, 5> bytes{};
        const std::string_view encoded(
            bytes.data(), static_cast<std::size_t>(ImTextCharToUtf8(bytes.data(), letter.code)));
        if (length + encoded.size() + 1 > out.size()) {
            break;
        }
        std::ranges::copy(encoded, out.begin() + static_cast<std::ptrdiff_t>(length));
        length += encoded.size();
    }
    out[length] = '\0';
    return length;
}

}  // namespace tashdeb
