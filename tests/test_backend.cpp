// Runs the real debugger backend and the worker thread against target_micro and
// target_edge. Usage: test_backend <target_micro> <target_edge>
#include "backend/debug_backend.hpp"
#include "backend/debug_worker.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace tashdeb;
using namespace std::chrono_literals;

namespace {

int g_checks = 0;
int g_failures = 0;
std::string g_micro;
std::string g_edge;

bool check(bool ok, const char* expression, int line) {
    ++g_checks;
    if (!ok) {
        ++g_failures;
        std::printf("FAIL test_backend.cpp:%d: %s\n", line, expression);
        std::fflush(stdout);
    }
    return ok;
}

#define CHECK(expression) check((expression), #expression, __LINE__)
#define REQUIRE(expression)                          \
    if (!check((expression), #expression, __LINE__)) \
    return

constexpr std::uint64_t kLoopStart = 0x12;  // offsets from _start in target_micro
constexpr std::uint64_t kLoopEnd = 0x33;
constexpr std::uint64_t kPushOffset = 0x1F;

// The order of td_edge_table in target_edge.c.
struct EdgeTable {
    std::array<char, 16> magic{};
    std::uint64_t exit_inside = 0, before_sort = 0, after_sort = 0, shared = 0, jump_out = 0;
    std::uint64_t riprel = 0, tls = 0, rep_movsb = 0, repe_cmpsb = 0, crash = 0, spin = 0;
    std::uint64_t block = 0, shared_calls = 0, global = 0, flags = 0, syscall = 0;
};
static_assert(sizeof(EdgeTable) == 16 + 16 * 8);

#if defined(_WIN32)
constexpr RegisterId kFirstArgument = RegisterId::RCX;
#else
constexpr RegisterId kFirstArgument = RegisterId::RDI;
#endif

std::uint64_t first_argument(const RegisterSet& regs) {
    return regs.get(kFirstArgument) & 0xFFFF'FFFF;  // an int
}

template <typename T>
std::optional<T> peek(const IDebugBackend& backend, std::uint64_t addr) {
    std::array<std::uint8_t, sizeof(T)> bytes{};
    if (!backend.read_memory(addr, bytes)) {
        return std::nullopt;
    }
    T value;
    std::memcpy(&value, bytes.data(), sizeof(T));
    return value;
}

std::optional<EdgeTable> find_table(const IDebugBackend& backend) {
    constexpr std::uint64_t kPage = 4096;
    constexpr std::uint64_t kReach = 1 << 20;
    const auto [first, last] = backend.user_code_range();
    std::vector<std::uint8_t> page(kPage);
    for (std::uint64_t addr = first & ~(kPage - 1); addr < last + kReach; addr += kPage) {
        if (!backend.read_memory(addr, page)) {
            continue;
        }
        for (std::size_t i = 0; i < kPage; i += 8) {
            if (std::memcmp(page.data() + i, "td_edge_", 8) == 0) {
                const auto table = peek<EdgeTable>(backend, addr + i);
                // Skip copies of the text that carry no addresses.
                if (table && std::memcmp(table->magic.data(), "td_edge_table_1", 16) == 0 &&
                    table->spin >= first && table->spin < last) {
                    return table;
                }
            }
        }
    }
    return std::nullopt;
}

std::vector<std::uint8_t> read_code(const IDebugBackend& backend) {
    const auto [first, last] = backend.user_code_range();
    std::vector<std::uint8_t> code(static_cast<std::size_t>(last - first));
    if (code.empty() || !backend.read_memory(first, code)) {
        return {};
    }
    return code;
}

// target_edge, stopped on its first instruction.
struct EdgeSession {
    std::unique_ptr<IDebugBackend> backend = create_native_backend();
    EdgeTable at;
    std::vector<std::uint8_t> code;
    StepSnapshot snapshot;
    std::string err;

    bool start(const char* scenario) {
        if (!CHECK(backend->launch(g_edge, {scenario}, err))) {
            std::printf("  %s\n", err.c_str());
            return false;
        }
        const auto table = find_table(*backend);
        code = read_code(*backend);
        if (!CHECK(table.has_value()) || !CHECK(!code.empty())) {
            return false;
        }
        at = *table;
        return true;
    }
    StopReason run_to(std::uint64_t addr, std::uint64_t min_rsp = 0) {
        return backend->run_until_address({addr, 0, min_rsp}, snapshot, err);
    }
    [[nodiscard]] std::uint64_t rsp() const { return snapshot.curr_regs.get(RegisterId::RSP); }
    [[nodiscard]] std::uint64_t rip() const { return snapshot.curr_regs.rip; }
    // Runs until the function at the current RIP returns, as library auto-skip will.
    StopReason run_to_return() {
        const auto address = peek<std::uint64_t>(*backend, rsp());
        return address ? run_to(*address, rsp() + 8) : StopReason::Error;
    }
    [[nodiscard]] bool exited_with(std::int64_t code_wanted) const {
        const StopInfo& stop = backend->last_stop();
        return !backend->is_running() && stop.reason == StopReason::TargetExited &&
               stop.code == code_wanted;
    }
    StopReason run_to_exit() { return run_to(at.crash); }  // never reached outside "crash"
};

// ---------------------------------------------------------------------------
// The temporary breakpoint guard, without a process
// ---------------------------------------------------------------------------

struct FakeMemory final : CodePatcher {
    std::uint8_t byte = 0x55;
    int writes = 0;
    bool alive = true;
    std::optional<std::uint8_t> read_code_byte(std::uint64_t) override {
        return alive ? std::optional(byte) : std::nullopt;
    }
    bool write_code_byte(std::uint64_t, std::uint8_t value) override {
        ++writes;
        if (alive) {
            byte = value;
        }
        return alive;
    }
};

void test_guard() {
    FakeMemory memory;
    {
        TempBreakpoint guard(memory, 0x1000);
        CHECK(guard.insert());
        CHECK(guard.insert());  // a second insert must not save 0xCC as the original
        CHECK(memory.byte == 0xCC);
    }
    CHECK(memory.byte == 0x55);
    CHECK(memory.writes == 2);
    {
        TempBreakpoint guard(memory, 0x1000);
        CHECK(guard.insert());
        memory.alive = false;
        guard.discard();
    }
    CHECK(memory.writes == 3);  // nothing is written to a dead process
    TempBreakpoint guard(memory, 0x1000);
    CHECK(!guard.insert());
}

void test_timeline() {
    TraceTimeline timeline(3);
    CHECK(!timeline.latest());
    for (std::uint64_t i = 0; i < 5; ++i) {
        StepSnapshot step;
        step.step_index = i;
        timeline.push(step);
    }
    std::array<StepSnapshot, 8> steps{};
    CHECK(timeline.size() == 3);
    CHECK(timeline.total_pushed() == 5);
    CHECK(timeline.copy_latest(steps) == 3);
    CHECK(steps[0].step_index == 2 && steps[2].step_index == 4);
    CHECK(timeline.copy_latest(std::span(steps).first(1)) == 1);
    CHECK(steps[0].step_index == 4);
    timeline.clear();
    CHECK(timeline.size() == 0);
}

// ---------------------------------------------------------------------------
// target_micro
// ---------------------------------------------------------------------------

void test_launch_and_step() {
    const auto backend = create_native_backend();
    std::string err;
    REQUIRE(backend->launch(g_micro, {}, err));
    CHECK(backend->is_running());
    CHECK(backend->main_thread_id() != 0);

    const auto start = backend->registers();
    REQUIRE(start.has_value());
    const auto [first, last] = backend->user_code_range();
    CHECK(start->rip >= first && start->rip < last);
    CHECK(peek<std::uint8_t>(*backend, start->rip) == 0xB9);  // mov ecx, 64

    StepSnapshot step;
    REQUIRE(backend->step_instruction(step, err));
    CHECK(step.step_index == 0);
    CHECK(step.prev_regs == *start);
    CHECK(step.curr_regs.get(RegisterId::RCX) == 64);
    CHECK(step.curr_regs.rip == start->rip + 5);
    CHECK(step.instruction_len == 5);
    CHECK(step.instruction_bytes[0] == 0xB9);
    CHECK((step.curr_regs.rflags & 0x100) == 0);  // the trap flag stays hidden

    // Every step continues exactly where the last one ended.
    RegisterSet previous = step.curr_regs;
    std::uint64_t steps = 1;
    std::uint64_t iterations = 0;
    bool continuous = true;
    while (backend->step_instruction(step, err)) {
        continuous = continuous && step.prev_regs == previous && step.step_index == steps &&
                     step.instruction_len != 0;
        iterations += step.prev_regs.rip == start->rip + kLoopStart ? 1U : 0U;
        previous = step.curr_regs;
        ++steps;
    }
    CHECK(continuous);
    CHECK(iterations == 64);
    CHECK(backend->last_stop().reason == StopReason::TargetExited);
    CHECK(backend->last_stop().code == 0);
    CHECK(!backend->is_running());
    CHECK(!backend->step_instruction(step, err));
    CHECK(backend->run_until_address({start->rip, 0, 0}, step, err) == StopReason::Error);

    // The same object can launch again.
    REQUIRE(backend->launch(g_micro, {}, err));
    CHECK(backend->registers().has_value());
    backend->terminate();
    CHECK(!backend->is_running());
}

void test_launch_errors() {
    const auto backend = create_native_backend();
    std::string err;
    CHECK(!backend->launch(g_micro + ".missing", {}, err));
    CHECK(!err.empty());
    CHECK(!backend->is_running());
}

void test_breakpoint_accuracy() {
    const auto backend = create_native_backend();
    std::string err;
    StepSnapshot step;
    REQUIRE(backend->launch(g_micro, {}, err));
    const std::uint64_t start = backend->registers()->rip;
    const auto code = read_code(*backend);

    const std::uint64_t loop = start + kLoopStart;
    REQUIRE(backend->run_until_address({loop, 0, 0}, step, err) == StopReason::BreakpointHit);
    CHECK(step.curr_regs.rip == loop);
    CHECK(step.prev_regs.rip == start);
    CHECK(step.curr_regs.get(RegisterId::RCX) == 64);
    CHECK(read_code(*backend) == code);

    // From the breakpoint address itself, the next hit is one iteration later.
    REQUIRE(backend->run_until_address({loop, 0, 0}, step, err) == StopReason::BreakpointHit);
    CHECK(step.curr_regs.get(RegisterId::RCX) == 63);

    REQUIRE(backend->run_until_address({start + kLoopEnd, 0, 0}, step, err) ==
            StopReason::BreakpointHit);
    CHECK(step.curr_regs.get(RegisterId::RCX) == 0);
    CHECK(step.curr_regs.get(RegisterId::R8) == 0);
    CHECK(read_code(*backend) == code);

    // Native and stepped execution give the same result.
    const RegisterSet native = step.curr_regs;
    REQUIRE(backend->launch(g_micro, {}, err));
    const std::uint64_t again = backend->registers()->rip;
    while (backend->registers()->rip != again + kLoopEnd) {
        REQUIRE(backend->step_instruction(step, err));
    }
    CHECK(step.curr_regs.get(RegisterId::RAX) == native.get(RegisterId::RAX));
    CHECK(step.curr_regs.get(RegisterId::RDX) == native.get(RegisterId::RDX));
    CHECK(step.curr_regs.get(RegisterId::R9) == native.get(RegisterId::R9));

    CHECK(backend->run_until_address({8, 0, 0}, step, err) == StopReason::Error);
    CHECK(backend->is_running());
    CHECK(backend->run_until_address({again, 0, 0}, step, err) == StopReason::TargetExited);
    CHECK(backend->last_stop().code == 0);
}

// ---------------------------------------------------------------------------
// target_edge
// ---------------------------------------------------------------------------

void test_exit_inside_call() {
    EdgeSession s;
    REQUIRE(s.start("exit"));
    REQUIRE(s.run_to(s.at.exit_inside) == StopReason::BreakpointHit);
    CHECK(s.rip() == s.at.exit_inside);
    CHECK(first_argument(s.snapshot.curr_regs) == 7);
    CHECK(s.run_to_return() == StopReason::TargetExited);
    CHECK(s.exited_with(7));
}

void test_recursion() {
    // Without the RSP limit the inner sort is found first...
    EdgeSession inner;
    REQUIRE(inner.start("recurse"));
    REQUIRE(inner.run_to(inner.at.before_sort) == StopReason::BreakpointHit);
    REQUIRE(inner.run_to(inner.at.after_sort) == StopReason::BreakpointHit);
    CHECK(first_argument(inner.snapshot.curr_regs) == 1);

    // ...with it, only the call we started from counts.
    EdgeSession outer;
    REQUIRE(outer.start("recurse"));
    REQUIRE(outer.run_to(outer.at.before_sort) == StopReason::BreakpointHit);
    CHECK(first_argument(outer.snapshot.curr_regs) == 0);
    const std::uint64_t rsp = outer.rsp();
    REQUIRE(outer.run_to(outer.at.after_sort, rsp) == StopReason::BreakpointHit);
    CHECK(first_argument(outer.snapshot.curr_regs) == 0);
    CHECK(outer.rsp() >= rsp);
    CHECK(read_code(*outer.backend) == outer.code);
    CHECK(outer.run_to_exit() == StopReason::TargetExited);
    CHECK(outer.exited_with(0));  // the array is sorted, so nothing was corrupted
}

void test_threads() {
    EdgeSession s;
    REQUIRE(s.start("threads"));
    REQUIRE(s.run_to(s.at.shared) == StopReason::BreakpointHit);
    CHECK(s.snapshot.thread_id == s.backend->main_thread_id());
    CHECK(first_argument(s.snapshot.curr_regs) == 0);  // the main thread's call
    // All 400 hits from other threads were stepped over, none was lost.
    CHECK(peek<std::uint32_t>(*s.backend, s.at.shared_calls) == 400U);
    CHECK(read_code(*s.backend) == s.code);
    CHECK(s.run_to_exit() == StopReason::TargetExited);
    CHECK(s.exited_with(0));
}

void test_stepping_with_threads() {
    // Steps through thread creation and joining: the other threads must be allowed
    // to run while the main thread waits for them.
    EdgeSession s;
    REQUIRE(s.start("threads"));
    const auto deadline = std::chrono::steady_clock::now() + 60s;
    bool reached = false;
    while (!reached && std::chrono::steady_clock::now() < deadline) {
        if (!s.backend->step_instruction(s.snapshot, s.err)) {
            std::printf("  stopped: %s\n", s.err.c_str());
            break;
        }
        reached = s.rip() == s.at.shared;
    }
    CHECK(reached);
    CHECK(peek<std::uint32_t>(*s.backend, s.at.shared_calls) == 400U);
    CHECK(s.run_to_exit() == StopReason::TargetExited);
    CHECK(s.exited_with(0));
}

void test_longjmp() {
    EdgeSession s;
    REQUIRE(s.start("longjmp"));
    REQUIRE(s.run_to(s.at.jump_out) == StopReason::BreakpointHit);
    CHECK(s.run_to_return() == StopReason::TargetExited);
    CHECK(s.exited_with(3));
}

void test_data_scenarios() {
    for (const char* scenario : {"riprel", "tls", "rep"}) {
        EdgeSession s;
        REQUIRE(s.start(scenario));
        const std::uint64_t function = scenario[0] == 'r' && scenario[1] == 'i' ? s.at.riprel
                                       : scenario[0] == 't'                     ? s.at.tls
                                                                                : s.at.rep_movsb;
        REQUIRE(s.run_to(function) == StopReason::BreakpointHit);
        if (scenario[0] == 't') {
#if defined(_WIN32)
            CHECK(s.snapshot.curr_regs.gs_base != 0);
#else
            CHECK(s.snapshot.curr_regs.fs_base != 0);
#endif
        }
        if (function == s.at.rep_movsb) {
            // One step of REP MOVSB is one iteration.
            const auto is_rep = [&] {
                return s.snapshot.instruction_bytes[0] == 0xF3 &&
                       s.snapshot.instruction_bytes[1] == 0xA4;
            };
            for (int i = 0; i < 30 && !is_rep(); ++i) {
                REQUIRE(s.backend->step_instruction(s.snapshot, s.err));
            }
            CHECK(is_rep());
            CHECK(s.snapshot.prev_regs.rip == s.rip());
            CHECK(s.snapshot.prev_regs.get(RegisterId::RCX) == 4096);
            CHECK(s.snapshot.curr_regs.get(RegisterId::RCX) == 4095);
        }
        CHECK(s.run_to_exit() == StopReason::TargetExited);
        CHECK(s.exited_with(0));
    }
}

void test_crash() {
    for (const bool by_stepping : {false, true}) {
        EdgeSession s;
        REQUIRE(s.start("crash"));
        REQUIRE(s.run_to(s.at.crash) == StopReason::BreakpointHit);
        if (by_stepping) {
            int steps = 0;
            while (steps < 50 && s.backend->step_instruction(s.snapshot, s.err)) {
                ++steps;
            }
        } else {
            CHECK(s.run_to_return() == StopReason::Exception);
            CHECK(read_code(*s.backend) == s.code);
        }
        const StopInfo stop = s.backend->last_stop();
        CHECK(stop.reason == StopReason::Exception);
        CHECK(stop.address == 8);
        CHECK(stop.thread_id == s.backend->main_thread_id());
        CHECK(!s.err.empty());
        CHECK(s.backend->is_running());  // still there to look at
        // Going on hands the crash to the program, which ends it.
        StopReason reason = s.run_to_exit();
        if (reason == StopReason::Exception) {
            reason = s.run_to_exit();  // Windows reports an unhandled crash twice
        }
        CHECK(reason == StopReason::TargetExited);
        CHECK(s.backend->last_stop().code != 0);
    }
}

void test_caught_crash() {
    EdgeSession s;
    REQUIRE(s.start("caught"));
    REQUIRE(s.run_to(s.at.crash) == StopReason::BreakpointHit);
    REQUIRE(s.run_to_return() == StopReason::Exception);
    const std::uint64_t crashed_at = s.rip();
    // One step enters the program's handling of the crash, and no instruction ran.
    REQUIRE(s.backend->step_instruction(s.snapshot, s.err));
    CHECK(s.snapshot.prev_regs.rip == crashed_at);
    CHECK(s.rip() != crashed_at);
    CHECK(s.snapshot.instruction_len == 0);
    // From there it can be stepped like any other code.
    const std::uint64_t handler = s.rip();
    REQUIRE(s.backend->step_instruction(s.snapshot, s.err));
    CHECK(s.snapshot.prev_regs.rip == handler);
    CHECK(s.snapshot.instruction_len != 0);
    CHECK(s.snapshot.instruction_bytes[0] != 0xCC);
    CHECK(s.run_to(s.at.spin) == StopReason::TargetExited);
    CHECK(s.exited_with(5));
}

void test_trap_flag_hidden() {
    EdgeSession s;
    REQUIRE(s.start("flags"));
    REQUIRE(s.run_to(s.at.flags) == StopReason::BreakpointHit);
    const auto return_address = peek<std::uint64_t>(*s.backend, s.rsp());
    for (int i = 0; i < 100 && s.rip() != return_address; ++i) {
        REQUIRE(s.backend->step_instruction(s.snapshot, s.err));
        CHECK((s.snapshot.curr_regs.rflags & 0x100) == 0);
    }
    CHECK(s.rip() == return_address);
    CHECK(s.run_to_exit() == StopReason::TargetExited);
    CHECK(s.exited_with(0));
}

void test_step_over_syscall() {
    EdgeSession s;
    REQUIRE(s.start("syscall"));
    REQUIRE(s.run_to(s.at.syscall) == StopReason::BreakpointHit);
    const auto return_address = peek<std::uint64_t>(*s.backend, s.rsp());
    int system_calls = 0;
    for (int i = 0; i < 20'000 && s.rip() != return_address; ++i) {
        REQUIRE(s.backend->step_instruction(s.snapshot, s.err));
        const auto& bytes = s.snapshot.instruction_bytes;
        const bool is_syscall = (bytes[0] == 0x0F && bytes[1] == 0x05) ||
                                (bytes[0] == 0xCD && bytes[1] == 0x2E);  // some Windows setups
        if (!is_syscall) {
            continue;
        }
        // Exactly the system call ran: RIP is right behind it, RSP is unchanged.
        ++system_calls;
        const bool exact = s.rip() == s.snapshot.prev_regs.rip + 2 &&
                           s.rsp() == s.snapshot.prev_regs.get(RegisterId::RSP);
        if (!CHECK(exact)) {
            std::printf("  RIP moved by %lld, RSP by %lld\n",
                        static_cast<long long>(s.rip() - s.snapshot.prev_regs.rip),
                        static_cast<long long>(s.rsp() -
                                               s.snapshot.prev_regs.get(RegisterId::RSP)));
        }
        CHECK((s.snapshot.curr_regs.get(RegisterId::R11) & 0x100) == 0);
    }
    CHECK(s.rip() == return_address);
    CHECK(system_calls >= 3);
    CHECK(s.run_to_exit() == StopReason::TargetExited);
    CHECK(s.exited_with(0));
}

// Sets the flag after a delay, as the UI thread would.
class DelayedPause {
public:
    DelayedPause(IDebugBackend& backend, std::chrono::milliseconds delay)
        : backend_(backend), thread_([this, delay] {
              std::this_thread::sleep_for(delay);
              flag_ = true;
          }) {
        backend_.set_pause_flag(&flag_);
    }
    ~DelayedPause() {
        thread_.join();
        backend_.set_pause_flag(nullptr);
    }
    DelayedPause(const DelayedPause&) = delete;
    DelayedPause& operator=(const DelayedPause&) = delete;

private:
    IDebugBackend& backend_;
    std::atomic<bool> flag_{false};
    std::thread thread_;
};

void test_pause_native_run() {
    EdgeSession s;
    REQUIRE(s.start("spin"));
    REQUIRE(s.run_to(s.at.spin) == StopReason::BreakpointHit);
    for (int i = 0; i < 20; ++i) {
        const DelayedPause pause(*s.backend, 5ms);
        CHECK(s.run_to_return() == StopReason::Paused);
    }
    CHECK(s.backend->is_running());
    CHECK(s.rip() >= s.at.spin && s.rip() < s.at.spin + 64);
    CHECK(read_code(*s.backend) == s.code);
    CHECK(s.backend->step_instruction(s.snapshot, s.err));  // and it still works
    CHECK(s.rip() >= s.at.spin && s.rip() < s.at.spin + 64);
}

void test_pause_blocked_target() {
    EdgeSession s;
    REQUIRE(s.start("block"));
    REQUIRE(s.run_to(s.at.block) == StopReason::BreakpointHit);
    {
        const DelayedPause pause(*s.backend, 200ms);
        CHECK(s.run_to_return() == StopReason::Paused);
    }
    CHECK(read_code(*s.backend) == s.code);
    // A step that never ends can be paused as well, more than once. A few
    // instructions may still complete before the thread is waiting again.
    for (int i = 0; i < 2; ++i) {
        const DelayedPause pause(*s.backend, 200ms);
        int steps = 0;
        while (steps < 100'000 && s.backend->step_instruction(s.snapshot, s.err)) {
            ++steps;
        }
        CHECK(s.backend->last_stop().reason == StopReason::Paused);
    }
    s.backend->terminate();
    CHECK(!s.backend->is_running());
}

// ---------------------------------------------------------------------------
// DebugWorker
// ---------------------------------------------------------------------------

bool wait_idle(const DebugWorker& worker, std::chrono::seconds limit = 30s) {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (worker.busy()) {
        if (std::chrono::steady_clock::now() > deadline) {
            return false;
        }
        std::this_thread::sleep_for(1ms);
    }
    return true;
}

void test_worker() {
    TraceTimeline timeline;
    DebugWorker worker(timeline);
    CHECK(worker.status().state == WorkerState::NoTarget);
    worker.step_once();  // nothing to step yet
    REQUIRE(wait_idle(worker));
    CHECK(worker.status().state == WorkerState::NoTarget);
    CHECK(worker.status().message[0] != 0);

    worker.launch(g_micro);
    worker.step_once();  // queued commands run in order
    worker.step_once();
    REQUIRE(wait_idle(worker));
    auto status = worker.status();
    CHECK(status.state == WorkerState::Stopped);
    CHECK(status.steps == 2);
    CHECK(timeline.size() == 2);
    CHECK(status.registers.get(RegisterId::RCX) == 64);
    CHECK(status.registers.get(RegisterId::R8) == 1);
    const std::uint64_t start = status.registers.rip - 11;

    // r8 bit 40 goes from 0 to 1 in iteration 40.
    worker.run_until_trigger({TriggerType::BitFlips, RegisterId::R8, 40});
    REQUIRE(wait_idle(worker));
    status = worker.status();
    CHECK(status.trigger_fired);
    CHECK(status.registers.get(RegisterId::R8) == std::uint64_t{1} << 40);
    CHECK(status.steps_per_second > 0);
    CHECK(timeline.total_pushed() == status.steps);
    CHECK(timeline.latest()->curr_regs == status.registers);

    // An address alone runs natively and records one entry.
    const std::uint64_t before = status.steps;
    worker.run_until_trigger({TriggerType::RipEquals, RegisterId::NONE, 0, start + kPushOffset});
    REQUIRE(wait_idle(worker));
    status = worker.status();
    CHECK(status.trigger_fired);
    CHECK(status.registers.rip == start + kPushOffset);
    CHECK(status.steps == before + 1);

    worker.collapse_loop(start + kLoopEnd);
    REQUIRE(wait_idle(worker));
    status = worker.status();
    CHECK(status.registers.rip == start + kLoopEnd);
    CHECK(status.registers.get(RegisterId::RCX) == 0);
    CHECK(status.last_stop && status.last_stop->reason == StopReason::BreakpointHit);

    worker.run_burst(0);
    REQUIRE(wait_idle(worker));
    status = worker.status();
    CHECK(status.state == WorkerState::Exited);
    CHECK(status.last_stop && status.last_stop->reason == StopReason::TargetExited);
    CHECK(timeline.size() > 0);  // still there to look at

    worker.launch(g_micro + ".missing");
    REQUIRE(wait_idle(worker));
    CHECK(worker.status().state == WorkerState::NoTarget);
}

void test_worker_pacing_and_pause() {
    TraceTimeline timeline;
    DebugWorker worker(timeline);
    worker.launch(g_edge, {"spin"});
    REQUIRE(wait_idle(worker));
    REQUIRE(worker.status().state == WorkerState::Stopped);

    worker.run_timed(20);
    std::this_thread::sleep_for(500ms);
    CHECK(worker.status().state == WorkerState::Running);
    worker.pause();
    REQUIRE(wait_idle(worker, 2s));
    auto status = worker.status();
    CHECK(status.state == WorkerState::Stopped);
    // About 10 steps. The upper limit holds on any machine, however slow.
    CHECK(status.steps >= 1 && status.steps <= 14);

    worker.run_burst(200);
    std::this_thread::sleep_for(500ms);
    worker.run_burst(0);  // a new speed replaces the old one
    std::this_thread::sleep_for(300ms);
    worker.pause();
    REQUIRE(wait_idle(worker, 2s));
    CHECK(worker.status().steps > status.steps + 20);

    // Native run that never arrives, then stop.
    status = worker.status();
    worker.collapse_loop(status.user_code_range.first);
    std::this_thread::sleep_for(100ms);
    CHECK(worker.busy());
    worker.pause();
    REQUIRE(wait_idle(worker, 2s));
    status = worker.status();
    CHECK(status.state == WorkerState::Stopped);
    CHECK(status.last_stop && status.last_stop->reason == StopReason::Paused);
    worker.stop();
    REQUIRE(wait_idle(worker, 5s));
    CHECK(worker.status().state == WorkerState::Exited);

    // Destroying a worker in the middle of a run must not hang.
    worker.launch(g_edge, {"spin"});
    worker.run_burst(0);
    std::this_thread::sleep_for(200ms);
}

struct TestCase {
    const char* name;
    void (*run)();
};

constexpr TestCase kTests[] = {
    {"guard", test_guard},
    {"timeline", test_timeline},
    {"launch_and_step", test_launch_and_step},
    {"launch_errors", test_launch_errors},
    {"breakpoint_accuracy", test_breakpoint_accuracy},
    {"exit_inside_call", test_exit_inside_call},
    {"recursion", test_recursion},
    {"threads", test_threads},
    {"stepping_with_threads", test_stepping_with_threads},
    {"longjmp", test_longjmp},
    {"data_scenarios", test_data_scenarios},
    {"crash", test_crash},
    {"caught_crash", test_caught_crash},
    {"trap_flag_hidden", test_trap_flag_hidden},
    {"step_over_syscall", test_step_over_syscall},
    {"pause_native_run", test_pause_native_run},
    {"pause_blocked_target", test_pause_blocked_target},
    {"worker", test_worker},
    {"worker_pacing_and_pause", test_worker_pacing_and_pause},
};

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::printf("usage: test_backend <target_micro> <target_edge> [test name]\n");
        return 2;
    }
    g_micro = argv[1];
    g_edge = argv[2];
    bool found = false;
    for (const TestCase& test : kTests) {
        if (argc > 3 && std::strcmp(argv[3], test.name) != 0) {
            continue;
        }
        found = true;
        std::printf("%s\n", test.name);
        std::fflush(stdout);
        test.run();
    }
    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return found && g_failures == 0 ? 0 : 1;
}
