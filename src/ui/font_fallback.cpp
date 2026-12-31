#include "ui/font_fallback.hpp"

#include <imgui_internal.h>  // ImTextCharFromUtf8, the font cache

#include <algorithm>
#include <cstddef>
#include <string>
#include <utility>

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
    bool is_changed = discard_old_letters();
    if (missing_.empty()) {
        return is_changed;
    }
    ImFontAtlas* atlas = ImGui::GetIO().Fonts;
    ImFont* font = atlas->Fonts[0];
    const std::vector<SystemFont> names = system_fonts();
    ImFontConfig config;
    config.MergeMode = true;
    config.DstFont = font;
    config.FontDataOwnedByAtlas = false;
    while (next_file_ < names.size() &&
           !std::ranges::all_of(missing_, [&](ImWchar c) { return font->IsGlyphInFont(c); })) {
        const SystemFont& wanted = names[next_file_++];
        MappedFile file(wanted.file);
        config.ExtraSizeScale = wanted.scale;
        if (file.bytes().size() < 1024) {
            continue;  // not there
        }
        // Dear ImGui only reads it, although it asks for a pointer that could write.
        void* data = const_cast<std::byte*>(file.bytes().data());
        if (atlas->AddFontFromMemoryTTF(data, static_cast<int>(file.bytes().size()), 0.0F,
                                        &config) != nullptr) {
            files_.push_back(std::move(file));
            is_changed = true;
        }
    }
    is_exhausted_ = next_file_ == names.size();
    missing_.clear();
    return is_changed;
}

// Every character that was ever drawn stays in the font texture. Chinese has so many that
// a look through a few folders would fill it.
bool FontFallback::discard_old_letters() {
    constexpr float kMaxPixels = 1024.0F * 512.0F;  // 4 bytes each; twice what a list shows
    ImFontAtlas* atlas = ImGui::GetIO().Fonts;
    const float scale = std::max(ImGui::GetStyle().FontScaleDpi, 1.0F);
    const auto pixels = static_cast<float>(atlas->TexData->Width) *
                        static_cast<float>(atlas->TexData->Height);
    const double now = ImGui::GetTime();
    if (pixels <= kMaxPixels * scale * scale || now - last_cleaned_ < 2) {
        return false;
    }
    last_cleaned_ = now;
    ImFontAtlasBuildDiscardBakes(atlas, 0);
    atlas->CompactCache();
    return true;
}

}  // namespace tashdeb
