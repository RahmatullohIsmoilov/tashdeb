#pragma once

#include "backend/debug_backend.hpp"
#include "backend/step_recorder.hpp"
#include "core/cpu_state.hpp"

#include <array>
#include <cstddef>
#include <cstdint>

namespace tashdeb {

// 64 bytes of target memory around an address of interest.
struct MemoryWindow {
    static constexpr std::size_t kSize = 64;

    std::uint64_t base = 0;      // address of bytes[0], a multiple of 16
    std::uint64_t pinned = 0;    // the address of interest
    std::uint32_t pinned_size = 0;  // its size in bytes; 0 = nothing was ever pinned
    std::uint64_t readable = 0;  // bit i is set if bytes[i] could be read
    std::array<std::uint8_t, kSize> bytes{};

    // The index of an address, or kSize if it is outside.
    [[nodiscard]] constexpr std::size_t index_of(std::uint64_t address) const noexcept {
        return address - base < kSize ? static_cast<std::size_t>(address - base) : kSize;
    }
    [[nodiscard]] constexpr bool is_readable(std::size_t index) const noexcept {
        return test_bit(readable, static_cast<std::uint8_t>(index));
    }
    // Pins a new address. The window only moves if the address would not fit, so that
    // bytes keep their place on the screen while the stack pointer goes up and down.
    void pin(std::uint64_t address, std::uint32_t size) noexcept;
};

// What the UI shows of a stopped target. The worker thread fills it in, because only
// that thread may read the target. It holds no heap memory.
struct TargetView {
    static constexpr std::size_t kCodeSize = 256;
    static constexpr std::size_t kCodeBefore = 64;  // bytes shown in front of RIP

    std::uint64_t sequence = 0;  // changes with every update
    // The instruction about to run: prev_regs, bytes and source memory are set.
    // instruction_len is 0 if there is no valid instruction at RIP.
    StepSnapshot next{};
    StepSnapshot last_step{};
    bool has_last_step = false;

    std::uint64_t entry = 0;  // the first instruction of the program, set by the worker
    std::uint64_t code_base = 0;
    std::size_t code_size = 0;
    std::array<std::uint8_t, kCodeSize> code{};

    MemoryWindow stack{};    // pinned to RSP
    MemoryWindow operand{};  // pinned to the newest memory operand
};

// Reads everything except sequence, entry and last_step. Use it on the backend's own thread.
void capture_view(IDebugBackend& backend, const StepRecorder& recorder, TargetView& view);

}  // namespace tashdeb
