#include "ui/file_browser.hpp"

#include "ui/draw_util.hpp"
#include "ui/language.hpp"
#include "ui/safe_text.hpp"

#include <imgui.h>
#include <imgui_internal.h>  // ImTextCharFromUtf8

#include <algorithm>
#include <string_view>
#include <utility>

namespace tashdeb {
namespace {

// Draws the end of a long path on one line, because the end says more than the start.
void draw_path(std::string_view path, FontFallback& fonts) {
    constexpr std::size_t kShown = 512;
    if (path.size() > kShown) {
        path.remove_prefix(path.size() - kShown);
        while (!path.empty() && (static_cast<unsigned char>(path.front()) & 0xC0U) == 0x80) {
            path.remove_prefix(1);  // the rest of a letter that was cut
        }
    }
    std::array<char, kShown + 1> text;
    const std::size_t length = safe_text(path, text);
    fonts.need({text.data(), length});
    const char* begin = text.data();
    const char* const end = begin + length;
    const float room = ImGui::GetContentRegionAvail().x;
    float width = ImGui::CalcTextSize(begin, end).x;
    if (width > room || path.size() == kShown) {
        const float dots = ImGui::CalcTextSize("...").x;
        while (begin < end && width + dots > room) {
            unsigned int code = 0;
            const char* next = begin + std::max(ImTextCharFromUtf8(&code, begin, end), 1);
            width -= ImGui::CalcTextSize(begin, next).x;
            begin = next;
        }
        ImGui::TextUnformatted("...");
        ImGui::SameLine(0, 0);
    }
    ImGui::TextUnformatted(begin, end);
}

void draw_folder_icon(ImVec2 at, float size) {
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const float top = at.y + size * 0.15F;
    draw->AddRectFilled({at.x, top}, {at.x + size * 0.45F, top + size * 0.3F}, color::kAmber);
    draw->AddRectFilled({at.x, top + size * 0.14F}, {at.x + size, top + size * 0.74F},
                        color::kAmber);
}

}  // namespace

const FolderEntry* FileBrowser::selected() const noexcept {
    return selected_ < rows_.size() ? &listing_.entries[rows_[selected_]] : nullptr;
}

void FileBrowser::open(const std::string& path) {
    must_open_ = true;
    is_open_ = true;
    go_to(path.empty() ? "." : path);
}

void FileBrowser::forget() {
    is_open_ = false;
    loader_.cancel();
    listing_ = {};  // a big folder should not take memory while nobody looks at it
    rows_ = {};
    selected_ = kNone;
}

void FileBrowser::go_to(const std::string& path, std::string select) {
    loader_.request(path);
    select_next_ = std::move(select);
    seconds_loading_ = 0;
}

void FileBrowser::go_up() {
    if (!listing_.parent) {
        return;
    }
    // The folder that is left stays highlighted. A drive is listed by its whole path.
    const std::string& folder = listing_.folder;
    const std::size_t separator = folder.find_last_of("/\\");
    const bool is_drive = separator == std::string::npos || separator + 1 == folder.size();
    go_to(*listing_.parent, is_drive ? folder : folder.substr(separator + 1));
}

void FileBrowser::receive_listing() {
    auto arrived = loader_.take();
    if (!arrived) {
        return;
    }
    listing_ = std::move(*arrived);
    filter_[0] = '\0';
    ++visit_;
    focus_filter_ = true;
    path_too_long_ = false;
    rows_.clear();
    rows_.reserve(listing_.entries.size());  // so typing does not allocate
    apply_filter();
    const std::string& name = select_next_.empty() ? listing_.file : select_next_;
    const auto found = std::ranges::find_if(
        rows_, [&](std::size_t entry) { return listing_.entries[entry].name == name; });
    select(found != rows_.end() ? static_cast<std::size_t>(found - rows_.begin()) : kNone);
}

void FileBrowser::apply_filter() {
    const std::string wanted = small_letters(filter_.data());
    rows_.clear();
    for (std::size_t i = 0; i < listing_.entries.size(); ++i) {
        const std::string& name = listing_.entries[i].name;
        // Hidden ones appear when a dot is typed, or when the user comes from there.
        const bool is_hidden = name.starts_with('.') && !wanted.starts_with('.') &&
                               name != select_next_ && name != listing_.file;
        if (!is_hidden && listing_.entries[i].key.find(wanted) != std::string::npos) {
            rows_.push_back(i);
        }
    }
    select(wanted.empty() ? kNone : 0);
}

void FileBrowser::select(std::size_t row) {
    selected_ = row;
    scroll_to_selected_ = true;
    path_too_long_ = false;
}

std::optional<std::string> FileBrowser::confirm() {
    const FolderEntry* entry = selected();
    if (entry == nullptr) {
        return std::nullopt;
    }
    std::string path = join_path(listing_.folder, entry->name);
    if (entry->is_folder) {
        go_to(path);
        return std::nullopt;
    }
    path_too_long_ = path.size() >= kPathSize;
    if (path_too_long_) {
        return std::nullopt;
    }
    return path;
}

void FileBrowser::handle_keys() {
    if (rows_.empty()) {
        return;
    }
    const std::size_t last = rows_.size() - 1;
    if (ImGui::IsKeyPressed(ImGuiKey_DownArrow)) {
        select(selected_ == kNone ? 0 : std::min(selected_ + 1, last));
    }
    if (ImGui::IsKeyPressed(ImGuiKey_UpArrow)) {
        select(selected_ == kNone ? last : selected_ - std::min<std::size_t>(selected_, 1));
    }
}

void FileBrowser::draw_places() {
    ImGui::BeginDisabled(!listing_.parent);
    if (ImGui::Button(tr_label(Text::up))) {
        go_up();
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button(tr_label(Text::home))) {
        go_to(kHomeFolder);
    }
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    if (listing_.folder.empty()) {
        ImGui::TextUnformatted(tr(Text::drives));
    } else {
        draw_path(listing_.folder, fonts_);
    }
}

bool FileBrowser::draw_entries(float height) {
    bool is_double_clicked = false;
    if (ImGui::BeginChild("entries", {0, height}, ImGuiChildFlags_Borders)) {
        const float size = ImGui::GetTextLineHeight();
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(rows_.size()), ImGui::GetTextLineHeightWithSpacing());
        if (scroll_to_selected_ && selected_ < rows_.size()) {
            clipper.IncludeItemByIndex(static_cast<int>(selected_));
        }
        while (clipper.Step()) {
            for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                const auto row = static_cast<std::size_t>(i);
                const FolderEntry& entry = listing_.entries[rows_[row]];
                const ImVec2 at = ImGui::GetCursorScreenPos();
                ImGui::PushID(i);
                // The name is drawn separately, because "##" in a label has a meaning.
                if (ImGui::Selectable("##entry", row == selected_,
                                      ImGuiSelectableFlags_AllowDoubleClick)) {
                    select(row);
                    scroll_to_selected_ = false;  // it is in view already
                    is_double_clicked = ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
                }
                if (scroll_to_selected_ && row == selected_) {
                    ImGui::SetScrollHereY();
                    scroll_to_selected_ = false;
                }
                ImGui::PopID();
                if (entry.is_folder) {
                    draw_folder_icon(at, size);
                }
                std::array<char, 1024> name;  // no system allows longer ones
                fonts_.need({name.data(), safe_text(entry.name, name)});
                text_at({at.x + size * 1.5F, at.y}, color::kText, name.data());
            }
        }
    }
    ImGui::EndChild();
    return is_double_clicked;
}

void FileBrowser::draw_status() const {
    ImGui::AlignTextToFramePadding();
    if (path_too_long_) {
        ImGui::TextColored(vec(color::kRed), "%s", tr(Text::path_too_long));
    } else if (loader_.is_loading() && seconds_loading_ > 0.3F) {
        ImGui::TextDisabled("%s", tr(Text::opening_folder));
    } else if (listing_.error == FolderError::AccessDenied) {
        ImGui::TextColored(vec(color::kRed), "%s", tr(Text::no_access));
    } else if (listing_.error == FolderError::Unreadable) {
        ImGui::TextColored(vec(color::kRed), "%s", tr(Text::unreadable));
    } else if (rows_.empty() && !loader_.is_loading()) {
        ImGui::TextDisabled("%s",
                            tr(filter_[0] != '\0' ? Text::no_match : Text::empty_folder));
    } else {
        ImGui::TextDisabled("%s", tr(listing_.is_cut ? Text::too_many_entries
                                                     : Text::folders_and_programs));
    }
}

std::optional<std::string> FileBrowser::draw() {
    if (!is_open_) {
        return std::nullopt;
    }
    const char* title = tr_label(Text::choose_program);
    if (std::exchange(must_open_, false)) {
        ImGui::OpenPopup(title);
    }
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->GetWorkCenter(), ImGuiCond_Appearing, {0.5F, 0.5F});
    ImGui::SetNextWindowSize({std::min(char_width() * 84, viewport->WorkSize.x * 0.92F),
                              std::min(ImGui::GetFrameHeight() * 21, viewport->WorkSize.y * 0.9F)},
                             ImGuiCond_Appearing);
    bool stays = true;
    if (!ImGui::BeginPopupModal(title, &stays,
                                ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoCollapse)) {
        forget();
        return std::nullopt;
    }
    seconds_loading_ += ImGui::GetIO().DeltaTime;
    receive_listing();
    draw_places();

    if (std::exchange(focus_filter_, false)) {
        ImGui::SetKeyboardFocusHere();
    }
    ImGui::PushID(visit_);
    ImGui::SetNextItemWidth(-1);
    if (ImGui::InputTextWithHint("##filter", tr(Text::filter_hint), filter_.data(),
                                 filter_.size())) {
        fonts_.need(filter_.data());
        apply_filter();
    }
    ImGui::PopID();

    handle_keys();
    bool is_confirmed = draw_entries(-ImGui::GetFrameHeightWithSpacing());

    const float padding = ImGui::GetStyle().FramePadding.x * 2;
    const float buttons = ImGui::CalcTextSize(tr(Text::open)).x +
                          ImGui::CalcTextSize(tr(Text::cancel)).x +
                          padding * 2 + ImGui::GetStyle().ItemSpacing.x;
    draw_status();
    ImGui::SameLine(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - buttons);
    ImGui::BeginDisabled(selected() == nullptr);
    is_confirmed |= ImGui::Button(tr_label(Text::open));
    ImGui::EndDisabled();
    ImGui::SameLine();
    const bool is_cancelled = ImGui::Button(tr_label(Text::cancel)) || !stays ||
                              ImGui::IsKeyPressed(ImGuiKey_Escape, false);
    is_confirmed |= ImGui::IsKeyPressed(ImGuiKey_Enter, false) ||
                    ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false);

    std::optional<std::string> picked;
    if (is_confirmed && !is_cancelled) {
        picked = confirm();
    }
    if (picked || is_cancelled) {
        ImGui::CloseCurrentPopup();
        forget();
    }
    ImGui::EndPopup();
    return picked;
}

}  // namespace tashdeb
