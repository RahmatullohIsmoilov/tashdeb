#pragma once

#include "backend/debug_worker.hpp"
#include "backend/folder_listing.hpp"
#include "backend/target_view.hpp"
#include "core/cpu_state.hpp"
#include "core/decoder.hpp"
#include "core/trace_timeline.hpp"
#include "ui/bit_canvas.hpp"
#include "ui/file_browser.hpp"
#include "ui/font_fallback.hpp"
#include "ui/language.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace tashdeb {

enum class SpeedMode : std::uint8_t {
    Microscope,  // 0.5 to 10 steps per second, to watch
    Burst,       // 100 to 5,000 steps per second requested
};

// Sets the dark oscilloscope style for a display scale: 1.0 = 96 DPI, 2.0 = 200%.
// Needs a current Dear ImGui context.
void apply_theme(float scale);

// The whole user interface. It only copies data out of the worker and the timeline and
// never waits for the target. draw() allocates no heap memory once its windows exist.
//
// The UI shows one position in the recorded history: the state in front of an entry
// and the instruction that runs next. The live position is behind the newest entry.
class AppUi {
public:
    AppUi(DebugWorker& worker, const TraceTimeline& timeline);

    // Before ImGui::NewFrame(), because neither fonts nor texts can change during a frame.
    void prepare_frame();
    // One frame, between ImGui::NewFrame() and ImGui::Render().
    void draw();

    // What the buttons and keys do. An action that is not possible now does nothing.
    void launch(const std::string& path, std::vector<std::string> args = {});
    void stop();
    void step();         // F10: one step, or one entry forward in the history
    void rewind();       // F9: one entry back
    void seek(std::uint64_t position);  // to a number of recorded steps; the last is live
    void toggle_play();  // Space
    void collapse_loop();
    void run_until_match(const BitTriggerRule& rule);
    void set_mode(SpeedMode mode);
    void set_user_code_only(bool enabled);
    void set_language(std::string code);  // as in use_language(), from the next frame on
    // The language that the user picked in the window, once. Empty if there is none.
    [[nodiscard]] std::string take_picked_language() {
        return std::exchange(picked_language_, {});
    }

    [[nodiscard]] SpeedMode mode() const noexcept { return mode_; }
    [[nodiscard]] bool user_code_only() const noexcept { return user_code_only_; }
    [[nodiscard]] bool is_rewound() const noexcept { return cursor_.has_value(); }
    [[nodiscard]] bool can_collapse() const noexcept;
    // The shown registers and the instruction that runs next, as of the last draw().
    [[nodiscard]] const RegisterSet& registers() const noexcept { return shown_.prev_regs; }
    [[nodiscard]] const std::optional<DecodedInstruction>& instruction() const noexcept {
        return instruction_;
    }
    [[nodiscard]] const BitCanvas& canvas() const noexcept { return canvas_; }
    [[nodiscard]] const FileBrowser& browser() const noexcept { return browser_; }
    [[nodiscard]] const char* path() const noexcept { return path_.data(); }
    // What the path leads to. Empty while it is being typed or looked at.
    [[nodiscard]] std::optional<PathKind> path_kind() const noexcept {
        return path_state_ ? std::optional(path_state_->kind) : std::nullopt;
    }
    // Notices when the file at the path changes. Also for the time in which nothing is drawn.
    // True if the window has to be drawn again.
    [[nodiscard]] bool check_path();
    // True while the picture changes by itself, although the target stands still.
    [[nodiscard]] bool is_animating() const noexcept {
        return canvas_.is_animating() || browser_.is_loading() || awaits_path_check();
    }

private:
    struct ListingRow {
        std::uint64_t address = 0;
        std::array<char, 128> text{};  // as in DecodedInstruction
        bool is_loop_branch = false;
    };
    struct Listing {
        std::array<ListingRow, TargetView::kCodeSize> rows{};
        std::size_t count = 0;
        std::size_t current = 0;
        std::uint64_t end = 0;      // address behind the last row
        bool is_history = false;    // recorded steps instead of neighbouring code
        bool scroll_to_current = false;
    };
    // Which bits of a memory window the last update changed.
    struct ByteChanges {
        MemoryWindow window{};
        std::array<std::uint8_t, MemoryWindow::kSize> flipped{};
        std::array<float, MemoryWindow::kSize> heat{};  // 1 = just now, fades during a run
    };

    void refresh();
    void refresh_position();
    void refresh_message();
    void choose_canvas_step();
    void refresh_listing();
    [[nodiscard]] bool keep_listing();
    [[nodiscard]] bool list_code();
    void list_history();
    void add_row(const DecodedInstruction& instruction, std::uint64_t address);
    void track_changes(ByteChanges& changes, const MemoryWindow& window, bool same_step) const;
    void handle_keys();
    void start_run();

    void draw_ribbon();
    void draw_target_row();
    void draw_transport_row();
    void draw_speed_controls();
    void draw_trigger_popup();
    void draw_language_choice();
    void draw_timeline_row();
    // Looking at the same path again is not worth keeping the window awake.
    [[nodiscard]] bool awaits_path_check() const noexcept {
        return checked_path_[0] != '\0' && !path_state_;
    }
    [[nodiscard]] std::optional<Text> path_problem() const noexcept;
    void draw_path_state() const;
    void draw_status_row();
    void draw_dock_space(float top);
    void draw_instruction_panel();
    void draw_listing(float height);
    void draw_machine_bits();
    void draw_operand_notes() const;
    void draw_canvas_panel();
    void draw_register_panel();
    void draw_memory_panel();

    [[nodiscard]] bool is_live_and_stopped() const noexcept;
    [[nodiscard]] bool can_run_until_match() const noexcept;
    [[nodiscard]] BitCanvas::Frame canvas_frame() const noexcept;

    DebugWorker& worker_;
    const TraceTimeline& timeline_;
    InstructionDecoder decoder_;

    std::array<char, FileBrowser::kPathSize> path_{};
    std::array<char, FileBrowser::kPathSize> checked_path_{};  // the path that path_state_ is about
    std::optional<PathState> path_state_;  // empty = still being typed or looked at
    PathChecker path_checker_;
    bool is_path_edited_ = false;       // the path field has the keyboard
    bool is_network_path_ = false;
    std::chrono::steady_clock::time_point path_check_start_;
    std::chrono::steady_clock::time_point next_path_check_;
    FontFallback fonts_;
    FileBrowser browser_{fonts_};
    std::string next_language_ = "en";  // to be used from the next frame on
    std::string picked_language_;
    std::string message_;             // of the worker, in the chosen language
    decltype(WorkerStatus::message) message_source_{};
    bool is_message_outdated_ = false;  // the file at the path has changed since the launch
    bool is_message_old_ = false;     // the language or the fonts changed
    std::string args_path_;  // the arguments belong to this program only
    std::vector<std::string> args_;

    SpeedMode mode_ = SpeedMode::Microscope;
    float microscope_hz_ = 2.0F;
    float burst_hz_ = 1000.0F;
    bool is_playing_ = false;     // the worker runs because of toggle_play()
    bool awaits_trigger_ = false;
    bool shows_match_ = false;    // the trigger fired and its step was not drawn yet
    BitTriggerRule rule_{TriggerType::BitFlips, RegisterId::RAX, 0, 0};  // being edited
    BitTriggerRule active_rule_{};  // of the last trigger run
    bool memory_shows_operand_ = false;
    bool user_code_only_ = true;

    // Refreshed at the start of every frame.
    WorkerStatus status_;
    bool is_busy_ = false;
    TargetView view_;
    std::uint64_t total_ = 0;
    std::optional<std::uint64_t> cursor_;  // empty = live
    bool is_backward_ = false;              // the cursor came from a later position
    float seconds_in_library_ = 0;
    StepSnapshot shown_;                    // prev_regs is the shown state
    std::optional<StepSnapshot> before_;    // the step that led to it
    std::optional<StepSnapshot> canvas_step_;  // the one that the bit canvas plays
    std::optional<DecodedInstruction> instruction_;
    BitCanvas canvas_;
    Listing listing_;
    ByteChanges stack_changes_;
    ByteChanges operand_changes_;
    float seconds_since_view_ = 0;
    float seconds_since_scroll_ = 0;
    float ribbon_height_ = 0;
    float prepared_font_size_ = 0;
};

}  // namespace tashdeb
