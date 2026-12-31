#include "ui/bit_canvas.hpp"

#include "ui/draw_util.hpp"
#include "ui/language.hpp"

#include <algorithm>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace tashdeb {
namespace {

// ---------------------------------------------------------------------------
// Timing: every stage is a part of the animation time from 0 to 1
// ---------------------------------------------------------------------------

struct Stage {
    float begin;
    float end;
};
constexpr Stage kFetch{0.00F, 0.30F};
constexpr Stage kOperands{0.25F, 0.65F};
constexpr Stage kAddress{0.25F, 0.44F};    // the first part of the operands, if the
constexpr Stage kMemoryRead{0.44F, 0.65F};  // address of a memory value comes first
constexpr Stage kWriteback{0.60F, 1.00F};

constexpr float kStagger = 0.45F;      // of a stage: how much later the last bit starts
constexpr float kIgnitionFade = 0.3F;  // seconds
constexpr float kIgnitionEnd = 1.5F;   // seconds after which nothing glows any more

// A value flies in lanes of 16 bits, one behind the other and the lowest bit first, so
// that every lane can be read like the digits it came from.
constexpr int kLaneBits = 16;

int lane_count(int bits) { return (bits + kLaneBits - 1) / kLaneBits; }

// When a bit starts: 0 = first, 1 = last.
float start_order(int bit, int bits) {
    constexpr float kLaneDelay = 0.7F;
    const auto place = static_cast<float>(bit % kLaneBits) +
                       static_cast<float>(bit / kLaneBits) * kLaneDelay;
    const float last = static_cast<float>(std::min(bits, kLaneBits) - 1) +
                       static_cast<float>(lane_count(bits) - 1) * kLaneDelay;
    return last > 0 ? place / last : 0.0F;
}

// How far the bit has flown: below 0 it waits, above 1 it has arrived.
float flight_of(Stage stage, int bit, int bits, float progress) {
    const float length = stage.end - stage.begin;
    return (progress - stage.begin - start_order(bit, bits) * kStagger * length) /
           ((1 - kStagger) * length);
}

float landing_time(Stage stage, int bit, int bits) {
    return stage.begin +
           (stage.end - stage.begin) * (1 - kStagger + start_order(bit, bits) * kStagger);
}

bool is_active(Stage stage, float progress) {
    return progress >= stage.begin && progress < stage.end;
}

// ---------------------------------------------------------------------------
// Heat
// ---------------------------------------------------------------------------

constexpr float kHeatMemory = 0.5F;      // seconds after which a flip counts 1/e
constexpr float kFewestSteps = 10.0F;    // a single step is no frequency yet
constexpr float kHottest = 0.1F;         // flips per step that give the full color
constexpr std::uint32_t kCold = 0x16213A;

constexpr float kFlowColumns = 151;  // cells: sources 36, gap 10, core 22, gap 10, registers 73
constexpr float kHeatColumns = 111;  // cells: core 22, gap 13, registers 76
constexpr float kSourceWidth = 35.5F;
constexpr float kCoreWidth = 22;
constexpr float kBitColumns = 67.5F;  // 64 bits and seven half gaps
constexpr float kSmallestDigit = 7;   // pixels; below that, bits are drawn as blocks

ImU32 mix(std::uint32_t from, std::uint32_t to, float amount) {
    const auto channel = [&](int shift) {
        const auto a = static_cast<float>((from >> shift) & 0xFF);
        const auto b = static_cast<float>((to >> shift) & 0xFF);
        return static_cast<std::uint32_t>(a + (b - a) * amount) << shift;
    };
    return rgb(channel(16) | channel(8) | channel(0));
}

// Deep slate, then electric cyan, then bright amber.
ImU32 thermal(float heat) {
    return heat < 0.5F ? mix(kCold, color::kCyanHex, heat * 2)
                       : mix(color::kCyanHex, color::kAmberHex, std::min(heat * 2 - 1, 1.0F));
}

ImVec2 bezier(ImVec2 a, ImVec2 b, ImVec2 c, ImVec2 d, float t) {
    const float u = 1 - t;
    const float wa = u * u * u;
    const float wb = 3 * u * u * t;
    const float wc = 3 * u * t * t;
    const float wd = t * t * t;
    return {a.x * wa + b.x * wb + c.x * wc + d.x * wd, a.y * wa + b.y * wb + c.y * wc + d.y * wd};
}

// The spline between two points leaves and arrives horizontally or vertically.
struct Spline {
    ImVec2 a, b, c, d;

    Spline(ImVec2 from, ImVec2 to, bool vertical) : a(from), b(from), c(to), d(to) {
        if (vertical) {
            b.y = c.y = (from.y + to.y) * 0.5F;
        } else {
            b.x = c.x = (from.x + to.x) * 0.5F;
        }
    }
    [[nodiscard]] ImVec2 at(float t) const { return bezier(a, b, c, d, std::clamp(t, 0.0F, 1.0F)); }
};

void draw_wire(ImVec2 from, ImVec2 to, bool vertical, ImU32 tint, float thickness) {
    const Spline spline(from, to, vertical);
    ImGui::GetWindowDrawList()->AddBezierCubic(spline.a, spline.b, spline.c, spline.d, tint,
                                               thickness, 24);
}

void draw_box(ImVec2 min, ImVec2 max, ImU32 border, float thickness, float glow = 0) {
    ImDrawList* draw = ImGui::GetWindowDrawList();
    draw->AddRectFilled(min, max, rgb(0x111A2E));
    if (glow > 0.01F) {
        draw->AddRectFilled(min, max, with_alpha(color::kCyan, glow * 0.3F));
    }
    draw->AddRect(min, max, border, 0, thickness);
}

Stage stage_of(const DataTransferEdge& edge, bool has_address) {
    switch (edge.kind) {
        case TransferKind::FETCH: return kFetch;
        case TransferKind::READ_SRC:
            if (edge.to == FlowNode::Agu) {
                return kAddress;
            }
            return edge.from == FlowNode::Memory && has_address ? kMemoryRead : kOperands;
        case TransferKind::WRITE_DST:
        case TransferKind::FLAG_UPDATE: break;
    }
    return kWriteback;
}

int bit_count(const DataTransferEdge& edge) {
    return static_cast<int>(std::min<std::uint32_t>(edge.size, 8)) * 8;
}

}  // namespace

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------

void BitCanvas::update(const TraceTimeline& timeline, const InstructionDecoder& decoder,
                       const Frame& frame) {
    update_heat(timeline);
    if (!frame.step) {
        step_.reset();
        instruction_.reset();
        plan_ = {};
        return;
    }
    if (step_ && step_->step_index == frame.step->step_index) {
        const float passed = ImGui::GetIO().DeltaTime;
        if (frame.is_backward != is_backward_) {
            // The bits turn around where they are.
            seconds_ = std::min(seconds_, duration_);
            is_backward_ = frame.is_backward;
        }
        seconds_ = is_backward_ ? std::max(seconds_ - passed, 0.0F) : seconds_ + passed;
        return;
    }
    step_ = frame.step;
    instruction_ = decoder.decode(*step_);
    plan_ = instruction_ ? build_flow_plan(*step_, *instruction_) : StepFlowPlan{};
    duration_ = std::max(frame.step_seconds, 0.05F);
    is_backward_ = frame.is_backward;
    seconds_ = frame.show_heat ? duration_ + kIgnitionEnd : is_backward_ ? duration_ : 0.0F;
}

void BitCanvas::update_heat(const TraceTimeline& timeline) {
    FlipCounts now;
    timeline.copy_flip_counts(now);
    if (now.clears != counts_.clears) {
        counts_ = {};
        recent_flips_ = {};
        recent_steps_ = 0;
    }
    seconds_since_step_ += ImGui::GetIO().DeltaTime;
    // While the target stands still, the picture stays as it is.
    if (now.steps != counts_.steps) {
        const float fade = std::exp(-std::min(seconds_since_step_, 0.1F) / kHeatMemory);
        seconds_since_step_ = 0;
        recent_steps_ = recent_steps_ * fade + static_cast<float>(now.steps - counts_.steps);
        for (std::size_t reg = 0; reg < kTrackedRegisterCount; ++reg) {
            for (std::size_t bit = 0; bit < 64; ++bit) {
                recent_flips_[reg][bit] =
                    recent_flips_[reg][bit] * fade +
                    static_cast<float>(now.flips[reg][bit] - counts_.flips[reg][bit]);
            }
        }
    }
    counts_ = now;
}

bool BitCanvas::is_animating() const noexcept {
    return step_ && (is_backward_ ? seconds_ > 0 : seconds_ < duration_ + kIgnitionEnd);
}

float BitCanvas::progress() const noexcept {
    return step_ ? std::clamp(seconds_ / duration_, 0.0F, 1.0F) : 1.0F;
}

float BitCanvas::heat(RegisterBit bit) const noexcept {
    const auto reg = static_cast<std::size_t>(bit.reg);
    if (reg >= kTrackedRegisterCount || bit.bit > 63) {
        return 0;
    }
    const float frequency = recent_flips_[reg][bit.bit] / std::max(recent_steps_, kFewestSteps);
    return std::min(std::sqrt(frequency / kHottest), 1.0F);
}

const DataTransferEdge* BitCanvas::find_edge(TransferKind kind, RegisterId reg) const noexcept {
    for (const DataTransferEdge& edge : plan_.edges()) {
        if (edge.kind == kind && edge.reg == reg) {
            return &edge;
        }
    }
    return nullptr;
}

bool BitCanvas::uses(FlowNode node) const noexcept {
    return std::ranges::any_of(plan_.edges(), [node](const DataTransferEdge& edge) {
        return edge.from == node || edge.to == node;
    });
}

// ---------------------------------------------------------------------------
// Layout
// ---------------------------------------------------------------------------

ImVec2 BitCanvas::BitGrid::center(int bit) const noexcept {
    const int place = in_byte_order ? bit / 8 * 8 + 7 - bit % 8 : bits - 1 - bit;
    const int column = place % columns;
    return {origin.x + (static_cast<float>(column) + static_cast<float>(column / 8) * 0.5F + 0.5F) *
                           cell,
            origin.y + (static_cast<float>(place / columns) + 0.5F) * row};
}

// The largest digits that fit into cells of this width.
void BitCanvas::choose_digits(float cell) {
    const float digit_width = char_width() / ImGui::GetFontSize();
    layout_.cell = cell;
    layout_.font = std::max(std::floor(cell / digit_width), 1.0F);
    layout_.advance = layout_.font * digit_width;
    if (layout_.font != prepared_font_) {
        prepared_font_ = layout_.font;
        ImGui::PushFont(nullptr, layout_.font / ImGui::GetStyle().FontScaleDpi);
        prepare_glyphs();
        ImGui::PopFont();
    }
}

void BitCanvas::lay_out_bank(float left, float top, RegisterId last_row) {
    for (std::size_t i = 0; i < kGprCount; ++i) {
        layout_.bank_registers[i] = static_cast<RegisterId>(i);
    }
    layout_.bank_registers[kBankRows - 1] = last_row;
    layout_.bank.min = {left, top};
    layout_.bank.max = {left + kBitColumns * layout_.cell,
                        top + static_cast<float>(kBankRows) * layout_.row};
}

BitCanvas::BitGrid BitCanvas::bank_grid(std::size_t row) const noexcept {
    return {{layout_.bank.min.x, layout_.bank.min.y + static_cast<float>(row) * layout_.row},
            layout_.cell,
            layout_.row};
}

std::optional<ImVec2> BitCanvas::position_of(RegisterBit bit) const noexcept {
    const auto found = std::ranges::find(layout_.bank_registers, bit.reg);
    if (!is_drawn_ || found == layout_.bank_registers.end() || bit.bit > 63) {
        return std::nullopt;
    }
    return bank_grid(static_cast<std::size_t>(found - layout_.bank_registers.begin()))
        .center(bit.bit);
}

std::optional<RegisterBit> BitCanvas::bit_at(ImVec2 position) const noexcept {
    for (std::size_t i = 0; i < kFlags.size(); ++i) {
        if (layout_.flags[i].contains(position)) {
            return RegisterBit{RegisterId::RFLAGS, kFlags[i].bit};
        }
    }
    if (!layout_.bank.contains(position)) {
        return std::nullopt;
    }
    const float x = (position.x - layout_.bank.min.x) / layout_.cell;
    const auto byte = static_cast<int>(x / 8.5F);
    const auto column = static_cast<int>(x - static_cast<float>(byte) * 8.5F);
    const auto row = static_cast<std::size_t>((position.y - layout_.bank.min.y) / layout_.row);
    if (byte > 7 || column > 7 || row >= kBankRows) {
        return std::nullopt;  // between two bytes
    }
    return RegisterBit{layout_.bank_registers[row],
                       static_cast<std::uint8_t>(63 - byte * 8 - column)};
}

void BitCanvas::lay_out_flow(const Box& area) {
    const float width = area.max.x - area.min.x;
    const float height = area.max.y - area.min.y;
    const float digit_width = char_width() / ImGui::GetFontSize();
    // Above the registers is a line of bit numbers, below them the memory write.
    constexpr float kRows = 1 + static_cast<float>(kBankRows) + 2.5F;
    layout_.row = height / kRows;
    choose_digits(std::min(width / kFlowColumns, layout_.row * 0.95F * digit_width));
    layout_.row = std::min(layout_.row, layout_.font * 1.9F);
    const float cell = layout_.cell;

    lay_out_bank(area.max.x - kBitColumns * cell, area.min.y + layout_.row, RegisterId::RIP);
    const float memory_top = layout_.bank.max.y + layout_.row * 0.5F;
    layout_.memory_write = {{layout_.bank.min.x - 5.5F * cell, memory_top},
                            {area.max.x, memory_top + layout_.row * 2}};

    const float used = layout_.memory_write.max.y - area.min.y;
    const float gap = (width - (kSourceWidth + kCoreWidth + 73) * cell) / 2;
    const float left = area.min.x + kSourceWidth * cell + gap;
    const float right = left + kCoreWidth * cell;
    const auto box = [&](float from, float to, float until) {
        return Box{{left, area.min.y + used * from}, {until, area.min.y + used * to}};
    };
    layout_.decoder = box(0.0F, 0.19F, right);
    layout_.agu = box(0.27F, 0.41F, left + 17 * cell);
    layout_.alu = box(0.47F, 0.74F, right);
    for (std::size_t i = 0; i < layout_.flags.size(); ++i) {
        const float step = kCoreWidth * cell / static_cast<float>(layout_.flags.size());
        const float x = left + static_cast<float>(i) * step;
        layout_.flags[i] = {{x + cell * 0.2F, area.min.y + used * 0.87F},
                            {x + step - cell * 0.2F, area.min.y + used}};
    }
    lay_out_nodes({area.min, {area.max.x, area.min.y + used}});
}

void BitCanvas::lay_out_nodes(const Box& area) {
    layout_.node_count = 0;
    layout_.hidden_nodes = 0;
    const float cell = layout_.cell;
    const float row = std::min(layout_.row, layout_.font * 1.3F);
    const float space = row * 0.7F;
    float y = area.min.y;
    for (const DataTransferEdge& edge : plan_.edges()) {
        const bool is_source = edge.kind == TransferKind::READ_SRC && edge.reg != RegisterId::RFLAGS;
        if (edge.kind != TransferKind::FETCH && !is_source) {
            continue;
        }
        // A register that takes part in the address and in the calculation is one node.
        const auto nodes = std::span(layout_.nodes).first(layout_.node_count);
        if (edge.reg != RegisterId::MEMORY &&
            std::ranges::any_of(nodes, [&](const Node& node) { return node.edge->reg == edge.reg; })) {
            continue;
        }
        const int rows = (bit_count(edge) + 31) / 32;
        const float height = (static_cast<float>(rows) + 1.6F) * row;
        if (layout_.node_count == kMaxNodes || y + height > area.max.y) {
            ++layout_.hidden_nodes;
            continue;
        }
        Node& node = layout_.nodes[layout_.node_count++];
        node.edge = &edge;
        node.box = {{area.min.x, y}, {area.min.x + kSourceWidth * cell, y + height}};
        node.grid = {{area.min.x + cell, y + row * 1.25F}, cell, row, 32, bit_count(edge),
                     edge.kind == TransferKind::FETCH};
        y += height + space;
    }
}

// ---------------------------------------------------------------------------
// Parts used by both views
// ---------------------------------------------------------------------------

void BitCanvas::draw_text(ImVec2 position, ImU32 tint, const char* text, float max_width) const {
    const char* end = nullptr;  // behind the last letter that fits
    ImGui::GetFont()->CalcTextSizeA(layout_.font, max_width + layout_.advance * 0.01F, 0.0F, text,
                                    nullptr, &end);
    ImGui::GetWindowDrawList()->AddText(ImGui::GetFont(), layout_.font, position, tint, text, end);
}

void BitCanvas::draw_digit(ImVec2 center, bool is_one, ImU32 tint) const {
    ImDrawList* draw = ImGui::GetWindowDrawList();
    if (layout_.font < kSmallestDigit) {
        const float half = layout_.cell * (is_one ? 0.4F : 0.2F);
        draw->AddRectFilled({center.x - half, center.y - half}, {center.x + half, center.y + half},
                            tint);
        return;
    }
    const char* text = is_one ? "1" : "0";
    draw->AddText(ImGui::GetFont(), layout_.font,
                  {center.x - layout_.advance * 0.5F, center.y - layout_.font * 0.5F}, tint, text,
                  text + 1);
}

void BitCanvas::draw_bank_labels() const {
    for (int byte = 0; byte < 8; ++byte) {
        std::array<char, 4> text{};
        const int bit = 63 - byte * 8;
        std::snprintf(text.data(), text.size(), "%d", bit);
        draw_text({bank_grid(0).center(bit).x - layout_.cell * 0.5F,
                   layout_.bank.min.y - layout_.font * 1.15F},
                  color::kZero, text.data(), layout_.cell * 4);
    }
    draw_text({bank_grid(0).center(0).x - layout_.cell * 0.5F,
               layout_.bank.min.y - layout_.font * 1.15F},
              color::kZero, "0", layout_.cell * 2);
}

void BitCanvas::draw_mark(RegisterBit bit) const {
    Box box{};
    if (const auto center = position_of(bit)) {
        box = {{center->x - layout_.cell * 0.7F, center->y - layout_.row * 0.5F},
               {center->x + layout_.cell * 0.7F, center->y + layout_.row * 0.5F}};
    } else if (bit.reg == RegisterId::RFLAGS) {
        for (std::size_t i = 0; i < kFlags.size(); ++i) {
            if (kFlags[i].bit == bit.bit) {
                box = layout_.flags[i];
            }
        }
    }
    if (box.max.x > box.min.x) {
        ImGui::GetWindowDrawList()->AddRect(box.min, box.max, color::kText, 0, layout_.line * 2);
    }
}

void BitCanvas::draw_tooltip(RegisterBit bit, const Frame& frame) const {
    if (!ImGui::BeginTooltip()) {
        return;
    }
    const auto reg = static_cast<std::size_t>(bit.reg);
    const char* flag = bit.reg == RegisterId::RFLAGS ? flag_name(bit.bit) : "?";
    ImGui::PushStyleColor(ImGuiCol_Text, color::kCyan);
    const auto show = [](const FilledText& text) { ImGui::TextUnformatted(text.data()); };
    show(flag[0] != '?' ? filled<Text::flag_bit_name>(kRegisterNames[reg], int{bit.bit}, flag)
                        : filled<Text::bit_name>(kRegisterNames[reg], int{bit.bit}));
    ImGui::PopStyleColor();
    show(filled<Text::bit_weight>(int{bit.bit}, std::uint64_t{1} << bit.bit));
    const std::uint64_t flips = counts_.flips[reg][bit.bit];
    if (flips == 1) {
        ImGui::TextUnformatted(tr(Text::flipped_once));
    } else {
        show(filled<Text::flipped_times>(flips));
    }
    if (frame.step) {
        const int before = test_bit(frame.step->prev_regs.get(bit.reg), bit.bit) ? 1 : 0;
        const int after = test_bit(frame.step->curr_regs.get(bit.reg), bit.bit) ? 1 : 0;
        show(is_backward_ ? filled<Text::next_step_bit>(before, after)
                          : filled<Text::last_step_bit>(before, after));
    } else {
        show(filled<Text::bit_now>(test_bit(frame.registers.get(bit.reg), bit.bit) ? 1 : 0));
    }
    if (frame.can_trigger) {
        ImGui::TextDisabled("%s", tr(Text::click_bit));
    }
    ImGui::EndTooltip();
}

// ---------------------------------------------------------------------------
// Flow view
// ---------------------------------------------------------------------------

void BitCanvas::draw_flow_caption(const Box& area, const Frame& frame) const {
    FilledText text{};
    ImU32 tint = color::kText;
    const char* what = tr(!is_backward_    ? Text::last_step
                          : progress() > 0 ? Text::going_back
                                           : Text::next_step);
    if (!step_) {
        tint = color::kMuted;
        std::snprintf(text.data(), text.size(), "%s",
                      tr(frame.registers == RegisterSet{} ? Text::no_program : Text::no_step_yet));
    } else if (step_->is_native_run) {
        tint = color::kAmber;
        const TextValue from = TextValue::hex(step_->prev_regs.rip, false);
        const TextValue to = TextValue::hex(step_->curr_regs.rip, false);
        text = step_->is_library_run ? filled<Text::skipped_library>(from, to)
                                     : filled<Text::ran_full_speed>(from, to);
    } else if (!instruction_) {
        text = filled<Text::step_handler>(what);
    } else if (step_->rep_count > 1) {
        text = filled<Text::step_iterations>(what, instruction_->text.data(), step_->rep_count);
    } else {
        text = filled<Text::step_caption>(what, instruction_->text.data());
    }

    struct StageName {
        Text name;
        Stage stage;
    };
    constexpr std::array<StageName, 3> kStages = {
        {{Text::stage_fetch, kFetch},
         {Text::stage_operands, kOperands},
         {Text::stage_writeback, kWriteback}}};
    const float advance = char_width();
    const float line = ImGui::GetTextLineHeight();
    const float gap = advance * 2.5F;
    float left = area.max.x - advance;
    for (const StageName& entry : kStages) {
        left -= ImGui::CalcTextSize(tr(entry.name)).x + gap;
    }
    const ImVec4 clip{area.min.x, area.min.y, left - advance, area.max.y};
    ImDrawList* draw = ImGui::GetWindowDrawList();
    draw->AddText(nullptr, 0, area.min, tint, text.data(), nullptr, 0, &clip);
    if (plan_.count == 0) {
        return;
    }
    float x = left;
    const float now = progress();
    for (const StageName& entry : kStages) {
        const float width = ImGui::CalcTextSize(tr(entry.name)).x;
        const float done =
            std::clamp((now - entry.stage.begin) / (entry.stage.end - entry.stage.begin), 0.0F, 1.0F);
        text_at({x, area.min.y},
                is_active(entry.stage, now) ? color::kCyan
                : done > 0                  ? color::kMuted
                                            : color::kZero,
                tr(entry.name));
        const float y = area.min.y + line * 1.1F;
        draw->AddRectFilled({x, y}, {x + width, y + layout_.line * 2}, color::kUnknown);
        draw->AddRectFilled({x, y}, {x + width * done, y + layout_.line * 2}, color::kCyan);
        x += width + gap;
    }
}

void BitCanvas::draw_wires() const {
    const float now = progress();
    const bool has_address = uses(FlowNode::Agu);
    const auto tint = [&](bool is_used, float since) {
        return !is_used ? with_alpha(color::kUnknown, 0.6F)
                        : with_alpha(color::kCyan, now >= since ? 0.45F : 0.15F);
    };
    const float line = layout_.line;
    // What to do reaches the units from the decoder, together with an immediate value.
    const float agu_x = layout_.agu.center().x;
    draw_wire({agu_x, layout_.decoder.max.y}, {agu_x, layout_.agu.min.y}, true,
              tint(has_address, kFetch.end), line);
    const float side_x = (layout_.agu.max.x + layout_.alu.max.x) * 0.5F;
    draw_wire({side_x, layout_.decoder.max.y}, {side_x, layout_.alu.min.y}, true,
              tint(uses(FlowNode::Alu), kFetch.end), line);

    for (const Node& node : std::span(layout_.nodes).first(layout_.node_count)) {
        const ImVec2 from{node.box.max.x, node.box.center().y};
        for (const DataTransferEdge& edge : plan_.edges()) {
            const bool same = edge.reg == RegisterId::MEMORY ? node.edge == &edge
                                                             : edge.reg == node.edge->reg &&
                                                                   edge.kind == TransferKind::READ_SRC;
            if (!same) {
                continue;
            }
            const Box& to = edge.to == FlowNode::Decoder ? layout_.decoder
                            : edge.to == FlowNode::Agu   ? layout_.agu
                                                         : layout_.alu;
            draw_wire(from, {to.min.x, to.center().y}, false,
                      tint(true, stage_of(edge, has_address).begin), line);
        }
        if (node.edge->kind == TransferKind::READ_SRC && node.edge->reg == RegisterId::MEMORY &&
            has_address) {
            draw_wire({layout_.agu.min.x, layout_.agu.max.y - line}, from, false,
                      tint(true, kAddress.end), line);
        }
    }
    for (const DataTransferEdge& edge : plan_.edges()) {
        if (edge.kind != TransferKind::WRITE_DST) {
            continue;
        }
        const Box& from = edge.from == FlowNode::Agu ? layout_.agu : layout_.alu;
        ImVec2 to{layout_.memory_write.min.x, layout_.memory_write.center().y};
        if (const auto cell = position_of({edge.reg, 63})) {
            to = {cell->x - layout_.cell * 6, cell->y};
        }
        draw_wire({from.max.x, from.center().y}, to, false, tint(true, kWriteback.begin), line);
        if (edge.reg == RegisterId::MEMORY && has_address) {
            draw_wire({layout_.agu.max.x, layout_.agu.center().y}, to, false,
                      tint(true, kAddress.end), line);
        }
    }
}

void BitCanvas::draw_nodes() const {
    const float now = progress();
    const bool has_address = uses(FlowNode::Agu);
    for (const Node& node : std::span(layout_.nodes).first(layout_.node_count)) {
        const DataTransferEdge& edge = *node.edge;
        const bool active = is_active(stage_of(edge, has_address), now);
        draw_box(node.box.min, node.box.max, active ? color::kCyan : color::kUnknown, layout_.line);
        const TextValue address = TextValue::hex(edge.address, false);
        const bool is_code = edge.kind == TransferKind::FETCH;
        const float width = node.box.max.x - node.box.min.x - layout_.cell * 1.5F;
        const ImVec2 at{node.box.min.x + layout_.cell, node.box.min.y + layout_.font * 0.2F};
        if (!is_code && edge.reg != RegisterId::MEMORY) {
            draw_text(at, color::kCyan, kRegisterNames[static_cast<std::size_t>(edge.reg)], width);
        } else {
            draw_text(at, color::kCyan,
                      (is_code ? filled<Text::code_at_rip>(address)
                               : filled<Text::memory_read>(address)).data(),
                      width);
        }
        if (!edge.value_known) {
            draw_text({at.x, node.grid.origin.y}, color::kMuted, tr(Text::value_unknown), width);
            continue;
        }
        for (int bit = 0; bit < node.grid.bits; ++bit) {
            const bool one = test_bit(edge.value, static_cast<std::uint8_t>(bit));
            ImU32 tint = one ? color::kText : color::kZero;
            if (edge.kind == TransferKind::FETCH && instruction_) {
                const auto byte = static_cast<std::size_t>(edge.address - step_->prev_regs.rip) +
                                  static_cast<std::size_t>(bit / 8);
                if (const ByteField* field = field_of(*instruction_, byte)) {
                    tint = with_alpha(field->text_color, one ? 1.0F : 0.5F);
                }
            }
            draw_digit(node.grid.center(bit), one, tint);
        }
    }
    if (layout_.hidden_nodes > 0 && layout_.node_count > 0) {
        const Box& last = layout_.nodes[layout_.node_count - 1].box;
        draw_text({last.min.x, last.max.y}, color::kMuted,
                  filled<Text::more_sources>(std::uint64_t{layout_.hidden_nodes}).data(),
                  last.max.x - last.min.x);
    }
}

void BitCanvas::draw_core() const {
    const float now = progress();
    const float cell = layout_.cell;
    const float inner = (kCoreWidth - 1.5F) * cell;
    // Rises while bits arrive and falls while the results leave.
    const auto glow = [now](Stage in, float until) {
        const float peak = in.end;
        if (now <= in.begin || now >= until) {
            return 0.0F;
        }
        return now < peak ? (now - in.begin) / (peak - in.begin) : (until - now) / (until - peak);
    };
    const auto border = [](bool used) { return used ? with_alpha(color::kCyan, 0.8F) : color::kUnknown; };
    const auto title = [&](const Box& box, const char* text, bool used) {
        draw_text({box.min.x + cell, box.min.y + layout_.font * 0.25F},
                  used ? color::kMuted : color::kZero, text, inner);
    };

    const bool has_plan = plan_.count > 0;
    draw_box(layout_.decoder.min, layout_.decoder.max, border(has_plan), layout_.line,
             glow(kFetch, 0.45F));
    title(layout_.decoder, tr(Text::decoder), has_plan);
    // Name and operands on two lines, so that long operands fit.
    std::array<char, 128> name{};
    const char* operands = "";
    if (has_plan && instruction_) {
        name = instruction_->text;
        if (char* space = std::strchr(name.data(), ' ')) {
            *space = '\0';
            operands = space + 1;
        }
    }
    const bool is_decoded = now >= kFetch.end * 0.8F;
    if (is_decoded) {
        const float y = layout_.decoder.min.y + layout_.font * 1.4F;
        draw_text({layout_.decoder.min.x + cell, y}, color::kCyan, name.data(), inner);
        draw_text({layout_.decoder.min.x + cell, y + layout_.font * 1.15F}, color::kText,
                  operands, inner);
    }

    const bool has_agu = uses(FlowNode::Agu);
    const DataTransferEdge* address = nullptr;
    for (const DataTransferEdge& edge : plan_.edges()) {
        if (edge.reg == RegisterId::MEMORY && edge.kind != TransferKind::FETCH) {
            address = &edge;
            break;
        }
    }
    draw_box(layout_.agu.min, layout_.agu.max, border(has_agu), layout_.line,
             has_agu ? glow(kAddress, 0.6F) : 0);
    title(layout_.agu, tr(Text::agu), has_agu);
    if (has_agu && now >= kAddress.end && instruction_) {
        const std::uint64_t value = address != nullptr ? address->address
                                    : instruction_->memory_count > 0
                                        ? instruction_->memory[0].effective_address
                                        : 0;
        std::array<char, 24> text{};
        std::snprintf(text.data(), text.size(), "%" PRIx64, value);
        draw_text({layout_.agu.min.x + cell, layout_.agu.min.y + layout_.font * 1.4F},
                  color::kCyan, text.data(), inner);
    }

    const bool has_alu = uses(FlowNode::Alu);
    draw_box(layout_.alu.min, layout_.alu.max, border(has_alu), layout_.line * (has_alu ? 2.0F : 1.0F),
             has_alu ? glow(kOperands, 0.9F) : 0);
    title(layout_.alu, "ALU", has_alu);
    if (has_alu && is_decoded) {
        const float size = ImGui::GetFontSize();
        const float width = char_width() * static_cast<float>(std::strlen(name.data()));
        const ImVec2 center = layout_.alu.center();
        text_at({center.x - width * 0.5F, center.y - size * 0.5F}, color::kText, name.data());
    }
}

void BitCanvas::draw_flags(const Frame& frame) const {
    const float now = progress();
    const DataTransferEdge* update = find_edge(TransferKind::FLAG_UPDATE, RegisterId::RFLAGS);
    const DataTransferEdge* read = find_edge(TransferKind::READ_SRC, RegisterId::RFLAGS);
    const std::uint64_t after = step_ ? step_->curr_regs.rflags : frame.registers.rflags;
    const std::uint64_t before = step_ ? step_->prev_regs.rflags : after;
    const std::uint64_t flipped = before ^ after;
    ImDrawList* draw = ImGui::GetWindowDrawList();
    for (std::size_t i = 0; i < kFlags.size(); ++i) {
        const std::uint8_t bit = kFlags[i].bit;
        const Box& box = layout_.flags[i];
        const float lands =
            landing_time(kWriteback, static_cast<int>(i), static_cast<int>(kFlags.size()));
        const bool has_landed = now >= lands;
        const bool is_changed = has_landed && test_bit(flipped, bit);
        const bool is_one = test_bit(has_landed ? after : before, bit);
        const bool is_live = (update != nullptr && now >= kWriteback.begin) ||
                             (read != nullptr && now >= kOperands.begin);
        const float port = layout_.alu.min.x +
                           (layout_.alu.max.x - layout_.alu.min.x) * (static_cast<float>(i) + 2.5F) / 10;
        draw_wire({port, layout_.alu.max.y}, {box.center().x, box.min.y}, true,
                  is_changed && update != nullptr ? color::kAmber
                  : is_live                       ? with_alpha(color::kCyan, 0.55F)
                                                  : with_alpha(color::kUnknown, 0.8F),
                  layout_.line * (is_changed ? 2.0F : 1.0F));
        draw->AddRectFilled(box.min, box.max, rgb(0x111A2E));
        if (is_changed) {
            const float age = seconds_ - lands * duration_;
            draw->AddRectFilled(box.min, box.max,
                                with_alpha(color::kAmber, 0.15F + 0.6F * std::exp(-age / kIgnitionFade)));
        }
        draw->AddRect(box.min, box.max, is_changed ? color::kAmber : color::kUnknown, 0, layout_.line);
        const float x = box.center().x;
        const float middle = box.center().y;
        draw_text({x - layout_.advance, middle - layout_.font * 1.05F},
                  is_changed ? color::kAmber : color::kMuted, kFlags[i].name, layout_.cell * 3);
        draw_digit({x, middle + layout_.font * 0.55F}, is_one,
                   is_changed ? color::kAmber : is_one ? color::kText : color::kZero);
    }
}

void BitCanvas::draw_bank(const Frame& frame) const {
    const float now = progress();
    const float cell = layout_.cell;
    ImDrawList* draw = ImGui::GetWindowDrawList();
    draw_bank_labels();
    for (std::size_t row = 0; row < kBankRows; ++row) {
        const RegisterId reg = layout_.bank_registers[row];
        const std::uint64_t after = step_ ? step_->curr_regs.get(reg) : frame.registers.get(reg);
        const std::uint64_t before = step_ ? step_->prev_regs.get(reg) : after;
        const std::uint64_t flipped = before ^ after;
        const bool is_written = find_edge(TransferKind::WRITE_DST, reg) != nullptr;
        const BitGrid grid = bank_grid(row);
        const bool is_changed = flipped != 0 && now >= kWriteback.begin;
        draw_text({layout_.bank.min.x - cell * 5, grid.origin.y + (layout_.row - layout_.font) * 0.5F},
                  is_changed ? color::kAmber : color::kCyan,
                  kRegisterNames[static_cast<std::size_t>(reg)], cell * 5);
        for (int i = 0; i < 64; ++i) {
            const auto bit = static_cast<std::uint8_t>(i);
            // RIP moves with every instruction. Without a jump nothing flies there.
            const float lands = is_written ? landing_time(kWriteback, i, 64) : kWriteback.begin;
            const bool has_landed = now >= lands;
            const bool is_one = test_bit(has_landed ? after : before, bit);
            const ImVec2 center = grid.center(i);
            ImU32 tint = is_one ? color::kText : color::kZero;
            if (has_landed && test_bit(flipped, bit)) {
                tint = is_one ? color::kAmber : color::kFlippedToZero;
                const float age = seconds_ - lands * duration_;
                const float glow = is_written ? std::exp(-age / kIgnitionFade) : 0.0F;
                const float grow = 1 + glow;
                draw->AddRectFilled(
                    {center.x - cell * 0.5F * grow, center.y - layout_.row * 0.42F * grow},
                    {center.x + cell * 0.5F * grow, center.y + layout_.row * 0.42F * grow},
                    with_alpha(color::kAmber, 0.14F + 0.6F * glow));
            }
            draw_digit(center, is_one, tint);
        }
    }
}

void BitCanvas::draw_memory_write() const {
    const DataTransferEdge* edge = find_edge(TransferKind::WRITE_DST, RegisterId::MEMORY);
    const Box& box = layout_.memory_write;
    const float width = box.max.x - box.min.x;
    ImGui::GetWindowDrawList()->AddLine(box.min, {box.max.x, box.min.y}, color::kUnknown, layout_.line);
    const ImVec2 at{box.min.x + layout_.cell * 0.5F, box.min.y + layout_.font * 0.2F};
    if (edge == nullptr) {
        draw_text(at, color::kZero, tr(Text::memory_write_none), width);
        return;
    }
    const FilledText bytes = byte_count(edge->size);
    const TextValue address = TextValue::hex(edge->address, false);
    const FilledText title =
        !edge->value_known ? filled<Text::memory_write_unknown>(bytes.data(), address)
        : edge->size > 8   ? filled<Text::memory_write_cut>(bytes.data(), address)
                           : filled<Text::memory_write>(bytes.data(), address);
    draw_text(at, color::kCyan, title.data(), width);
    if (!edge->value_known) {
        return;
    }
    const BitGrid grid{{layout_.bank.min.x, box.min.y + layout_.row}, layout_.cell, layout_.row, 64};
    // The old value is only known if the instruction also read it.
    const bool knows_before = step_->mem_read_addr == step_->mem_write_addr;
    const float now = progress();
    for (int i = 0; i < bit_count(*edge); ++i) {
        const auto bit = static_cast<std::uint8_t>(i);
        const bool has_landed = now >= landing_time(kWriteback, i, bit_count(*edge));
        if (!has_landed && !knows_before) {
            continue;
        }
        const bool is_one = test_bit(has_landed ? edge->value : edge->value ^ edge->flipped_mask, bit);
        const bool is_flipped = has_landed && test_bit(edge->flipped_mask, bit);
        draw_digit(grid.center(i), is_one,
                   is_flipped ? (is_one ? color::kAmber : color::kFlippedToZero)
                   : is_one   ? color::kText
                              : color::kZero);
    }
}

void BitCanvas::add_glyph(ImVec2 from, ImVec2 to, bool vertical, float flight, bool is_one,
                          ImU32 tint) {
    if (flight <= 0 || flight >= 1 || glyph_count_ == glyphs_.size()) {
        return;
    }
    const Spline spline(from, to, vertical);
    const float eased = flight * flight * (3 - 2 * flight);
    glyphs_[glyph_count_++] = {spline.at(eased), spline.at(eased - 0.05F), spline.at(eased - 0.1F),
                               tint, is_one};
}

void BitCanvas::launch_edge(const DataTransferEdge& edge) {
    if (!edge.value_known) {
        return;
    }
    const bool is_write = edge.kind == TransferKind::WRITE_DST;
    const FlowNode core = is_write ? edge.from : edge.to;
    const Box& unit = core == FlowNode::Decoder ? layout_.decoder
                      : core == FlowNode::Agu   ? layout_.agu
                                                : layout_.alu;
    BitGrid grid;
    if (!is_write) {
        const auto nodes = std::span(layout_.nodes).first(layout_.node_count);
        const auto node = std::ranges::find_if(nodes, [&](const Node& candidate) {
            return candidate.edge == &edge ||
                   (edge.reg != RegisterId::MEMORY && candidate.edge->reg == edge.reg);
        });
        if (node == nodes.end()) {
            return;
        }
        grid = node->grid;
    } else if (edge.reg == RegisterId::MEMORY) {
        grid = {{layout_.bank.min.x, layout_.memory_write.min.y + layout_.row}, layout_.cell,
                layout_.row, 64};
    } else {
        const auto row = std::ranges::find(layout_.bank_registers, edge.reg);
        if (row == layout_.bank_registers.end()) {
            return;
        }
        grid = bank_grid(static_cast<std::size_t>(row - layout_.bank_registers.begin()));
    }
    const int bits = bit_count(edge);
    if (is_write) {
        grid.bits = 64;  // small values sit at the right end
    }
    const Stage stage = stage_of(edge, uses(FlowNode::Agu));
    const float now = progress();
    if (!is_active(stage, now)) {
        return;
    }
    // Several sources share the edge of the unit.
    int sources = 0;
    int source = 0;
    for (const DataTransferEdge& other : plan_.edges()) {
        if (!is_write && other.kind == edge.kind && other.to == edge.to &&
            other.reg != RegisterId::RFLAGS) {
            source = &other == &edge ? sources : source;
            ++sources;
        }
    }
    const float slots = static_cast<float>(lane_count(bits) * std::max(sources, 1));
    const float spread = (unit.max.y - unit.min.y) * 0.9F;
    for (int i = 0; i < bits; ++i) {
        const auto bit = static_cast<std::uint8_t>(i);
        const bool is_one = test_bit(edge.value, bit);
        const int lane = lane_count(bits) * (source + 1) - 1 - i / kLaneBits;
        const float place = (static_cast<float>(lane) + 0.5F) / slots - 0.5F;
        const ImVec2 port{is_write ? unit.max.x : unit.min.x, unit.center().y + spread * place};
        const ImVec2 at = grid.center(i);
        const ImU32 tint = test_bit(edge.flipped_mask, bit) ? color::kAmber
                           : is_one                         ? color::kCyan
                                                            : color::kMuted;
        add_glyph(is_write ? port : at, is_write ? at : port, false, flight_of(stage, i, bits, now),
                  is_one, tint);
    }
}

void BitCanvas::launch_flags(const DataTransferEdge& edge) {
    const bool is_update = edge.kind == TransferKind::FLAG_UPDATE;
    const Stage stage = is_update ? kWriteback : kOperands;
    const int count = static_cast<int>(kFlags.size());
    for (int i = 0; i < count; ++i) {
        const auto index = static_cast<std::size_t>(i);
        const std::uint8_t bit = kFlags[index].bit;
        const Box& box = layout_.flags[index];
        const bool is_one = test_bit(edge.value, bit);
        const ImVec2 port{layout_.alu.min.x + (layout_.alu.max.x - layout_.alu.min.x) *
                                                  (static_cast<float>(i) + 2.5F) / 10,
                          layout_.alu.max.y};
        const ImVec2 at{box.center().x, box.min.y};
        const ImU32 tint = test_bit(edge.flipped_mask, bit) ? color::kAmber
                           : is_one                         ? color::kCyan
                                                            : color::kMuted;
        add_glyph(is_update ? port : at, is_update ? at : port, true,
                  flight_of(stage, i, count, progress()), is_one, tint);
    }
}

void BitCanvas::launch_glyphs() {
    glyph_count_ = 0;
    if (progress() >= 1) {
        return;
    }
    for (const DataTransferEdge& edge : plan_.edges()) {
        if (edge.reg == RegisterId::RFLAGS) {
            launch_flags(edge);
        } else {
            launch_edge(edge);
        }
    }
}

void BitCanvas::draw_glyphs() const {
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const auto glyphs = std::span(glyphs_).first(glyph_count_);
    for (const Glyph& glyph : glyphs) {
        const float strength = glyph.is_one ? 1.0F : 0.4F;
        draw->AddLine(glyph.trail_end, glyph.trail_middle, with_alpha(glyph.tint, 0.12F * strength),
                      layout_.line * 2);
        draw->AddLine(glyph.trail_middle, glyph.at, with_alpha(glyph.tint, 0.35F * strength),
                      layout_.line * 2);
    }
    const float x = layout_.cell * 0.65F;
    const float y = layout_.font * 0.55F;
    for (const Glyph& glyph : glyphs) {
        // Dark behind the digit, so that it stays readable where bits meet.
        draw->AddRectFilled({glyph.at.x - x, glyph.at.y - y}, {glyph.at.x + x, glyph.at.y + y},
                            rgb(color::kSlateHex, glyph.is_one ? 210 : 120));
        if (glyph.is_one) {
            draw->AddRectFilled({glyph.at.x - x, glyph.at.y - y}, {glyph.at.x + x, glyph.at.y + y},
                                with_alpha(glyph.tint, 0.25F));
        }
        draw_digit(glyph.at, glyph.is_one, glyph.tint);
    }
}

void BitCanvas::draw_flow(const Box& area, const Frame& frame) {
    lay_out_flow(area);
    launch_glyphs();
    draw_wires();
    draw_nodes();
    draw_flags(frame);
    draw_core();
    draw_bank(frame);
    draw_memory_write();
    draw_glyphs();
}

// ---------------------------------------------------------------------------
// Heat view
// ---------------------------------------------------------------------------

void BitCanvas::draw_heat_caption(const Box& area) const {
    const float advance = char_width();
    const float line = ImGui::GetTextLineHeight();
    const char* low = tr(Text::heat_low);
    const char* high = tr(Text::heat_high);
    const float low_width = ImGui::CalcTextSize(low).x;
    const float bar = advance * 16;
    const float total = bar + low_width + ImGui::CalcTextSize(high).x + advance * 2;
    float x = area.max.x - total;
    const ImVec4 clip{area.min.x, area.min.y, x - advance, area.max.y};
    ImDrawList* draw = ImGui::GetWindowDrawList();
    draw->AddText(nullptr, 0, area.min, color::kText, tr(Text::heat_title), nullptr, 0,
                  &clip);
    text_at({x, area.min.y}, color::kMuted, low);
    x += low_width + advance;
    constexpr int kSegments = 32;
    for (int i = 0; i < kSegments; ++i) {
        const float step = bar / kSegments;
        const float left = x + static_cast<float>(i) * step;
        draw->AddRectFilled({left, area.min.y + line * 0.15F}, {left + step, area.min.y + line * 0.85F},
                            thermal(static_cast<float>(i) / (kSegments - 1)));
    }
    text_at({x + bar + advance, area.min.y}, color::kMuted, high);
}

void BitCanvas::draw_heat_core(const Frame& frame) const {
    const float beat = frame.is_running ? 0.55F + 0.45F * std::sin(pulse_ * 9) : 0.0F;
    const float cell = layout_.cell;
    const bool has_instruction = instruction_.has_value();
    const ImU32 border = has_instruction ? with_alpha(color::kCyan, 0.8F) : color::kUnknown;
    const float x = layout_.alu.center().x;
    draw_wire({x, layout_.decoder.max.y}, {x, layout_.alu.min.y}, true,
              with_alpha(color::kCyan, 0.25F + 0.5F * beat), layout_.line * 2);
    draw_box(layout_.decoder.min, layout_.decoder.max, border, layout_.line);
    draw_box(layout_.alu.min, layout_.alu.max, border, layout_.line * 2, beat);
    const float inner = (kCoreWidth - 1.5F) * cell;
    draw_text({layout_.decoder.min.x + cell, layout_.decoder.min.y + layout_.font * 0.2F},
              color::kMuted, tr(Text::last_instruction), inner);
    draw_text({layout_.alu.min.x + cell, layout_.alu.min.y + layout_.font * 0.2F},
              color::kMuted, "ALU", inner);
    float flips = 0;
    for (std::size_t row = 0; row < kBankRows; ++row) {
        for (const float bit : recent_flips_[static_cast<std::size_t>(layout_.bank_registers[row])]) {
            flips += bit;
        }
    }
    if (recent_steps_ > 0) {
        const TextValue average(static_cast<double>(flips / recent_steps_), 1);
        draw_text({layout_.alu.min.x + cell, layout_.alu.center().y - layout_.font * 0.3F},
                  color::kText, filled<Text::bits_per_step>(average).data(), inner);
    }
    if (has_instruction) {
        draw_text({layout_.decoder.min.x + cell, layout_.decoder.min.y + layout_.font * 1.5F},
                  color::kText, instruction_->text.data(), inner);
    }
}

void BitCanvas::draw_heat(const Box& area, const Frame& frame) {
    const float width = area.max.x - area.min.x;
    const float height = area.max.y - area.min.y;
    layout_.node_count = 0;
    layout_.flags = {};
    constexpr float kRows = 1.2F + static_cast<float>(kBankRows);
    layout_.row = height / kRows;
    choose_digits(std::min(width / kHeatColumns,
                           layout_.row * 0.95F * char_width() / ImGui::GetFontSize()));
    layout_.row = std::min(layout_.row, layout_.font * 1.9F);
    const float cell = layout_.cell;
    const float line = layout_.line;
    lay_out_bank(area.max.x - (kBitColumns + 0.5F) * cell, area.min.y + layout_.row * 1.1F,
                 RegisterId::RFLAGS);
    const float used = layout_.bank.max.y - layout_.bank.min.y;
    const float right = area.min.x + kCoreWidth * cell;
    layout_.decoder = {{area.min.x, layout_.bank.min.y + used * 0.14F},
                       {right, layout_.bank.min.y + used * 0.14F + layout_.font * 3}};
    layout_.alu = {{area.min.x, layout_.bank.min.y + used * 0.45F},
                   {right, layout_.bank.min.y + used * 0.65F}};
    pulse_ = frame.is_running ? std::fmod(pulse_ + ImGui::GetIO().DeltaTime, 1000.0F) : pulse_;

    ImDrawList* draw = ImGui::GetWindowDrawList();
    draw_heat_core(frame);
    draw_bank_labels();
    for (std::size_t row = 0; row < kBankRows; ++row) {
        const RegisterId reg = layout_.bank_registers[row];
        const std::uint64_t value = frame.registers.get(reg);
        const BitGrid grid = bank_grid(row);
        float hottest = 0;
        for (int i = 0; i < 64; ++i) {
            const auto bit = static_cast<std::uint8_t>(i);
            const float level = heat({reg, bit});
            hottest = std::max(hottest, level);
            const ImVec2 center = grid.center(i);
            const ImU32 tint = thermal(level);
            if (level > 0.3F) {
                draw->AddRectFilled({center.x - cell, center.y - layout_.row * 0.7F},
                                    {center.x + cell, center.y + layout_.row * 0.7F},
                                    with_alpha(tint, level * 0.16F));
            }
            draw->AddRectFilled({center.x - cell * 0.47F, center.y - layout_.row * 0.44F},
                                {center.x + cell * 0.47F, center.y + layout_.row * 0.44F}, tint);
            const bool is_one = test_bit(value, bit);
            draw_digit(center, is_one,
                       level > 0.4F ? rgb(color::kSlateHex, is_one ? 255 : 170)
                       : is_one    ? color::kText
                                   : color::kZero);
        }
        const float middle = grid.origin.y + layout_.row * 0.5F;
        const float name_x = layout_.bank.min.x - cell * 7;
        draw_text({name_x, middle - layout_.font * 0.5F},
                  hottest > 0.05F ? thermal(std::max(hottest, 0.5F)) : color::kMuted,
                  kRegisterNames[static_cast<std::size_t>(reg)], cell * 7);
        const float share = (static_cast<float>(row) + 0.5F) / static_cast<float>(kBankRows);
        const ImVec2 from{layout_.alu.max.x,
                          layout_.alu.min.y + (layout_.alu.max.y - layout_.alu.min.y) * share};
        const ImVec2 to{name_x - cell, middle};
        draw_wire(from, to, false,
                  hottest > 0.05F ? with_alpha(thermal(hottest), 0.35F + 0.4F * hottest)
                                  : with_alpha(color::kUnknown, 0.6F),
                  line * (1 + hottest));
        if (frame.is_running && hottest > 0.05F) {
            const float phase = pulse_ * 1.3F + static_cast<float>(row) * 0.37F;
            const ImVec2 at = Spline(from, to, false).at(phase - std::floor(phase));
            const float half = line * (1.5F + 1.5F * hottest);
            draw->AddRectFilled({at.x - half * 2, at.y - half}, {at.x + half * 2, at.y + half},
                                thermal(hottest));
        }
    }
}

// ---------------------------------------------------------------------------
// Window
// ---------------------------------------------------------------------------

std::optional<RegisterBit> BitCanvas::draw(const Frame& frame) {
    reserve_text(12'000);
    layout_.line = std::max(1.0F, std::floor(ImGui::GetStyle().FontScaleDpi));
    // Below this size the window scrolls: 4 pixels for a bit are the least to click on.
    const float scale = ImGui::GetStyle().FontScaleDpi;
    const ImVec2 available = ImGui::GetContentRegionAvail();
    const ImVec2 size{std::max(available.x, kFlowColumns * 4 * scale),
                      std::max(available.y, 230 * scale)};
    const bool is_pressed = ImGui::InvisibleButton("canvas", size);
    const bool is_hovered = ImGui::IsItemHovered();
    const Box all{ImGui::GetItemRectMin(), ImGui::GetItemRectMax()};
    const float caption = ImGui::GetTextLineHeight() * 1.6F;
    const Box area{{all.min.x, all.min.y + caption}, all.max};
    is_drawn_ = true;
    if (frame.show_heat) {
        draw_heat_caption(all);
        draw_heat(area, frame);
    } else {
        draw_flow_caption(all, frame);
        draw_flow(area, frame);
    }
    if (frame.marked) {
        draw_mark(*frame.marked);
    }
    const auto bit = is_hovered || is_pressed ? bit_at(ImGui::GetIO().MousePos) : std::nullopt;
    if (!bit) {
        return std::nullopt;
    }
    draw_mark(*bit);
    draw_tooltip(*bit, frame);
    if (frame.can_trigger) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    }
    return is_pressed && frame.can_trigger ? bit : std::nullopt;
}

}  // namespace tashdeb
