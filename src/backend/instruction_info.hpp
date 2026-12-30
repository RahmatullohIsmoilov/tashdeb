#pragma once

#include "core/cpu_state.hpp"

#include <Zydis/Zydis.h>

#include <cstdint>
#include <span>

namespace tashdeb {

// The little a backend must know about an instruction to step it correctly.
// Full decoding belongs to src/core/decoder.
struct InstructionInfo {
    std::uint8_t length = 0;       // 0 = not a valid instruction
    bool pushes_flags = false;     // would store the debugger's trap flag on the stack
    bool is_syscall = false;       // would copy the debugger's trap flag to R11
};

class InstructionProbe {
public:
    InstructionProbe() noexcept {
        (void)ZydisDecoderInit(&decoder_, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64);
    }

    [[nodiscard]] InstructionInfo inspect(std::span<const std::uint8_t> bytes) const noexcept {
        ZydisDecodedInstruction instruction;
        if (!ZYAN_SUCCESS(ZydisDecoderDecodeInstruction(&decoder_, nullptr, bytes.data(),
                                                        bytes.size(), &instruction))) {
            return {};
        }
        const ZydisMnemonic mnemonic = instruction.mnemonic;
        return {instruction.length,
                mnemonic == ZYDIS_MNEMONIC_PUSHF || mnemonic == ZYDIS_MNEMONIC_PUSHFQ,
                mnemonic == ZYDIS_MNEMONIC_SYSCALL};
    }

private:
    ZydisDecoder decoder_{};
};

inline constexpr std::uint64_t kTrapFlag = std::uint64_t{1} << rflags_bit::TF;

}  // namespace tashdeb
