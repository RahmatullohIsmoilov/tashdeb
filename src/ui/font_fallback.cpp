#include "ui/font_fallback.hpp"

#include "backend/system_fonts.hpp"

#include <imgui_internal.h>  // ImTextCharFromUtf8

#include <algorithm>
#include <string>

namespace tashdeb {

namespace {

constexpr std::size_t kEnough = 256;  // to choose a font

}  // namespace

void FontFallback::need(std::string_view text) {
    ImFont* font = ImGui::GetIO().Fonts->Fonts[0];
    const char* const end = text.data() + text.size();
    for (const char* at = text.data(); at < end && !is_exhausted_ && missing_.size() < kEnough;) {
        if (static_cast<unsigned char>(*at) < 0x80) {
            ++at;
            continue;
        }
        unsigned int code = 0;
        at += std::max(ImTextCharFromUtf8(&code, at, end), 1);
        // Dear ImGui replaces what does not fit in 16 bits, and invalid bytes as well.
        if (code > 0xFFFF || code == IM_UNICODE_CODEPOINT_INVALID) {
            continue;
        }
        const auto character = static_cast<ImWchar>(code);
        if (!font->IsGlyphInFont(character) &&
            std::ranges::find(missing_, character) == missing_.end()) {
            missing_.push_back(character);
        }
    }
}

bool FontFallback::load() {
    if (missing_.empty()) {
        return false;
    }
    ImFontAtlas* atlas = ImGui::GetIO().Fonts;
    ImFont* font = atlas->Fonts[0];
    const std::vector<std::string> files = system_font_files();
    ImFontConfig config;
    config.MergeMode = true;
    config.DstFont = font;
    config.Flags = ImFontFlags_NoLoadError;
    bool is_changed = false;
    while (next_file_ < files.size() &&
           !std::ranges::all_of(missing_, [&](ImWchar c) { return font->IsGlyphInFont(c); })) {
        is_changed |=
            atlas->AddFontFromFileTTF(files[next_file_++].c_str(), 0.0F, &config) != nullptr;
    }
    is_exhausted_ = next_file_ == files.size();
    missing_.clear();
    return is_changed;
}

}  // namespace tashdeb
