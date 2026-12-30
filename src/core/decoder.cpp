#include "core/decoder.hpp"

#include <bit>

namespace tashdeb {
namespace {

using Operands = std::span<const ZydisDecodedOperand>;

RegisterId to_register_id(ZydisRegister reg) noexcept {
    const ZydisRegister full = ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, reg);
    if (full >= ZYDIS_REGISTER_RAX && full <= ZYDIS_REGISTER_R15) {
        return static_cast<RegisterId>(full - ZYDIS_REGISTER_RAX);
    }
    switch (full) {
        case ZYDIS_REGISTER_RIP: return RegisterId::RIP;
        case ZYDIS_REGISTER_RFLAGS: return RegisterId::RFLAGS;
        default: return RegisterId::NONE;  // vector, x87, segment and system registers
    }
}

constexpr std::uint64_t low_bits(std::uint64_t value, unsigned bits) noexcept {
    return bits >= 64 ? value : value & ((std::uint64_t{1} << bits) - 1);
}

bool is_stack_slot(const ZydisDecodedOperand& operand) noexcept {
    return operand.visibility == ZYDIS_OPERAND_VISIBILITY_HIDDEN &&
           operand.mem.base == ZYDIS_REGISTER_RSP;
}

// Zydis lists a read for these, but they never load a value.
bool only_names_memory(const ZydisDecodedInstruction& instruction) noexcept {
    switch (instruction.mnemonic) {
        case ZYDIS_MNEMONIC_NOP:
        case ZYDIS_MNEMONIC_CLFLUSH:
        case ZYDIS_MNEMONIC_CLFLUSHOPT:
        case ZYDIS_MNEMONIC_CLWB:
        case ZYDIS_MNEMONIC_CLDEMOTE:
            return true;
        default:
            return instruction.meta.category == ZYDIS_CATEGORY_PREFETCH ||
                   instruction.meta.category == ZYDIS_CATEGORY_WIDENOP;
    }
}

void split_bytes(const ZydisDecodedInstruction& instruction, DecodedInstruction& out) noexcept {
    const auto extend = [](ByteRange& range, std::uint8_t offset, std::uint8_t size) {
        if (range.size == 0) {
            range.offset = offset;
        }
        range.size = static_cast<std::uint8_t>(offset + size - range.offset);
    };
    ZydisInstructionSegments segments;
    if (!ZYAN_SUCCESS(ZydisGetInstructionSegments(&instruction, &segments))) {
        return;
    }
    for (std::uint8_t i = 0; i < segments.count; ++i) {
        const auto& [type, offset, size] = segments.segments[i];
        switch (type) {
            case ZYDIS_INSTR_SEGMENT_PREFIXES:
            case ZYDIS_INSTR_SEGMENT_REX:
            case ZYDIS_INSTR_SEGMENT_XOP:
            case ZYDIS_INSTR_SEGMENT_VEX:
            case ZYDIS_INSTR_SEGMENT_EVEX:
            case ZYDIS_INSTR_SEGMENT_MVEX: extend(out.prefixes, offset, size); break;
            case ZYDIS_INSTR_SEGMENT_OPCODE:
                extend(out.modrm.size == 0 ? out.opcode : out.immediate, offset, size);
                break;
            case ZYDIS_INSTR_SEGMENT_MODRM: extend(out.modrm, offset, size); break;
            case ZYDIS_INSTR_SEGMENT_SIB: extend(out.sib, offset, size); break;
            case ZYDIS_INSTR_SEGMENT_DISPLACEMENT: extend(out.displacement, offset, size); break;
            case ZYDIS_INSTR_SEGMENT_IMMEDIATE: extend(out.immediate, offset, size); break;
            default: break;
        }
    }
}

// The address as the CPU computes it, from the registers before the step.
std::uint64_t effective_address(const ZydisDecodedInstruction& instruction, Operands operands,
                                const ZydisDecodedOperand& operand,
                                const RegisterSet& regs) noexcept {
    const unsigned size = operand.size / 8U;
    if (is_stack_slot(operand)) {
        // Zydis reports plain [rsp]. PUSH, CALL and ENTER first move RSP down.
        const std::uint64_t rsp = regs.get(RegisterId::RSP);
        return (operand.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) != 0 ? rsp - size : rsp;
    }

    // Only the registers that this operand names are ever read from the context.
    ZydisRegisterContext context;
    const auto load = [&](ZydisRegister reg) {
        context.values[reg] = low_bits(regs.get(to_register_id(reg)),
                                       ZydisRegisterGetWidth(ZYDIS_MACHINE_MODE_LONG_64, reg));
    };
    load(operand.mem.base);
    load(operand.mem.index);
    ZyanU64 address = 0;
    if (!ZYAN_SUCCESS(
            ZydisCalcAbsoluteAddressEx(&instruction, &operand, regs.rip, &context, &address))) {
        return 0;
    }

    switch (instruction.mnemonic) {
        case ZYDIS_MNEMONIC_POP:
            // An RSP-based destination sees RSP after the pop.
            if (to_register_id(operand.mem.base) == RegisterId::RSP) {
                address += size;
            }
            break;
        case ZYDIS_MNEMONIC_XLAT:
            address += regs.get(RegisterId::RAX) & 0xFF;  // the index Zydis leaves out
            break;
        case ZYDIS_MNEMONIC_BT:
        case ZYDIS_MNEMONIC_BTC:
        case ZYDIS_MNEMONIC_BTR:
        case ZYDIS_MNEMONIC_BTS:
            // A bit number in a register is signed and can reach beyond the operand.
            if (operands.size() > 1 && operands[1].type == ZYDIS_OPERAND_TYPE_REGISTER) {
                const std::uint64_t raw = regs.get(to_register_id(operands[1].reg.value));
                const std::int64_t bit = operand.size == 16 ? static_cast<std::int16_t>(raw)
                                         : operand.size == 32
                                             ? static_cast<std::int32_t>(raw)
                                             : static_cast<std::int64_t>(raw);
                const int shift = std::countr_zero(static_cast<unsigned>(operand.size));
                address += static_cast<std::uint64_t>((bit >> shift) * static_cast<int>(size));
            }
            break;
        default: break;
    }
    address = low_bits(address, instruction.address_width);

    if (operand.mem.segment == ZYDIS_REGISTER_FS) {
        address += regs.fs_base;
    } else if (operand.mem.segment == ZYDIS_REGISTER_GS) {
        address += regs.gs_base;
    }
    return address;
}

void add_memory(const ZydisDecodedInstruction& instruction, Operands operands,
                const ZydisDecodedOperand& operand, const RegisterSet& regs,
                DecodedInstruction& out) noexcept {
    const RegisterId base = to_register_id(operand.mem.base);
    const RegisterId index = to_register_id(operand.mem.index);
    out.address_regs.add(base);
    out.address_regs.add(index);
    if (out.is_string) {
        out.write_regs.add(base);  // Zydis leaves RSI and RDI out for REPE and REPNE
    }
    if (out.memory_count == out.memory.size()) {
        return;
    }
    MemoryOperand& memory = out.memory[out.memory_count++];
    memory.base_reg = base;
    memory.index_reg = index;
    memory.scale = operand.mem.index == ZYDIS_REGISTER_NONE ? std::uint8_t{0} : operand.mem.scale;
    memory.disp = operand.mem.disp.has_displacement ? operand.mem.disp.value : 0;
    memory.size = operand.size / 8U;
    memory.is_implicit = operand.visibility == ZYDIS_OPERAND_VISIBILITY_HIDDEN;
    memory.address_known = operand.mem.type != ZYDIS_MEMOP_TYPE_VSIB;
    if (memory.address_known) {
        memory.effective_address = effective_address(instruction, operands, operand, regs);
    }
    const bool nothing_to_do = out.is_rep && out.rep_remaining == 0;
    if (operand.mem.type != ZYDIS_MEMOP_TYPE_AGEN && !only_names_memory(instruction) &&
        !nothing_to_do) {
        memory.is_read = (operand.actions & ZYDIS_OPERAND_ACTION_MASK_READ) != 0;
        memory.is_write = (operand.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) != 0;
    }
}

void read_operands(const ZydisDecodedInstruction& instruction, Operands operands,
                   const RegisterSet& regs, DecodedInstruction& out) noexcept {
    for (const ZydisDecodedOperand& operand : operands) {
        if (operand.type == ZYDIS_OPERAND_TYPE_MEMORY) {
            add_memory(instruction, operands, operand, regs, out);
        } else if (operand.type == ZYDIS_OPERAND_TYPE_REGISTER) {
            const RegisterId id = to_register_id(operand.reg.value);
            if ((operand.actions & ZYDIS_OPERAND_ACTION_MASK_READ) != 0) {
                out.value_regs.add(id);
            }
            if ((operand.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) != 0) {
                out.write_regs.add(id);
            }
        }
    }
    if (instruction.mnemonic == ZYDIS_MNEMONIC_XLAT) {
        out.address_regs.add(RegisterId::RAX);
        out.memory[0].index_reg = RegisterId::RAX;
        out.memory[0].scale = 1;
    }
    for (std::size_t i = 0; i < kTrackedRegisterCount; ++i) {
        const auto id = static_cast<RegisterId>(i);
        if (out.value_regs.contains(id) || out.address_regs.contains(id)) {
            out.read_regs.add(id);
        }
    }
}

// The condition codes 0..15 that Jcc carries in the low half of its opcode.
bool condition_holds(std::uint8_t code, std::uint64_t flags) noexcept {
    const auto flag = [flags](std::uint8_t bit) { return test_bit(flags, bit); };
    const bool less = flag(rflags_bit::SF) != flag(rflags_bit::OF);
    bool holds = false;
    switch (code >> 1) {
        case 0: holds = flag(rflags_bit::OF); break;
        case 1: holds = flag(rflags_bit::CF); break;
        case 2: holds = flag(rflags_bit::ZF); break;
        case 3: holds = flag(rflags_bit::CF) || flag(rflags_bit::ZF); break;
        case 4: holds = flag(rflags_bit::SF); break;
        case 5: holds = flag(rflags_bit::PF); break;
        case 6: holds = less; break;
        default: holds = less || flag(rflags_bit::ZF); break;
    }
    return holds != ((code & 1) != 0);  // odd codes are the negated conditions
}

bool will_branch(const ZydisDecodedInstruction& instruction, const RegisterSet& regs) noexcept {
    const std::uint64_t counter = low_bits(regs.get(RegisterId::RCX), instruction.address_width);
    const bool zero = test_bit(regs.rflags, rflags_bit::ZF);
    switch (instruction.mnemonic) {
        case ZYDIS_MNEMONIC_JRCXZ:
        case ZYDIS_MNEMONIC_JECXZ: return counter == 0;
        case ZYDIS_MNEMONIC_LOOP: return counter != 1;  // it is decremented first
        case ZYDIS_MNEMONIC_LOOPE: return counter != 1 && zero;
        case ZYDIS_MNEMONIC_LOOPNE: return counter != 1 && !zero;
        case ZYDIS_MNEMONIC_XBEGIN: return false;  // jumps only when a transaction aborts
        default:
            return condition_holds(static_cast<std::uint8_t>(instruction.opcode & 0x0F),
                                   regs.rflags);
    }
}

std::uint64_t branch_target(const ZydisDecodedInstruction& instruction, Operands operands,
                            const StepSnapshot& step, const DecodedInstruction& out) noexcept {
    ZyanU64 address = 0;
    if (!operands.empty() && operands[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE &&
        operands[0].imm.is_relative &&
        ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&instruction, &operands[0], step.prev_regs.rip,
                                              &address))) {
        return address;
    }
    if (!out.is_return && !operands.empty() && operands[0].type == ZYDIS_OPERAND_TYPE_REGISTER) {
        return step.prev_regs.get(to_register_id(operands[0].reg.value));
    }
    const MemoryOperand* source = out.memory_read();
    const bool captured = source != nullptr && step.mem_read_addr != 0 &&
                          step.mem_read_addr == source->effective_address;
    return captured ? step.mem_read_val : 0;
}

void read_control_flow(const ZydisDecodedInstruction& instruction, Operands operands,
                       const StepSnapshot& step, DecodedInstruction& out) noexcept {
    const ZydisInstructionCategory category = instruction.meta.category;
    out.is_call = category == ZYDIS_CATEGORY_CALL;
    out.is_return = category == ZYDIS_CATEGORY_RET;
    out.is_conditional_branch = category == ZYDIS_CATEGORY_COND_BR;
    out.is_branch = out.is_conditional_branch || category == ZYDIS_CATEGORY_UNCOND_BR;
    // INT 80h and INT 2Eh are the older ways into the Linux and Windows kernels.
    out.is_syscall = instruction.mnemonic == ZYDIS_MNEMONIC_SYSCALL ||
                     instruction.mnemonic == ZYDIS_MNEMONIC_SYSENTER ||
                     (instruction.mnemonic == ZYDIS_MNEMONIC_INT && !operands.empty() &&
                      (operands[0].imm.value.u == 0x80 || operands[0].imm.value.u == 0x2E));
    if (!out.is_branch && !out.is_call && !out.is_return) {
        return;
    }
    out.branch_target = branch_target(instruction, operands, step, out);
    out.branch_taken = !out.is_conditional_branch || will_branch(instruction, step.prev_regs);
    out.is_backward_loop_branch =
        out.is_conditional_branch && out.branch_target < step.prev_regs.rip;
}

}  // namespace

InstructionDecoder::InstructionDecoder() noexcept {
    (void)ZydisDecoderInit(&decoder_, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64);
    (void)ZydisFormatterInit(&formatter_, ZYDIS_FORMATTER_STYLE_INTEL);
    (void)ZydisFormatterSetProperty(&formatter_, ZYDIS_FORMATTER_PROP_HEX_UPPERCASE, ZYAN_FALSE);
    // 0x8 instead of 0x08, and addresses without leading zeros.
    for (const ZydisFormatterProperty padding :
         {ZYDIS_FORMATTER_PROP_DISP_PADDING, ZYDIS_FORMATTER_PROP_IMM_PADDING,
          ZYDIS_FORMATTER_PROP_ADDR_PADDING_ABSOLUTE}) {
        (void)ZydisFormatterSetProperty(&formatter_, padding, ZYDIS_PADDING_DISABLED);
    }
}

std::optional<DecodedInstruction> InstructionDecoder::decode(const StepSnapshot& step,
                                                             DecodeText text) const noexcept {
    ZydisDecodedInstruction instruction;
    std::array<ZydisDecodedOperand, ZYDIS_MAX_OPERAND_COUNT> storage;
    const std::size_t available =
        std::min<std::size_t>(step.instruction_len, step.instruction_bytes.size());
    if (available == 0 ||
        !ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder_, step.instruction_bytes.data(), available,
                                             &instruction, storage.data()))) {
        return std::nullopt;
    }
    const Operands operands = std::span(storage).first(instruction.operand_count);

    std::optional<DecodedInstruction> result(std::in_place);
    DecodedInstruction& out = *result;
    out.length = instruction.length;
    out.fallthrough_addr = step.prev_regs.rip + instruction.length;
    split_bytes(instruction, out);

    out.is_string = instruction.meta.category == ZYDIS_CATEGORY_STRINGOP ||
                    instruction.meta.category == ZYDIS_CATEGORY_IOSTRINGOP;
    if (out.is_string) {
        out.is_rep = (instruction.attributes & (ZYDIS_ATTRIB_HAS_REP | ZYDIS_ATTRIB_HAS_REPE |
                                                ZYDIS_ATTRIB_HAS_REPNE)) != 0;
        out.string_backward = test_bit(step.prev_regs.rflags, rflags_bit::DF);
        out.element_size = instruction.operand_width / 8U;
    }
    if (out.is_rep) {
        out.counter_mask = low_bits(~std::uint64_t{0}, instruction.address_width);
        out.rep_remaining = step.prev_regs.get(RegisterId::RCX) & out.counter_mask;
    }
    read_operands(instruction, operands, step.prev_regs, out);
    read_control_flow(instruction, operands, step, out);

    if (text == DecodeText::Format &&
        !ZYAN_SUCCESS(ZydisFormatterFormatInstruction(
            &formatter_, &instruction, storage.data(), instruction.operand_count_visible,
            out.text.data(), out.text.size(), step.prev_regs.rip, nullptr))) {
        out.text[0] = '\0';
    }
    return result;
}

}  // namespace tashdeb
