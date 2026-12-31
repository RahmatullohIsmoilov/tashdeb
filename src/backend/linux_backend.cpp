// Linux implementation of IDebugBackend: ptrace, waitpid and process_vm_readv.
//
// The child is attached with PTRACE_SEIZE instead of PTRACE_TRACEME. Only seized
// threads accept PTRACE_INTERRUPT, which stops a thread without sending it a signal
// and restarts an interrupted system call by itself.
#include "backend/debug_backend.hpp"
#include "backend/instruction_info.hpp"

#include <elf.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <sys/personality.h>
#include <sys/ptrace.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <fstream>
#include <iterator>
#include <sstream>
#include <thread>

namespace tashdeb {
namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

// How long a wait lasts before the pause flag is checked again.
constexpr auto kWaitSlice = 10ms;
// Waiting starts with yielding, because a step normally ends within microseconds.
constexpr auto kSpinTime = 300us;

class UniqueFd {
public:
    UniqueFd() = default;
    explicit UniqueFd(int fd) noexcept : fd_(fd) {}
    ~UniqueFd() { reset(); }
    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;

    void reset(int fd = -1) noexcept {
        if (fd_ >= 0) {
            ::close(fd_);
        }
        fd_ = fd;
    }
    [[nodiscard]] int get() const noexcept { return fd_; }

private:
    int fd_ = -1;
};

struct Pipe {
    UniqueFd read_end;
    UniqueFd write_end;

    [[nodiscard]] bool open() noexcept {
        std::array<int, 2> fds{};
        if (::pipe2(fds.data(), O_CLOEXEC) != 0) {
            return false;
        }
        read_end.reset(fds[0]);
        write_end.reset(fds[1]);
        return true;
    }
};

template <typename T>
[[nodiscard]] void* as_pointer(T value) noexcept {
    return reinterpret_cast<void*>(static_cast<std::uintptr_t>(value));
}

[[nodiscard]] std::string errno_text(const char* what, int error) {
    const auto reason = [&]() -> const char* {
        switch (error) {
            case ENOENT:
            case ENOTDIR: return "there is no such file";
            case ETXTBSY: return "another program is using it";
            case EACCES:
            case EPERM: return "access was denied";
            case ENOEXEC: return "it is not a program for this system";
            default: return std::strerror(error);
        }
    };
    return std::string(what) + ": " + reason();
}

[[nodiscard]] std::string launch_error_text(const std::string& path, int error) {
    const std::string what = "cannot run " + path;
    struct stat info {};
    const bool exists = ::stat(path.c_str(), &info) == 0;
    if (exists && S_ISDIR(info.st_mode)) {
        return what + ": it is a folder";
    }
    if (exists && error == ENOENT) {  // the kernel did not find the program loader
        return what + ": a file that it needs to start is missing";
    }
    return errno_text(what.c_str(), error);
}

[[nodiscard]] const char* signal_name(int signal) {
    switch (signal) {
        case SIGSEGV: return "segmentation fault";
        case SIGBUS: return "bus error";
        case SIGFPE: return "arithmetic error";
        case SIGILL: return "illegal instruction";
        case SIGABRT: return "aborted";
        default: return ::strsignal(signal);
    }
}

struct Thread {
    pid_t tid = 0;
    bool stopped = false;
    bool zombie = false;           // exited, but the process lives on in other threads
    bool stepped = false;          // a single-step finished since the last resume
    bool entered_handler = false;  // that step entered a signal handler instead
    int signal = 0;                // delivered at the next resume
};

struct ForkedChild {
    pid_t pid = 0;
    bool has_breakpoint = false;  // its copy of memory contains our 0xCC
    std::uint64_t addr = 0;
    std::uint8_t original = 0;
};

enum class EventKind : std::uint8_t { None, Handled, Step, Breakpoint, Fault, Exited, Exec };

struct Event {
    EventKind kind = EventKind::None;
    pid_t tid = 0;
    int signal = 0;
    std::uint64_t address = 0;
};

// The kernel's internal "restart this system call" results. They are visible only
// to a debugger, while a thread is stopped inside an interrupted call.
[[nodiscard]] bool awaits_syscall_restart(const user_regs_struct& regs) noexcept {
    const auto result = static_cast<std::int64_t>(regs.rax);
    return static_cast<std::int64_t>(regs.orig_rax) >= 0 &&
           (result == -512 || result == -513 || result == -514 || result == -516);
}

[[nodiscard]] RegisterSet to_register_set(const user_regs_struct& regs) noexcept {
    RegisterSet out;
    out.gpr = {regs.rax, regs.rcx, regs.rdx, regs.rbx, regs.rsp, regs.rbp, regs.rsi, regs.rdi,
               regs.r8,  regs.r9,  regs.r10, regs.r11, regs.r12, regs.r13, regs.r14, regs.r15};
    out.rip = regs.rip;
    out.rflags = regs.eflags;
    out.fs_base = regs.fs_base;
    out.gs_base = regs.gs_base;
    if (awaits_syscall_restart(regs)) {
        // The call will run again, so show the thread in front of it.
        out.set(RegisterId::RAX, regs.orig_rax);
        out.rip -= 2;
    }
    return out;
}

class LinuxBackend final : public IDebugBackend, private CodePatcher {
public:
    LinuxBackend() = default;
    ~LinuxBackend() override { terminate(); }
    LinuxBackend(const LinuxBackend&) = delete;
    LinuxBackend& operator=(const LinuxBackend&) = delete;

    bool launch(const std::string& exe_path, const std::vector<std::string>& args,
                std::string& err) override;
    bool step_instruction(StepSnapshot& out, std::string& err) override;
    bool step_only(std::string& err) override;
    StopReason run_until_address(const RunRequest& req, StepSnapshot& out,
                                 std::string& err) override;
    bool read_memory(std::uint64_t addr, std::span<std::uint8_t> buffer) const override;

    std::pair<std::uint64_t, std::uint64_t> user_code_range() const override { return code_range_; }
    std::optional<RegisterSet> registers() override {
        return pid_ != 0 ? read_registers(pid_) : std::nullopt;
    }
    std::uint32_t main_thread_id() const override { return static_cast<std::uint32_t>(pid_); }
    const StopInfo& last_stop() const override { return last_stop_; }
    bool is_running() const override { return pid_ != 0; }
    void terminate() override;

private:
    std::optional<std::uint8_t> read_code_byte(std::uint64_t addr) override;
    bool write_code_byte(std::uint64_t addr, std::uint8_t value) override;

    [[nodiscard]] Thread* find(pid_t tid) noexcept;
    void resume(Thread& thread, __ptrace_request request);
    void resume_stopped(pid_t except = 0);
    void stop_all();
    [[nodiscard]] bool any_thread_running();

    [[nodiscard]] Event poll_event();
    [[nodiscard]] Event wait_event(Clock::duration budget);
    [[nodiscard]] Event classify(pid_t tid, int status);
    [[nodiscard]] Event classify_trap(Thread& thread);
    [[nodiscard]] Event on_exit(pid_t tid, int status);
    void on_clone(pid_t tid);
    void on_fork(pid_t child);
    void release_forked_child(const ForkedChild& child);

    [[nodiscard]] bool step_thread(pid_t tid, std::string& err);
    void step_over_breakpoint(pid_t tid, TempBreakpoint& breakpoint);
    [[nodiscard]] StopReason run_native(const RunRequest& req, std::string& err);
    [[nodiscard]] StopReason run_loop(const RunRequest& req, TempBreakpoint& breakpoint,
                                      std::string& err);

    [[nodiscard]] StopReason report(StopReason reason, std::string& err, std::string message);
    [[nodiscard]] StopReason report_fault(const Event& fault, std::string& err);
    [[nodiscard]] StopReason report_exit(std::string& err);
    [[nodiscard]] StopReason report_exec(std::string& err);

    [[nodiscard]] bool start_child(const std::string& exe_path,
                                   const std::vector<std::string>& args, std::string& err);
    [[nodiscard]] bool load_image_info(std::string& err);
    [[nodiscard]] std::optional<user_regs_struct> raw_registers(pid_t tid) const;
    [[nodiscard]] std::optional<RegisterSet> read_registers(pid_t tid);
    [[nodiscard]] std::uint64_t rewind_to_breakpoint(pid_t tid);
    void begin_snapshot(StepSnapshot& out, pid_t tid);
    void hide_trap_flag(const InstructionInfo& info, StepSnapshot& out);
    [[nodiscard]] std::size_t read_some(std::uint64_t addr, std::span<std::uint8_t> buffer) const;

    pid_t pid_ = 0;  // also the main thread's id; 0 = no target
    std::vector<Thread> threads_;
    std::vector<Event> pending_faults_;        // seen while stopping for another reason
    std::vector<pid_t> unclaimed_;             // stopped before their parent's event arrived
    std::vector<ForkedChild> forked_;          // waiting for their first stop
    UniqueFd memory_;                          // /proc/<pid>/mem
    TempBreakpoint* breakpoint_ = nullptr;     // set only during a native run
    std::uint64_t last_breakpoint_addr_ = 0;
    bool lifted_for_vfork_ = false;
    std::optional<RegisterSet> main_registers_;  // cached until the main thread resumes
    std::pair<std::uint64_t, std::uint64_t> code_range_{};
    std::uint64_t entry_ = 0;
    std::uint64_t steps_ = 0;
    StopInfo last_stop_{};
    InstructionProbe probe_;
};

// ---------------------------------------------------------------------------
// Threads
// ---------------------------------------------------------------------------

Thread* LinuxBackend::find(pid_t tid) noexcept {
    const auto it = std::ranges::find(threads_, tid, &Thread::tid);
    return it == threads_.end() ? nullptr : &*it;
}

void LinuxBackend::resume(Thread& thread, __ptrace_request request) {
    if (!thread.stopped || thread.zombie) {
        return;
    }
    if (thread.tid == pid_) {
        main_registers_.reset();
    }
    thread.stopped = false;
    thread.stepped = false;
    thread.entered_handler = false;
    const int signal = std::exchange(thread.signal, 0);
    // This fails only if the thread was just killed. Its exit event is on the way.
    (void)::ptrace(request, thread.tid, nullptr, as_pointer(signal));
}

void LinuxBackend::resume_stopped(pid_t except) {
    for (Thread& thread : threads_) {
        if (thread.tid != except) {
            resume(thread, PTRACE_CONT);
        }
    }
}

[[nodiscard]] bool thread_is_dead(pid_t pid, pid_t tid) {
    std::ifstream file("/proc/" + std::to_string(pid) + "/task/" + std::to_string(tid) + "/stat");
    std::string stat;
    std::getline(file, stat);
    const auto name_end = stat.rfind(") ");
    return name_end == std::string::npos || stat[name_end + 2] == 'Z' || stat[name_end + 2] == 'X';
}

bool LinuxBackend::any_thread_running() {
    return std::ranges::any_of(threads_, [](const Thread& t) { return !t.stopped && !t.zombie; });
}

// Afterwards every thread is stopped, or the target is gone.
void LinuxBackend::stop_all() {
    for (const Thread& thread : threads_) {
        if (!thread.stopped && !thread.zombie) {
            (void)::ptrace(PTRACE_INTERRUPT, thread.tid, nullptr, nullptr);
        }
    }
    while (pid_ != 0 && any_thread_running()) {
        const Event event = wait_event(kWaitSlice);
        switch (event.kind) {
            case EventKind::Breakpoint:
                // It runs the original instruction, or hits again, after the next resume.
                (void)rewind_to_breakpoint(event.tid);
                break;
            case EventKind::Fault:
                pending_faults_.push_back(event);
                break;
            case EventKind::None:
                // A main thread that called pthread_exit never stops again.
                for (Thread& thread : threads_) {
                    if (!thread.stopped && !thread.zombie) {
                        thread.zombie = thread_is_dead(pid_, thread.tid);
                    }
                }
                break;
            default:
                break;
        }
    }
}

// ---------------------------------------------------------------------------
// Events
// ---------------------------------------------------------------------------

Event LinuxBackend::poll_event() {
    int status = 0;
    // __WNOTHREAD: only children of this thread, never those of the rest of Tashdeb.
    const pid_t tid = ::waitpid(-1, &status, __WALL | __WNOTHREAD | WNOHANG);
    if (tid > 0) {
        return classify(tid, status);
    }
    if (tid < 0 && errno == ECHILD && pid_ != 0) {
        return on_exit(pid_, 0);
    }
    return {};
}

Event LinuxBackend::wait_event(Clock::duration budget) {
    const auto start = Clock::now();
    auto nap = 50us;
    for (;;) {
        const Event event = poll_event();
        if (event.kind != EventKind::None) {
            return event;
        }
        const auto elapsed = Clock::now() - start;
        if (elapsed >= budget) {
            return {};
        }
        if (elapsed < kSpinTime) {
            ::sched_yield();
        } else {
            std::this_thread::sleep_for(nap);
            nap = std::min(nap * 2, std::chrono::microseconds(1ms));
        }
    }
}

Event LinuxBackend::classify(pid_t tid, int status) {
    if (WIFEXITED(status) || WIFSIGNALED(status)) {
        return on_exit(tid, status);
    }
    const Event handled{EventKind::Handled, tid};
    const auto forked = std::ranges::find(forked_, tid, &ForkedChild::pid);
    if (forked != forked_.end()) {
        release_forked_child(*forked);
        forked_.erase(forked);
        return handled;
    }
    Thread* thread = find(tid);
    if (thread == nullptr) {
        unclaimed_.push_back(tid);
        return handled;
    }
    thread->stopped = true;

    unsigned long message = 0;
    switch (status >> 16) {
        case 0:
            break;
        case PTRACE_EVENT_CLONE:
            (void)::ptrace(PTRACE_GETEVENTMSG, tid, nullptr, &message);
            on_clone(static_cast<pid_t>(message));
            return handled;
        case PTRACE_EVENT_VFORK:
            // The child borrows this memory until it execs, so the 0xCC has to go.
            if (breakpoint_ != nullptr && breakpoint_->inserted()) {
                lifted_for_vfork_ = breakpoint_->remove();
            }
            [[fallthrough]];
        case PTRACE_EVENT_FORK:
            (void)::ptrace(PTRACE_GETEVENTMSG, tid, nullptr, &message);
            on_fork(static_cast<pid_t>(message));
            return handled;
        case PTRACE_EVENT_VFORK_DONE:
            if (std::exchange(lifted_for_vfork_, false) && breakpoint_ != nullptr) {
                (void)breakpoint_->insert();
            }
            return handled;
        case PTRACE_EVENT_EXEC:
            // A new program: all other threads and the old memory are gone.
            if (breakpoint_ != nullptr) {
                breakpoint_->discard();
            }
            lifted_for_vfork_ = false;
            pending_faults_.clear();
            threads_.assign(1, Thread{pid_, true});
            main_registers_.reset();
            return {EventKind::Exec, pid_};
        default:  // PTRACE_EVENT_STOP
            return handled;
    }

    const int signal = WSTOPSIG(status);
    if (signal == SIGTRAP) {
        return classify_trap(*thread);
    }
    thread->signal = signal;
    switch (signal) {
        case SIGSEGV:
        case SIGBUS:
        case SIGILL:
        case SIGFPE:
        case SIGABRT:
        case SIGSYS: {
            siginfo_t info{};
            (void)::ptrace(PTRACE_GETSIGINFO, tid, nullptr, &info);
            const bool has_address = signal != SIGABRT && info.si_code > 0;
            return {EventKind::Fault, tid, signal,
                    has_address ? reinterpret_cast<std::uintptr_t>(info.si_addr) : 0};
        }
        default:
            return handled;  // an ordinary signal, passed on at the next resume
    }
}

Event LinuxBackend::classify_trap(Thread& thread) {
    siginfo_t info{};
    (void)::ptrace(PTRACE_GETSIGINFO, thread.tid, nullptr, &info);
    const auto step_done = [&]() -> Event {
        thread.stepped = true;
        return {EventKind::Step, thread.tid};
    };
    switch (info.si_code) {
        case SI_KERNEL: {  // an int3 instruction
            const auto regs = raw_registers(thread.tid);
            const std::uint64_t addr = regs ? regs->rip - 1 : 0;
            if (addr == last_breakpoint_addr_) {
                if (breakpoint_ != nullptr && breakpoint_->inserted()) {
                    return {EventKind::Breakpoint, thread.tid};
                }
                if (read_code_byte(addr) != TempBreakpoint::kInt3) {
                    // Ours, but removed while this hit was on its way to us.
                    (void)rewind_to_breakpoint(thread.tid);
                    return {EventKind::Handled, thread.tid};
                }
            }
            return {EventKind::Fault, thread.tid, SIGTRAP, addr};  // the program's own int3
        }
        case SIGTRAP:  // the kernel's code for "stopped at the start of a signal handler"
            thread.entered_handler = true;
            return step_done();
        case TRAP_BRKPT: {  // stepped to the end of a system call
            const auto regs = raw_registers(thread.tid);
            if (regs && awaits_syscall_restart(*regs)) {
                return {EventKind::Handled, thread.tid};  // interrupted, not finished
            }
            return step_done();
        }
        case TRAP_TRACE:
        case TRAP_HWBKPT:
            return step_done();
        default:  // sent by kill() or raise()
            thread.signal = SIGTRAP;
            return {EventKind::Fault, thread.tid, SIGTRAP, 0};
    }
}

Event LinuxBackend::on_exit(pid_t tid, int status) {
    if (tid != pid_) {
        std::erase_if(threads_, [tid](const Thread& t) { return t.tid == tid; });
        std::erase_if(pending_faults_, [tid](const Event& e) { return e.tid == tid; });
        std::erase_if(forked_, [tid](const ForkedChild& c) { return c.pid == tid; });
        std::erase(unclaimed_, tid);
        return {EventKind::Handled, tid};
    }
    // The main thread's status arrives last, so the whole process is gone.
    last_stop_ = {StopReason::TargetExited, static_cast<std::uint32_t>(pid_),
                  WIFSIGNALED(status) ? 128 + WTERMSIG(status) : WEXITSTATUS(status), 0};
    if (breakpoint_ != nullptr) {
        breakpoint_->discard();
    }
    for (const ForkedChild& child : forked_) {
        // Its first stop is still coming. Killing it is wrong, so wait and let it go.
        int child_status = 0;
        if (::waitpid(child.pid, &child_status, __WALL) == child.pid && WIFSTOPPED(child_status)) {
            release_forked_child(child);
        }
    }
    for (const pid_t other : unclaimed_) {
        (void)::ptrace(PTRACE_DETACH, other, nullptr, nullptr);
    }
    forked_.clear();
    unclaimed_.clear();
    threads_.clear();
    pending_faults_.clear();
    main_registers_.reset();
    memory_.reset();
    lifted_for_vfork_ = false;
    pid_ = 0;
    return {EventKind::Exited, tid};
}

void LinuxBackend::on_clone(pid_t tid) {
    // The new thread is attached automatically. Its first stop may come before or
    // after its parent's event.
    const bool already_stopped = std::erase(unclaimed_, tid) != 0;
    threads_.push_back(Thread{tid, already_stopped});
}

void LinuxBackend::on_fork(pid_t child_pid) {
    ForkedChild child{child_pid};
    if (breakpoint_ != nullptr && breakpoint_->inserted()) {
        child = {child_pid, true, breakpoint_->address(), breakpoint_->original()};
    }
    if (std::erase(unclaimed_, child_pid) != 0) {
        release_forked_child(child);
    } else {
        forked_.push_back(child);
    }
}

// Forked processes are not debugged. They run on without our breakpoint.
void LinuxBackend::release_forked_child(const ForkedChild& child) {
    if (child.has_breakpoint) {
        const std::uint64_t aligned = child.addr & ~std::uint64_t{7};
        errno = 0;
        long word = ::ptrace(PTRACE_PEEKTEXT, child.pid, as_pointer(aligned), nullptr);
        if (errno == 0) {
            std::memcpy(reinterpret_cast<std::uint8_t*>(&word) + (child.addr - aligned),
                        &child.original, 1);
            (void)::ptrace(PTRACE_POKETEXT, child.pid, as_pointer(aligned), as_pointer(word));
        }
    }
    (void)::ptrace(PTRACE_DETACH, child.pid, nullptr, nullptr);
}

// ---------------------------------------------------------------------------
// Memory and registers
// ---------------------------------------------------------------------------

std::size_t LinuxBackend::read_some(std::uint64_t addr, std::span<std::uint8_t> buffer) const {
    if (pid_ == 0 || buffer.empty()) {
        return 0;
    }
    const iovec local{buffer.data(), buffer.size()};
    const iovec remote{as_pointer(addr), buffer.size()};
    const ssize_t count = ::process_vm_readv(pid_, &local, 1, &remote, 1, 0);
    return count > 0 ? static_cast<std::size_t>(count) : 0;
}

bool LinuxBackend::read_memory(std::uint64_t addr, std::span<std::uint8_t> buffer) const {
    return pid_ != 0 && read_some(addr, buffer) == buffer.size();
}

std::optional<std::uint8_t> LinuxBackend::read_code_byte(std::uint64_t addr) {
    std::uint8_t byte = 0;
    if (!read_memory(addr, {&byte, 1})) {
        return std::nullopt;
    }
    return byte;
}

bool LinuxBackend::write_code_byte(std::uint64_t addr, std::uint8_t value) {
    if (pid_ == 0) {
        return false;
    }
    // Unlike PTRACE_POKETEXT this writes one byte and needs no stopped thread.
    if (::pwrite(memory_.get(), &value, 1, static_cast<off_t>(addr)) == 1) {
        return true;
    }
    // Hardened kernels can make /proc/<pid>/mem respect page protection.
    const auto stopped = std::ranges::find(threads_, true, &Thread::stopped);
    if (stopped == threads_.end()) {
        return false;
    }
    const std::uint64_t aligned = addr & ~std::uint64_t{7};
    errno = 0;
    long word = ::ptrace(PTRACE_PEEKTEXT, stopped->tid, as_pointer(aligned), nullptr);
    if (errno != 0) {
        return false;
    }
    std::memcpy(reinterpret_cast<std::uint8_t*>(&word) + (addr - aligned), &value, 1);
    return ::ptrace(PTRACE_POKETEXT, stopped->tid, as_pointer(aligned), as_pointer(word)) == 0;
}

std::optional<user_regs_struct> LinuxBackend::raw_registers(pid_t tid) const {
    user_regs_struct regs{};
    if (::ptrace(PTRACE_GETREGS, tid, nullptr, &regs) != 0) {
        return std::nullopt;
    }
    return regs;
}

std::optional<RegisterSet> LinuxBackend::read_registers(pid_t tid) {
    if (tid == pid_ && main_registers_) {
        return main_registers_;
    }
    const auto raw = raw_registers(tid);
    if (!raw) {
        return std::nullopt;
    }
    const RegisterSet regs = to_register_set(*raw);
    if (tid == pid_) {
        main_registers_ = regs;
    }
    return regs;
}

// Moves RIP from behind the 0xCC back onto it. Returns the thread's RSP.
std::uint64_t LinuxBackend::rewind_to_breakpoint(pid_t tid) {
    if (tid == pid_) {
        main_registers_.reset();
    }
    (void)::ptrace(PTRACE_POKEUSER, tid, as_pointer(offsetof(user_regs_struct, rip)),
                   as_pointer(last_breakpoint_addr_));
    const auto regs = raw_registers(tid);
    return regs ? regs->rsp : 0;
}

void LinuxBackend::begin_snapshot(StepSnapshot& out, pid_t tid) {
    out = StepSnapshot{};
    out.step_index = steps_;
    out.thread_id = static_cast<std::uint32_t>(tid);
    out.prev_regs = read_registers(tid).value_or(RegisterSet{});
    out.curr_regs = out.prev_regs;
    const std::size_t count = read_some(out.prev_regs.rip, out.instruction_bytes);
    out.instruction_len =
        probe_.inspect(std::span(out.instruction_bytes).first(count)).length;
}

// Single-stepping sets the CPU's trap flag. The kernel hides it in RFLAGS, but
// PUSHF and SYSCALL copy the flags where the program can see them.
void LinuxBackend::hide_trap_flag(const InstructionInfo& info, StepSnapshot& out) {
    if (info.pushes_flags) {
        const std::uint64_t addr = out.curr_regs.get(RegisterId::RSP) + 1;
        std::uint8_t byte = 0;
        if (read_memory(addr, {&byte, 1}) && (byte & 1U) != 0) {
            byte = static_cast<std::uint8_t>(byte & 0xFEU);
            (void)write_code_byte(addr, byte);
        }
    }
    const std::uint64_t r11 = out.curr_regs.get(RegisterId::R11);
    if (info.is_syscall && (r11 & kTrapFlag) != 0) {
        const std::uint64_t clean = r11 & ~kTrapFlag;
        if (::ptrace(PTRACE_POKEUSER, pid_, as_pointer(offsetof(user_regs_struct, r11)),
                     as_pointer(clean)) == 0) {
            out.curr_regs.set(RegisterId::R11, clean);
            main_registers_ = out.curr_regs;
        }
    }
}

// ---------------------------------------------------------------------------
// Stop reports
// ---------------------------------------------------------------------------

StopReason LinuxBackend::report(StopReason reason, std::string& err, std::string message) {
    last_stop_ = {reason, static_cast<std::uint32_t>(pid_), 0, 0};
    err = std::move(message);
    return reason;
}

StopReason LinuxBackend::report_fault(const Event& fault, std::string& err) {
    last_stop_ = {StopReason::Exception, static_cast<std::uint32_t>(fault.tid), fault.signal,
                  fault.address};
    std::ostringstream text;
    if (fault.signal == SIGTRAP) {
        text << "int3 in the program";
    } else {
        text << signal_name(fault.signal);
    }
    text << " (signal " << fault.signal << ") at 0x" << std::hex << fault.address;
    err = text.str();
    return StopReason::Exception;
}

StopReason LinuxBackend::report_exit(std::string& err) {
    err = "the program ended with code " + std::to_string(last_stop_.code);
    return StopReason::TargetExited;
}

StopReason LinuxBackend::report_exec(std::string& err) {
    std::string ignored;
    (void)load_image_info(ignored);
    (void)report(StopReason::Exception, err, "the program replaced itself with another one");
    last_stop_.code = SIGTRAP;
    return StopReason::Exception;
}

// ---------------------------------------------------------------------------
// Stepping
// ---------------------------------------------------------------------------

// Steps one thread while the others stay frozen. If the instruction is a system
// call that does not return soon, it may be waiting for another thread, so the
// others run until it does.
bool LinuxBackend::step_thread(pid_t tid, std::string& err) {
    bool others_running = false;
    const auto start_others = [&] {
        others_running = true;
        resume_stopped(tid);
    };
    if (Thread* thread = find(tid); thread != nullptr && !thread->zombie) {
        resume(*thread, PTRACE_SINGLESTEP);
    } else {
        start_others();
    }

    for (;;) {
        const Event event = wait_event(kWaitSlice);
        switch (event.kind) {
            case EventKind::None:
                if (!others_running) {
                    start_others();
                }
                break;
            case EventKind::Handled:
                if (Thread* thread = find(tid)) {
                    resume(*thread, PTRACE_SINGLESTEP);
                }
                if (others_running) {
                    resume_stopped(tid);
                }
                break;
            case EventKind::Step:
                if (event.tid == tid) {
                    if (others_running) {
                        stop_all();
                    }
                    if (pid_ == 0) {
                        (void)report_exit(err);
                        return false;
                    }
                    return true;
                }
                resume_stopped(tid);
                break;
            case EventKind::Breakpoint:
                break;  // none is ever inserted here
            case EventKind::Fault:
                stop_all();
                if (pid_ == 0) {
                    (void)report_exit(err);
                } else {
                    (void)report_fault(event, err);
                }
                return false;
            case EventKind::Exited:
                (void)report_exit(err);
                return false;
            case EventKind::Exec:
                (void)report_exec(err);
                return false;
        }
        if (others_running && pause_requested()) {
            stop_all();
            if (pid_ == 0) {
                (void)report_exit(err);
                return false;
            }
            if (const Thread* thread = find(tid); thread != nullptr && thread->stepped) {
                return true;
            }
            (void)report(StopReason::Paused, err, "paused inside a system call");
            return false;
        }
    }
}

bool LinuxBackend::step_only(std::string& err) {
    if (pid_ == 0) {
        (void)report(StopReason::Error, err, "no program is running");
        return false;
    }
    if (!pending_faults_.empty()) {
        const Event fault = pending_faults_.back();
        pending_faults_.pop_back();
        (void)report_fault(fault, err);
        return false;
    }
    if (!step_thread(pid_, err)) {
        return false;
    }
    ++steps_;
    return true;
}

bool LinuxBackend::step_instruction(StepSnapshot& out, std::string& err) {
    begin_snapshot(out, pid_);
    if (!step_only(err)) {
        return false;
    }
    const auto regs = read_registers(pid_);
    if (!regs) {
        (void)report(StopReason::Error, err, "cannot read the registers of the program");
        return false;
    }
    out.curr_regs = *regs;
    if (const Thread* thread = find(pid_); thread != nullptr && thread->entered_handler) {
        // A signal arrived. The instruction has not run and will be stepped later.
        out.instruction_bytes = {};
        out.instruction_len = 0;
        return true;
    }
    hide_trap_flag(probe_.inspect(std::span(out.instruction_bytes).first(out.instruction_len)), out);
    return true;
}

// ---------------------------------------------------------------------------
// Native runs
// ---------------------------------------------------------------------------

// Lets one thread past the breakpoint while all others are stopped.
void LinuxBackend::step_over_breakpoint(pid_t tid, TempBreakpoint& breakpoint) {
    stop_all();
    Thread* thread = pid_ != 0 ? find(tid) : nullptr;
    if (thread != nullptr && breakpoint.remove()) {
        resume(*thread, PTRACE_SINGLESTEP);
        const auto deadline = Clock::now() + kWaitSlice;
        // A thread still running at the deadline is blocked inside a system call. It
        // is past the breakpoint, and its step ends in run_loop().
        while (pid_ != 0 && Clock::now() < deadline) {
            const Event event = wait_event(1ms);
            if (event.kind == EventKind::Fault) {
                pending_faults_.push_back(event);
            }
            thread = find(tid);
            if (thread == nullptr || thread->stepped || event.kind == EventKind::Fault ||
                event.kind == EventKind::Exec) {
                break;
            }
            resume(*thread, PTRACE_SINGLESTEP);
        }
    }
    if (pid_ != 0) {
        (void)breakpoint.insert();
        if (pending_faults_.empty()) {
            resume_stopped();
        }
    }
}

StopReason LinuxBackend::run_loop(const RunRequest& req, TempBreakpoint& breakpoint,
                                  std::string& err) {
    const auto wanted = static_cast<pid_t>(req.thread_id);
    for (;;) {
        if (pid_ == 0) {
            return report_exit(err);
        }
        if (!pending_faults_.empty()) {
            stop_all();
            if (pid_ == 0) {
                return report_exit(err);
            }
            const Event fault = pending_faults_.back();
            pending_faults_.pop_back();
            return report_fault(fault, err);
        }
        if (pause_requested()) {
            stop_all();
            return pid_ == 0 ? report_exit(err) : report(StopReason::Paused, err, "paused");
        }
        const Event event = wait_event(kWaitSlice);
        switch (event.kind) {
            case EventKind::None:
                break;
            case EventKind::Handled:
            case EventKind::Step:
                resume_stopped();
                break;
            case EventKind::Breakpoint: {
                const std::uint64_t rsp = rewind_to_breakpoint(event.tid);
                if (event.tid == wanted && rsp >= req.min_rsp) {
                    stop_all();
                    if (pid_ == 0) {
                        return report_exit(err);
                    }
                    last_stop_ = {StopReason::BreakpointHit, req.thread_id, 0, req.break_addr};
                    return StopReason::BreakpointHit;
                }
                step_over_breakpoint(event.tid, breakpoint);
                break;
            }
            case EventKind::Fault:
                pending_faults_.push_back(event);
                break;
            case EventKind::Exited:
                return report_exit(err);
            case EventKind::Exec:
                return report_exec(err);
        }
    }
}

StopReason LinuxBackend::run_native(const RunRequest& req, std::string& err) {
    if (!pending_faults_.empty()) {
        const Event fault = pending_faults_.back();
        pending_faults_.pop_back();
        return report_fault(fault, err);
    }
    TempBreakpoint breakpoint(*this, req.break_addr);
    last_breakpoint_addr_ = req.break_addr;
    if (!req.to_end && !breakpoint.insert()) {
        return report(StopReason::Error, err, "cannot place a breakpoint at this address");
    }
    breakpoint_ = &breakpoint;
    resume_stopped();
    const StopReason reason = run_loop(req, breakpoint, err);
    breakpoint_ = nullptr;
    lifted_for_vfork_ = false;
    if (pid_ != 0 && !breakpoint.remove()) {
        // Either the target was killed this very moment, or memory is truly damaged.
        while (wait_event(100ms).kind == EventKind::Handled) {
        }
        breakpoint.discard();
        return pid_ == 0 ? report_exit(err)
                         : report(StopReason::Error, err, "cannot remove the breakpoint");
    }
    return reason;
}

StopReason LinuxBackend::run_until_address(const RunRequest& request, StepSnapshot& out,
                                           std::string& err) {
    if (pid_ == 0) {
        return report(StopReason::Error, err, "no program is running");
    }
    RunRequest req = request;
    if (req.thread_id == 0) {
        req.thread_id = static_cast<std::uint32_t>(pid_);
    }
    const auto tid = static_cast<pid_t>(req.thread_id);
    if (find(tid) == nullptr) {
        return report(StopReason::Error, err, "no such thread");
    }
    begin_snapshot(out, tid);

    const auto finish = [&](StopReason reason) {
        if (pid_ != 0) {
            out.curr_regs = read_registers(tid).value_or(out.prev_regs);
            ++steps_;
        }
        return reason;
    };
    if (!req.to_end && pending_faults_.empty() && out.prev_regs.rip == req.break_addr) {
        if (!step_thread(tid, err)) {
            return finish(last_stop_.reason);
        }
        const auto regs = read_registers(tid);
        if (regs && regs->rip == req.break_addr && regs->get(RegisterId::RSP) >= req.min_rsp) {
            last_stop_ = {StopReason::BreakpointHit, req.thread_id, 0, req.break_addr};
            return finish(StopReason::BreakpointHit);
        }
    }
    return finish(run_native(req, err));
}

// ---------------------------------------------------------------------------
// Launch and exit
// ---------------------------------------------------------------------------

bool LinuxBackend::start_child(const std::string& exe_path, const std::vector<std::string>& args,
                               std::string& err) {
    Pipe go;      // the child waits here until it is attached
    Pipe failed;  // carries errno if exec fails
    if (!go.open() || !failed.open()) {
        err = errno_text("cannot start a process", errno);
        return false;
    }
    // Prepared before fork(): the child may only make async-signal-safe calls.
    std::vector<std::string> storage{exe_path};
    storage.insert(storage.end(), args.begin(), args.end());
    std::vector<char*> argv;
    for (std::string& arg : storage) {
        argv.push_back(arg.data());
    }
    argv.push_back(nullptr);

    const pid_t child = ::fork();
    if (child < 0) {
        err = errno_text("cannot start a process", errno);
        return false;
    }
    if (child == 0) {
        ::close(go.write_end.get());
        char byte = 0;
        if (::read(go.read_end.get(), &byte, 1) != 1) {
            ::_exit(127);
        }
        // Same addresses in every run, so recorded addresses stay valid.
        (void)::personality(ADDR_NO_RANDOMIZE);
        sigset_t none;
        ::sigemptyset(&none);
        ::sigprocmask(SIG_SETMASK, &none, nullptr);
        ::execv(argv[0], argv.data());
        const int error = errno;
        (void)!::write(failed.write_end.get(), &error, sizeof(error));
        ::_exit(127);
    }

    failed.write_end.reset();
    constexpr long kOptions = PTRACE_O_EXITKILL | PTRACE_O_TRACECLONE | PTRACE_O_TRACEFORK |
                              PTRACE_O_TRACEVFORK | PTRACE_O_TRACEVFORKDONE | PTRACE_O_TRACEEXEC;
    if (::ptrace(PTRACE_SEIZE, child, nullptr, as_pointer(kOptions)) != 0) {
        err = errno_text("cannot attach to the new process (see /proc/sys/kernel/yama/ptrace_scope)",
                         errno);
        ::kill(child, SIGKILL);
        (void)::waitpid(child, nullptr, 0);
        return false;
    }
    pid_ = child;
    threads_.assign(1, Thread{child});
    (void)!::write(go.write_end.get(), "g", 1);

    for (;;) {
        const Event event = wait_event(kWaitSlice);
        if (event.kind == EventKind::Exec) {
            return true;
        }
        if (event.kind == EventKind::Exited) {
            int error = 0;
            err = ::read(failed.read_end.get(), &error, sizeof(error)) == sizeof(error)
                      ? launch_error_text(exe_path, error)
                      : "the new process ended before the program started";
            return false;
        }
        if (pause_requested()) {
            err = "launch cancelled";
            return false;
        }
        resume_stopped();
    }
}

// Finds the entry point and the program's own code, wherever a PIE was loaded.
bool LinuxBackend::load_image_info(std::string& err) {
    const std::string proc = "/proc/" + std::to_string(pid_);
    memory_.reset(::open((proc + "/mem").c_str(), O_RDWR | O_CLOEXEC));
    entry_ = 0;
    code_range_ = {};

    std::ifstream auxv(proc + "/auxv", std::ios::binary);
    Elf64_auxv_t item{};
    while (auxv.read(reinterpret_cast<char*>(&item), sizeof(item)) && item.a_type != AT_NULL) {
        if (item.a_type == AT_ENTRY) {
            entry_ = item.a_un.a_val;
        }
    }
    const auto regs = raw_registers(pid_);
    if (entry_ == 0 || !regs || regs->cs != 0x33) {
        err = "not a native x86_64 program";
        return false;
    }

    struct Mapping {
        std::uint64_t first = 0;
        std::uint64_t last = 0;
        std::string file;  // device and inode
    };
    std::vector<Mapping> executable;
    std::string image;
    std::ifstream maps(proc + "/maps");
    for (std::string line; std::getline(maps, line);) {
        std::istringstream fields(line);
        std::string range, access, offset, device, inode;
        fields >> range >> access >> offset >> device >> inode;
        const auto dash = range.find('-');
        if (dash == std::string::npos || access.find('x') == std::string::npos) {
            continue;
        }
        Mapping mapping;
        const char* const text = range.data();
        (void)std::from_chars(text, text + dash, mapping.first, 16);
        (void)std::from_chars(text + dash + 1, text + range.size(), mapping.last, 16);
        mapping.file = device + " " + inode;
        if (entry_ >= mapping.first && entry_ < mapping.last) {
            image = mapping.file;
        }
        executable.push_back(std::move(mapping));
    }
    for (const Mapping& mapping : executable) {
        if (mapping.file == image) {
            code_range_.first = code_range_.first == 0 ? mapping.first
                                                       : std::min(code_range_.first, mapping.first);
            code_range_.second = std::max(code_range_.second, mapping.last);
        }
    }
    return true;
}

bool LinuxBackend::launch(const std::string& exe_path, const std::vector<std::string>& args,
                          std::string& err) {
    terminate();
    steps_ = 0;
    err.clear();
    bool ok = start_child(exe_path, args, err) && load_image_info(err);
    if (ok) {
        RunRequest to_entry;
        to_entry.break_addr = entry_;
        to_entry.thread_id = static_cast<std::uint32_t>(pid_);
        const StopReason reason = run_native(to_entry, err);
        ok = reason == StopReason::BreakpointHit;
        if (!ok) {
            if (reason == StopReason::TargetExited && last_stop_.code == 127) {
                // The program loader has written the name to the terminal.
                err = "a library that it needs is missing or does not fit";
            }
            err = "the program stopped before its entry point: " + err;
        }
    }
    if (!ok) {
        terminate();
        last_stop_ = {StopReason::Error, 0, 0, 0};
    }
    return ok;
}

void LinuxBackend::terminate() {
    if (pid_ == 0) {
        return;
    }
    ::kill(pid_, SIGKILL);
    while (pid_ != 0) {
        (void)wait_event(kWaitSlice);
    }
}

}  // namespace

std::unique_ptr<IDebugBackend> create_native_backend() {
    return std::make_unique<LinuxBackend>();
}

}  // namespace tashdeb
