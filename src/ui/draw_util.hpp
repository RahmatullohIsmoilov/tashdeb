#pragma once

// Colors, names and small drawing helpers shared by the panels and the bit canvas.
#include "core/cpu_state.hpp"
#include "core/decoder.hpp"
#include "ui/language.hpp"

#include <imgui.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

namespace tashdeb {

constexpr ImU32 rgb(std::uint32_t hex, std::uint32_t alpha = 255) {
    return IM_COL32((hex >> 16) & 0xFF, (hex >> 8) & 0xFF, hex & 0xFF, alpha);
}

namespace color {
inline constexpr std::uint32_t kSlateHex = 0x0B1120;
inline constexpr std::uint32_t kCyanHex = 0x22D3EE;
inline constexpr std::uint32_t kAmberHex = 0xF59E0B;
inline constexpr ImU32 kCyan = rgb(kCyanHex);
inline constexpr ImU32 kAmber = rgb(kAmberHex);
inline constexpr ImU32 kText = rgb(0xE2E8F0);
inline constexpr ImU32 kMuted = rgb(0x94A3B8);
inline constexpr ImU32 kZero = rgb(0x56657D);
inline constexpr ImU32 kUnknown = rgb(0x334155);
inline constexpr ImU32 kRed = rgb(0xF87171);
inline constexpr ImU32 kGreen = rgb(0x34D399);
inline constexpr ImU32 kFlippedToZero = rgb(0xB77408);
}  // namespace color

inline constexpr std::array<const char*, kTrackedRegisterCount> kRegisterNames = {
    "RAX", "RCX", "RDX", "RBX", "RSP", "RBP", "RSI", "RDI", "R8",
    "R9",  "R10", "R11", "R12", "R13", "R14", "R15", "RIP", "RFLAGS"};

struct FlagName {
    const char* name;
    std::uint8_t bit;
};
inline constexpr std::array<FlagName, 6> kFlags = {{{"CF", rflags_bit::CF},
                                                    {"PF", rflags_bit::PF},
                                                    {"AF", rflags_bit::AF},
                                                    {"ZF", rflags_bit::ZF},
                                                    {"SF", rflags_bit::SF},
                                                    {"OF", rflags_bit::OF}}};

struct ByteField {
    Text name;
    ByteRange DecodedInstruction::* range;
    ImU32 text_color;
};
inline constexpr std::array<ByteField, 6> kFields = {
    {{Text::field_prefix, &DecodedInstruction::prefixes, rgb(0xA78BFA)},
     {Text::field_opcode, &DecodedInstruction::opcode, color::kCyan},
     {Text::field_modrm, &DecodedInstruction::modrm, color::kGreen},
     {Text::field_sib, &DecodedInstruction::sib, rgb(0xF472B6)},
     {Text::field_displacement, &DecodedInstruction::displacement, rgb(0x60A5FA)},
     {Text::field_immediate, &DecodedInstruction::immediate, rgb(0xFDE68A)}}};

inline const ByteField* field_of(const DecodedInstruction& instruction, std::size_t byte) {
    for (const ByteField& field : kFields) {
        const ByteRange range = instruction.*field.range;
        if (byte >= range.offset && byte < std::size_t{range.offset} + range.size) {
            return &field;
        }
    }
    return nullptr;
}

inline ImU32 with_alpha(ImU32 value, float alpha) {
    const auto a = static_cast<ImU32>(std::clamp(alpha, 0.0F, 1.0F) * 255.0F);
    return (value & ~static_cast<ImU32>(IM_COL32_A_MASK)) | (a << IM_COL32_A_SHIFT);
}

inline ImVec4 vec(ImU32 value) { return ImGui::ColorConvertU32ToFloat4(value); }

// Dear ImGui draws a character into its font texture when it is first used, which
// allocates memory. Doing it for all of them at once keeps later frames free of that.
inline void prepare_glyphs() {
    ImFontBaked* font = ImGui::GetFontBaked();
    for (ImWchar character = ' '; character <= '~'; ++character) {
        (void)font->FindGlyph(character);
    }
}

// Makes room for the text of the current window in advance, because the amount changes
// with every instruction. Allocates in the first frame only.
inline void reserve_text(int characters) {
    ImDrawList* draw = ImGui::GetWindowDrawList();
    draw->VtxBuffer.reserve(characters * 4);
    draw->IdxBuffer.reserve(characters * 6);
    draw->CmdBuffer.reserve(16);
    draw->_Path.reserve(64);  // the outline of one rounded rectangle
}

// The font is monospaced, so text can be placed by column.
inline float char_width() { return ImGui::CalcTextSize("0000000000000000").x / 16.0F; }

inline void text_at(ImVec2 position, ImU32 text_color, const char* begin,
                    const char* end = nullptr) {
    ImGui::GetWindowDrawList()->AddText(position, text_color, begin, end);
}

// "1 byte" or "8 bytes".
inline FilledText byte_count(std::uint32_t size) {
    return size == 1 ? filled<Text::one_byte>() : filled<Text::many_bytes>(size);
}

inline const char* flag_name(std::uint8_t bit) {
    const auto found = std::ranges::find(kFlags, bit, &FlagName::bit);
    return found == kFlags.end() ? "?" : found->name;
}

}  // namespace tashdeb
