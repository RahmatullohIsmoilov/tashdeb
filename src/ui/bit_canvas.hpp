#pragma once

#include "core/cpu_state.hpp"
#include "core/decoder.hpp"
#include "core/flow_graph.hpp"
#include "core/trace_timeline.hpp"

#include <imgui.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace tashdeb {

// One bit of RAX..RFLAGS.
struct RegisterBit {
    RegisterId reg = RegisterId::NONE;
    std::uint8_t bit = 0;

    friend constexpr bool operator==(const RegisterBit&, const RegisterBit&) = default;
};

// Draws how bits move. The flow view animates one step in three overlapping stages:
// fetch, operand stream and writeback. The heat view colors every register bit by how
// often it flips. All storage has a fixed size, so no frame allocates memory once the
// window and its fonts exist.
class BitCanvas {
public:
    static constexpr std::size_t kBankRows = 17;  // 16 registers, and RIP or RFLAGS

    struct Frame {
        const RegisterSet& registers;             // the state to show
        const std::optional<StepSnapshot>& step;  // the step that led to it, or if
        bool is_backward = false;                 // this is set, the one that was taken back
        bool show_heat = false;
        bool is_running = false;
        bool can_trigger = false;         // a click on a bit would start a run
        float step_seconds = 1;           // how long the animation of a new step takes
        std::optional<RegisterBit> marked{};  // the bit that a trigger waits for or found
    };

    // Call once per frame, also while the canvas is hidden: the heat must go on.
    void update(const TraceTimeline& timeline, const InstructionDecoder& decoder,
                const Frame& frame);
    // Fills the current window. Returns the bit that was clicked, if any.
    [[nodiscard]] std::optional<RegisterBit> draw(const Frame& frame);

    // Plays the shown step again.
    void replay() noexcept { seconds_ = 0; }

    // The step_index of the shown step.
    [[nodiscard]] std::optional<std::uint64_t> shown_step() const noexcept {
        return step_ ? std::optional(step_->step_index) : std::nullopt;
    }
    [[nodiscard]] bool is_backward() const noexcept { return is_backward_; }

    // True while the next frame would look different although nothing else happens.
    [[nodiscard]] bool is_animating() const noexcept;
    // Of the shown step: 0 = it begins, 1 = every bit has arrived.
    [[nodiscard]] float progress() const noexcept;
    // 0 = the bit never flips, 1 = it flips in every tenth step or more often.
    [[nodiscard]] float heat(RegisterBit bit) const noexcept;
    // Where the last draw() put a bit on the screen. Empty if it was not visible.
    [[nodiscard]] std::optional<ImVec2> position_of(RegisterBit bit) const noexcept;

private:
    static constexpr std::size_t kMaxNodes = 6;
    static constexpr std::size_t kMaxGlyphs = 1024;

    // Cells of single bits, with half a cell of space after every eight.
    struct BitGrid {
        ImVec2 origin{};
        float cell = 0;
        float row = 0;
        int columns = 64;
        int bits = 64;
        bool in_byte_order = false;  // the lowest byte first, as in memory

        [[nodiscard]] ImVec2 center(int bit) const noexcept;
    };
    struct Box {
        ImVec2 min{};
        ImVec2 max{};

        [[nodiscard]] ImVec2 center() const noexcept {
            return {(min.x + max.x) * 0.5F, (min.y + max.y) * 0.5F};
        }
        [[nodiscard]] bool contains(ImVec2 at) const noexcept {
            return at.x >= min.x && at.x < max.x && at.y >= min.y && at.y < max.y;
        }
    };
    // A source on the left: the instruction, a register or a memory value.
    struct Node {
        const DataTransferEdge* edge = nullptr;
        Box box{};
        BitGrid grid{};
    };
    struct Layout {
        float cell = 0;       // width of one bit
        float font = 0;       // size of the digits in pixels
        float advance = 0;    // width of one digit
        float row = 0;        // height of a register row
        float line = 1;       // thickness of a thin line
        Box bank{};           // the bit cells of all registers
        std::array<RegisterId, kBankRows> bank_registers{};
        std::array<Box, 6> flags{};  // as in kFlags; empty in the heat view
        std::array<Node, kMaxNodes> nodes{};
        std::size_t node_count = 0;
        std::size_t hidden_nodes = 0;  // sources without a place
        Box decoder{};
        Box agu{};
        Box alu{};
        Box memory_write{};
    };
    // One digit in flight. The pool is filled again in every frame.
    struct Glyph {
        ImVec2 at{};
        ImVec2 trail_middle{};
        ImVec2 trail_end{};
        ImU32 tint = 0;
        bool is_one = false;
    };

    void update_heat(const TraceTimeline& timeline);

    void choose_digits(float cell);
    void lay_out_bank(float left, float top, RegisterId last_row);
    void lay_out_flow(const Box& area);
    void lay_out_nodes(const Box& area);
    [[nodiscard]] BitGrid bank_grid(std::size_t row) const noexcept;
    [[nodiscard]] std::optional<RegisterBit> bit_at(ImVec2 position) const noexcept;

    void draw_flow(const Box& area, const Frame& frame);
    void draw_wires() const;
    void draw_nodes() const;
    void draw_core() const;
    void draw_flags(const Frame& frame) const;
    void draw_bank(const Frame& frame) const;
    void draw_memory_write() const;
    void launch_glyphs();
    void launch_edge(const DataTransferEdge& edge);
    void launch_flags(const DataTransferEdge& edge);
    void add_glyph(ImVec2 from, ImVec2 to, bool vertical, float flight, bool is_one, ImU32 tint);
    void draw_glyphs() const;

    void draw_heat(const Box& area, const Frame& frame);
    void draw_heat_core(const Frame& frame) const;

    void draw_flow_caption(const Box& area, const Frame& frame) const;
    void draw_heat_caption(const Box& area) const;
    void draw_bank_labels() const;
    void draw_mark(RegisterBit bit) const;
    void draw_tooltip(RegisterBit bit, const Frame& frame) const;
    void draw_digit(ImVec2 center, bool is_one, ImU32 tint) const;
    void draw_text(ImVec2 position, ImU32 tint, const char* text, float max_width) const;

    [[nodiscard]] const DataTransferEdge* find_edge(TransferKind kind,
                                                    RegisterId reg) const noexcept;
    [[nodiscard]] bool uses(FlowNode node) const noexcept;

    std::optional<StepSnapshot> step_;
    std::optional<DecodedInstruction> instruction_;
    StepFlowPlan plan_{};
    float seconds_ = 0;   // since the shown step began; counts down when it plays backward
    bool is_backward_ = false;
    float duration_ = 1;

    FlipCounts counts_{};
    // Flips and steps of about the last half second; older ones fade out.
    std::array<std::array<float, 64>, kTrackedRegisterCount> recent_flips_{};
    float recent_steps_ = 0;
    float seconds_since_step_ = 0;
    float pulse_ = 0;

    Layout layout_{};
    bool is_drawn_ = false;
    std::array<Glyph, kMaxGlyphs> glyphs_{};
    std::size_t glyph_count_ = 0;
    float prepared_font_ = 0;
};

}  // namespace tashdeb
