#include "ui/outside_text.hpp"

#include "ui/safe_text.hpp"
#include "ui/text_order.hpp"

#include <imgui_internal.h>  // ImTextCharFromUtf8, the baseline of the line

#include <algorithm>

namespace tashdeb {

OutsideText::OutsideText(std::string_view text, FontFallback& fonts) {
    std::array<char, kSize> safe;
    const std::size_t length = safe_text(text, safe);
    length_ = order_text({safe.data(), length}, text_, [](unsigned int code) {
        return ImGui::GetFont()->IsGlyphInFont(static_cast<ImWchar>(code));
    });
    fonts.need({text_.data(), length_});
}

OutsideText OutsideText::ready(std::string_view text, FontFallback& fonts) {
    OutsideText result;
    result.length_ = std::min(text.size(), result.text_.size() - 1);
    while (result.length_ > 0 && result.length_ < text.size() &&
           (static_cast<unsigned char>(text[result.length_]) & 0xC0U) == 0x80) {
        --result.length_;  // no part of a letter at the end
    }
    std::copy_n(text.data(), result.length_, result.text_.data());
    result.text_[result.length_] = '\0';
    fonts.need({result.text_.data(), result.length_});
    return result;
}

template <typename DrawPiece>
float OutsideText::for_each_piece(DrawPiece draw_piece) const {
    const char* const end = text_.data() + length_;
    const char* piece = text_.data();
    const char* letter = piece;  // the one that marks belong to
    float x = 0;
    for (const char* at = piece; at < end;) {
        if (static_cast<unsigned char>(*at) < 0x80) {
            letter = at++;
            continue;
        }
        unsigned int code = 0;
        const char* const next = at + std::max(ImTextCharFromUtf8(&code, at, end), 1);
        if (!is_mark(code)) {
            letter = at;
            at = next;
            continue;
        }
        float letter_width = 0;
        if (piece < at) {
            draw_piece(x, piece, at);
            x += ImGui::CalcTextSize(piece, at).x;
            letter_width = ImGui::CalcTextSize(letter, at).x;
        }
        // Every further mark goes to the same place as the first one.
        const char* mark = at;
        for (; mark < end;) {
            const char* const behind = mark + std::max(ImTextCharFromUtf8(&code, mark, end), 1);
            if (!is_mark(code)) {
                break;
            }
            const ImFontGlyph* glyph = ImGui::GetFontBaked()->FindGlyph(static_cast<ImWchar>(code));
            const float middle = (glyph->X0 + glyph->X1) / 2;
            draw_piece(x - letter_width / 2 - middle, mark, behind);
            mark = behind;
        }
        at = mark;
        piece = mark;
        letter = mark;
    }
    if (piece < end) {
        draw_piece(x, piece, end);
        x += ImGui::CalcTextSize(piece, end).x;
    }
    return x;
}

float OutsideText::width() const {
    return for_each_piece([](float, const char*, const char*) {});
}

void OutsideText::draw(ImVec2 position, ImU32 color) const {
    ImDrawList* list = ImGui::GetWindowDrawList();
    for_each_piece([&](float x, const char* begin, const char* end) {
        list->AddText({position.x + x, position.y}, color, begin, end);
    });
}

void OutsideText::item(ImU32 color) const {
    const float baseline = ImGui::GetCurrentWindow()->DC.CurrLineTextBaseOffset;
    const ImVec2 at = ImGui::GetCursorScreenPos();
    draw({at.x, at.y + baseline}, color);
    ImGui::Dummy({width(), ImGui::GetTextLineHeight() + baseline});
}

}  // namespace tashdeb
