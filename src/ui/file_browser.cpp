#include "ui/file_browser.hpp"

#include "ui/draw_util.hpp"
#include "ui/language.hpp"
#include "ui/outside_text.hpp"

#include <imgui.h>
#include <imgui_internal.h>  // ImTextCharToUtf8, ScrollToItem

#include <algorithm>
#include <string_view>
#include <utility>

namespace tashdeb {
namespace {

constexpr ImGuiMouseButton kMouseBack = 3;  // the buttons at the side of a mouse
constexpr ImGuiMouseButton kMouseForward = 4;
constexpr ImU32 kSelectedRow = rgb(0x1D4ED8);
constexpr ImU32 kRowUnderMouse = rgb(0x17283F);

// Draws the end of a long path on one line, because the end says more than the start.
void draw_path(std::string_view path, FontFallback& fonts) {
    const auto end_of_path = [path](std::size_t dropped) {
        while (dropped < path.size() &&
               (static_cast<unsigned char>(path[dropped]) & 0xC0U) == 0x80) {
            ++dropped;  // the rest of a letter that was cut
        }
        return path.substr(dropped);
    };
    const float room = ImGui::GetContentRegionAvail().x;
    std::size_t dropped = path.size() - std::min<std::size_t>(path.size(), 512);
    if (dropped > 0 || OutsideText(path, fonts).width() > room) {
        const float dots = ImGui::CalcTextSize("...").x;
        std::size_t enough = path.size();
        while (dropped < enough) {
            const std::size_t middle = dropped + (enough - dropped) / 2;
            if (OutsideText(end_of_path(middle), fonts).width() + dots <= room) {
                enough = middle;
            } else {
                dropped = middle + 1;
            }
        }
        ImGui::TextUnformatted("...");
        ImGui::SameLine(0, 0);
    }
    OutsideText(end_of_path(dropped), fonts).item(color::kText);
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
    history_ = {};
    position_ = 0;
    typed_.clear();
}

void FileBrowser::go_to(const std::string& path, std::string select) {
    remember_selected();
    is_new_visit_ = true;
    load(path, std::move(select));
}

bool FileBrowser::can_go(int steps) const noexcept {
    return steps < 0 ? position_ > 0 : position_ + 1 < history_.size();
}

void FileBrowser::go_through_history(int steps) {
    if (!can_go(steps)) {
        return;
    }
    remember_selected();
    position_ = steps < 0 ? position_ - 1 : position_ + 1;
    is_new_visit_ = false;
    load(history_[position_].folder, history_[position_].selected);
}

void FileBrowser::remember_selected() {
    // While another folder is loading, the list still shows the one before.
    if (position_ < history_.size() && history_[position_].folder == listing_.folder) {
        const FolderEntry* entry = selected();
        history_[position_].selected = entry != nullptr ? entry->name : std::string();
    }
}

// The history changes when a new folder arrives, because only then its path is certain.
void FileBrowser::receive_visit() {
    constexpr std::size_t kMaxVisits = 100;
    if (is_new_visit_ && !history_.empty() && history_[position_].folder == listing_.folder) {
        return;  // the same folder again
    }
    if (is_new_visit_) {
        if (!history_.empty()) {
            history_.resize(position_ + 1);
        }
        if (history_.size() == kMaxVisits) {
            history_.erase(history_.begin());
        }
        history_.push_back({listing_.folder, {}});
        position_ = history_.size() - 1;
    } else {
        history_[position_].folder = listing_.folder;  // it may have been deleted meanwhile
    }
}

void FileBrowser::load(const std::string& path, std::string select) {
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
    receive_visit();
    typed_.clear();
    filter_[0] = '\0';
    ++visit_;
    path_too_long_ = false;
    rows_.clear();
    rows_.reserve(listing_.entries.size());  // so typing does not allocate
    apply_filter();
    const std::string& name = select_next_.empty() ? listing_.file : select_next_;
    const auto found = std::ranges::find_if(
        rows_, [&](std::size_t entry) { return listing_.entries[entry].name == name; });
    if (found != rows_.end()) {
        select(static_cast<std::size_t>(found - rows_.begin()));
    }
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
    select(rows_.empty() ? kNone : 0);
    is_preselected_ = true;
}

void FileBrowser::select(std::size_t row) {
    selected_ = row;
    scroll_to_selected_ = true;
    is_preselected_ = false;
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
    if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_F)) {
        focus_filter_ = true;
    }
    if (ImGui::IsKeyChordPressed(ImGuiMod_Alt | ImGuiKey_LeftArrow) ||
        ImGui::IsMouseClicked(kMouseBack) ||
        (!is_searching_ && ImGui::IsKeyPressed(ImGuiKey_Backspace, false))) {
        go_through_history(-1);
    } else if (ImGui::IsKeyChordPressed(ImGuiMod_Alt | ImGuiKey_RightArrow) ||
               ImGui::IsMouseClicked(kMouseForward)) {
        go_through_history(1);
    } else if (ImGui::IsKeyChordPressed(ImGuiMod_Alt | ImGuiKey_UpArrow)) {
        go_up();
    }
    if (rows_.empty() || ImGui::GetIO().KeyAlt) {
        return;
    }
    const std::size_t last = rows_.size() - 1;
    const auto down = [&](std::size_t rows) { select(std::min(selected_ + rows, last)); };
    const auto up = [&](std::size_t rows) { select(selected_ - std::min(selected_, rows)); };
    if (ImGui::IsKeyPressed(ImGuiKey_DownArrow)) {
        down(1);
    }
    if (ImGui::IsKeyPressed(ImGuiKey_UpArrow)) {
        up(1);
    }
    if (ImGui::IsKeyPressed(ImGuiKey_PageDown)) {
        down(page_rows_);
    }
    if (ImGui::IsKeyPressed(ImGuiKey_PageUp)) {
        up(page_rows_);
    }
    if (!is_searching_ && ImGui::IsKeyPressed(ImGuiKey_Home)) {
        select(0);
    }
    if (!is_searching_ && ImGui::IsKeyPressed(ImGuiKey_End)) {
        select(last);
    }
}

// Letters go to the list as long as nobody uses the search field. They arrive as text, so
// they work with every keyboard layout.
void FileBrowser::handle_letters() {
    const ImGuiIO& io = ImGui::GetIO();
    seconds_since_letter_ += io.DeltaTime;
    if (is_searching_ || (io.KeyCtrl != io.KeyAlt)) {  // both together are AltGr
        return;
    }
    for (const ImWchar code : io.InputQueueCharacters) {
        if (code >= 0x20 && code != 0x7F) {
            std::array<char, 5> letter{};
            ImTextCharToUtf8(letter.data(), code);
            jump_to(letter.data());
        }
    }
}

// The same letter again goes on to the next name with it. Different letters within a
// second are the start of one name.
void FileBrowser::jump_to(std::string_view letter) {
    constexpr float kPause = 1.0F;
    constexpr std::size_t kMaxTyped = 256;
    if (seconds_since_letter_ > kPause || typed_.size() > kMaxTyped) {
        typed_.clear();
    }
    seconds_since_letter_ = 0;
    if (typed_.empty() && letter == " ") {
        return;
    }
    const std::string small = small_letters(std::string(letter));
    const bool is_first = typed_.empty();
    const bool is_repeated = typed_ == small;
    if (!is_repeated) {
        typed_ += small;
    }
    const std::size_t count = rows_.size();
    // A longer start may still fit the name that is highlighted.
    const bool goes_on = (is_first || is_repeated) && !is_preselected_;
    const std::size_t begin = selected_ == kNone ? 0 : selected_ + (goes_on ? 1 : 0);
    for (std::size_t i = 0; i < count; ++i) {
        const std::size_t row = (begin + i) % count;
        if (listing_.entries[rows_[row]].key.starts_with(typed_)) {
            select(row);
            return;
        }
    }
}

void FileBrowser::draw_places() {
    const auto place = [](Text label, Text tip, bool is_enabled) {
        ImGui::BeginDisabled(!is_enabled);
        const bool is_pressed = ImGui::Button(tr_label(label));
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal |
                                 ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip("%s", tr(tip));
        }
        ImGui::SameLine();
        return is_pressed;
    };
    if (place(Text::back, Text::back_tip, can_go(-1))) {
        go_through_history(-1);
    }
    if (place(Text::forward, Text::forward_tip, can_go(1))) {
        go_through_history(1);
    }
    if (place(Text::up, Text::up_tip, listing_.parent.has_value())) {
        go_up();
    }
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
        page_rows_ = static_cast<std::size_t>(std::max(
            1.0F, ImGui::GetContentRegionAvail().y / ImGui::GetTextLineHeightWithSpacing() - 1));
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
                // The row under the mouse must not look like the one that Enter opens.
                const bool is_selected = row == selected_;
                ImGui::PushStyleColor(ImGuiCol_Header, kSelectedRow);
                ImGui::PushStyleColor(ImGuiCol_HeaderHovered,
                                      is_selected ? kSelectedRow : kRowUnderMouse);
                // The name is drawn separately, because "##" in a label has a meaning.
                if (ImGui::Selectable("##entry", is_selected,
                                      ImGuiSelectableFlags_AllowDoubleClick)) {
                    select(row);
                    scroll_to_selected_ = false;  // it is in view already
                    is_double_clicked = ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
                }
                if (scroll_to_selected_ && row == selected_) {
                    ImGui::ScrollToItem(ImGuiScrollFlags_KeepVisibleEdgeY);
                    scroll_to_selected_ = false;
                }
                ImGui::PopStyleColor(2);
                ImGui::PopID();
                if (entry.is_folder) {
                    draw_folder_icon(at, size);
                }
                OutsideText(entry.name, fonts_).draw({at.x + size * 1.5F, at.y}, color::kText);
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
    is_searching_ = ImGui::IsItemActive();
    ImGui::PopID();

    handle_keys();
    handle_letters();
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
