// Runs the real debugger backend and the worker thread against target_micro and
// target_edge. Usage: test_backend <target_micro> <target_edge>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "backend/debug_backend.hpp"
#include "backend/debug_worker.hpp"
#include "backend/folder_listing.hpp"
#include "backend/step_recorder.hpp"
#include "backend/system_settings.hpp"
#include "core/decoder.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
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
    std::uint64_t library = 0, crash_inside = 0;
};
static_assert(sizeof(EdgeTable) == 16 + 18 * 8);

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
                if (table && std::memcmp(table->magic.data(), "td_edge_table_2", 16) == 0 &&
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
    // A message box of Windows would wait forever.
    std::atomic<bool> pause = false;
    std::atomic<bool> is_done = false;
    backend->set_pause_flag(&pause);
    std::thread watchdog([&] {
        for (int i = 0; i < 600 && !is_done; ++i) {
            std::this_thread::sleep_for(50ms);
        }
        pause = !is_done;
    });
    const std::string missing = g_micro + ".missing";
    CHECK(!backend->launch(missing, {}, err));
    CHECK(err == "cannot run " + missing + ": there is no such file");
    CHECK(!backend->is_running());
    CHECK(!backend->launch(".", {}, err));
    CHECK(err == "cannot run .: it is a folder");

    // A program that stopped working because of something else.
    std::string content;
    {
        std::ifstream file(g_edge, std::ios::binary);
        content.assign(std::istreambuf_iterator<char>(file), {});
    }
    const std::string broken = g_edge + "-broken.exe";
    const auto launch_with = [&](std::string_view from, std::string_view to) {
        std::string changed = content;
        std::size_t at = changed.find(from);
        CHECK(at != std::string::npos);
        for (; at != std::string::npos; at = changed.find(from, at + 1)) {
            changed.replace(at, to.size(), to);
        }
        std::ofstream(broken, std::ios::binary) << changed;
        std::filesystem::permissions(broken, std::filesystem::perms::owner_all);
        CHECK(!backend->launch(broken, {}, err));
        return err;
    };
#ifdef _WIN32
    // Otherwise Windows also shows the name of the library in a message box and waits.
    const UINT error_mode = ::SetErrorMode(SEM_FAILCRITICALERRORS);
    const std::string no_library = launch_with("KERNEL32.dll", "KERNELXX");
    ::SetErrorMode(error_mode);
#else
    CHECK(launch_with("/lib64/ld-", "/Xib64") ==
          "cannot run " + broken + ": a file that it needs to start is missing");
    const std::string no_library = launch_with("libc.so.6", "libX");
#endif
    CHECK(no_library == "the program stopped before its entry point: "
                        "a library that it needs is missing or does not fit");
    std::ofstream(broken, std::ios::binary) << content;
    {
#ifdef _WIN32
        // Windows starts a program while another one writes to it, but not a locked one.
        const HANDLE lock = ::CreateFileA(broken.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING,
                                          FILE_ATTRIBUTE_NORMAL, nullptr);
        CHECK(lock != INVALID_HANDLE_VALUE);
        CHECK(find_path_kind(broken) == PathKind::Busy);  // known before the launch
#else
        const std::ofstream lock(broken, std::ios::binary | std::ios::app);
#endif
        CHECK(!backend->launch(broken, {}, err));
        CHECK(err == "cannot run " + broken + ": another program is using it");
#ifdef _WIN32
        ::CloseHandle(lock);
#endif
    }

    // Permission is only known after the launch.
#ifdef _WIN32
    CHECK(std::system(("icacls \"" + broken + "\" /deny *S-1-1-0:(X) > nul").c_str()) == 0);
#else
    std::filesystem::permissions(broken, std::filesystem::perms::owner_read);
#endif
    CHECK(!backend->launch(broken, {}, err));
    CHECK(err == "cannot run " + broken + ": access was denied");
    is_done = true;
    watchdog.join();
    CHECK(!pause);
    std::filesystem::remove(broken);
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

// Without an address nothing is written into the program, and it runs to its end.
void test_run_to_end() {
    EdgeSession s;
    REQUIRE(s.start("exit"));
    RunRequest request;
    request.to_end = true;
    CHECK(s.backend->run_until_address(request, s.snapshot, s.err) == StopReason::TargetExited);
    CHECK(s.backend->last_stop().code == 7);

    REQUIRE(s.start("spin"));
    {
        const DelayedPause pause(*s.backend, 100ms);
        CHECK(s.backend->run_until_address(request, s.snapshot, s.err) == StopReason::Paused);
    }
    CHECK(read_code(*s.backend) == s.code);

    // A crash inside a skipped library function must not leave the breakpoint behind.
    REQUIRE(s.start("inside"));
    REQUIRE(s.run_to(s.at.crash_inside) == StopReason::BreakpointHit);
    CHECK(s.run_to_return() == StopReason::Exception);
    CHECK(s.rip() < s.backend->user_code_range().first ||
          s.rip() >= s.backend->user_code_range().second);
    CHECK(read_code(*s.backend) == s.code);
}

// ---------------------------------------------------------------------------
// StepRecorder and the decoder, against the real CPU
// ---------------------------------------------------------------------------

void test_captured_addresses() {
    constexpr std::uint64_t kGlobalValue = 0x1122334455667788;
    constexpr std::uint64_t kLocalValue = 0x8877665544332211;
    const StepRecorder recorder;
    const InstructionDecoder decoder;
    for (const bool is_tls : {false, true}) {
        EdgeSession s;
        REQUIRE(s.start(is_tls ? "tls" : "riprel"));
        REQUIRE(s.run_to(is_tls ? s.at.tls : s.at.riprel) == StopReason::BreakpointHit);
        const auto return_address = peek<std::uint64_t>(*s.backend, s.rsp());
        const std::uint64_t before = is_tls ? kLocalValue : kGlobalValue;
        std::uint64_t read_addr = 0;
        std::uint64_t write_addr = 0;
        bool special = false;  // an FS, GS or RIP-relative operand was used
        for (int i = 0; i < 50 && s.rip() != return_address; ++i) {
            REQUIRE(recorder.step(*s.backend, s.snapshot, s.err));
            const auto instruction = decoder.decode(s.snapshot);
            REQUIRE(instruction.has_value());
            const std::string_view text = instruction->text.data();
            for (const MemoryOperand& memory : instruction->memory_operands()) {
                special = special || memory.base_reg == RegisterId::RIP ||
                          text.find("s:[") != text.npos;
            }
            if (s.snapshot.mem_read_addr != 0 && s.snapshot.mem_read_val == before) {
                read_addr = s.snapshot.mem_read_addr;
            }
            if (s.snapshot.mem_write_addr != 0 && s.snapshot.mem_write_val == (before ^ 0xFF)) {
                write_addr = s.snapshot.mem_write_addr;
            }
        }
        CHECK(special);
        CHECK(read_addr != 0 && read_addr == write_addr);
        CHECK(is_tls || read_addr == s.at.global);
        CHECK(peek<std::uint64_t>(*s.backend, write_addr) == (before ^ 0xFF));
    }
}

// Steps through real program and library code. What the decoder says before a step
// must match what the CPU did.
void test_decoder_matches_cpu() {
    const StepRecorder recorder;
    const InstructionDecoder decoder;
    EdgeSession s;
    REQUIRE(s.start("recurse"));
    int steps = 0, branches = 0, loads = 0, stores = 0, mismatches = 0;
    while (steps < 15'000 && recorder.step(*s.backend, s.snapshot, s.err)) {
        ++steps;
        const StepSnapshot& step = s.snapshot;
        const auto instruction = decoder.decode(step);
        if (step.instruction_len == 0) {
            continue;
        }
        REQUIRE(instruction.has_value());
        if (step.is_native_run) {
            CHECK(std::string_view(instruction->text.data()) == "cpuid");
            continue;
        }
        bool ok = true;
        for (std::size_t i = 0; i < kTrackedRegisterCount; ++i) {
            const auto reg = static_cast<RegisterId>(i);
            // The CPU itself sets the resume flag between the iterations of REP.
            const std::uint64_t ignored = reg == RegisterId::RFLAGS ? 1U << 16 : 0U;
            ok = ok && (reg == RegisterId::RIP || instruction->is_syscall ||
                        (step.flipped_bits(reg) & ~ignored) == 0 ||
                        instruction->write_regs.contains(reg));
        }
        if (instruction->is_branch || instruction->is_call || instruction->is_return) {
            ++branches;
            ok = ok && step.curr_regs.rip == (instruction->branch_taken
                                                  ? instruction->branch_target
                                                  : instruction->fallthrough_addr);
        } else if (!instruction->is_rep && !instruction->is_syscall) {
            ok = ok && step.curr_regs.rip == instruction->fallthrough_addr;
        }
        const std::string_view text = instruction->text.data();
        if (instruction->has_mem_read()) {
            ++loads;
            ok = ok && step.mem_read_addr != 0;
            // The value that arrived in the register is the value captured in memory.
            if (step.instruction_bytes[0] == 0x48 && step.instruction_bytes[1] == 0x8B) {
                const auto reg = static_cast<RegisterId>((step.instruction_bytes[2] >> 3) & 7);
                std::uint64_t difference = step.curr_regs.get(reg) ^ step.mem_read_val;
#if defined(_WIN32)
                // ntdll keeps a table of held locks per thread. Bit 63 of its entries is
                // a flag that is set while the thread is stopped and clear while it runs.
                const auto [first, last] = s.backend->user_code_range();
                if (step.prev_regs.rip < first || step.prev_regs.rip >= last) {
                    difference &= ~(std::uint64_t{1} << 63);
                }
#endif
                ok = ok && difference == 0;
            }
        }
        if (instruction->has_mem_write()) {
            ++stores;
            ok = ok && step.mem_write_addr != 0;
            if (text.starts_with("push r") && step.instruction_len == 1) {
                const auto reg = static_cast<RegisterId>(step.instruction_bytes[0] & 7);
                ok = ok && step.prev_regs.get(reg) == step.mem_write_val;
            }
        }
        if (!ok && ++mismatches <= 10) {
            std::printf("  mismatch at 0x%llx: %s\n",
                        static_cast<unsigned long long>(step.prev_regs.rip),
                        instruction->text.data());
            std::printf("    RIP moved by %lld, read 0x%llx = 0x%llx, wrote 0x%llx\n",
                        static_cast<long long>(step.curr_regs.rip - step.prev_regs.rip),
                        static_cast<unsigned long long>(step.mem_read_addr),
                        static_cast<unsigned long long>(step.mem_read_val),
                        static_cast<unsigned long long>(step.mem_write_addr));
            for (std::size_t i = 0; i < kTrackedRegisterCount; ++i) {
                const BitDelta delta = step.delta(static_cast<RegisterId>(i));
                if (delta.flipped() != 0) {
                    std::printf("    register %zu: 0x%llx -> 0x%llx\n", i,
                                static_cast<unsigned long long>(delta.before),
                                static_cast<unsigned long long>(delta.after));
                }
            }
        }
    }
    CHECK(mismatches == 0);
    std::printf("  %d steps, %d branches, %d loads, %d stores\n", steps, branches, loads, stores);
    CHECK(branches > 100 && loads > 100 && stores > 100);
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

// The worker commands a REP instruction can be passed with.
enum class RepBy { Microscope, Burst, Collapse };

void test_worker_rep() {
    for (const RepBy by : {RepBy::Microscope, RepBy::Burst, RepBy::Collapse}) {
        for (const bool compare : {false, true}) {
            TraceTimeline timeline;
            DebugWorker worker(timeline);
            worker.launch(g_edge, {"rep"});
            REQUIRE(wait_idle(worker));
            const auto range = worker.status().user_code_range;
            // A second process tells where the functions are inside the program.
            EdgeSession probe;
            REQUIRE(probe.start("rep"));
            const std::uint64_t function =
                (compare ? probe.at.repe_cmpsb : probe.at.rep_movsb) -
                probe.backend->user_code_range().first + range.first;
            worker.run_until_trigger({TriggerType::RipEquals, RegisterId::NONE, 0, function});
            REQUIRE(wait_idle(worker));
            REQUIRE(worker.status().trigger_fired);

            const auto on_rep = [&] {
                const std::uint64_t offset = worker.status().registers.rip - range.first;
                const auto expected = static_cast<std::uint8_t>(compare ? 0xA6 : 0xA4);
                return offset + 1 < probe.code.size() && probe.code[offset] == 0xF3 &&
                       probe.code[offset + 1] == expected;
            };
            for (int i = 0; i < 30 && !on_rep(); ++i) {
                worker.step_once();
                REQUIRE(wait_idle(worker));
            }
            REQUIRE(on_rep());
            const RegisterSet start = worker.status().registers;
            const std::uint64_t entries = timeline.total_pushed();
            const std::uint64_t iterations = compare ? 100 : 4096;
            CHECK(start.get(RegisterId::RCX) == 4096);

            if (by == RepBy::Microscope) {
                worker.step_once();
                worker.step_once();
                REQUIRE(wait_idle(worker));
                CHECK(timeline.total_pushed() == entries + 2);
                CHECK(timeline.latest()->rep_count == 1);
                CHECK(timeline.latest()->mem_read_addr == start.get(RegisterId::RSI) + 1);
                continue;
            }
            if (by == RepBy::Collapse) {
                worker.collapse_loop(start.rip + 2);
                REQUIRE(wait_idle(worker));
                CHECK(worker.status().registers.rip == start.rip + 2);
                CHECK(timeline.total_pushed() == entries + 1);
            } else {
                worker.run_burst(0);
                const auto deadline = std::chrono::steady_clock::now() + 30s;
                while (timeline.total_pushed() < entries + 2 &&
                       std::chrono::steady_clock::now() < deadline) {
                    std::this_thread::sleep_for(1ms);
                }
                worker.pause();
                REQUIRE(wait_idle(worker));
                REQUIRE(timeline.total_pushed() >= entries + 2);
            }
            std::vector<StepSnapshot> steps(timeline.size());
            timeline.copy_latest(steps);
            const StepSnapshot& entry = steps[static_cast<std::size_t>(entries)];
            CHECK(entry.prev_regs == start);
            CHECK(entry.curr_regs.rip == start.rip + 2);
            CHECK(entry.rep_count == iterations);
            CHECK(!entry.is_native_run);
            CHECK(entry.mem_access_size == 1);
            CHECK(entry.mem_read_addr == start.get(RegisterId::RSI));
            if (!compare) {
                CHECK(entry.mem_write_addr == start.get(RegisterId::RDI));
                CHECK(entry.mem_write_val == entry.mem_read_val);
            } else {
                CHECK(entry.mem_write_addr == 0);
            }
        }
    }
}

bool is_inside(std::pair<std::uint64_t, std::uint64_t> range, std::uint64_t addr) {
    return addr >= range.first && addr < range.second;
}

std::vector<StepSnapshot> recorded(const TraceTimeline& timeline) {
    std::vector<StepSnapshot> steps(timeline.size());
    timeline.copy_latest(steps);
    return steps;
}

// The address of a function of target_edge, in the process that this worker runs.
std::uint64_t in_worker(const DebugWorker& worker, const EdgeSession& probe,
                        std::uint64_t function) {
    return function - probe.backend->user_code_range().first +
           worker.status().user_code_range.first;
}

void test_user_code_only() {
    EdgeSession probe;
    REQUIRE(probe.start("library"));
    // From the first instruction to the end of the process.
    for (const char* scenario : {"library", "recurse", "exit", "rep", "threads"}) {
        TraceTimeline timeline(200'000);
        DebugWorker worker(timeline);
        worker.set_user_code_only(true);
        worker.launch(g_edge, {scenario});
        worker.run_burst(0);
        REQUIRE(wait_idle(worker));
        const auto status = worker.status();
        CHECK(status.state == WorkerState::Exited);
        CHECK(!status.is_in_library);
        CHECK(status.last_stop && status.last_stop->reason == StopReason::TargetExited);
        CHECK(status.last_stop && status.last_stop->code == (scenario[0] == 'e' ? 7 : 0));
        const auto range = status.user_code_range;
        const auto steps = recorded(timeline);
        CHECK(!steps.empty() && steps.size() == timeline.total_pushed());
        const std::uint64_t function = in_worker(worker, probe, probe.at.library);
        int skipped = 0, lost = 0, inside_function = 0;
        for (std::size_t i = 0; i < steps.size(); ++i) {
            const StepSnapshot& step = steps[i];
            if (step.is_library_run) {
                ++skipped;
                CHECK(is_inside(range, step.curr_regs.rip));
                inside_function += step.curr_regs.rip - function < 0x80 ? 1 : 0;
            } else {
                CHECK(is_inside(range, step.prev_regs.rip));  // nothing of the library
            }
            lost += i > 0 && steps[i - 1].curr_regs != step.prev_regs ? 1 : 0;
        }
        CHECK(lost == 0);  // the recording has no gaps
        CHECK(skipped > 0);
        if (scenario[0] == 'l') {
            CHECK(inside_function == 3);  // back behind each call
        }
        std::printf("  %s: %zu entries, %d of them library calls\n", scenario, steps.size(), skipped);
    }
}

void test_user_code_only_steps() {
    EdgeSession probe;
    REQUIRE(probe.start("library"));
    TraceTimeline timeline;
    DebugWorker worker(timeline);
    worker.launch(g_edge, {"library"});
    REQUIRE(wait_idle(worker));
    const auto range = worker.status().user_code_range;
    const std::uint64_t function = in_worker(worker, probe, probe.at.library);
    worker.run_until_trigger({TriggerType::RipEquals, RegisterId::NONE, 0, function});
    REQUIRE(wait_idle(worker));
    REQUIRE(worker.status().registers.rip == function);
    const std::uint64_t rsp = worker.status().registers.get(RegisterId::RSP);

    // Without the option single steps lead into the library.
    int steps = 0;
    for (; steps < 100 && is_inside(range, worker.status().registers.rip); ++steps) {
        worker.step_once();
        REQUIRE(wait_idle(worker));
    }
    REQUIRE(!is_inside(range, worker.status().registers.rip));
    for (int i = 0; i < 300; ++i) {
        worker.step_once();
    }
    REQUIRE(wait_idle(worker));
    REQUIRE(!is_inside(range, worker.status().registers.rip));

    // Deep inside it, one step with the option leads back behind the call.
    worker.set_user_code_only(true);
    worker.step_once();
    REQUIRE(wait_idle(worker));
    auto status = worker.status();
    CHECK(status.state == WorkerState::Stopped);
    CHECK(status.registers.rip - function < 0x80);
    CHECK(status.registers.get(RegisterId::RSP) <= rsp);
    CHECK(timeline.latest()->is_library_run);

    // From now on every single step ends in the program.
    for (int i = 0; i < 60 && worker.status().state == WorkerState::Stopped; ++i) {
        worker.step_once();
        REQUIRE(wait_idle(worker));
        status = worker.status();
        CHECK(status.state == WorkerState::Exited || is_inside(range, status.registers.rip));
    }
}

void test_user_code_only_stops() {
    TraceTimeline timeline;
    DebugWorker worker(timeline);
    worker.set_user_code_only(true);
    worker.launch(g_edge, {"inside"});
    worker.run_burst(0);
    REQUIRE(wait_idle(worker));
    auto status = worker.status();
    CHECK(status.state == WorkerState::Stopped);
    CHECK(status.last_stop && status.last_stop->reason == StopReason::Exception);
    CHECK(!is_inside(status.user_code_range, status.registers.rip));
    CHECK(timeline.latest() && timeline.latest()->is_library_run);
    // The program gets its exception and dies of it. Windows reports it once more, when
    // no handler wanted it.
    for (int i = 0; i < 2 && worker.status().state == WorkerState::Stopped; ++i) {
        worker.step_once();
        REQUIRE(wait_idle(worker));
    }
    CHECK(worker.status().state == WorkerState::Exited);
    CHECK(timeline.size() > 0);

    // A library function that never returns can be paused, and left alone again.
    worker.launch(g_edge, {"block"});
    worker.run_burst(0);
    for (int i = 0; i < 2; ++i) {
        std::this_thread::sleep_for(400ms);
        CHECK(worker.status().is_in_library);
        worker.pause();
        REQUIRE(wait_idle(worker, 5s));
        status = worker.status();
        CHECK(status.state == WorkerState::Stopped);
        CHECK(status.last_stop && status.last_stop->reason == StopReason::Paused);
        worker.step_once();
    }
    worker.stop();
    REQUIRE(wait_idle(worker, 5s));
    CHECK(worker.status().state == WorkerState::Exited);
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

#ifdef _WIN32
// The console belongs to a whole process, so the test starts itself again in several roles.
constexpr int kConsoleOk = 77;
std::string g_self;

int start_self(const std::string& role, DWORD flags) {
    std::string command = "\"" + g_self + "\" " + role;
    STARTUPINFOA startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION info{};
    if (::CreateProcessA(g_self.c_str(), command.data(), nullptr, nullptr, FALSE, flags, nullptr,
                         nullptr, &startup, &info) == FALSE) {
        return -1;
    }
    DWORD code = 0;
    if (::WaitForSingleObject(info.hProcess, 60'000) != WAIT_OBJECT_0 ||
        ::GetExitCodeProcess(info.hProcess, &code) == FALSE) {
        ::TerminateProcess(info.hProcess, 1);
    }
    ::CloseHandle(info.hThread);
    ::CloseHandle(info.hProcess);
    return static_cast<int>(code);
}

bool can_write_to_console() {
    DWORD mode = 0;
    return ::GetConsoleMode(::GetStdHandle(STD_OUTPUT_HANDLE), &mode) != FALSE &&
           std::printf("text\n") > 0 && std::fflush(stdout) == 0;
}

// Another number for each problem, because nobody sees what these processes print.
int play_console_role(std::string_view role) {
    if (role == "--target") {
        return can_write_to_console() ? kConsoleOk : 1;
    }
    if (role == "--shared") {  // like Tashdeb started in cmd
        close_own_console();
        return can_write_to_console() ? kConsoleOk : 2;
    }
    // Like Tashdeb started with a double click, before Windows 11 24H2.
    if (!can_write_to_console()) {
        return 3;
    }
    if (start_self("--shared", 0) != kConsoleOk) {
        return 4;
    }
    close_own_console();
    if (::GetConsoleCP() != 0) {
        return 5;
    }
    if (std::printf("nobody reads this\n") < 0 || std::fflush(stdout) != 0) {
        return 6;
    }
    // The target gets a console that works.
    const auto backend = create_native_backend();
    std::string err;
    if (!backend->launch(g_self, {"--target"}, err)) {
        return 7;
    }
    RunRequest request;
    request.to_end = true;
    StepSnapshot snapshot;
    if (backend->run_until_address(request, snapshot, err) != StopReason::TargetExited) {
        return 8;
    }
    return static_cast<int>(backend->last_stop().code);
}

void test_own_console() {
    CHECK(start_self("--own", CREATE_NEW_CONSOLE) == kConsoleOk);
}
#endif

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
    {"run_to_end", test_run_to_end},
    {"captured_addresses", test_captured_addresses},
    {"decoder_matches_cpu", test_decoder_matches_cpu},
    {"worker", test_worker},
    {"worker_rep", test_worker_rep},
    {"user_code_only", test_user_code_only},
    {"user_code_only_steps", test_user_code_only_steps},
    {"user_code_only_stops", test_user_code_only_stops},
    {"worker_pacing_and_pause", test_worker_pacing_and_pause},
#ifdef _WIN32
    {"own_console", test_own_console},
#endif
};

}  // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
    g_self = std::filesystem::absolute(argv[0]).string();
    if (argc == 2 && std::string_view(argv[1]).starts_with("--")) {
        return play_console_role(argv[1]);
    }
#endif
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
