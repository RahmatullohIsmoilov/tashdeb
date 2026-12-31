#pragma once

#include "backend/debug_backend.hpp"
#include "backend/library_exit.hpp"
#include "backend/step_recorder.hpp"
#include "backend/target_view.hpp"
#include "core/cpu_state.hpp"
#include "core/trace_timeline.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace tashdeb {

enum class WorkerState : std::uint8_t {
    NoTarget,  // nothing launched yet, or the last launch failed
    Stopped,   // the target waits for a command
    Running,   // a command is executing
    Exited,    // the target is gone; the timeline is still there
};

// A copy of everything the UI shows about the worker. It holds no heap memory, so
// reading it once per frame allocates nothing.
struct WorkerStatus {
    WorkerState state = WorkerState::NoTarget;
    bool trigger_fired = false;    // the last RunUntilTrigger ended on its rule
    bool is_in_library = false;    // library code runs at native speed (User Code Only)
    std::optional<StopInfo> last_stop{};  // set if the last command ended on anything but a step
    double steps_per_second = 0;   // measured, never the requested rate; 0 = not yet
    std::uint64_t steps = 0;       // since launch; every REP iteration stepped counts
    RegisterSet registers{};       // refreshed at each stop and a few times a second in a run
    std::pair<std::uint64_t, std::uint64_t> user_code_range{};
    std::uint32_t main_thread_id = 0;
    // Zero-terminated; empty if there is nothing to say. Long enough for a path. In English,
    // word for word as in languages/en.txt, where the UI finds the translation.
    std::array<char, 768> message{};
};

// Runs the debugger backend on its own thread. Every member function may be called
// from any thread and returns without waiting for the target.
//
// Commands run in the order they were given. Open-ended ones (run_timed, run_burst,
// run_until_trigger) end when another command arrives. launch(), pause() and stop()
// also cancel everything given before them.
class DebugWorker {
public:
    explicit DebugWorker(TraceTimeline& timeline);
    ~DebugWorker();
    DebugWorker(const DebugWorker&) = delete;
    DebugWorker& operator=(const DebugWorker&) = delete;

    void launch(std::string exe_path, std::vector<std::string> args = {});
    void stop();  // ends the target
    void pause();

    void step_once();
    // Microscope Mode: evenly spaced steps, normally 0.5 to 10 per second.
    void run_timed(double target_hz);
    // Burst Heat Mode: up to target_hz steps per second; 0 = as fast as possible.
    void run_burst(double target_hz);
    void run_until_trigger(const BitTriggerRule& rule);
    // Runs at native speed to the instruction behind the loop. Deeper calls do not count.
    // Give it the fallthrough_addr of a backward branch, or of a REP instruction, which
    // is then recorded as one entry with its real rep_count.
    void collapse_loop(std::uint64_t loop_exit_addr);

    // While this is on, stepping never goes through library code. A step that enters it
    // is followed by a run at native speed back to the program, recorded as one entry
    // with is_library_run set. May be changed at any time, also in the middle of a run.
    void set_user_code_only(bool enabled) noexcept { user_code_only_ = enabled; }

    [[nodiscard]] WorkerStatus status() const;
    // Copies the newest view of the target if it is not the one in out already, and
    // returns whether it did. A run updates it about 60 times a second.
    bool copy_view(TargetView& out) const;
    // True until every command given so far has finished.
    [[nodiscard]] bool busy() const;

private:
    using Clock = std::chrono::steady_clock;

    struct Launch {
        std::string exe_path;
        std::vector<std::string> args;
    };
    struct Terminate {};
    struct StepOnce {};
    struct RunSteps {
        double target_hz = 0;
        std::chrono::microseconds max_backlog{};
        bool merge_rep = false;  // one timeline entry per REP instruction, not per iteration
    };
    struct RunUntilTrigger {
        BitTriggerRule rule;
    };
    struct CollapseLoop {
        std::uint64_t exit_addr = 0;
    };
    using Command =
        std::variant<Launch, Terminate, StepOnce, RunSteps, RunUntilTrigger, CollapseLoop>;

    void submit(Command command, bool cancel_earlier);
    [[nodiscard]] bool should_yield();
    void sleep_until(Clock::time_point deadline);

    void thread_main(const std::stop_token& stop);
    void execute(IDebugBackend& backend, const Launch& command);
    void execute(IDebugBackend& backend, const Terminate& command);
    void execute(IDebugBackend& backend, const StepOnce& command);
    void execute(IDebugBackend& backend, const RunSteps& command);
    void execute(IDebugBackend& backend, const RunUntilTrigger& command);
    void execute(IDebugBackend& backend, const CollapseLoop& command);

    // What a command does with the steps it takes.
    struct Recording {
        bool merge_rep = false;
        const BitTriggerRule* rule = nullptr;
        StepSnapshot entry{};  // the newest timeline entry of this command
        bool matched = false;  // the rule fired
    };
    // One step, and the way back if it led into a library. False if the run is over.
    [[nodiscard]] bool advance(IDebugBackend& backend, Recording& recording);
    [[nodiscard]] bool leave_library(IDebugBackend& backend, const RegisterSet& registers,
                                     Recording& recording);
    [[nodiscard]] bool must_skip(const IDebugBackend& backend, std::uint64_t rip) const;
    [[nodiscard]] bool step(IDebugBackend& backend, StepSnapshot& snapshot);
    void record_merged(const StepSnapshot& snapshot, StepSnapshot& entry);
    void run_to(IDebugBackend& backend, const RunRequest& request, bool is_trigger);
    void begin_run(IDebugBackend& backend);
    void end_run(IDebugBackend& backend, const std::string& message,
                 std::optional<StopInfo> stop = std::nullopt, bool trigger_fired = false);
    void count_step(const StepSnapshot& snapshot);
    void publish_rate(Clock::time_point now);
    void refresh_view(IDebugBackend& backend);

    TraceTimeline& timeline_;

    mutable std::mutex mutex_;  // guards the next five members
    std::condition_variable_any wake_;
    std::deque<Command> queue_;
    bool executing_ = false;
    WorkerStatus status_;
    TargetView published_view_;

    std::atomic<bool> pause_flag_{false};
    std::atomic<bool> has_queued_{false};
    std::atomic<bool> user_code_only_{false};

    // Used by the worker thread only.
    StepRecorder recorder_;
    bool has_target_ = false;
    std::uint64_t steps_ = 0;
    std::uint64_t window_steps_ = 0;
    bool window_open_ = false;
    Clock::time_point window_start_{};
    TargetView view_;
    Clock::time_point view_time_{};

    std::jthread thread_;  // last, so it starts after and ends before everything else
};

}  // namespace tashdeb
