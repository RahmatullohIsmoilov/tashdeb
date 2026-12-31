#include "backend/library_exit.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <optional>
#include <span>

namespace tashdeb {
namespace {

// Frames of library functions are small, apart from a few text buffers.
constexpr std::size_t kStackSearched = 64 * 1024;
constexpr std::uint64_t kPage = 4096;

// Old values on the stack may look like return addresses. A real one follows a CALL:
// E8 with a 4-byte distance, or FF /2 with its operand.
bool follows_call(const IDebugBackend& backend, std::uint64_t addr) {
    std::array<std::uint8_t, 7> before{};
    if (!backend.read_memory(addr - before.size(), before)) {
        return false;
    }
    if (before[2] == 0xE8) {
        return true;
    }
    constexpr std::array<std::size_t, 5> kIndirectLengths = {2, 3, 4, 6, 7};
    return std::ranges::any_of(kIndirectLengths, [&](std::size_t length) {
        const std::size_t at = before.size() - length;
        return before[at] == 0xFF && ((before[at + 1] >> 3) & 7) == 2;
    });
}

struct ReturnSlot {
    std::uint64_t stack_addr = 0;
    std::uint64_t return_addr = 0;
};

std::optional<ReturnSlot> find_caller(const IDebugBackend& backend, std::uint64_t rsp) {
    const auto [first, last] = backend.user_code_range();
    std::array<std::uint8_t, kPage> page{};
    const std::uint64_t end = rsp + kStackSearched;
    for (std::uint64_t addr = rsp; addr < end;) {
        // Whole pages only, because reading fails where the stack ends.
        const auto part = std::span(page).first(static_cast<std::size_t>(kPage - addr % kPage));
        if (!backend.read_memory(addr, part)) {
            break;
        }
        for (std::size_t i = 0; i + 8 <= part.size(); i += 8) {
            std::uint64_t value = 0;
            std::memcpy(&value, part.data() + i, sizeof(value));
            if (value >= first && value < last && follows_call(backend, value)) {
                return ReturnSlot{addr + i, value};
            }
        }
        addr += part.size();
    }
    return std::nullopt;
}

// _start of a Linux program ends in `call __libc_start_main; hlt`, with main() as the
// first argument. Nothing else puts a HLT, which is forbidden in programs, behind a call.
// Later that return address is still on the stack, but no longer near its top.
std::optional<std::uint64_t> find_main(const IDebugBackend& backend, const RegisterSet& registers,
                                       const ReturnSlot& caller) {
    constexpr std::uint64_t kLazyBinding = 16;  // the stub pushes two values
    constexpr std::uint8_t kHlt = 0xF4;
    const auto [first, last] = backend.user_code_range();
    const std::uint64_t main = registers.get(RegisterId::RDI);
    std::array<std::uint8_t, 1> next{};
    if (caller.stack_addr - registers.get(RegisterId::RSP) <= kLazyBinding &&
        backend.read_memory(caller.return_addr, next) && next[0] == kHlt && main >= first &&
        main < last) {
        return main;
    }
    return std::nullopt;
}

}  // namespace

RunRequest find_library_exit(const IDebugBackend& backend, const RegisterSet& registers) {
    // A usable stack pointer is always a multiple of 8.
    const std::uint64_t rsp = registers.get(RegisterId::RSP);
    const auto caller = rsp % 8 == 0 ? find_caller(backend, rsp) : std::nullopt;
    RunRequest request;
    if (!caller) {
        request.to_end = true;
    } else if (const auto main = find_main(backend, registers, *caller)) {
        request.break_addr = *main;
    } else {
        request.break_addr = caller->return_addr;
        request.min_rsp = caller->stack_addr + 8;
    }
    return request;
}

}  // namespace tashdeb
