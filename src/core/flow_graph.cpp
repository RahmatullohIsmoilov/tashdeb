#include "core/flow_graph.hpp"

#include <algorithm>

namespace tashdeb {
namespace {

void add(StepFlowPlan& plan, const DataTransferEdge& edge) noexcept {
    if (plan.count < plan.storage.size()) {
        plan.storage[plan.count++] = edge;
    }
}

void add_fetch(StepFlowPlan& plan, const StepSnapshot& step, std::uint32_t length) noexcept {
    for (std::uint32_t offset = 0; offset < length; offset += 8) {
        DataTransferEdge edge{TransferKind::FETCH, FlowNode::Memory, FlowNode::Decoder,
                              RegisterId::MEMORY};
        edge.address = step.prev_regs.rip + offset;
        edge.size = std::min<std::uint32_t>(length - offset, 8);
        for (std::uint32_t i = 0; i < edge.size; ++i) {
            edge.value |= std::uint64_t{step.instruction_bytes[offset + i]} << (i * 8);
        }
        add(plan, edge);
    }
}

void add_register_read(StepFlowPlan& plan, RegisterId reg, FlowNode to,
                       std::uint64_t value) noexcept {
    DataTransferEdge edge{TransferKind::READ_SRC, FlowNode::Register, to, reg};
    edge.value = value;
    add(plan, edge);
}

void add_sources(StepFlowPlan& plan, const StepSnapshot& step,
                 const DecodedInstruction& instruction) noexcept {
    for (std::size_t i = 0; i < kTrackedRegisterCount; ++i) {
        const auto reg = static_cast<RegisterId>(i);
        // While an instruction runs, RIP already points behind it.
        const std::uint64_t value =
            reg == RegisterId::RIP ? instruction.fallthrough_addr : step.prev_regs.get(reg);
        if (instruction.address_regs.contains(reg)) {
            add_register_read(plan, reg, FlowNode::Agu, value);
        }
        if (instruction.value_regs.contains(reg)) {
            add_register_read(plan, reg, FlowNode::Alu, value);
        }
    }
    for (const MemoryOperand& memory : instruction.memory_operands()) {
        if (!memory.is_read) {
            continue;
        }
        DataTransferEdge edge{TransferKind::READ_SRC, FlowNode::Memory, FlowNode::Alu,
                              RegisterId::MEMORY};
        edge.address = memory.effective_address;
        edge.size = memory.size;
        edge.value_known = memory.address_known && step.mem_read_addr != 0 &&
                           step.mem_read_addr == memory.effective_address;
        edge.value = edge.value_known ? step.mem_read_val : 0;
        add(plan, edge);
    }
}

void add_results(StepFlowPlan& plan, const StepSnapshot& step,
                 const DecodedInstruction& instruction) noexcept {
    // Only LEA has a memory operand that it neither reads nor writes, yet a result.
    const bool from_agu = instruction.memory_count == 1 && !instruction.has_mem_read() &&
                          !instruction.has_mem_write() && instruction.value_regs.empty();
    for (std::size_t i = 0; i < kTrackedRegisterCount; ++i) {
        const auto reg = static_cast<RegisterId>(i);
        // The kernel returns values in registers that SYSCALL itself does not name.
        const bool set_by_kernel = instruction.is_syscall && reg != RegisterId::RFLAGS &&
                                   step.flipped_bits(reg) != 0;
        if (reg == RegisterId::RFLAGS || (!instruction.write_regs.contains(reg) && !set_by_kernel)) {
            continue;
        }
        DataTransferEdge edge{TransferKind::WRITE_DST, from_agu ? FlowNode::Agu : FlowNode::Alu,
                              FlowNode::Register, reg};
        edge.value = step.curr_regs.get(reg);
        edge.flipped_mask = step.flipped_bits(reg);
        add(plan, edge);
    }
    for (const MemoryOperand& memory : instruction.memory_operands()) {
        if (!memory.is_write) {
            continue;
        }
        DataTransferEdge edge{TransferKind::WRITE_DST, FlowNode::Alu, FlowNode::Memory,
                              RegisterId::MEMORY};
        edge.address = memory.effective_address;
        edge.size = memory.size;
        edge.value_known = memory.address_known && step.mem_write_addr != 0 &&
                           step.mem_write_addr == memory.effective_address;
        if (edge.value_known) {
            edge.value = step.mem_write_val;
            edge.flipped_mask = step.flipped_bits(RegisterId::MEMORY);
        }
        add(plan, edge);
    }
    if (instruction.write_regs.contains(RegisterId::RFLAGS)) {
        DataTransferEdge edge{TransferKind::FLAG_UPDATE, FlowNode::Alu, FlowNode::Register,
                              RegisterId::RFLAGS};
        edge.value = step.curr_regs.rflags;
        edge.flipped_mask = step.flipped_bits(RegisterId::RFLAGS);
        add(plan, edge);
    }
}

}  // namespace

StepFlowPlan build_flow_plan(const StepSnapshot& step,
                             const DecodedInstruction& instruction) noexcept {
    StepFlowPlan plan;
    if (step.is_native_run || instruction.length == 0) {
        return plan;
    }
    add_fetch(plan, step, std::min<std::uint32_t>(instruction.length, kMaxInstructionBytes));
    add_sources(plan, step, instruction);
    add_results(plan, step, instruction);
    return plan;
}

}  // namespace tashdeb
