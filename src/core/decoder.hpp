#pragma once

#include "core/cpu_state.hpp"

#include <Zydis/Zydis.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace tashdeb {

// Part of the instruction bytes. An absent part has size 0.
struct ByteRange {
    std::uint8_t offset = 0;
    std::uint8_t size = 0;

    friend constexpr bool operator==(const ByteRange&, const ByteRange&) = default;
};

// A set of tracked registers (RAX..R15, RIP, RFLAGS). NONE and MEMORY are never in it.
class RegisterMask {
public:
    constexpr RegisterMask() = default;

    constexpr void add(RegisterId id) noexcept {
        if (static_cast<std::size_t>(id) < kTrackedRegisterCount) {
            bits_ |= std::uint32_t{1} << static_cast<unsigned>(id);
        }
    }
    [[nodiscard]] constexpr bool contains(RegisterId id) const noexcept {
        return static_cast<std::size_t>(id) < kTrackedRegisterCount &&
               ((bits_ >> static_cast<unsigned>(id)) & 1U) != 0;
    }
    [[nodiscard]] constexpr bool empty() const noexcept { return bits_ == 0; }

    friend constexpr bool operator==(const RegisterMask&, const RegisterMask&) = default;

private:
    std::uint32_t bits_ = 0;
};

// One memory operand, written out (`[rbx+rcx*8]`) or implied (the stack slot of PUSH).
struct MemoryOperand {
    RegisterId base_reg = RegisterId::NONE;
    RegisterId index_reg = RegisterId::NONE;
    std::uint8_t scale = 0;          // 0 without an index
    bool is_read = false;            // both are false for LEA, NOP and prefetches, and
    bool is_write = false;           // for a REP instruction whose counter is 0
    bool is_implicit = false;
    bool address_known = false;      // false for AVX gather and scatter: many addresses
    std::uint32_t size = 0;          // bytes
    std::int64_t disp = 0;
    std::uint64_t effective_address = 0;  // includes the FS or GS base

    friend constexpr bool operator==(const MemoryOperand&, const MemoryOperand&) = default;
};

struct DecodedInstruction {
    static constexpr std::size_t kMaxMemoryOperands = 3;

    std::array<char, 128> text{};  // Intel syntax, zero-terminated
    std::uint8_t length = 0;

    // Together these cover every instruction byte exactly once. REX, VEX, EVEX and
    // XOP count as prefixes, and the opcode byte 3DNow! puts last as an immediate.
    ByteRange prefixes, opcode, modrm, sib, displacement, immediate;

    // Explicit and implicit, as full 64-bit registers. Every instruction moves RIP,
    // so RIP is listed only where the instruction itself uses or sets it.
    RegisterMask read_regs;     // value_regs and address_regs together
    RegisterMask write_regs;
    RegisterMask value_regs;    // read as data
    RegisterMask address_regs;  // read to compute an address

    std::array<MemoryOperand, kMaxMemoryOperands> memory{};
    std::uint8_t memory_count = 0;

    // Set for the string instructions, with or without a REP prefix.
    bool is_string = false;
    bool is_rep = false;
    bool string_backward = false;    // the direction flag: addresses count down
    std::uint32_t element_size = 0;  // bytes per iteration
    std::uint64_t rep_remaining = 0;  // the counter before the step; REPE and REPNE can stop earlier

    bool is_syscall = false;
    bool is_call = false;
    bool is_return = false;
    bool is_branch = false;  // a conditional or unconditional jump, not a call or return
    bool is_conditional_branch = false;
    // Computed from prev_regs, so it is also right for an instruction about to run.
    bool branch_taken = false;
    bool is_backward_loop_branch = false;  // conditional, and the target is < RIP
    // Of a jump, call or return. 0 if it comes from memory that was not captured.
    std::uint64_t branch_target = 0;
    std::uint64_t fallthrough_addr = 0;  // RIP + length; where Loop Collapse stops

    [[nodiscard]] std::span<const MemoryOperand> memory_operands() const noexcept {
        return std::span(memory).first(memory_count);
    }
    // The first operand of its kind, or nullptr. CMPS is the only common instruction
    // that reads two; none writes two.
    [[nodiscard]] const MemoryOperand* memory_read() const noexcept {
        return find(&MemoryOperand::is_read);
    }
    [[nodiscard]] const MemoryOperand* memory_write() const noexcept {
        return find(&MemoryOperand::is_write);
    }
    [[nodiscard]] bool has_mem_read() const noexcept { return memory_read() != nullptr; }
    [[nodiscard]] bool has_mem_write() const noexcept { return memory_write() != nullptr; }

    // How many iterations of this REP instruction ran between two register states.
    // REPE and REPNE can stop early, so only the counter knows.
    [[nodiscard]] std::uint64_t iterations_between(const RegisterSet& before,
                                                   const RegisterSet& after) const noexcept {
        return is_rep ? (before.get(RegisterId::RCX) - after.get(RegisterId::RCX)) & counter_mask
                      : 0;
    }
    std::uint64_t counter_mask = ~std::uint64_t{0};  // ECX counts under an address-size prefix

private:
    [[nodiscard]] const MemoryOperand* find(bool MemoryOperand::* access) const noexcept {
        const auto operands = memory_operands();
        const auto found = std::ranges::find(operands, true, access);
        return found == operands.end() ? nullptr : &*found;
    }
};

enum class DecodeText : bool { Skip, Format };

// Wraps the Zydis decoder and formatter. decode() changes nothing and allocates
// nothing, so one object may be shared and called once per frame.
class InstructionDecoder {
public:
    InstructionDecoder() noexcept;

    // Uses instruction_bytes, prev_regs and the captured memory of the step. Empty if
    // instruction_len is 0 or the bytes are not an instruction.
    [[nodiscard]] std::optional<DecodedInstruction> decode(
        const StepSnapshot& step, DecodeText text = DecodeText::Format) const noexcept;

private:
    ZydisDecoder decoder_{};
    ZydisFormatter formatter_{};
};

}  // namespace tashdeb
