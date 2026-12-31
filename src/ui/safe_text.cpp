#include "ui/safe_text.hpp"

#include "ui/text_order.hpp"

#include <imgui.h>
#include <imgui_internal.h>  // ImTextCharFromUtf8

#include <algorithm>
#include <array>

namespace tashdeb {
namespace {

struct Range {
    unsigned int first;
    unsigned int last;
};

// Control characters, and those that draw nothing or turn the direction around.
constexpr std::array<Range, 17> kUnsafe = {{{0x0000, 0x001F}, {0x007F, 0x009F}, {0x00AD, 0x00AD},
                                            {0x034F, 0x034F}, {0x061C, 0x061C}, {0x115F, 0x1160},
                                            {0x17B4, 0x17B5}, {0x180B, 0x180F}, {0x200B, 0x200F},
                                            {0x2028, 0x202E}, {0x2060, 0x206F}, {0x3164, 0x3164},
                                            {0xFE00, 0xFE0F}, {0xFEFF, 0xFEFF}, {0xFFA0, 0xFFA0},
                                            {0xFFF0, 0xFFFF}, {0xE0000, 0xE0FFF}}};

// Marks that are drawn over the letter in front of them.
constexpr std::array<Range, 33> kMarks = {
    {{0x0300, 0x036F}, {0x0483, 0x0489}, {0x0591, 0x05BD}, {0x05BF, 0x05BF}, {0x05C1, 0x05C2},
     {0x05C4, 0x05C5}, {0x05C7, 0x05C7}, {0x0610, 0x061A}, {0x064B, 0x065F}, {0x0670, 0x0670},
     {0x06D6, 0x06DC}, {0x06DF, 0x06E4}, {0x06E7, 0x06E8}, {0x06EA, 0x06ED}, {0x0711, 0x0711},
     {0x0730, 0x074A}, {0x07A6, 0x07B0}, {0x07EB, 0x07F3}, {0x0816, 0x082D}, {0x0859, 0x085B},
     {0x08CA, 0x0903}, {0x093A, 0x094F}, {0x0E31, 0x0E31}, {0x0E34, 0x0E3A}, {0x0E47, 0x0E4E},
     {0x0EB1, 0x0EBC}, {0x0EC8, 0x0ECE}, {0x1AB0, 0x1AFF}, {0x1DC0, 0x1DFF}, {0x20D0, 0x20FF},
     {0x302A, 0x302F}, {0x3099, 0x309A}, {0xFE20, 0xFE2F}}};

template <std::size_t N>
bool is_in(const std::array<Range, N>& ranges, unsigned int code) {
    const auto found = std::ranges::lower_bound(ranges, code, {}, &Range::last);
    return found != ranges.end() && found->first <= code;
}

}  // namespace

bool is_mark(unsigned int code) { return is_in(kMarks, code); }

std::size_t safe_text(std::string_view text, std::span<char> out) {
    constexpr std::string_view kCut = "...";
    constexpr int kMarksPerLetter = 2;
    if (out.empty()) {
        return 0;
    }
    std::size_t length = 0;
    std::size_t cut_at = 0;  // the last place where "..." still fits
    int marks = 0;
    unsigned int previous = 0;  // the last one that is not a mark
    const char* const end = text.data() + text.size();
    for (const char* at = text.data(); at < end;) {
        unsigned int code = 0;
        const int size = std::max(ImTextCharFromUtf8(&code, at, end), 1);
        const std::string_view letter(at, static_cast<std::size_t>(size));
        at += size;
        bool is_unsafe = is_in(kUnsafe, code);
        if (code == 0x200C && at < end) {
            unsigned int next = 0;
            (void)ImTextCharFromUtf8(&next, at, end);
            is_unsafe = !keeps_non_joiner(previous, next);
        }
        std::string_view shown = is_unsafe ? "?" : letter;
        if (is_mark(code)) {
            ++marks;
            if (marks > kMarksPerLetter) {
                if (marks > kMarksPerLetter + 1) {
                    continue;  // one "?" stands for all of them
                }
                shown = "?";
            }
        } else {
            marks = 0;
            previous = code;
        }
        if (length + shown.size() + 1 > out.size()) {
            length = cut_at;
            for (const char c : kCut.substr(0, out.size() - 1 - length)) {
                out[length++] = c;
            }
            break;
        }
        std::ranges::copy(shown, out.begin() + static_cast<std::ptrdiff_t>(length));
        length += shown.size();
        if (length + kCut.size() + 1 <= out.size()) {
            cut_at = length;
        }
    }
    out[length] = '\0';
    return length;
}

}  // namespace tashdeb
