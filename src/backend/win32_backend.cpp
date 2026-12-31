// Windows implementation of IDebugBackend: the Win32 debug API and the trap flag.
//
// While a debug event is open (received but not continued) Windows keeps the whole
// process frozen. To pause a running target there is no event, so its threads are
// suspended instead. That avoids DebugBreakProcess, which injects a thread and can
// hang when the target holds the loader lock.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "backend/debug_backend.hpp"
#include "backend/instruction_info.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <sstream>
#include <utility>

namespace tashdeb {
namespace {

using Clock = std::chrono::steady_clock;

// How long a wait lasts before the pause flag is checked again.
constexpr DWORD kWaitSliceMs = 10;
constexpr DWORD kTrapFlagBit = 0x100;

class UniqueHandle {
public:
    UniqueHandle() = default;
    explicit UniqueHandle(HANDLE handle) noexcept : handle_(handle) {}
    ~UniqueHandle() { reset(); }
    UniqueHandle(const UniqueHandle&) = delete;
    UniqueHandle& operator=(const UniqueHandle&) = delete;

    void reset(HANDLE handle = nullptr) noexcept {
        if (handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE) {
            ::CloseHandle(handle_);
        }
        handle_ = handle;
    }
    [[nodiscard]] HANDLE get() const noexcept { return handle_; }

private:
    HANDLE handle_ = nullptr;
};

[[nodiscard]] std::uint64_t to_address(const void* pointer) noexcept {
    return reinterpret_cast<std::uintptr_t>(pointer);
}

[[nodiscard]] void* to_pointer(std::uint64_t address) noexcept {
    return reinterpret_cast<void*>(static_cast<std::uintptr_t>(address));
}

// What the system says about an error, in its own language, as UTF-8.
[[nodiscard]] std::string system_text(DWORD error) {
    std::array<wchar_t, 512> wide{};
    DWORD length = ::FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                                    nullptr, error, 0, wide.data(),
                                    static_cast<DWORD>(wide.size()), nullptr);
    while (length > 0 && (wide[length - 1] == L'\n' || wide[length - 1] == L'\r' ||
                          wide[length - 1] == L' ')) {
        --length;
    }
    std::array<char, 1536> text;
    const int size =
        length == 0 ? 0
                    : ::WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(length),
                                            text.data(), static_cast<int>(text.size()), nullptr,
                                            nullptr);
    return {text.data(), static_cast<std::size_t>(std::max(size, 0))};
}

[[nodiscard]] std::string error_text(const std::string& what, DWORD error) {
    switch (error) {
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND:
        case ERROR_INVALID_DRIVE:
        case ERROR_BAD_PATHNAME:
        case ERROR_DIRECTORY:
        case ERROR_INVALID_NAME: return what + ": there is no such file";
        case ERROR_BAD_NETPATH:
        case ERROR_BAD_NET_NAME:
        case ERROR_NETWORK_UNREACHABLE:
        case ERROR_HOST_UNREACHABLE: return what + ": the network path cannot be reached";
        case ERROR_SHARING_VIOLATION: return what + ": another program is using it";
        case ERROR_ACCESS_DENIED: return what + ": access was denied";
        case ERROR_BAD_EXE_FORMAT:
        case ERROR_EXE_MACHINE_TYPE_MISMATCH:
            return what + ": it is not a program for this system";
        case ERROR_ELEVATION_REQUIRED: return what + ": it needs administrator rights";
        default:
            return what + ": " + system_text(error) + " (error " + std::to_string(error) + ")";
    }
}

[[nodiscard]] std::wstring widen(const std::string& text) {
    const auto convert = [&](UINT code_page, DWORD flags) {
        const int size = static_cast<int>(text.size());
        const int length = ::MultiByteToWideChar(code_page, flags, text.data(), size, nullptr, 0);
        std::wstring wide(static_cast<std::size_t>(std::max(length, 0)), L'\0');
        if (length > 0) {
            ::MultiByteToWideChar(code_page, flags, text.data(), size, wide.data(), length);
        }
        return wide;
    };
    std::wstring wide = convert(CP_UTF8, MB_ERR_INVALID_CHARS);
    return wide.empty() && !text.empty() ? convert(CP_ACP, 0) : wide;
}

// Quotes one argument the way the C runtime of the target takes it apart again.
bool is_console_program(const std::wstring& path) {
    const HANDLE file = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    const UniqueHandle owner(file);
    IMAGE_DOS_HEADER dos{};
    IMAGE_NT_HEADERS64 nt{};
    DWORD size = 0;
    return ::ReadFile(file, &dos, sizeof(dos), &size, nullptr) != FALSE && size == sizeof(dos) &&
           ::SetFilePointer(file, dos.e_lfanew, nullptr, FILE_BEGIN) != INVALID_SET_FILE_POINTER &&
           ::ReadFile(file, &nt, sizeof(nt), &size, nullptr) != FALSE && size == sizeof(nt) &&
           nt.OptionalHeader.Subsystem == IMAGE_SUBSYSTEM_WINDOWS_CUI;
}

void append_argument(std::wstring& command_line, const std::wstring& argument) {
    if (!command_line.empty()) {
        command_line += L' ';
    }
    command_line += L'"';
    std::size_t backslashes = 0;
    for (const wchar_t c : argument) {
        if (c == L'"') {
            command_line.append(backslashes + 1, L'\\');
        }
        backslashes = c == L'\\' ? backslashes + 1 : 0;
        command_line += c;
    }
    command_line.append(backslashes, L'\\');
    command_line += L'"';
}

// Errors of the CPU or the memory. Everything else is ordinary software business,
// such as a C++ throw, and is reported only if the program does not handle it.
[[nodiscard]] bool is_crash(DWORD code) noexcept {
    switch (code) {
        case EXCEPTION_ACCESS_VIOLATION:
        case EXCEPTION_IN_PAGE_ERROR:
        case EXCEPTION_ILLEGAL_INSTRUCTION:
        case EXCEPTION_PRIV_INSTRUCTION:
        case EXCEPTION_INT_DIVIDE_BY_ZERO:
        case EXCEPTION_INT_OVERFLOW:
        case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
        case EXCEPTION_DATATYPE_MISALIGNMENT:
        case EXCEPTION_STACK_OVERFLOW:
        case EXCEPTION_FLT_DIVIDE_BY_ZERO:
        case EXCEPTION_FLT_INVALID_OPERATION:
        case EXCEPTION_FLT_OVERFLOW:
        case EXCEPTION_NONCONTINUABLE_EXCEPTION:
            return true;
        default:
            return false;
    }
}

[[nodiscard]] const char* exception_name(DWORD code) noexcept {
    switch (code) {
        case EXCEPTION_ACCESS_VIOLATION: return "access violation";
        case EXCEPTION_IN_PAGE_ERROR: return "page could not be loaded";
        case EXCEPTION_ILLEGAL_INSTRUCTION: return "illegal instruction";
        case EXCEPTION_PRIV_INSTRUCTION: return "privileged instruction";
        case EXCEPTION_INT_DIVIDE_BY_ZERO: return "integer division by zero";
        case EXCEPTION_INT_OVERFLOW: return "integer overflow";
        case EXCEPTION_STACK_OVERFLOW: return "stack overflow";
        case EXCEPTION_BREAKPOINT: return "int3 in the program";
        case 0xE06D7363: return "unhandled C++ exception";
        case 0xC0000409: return "fail-fast or stack buffer overrun";
        case 0xC0000374: return "heap corruption";
        default: return "exception";
    }
}

struct Thread {
    DWORD id = 0;
    HANDLE handle = nullptr;  // owned by the debug event system, not by us
    std::uint64_t teb = 0;    // the GS base in user mode
    bool suspended = false;   // by us
};

struct OpenEvent {
    DWORD process_id = 0;
    DWORD thread_id = 0;
    DWORD continue_status = DBG_CONTINUE;
};

enum class EventKind : std::uint8_t { None, Handled, Created, Step, Breakpoint, Fault, Exited };

struct Event {
    EventKind kind = EventKind::None;
    DWORD thread_id = 0;
    DWORD code = 0;
    std::uint64_t address = 0;
};

class Win32Backend final : public IDebugBackend, private CodePatcher {
public:
    Win32Backend() = default;
    ~Win32Backend() override { terminate(); }
    Win32Backend(const Win32Backend&) = delete;
    Win32Backend& operator=(const Win32Backend&) = delete;

    bool launch(const std::string& exe_path, const std::vector<std::string>& args,
                std::string& err) override;
    bool step_instruction(StepSnapshot& out, std::string& err) override;
    bool step_only(std::string& err) override;
    StopReason run_until_address(const RunRequest& req, StepSnapshot& out,
                                 std::string& err) override;
    bool read_memory(std::uint64_t addr, std::span<std::uint8_t> buffer) const override;

    std::pair<std::uint64_t, std::uint64_t> user_code_range() const override { return code_range_; }
    std::optional<RegisterSet> registers() override { return read_registers(main_thread_); }
    std::uint32_t main_thread_id() const override { return main_thread_; }
    const StopInfo& last_stop() const override { return last_stop_; }
    bool is_running() const override { return process_.get() != nullptr; }
    void terminate() override;

private:
    std::optional<std::uint8_t> read_code_byte(std::uint64_t addr) override;
    bool write_code_byte(std::uint64_t addr, std::uint8_t value) override;

    [[nodiscard]] Thread* find(DWORD thread_id) noexcept;
    static void set_suspended(Thread& thread, bool suspended);
    // Lets every thread run, or only one of them.
    void resume(DWORD only_thread = 0);
    void continue_event();
    void stop_all();

    [[nodiscard]] Event wait_event(DWORD timeout_ms);
    [[nodiscard]] Event classify(const DEBUG_EVENT& event);
    [[nodiscard]] Event classify_exception(DWORD thread_id, const EXCEPTION_DEBUG_INFO& info);
    [[nodiscard]] Event on_exit(DWORD exit_code);
    void forget_target();

    [[nodiscard]] bool step_thread(DWORD thread_id, std::string& err);
    void step_over_breakpoint(DWORD thread_id, TempBreakpoint& breakpoint);
    [[nodiscard]] StopReason run_native(const RunRequest& req, std::string& err);
    [[nodiscard]] StopReason run_loop(const RunRequest& req, TempBreakpoint& breakpoint,
                                      std::string& err);

    [[nodiscard]] StopReason report(StopReason reason, std::string& err, std::string message);
    [[nodiscard]] StopReason report_fault(const Event& fault, std::string& err);
    [[nodiscard]] StopReason report_exit(std::string& err);

    [[nodiscard]] bool start_process(const std::string& exe_path,
                                     const std::vector<std::string>& args, std::string& err);
    [[nodiscard]] bool load_image_info(std::string& err);
    template <typename T>
    [[nodiscard]] bool read_value(std::uint64_t addr, T& value) const;

    [[nodiscard]] std::optional<CONTEXT> read_context(DWORD thread_id);
    [[nodiscard]] bool write_context(DWORD thread_id, CONTEXT& context);
    void set_trap_flag(DWORD thread_id, bool enabled);
    [[nodiscard]] std::optional<RegisterSet> read_registers(DWORD thread_id);
    [[nodiscard]] std::uint64_t rewind(DWORD thread_id, std::uint64_t breakpoint_addr);
    void begin_snapshot(StepSnapshot& out, DWORD thread_id);
    void hide_trap_flag(const InstructionInfo& info, StepSnapshot& out);
    [[nodiscard]] std::size_t read_some(std::uint64_t addr, std::span<std::uint8_t> buffer) const;

    UniqueHandle process_;  // empty = no target
    DWORD process_id_ = 0;
    DWORD main_thread_ = 0;
    std::vector<Thread> threads_;
    std::optional<OpenEvent> open_event_;
    std::optional<Event> pending_fault_;    // seen while stopping for another reason
    bool hold_new_threads_ = false;         // suspend threads created from now on
    bool loader_break_seen_ = false;
    bool entered_handler_ = false;          // the last step entered the exception dispatcher
    TempBreakpoint* breakpoint_ = nullptr;  // the one that is active, if any
    std::optional<CONTEXT> main_context_;   // cached until the main thread resumes
    std::uint64_t image_base_ = 0;
    std::uint64_t entry_ = 0;
    std::pair<std::uint64_t, std::uint64_t> code_range_{};
    std::uint64_t steps_ = 0;
    StopInfo last_stop_{};
    InstructionProbe probe_;
    // System DLLs have the same address in every process.
    const std::uint64_t exception_dispatcher_ = to_address(reinterpret_cast<const void*>(
        ::GetProcAddress(::GetModuleHandleW(L"ntdll.dll"), "KiUserExceptionDispatcher")));
};

// ---------------------------------------------------------------------------
// Threads
// ---------------------------------------------------------------------------

Thread* Win32Backend::find(DWORD thread_id) noexcept {
    const auto it = std::ranges::find(threads_, thread_id, &Thread::id);
    return it == threads_.end() ? nullptr : &*it;
}

void Win32Backend::set_suspended(Thread& thread, bool suspended) {
    if (thread.suspended == suspended) {
        return;
    }
    if (suspended) {
        // Fails only for a thread that is already exiting.
        thread.suspended = ::SuspendThread(thread.handle) != static_cast<DWORD>(-1);
    } else {
        ::ResumeThread(thread.handle);
        thread.suspended = false;
    }
}

void Win32Backend::continue_event() {
    if (const auto event = std::exchange(open_event_, std::nullopt)) {
        main_context_.reset();
        ::ContinueDebugEvent(event->process_id, event->thread_id, event->continue_status);
    }
}

void Win32Backend::resume(DWORD only_thread) {
    main_context_.reset();
    hold_new_threads_ = only_thread != 0;
    for (Thread& thread : threads_) {
        set_suspended(thread, only_thread != 0 && thread.id != only_thread);
    }
    continue_event();
}

// Afterwards the whole target is frozen, or gone.
void Win32Backend::stop_all() {
    if (open_event_ || !is_running()) {
        return;
    }
    hold_new_threads_ = true;
    for (Thread& thread : threads_) {
        set_suspended(thread, true);
        // SuspendThread returns early. Reading the context waits until it took effect.
        CONTEXT context{};
        context.ContextFlags = CONTEXT_CONTROL;
        ::GetThreadContext(thread.handle, &context);
    }
    main_context_.reset();
    // Events raised before the threads stopped are still in the queue.
    for (;;) {
        const Event event = wait_event(0);
        switch (event.kind) {
            case EventKind::None:
            case EventKind::Exited:
                return;
            case EventKind::Fault:
                pending_fault_ = event;  // its open event keeps the target frozen
                return;
            case EventKind::Breakpoint:
                (void)rewind(event.thread_id, breakpoint_->address());
                break;
            default:
                break;
        }
        continue_event();
    }
}

// ---------------------------------------------------------------------------
// Events
// ---------------------------------------------------------------------------

Event Win32Backend::wait_event(DWORD timeout_ms) {
    DEBUG_EVENT event{};
    if (!::WaitForDebugEvent(&event, timeout_ms)) {
        if (::WaitForSingleObject(process_.get(), 0) == WAIT_OBJECT_0 &&
            !::WaitForDebugEvent(&event, 100)) {
            // Gone without an exit event. Never wait for it forever.
            DWORD exit_code = 0;
            ::GetExitCodeProcess(process_.get(), &exit_code);
            return on_exit(exit_code);
        }
        if (event.dwDebugEventCode == 0) {
            return {};
        }
    }
    open_event_ = OpenEvent{event.dwProcessId, event.dwThreadId, DBG_CONTINUE};
    main_context_.reset();
    return classify(event);
}

Event Win32Backend::classify(const DEBUG_EVENT& event) {
    const Event handled{EventKind::Handled, event.dwThreadId};
    switch (event.dwDebugEventCode) {
        case CREATE_PROCESS_DEBUG_EVENT: {
            const auto& info = event.u.CreateProcessInfo;
            const UniqueHandle file(info.hFile);
            image_base_ = to_address(info.lpBaseOfImage);
            main_thread_ = event.dwThreadId;
            threads_.assign(1, Thread{event.dwThreadId, info.hThread,
                                      to_address(info.lpThreadLocalBase)});
            return {EventKind::Created, event.dwThreadId};
        }
        case CREATE_THREAD_DEBUG_EVENT: {
            const auto& info = event.u.CreateThread;
            Thread thread{event.dwThreadId, info.hThread, to_address(info.lpThreadLocalBase)};
            set_suspended(thread, hold_new_threads_);
            threads_.push_back(thread);
            return handled;
        }
        case EXIT_THREAD_DEBUG_EVENT:
            std::erase_if(threads_, [&](const Thread& t) { return t.id == event.dwThreadId; });
            return handled;
        case EXIT_PROCESS_DEBUG_EVENT:
            return on_exit(event.u.ExitProcess.dwExitCode);
        case LOAD_DLL_DEBUG_EVENT: {
            const UniqueHandle file(event.u.LoadDll.hFile);
            return handled;
        }
        case EXCEPTION_DEBUG_EVENT:
            return classify_exception(event.dwThreadId, event.u.Exception);
        default:
            return handled;
    }
}

Event Win32Backend::classify_exception(DWORD thread_id, const EXCEPTION_DEBUG_INFO& info) {
    const DWORD code = info.ExceptionRecord.ExceptionCode;
    const std::uint64_t address = to_address(info.ExceptionRecord.ExceptionAddress);
    const Event handled{EventKind::Handled, thread_id};

    if (code == EXCEPTION_SINGLE_STEP) {
        return {EventKind::Step, thread_id};
    }
    if (code == EXCEPTION_BREAKPOINT) {
        if (breakpoint_ != nullptr && breakpoint_->inserted() &&
            breakpoint_->address() == address) {
            return {EventKind::Breakpoint, thread_id};
        }
        if (read_code_byte(address) != TempBreakpoint::kInt3 &&
            read_code_byte(address - 1) != 0xCD) {  // CD 03 is a two-byte int3
            // Ours, but removed while this hit was on its way to us.
            (void)rewind(thread_id, address);
            return handled;
        }
        if (!std::exchange(loader_break_seen_, true)) {
            return handled;  // ntdll greets every debugger with one int3
        }
        return {EventKind::Fault, thread_id, code, address};
    }
    if (code == static_cast<DWORD>(EXCEPTION_INVALID_HANDLE)) {
        return handled;  // raised only because a debugger is present
    }
    open_event_->continue_status = DBG_EXCEPTION_NOT_HANDLED;
    if (info.dwFirstChance != 0 && !is_crash(code)) {
        return handled;
    }
    const bool has_data_address =
        (code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_IN_PAGE_ERROR) &&
        info.ExceptionRecord.NumberParameters >= 2;
    return {EventKind::Fault, thread_id, code,
            has_data_address ? info.ExceptionRecord.ExceptionInformation[1] : address};
}

Event Win32Backend::on_exit(DWORD exit_code) {
    const DWORD thread_id = main_thread_;
    last_stop_ = {StopReason::TargetExited, main_thread_, static_cast<std::int64_t>(exit_code), 0};
    forget_target();
    return {EventKind::Exited, thread_id};
}

void Win32Backend::forget_target() {
    if (breakpoint_ != nullptr) {
        breakpoint_->discard();
    }
    continue_event();
    threads_.clear();
    pending_fault_.reset();
    main_context_.reset();
    process_.reset();
    process_id_ = 0;
    main_thread_ = 0;
}

// ---------------------------------------------------------------------------
// Memory and registers
// ---------------------------------------------------------------------------

bool Win32Backend::read_memory(std::uint64_t addr, std::span<std::uint8_t> buffer) const {
    SIZE_T count = 0;
    return is_running() &&
           ::ReadProcessMemory(process_.get(), to_pointer(addr), buffer.data(), buffer.size(),
                               &count) != 0 &&
           count == buffer.size();
}

// Reads up to the end of the page if the next page does not exist.
std::size_t Win32Backend::read_some(std::uint64_t addr, std::span<std::uint8_t> buffer) const {
    if (read_memory(addr, buffer)) {
        return buffer.size();
    }
    const std::size_t to_page_end = 4096 - static_cast<std::size_t>(addr & 4095);
    if (to_page_end < buffer.size() && read_memory(addr, buffer.first(to_page_end))) {
        return to_page_end;
    }
    return 0;
}

template <typename T>
bool Win32Backend::read_value(std::uint64_t addr, T& value) const {
    return read_memory(addr, {reinterpret_cast<std::uint8_t*>(&value), sizeof(T)});
}

std::optional<std::uint8_t> Win32Backend::read_code_byte(std::uint64_t addr) {
    std::uint8_t byte = 0;
    if (!read_value(addr, byte)) {
        return std::nullopt;
    }
    return byte;
}

bool Win32Backend::write_code_byte(std::uint64_t addr, std::uint8_t value) {
    // WriteProcessMemory lifts the write protection of code pages by itself.
    SIZE_T count = 0;
    if (!is_running() ||
        !::WriteProcessMemory(process_.get(), to_pointer(addr), &value, 1, &count) || count != 1) {
        return false;
    }
    ::FlushInstructionCache(process_.get(), to_pointer(addr), 1);
    return true;
}

std::optional<CONTEXT> Win32Backend::read_context(DWORD thread_id) {
    if (thread_id == main_thread_ && main_context_) {
        return main_context_;
    }
    const Thread* thread = find(thread_id);
    CONTEXT context{};
    context.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    if (thread == nullptr || !::GetThreadContext(thread->handle, &context)) {
        return std::nullopt;
    }
    if (thread_id == main_thread_) {
        main_context_ = context;
    }
    return context;
}

bool Win32Backend::write_context(DWORD thread_id, CONTEXT& context) {
    const Thread* thread = find(thread_id);
    if (thread_id == main_thread_) {
        main_context_.reset();
    }
    return thread != nullptr && ::SetThreadContext(thread->handle, &context) != 0;
}

void Win32Backend::set_trap_flag(DWORD thread_id, bool enabled) {
    if (auto context = read_context(thread_id)) {
        context->EFlags = enabled ? context->EFlags | kTrapFlagBit
                                  : context->EFlags & ~kTrapFlagBit;
        context->ContextFlags = CONTEXT_CONTROL;
        (void)write_context(thread_id, *context);
    }
}

std::optional<RegisterSet> Win32Backend::read_registers(DWORD thread_id) {
    const auto context = read_context(thread_id);
    if (!context) {
        return std::nullopt;
    }
    const CONTEXT& c = *context;
    RegisterSet regs;
    regs.gpr = {c.Rax, c.Rcx, c.Rdx, c.Rbx, c.Rsp, c.Rbp, c.Rsi, c.Rdi,
                c.R8,  c.R9,  c.R10, c.R11, c.R12, c.R13, c.R14, c.R15};
    regs.rip = c.Rip;
    regs.rflags = c.EFlags & ~kTrapFlagBit;
    const Thread* thread = find(thread_id);
    regs.gs_base = thread != nullptr ? thread->teb : 0;
    return regs;
}

// Moves RIP from behind the 0xCC back onto it. Returns the thread's RSP.
std::uint64_t Win32Backend::rewind(DWORD thread_id, std::uint64_t breakpoint_addr) {
    auto context = read_context(thread_id);
    if (!context) {
        return 0;
    }
    context->Rip = breakpoint_addr;
    context->ContextFlags = CONTEXT_CONTROL;
    (void)write_context(thread_id, *context);
    return context->Rsp;
}

void Win32Backend::begin_snapshot(StepSnapshot& out, DWORD thread_id) {
    out = StepSnapshot{};
    out.step_index = steps_;
    out.thread_id = thread_id;
    out.prev_regs = read_registers(thread_id).value_or(RegisterSet{});
    out.curr_regs = out.prev_regs;
    const std::size_t count = read_some(out.prev_regs.rip, out.instruction_bytes);
    out.instruction_len = probe_.inspect(std::span(out.instruction_bytes).first(count)).length;
}

// PUSHF and SYSCALL copy the trap flag we set to where the program can see it.
void Win32Backend::hide_trap_flag(const InstructionInfo& info, StepSnapshot& out) {
    if (info.pushes_flags) {
        const std::uint64_t addr = out.curr_regs.get(RegisterId::RSP) + 1;
        std::uint8_t byte = 0;
        if (read_value(addr, byte) && (byte & 1U) != 0) {
            byte = static_cast<std::uint8_t>(byte & 0xFEU);
            (void)write_code_byte(addr, byte);
        }
    }
    const std::uint64_t r11 = out.curr_regs.get(RegisterId::R11);
    if (info.is_syscall && (r11 & kTrapFlag) != 0) {
        if (auto context = read_context(main_thread_)) {
            context->R11 = r11 & ~kTrapFlag;
            context->ContextFlags = CONTEXT_INTEGER;
            if (write_context(main_thread_, *context)) {
                out.curr_regs.set(RegisterId::R11, r11 & ~kTrapFlag);
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Stop reports
// ---------------------------------------------------------------------------

StopReason Win32Backend::report(StopReason reason, std::string& err, std::string message) {
    last_stop_ = {reason, main_thread_, 0, 0};
    err = std::move(message);
    return reason;
}

StopReason Win32Backend::report_fault(const Event& fault, std::string& err) {
    last_stop_ = {StopReason::Exception, fault.thread_id, static_cast<std::int64_t>(fault.code),
                  fault.address};
    std::ostringstream text;
    text << exception_name(fault.code) << std::hex << " (code 0x" << fault.code << ") at 0x"
         << fault.address;
    err = text.str();
    return StopReason::Exception;
}

StopReason Win32Backend::report_exit(std::string& err) {
    err = "the program ended with code " + std::to_string(last_stop_.code);
    return StopReason::TargetExited;
}

// ---------------------------------------------------------------------------
// Stepping
// ---------------------------------------------------------------------------

// Steps one thread while the others stay suspended. If the instruction is a system
// call that does not return soon, it may be waiting for another thread, so the
// others run until it does.
bool Win32Backend::step_thread(DWORD thread_id, std::string& err) {
    entered_handler_ = false;
    bool others_running = false;

    // Handing an exception to the program moves the thread into the dispatcher in
    // ntdll, and the trap flag may not survive that. A breakpoint there does.
    TempBreakpoint dispatcher(*this, exception_dispatcher_);
    struct ActiveBreakpoint {
        TempBreakpoint*& slot;
        ~ActiveBreakpoint() { slot = nullptr; }
    } const active{breakpoint_};
    const auto go = [&] {
        if (open_event_ && open_event_->thread_id == thread_id &&
            open_event_->continue_status == DBG_EXCEPTION_NOT_HANDLED) {
            breakpoint_ = dispatcher.insert() ? &dispatcher : nullptr;
        }
        resume(others_running ? 0 : thread_id);
    };

    if (find(thread_id) == nullptr) {
        others_running = true;  // it ended with ExitThread; only the others are left
    }
    set_trap_flag(thread_id, true);
    go();
    for (;;) {
        if (const auto fault = std::exchange(pending_fault_, std::nullopt)) {
            (void)report_fault(*fault, err);
            return false;
        }
        const Event event = wait_event(kWaitSliceMs);
        switch (event.kind) {
            case EventKind::None:
                if (!others_running) {
                    others_running = true;
                    resume();
                }
                break;
            case EventKind::Handled:
            case EventKind::Created:
                if (event.thread_id == thread_id) {
                    set_trap_flag(thread_id, true);
                }
                go();
                break;
            case EventKind::Step:
                if (event.thread_id == thread_id) {
                    return true;  // the open event keeps the target frozen
                }
                set_trap_flag(event.thread_id, false);
                go();
                break;
            case EventKind::Breakpoint:
                (void)rewind(event.thread_id, breakpoint_->address());
                if (event.thread_id == thread_id) {
                    set_trap_flag(thread_id, false);
                    entered_handler_ = true;
                    return true;
                }
                step_over_breakpoint(event.thread_id, *breakpoint_);
                if (!is_running()) {
                    (void)report_exit(err);
                    return false;
                }
                break;
            case EventKind::Fault:
                (void)report_fault(event, err);
                return false;
            case EventKind::Exited:
                (void)report_exit(err);
                return false;
        }
        if (others_running && !open_event_ && pause_requested()) {
            stop_all();
            if (!is_running()) {
                (void)report_exit(err);
                return false;
            }
            (void)report(StopReason::Paused, err, "paused inside a system call");
            return false;
        }
    }
}

bool Win32Backend::step_only(std::string& err) {
    if (!is_running()) {
        (void)report(StopReason::Error, err, "no program is running");
        return false;
    }
    if (const auto fault = std::exchange(pending_fault_, std::nullopt)) {
        (void)report_fault(*fault, err);
        return false;
    }
    if (!step_thread(main_thread_, err)) {
        return false;
    }
    ++steps_;
    return true;
}

bool Win32Backend::step_instruction(StepSnapshot& out, std::string& err) {
    begin_snapshot(out, main_thread_);
    if (!step_only(err)) {
        return false;
    }
    const auto regs = read_registers(main_thread_);
    if (!regs) {
        (void)report(StopReason::Error, err, "cannot read the registers of the program");
        return false;
    }
    out.curr_regs = *regs;
    if (entered_handler_) {
        // The instruction has not run. The program is about to handle its exception.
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

// Lets one thread past the breakpoint while all others are suspended.
void Win32Backend::step_over_breakpoint(DWORD thread_id, TempBreakpoint& breakpoint) {
    if (breakpoint.remove()) {
        set_trap_flag(thread_id, true);
        resume(thread_id);
        const auto deadline = Clock::now() + std::chrono::milliseconds(kWaitSliceMs);
        // A thread still running at the deadline is blocked inside a system call. It
        // is past the breakpoint, and its step ends in run_loop().
        while (Clock::now() < deadline) {
            const Event event = wait_event(1);
            if (event.kind == EventKind::Exited) {
                return;
            }
            if (event.kind == EventKind::Fault) {
                pending_fault_ = event;
                break;
            }
            if (event.kind == EventKind::Step && event.thread_id == thread_id) {
                break;
            }
            continue_event();
        }
    }
    (void)breakpoint.insert();
    if (!pending_fault_) {
        resume();
    }
}

StopReason Win32Backend::run_loop(const RunRequest& req, TempBreakpoint& breakpoint,
                                  std::string& err) {
    for (;;) {
        if (!is_running()) {
            return report_exit(err);
        }
        if (const auto fault = std::exchange(pending_fault_, std::nullopt)) {
            return report_fault(*fault, err);
        }
        if (pause_requested()) {
            stop_all();
            return is_running() ? report(StopReason::Paused, err, "paused") : report_exit(err);
        }
        const Event event = wait_event(kWaitSliceMs);
        switch (event.kind) {
            case EventKind::None:
                break;
            case EventKind::Handled:
            case EventKind::Created:
                continue_event();
                break;
            case EventKind::Step:  // a step that ended late
                set_trap_flag(event.thread_id, false);
                continue_event();
                break;
            case EventKind::Breakpoint: {
                const std::uint64_t rsp = rewind(event.thread_id, breakpoint_->address());
                if (event.thread_id == req.thread_id && rsp >= req.min_rsp) {
                    last_stop_ = {StopReason::BreakpointHit, req.thread_id, 0, req.break_addr};
                    return StopReason::BreakpointHit;
                }
                step_over_breakpoint(event.thread_id, breakpoint);
                break;
            }
            case EventKind::Fault:
                return report_fault(event, err);
            case EventKind::Exited:
                return report_exit(err);
        }
    }
}

StopReason Win32Backend::run_native(const RunRequest& req, std::string& err) {
    if (const auto fault = std::exchange(pending_fault_, std::nullopt)) {
        return report_fault(*fault, err);
    }
    TempBreakpoint breakpoint(*this, req.break_addr);
    if (!req.to_end && !breakpoint.insert()) {
        return report(StopReason::Error, err, "cannot place a breakpoint at this address");
    }
    breakpoint_ = &breakpoint;
    resume();
    const StopReason reason = run_loop(req, breakpoint, err);
    breakpoint_ = nullptr;
    if (is_running() && !breakpoint.remove()) {
        breakpoint.discard();
        return report(StopReason::Error, err, "cannot remove the breakpoint");
    }
    return reason;
}

StopReason Win32Backend::run_until_address(const RunRequest& request, StepSnapshot& out,
                                           std::string& err) {
    if (!is_running()) {
        return report(StopReason::Error, err, "no program is running");
    }
    RunRequest req = request;
    if (req.thread_id == 0) {
        req.thread_id = main_thread_;
    }
    if (find(req.thread_id) == nullptr) {
        return report(StopReason::Error, err, "no such thread");
    }
    begin_snapshot(out, req.thread_id);

    const auto finish = [&](StopReason reason) {
        if (is_running()) {
            out.curr_regs = read_registers(req.thread_id).value_or(out.prev_regs);
            ++steps_;
        }
        return reason;
    };
    if (!req.to_end && !pending_fault_ && out.prev_regs.rip == req.break_addr) {
        if (!step_thread(req.thread_id, err)) {
            return finish(last_stop_.reason);
        }
        const auto regs = read_registers(req.thread_id);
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

bool Win32Backend::start_process(const std::string& exe_path, const std::vector<std::string>& args,
                                 std::string& err) {
    const std::wstring path = widen(exe_path);
    std::wstring command_line;
    append_argument(command_line, path);
    for (const std::string& arg : args) {
        append_argument(command_line, widen(arg));
    }
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    if (::GetConsoleCP() == 0 && is_console_program(path)) {
        // Tashdeb has no console to share, so the target gets a window of its own. The
        // keyboard stays with Tashdeb.
        startup.dwFlags = STARTF_USESHOWWINDOW;
        startup.wShowWindow = SW_SHOWNOACTIVATE;
    }
    PROCESS_INFORMATION info{};
    // Without this, Windows opens a message box for a file that is no program, and the call
    // does not return until somebody closes it.
    DWORD error_mode = 0;
    ::SetThreadErrorMode(SEM_FAILCRITICALERRORS, &error_mode);
    const BOOL is_started =
        ::CreateProcessW(path.c_str(), command_line.data(), nullptr, nullptr, FALSE,
                         DEBUG_ONLY_THIS_PROCESS, nullptr, nullptr, &startup, &info);
    const DWORD error = ::GetLastError();
    ::SetThreadErrorMode(error_mode, nullptr);
    if (is_started == FALSE) {
        const DWORD attributes = ::GetFileAttributesW(path.c_str());
        const bool is_folder = attributes != INVALID_FILE_ATTRIBUTES &&
                               (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        err = is_folder ? "cannot run " + exe_path + ": it is a folder"
                        : error_text("cannot run " + exe_path, error);
        return false;
    }
    const UniqueHandle thread(info.hThread);
    process_.reset(info.hProcess);
    process_id_ = info.dwProcessId;

    for (;;) {
        const Event event = wait_event(kWaitSliceMs);
        if (event.kind == EventKind::Created) {
            return true;
        }
        if (event.kind == EventKind::Exited) {
            (void)report_exit(err);
            return false;
        }
        if (pause_requested()) {
            err = "launch cancelled";
            return false;
        }
        continue_event();
    }
}

// Finds the entry point and the program's own code from the headers in memory.
bool Win32Backend::load_image_info(std::string& err) {
    entry_ = 0;
    code_range_ = {};
    IMAGE_DOS_HEADER dos{};
    IMAGE_NT_HEADERS64 nt{};
    if (!read_value(image_base_, dos) || dos.e_magic != IMAGE_DOS_SIGNATURE ||
        !read_value(image_base_ + static_cast<std::uint64_t>(dos.e_lfanew), nt) ||
        nt.FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 ||
        nt.OptionalHeader.AddressOfEntryPoint == 0) {
        err = "not a native x86_64 program";
        return false;
    }
    entry_ = image_base_ + nt.OptionalHeader.AddressOfEntryPoint;

    std::uint64_t addr = image_base_ + static_cast<std::uint64_t>(dos.e_lfanew) +
                         offsetof(IMAGE_NT_HEADERS64, OptionalHeader) +
                         nt.FileHeader.SizeOfOptionalHeader;
    for (WORD i = 0; i < nt.FileHeader.NumberOfSections; ++i, addr += sizeof(IMAGE_SECTION_HEADER)) {
        IMAGE_SECTION_HEADER section{};
        if (!read_value(addr, section) ||
            (section.Characteristics & IMAGE_SCN_MEM_EXECUTE) == 0) {
            continue;
        }
        const std::uint64_t first = image_base_ + section.VirtualAddress;
        const std::uint64_t last = first + section.Misc.VirtualSize;
        code_range_.first = code_range_.first == 0 ? first : std::min(code_range_.first, first);
        code_range_.second = std::max(code_range_.second, last);
    }
    return true;
}

bool Win32Backend::launch(const std::string& exe_path, const std::vector<std::string>& args,
                          std::string& err) {
    terminate();
    steps_ = 0;
    loader_break_seen_ = false;
    err.clear();
    bool ok = start_process(exe_path, args, err) && load_image_info(err);
    if (ok) {
        RunRequest to_entry;
        to_entry.break_addr = entry_;
        to_entry.thread_id = main_thread_;
        const StopReason reason = run_native(to_entry, err);
        ok = reason == StopReason::BreakpointHit;
        if (!ok) {
            if (reason == StopReason::TargetExited) {
                switch (static_cast<DWORD>(last_stop_.code)) {
                    case 0xC0000135:  // STATUS_DLL_NOT_FOUND
                    case 0xC0000138:  // STATUS_ORDINAL_NOT_FOUND
                    case 0xC0000139:  // STATUS_ENTRYPOINT_NOT_FOUND
                    case 0xC000007B:  // STATUS_INVALID_IMAGE_FORMAT, of a library
                        err = "a library that it needs is missing or does not fit";
                        break;
                    case 0xC0000142:  // STATUS_DLL_INIT_FAILED
                        err = "a library that it needs did not start";
                        break;
                    default: break;
                }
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

void Win32Backend::terminate() {
    if (!is_running()) {
        return;
    }
    ::TerminateProcess(process_.get(), 1);
    const auto deadline = Clock::now() + std::chrono::seconds(5);
    while (is_running() && Clock::now() < deadline) {
        continue_event();
        (void)wait_event(kWaitSliceMs);
    }
    if (is_running()) {
        // A driver keeps the process alive. Let Windows finish it without us.
        ::DebugActiveProcessStop(process_id_);
        forget_target();
    }
}

}  // namespace

std::unique_ptr<IDebugBackend> create_native_backend() {
    return std::make_unique<Win32Backend>();
}

}  // namespace tashdeb
