#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace tashdeb {

// RAX..R15 follow the x86_64 encoding order, so a ModR/M or SIB register number
// converts directly. RAX..RFLAGS (0..17) are also the rows of the flip-heat matrix.
enum class RegisterId : std::uint8_t {
    RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI,
    R8, R9, R10, R11, R12, R13, R14, R15,
    RIP,
    RFLAGS,
    NONE,
    MEMORY,
};

inline constexpr std::size_t kGprCount = 16;
inline constexpr std::size_t kTrackedRegisterCount = 18;  // GPRs + RIP + RFLAGS
inline constexpr std::size_t kMaxInstructionBytes = 15;

// Bit positions inside RFLAGS.
namespace rflags_bit {
inline constexpr std::uint8_t CF = 0;
inline constexpr std::uint8_t PF = 2;
inline constexpr std::uint8_t AF = 4;
inline constexpr std::uint8_t ZF = 6;
inline constexpr std::uint8_t SF = 7;
inline constexpr std::uint8_t TF = 8;
inline constexpr std::uint8_t DF = 10;
inline constexpr std::uint8_t OF = 11;
}  // namespace rflags_bit

// False for any index above 63, which would otherwise be an undefined shift.
[[nodiscard]] constexpr bool test_bit(std::uint64_t value, std::uint8_t bit_index) noexcept {
    return bit_index < 64 && ((value >> bit_index) & 1U) != 0;
}

struct RegisterSet {
    std::array<std::uint64_t, kGprCount> gpr{};  // indexed by RegisterId::RAX..R15
    std::uint64_t rip = 0;
    std::uint64_t rflags = 0;
    std::uint64_t fs_base = 0;
    std::uint64_t gs_base = 0;

    // NONE and MEMORY are not registers: they read as 0.
    [[nodiscard]] constexpr std::uint64_t get(RegisterId id) const noexcept {
        const auto index = static_cast<std::size_t>(id);
        if (index < kGprCount) {
            return gpr[index];
        }
        switch (id) {
            case RegisterId::RIP: return rip;
            case RegisterId::RFLAGS: return rflags;
            default: return 0;
        }
    }

    // Writes to NONE and MEMORY are ignored.
    constexpr void set(RegisterId id, std::uint64_t value) noexcept {
        const auto index = static_cast<std::size_t>(id);
        if (index < kGprCount) {
            gpr[index] = value;
            return;
        }
        switch (id) {
            case RegisterId::RIP: rip = value; break;
            case RegisterId::RFLAGS: rflags = value; break;
            default: break;
        }
    }

    friend constexpr bool operator==(const RegisterSet&, const RegisterSet&) = default;
};

// What one step did to one register or memory operand.
struct BitDelta {
    RegisterId reg = RegisterId::NONE;
    std::uint64_t before = 0;
    std::uint64_t after = 0;

    [[nodiscard]] constexpr std::uint64_t flipped() const noexcept { return before ^ after; }
    [[nodiscard]] constexpr int flip_count() const noexcept { return std::popcount(flipped()); }

    friend constexpr bool operator==(const BitDelta&, const BitDelta&) = default;
};

// One executed instruction. Trivially copyable, so it moves through the ring
// buffer as plain bytes. A memory address of 0 means "no such access".
struct StepSnapshot {
    std::uint64_t step_index = 0;
    RegisterSet prev_regs{};
    RegisterSet curr_regs{};
    std::uint64_t mem_read_addr = 0;
    std::uint64_t mem_read_val = 0;   // captured before the step
    std::uint64_t mem_write_addr = 0;
    std::uint64_t mem_write_val = 0;  // captured after the step
    std::uint64_t rep_count = 0;      // 0 = not REP, 1 = one iteration, >1 = collapsed run
    std::uint32_t thread_id = 0;
    std::uint32_t mem_access_size = 0;  // bytes per access; the values hold at most the low 8
    std::array<std::uint8_t, kMaxInstructionBytes> instruction_bytes{};
    std::uint8_t instruction_len = 0;  // 0 = no instruction ran, a handler was entered
    bool is_native_run = false;  // covers several instructions; the bytes show the first
    bool is_library_run = false;  // a native run through library code (User Code Only)

    // MEMORY has a known before and after only when the instruction read and wrote
    // the same address, as in `xor [rsp], rcx`. Otherwise its delta is empty.
    [[nodiscard]] constexpr BitDelta delta(RegisterId id) const noexcept {
        if (id != RegisterId::MEMORY) {
            return {id, prev_regs.get(id), curr_regs.get(id)};
        }
        if (mem_write_addr == 0 || mem_read_addr != mem_write_addr) {
            return {id, 0, 0};
        }
        return {id, mem_read_val & access_mask(), mem_write_val & access_mask()};
    }

    // prev ^ curr
    [[nodiscard]] constexpr std::uint64_t flipped_bits(RegisterId id) const noexcept {
        return delta(id).flipped();
    }

private:
    [[nodiscard]] constexpr std::uint64_t access_mask() const noexcept {
        return mem_access_size >= 8 ? ~std::uint64_t{0}
                                    : (std::uint64_t{1} << (mem_access_size * 8)) - 1;
    }
};

static_assert(std::is_trivially_copyable_v<StepSnapshot>);

enum class TriggerType : std::uint8_t {
    None,
    BitFlips,       // bit_index of target_reg changed in this step
    BitEqualsOne,   // bit_index of target_reg is 1 after this step
    BitEqualsZero,  // bit_index of target_reg is 0 after this step
    FlagChanged,    // bit_index of RFLAGS changed; target_reg is ignored
    RipEquals,      // the next instruction to run is at target_rip
};

// A rule that can never be meaningful (bit_index above 63, or a bit value test
// on NONE or MEMORY) never fires.
struct BitTriggerRule {
    TriggerType type = TriggerType::None;
    RegisterId target_reg = RegisterId::NONE;
    std::uint8_t bit_index = 0;  // 0..63
    std::uint64_t target_rip = 0;

    [[nodiscard]] constexpr bool evaluate(const StepSnapshot& step) const noexcept {
        const bool is_register = static_cast<std::size_t>(target_reg) < kTrackedRegisterCount;
        switch (type) {
            case TriggerType::None:
                return false;
            case TriggerType::BitFlips:
                return test_bit(step.flipped_bits(target_reg), bit_index);
            case TriggerType::BitEqualsOne:
                return is_register && test_bit(step.curr_regs.get(target_reg), bit_index);
            case TriggerType::BitEqualsZero:
                return is_register && bit_index < 64 &&
                       !test_bit(step.curr_regs.get(target_reg), bit_index);
            case TriggerType::FlagChanged:
                return test_bit(step.flipped_bits(RegisterId::RFLAGS), bit_index);
            case TriggerType::RipEquals:
                return step.curr_regs.rip == target_rip;
        }
        return false;
    }
};

}  // namespace tashdeb
