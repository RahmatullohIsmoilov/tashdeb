#include "backend/debug_worker.hpp"

#include <algorithm>
#include <cmath>

namespace tashdeb {
namespace {

using namespace std::chrono_literals;

constexpr auto kRateWindow = 250ms;
// A shorter rest of a window says little, and must not replace the last full one.
constexpr auto kShortestRateWindow = 100ms;
constexpr auto kViewInterval = 15ms;
// Sleeping for less than this costs more accuracy than it brings.
constexpr auto kShortestSleep = 2ms;
constexpr double kSlowestHz = 0.01;

}  // namespace

DebugWorker::DebugWorker(TraceTimeline& timeline)
    : timeline_(timeline), thread_([this](const std::stop_token& stop) { thread_main(stop); }) {}

DebugWorker::~DebugWorker() {
    {
        const std::scoped_lock lock(mutex_);
        queue_.clear();
        pause_flag_ = true;
    }
    thread_.request_stop();
    wake_.notify_all();
}

// ---------------------------------------------------------------------------
// Called from any thread
// ---------------------------------------------------------------------------

void DebugWorker::submit(Command command, bool cancel_earlier) {
    {
        const std::scoped_lock lock(mutex_);
        if (cancel_earlier) {
            queue_.clear();
            pause_flag_ = executing_;
        }
        queue_.push_back(std::move(command));
        has_queued_ = true;
    }
    wake_.notify_all();
}

void DebugWorker::launch(std::string exe_path, std::vector<std::string> args) {
    submit(Launch{std::move(exe_path), std::move(args)}, true);
}

void DebugWorker::stop() { submit(Terminate{}, true); }

void DebugWorker::pause() {
    {
        const std::scoped_lock lock(mutex_);
        queue_.clear();
        has_queued_ = false;
        pause_flag_ = executing_;
    }
    wake_.notify_all();
}

void DebugWorker::step_once() { submit(StepOnce{}, false); }

void DebugWorker::run_timed(double target_hz) {
    // After a delay the next step is on time again; missed steps are not made up.
    submit(RunSteps{std::max(target_hz, kSlowestHz), 0us, false}, false);
}

void DebugWorker::run_burst(double target_hz) {
    // Some sleeps overshoot by 15 ms on Windows. The backlog lets the run catch up.
    submit(RunSteps{std::max(target_hz, 0.0), 50ms, true}, false);
}

void DebugWorker::run_until_trigger(const BitTriggerRule& rule) {
    submit(RunUntilTrigger{rule}, false);
}

void DebugWorker::collapse_loop(std::uint64_t loop_exit_addr) {
    submit(CollapseLoop{loop_exit_addr}, false);
}

WorkerStatus DebugWorker::status() const {
    const std::scoped_lock lock(mutex_);
    return status_;
}

bool DebugWorker::copy_view(TargetView& out) const {
    const std::scoped_lock lock(mutex_);
    if (out.sequence == published_view_.sequence) {
        return false;
    }
    out = published_view_;
    return true;
}

bool DebugWorker::busy() const {
    const std::scoped_lock lock(mutex_);
    return executing_ || !queue_.empty();
}

// ---------------------------------------------------------------------------
// Worker thread
// ---------------------------------------------------------------------------

void DebugWorker::thread_main(const std::stop_token& stop) {
    // Created, used and destroyed here: ptrace and the Win32 debug API only accept
    // calls from the thread that launched the target.
    const std::unique_ptr<IDebugBackend> backend = create_native_backend();
    backend->set_pause_flag(&pause_flag_);

    for (;;) {
        std::optional<Command> command;
        {
            std::unique_lock lock(mutex_);
            if (!wake_.wait(lock, stop, [this] { return !queue_.empty(); }) ||
                stop.stop_requested()) {
                return;
            }
            command = std::move(queue_.front());
            queue_.pop_front();
            has_queued_ = !queue_.empty();
            executing_ = true;
            pause_flag_ = false;
        }
        std::visit([&](const auto& c) { execute(*backend, c); }, *command);
        const std::scoped_lock lock(mutex_);
        executing_ = false;
        // The destructor's request must survive until the stop token is checked.
        pause_flag_ = stop.stop_requested();
    }
}

bool DebugWorker::should_yield() {
    return pause_flag_.load(std::memory_order_acquire) ||
           has_queued_.load(std::memory_order_acquire);
}

void DebugWorker::sleep_until(Clock::time_point deadline) {
    std::unique_lock lock(mutex_);
    (void)wake_.wait_until(lock, deadline, [this] { return should_yield(); });
}

void DebugWorker::begin_run(IDebugBackend& backend) {
    window_steps_ = 0;
    window_open_ = false;
    const std::scoped_lock lock(mutex_);
    status_.state = WorkerState::Running;
    status_.trigger_fired = false;
    status_.is_in_library = false;
    status_.last_stop.reset();
    status_.steps_per_second = 0;
    status_.message = {};
    status_.main_thread_id = backend.main_thread_id();
}

void DebugWorker::end_run(IDebugBackend& backend, const std::string& message,
                          std::optional<StopInfo> stop, bool trigger_fired) {
    publish_rate(Clock::now());
    const auto registers = backend.registers();
    if (backend.is_running()) {
        capture_view(backend, recorder_, view_);
        ++view_.sequence;
    }
    const std::scoped_lock lock(mutex_);
    if (backend.is_running()) {
        status_.state = WorkerState::Stopped;
    } else {
        status_.state = has_target_ ? WorkerState::Exited : WorkerState::NoTarget;
    }
    if (registers) {
        status_.registers = *registers;
    }
    published_view_ = view_;
    status_.steps = steps_;
    status_.last_stop = stop;
    status_.trigger_fired = trigger_fired;
    status_.is_in_library = false;
    status_.user_code_range = backend.user_code_range();
    status_.main_thread_id = backend.main_thread_id();
    status_.message = {};
    const std::size_t length = std::min(message.size(), status_.message.size() - 1);
    std::copy_n(message.data(), length, status_.message.data());
}

void DebugWorker::publish_rate(Clock::time_point now) {
    const auto elapsed = now - window_start_;
    const double seconds = std::chrono::duration<double>(elapsed).count();
    const std::scoped_lock lock(mutex_);
    status_.steps = steps_;
    if (window_steps_ > 0 && seconds > 0 &&
        (elapsed >= kShortestRateWindow || status_.steps_per_second == 0)) {
        status_.steps_per_second = static_cast<double>(window_steps_) / seconds;
    }
}

void DebugWorker::count_step(const StepSnapshot& snapshot) {
    ++steps_;
    const auto now = Clock::now();
    if (!window_open_) {
        // The clock starts at the end of the first step. Counting that step as well
        // would report twice the real rate at a few steps per second.
        window_open_ = true;
        window_start_ = now;
        return;
    }
    ++window_steps_;
    if (now - window_start_ >= kRateWindow) {
        publish_rate(now);
        window_start_ = now;
        window_steps_ = 0;
        const std::scoped_lock lock(mutex_);
        status_.registers = snapshot.curr_regs;
    }
}

// In the middle of a run. end_run() takes the final view.
void DebugWorker::refresh_view(IDebugBackend& backend) {
    const auto now = Clock::now();
    if (now - view_time_ < kViewInterval) {
        return;
    }
    view_time_ = now;
    capture_view(backend, recorder_, view_);
    ++view_.sequence;
    const std::scoped_lock lock(mutex_);
    published_view_ = view_;
}

bool DebugWorker::step(IDebugBackend& backend, StepSnapshot& snapshot) {
    std::string error;
    if (!recorder_.step(backend, snapshot, error)) {
        end_run(backend, error, backend.last_stop());
        return false;
    }
    count_step(snapshot);
    view_.last_step = snapshot;
    view_.has_last_step = true;
    return true;
}

// Without merging, a 4 KB REP MOVSB would fill 4,096 timeline entries. entry is the
// newest one of the current command.
void DebugWorker::record_merged(const StepSnapshot& snapshot, StepSnapshot& entry) {
    if (continues_rep(entry, snapshot)) {
        merge_rep(entry, snapshot);
        timeline_.replace_latest(entry, snapshot);
    } else {
        entry = snapshot;
        timeline_.push(entry);
    }
}

bool DebugWorker::must_skip(const IDebugBackend& backend, std::uint64_t rip) const {
    const auto [first, last] = backend.user_code_range();
    return user_code_only_.load(std::memory_order_relaxed) && first < last &&
           (rip < first || rip >= last);
}

bool DebugWorker::advance(IDebugBackend& backend, Recording& recording) {
    // Already in a library: the user stopped there, or has only now asked to skip it.
    if (const auto registers = backend.registers();
        registers && must_skip(backend, registers->rip)) {
        return leave_library(backend, *registers, recording);
    }
    StepSnapshot snapshot;
    if (!step(backend, snapshot)) {
        return false;
    }
    if (recording.merge_rep) {
        record_merged(snapshot, recording.entry);
    } else {
        timeline_.push(snapshot);
    }
    if (recording.rule != nullptr && recording.rule->evaluate(snapshot)) {
        recording.matched = true;
        return true;
    }
    return !must_skip(backend, snapshot.curr_regs.rip) ||
           leave_library(backend, snapshot.curr_regs, recording);
}

bool DebugWorker::leave_library(IDebugBackend& backend, const RegisterSet& registers,
                                Recording& recording) {
    const RunRequest request = find_library_exit(backend, registers);
    {
        const std::scoped_lock lock(mutex_);
        status_.is_in_library = true;
    }
    StepSnapshot snapshot;
    std::string message;
    const StopReason reason = backend.run_until_address(request, snapshot, message);
    if (backend.is_running() && reason != StopReason::Error) {
        snapshot.is_native_run = true;
        snapshot.is_library_run = true;
        timeline_.push(snapshot);
        recording.entry = snapshot;
        ++steps_;
        view_.last_step = snapshot;
        view_.has_last_step = true;
    }
    if (reason != StopReason::BreakpointHit) {
        end_run(backend, message, backend.last_stop());
        return false;
    }
    {
        const std::scoped_lock lock(mutex_);
        status_.is_in_library = false;
    }
    recording.matched = recording.rule != nullptr && recording.rule->evaluate(snapshot);
    return true;
}

void DebugWorker::execute(IDebugBackend& backend, const Launch& command) {
    begin_run(backend);
    timeline_.clear();
    steps_ = 0;
    // The sequence goes on, so that a reader notices the new target.
    const std::uint64_t sequence = view_.sequence + 1;
    view_ = {};
    view_.sequence = sequence;
    std::string error;
    has_target_ = backend.launch(command.exe_path, command.args, error);
    if (has_target_) {
        if (const auto registers = backend.registers()) {
            view_.entry = registers->rip;
        }
        end_run(backend, "");
    } else {
        end_run(backend, error, backend.last_stop());
    }
}

void DebugWorker::execute(IDebugBackend& backend, const Terminate&) {
    begin_run(backend);
    const bool was_running = backend.is_running();
    backend.terminate();
    end_run(backend, was_running ? "stopped by the user" : "");
}

void DebugWorker::execute(IDebugBackend& backend, const StepOnce&) {
    begin_run(backend);
    Recording recording;
    if (advance(backend, recording)) {
        end_run(backend, "");
    }
}

void DebugWorker::execute(IDebugBackend& backend, const RunSteps& command) {
    begin_run(backend);
    const auto interval = command.target_hz > 0
                              ? std::chrono::duration_cast<Clock::duration>(
                                    std::chrono::duration<double>(1.0 / command.target_hz))
                              : Clock::duration::zero();
    auto next = Clock::now();
    Recording recording{command.merge_rep};
    while (!should_yield()) {
        if (interval > Clock::duration::zero()) {
            const auto now = Clock::now();
            if (next - now >= kShortestSleep) {
                sleep_until(next);
                continue;
            }
            if (next > now) {
                std::this_thread::yield();
                continue;
            }
            next = std::max(next, now - command.max_backlog) + interval;
        }
        if (!advance(backend, recording)) {
            return;
        }
        refresh_view(backend);
    }
    end_run(backend, "");
}

void DebugWorker::execute(IDebugBackend& backend, const RunUntilTrigger& command) {
    begin_run(backend);
    if (command.rule.type == TriggerType::RipEquals) {
        RunRequest request;  // an address alone needs no stepping
        request.break_addr = command.rule.target_rip;
        run_to(backend, request, true);
        return;
    }
    Recording recording{true, &command.rule};
    while (!should_yield()) {
        if (!advance(backend, recording)) {
            return;
        }
        if (recording.matched) {
            end_run(backend, "", std::nullopt, true);
            return;
        }
        refresh_view(backend);
    }
    end_run(backend, "");
}

void DebugWorker::execute(IDebugBackend& backend, const CollapseLoop& command) {
    begin_run(backend);
    RunRequest request;
    request.break_addr = command.exit_addr;
    if (const auto registers = backend.registers()) {
        request.min_rsp = registers->get(RegisterId::RSP);
    }
    run_to(backend, request, false);
}

void DebugWorker::run_to(IDebugBackend& backend, const RunRequest& request, bool is_trigger) {
    StepSnapshot snapshot;
    std::string message;
    const StopReason reason = recorder_.run_until_address(backend, request, snapshot, message);
    if (backend.is_running() && reason != StopReason::Error) {
        timeline_.push(snapshot);
        ++steps_;
        view_.last_step = snapshot;
        view_.has_last_step = true;
    }
    end_run(backend, message, backend.last_stop(),
            is_trigger && reason == StopReason::BreakpointHit);
}

}  // namespace tashdeb
