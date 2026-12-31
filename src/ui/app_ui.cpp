#include "ui/app_ui.hpp"

#include "ui/draw_util.hpp"
#include "ui/outside_text.hpp"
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

constexpr const char* kInstructionWindow = "Instruction & Machine Bits";
constexpr const char* kCanvasWindow = "Bit Flow";
constexpr const char* kRegisterWindow = "Registers";
constexpr const char* kMemoryWindow = "Memory Bus";
constexpr const char* kTriggerPopup = "bit_trigger";

struct ConditionName {
    const char* name;
    TriggerType type;
};
constexpr std::array<ConditionName, 5> kConditions = {
    {{"Bit flips", TriggerType::BitFlips},
     {"Bit is 1", TriggerType::BitEqualsOne},
     {"Bit is 0", TriggerType::BitEqualsZero},
     {"Flag changes", TriggerType::FlagChanged},
     {"RIP reaches address", TriggerType::RipEquals}}};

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

void format_rule(const BitTriggerRule& rule, std::span<char> out) {
    const auto reg = static_cast<std::size_t>(rule.target_reg);
    const char* name = reg < kRegisterNames.size() ? kRegisterNames[reg] : "?";
    const int bit = rule.bit_index;
    switch (rule.type) {
        case TriggerType::None: out[0] = '\0'; break;
        case TriggerType::BitFlips:
            std::snprintf(out.data(), out.size(), "%s bit %d flipped", name, bit);
            break;
        case TriggerType::BitEqualsOne:
            std::snprintf(out.data(), out.size(), "%s bit %d is 1", name, bit);
            break;
        case TriggerType::BitEqualsZero:
            std::snprintf(out.data(), out.size(), "%s bit %d is 0", name, bit);
            break;
        case TriggerType::FlagChanged:
            std::snprintf(out.data(), out.size(), "%s changed", flag_name(rule.bit_index));
            break;
        case TriggerType::RipEquals:
            std::snprintf(out.data(), out.size(), "RIP reached 0x%" PRIx64, rule.target_rip);
            break;
    }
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

void AppUi::refresh() {
    is_busy_ = worker_.busy();
    status_ = worker_.status();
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
    if (fonts_.load()) {
        prepared_font_size_ = 0;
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
    const float buttons = button_width("...") + button_width("Launch") + button_width("Stop") +
                          spacing * 3;
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - buttons);
    // Dear ImGui edits a text in the order of its bytes. While nobody edits it, Arabic and
    // Hebrew are drawn over it the way they are read.
    const bool is_replaced = ImGui::GetActiveID() != ImGui::GetID("##path") &&
                             has_right_to_left(path_.data());
    if (is_replaced) {
        ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32_BLACK_TRANS);
    }
    bool wants_launch = ImGui::InputTextWithHint("##path", "Path of the program to debug",
                                                 path_.data(), path_.size(),
                                                 ImGuiInputTextFlags_EnterReturnsTrue);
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
    tooltip("Choose a program from your folders");
    if (const auto picked = browser_.draw()) {
        std::snprintf(path_.data(), path_.size(), "%s", picked->c_str());
    }
    const bool has_path = path_[0] != '\0';
    wants_launch |= wrapping_button("Launch", has_path);
    const bool same_program = args_path_ == path_.data();
    if (same_program && !args_.empty() &&
        ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal) && ImGui::BeginTooltip()) {
        ImGui::TextUnformatted("Arguments:");
        for (const std::string& arg : args_) {
            OutsideText(std::string_view(arg).substr(0, 128), fonts_).item(color::kText);
        }
        ImGui::EndTooltip();
    }
    if (wants_launch && has_path) {
        launch(path_.data(), same_program ? args_ : std::vector<std::string>{});
    }
    if (wrapping_button("Stop", status_.state == WorkerState::Stopped ||
                                    status_.state == WorkerState::Running)) {
        stop();
    }
}

void AppUi::draw_transport_row() {
    const bool can_step = cursor_ || is_live_and_stopped();
    ImGui::BeginDisabled(!can_step);
    if (ImGui::Button("Step (F10)")) {
        step();
    }
    ImGui::EndDisabled();
    tooltip(cursor_ ? "Go one recorded step forward" : "Run one instruction");
    if (wrapping_button("Rewind (F9)", !is_busy_ && cursor_.value_or(total_) > 0 &&
                                           timeline_.at(cursor_.value_or(total_) - 1))) {
        rewind();
    }
    tooltip("Go one recorded step back. The program itself does not move.");
    if (wrapping_button(is_busy_ ? "Pause (Space)###play" : "Play (Space)###play",
                        is_busy_ || status_.state == WorkerState::Stopped,
                        button_width("Pause (Space)"))) {
        toggle_play();
    }
    const bool collapsible = can_collapse();
    if (collapsible) {
        ImGui::PushStyleColor(ImGuiCol_Button, vec(rgb(0x155E75)));
        ImGui::PushStyleColor(ImGuiCol_Border, vec(color::kCyan));
    }
    if (wrapping_button("Collapse Loop", collapsible)) {
        collapse_loop();
    }
    if (collapsible) {
        ImGui::PopStyleColor(2);
    }
    tooltip("Run at full speed until the loop is done. Available on a jump back to\n"
            "the start of a loop and on a REP instruction.");

    draw_speed_controls();

    if (wrapping_button("Bit-Trigger...", status_.state == WorkerState::Stopped && !is_busy_)) {
        ImGui::OpenPopup(kTriggerPopup);
    }
    draw_trigger_popup();

    same_line_if_fits(ImGui::GetFrameHeight() + ImGui::CalcTextSize("User Code Only").x +
                      ImGui::GetStyle().ItemInnerSpacing.x);
    if (bool enabled = user_code_only_; ImGui::Checkbox("User Code Only", &enabled)) {
        set_user_code_only(enabled);
    }
    tooltip("Run library functions such as printf at full speed and stop right behind the\n"
            "call. Switch it off to step through library code as well.");
}

void AppUi::draw_timeline_row() {
    const std::uint64_t kept = std::min<std::uint64_t>(total_, timeline_.capacity());
    // Dear ImGui widens the handle of a slider over few whole numbers, up to half the row.
    // With a double it stays narrow. The format rounds to whole steps, exact up to 2^53.
    const auto first = static_cast<double>(total_ - kept);
    const auto last = static_cast<double>(std::max<std::uint64_t>(total_, 1));
    auto position = static_cast<double>(cursor_.value_or(total_));
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("Timeline");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-1);
    ImGui::BeginDisabled(is_busy_ || total_ == 0);
    if (ImGui::SliderScalar("##timeline", ImGuiDataType_Double, &position, &first, &last,
                            "after step %.0f",
                            ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoInput)) {
        seek(static_cast<std::uint64_t>(position));
    }
    ImGui::EndDisabled();
    if (!ImGui::IsItemActive()) {
        tooltip("Drag to go through the recorded steps. The right end is where the program is.");
    }
}

void AppUi::draw_speed_controls() {
    const auto radio = [this](const char* label, SpeedMode wanted) {
        same_line_if_fits(ImGui::GetFrameHeight() + ImGui::CalcTextSize(label).x +
                          ImGui::GetStyle().ItemInnerSpacing.x);
        if (ImGui::RadioButton(label, mode_ == wanted)) {
            set_mode(wanted);
        }
    };
    radio("Microscope", SpeedMode::Microscope);
    radio("Burst Heat", SpeedMode::Burst);

    const float width = char_width() * 22;
    same_line_if_fits(width);
    ImGui::SetNextItemWidth(width);
    if (mode_ == SpeedMode::Microscope) {
        ImGui::SliderFloat("##microscope_hz", &microscope_hz_, 0.5F, 10.0F, "%.1f steps/s",
                           ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp);
    } else {
        ImGui::SliderFloat("##burst_hz", &burst_hz_, 100.0F, 5000.0F, "%.0f steps/s",
                           ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp);
    }
    // Not while the slider moves: every new run starts with a step.
    if (ImGui::IsItemDeactivatedAfterEdit() && is_playing_) {
        start_run();
    }
    tooltip("The requested speed");
}

void AppUi::draw_trigger_popup() {
    if (!ImGui::BeginPopup(kTriggerPopup)) {
        return;
    }
    const float width = char_width() * 26;
    ImGui::TextUnformatted("Run without animation and stop when");
    const auto condition = std::ranges::find(kConditions, rule_.type, &ConditionName::type);
    ImGui::SetNextItemWidth(width);
    if (ImGui::BeginCombo("Condition", condition->name)) {
        for (const ConditionName& item : kConditions) {
            if (ImGui::Selectable(item.name, item.type == rule_.type)) {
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
        ImGui::InputScalar("Address", ImGuiDataType_U64, &rule_.target_rip, nullptr, nullptr,
                           "%" PRIx64, ImGuiInputTextFlags_CharsHexadecimal);
    } else if (rule_.type == TriggerType::FlagChanged) {
        if (ImGui::BeginCombo("Flag", flag_name(rule_.bit_index))) {
            for (const FlagName& flag : kFlags) {
                if (ImGui::Selectable(flag.name, flag.bit == rule_.bit_index)) {
                    rule_.bit_index = flag.bit;
                }
            }
            ImGui::EndCombo();
        }
    } else {
        const auto selected = static_cast<std::size_t>(rule_.target_reg);
        if (ImGui::BeginCombo("Register", kRegisterNames[selected])) {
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
        ImGui::SliderScalar("Bit", ImGuiDataType_U8, &rule_.bit_index, &kFirst, &kLast, "%u",
                            ImGuiSliderFlags_AlwaysClamp);
    }
    if (ImGui::Button("Run Until Match", {width, 0})) {
        run_until_match(rule_);
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

void AppUi::draw_status_row() {
    std::array<char, 256> text{};
    ImU32 text_color = color::kMuted;
    const char* message = status_.message.data();
    const auto print = [&](ImU32 wanted, const char* format, auto... values) {
        text_color = wanted;
        std::snprintf(text.data(), text.size(), format, values...);
    };
    const bool has_message = message[0] != '\0';
    const StopReason reason = status_.last_stop ? status_.last_stop->reason : StopReason::Paused;
    if (cursor_) {
        print(color::kAmber, "Rewound: after step %" PRIu64 " of %" PRIu64, *cursor_, total_);
    } else {
        switch (status_.state) {
            case WorkerState::NoTarget:
                if (has_message) {
                    print(color::kRed, "%s", message);
                } else {
                    print(color::kMuted, "%s", "Enter the path of a program and press Launch");
                }
                break;
            case WorkerState::Running:
                if (awaits_trigger_) {
                    std::array<char, 64> rule{};
                    format_rule(active_rule_, rule);
                    print(color::kGreen, "Running until: %s", rule.data());
                } else if (seconds_in_library_ > 0.3F) {
                    print(color::kGreen, "%s", "Running library code at full speed");
                } else {
                    print(color::kGreen, "%s", "Running");
                }
                break;
            case WorkerState::Stopped:
                if (status_.trigger_fired) {
                    std::array<char, 64> rule{};
                    format_rule(active_rule_, rule);
                    print(color::kAmber, "Trigger matched: %s", rule.data());
                } else if (has_message && reason != StopReason::Paused) {
                    print(color::kRed, "%s", message);
                } else if (const auto [first, last] = status_.user_code_range;
                           user_code_only_ && first < last &&
                           (status_.registers.rip < first || status_.registers.rip >= last)) {
                    print(color::kCyan, "%s", "Stopped in library code. F10 runs back to the program.");
                } else {
                    print(color::kCyan, "%s", "Stopped");
                }
                break;
            case WorkerState::Exited:
                if (reason == StopReason::TargetExited) {
                    print(color::kMuted, "The program ended with exit code %" PRId64,
                          status_.last_stop->code);
                } else {
                    print(color::kMuted, "The program ended: %s", message);
                }
                break;
        }
    }
    // A message can hold the path of the program.
    OutsideText(text.data(), fonts_).item(text_color);

    const auto add = [&](ImU32 wanted, const char* format, auto... values) {
        std::snprintf(text.data(), text.size(), format, values...);
        same_line_if_fits(ImGui::CalcTextSize(text.data()).x + char_width() * 2);
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + char_width() * 2);
        ImGui::PushStyleColor(ImGuiCol_Text, wanted);
        ImGui::TextUnformatted(text.data());
        ImGui::PopStyleColor();
    };
    add(color::kMuted, "Steps %" PRIu64, status_.steps);
    if (mode_ == SpeedMode::Burst) {
        add(color::kMuted, "Requested %.0f steps/s", static_cast<double>(burst_hz_));
    }
    const double achieved = status_.steps_per_second;
    if (achieved > 0) {
        const bool is_late = is_playing_ && mode_ == SpeedMode::Burst &&
                             achieved < static_cast<double>(burst_hz_) * 0.9;
        add(is_late ? color::kAmber : color::kText,
            achieved < 100 ? "Achieved %.1f steps/s" : "Achieved %.0f steps/s", achieved);
    } else if (mode_ == SpeedMode::Burst) {
        add(color::kMuted, "%s", "Achieved - steps/s");
    }
    add(color::kMuted, "%.0f FPS", static_cast<double>(ImGui::GetIO().Framerate));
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
        ImGui::DockBuilderDockWindow(kInstructionWindow, left);
        ImGui::DockBuilderDockWindow(kCanvasWindow, center);
        ImGui::DockBuilderDockWindow(kRegisterWindow, center);
        ImGui::DockBuilderDockWindow(kMemoryWindow, bottom);
        ImGui::DockBuilderFinish(root);
    }
    ImGui::DockSpace(root);
    ImGui::End();
}

// ---------------------------------------------------------------------------
// Instruction panel
// ---------------------------------------------------------------------------

void AppUi::draw_instruction_panel() {
    if (ImGui::Begin(kInstructionWindow, nullptr, ImGuiWindowFlags_NoCollapse)) {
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
        ImGui::TextDisabled("Recorded steps (the code around them was not read)");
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
                    text_at({x, at.y}, color::kAmber, "(loop)");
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
        ImGui::TextDisabled("%s", has_state ? "There is no valid instruction at RIP"
                                  : status_.state == WorkerState::Exited && total_ > 0
                                      ? "Press F9 to look back at the recorded steps"
                                      : "No program is loaded");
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
            text_at(at, field_color, field->name);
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
    if (shown_.is_library_run) {
        ImGui::TextColored(vec(color::kAmber), "Library code from here on, run at full speed");
    } else if (shown_.is_native_run) {
        ImGui::TextColored(vec(color::kAmber),
                           "This entry is a run at full speed that starts here");
    } else if (shown_.rep_count > 1) {
        ImGui::TextColored(vec(color::kAmber), "This entry covers %" PRIu64 " iterations",
                           shown_.rep_count);
    }
    for (const MemoryOperand& operand : instruction.memory_operands()) {
        if (!operand.address_known) {
            ImGui::TextUnformatted("Uses many addresses at once");
            continue;
        }
        const char* verb = operand.is_read && operand.is_write ? "Reads and writes"
                           : operand.is_read                   ? "Reads"
                           : operand.is_write                  ? "Writes"
                                                               : nullptr;
        if (verb == nullptr) {
            ImGui::Text("Address 0x%" PRIx64 ", memory is not touched",
                        operand.effective_address);
            continue;
        }
        ImGui::Text("%s %u byte%s at 0x%" PRIx64, verb, operand.size,
                    operand.size == 1 ? "" : "s", operand.effective_address);
        if (operand.is_read && shown_.mem_read_addr == operand.effective_address &&
            operand.size <= 8) {
            ImGui::Text("  value there: 0x%" PRIx64,
                        shown_.mem_read_val & value_mask(operand.size));
        }
    }
    if (instruction.is_rep) {
        ImGui::Text("Iterations left: %" PRIu64 "%s", instruction.rep_remaining,
                    instruction.string_backward ? ", addresses count down" : "");
    }
    if (instruction.is_branch || instruction.is_call || instruction.is_return) {
        const char* kind = instruction.is_call     ? "Calls"
                           : instruction.is_return ? "Returns to"
                                                   : "Jumps to";
        if (!instruction.branch_taken) {
            ImGui::Text("Does not jump to 0x%" PRIx64, instruction.branch_target);
        } else if (instruction.branch_target != 0) {
            ImGui::Text("%s 0x%" PRIx64, kind, instruction.branch_target);
        }
    }
    if (instruction.is_syscall) {
        ImGui::TextUnformatted("Enters the operating system");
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
    if (ImGui::Begin(kCanvasWindow, nullptr,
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
    if (ImGui::Begin(kRegisterWindow, nullptr,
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
    if (!ImGui::Begin(kMemoryWindow, nullptr,
                      ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_HorizontalScrollbar)) {
        ImGui::End();
        return;
    }
    reserve_text(2000);
    if (ImGui::RadioButton("Stack (RSP)", !memory_shows_operand_)) {
        memory_shows_operand_ = false;
    }
    ImGui::SameLine();
    if (ImGui::RadioButton("Instruction operand", memory_shows_operand_)) {
        memory_shows_operand_ = true;
    }
    ByteChanges shown = memory_shows_operand_ ? operand_changes_ : stack_changes_;
    MemoryWindow& window = shown.window;
    std::uint64_t recorded = 0;  // bit i: the recording knows byte i at the shown position
    if (cursor_) {
        ImGui::SameLine();
        ImGui::TextColored(vec(color::kAmber),
                           "Rewound: dim bytes are as they are now, not as they were");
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
        ImGui::TextDisabled("%s", memory_shows_operand_
                                      ? "No instruction has used memory yet"
                                      : "No program is loaded");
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
