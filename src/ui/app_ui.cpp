#include "ui/app_ui.hpp"

#include "ui/draw_util.hpp"
#include "ui/outside_text.hpp"
#include "ui/safe_text.hpp"
#include "ui/text_order.hpp"

#include <imgui.h>
#include <imgui_internal.h>  // DockBuilder

#include <algorithm>
#include <bit>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <span>
#include <string_view>
#include <utility>

namespace tashdeb {
namespace {

constexpr float kFontSize = 15.0F;
constexpr float kRegisterColumns = 25 + 71;  // name and hex value, then 64 bits in 8 groups
constexpr float kHeadingSize = 1.25F;    // relative to kFontSize
constexpr float kMagnifiedSize = 1.6F;

constexpr const char* kTriggerPopup = "bit_trigger";
constexpr const char* kLanguagePopup = "languages";

struct ConditionName {
    Text name;
    TriggerType type;
};
constexpr std::array<ConditionName, 5> kConditions = {
    {{Text::bit_flips, TriggerType::BitFlips},
     {Text::bit_is_one, TriggerType::BitEqualsOne},
     {Text::bit_is_zero, TriggerType::BitEqualsZero},
     {Text::flag_changes, TriggerType::FlagChanged},
     {Text::rip_reaches, TriggerType::RipEquals}}};

void prepare_font() {
    for (const float size : {1.0F, kHeadingSize, kMagnifiedSize}) {
        ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * size);
        prepare_glyphs();
        ImGui::PopFont();
    }
}

// Draws the low `count` bits, highest first, with a gap of one column after every
// eight. Bits in `flipped` are amber. Neighbours of one color share one draw call.
void draw_bits(ImVec2 position, std::uint64_t value, std::uint64_t flipped, int count,
               ImU32 one_color, ImU32 zero_color) {
    std::array<char, 80> text;
    std::size_t length = 0;
    float x = position.x;
    ImU32 run_color = 0;
    const float advance = char_width();
    const auto flush = [&] {
        if (length > 0) {
            text_at({x, position.y}, run_color, text.data(), text.data() + length);
            x += static_cast<float>(length) * advance;
            length = 0;
        }
    };
    for (int bit = count - 1; bit >= 0; --bit) {
        const auto index = static_cast<std::uint8_t>(bit);
        const bool one = test_bit(value, index);
        const ImU32 wanted = test_bit(flipped, index)
                                 ? (one ? color::kAmber : color::kFlippedToZero)
                                 : (one ? one_color : zero_color);
        if (wanted != run_color) {
            flush();
            run_color = wanted;
        }
        text[length++] = one ? '1' : '0';
        if (bit % 8 == 0 && bit > 0) {
            text[length++] = ' ';
        }
    }
    flush();
}

// Continues the line if an item of this width still fits, and wraps otherwise.
void same_line_if_fits(float width) {
    const float next = ImGui::GetItemRectMax().x + ImGui::GetStyle().ItemSpacing.x;
    const float right = ImGui::GetWindowPos().x + ImGui::GetWindowWidth() -
                        ImGui::GetStyle().WindowPadding.x;
    if (next + width <= right) {
        ImGui::SameLine();
    }
}

float button_width(const char* label) {
    return ImGui::CalcTextSize(label, nullptr, true).x + ImGui::GetStyle().FramePadding.x * 2;
}

// Of a radio button or a checkbox.
float choice_width(const char* label) {
    return ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x +
           ImGui::CalcTextSize(label, nullptr, true).x;
}

bool wrapping_button(const char* label, bool enabled, float width = 0) {
    same_line_if_fits(std::max(width, button_width(label)));
    ImGui::BeginDisabled(!enabled);
    const bool pressed = ImGui::Button(label, {width, 0});
    ImGui::EndDisabled();
    return pressed;
}

void tooltip(const char* text) {
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal | ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip("%s", text);
    }
}

std::uint64_t value_mask(std::uint32_t size) {
    return size >= 8 ? ~std::uint64_t{0} : (std::uint64_t{1} << (size * 8)) - 1;
}

FilledText rule_text(const BitTriggerRule& rule) {
    const auto reg = static_cast<std::size_t>(rule.target_reg);
    const char* name = reg < kRegisterNames.size() ? kRegisterNames[reg] : "?";
    const int bit = rule.bit_index;
    switch (rule.type) {
        case TriggerType::BitFlips: return filled<Text::rule_bit_flipped>(name, bit);
        case TriggerType::BitEqualsOne: return filled<Text::rule_bit_is_one>(name, bit);
        case TriggerType::BitEqualsZero: return filled<Text::rule_bit_is_zero>(name, bit);
        case TriggerType::FlagChanged:
            return filled<Text::rule_flag_changed>(flag_name(rule.bit_index));
        case TriggerType::RipEquals:
            return filled<Text::rule_rip_reached>(TextValue::hex(rule.target_rip));
        case TriggerType::None: break;
    }
    return {};
}

// Writes the bytes of one recorded memory access over a window.
void overlay(MemoryWindow& window, std::uint64_t address, std::uint64_t value,
             std::uint32_t size) {
    if (address == 0) {
        return;
    }
    for (std::uint32_t i = 0; i < std::min(size, 8U); ++i) {
        const std::size_t index = window.index_of(address + i);
        if (index < MemoryWindow::kSize) {
            window.bytes[index] = static_cast<std::uint8_t>(value >> (i * 8));
            window.readable |= std::uint64_t{1} << index;
        }
    }
}

// The only texts of Dear ImGui itself that can appear here. It keeps the pointers.
void translate_imgui() {
    const std::array<ImGuiLocEntry, 2> entries = {
        {{ImGuiLocKey_DockingHideTabBar, tr_label(Text::hide_tab_bar)},
         {ImGuiLocKey_DockingDragToUndockOrMoveNode, tr(Text::move_panels_tip)}}};
    ImGui::LocalizeRegisterEntries(entries.data(), static_cast<int>(entries.size()));
}

bool has_glyph(unsigned int code) {
    return ImGui::GetIO().Fonts->Fonts[0]->IsGlyphInFont(static_cast<ImWchar>(code));
}

}  // namespace

void apply_theme(float scale) {
    ImGuiStyle style;
    ImGui::StyleColorsDark(&style);
    style.FontSizeBase = kFontSize;
    style.FontScaleDpi = scale;
    style.WindowPadding = {10, 8};
    style.FramePadding = {9, 5};
    style.ItemSpacing = {8, 7};
    style.WindowRounding = 0;
    style.FrameRounding = 4;
    style.PopupRounding = 4;
    style.GrabRounding = 4;
    style.TabRounding = 4;
    style.FrameBorderSize = 1;
    style.WindowBorderSize = 1;
    style.DisabledAlpha = 0.45F;
    style.ScaleAllSizes(scale);

    const auto set = [&style](ImGuiCol index, std::uint32_t hex, std::uint32_t alpha = 255) {
        style.Colors[index] = vec(rgb(hex, alpha));
    };
    set(ImGuiCol_Text, 0xE2E8F0);
    set(ImGuiCol_TextDisabled, 0x94A3B8);
    set(ImGuiCol_WindowBg, color::kSlateHex);
    set(ImGuiCol_ChildBg, color::kSlateHex, 0);
    set(ImGuiCol_PopupBg, 0x111A2E);
    set(ImGuiCol_Border, 0x24324A);
    set(ImGuiCol_FrameBg, 0x131D33);
    set(ImGuiCol_FrameBgHovered, 0x1B2945);
    set(ImGuiCol_FrameBgActive, 0x223455);
    set(ImGuiCol_TitleBg, 0x080D19);
    set(ImGuiCol_TitleBgActive, 0x080D19);
    set(ImGuiCol_Button, 0x17243D);
    set(ImGuiCol_ButtonHovered, 0x1E3A56);
    set(ImGuiCol_ButtonActive, 0x155E75);
    set(ImGuiCol_Header, 0x17324A);
    set(ImGuiCol_HeaderHovered, 0x1E3A56);
    set(ImGuiCol_HeaderActive, 0x155E75);
    set(ImGuiCol_CheckMark, color::kCyanHex);
    set(ImGuiCol_SliderGrab, color::kCyanHex, 200);
    set(ImGuiCol_SliderGrabActive, color::kCyanHex);
    set(ImGuiCol_Separator, 0x24324A);
    set(ImGuiCol_SeparatorHovered, color::kCyanHex, 160);
    set(ImGuiCol_SeparatorActive, color::kCyanHex);
    set(ImGuiCol_Tab, 0x080D19);
    set(ImGuiCol_TabHovered, 0x1E3A56);
    set(ImGuiCol_TabSelected, 0x14213A);
    set(ImGuiCol_TabSelectedOverline, color::kCyanHex);
    set(ImGuiCol_TabDimmed, 0x080D19);
    set(ImGuiCol_TabDimmedSelected, 0x14213A);
    set(ImGuiCol_TabDimmedSelectedOverline, 0x24324A);
    set(ImGuiCol_DockingPreview, color::kCyanHex, 110);
    set(ImGuiCol_DockingEmptyBg, color::kSlateHex);
    set(ImGuiCol_ScrollbarBg, color::kSlateHex, 0);
    set(ImGuiCol_ScrollbarGrab, 0x24324A);
    set(ImGuiCol_TextSelectedBg, color::kCyanHex, 90);
    ImGui::GetStyle() = style;
}

AppUi::AppUi(DebugWorker& worker, const TraceTimeline& timeline)
    : worker_(worker), timeline_(timeline) {
    worker_.set_user_code_only(user_code_only_);
}

// ---------------------------------------------------------------------------
// Actions
// ---------------------------------------------------------------------------

bool AppUi::is_live_and_stopped() const noexcept {
    return status_.state == WorkerState::Stopped && !is_busy_ && !cursor_;
}

bool AppUi::can_collapse() const noexcept {
    // Not during a native run: the command would wait until it is long out of date.
    return !cursor_ && instruction_ && (is_live_and_stopped() || (is_busy_ && is_playing_)) &&
           (instruction_->is_backward_loop_branch || instruction_->is_rep);
}

void AppUi::launch(const std::string& path, std::vector<std::string> args) {
    std::snprintf(path_.data(), path_.size(), "%s", path.c_str());
    args_path_ = path;
    is_message_outdated_ = false;
    args_ = std::move(args);
    fonts_.need(path);
    for (const std::string& arg : args_) {
        fonts_.need(arg);
    }
    cursor_.reset();
    is_playing_ = false;
    awaits_trigger_ = false;
    worker_.launch(args_path_, args_);
}

void AppUi::stop() {
    is_playing_ = false;
    awaits_trigger_ = false;
    worker_.stop();
}

void AppUi::step() {
    if (cursor_) {
        seek(*cursor_ + 1);
    } else if (is_live_and_stopped()) {
        is_busy_ = true;  // a second press in this frame must not queue another step
        worker_.step_once();
    }
}

void AppUi::rewind() {
    if (const std::uint64_t position = cursor_.value_or(total_); position > 0) {
        seek(position - 1);
    }
}

void AppUi::seek(std::uint64_t position) {
    const std::uint64_t from = cursor_.value_or(total_);
    if (is_busy_ || position == from || (position < total_ && !timeline_.at(position))) {
        return;
    }
    is_backward_ = position < from;
    if (position < total_) {
        cursor_ = position;
    } else {
        cursor_.reset();
    }
    refresh_position();
}

void AppUi::start_run() {
    if (mode_ == SpeedMode::Microscope) {
        worker_.run_timed(static_cast<double>(microscope_hz_));
    } else {
        worker_.run_burst(static_cast<double>(burst_hz_));
    }
}

void AppUi::toggle_play() {
    if (is_busy_) {
        worker_.pause();
        is_playing_ = false;
    } else if (status_.state == WorkerState::Stopped) {
        cursor_.reset();
        is_playing_ = true;
        is_busy_ = true;
        start_run();
    }
}

void AppUi::collapse_loop() {
    if (can_collapse()) {
        is_playing_ = false;
        is_busy_ = true;
        worker_.collapse_loop(instruction_->fallthrough_addr);
    }
}

// Also in the middle of a stepped run, which ends when a new command arrives. A native
// run does not, so a rule on an address has to be paused first.
bool AppUi::can_run_until_match() const noexcept {
    return is_busy_ ? is_playing_ || (awaits_trigger_ && active_rule_.type != TriggerType::RipEquals)
                    : status_.state == WorkerState::Stopped;
}

void AppUi::run_until_match(const BitTriggerRule& rule) {
    if (!can_run_until_match()) {
        return;
    }
    active_rule_ = rule;
    cursor_.reset();
    is_playing_ = false;
    awaits_trigger_ = true;
    is_busy_ = true;
    worker_.run_until_trigger(rule);
}

void AppUi::set_mode(SpeedMode mode) {
    if (mode == mode_) {
        return;
    }
    mode_ = mode;
    if (is_playing_) {
        start_run();  // replaces the current run
    }
}

void AppUi::set_user_code_only(bool enabled) {
    user_code_only_ = enabled;
    worker_.set_user_code_only(enabled);
}

void AppUi::set_language(std::string code) { next_language_ = std::move(code); }

void AppUi::handle_keys() {
    if (browser_.is_open()) {
        return;  // the keys belong to it
    }
    if (ImGui::IsKeyPressed(ImGuiKey_F10)) {
        step();
    }
    if (ImGui::IsKeyPressed(ImGuiKey_F9)) {
        rewind();
    }
    if (ImGui::IsKeyPressed(ImGuiKey_Space, false) && !ImGui::GetIO().WantTextInput) {
        toggle_play();
    }
}

// ---------------------------------------------------------------------------
// Data for this frame
// ---------------------------------------------------------------------------

// Only a new message or a new language takes memory here.
void AppUi::refresh_message() {
    if (!std::exchange(is_message_old_, false) && status_.message == message_source_) {
        return;
    }
    message_source_ = status_.message;
    message_ = translate_message(message_source_.data(), has_glyph);
}

void AppUi::refresh() {
    is_busy_ = worker_.busy();
    status_ = worker_.status();
    refresh_message();
    if (!is_busy_) {
        is_playing_ = false;
        if (awaits_trigger_) {
            awaits_trigger_ = false;
            if (status_.trigger_fired) {
                mode_ = SpeedMode::Microscope;
                shows_match_ = true;
            }
        }
    }

    seconds_in_library_ =
        status_.is_in_library ? seconds_in_library_ + ImGui::GetIO().DeltaTime : 0.0F;
    seconds_since_view_ += ImGui::GetIO().DeltaTime;
    const std::uint64_t last_step = view_.last_step.step_index;
    const std::uint64_t last_rip = view_.next.prev_regs.rip;
    const bool had_step = view_.has_last_step;
    if (worker_.copy_view(view_)) {
        // The end of a run repeats its last view.
        const bool same_step = had_step == view_.has_last_step &&
                               last_step == view_.last_step.step_index &&
                               last_rip == view_.next.prev_regs.rip;
        track_changes(stack_changes_, view_.stack, same_step);
        track_changes(operand_changes_, view_.operand, same_step);
        seconds_since_view_ = 0;
    }
    refresh_position();
}

void AppUi::refresh_position() {
    total_ = timeline_.total_pushed();
    if (cursor_ && (*cursor_ >= total_ || !timeline_.at(*cursor_))) {
        cursor_.reset();  // a new target was launched
    }
    if (cursor_) {
        shown_ = *timeline_.at(*cursor_);
        before_ = *cursor_ > 0 ? timeline_.at(*cursor_ - 1) : std::nullopt;
    } else if (status_.state == WorkerState::Exited) {
        before_ = timeline_.latest();
        shown_ = {};
        shown_.prev_regs = before_ ? before_->curr_regs : view_.next.prev_regs;
    } else {
        shown_ = view_.next;
        before_ = view_.has_last_step ? std::optional(view_.last_step) : std::nullopt;
    }
    choose_canvas_step();
    instruction_ = decoder_.decode(shown_);
    refresh_listing();
}

void AppUi::choose_canvas_step() {
    if (cursor_ && is_backward_) {
        canvas_step_ = shown_;  // the step in front of which the rewind arrived
        return;
    }
    canvas_step_ = before_;
    if (cursor_ || !before_ || !before_->is_library_run || total_ < 2) {
        return;
    }
    // One step ran a call and then skipped the library behind it. Play the call first.
    const auto call = timeline_.at(total_ - 2);
    if (!call || call->is_native_run || call->curr_regs != before_->prev_regs) {
        return;
    }
    const auto shown = canvas_.shown_step();
    if (!shown || *shown < call->step_index ||
        (*shown == call->step_index && canvas_.progress() < 1)) {
        canvas_step_ = call;
    }
}

void AppUi::track_changes(ByteChanges& changes, const MemoryWindow& window,
                          bool same_step) const {
    const ByteChanges old = changes;
    const bool is_running = status_.state == WorkerState::Running;
    const float fade = is_running ? std::exp2(-seconds_since_view_ / 0.15F) : 0.0F;
    changes.window = window;
    for (std::size_t i = 0; i < MemoryWindow::kSize; ++i) {
        const std::size_t was = old.window.index_of(window.base + i);
        changes.flipped[i] = 0;
        changes.heat[i] = 0;
        if (!view_.has_last_step || was >= MemoryWindow::kSize || !window.is_readable(i) ||
            !old.window.is_readable(was)) {
            continue;
        }
        const auto flipped =
            static_cast<std::uint8_t>(window.bytes[i] ^ old.window.bytes[was]);
        if (flipped != 0) {
            changes.flipped[i] = flipped;
            changes.heat[i] = 1;
        } else {
            changes.flipped[i] = old.flipped[was];
            changes.heat[i] = same_step ? old.heat[was] : old.heat[was] * fade;
        }
    }
}

// ---------------------------------------------------------------------------
// Disassembly listing
// ---------------------------------------------------------------------------

void AppUi::add_row(const DecodedInstruction& instruction, std::uint64_t address) {
    ListingRow& row = listing_.rows[listing_.count++];
    row.address = address;
    row.is_loop_branch = instruction.is_backward_loop_branch;
    row.text = instruction.text;
}

void AppUi::refresh_listing() {
    if (!instruction_) {
        listing_.current = listing_.count;  // keep the code in view, without a marker
        return;
    }
    if (keep_listing()) {
        return;
    }
    listing_.scroll_to_current = true;
    if (!list_code()) {
        list_history();
    }
}

// Rows stay where they are while RIP moves among them. x86 code has no fixed length,
// so a fresh listing could split the bytes in front of RIP in another way.
bool AppUi::keep_listing() {
    if (listing_.is_history) {
        return false;
    }
    const auto rows = std::span(listing_.rows).first(listing_.count);
    const std::uint64_t rip = shown_.prev_regs.rip;
    const auto found = std::ranges::lower_bound(rows, rip, {}, &ListingRow::address);
    if (found == rows.end() || found->address != rip ||
        std::strcmp(found->text.data(), instruction_->text.data()) != 0) {
        return false;
    }
    const auto index = static_cast<std::size_t>(found - rows.begin());
    const bool more_is_known = view_.code_base <= rip && rip < view_.code_base + view_.code_size &&
                               view_.code_base + view_.code_size > listing_.end + 15;
    if (more_is_known && index + 12 > listing_.count) {
        return false;
    }
    if (index != listing_.current) {
        listing_.current = index;
        listing_.scroll_to_current = true;
    }
    return true;
}

bool AppUi::list_code() {
    const std::uint64_t rip = shown_.prev_regs.rip;
    const std::uint64_t base = view_.code_base;
    const std::size_t size = view_.code_size;
    if (rip < base || rip - base >= size) {
        return false;
    }
    const auto rip_offset = static_cast<std::size_t>(rip - base);
    const auto code = std::span(view_.code).first(size);
    if (!std::ranges::equal(std::span(shown_.instruction_bytes).first(instruction_->length),
                            code.subspan(rip_offset, std::min<std::size_t>(instruction_->length,
                                                                          size - rip_offset)))) {
        return false;
    }
    StepSnapshot at;
    const auto decode_at = [&](std::size_t offset, DecodeText text) {
        const auto bytes = code.subspan(
            offset, std::min<std::size_t>(size - offset, at.instruction_bytes.size()));
        at.instruction_bytes = {};
        std::ranges::copy(bytes, at.instruction_bytes.begin());
        at.instruction_len = static_cast<std::uint8_t>(bytes.size());
        at.prev_regs.rip = base + offset;
        return decoder_.decode(at, text);
    };
    // The first start whose instructions meet RIP exactly. Decoding from a wrong
    // start usually falls back into step after a few instructions.
    std::size_t start = 0;
    for (; start < rip_offset; ++start) {
        std::size_t offset = start;
        while (offset < rip_offset) {
            const auto decoded = decode_at(offset, DecodeText::Skip);
            if (!decoded) {
                break;
            }
            offset += decoded->length;
        }
        if (offset == rip_offset) {
            break;
        }
    }
    listing_.count = 0;
    listing_.is_history = false;
    std::size_t offset = start;
    while (offset < size && listing_.count < listing_.rows.size()) {
        const auto decoded = decode_at(offset, DecodeText::Format);
        if (!decoded) {
            break;
        }
        if (offset == rip_offset) {
            listing_.current = listing_.count;
        }
        add_row(*decoded, base + offset);
        offset += decoded->length;
    }
    listing_.end = base + offset;
    return true;
}

// The code around an old step may never have been read, but its neighbours in time
// were recorded together with their bytes.
void AppUi::list_history() {
    constexpr std::uint64_t kNeighbours = 12;
    const std::uint64_t position = cursor_.value_or(total_);
    listing_.count = 0;
    listing_.is_history = true;
    for (std::uint64_t i = position - std::min(position, kNeighbours);
         i <= position + kNeighbours; ++i) {
        const auto entry = i == position ? std::optional(shown_) : timeline_.at(i);
        const auto decoded = entry ? decoder_.decode(*entry) : std::nullopt;
        if (!decoded) {
            continue;
        }
        if (i == position) {
            listing_.current = listing_.count;
        }
        add_row(*decoded, entry->prev_regs.rip);
    }
}

// ---------------------------------------------------------------------------
// Ribbon
// ---------------------------------------------------------------------------

void AppUi::prepare_frame() {
    if (!next_language_.empty()) {
        fonts_.need(language_letters(next_language_));
        if (fonts_.load()) {
            prepared_font_size_ = 0;
        }
        (void)use_language(std::exchange(next_language_, {}), has_glyph);
        translate_imgui();
        is_message_old_ = true;
    }
    if (fonts_.load()) {
        prepared_font_size_ = 0;
        is_message_old_ = true;
    }
}

void AppUi::draw() {
    if (const float size = ImGui::GetFontSize(); size != prepared_font_size_) {
        prepared_font_size_ = size;
        prepare_font();
    }
    refresh();
    handle_keys();
    canvas_.update(timeline_, decoder_, canvas_frame());
    if (std::exchange(shows_match_, false)) {
        canvas_.replay();  // the run may have shown this step already, without its flow
    }
    draw_ribbon();
    draw_dock_space(ribbon_height_);
    draw_instruction_panel();
    draw_canvas_panel();
    draw_register_panel();
    draw_memory_panel();
}

void AppUi::draw_ribbon() {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->WorkPos);
    // The height of the last frame, because the rows wrap in a narrow window.
    const float estimate = ImGui::GetFrameHeightWithSpacing() * 4 +
                           ImGui::GetStyle().WindowPadding.y * 2;
    ImGui::SetNextWindowSize(
        {viewport->WorkSize.x, ribbon_height_ > 0 ? ribbon_height_ : estimate});
    constexpr ImGuiWindowFlags kFlagsFixed =
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoDocking |
        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollWithMouse;
    if (ImGui::Begin("Ribbon", nullptr, kFlagsFixed)) {
        reserve_text(1500);
        draw_target_row();
        draw_transport_row();
        draw_timeline_row();
        draw_status_row();
        ribbon_height_ = ImGui::GetCursorPosY() - ImGui::GetStyle().ItemSpacing.y +
                         ImGui::GetStyle().WindowPadding.y;
    }
    ImGui::End();
}

void AppUi::draw_target_row() {
    const float spacing = ImGui::GetStyle().ItemSpacing.x;
    const float buttons = button_width("...") + button_width(tr_label(Text::launch)) +
                          button_width(tr_label(Text::stop)) +
                          spacing * 3;
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - buttons);
    // Dear ImGui edits a text in the order of its bytes. While nobody edits it, Arabic and
    // Hebrew are drawn over it the way they are read.
    const bool is_replaced = ImGui::GetActiveID() != ImGui::GetID("##path") &&
                             has_right_to_left(path_.data());
    if (is_replaced) {
        ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32_BLACK_TRANS);
    }
    bool wants_launch = ImGui::InputTextWithHint("##path", tr(Text::path_hint),
                                                 path_.data(), path_.size(),
                                                 ImGuiInputTextFlags_EnterReturnsTrue);
    is_path_edited_ = ImGui::IsItemActive();
    if (ImGui::IsItemDeactivated() && path_state_ && path_state_->is_remote) {
        path_state_.reset();  // leaving the field is how to ask again
    }
    if (ImGui::IsItemEdited()) {
        fonts_.need(path_.data());
    }
    if (is_replaced) {
        ImGui::PopStyleColor();
        const ImVec2 first = ImGui::GetItemRectMin();
        const ImVec2 last = ImGui::GetItemRectMax();
        const ImVec2 padding = ImGui::GetStyle().FramePadding;
        ImGui::PushClipRect(first, {last.x - padding.x, last.y}, true);
        OutsideText(path_.data(), fonts_)
            .draw({first.x + padding.x, first.y + padding.y}, color::kText);
        ImGui::PopClipRect();
    }
    if (wrapping_button("...", true)) {
        browser_.open(path_.data());
    }
    tooltip(tr(Text::browse_tip));
    if (const auto picked = browser_.draw()) {
        std::snprintf(path_.data(), path_.size(), "%s", picked->c_str());
    }
    const bool has_path = path_[0] != '\0';
    wants_launch |= wrapping_button(tr_label(Text::launch), has_path);
    const bool same_program = args_path_ == path_.data();
    if (same_program && !args_.empty() &&
        ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal) && ImGui::BeginTooltip()) {
        ImGui::TextUnformatted(tr(Text::arguments));
        for (const std::string& arg : args_) {
            OutsideText(std::string_view(arg).substr(0, 128), fonts_).item(color::kText);
        }
        ImGui::EndTooltip();
    }
    if (wants_launch && has_path) {
        launch(path_.data(), same_program ? args_ : std::vector<std::string>{});
    }
    if (wrapping_button(tr_label(Text::stop), status_.state == WorkerState::Stopped ||
                                                  status_.state == WorkerState::Running)) {
        stop();
    }
}

void AppUi::draw_transport_row() {
    const bool can_step = cursor_ || is_live_and_stopped();
    ImGui::BeginDisabled(!can_step);
    if (ImGui::Button(tr_label(Text::step))) {
        step();
    }
    ImGui::EndDisabled();
    tooltip(tr(cursor_ ? Text::step_recorded_tip : Text::step_tip));
    if (wrapping_button(tr_label(Text::rewind),
                        !is_busy_ && cursor_.value_or(total_) > 0 &&
                            timeline_.at(cursor_.value_or(total_) - 1))) {
        rewind();
    }
    tooltip(tr(Text::rewind_tip));
    // One button with two names, and as wide as the longer one.
    std::array<char, kMaxTextSize * 2> play;
    std::snprintf(play.data(), play.size(), "%s###play", tr(is_busy_ ? Text::pause : Text::play));
    if (wrapping_button(play.data(), is_busy_ || status_.state == WorkerState::Stopped,
                        std::max(button_width(tr_label(Text::pause)),
                                 button_width(tr_label(Text::play))))) {
        toggle_play();
    }
    const bool collapsible = can_collapse();
    if (collapsible) {
        ImGui::PushStyleColor(ImGuiCol_Button, vec(rgb(0x155E75)));
        ImGui::PushStyleColor(ImGuiCol_Border, vec(color::kCyan));
    }
    if (wrapping_button(tr_label(Text::collapse_loop), collapsible)) {
        collapse_loop();
    }
    if (collapsible) {
        ImGui::PopStyleColor(2);
    }
    tooltip(tr(Text::collapse_loop_tip));

    draw_speed_controls();

    if (wrapping_button(tr_label(Text::bit_trigger),
                        status_.state == WorkerState::Stopped && !is_busy_)) {
        ImGui::OpenPopup(kTriggerPopup);
    }
    draw_trigger_popup();

    same_line_if_fits(choice_width(tr_label(Text::user_code_only)));
    if (bool enabled = user_code_only_;
        ImGui::Checkbox(tr_label(Text::user_code_only), &enabled)) {
        set_user_code_only(enabled);
    }
    tooltip(tr(Text::user_code_only_tip));
    draw_language_choice();
}

void AppUi::draw_language_choice() {
    // The English word stays, for everyone who has picked a language they cannot read.
    std::array<char, kMaxTextSize * 2> label;
    const bool is_english = std::strcmp(tr(Text::language_button), "Language") == 0;
    std::snprintf(label.data(), label.size(), is_english ? "%s###language" : "%s / Language###language",
                  tr(Text::language_button));
    if (wrapping_button(label.data(), true)) {
        ImGui::OpenPopup(kLanguagePopup);
    }
    if (!ImGui::BeginPopup(kLanguagePopup)) {
        return;
    }
    for (const Language& language : languages()) {
        const OutsideText name(language.name, fonts_);
        const ImVec2 at = ImGui::GetCursorScreenPos();
        ImGui::PushID(language.code.c_str());
        if (ImGui::Selectable("##name", language.code == current_language().code, 0,
                              {std::max(name.width(), ImGui::GetContentRegionAvail().x), 0})) {
            set_language(language.code);
            picked_language_ = language.code;
        }
        name.draw(at, color::kText);
        ImGui::PopID();
    }
    ImGui::Separator();
    ImGui::TextDisabled("%s", tr(Text::language_note));
    ImGui::EndPopup();
}

void AppUi::draw_timeline_row() {
    const std::uint64_t kept = std::min<std::uint64_t>(total_, timeline_.capacity());
    // Dear ImGui widens the handle of a slider over few whole numbers, up to half the row.
    // With a double it stays narrow. The format rounds to whole steps, exact up to 2^53.
    const auto first = static_cast<double>(total_ - kept);
    const auto last = static_cast<double>(std::max<std::uint64_t>(total_, 1));
    auto position = static_cast<double>(cursor_.value_or(total_));
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("%s", tr(Text::timeline));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-1);
    ImGui::BeginDisabled(is_busy_ || total_ == 0);
    if (ImGui::SliderScalar("##timeline", ImGuiDataType_Double, &position, &first, &last,
                            slider_format<Text::timeline_position>("%.0f").data(),
                            ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoInput)) {
        seek(static_cast<std::uint64_t>(position));
    }
    ImGui::EndDisabled();
    if (!ImGui::IsItemActive()) {
        tooltip(tr(Text::timeline_tip));
    }
}

void AppUi::draw_speed_controls() {
    const auto radio = [this](const char* label, SpeedMode wanted) {
        same_line_if_fits(choice_width(label));
        if (ImGui::RadioButton(label, mode_ == wanted)) {
            set_mode(wanted);
        }
    };
    radio(tr_label(Text::microscope), SpeedMode::Microscope);
    radio(tr_label(Text::burst_heat), SpeedMode::Burst);

    const float width = char_width() * 22;
    same_line_if_fits(width);
    ImGui::SetNextItemWidth(width);
    if (mode_ == SpeedMode::Microscope) {
        ImGui::SliderFloat("##microscope_hz", &microscope_hz_, 0.5F, 10.0F,
                           slider_format<Text::steps_per_second>("%.1f").data(),
                           ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp);
    } else {
        ImGui::SliderFloat("##burst_hz", &burst_hz_, 100.0F, 5000.0F,
                           slider_format<Text::steps_per_second>("%.0f").data(),
                           ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp);
    }
    // Not while the slider moves: every new run starts with a step.
    if (ImGui::IsItemDeactivatedAfterEdit() && is_playing_) {
        start_run();
    }
    tooltip(tr(Text::speed_tip));
}

void AppUi::draw_trigger_popup() {
    if (!ImGui::BeginPopup(kTriggerPopup)) {
        return;
    }
    const float width = char_width() * 26;
    ImGui::TextUnformatted(tr(Text::trigger_title));
    const auto condition = std::ranges::find(kConditions, rule_.type, &ConditionName::type);
    ImGui::SetNextItemWidth(width);
    if (ImGui::BeginCombo(tr_label(Text::condition), tr(condition->name))) {
        for (const ConditionName& item : kConditions) {
            if (ImGui::Selectable(tr_label(item.name), item.type == rule_.type)) {
                rule_.type = item.type;
                if (item.type == TriggerType::FlagChanged) {
                    rule_.bit_index = rflags_bit::ZF;
                } else if (item.type == TriggerType::RipEquals && rule_.target_rip == 0) {
                    rule_.target_rip = shown_.prev_regs.rip;
                }
            }
        }
        ImGui::EndCombo();
    }
    ImGui::SetNextItemWidth(width);
    if (rule_.type == TriggerType::RipEquals) {
        ImGui::InputScalar(tr_label(Text::address), ImGuiDataType_U64, &rule_.target_rip, nullptr,
                           nullptr, "%" PRIx64, ImGuiInputTextFlags_CharsHexadecimal);
    } else if (rule_.type == TriggerType::FlagChanged) {
        if (ImGui::BeginCombo(tr_label(Text::flag), flag_name(rule_.bit_index))) {
            for (const FlagName& flag : kFlags) {
                if (ImGui::Selectable(flag.name, flag.bit == rule_.bit_index)) {
                    rule_.bit_index = flag.bit;
                }
            }
            ImGui::EndCombo();
        }
    } else {
        const auto selected = static_cast<std::size_t>(rule_.target_reg);
        if (ImGui::BeginCombo(tr_label(Text::register_name), kRegisterNames[selected])) {
            for (std::size_t i = 0; i < kRegisterNames.size(); ++i) {
                if (ImGui::Selectable(kRegisterNames[i], i == selected)) {
                    rule_.target_reg = static_cast<RegisterId>(i);
                }
            }
            ImGui::EndCombo();
        }
        constexpr std::uint8_t kFirst = 0;
        constexpr std::uint8_t kLast = 63;
        ImGui::SetNextItemWidth(width);
        ImGui::SliderScalar(tr_label(Text::bit), ImGuiDataType_U8, &rule_.bit_index, &kFirst,
                            &kLast, "%u", ImGuiSliderFlags_AlwaysClamp);
    }
    if (ImGui::Button(tr_label(Text::run_until_match), {width, 0})) {
        run_until_match(rule_);
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

// Looks at the path a moment after the last change, so that nobody is told about a mistake
// in a path that is only half typed. Later it looks again from time to time, because the
// file can be deleted or built again.
bool AppUi::check_path() {
    using namespace std::chrono_literals;
    const bool has_ended = status_.state == WorkerState::NoTarget ||
                           status_.state == WorkerState::Exited;
    if (path_[0] == '\0' || (!has_ended && args_path_ == path_.data())) {
        checked_path_[0] = '\0';
        path_state_.reset();
        path_checker_.cancel();
        return false;
    }
    const auto now = std::chrono::steady_clock::now();
    if (std::strcmp(path_.data(), checked_path_.data()) != 0) {
        checked_path_ = path_;
        is_network_path_ = is_network_path(path_.data());
        path_state_.reset();
        path_checker_.cancel();
        next_path_check_ = now + (is_path_edited_ ? 500ms : 0ms);
    }
    bool is_new = false;
    if (const auto state = path_checker_.take()) {
        is_new = !path_state_ || path_state_->kind != state->kind;
        // What a launch said about the file before is not true any more.
        is_message_outdated_ |= path_state_ && is_new;
        path_state_ = state;
        next_path_check_ = now + 2s;
    }
    // A server is asked once, and only after the name of it is complete.
    const bool is_wanted = path_state_ ? !path_state_->is_remote
                                       : !(is_network_path_ && is_path_edited_);
    if (is_wanted && !path_checker_.is_checking() && now >= next_path_check_) {
        path_check_start_ = now;
        if (!path_checker_.request(path_.data())) {
            next_path_check_ = now + 500ms;
        }
    }
    return is_new;
}

// What keeps the program at the path from starting, as far as that is known.
std::optional<Text> AppUi::path_problem() const noexcept {
    switch (path_state_ ? path_state_->kind : PathKind::Unknown) {
        case PathKind::Unknown:
        case PathKind::Program: break;
        case PathKind::Missing: return Text::path_missing;
        case PathKind::Folder: return Text::path_folder;
        case PathKind::OtherFile: return Text::path_other_file;
        case PathKind::Damaged: return Text::path_damaged;
        case PathKind::NoLoader: return Text::path_no_loader;
        case PathKind::Busy: return Text::path_busy;
        case PathKind::Unreachable: return Text::path_unreachable;
    }
    return std::nullopt;
}

void AppUi::draw_path_state() const {
    using namespace std::chrono_literals;
    const std::optional<Text> problem = path_problem();
    Text text = Text::press_launch;
    if (problem) {
        text = *problem;
    } else if (path_checker_.is_checking() && !path_state_ &&
               std::chrono::steady_clock::now() - path_check_start_ > 300ms) {
        text = Text::path_checking;
    } else if (is_network_path_ && is_path_edited_ && !path_state_) {
        text = Text::path_network;
    } else if (!path_state_) {
        text = Text::enter_path;
    }
    ImGui::PushStyleColor(ImGuiCol_Text, problem ? color::kAmber : color::kMuted);
    ImGui::TextUnformatted(tr(text));
    ImGui::PopStyleColor();
}

void AppUi::draw_status_row() {
    const bool is_same_path = args_path_ == path_.data();
    (void)check_path();
    // While the line speaks about another program or a rewound step, a problem comes after it.
    bool shows_path = false;
    const bool has_message = !message_.empty();
    const StopReason reason = status_.last_stop ? status_.last_stop->reason : StopReason::Paused;
    const auto show = [](ImU32 text_color, const char* text) {
        ImGui::PushStyleColor(ImGuiCol_Text, text_color);
        ImGui::TextUnformatted(text);
        ImGui::PopStyleColor();
    };
    if (cursor_) {
        show(color::kAmber, filled<Text::rewound>(*cursor_, total_).data());
    } else {
        switch (status_.state) {
            case WorkerState::NoTarget:
                shows_path = true;
                if (has_message && !is_message_outdated_ && is_same_path && path_[0] != '\0') {
                    // Why this program did not start. It can hold its path.
                    OutsideText::ready(message_, fonts_).item(color::kRed);
                } else {
                    draw_path_state();
                }
                break;
            case WorkerState::Running:
                if (awaits_trigger_) {
                    show(color::kGreen,
                         filled<Text::running_until>(rule_text(active_rule_).data()).data());
                } else {
                    show(color::kGreen,
                         tr(seconds_in_library_ > 0.3F ? Text::running_library : Text::running));
                }
                break;
            case WorkerState::Stopped:
                if (status_.trigger_fired) {
                    show(color::kAmber,
                         filled<Text::trigger_matched>(rule_text(active_rule_).data()).data());
                } else if (has_message && reason != StopReason::Paused) {
                    OutsideText::ready(message_, fonts_).item(color::kRed);
                } else {
                    const auto [first, last] = status_.user_code_range;
                    const std::uint64_t rip = status_.registers.rip;
                    const bool in_library =
                        user_code_only_ && first < last && (rip < first || rip >= last);
                    show(color::kCyan, tr(in_library ? Text::stopped_in_library : Text::stopped));
                }
                break;
            case WorkerState::Exited:
                if (!is_same_path && path_[0] != '\0') {
                    shows_path = true;
                    draw_path_state();  // of the next program
                } else if (reason == StopReason::TargetExited) {
                    show(color::kMuted, filled<Text::ended_with_code>(
                                            std::int64_t{status_.last_stop->code}).data());
                } else {
                    OutsideText::ready(filled<Text::ended>(message_).data(), fonts_)
                        .item(color::kMuted);
                }
                break;
        }
    }

    const auto add = [&](ImU32 text_color, const char* text) {
        same_line_if_fits(ImGui::CalcTextSize(text).x + char_width() * 2);
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + char_width() * 2);
        show(text_color, text);
    };
    if (const auto problem = path_problem(); problem && !shows_path) {
        add(color::kAmber, tr(*problem));
    }
    add(color::kMuted, filled<Text::steps>(status_.steps).data());
    if (mode_ == SpeedMode::Burst) {
        add(color::kMuted, filled<Text::requested>(TextValue(double{burst_hz_}, 0)).data());
    }
    const double achieved = status_.steps_per_second;
    if (achieved > 0) {
        const bool is_late = is_playing_ && mode_ == SpeedMode::Burst &&
                             achieved < static_cast<double>(burst_hz_) * 0.9;
        add(is_late ? color::kAmber : color::kText,
            filled<Text::achieved>(TextValue(achieved, achieved < 100 ? 1 : 0)).data());
    } else if (mode_ == SpeedMode::Burst) {
        add(color::kMuted, tr(Text::achieved_nothing));
    }
    add(color::kMuted,
        filled<Text::frames_per_second>(TextValue(double{ImGui::GetIO().Framerate}, 0)).data());
}

void AppUi::draw_dock_space(float top) {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const ImVec2 size{viewport->WorkSize.x, std::max(viewport->WorkSize.y - top, 1.0F)};
    ImGui::SetNextWindowPos({viewport->WorkPos.x, viewport->WorkPos.y + top});
    ImGui::SetNextWindowSize(size);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2{0, 0});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0F);
    ImGui::Begin("DockHost", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoNavFocus);
    ImGui::PopStyleVar(2);
    const ImGuiID root = ImGui::GetID("dock_space");
    if (ImGui::DockBuilderGetNode(root) == nullptr) {
        ImGui::DockBuilderAddNode(root, ImGuiDockNodeFlags_DockSpace);
        ImGui::DockBuilderSetNodeSize(root, size);
        ImGuiID center = root;
        ImGuiID bottom = 0;
        ImGuiID left = 0;
        ImGui::DockBuilderSplitNode(center, ImGuiDir_Down, 0.34F, &bottom, &center);
        ImGui::DockBuilderSplitNode(center, ImGuiDir_Left, 0.28F, &left, &center);
        ImGui::DockBuilderDockWindow(tr_label(Text::instruction_panel), left);
        ImGui::DockBuilderDockWindow(tr_label(Text::canvas_panel), center);
        ImGui::DockBuilderDockWindow(tr_label(Text::register_panel), center);
        ImGui::DockBuilderDockWindow(tr_label(Text::memory_panel), bottom);
        ImGui::DockBuilderFinish(root);
    }
    ImGui::DockSpace(root);
    ImGui::End();
}

// ---------------------------------------------------------------------------
// Instruction panel
// ---------------------------------------------------------------------------

void AppUi::draw_instruction_panel() {
    if (ImGui::Begin(tr_label(Text::instruction_panel), nullptr, ImGuiWindowFlags_NoCollapse)) {
        reserve_text(200);  // no text, but the scrollbars of both parts are drawn here
        draw_listing(ImGui::GetContentRegionAvail().y * 0.45F);
        ImGui::Separator();
        if (ImGui::BeginChild("bits", {0, 0}, ImGuiChildFlags_None,
                              ImGuiWindowFlags_HorizontalScrollbar)) {
            draw_machine_bits();
        }
        ImGui::EndChild();
    }
    ImGui::End();
}

void AppUi::draw_listing(float height) {
    if (listing_.is_history) {
        ImGui::TextDisabled("%s", tr(Text::recorded_steps));
        height -= ImGui::GetTextLineHeightWithSpacing();
    }
    if (ImGui::BeginChild("listing", {0, height})) {
        reserve_text(4000);
        const float row_height = ImGui::GetTextLineHeight() * 1.2F;
        const float advance = char_width();
        const float width = ImGui::GetContentRegionAvail().x;
        // In a fast run RIP jumps around in every frame, and following it at once
        // would make the list unreadable.
        const bool is_fast =
            is_busy_ && !(is_playing_ && mode_ == SpeedMode::Microscope);
        seconds_since_scroll_ += ImGui::GetIO().DeltaTime;
        if (listing_.scroll_to_current && (!is_fast || seconds_since_scroll_ > 0.5F)) {
            listing_.scroll_to_current = false;
            seconds_since_scroll_ = 0;
            const float top = static_cast<float>(listing_.current) * row_height;
            const float view = ImGui::GetWindowHeight();
            if (top < ImGui::GetScrollY() + row_height ||
                top + row_height * 2 > ImGui::GetScrollY() + view) {
                ImGui::SetScrollY(std::max(top - view * 0.4F, 0.0F));
            }
        }
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(listing_.count), row_height);
        while (clipper.Step()) {
            for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                const auto index = static_cast<std::size_t>(i);
                const ListingRow& row = listing_.rows[index];
                const ImVec2 at = ImGui::GetCursorScreenPos();
                const bool is_current = index == listing_.current;
                if (is_current) {
                    ImGui::GetWindowDrawList()->AddRectFilled(
                        at, {at.x + width, at.y + row_height},
                        with_alpha(color::kCyan, 0.18F));
                    text_at(at, color::kCyan, ">");
                }
                std::array<char, 24> address{};
                std::snprintf(address.data(), address.size(), "%012" PRIx64, row.address);
                text_at({at.x + advance * 2, at.y}, color::kMuted, address.data());
                text_at({at.x + advance * 16, at.y},
                        is_current ? color::kText : rgb(0xB6C2D3), row.text.data());
                if (row.is_loop_branch) {
                    const float x = at.x + advance * (17.0F + static_cast<float>(
                                                                  std::strlen(row.text.data())));
                    text_at({x, at.y}, color::kAmber, tr(Text::loop_mark));
                }
                ImGui::Dummy({width, row_height - ImGui::GetStyle().ItemSpacing.y});
            }
        }
    }
    ImGui::EndChild();
}

void AppUi::draw_machine_bits() {
    reserve_text(1500);
    if (!instruction_) {
        const bool has_state = status_.state == WorkerState::Stopped ||
                               status_.state == WorkerState::Running;
        ImGui::TextDisabled("%s", tr(has_state ? Text::no_instruction
                                     : status_.state == WorkerState::Exited && total_ > 0
                                         ? Text::look_back
                                         : Text::no_program));
        return;
    }
    const DecodedInstruction& instruction = *instruction_;
    const float base_size = ImGui::GetStyle().FontSizeBase;
    ImGui::PushFont(nullptr, base_size * kHeadingSize);
    ImGui::TextUnformatted(instruction.text.data());
    ImGui::PopFont();

    // Magnified bytes. Each cell shows its field, the eight bits and the hex value.
    const float small_line = ImGui::GetTextLineHeight();
    const float small_advance = char_width();
    ImGui::PushFont(nullptr, base_size * kMagnifiedSize);
    const float big_line = ImGui::GetTextLineHeight();
    const float advance = char_width();
    ImGui::PopFont();
    const float gap = small_line * 0.3F;
    const ImVec2 cell{advance * 8 + advance, small_line * 2 + big_line + gap * 2};
    const int columns =
        std::max(1, static_cast<int>((ImGui::GetContentRegionAvail().x + advance) / cell.x));
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const ByteField* previous = nullptr;
    for (int i = 0; i < instruction.length; ++i) {
        const auto index = static_cast<std::size_t>(i);
        const int column = i % columns;
        const ImVec2 at{origin.x + static_cast<float>(column) * cell.x,
                        origin.y + static_cast<float>(i / columns) * cell.y};
        const ByteField* field = field_of(instruction, index);
        const ImU32 field_color = field != nullptr ? field->text_color : color::kText;
        if (field != nullptr && (field != previous || column == 0)) {
            int cells = 1;  // a long name may cover all bytes of its field in this line
            while (column + cells < columns && i + cells < instruction.length &&
                   field_of(instruction, index + static_cast<std::size_t>(cells)) == field) {
                ++cells;
            }
            const float right = at.x + static_cast<float>(cells) * cell.x;
            ImGui::PushClipRect(at, {right, at.y + small_line}, true);
            text_at(at, field_color, tr(field->name));
            ImGui::PopClipRect();
        }
        previous = field;
        ImGui::PushFont(nullptr, base_size * kMagnifiedSize);
        draw_bits({at.x, at.y + small_line}, shown_.instruction_bytes[index], 0, 8, field_color,
                  with_alpha(field_color, 0.62F));
        ImGui::PopFont();
        const float line_y = at.y + small_line + big_line;
        ImGui::GetWindowDrawList()->AddRectFilled(
            {at.x, line_y}, {at.x + advance * 8, line_y + std::max(1.0F, gap * 0.4F)},
            field_color);
        std::array<char, 4> hex{};
        std::snprintf(hex.data(), hex.size(), "%02X",
                      static_cast<unsigned>(shown_.instruction_bytes[index]));
        text_at({at.x + (advance * 8 - small_advance * 2) / 2, line_y + gap * 0.6F},
                color::kMuted, hex.data());
    }
    const int rows = (instruction.length + columns - 1) / columns;
    ImGui::Dummy({static_cast<float>(std::min<int>(columns, instruction.length)) * cell.x - advance,
                  static_cast<float>(rows) * cell.y});
    draw_operand_notes();
}

void AppUi::draw_operand_notes() const {
    const DecodedInstruction& instruction = *instruction_;
    const auto show = [](const FilledText& text) { ImGui::TextUnformatted(text.data()); };
    ImGui::PushStyleColor(ImGuiCol_Text, color::kAmber);
    if (shown_.is_library_run) {
        ImGui::TextUnformatted(tr(Text::library_from_here));
    } else if (shown_.is_native_run) {
        ImGui::TextUnformatted(tr(Text::full_speed_from_here));
    } else if (shown_.rep_count > 1) {
        show(filled<Text::covers_iterations>(shown_.rep_count));
    }
    ImGui::PopStyleColor();
    for (const MemoryOperand& operand : instruction.memory_operands()) {
        if (!operand.address_known) {
            ImGui::TextUnformatted(tr(Text::many_addresses));
            continue;
        }
        const TextValue address = TextValue::hex(operand.effective_address);
        const FilledText bytes = byte_count(operand.size);
        if (operand.is_read && operand.is_write) {
            show(filled<Text::reads_and_writes>(bytes.data(), address));
        } else if (operand.is_read) {
            show(filled<Text::reads>(bytes.data(), address));
        } else if (operand.is_write) {
            show(filled<Text::writes>(bytes.data(), address));
        } else {
            show(filled<Text::memory_untouched>(address));
        }
        if (operand.is_read && shown_.mem_read_addr == operand.effective_address &&
            operand.size <= 8) {
            const float indent = char_width() * 2;
            ImGui::Indent(indent);
            show(filled<Text::value_there>(
                TextValue::hex(shown_.mem_read_val & value_mask(operand.size))));
            ImGui::Unindent(indent);
        }
    }
    if (instruction.is_rep) {
        show(instruction.string_backward
                 ? filled<Text::iterations_left_down>(instruction.rep_remaining)
                 : filled<Text::iterations_left>(instruction.rep_remaining));
    }
    if (instruction.is_branch || instruction.is_call || instruction.is_return) {
        const TextValue target = TextValue::hex(instruction.branch_target);
        if (!instruction.branch_taken) {
            show(filled<Text::does_not_jump>(target));
        } else if (instruction.branch_target != 0) {
            show(instruction.is_call     ? filled<Text::calls>(target)
                 : instruction.is_return ? filled<Text::returns_to>(target)
                                         : filled<Text::jumps_to>(target));
        }
    }
    if (instruction.is_syscall) {
        ImGui::TextUnformatted(tr(Text::enters_system));
    }
}

// ---------------------------------------------------------------------------
// Bit canvas
// ---------------------------------------------------------------------------

BitCanvas::Frame AppUi::canvas_frame() const noexcept {
    BitCanvas::Frame frame{shown_.prev_regs, canvas_step_};
    frame.is_backward = cursor_ && is_backward_;
    // A recorded step is always shown as a flow, whatever the speed was.
    frame.show_heat = !cursor_ && (mode_ == SpeedMode::Burst || awaits_trigger_);
    frame.is_running = is_busy_;
    frame.can_trigger = can_run_until_match();
    // Finished just before the next step of a run. A single step may take its time.
    frame.step_seconds = is_playing_ ? 0.95F / microscope_hz_ : std::max(1.0F / microscope_hz_, 1.0F);
    if (awaits_trigger_ || (status_.trigger_fired && !cursor_)) {
        switch (active_rule_.type) {
            case TriggerType::BitFlips:
            case TriggerType::BitEqualsOne:
            case TriggerType::BitEqualsZero:
                frame.marked = {active_rule_.target_reg, active_rule_.bit_index};
                break;
            case TriggerType::FlagChanged:
                frame.marked = {RegisterId::RFLAGS, active_rule_.bit_index};
                break;
            case TriggerType::None:
            case TriggerType::RipEquals: break;
        }
    }
    return frame;
}

void AppUi::draw_canvas_panel() {
    if (ImGui::Begin(tr_label(Text::canvas_panel), nullptr,
                     ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_HorizontalScrollbar)) {
        if (const auto bit = canvas_.draw(canvas_frame())) {
            rule_ = {TriggerType::BitFlips, bit->reg, bit->bit, rule_.target_rip};
            run_until_match(rule_);
        }
    }
    ImGui::End();
}

// ---------------------------------------------------------------------------
// Registers and memory
// ---------------------------------------------------------------------------

void AppUi::draw_register_panel() {
    if (ImGui::Begin(tr_label(Text::register_panel), nullptr,
                     ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_HorizontalScrollbar)) {
        reserve_text(2500);
        const float advance = char_width();
        const float row_height = ImGui::GetTextLineHeight() * 1.2F;
        const RegisterSet& registers = shown_.prev_regs;
        for (std::size_t i = 0; i < kTrackedRegisterCount; ++i) {
            const auto id = static_cast<RegisterId>(i);
            const std::uint64_t value = registers.get(id);
            const std::uint64_t flipped = before_ ? before_->flipped_bits(id) : 0;
            const ImVec2 at = ImGui::GetCursorScreenPos();
            text_at(at, flipped != 0 ? color::kAmber : color::kCyan, kRegisterNames[i]);
            std::array<char, 24> hex{};
            std::snprintf(hex.data(), hex.size(), "%016" PRIx64, value);
            text_at({at.x + advance * 7, at.y}, flipped != 0 ? color::kText : color::kMuted,
                    hex.data());
            draw_bits({at.x + advance * 25, at.y}, value, flipped, 64, color::kText, color::kZero);
            ImGui::Dummy({advance * kRegisterColumns, row_height - ImGui::GetStyle().ItemSpacing.y});
        }
        ImGui::Dummy({0, 0});
        const std::uint64_t flipped = before_ ? before_->flipped_bits(RegisterId::RFLAGS) : 0;
        for (std::size_t i = 0; i < kFlags.size(); ++i) {
            const FlagName& flag = kFlags[i];
            const bool is_set = test_bit(registers.rflags, flag.bit);
            if (i > 0) {
                ImGui::SameLine(0, advance * 3);
            }
            ImGui::TextColored(vec(test_bit(flipped, flag.bit) ? color::kAmber
                                   : is_set                    ? color::kText
                                                               : color::kMuted),
                               "%s=%d", flag.name, is_set ? 1 : 0);
        }
    }
    ImGui::End();
}

void AppUi::draw_memory_panel() {
    if (!ImGui::Begin(tr_label(Text::memory_panel), nullptr,
                      ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_HorizontalScrollbar)) {
        ImGui::End();
        return;
    }
    reserve_text(2000);
    if (ImGui::RadioButton(tr_label(Text::stack), !memory_shows_operand_)) {
        memory_shows_operand_ = false;
    }
    ImGui::SameLine();
    if (ImGui::RadioButton(tr_label(Text::operand), memory_shows_operand_)) {
        memory_shows_operand_ = true;
    }
    ByteChanges shown = memory_shows_operand_ ? operand_changes_ : stack_changes_;
    MemoryWindow& window = shown.window;
    std::uint64_t recorded = 0;  // bit i: the recording knows byte i at the shown position
    if (cursor_) {
        ImGui::SameLine();
        ImGui::TextColored(vec(color::kAmber), "%s", tr(Text::rewound_memory));
        const std::uint64_t old_base = window.base;
        if (!memory_shows_operand_) {
            window.pin(shown_.prev_regs.get(RegisterId::RSP), 8);
        } else if (instruction_ && instruction_->memory_count > 0) {
            const MemoryOperand* operand = instruction_->memory_write();
            operand = operand != nullptr ? operand : &instruction_->memory[0];
            if (operand->address_known) {
                window.pin(operand->effective_address, operand->size);
            }
        }
        if (window.base != old_base) {
            window.readable = 0;
        }
        shown.flipped = {};
        shown.heat = {};
        MemoryWindow known = window;
        known.readable = 0;
        // A native run also wrote memory that was not captured, so only its own
        // values are certain. Both are true for the shown position.
        if (before_) {
            overlay(known, before_->mem_write_addr, before_->mem_write_val,
                    before_->mem_access_size);
            const BitDelta delta = before_->delta(RegisterId::MEMORY);
            for (std::uint32_t i = 0; i < 8 && delta.flipped() != 0; ++i) {
                const std::size_t index = known.index_of(before_->mem_write_addr + i);
                const auto flipped = static_cast<std::uint8_t>(delta.flipped() >> (i * 8));
                if (index < MemoryWindow::kSize && flipped != 0) {
                    shown.flipped[index] = flipped;
                    shown.heat[index] = 1;
                }
            }
        }
        overlay(known, shown_.mem_read_addr, shown_.mem_read_val, shown_.mem_access_size);
        recorded = known.readable;
        for (std::size_t i = 0; i < MemoryWindow::kSize; ++i) {
            if (known.is_readable(i)) {
                window.bytes[i] = known.bytes[i];
            }
        }
        window.readable |= recorded;
    }
    if (window.pinned_size == 0) {
        ImGui::TextDisabled(
            "%s", tr(memory_shows_operand_ ? Text::no_memory_yet : Text::no_program));
        ImGui::End();
        return;
    }

    const float advance = char_width();
    const float line = ImGui::GetTextLineHeight();
    const float row_height = line * 1.2F;
    const float cell = advance * 13;  // "0A 00001010" and two columns of space
    ImDrawList* draw = ImGui::GetWindowDrawList();
    for (std::size_t row = 0; row < MemoryWindow::kSize / 8; ++row) {
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const std::uint64_t address = window.base + row * 8;
        const bool has_pin = window.pinned >= address && window.pinned < address + 8;
        std::array<char, 24> text{};
        std::snprintf(text.data(), text.size(), "%c %012" PRIx64, has_pin ? '>' : ' ', address);
        text_at(at, has_pin ? color::kCyan : color::kMuted, text.data());
        for (std::size_t column = 0; column < 8; ++column) {
            const std::size_t i = row * 8 + column;
            const ImVec2 byte_at{at.x + advance * 17 + static_cast<float>(column) * cell, at.y};
            if (!window.is_readable(i)) {
                text_at(byte_at, color::kUnknown, "-- --------");
                continue;
            }
            const bool is_dim = cursor_ && !test_bit(recorded, static_cast<std::uint8_t>(i));
            const float heat = shown.heat[i];
            if (heat > 0.05F) {
                draw->AddRectFilled({byte_at.x - advance * 0.5F, byte_at.y},
                                    {byte_at.x + advance * 11.5F, byte_at.y + line},
                                    with_alpha(color::kAmber, heat * 0.25F));
            }
            if (address + column - window.pinned < window.pinned_size) {
                draw->AddRectFilled({byte_at.x, byte_at.y + line},
                                    {byte_at.x + advance * 11, byte_at.y + line * 1.08F},
                                    color::kCyan);
            }
            std::array<char, 4> hex{};
            std::snprintf(hex.data(), hex.size(), "%02X",
                          static_cast<unsigned>(window.bytes[i]));
            text_at(byte_at, is_dim ? color::kZero : color::kText, hex.data());
            draw_bits({byte_at.x + advance * 3, byte_at.y}, window.bytes[i],
                      heat > 0.5F ? shown.flipped[i] : 0, 8,
                      is_dim ? color::kZero : color::kText,
                      is_dim ? color::kUnknown : color::kZero);
        }
        ImGui::Dummy({advance * 17 + cell * 8, row_height - ImGui::GetStyle().ItemSpacing.y});
    }
    ImGui::End();
}

}  // namespace tashdeb
