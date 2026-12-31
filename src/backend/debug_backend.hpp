#pragma once

#include "core/cpu_state.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace tashdeb {

enum class StopReason : std::uint8_t {
    BreakpointHit,  // the requested address was reached
    TargetExited,   // the process is gone; see StopInfo::code
    Exception,      // crash, int3 in the program, or exec into another program
    Paused,         // the pause flag was set
    Error,          // the debugger itself failed
};

[[nodiscard]] constexpr const char* to_string(StopReason reason) noexcept {
    switch (reason) {
        case StopReason::BreakpointHit: return "breakpoint hit";
        case StopReason::TargetExited: return "target exited";
        case StopReason::Exception: return "exception";
        case StopReason::Paused: return "paused";
        case StopReason::Error: return "error";
    }
    return "unknown";
}

// Details of the most recent stop that was not a completed step.
struct StopInfo {
    StopReason reason = StopReason::Paused;
    std::uint32_t thread_id = 0;
    // TargetExited: the exit code (128 + signal if a Linux signal ended it).
    // Exception: the signal number (Linux) or the exception code (Windows).
    std::int64_t code = 0;
    std::uint64_t address = 0;  // where the exception happened
};

struct RunRequest {
    std::uint64_t break_addr = 0;
    std::uint32_t thread_id = 0;  // the only thread whose hit counts; 0 = main thread
    std::uint64_t min_rsp = 0;    // hits with a lower RSP are deeper calls and do not count
    bool to_end = false;          // no address at all: only an exit, exception or pause stops it
};

// Reads and writes single bytes of target code. Every thread that could run the
// byte must be stopped during a write.
class CodePatcher {
public:
    virtual ~CodePatcher() = default;
    [[nodiscard]] virtual std::optional<std::uint8_t> read_code_byte(std::uint64_t addr) = 0;
    [[nodiscard]] virtual bool write_code_byte(std::uint64_t addr, std::uint8_t value) = 0;
};

// Owns one temporary 0xCC. The original byte comes back when the guard goes out
// of scope, whichever way that happens. If the process is gone, call discard().
class TempBreakpoint {
public:
    static constexpr std::uint8_t kInt3 = 0xCC;

    TempBreakpoint(CodePatcher& patcher, std::uint64_t addr) noexcept
        : patcher_(patcher), addr_(addr) {}
    ~TempBreakpoint() { (void)remove(); }
    TempBreakpoint(const TempBreakpoint&) = delete;
    TempBreakpoint& operator=(const TempBreakpoint&) = delete;

    [[nodiscard]] bool insert() {
        if (inserted_) {
            return true;
        }
        const auto byte = patcher_.read_code_byte(addr_);
        if (!byte || !patcher_.write_code_byte(addr_, kInt3)) {
            return false;
        }
        original_ = *byte;
        inserted_ = true;
        return true;
    }

    // True if the original byte is in place afterwards.
    [[nodiscard]] bool remove() {
        if (!inserted_) {
            return true;
        }
        if (!patcher_.write_code_byte(addr_, original_)) {
            return false;
        }
        inserted_ = false;
        return true;
    }

    // The memory that held the breakpoint no longer exists.
    void discard() noexcept { inserted_ = false; }

    [[nodiscard]] std::uint64_t address() const noexcept { return addr_; }
    [[nodiscard]] std::uint8_t original() const noexcept { return original_; }
    [[nodiscard]] bool inserted() const noexcept { return inserted_; }

private:
    CodePatcher& patcher_;
    std::uint64_t addr_;
    std::uint8_t original_ = 0;
    bool inserted_ = false;
};

// Controls one target process. Both operating systems tie a debugged process to
// the thread that launched it, so every member function except the pause flag
// must be called from the thread that called launch().
//
// The main thread is the one that is stepped and shown. Other threads stay
// frozen while it is stepped, unless it waits in a system call for one of them.
class IDebugBackend {
public:
    virtual ~IDebugBackend() = default;

    // Starts the program and stops on its first own instruction. Strings are UTF-8.
    [[nodiscard]] virtual bool launch(const std::string& exe_path,
                                      const std::vector<std::string>& args, std::string& err) = 0;

    // Runs one instruction of the main thread. On false no step was completed and
    // last_stop() says why: exit, exception, pause, or error.
    [[nodiscard]] virtual bool step_instruction(StepSnapshot& out_snapshot, std::string& err) = 0;

    // The same step without capturing anything, to measure the bare stepping cost.
    [[nodiscard]] virtual bool step_only(std::string& err) = 0;

    // Runs at native speed until req.break_addr is reached or something else stops
    // the target. With req.to_end no breakpoint is placed. If the thread already is at break_addr, it leaves it first.
    // out_snapshot covers the whole run, unless the target exited.
    [[nodiscard]] virtual StopReason run_until_address(const RunRequest& req,
                                                       StepSnapshot& out_snapshot,
                                                       std::string& err) = 0;

    // All or nothing: false if any byte is unreadable.
    [[nodiscard]] virtual bool read_memory(std::uint64_t addr,
                                           std::span<std::uint8_t> buffer) const = 0;

    // [first, last) address of the program's own code, without system libraries.
    [[nodiscard]] virtual std::pair<std::uint64_t, std::uint64_t> user_code_range() const = 0;

    [[nodiscard]] virtual std::optional<RegisterSet> registers() = 0;
    [[nodiscard]] virtual std::uint32_t main_thread_id() const = 0;
    [[nodiscard]] virtual const StopInfo& last_stop() const = 0;

    // True while the process exists, stopped or not.
    [[nodiscard]] virtual bool is_running() const = 0;
    virtual void terminate() = 0;

    // While *flag is true, native runs and steps blocked in a system call return
    // Paused. Another thread may set it. The owner clears it before the next command.
    void set_pause_flag(const std::atomic<bool>* flag) noexcept { pause_flag_ = flag; }

protected:
    [[nodiscard]] bool pause_requested() const noexcept {
        return pause_flag_ != nullptr && pause_flag_->load(std::memory_order_acquire);
    }

private:
    const std::atomic<bool>* pause_flag_ = nullptr;
};

[[nodiscard]] std::unique_ptr<IDebugBackend> create_native_backend();

}  // namespace tashdeb
