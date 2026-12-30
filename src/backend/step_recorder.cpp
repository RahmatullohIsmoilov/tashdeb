#include "backend/step_recorder.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <span>

namespace tashdeb {
namespace {

// The first 8 bytes at most. Both supported systems are little-endian.
std::optional<std::uint64_t> read_value(const IDebugBackend& backend,
                                        const MemoryOperand& operand) {
    std::array<std::uint8_t, 8> bytes{};
    const std::size_t size = std::min<std::size_t>(operand.size, bytes.size());
    if (!operand.address_known || size == 0 ||
        !backend.read_memory(operand.effective_address, std::span(bytes).first(size))) {
        return std::nullopt;
    }
    std::uint64_t value = 0;
    std::memcpy(&value, bytes.data(), sizeof(value));
    return value;
}

// Fewer than 15 bytes are readable at the end of the last mapped page.
std::uint8_t read_code(const IDebugBackend& backend, std::uint64_t addr,
                       std::span<std::uint8_t> buffer) {
    if (backend.read_memory(addr, buffer)) {
        return static_cast<std::uint8_t>(buffer.size());
    }
    const auto to_page_end = static_cast<std::size_t>(4096 - (addr & 4095));
    if (to_page_end < buffer.size() && backend.read_memory(addr, buffer.first(to_page_end))) {
        return static_cast<std::uint8_t>(to_page_end);
    }
    return 0;
}

}  // namespace

std::optional<StepRecorder::Upcoming> StepRecorder::look_ahead(IDebugBackend& backend) const {
    const auto registers = backend.registers();
    if (!registers) {
        return std::nullopt;
    }
    StepSnapshot step;
    step.prev_regs = *registers;
    step.instruction_len = read_code(backend, registers->rip, step.instruction_bytes);
    const auto instruction = decoder_.decode(step, DecodeText::Skip);
    if (!instruction) {
        return std::nullopt;
    }
    if (const MemoryOperand* source = instruction->memory_read()) {
        if (const auto value = read_value(backend, *source)) {
            step.mem_read_addr = source->effective_address;
            step.mem_read_val = *value;
            step.mem_access_size = source->size;
        }
    }
    return Upcoming{step, *instruction};
}

void StepRecorder::complete(const IDebugBackend& backend, const Upcoming& before,
                            StepSnapshot& out) {
    if (before.instruction.is_rep) {
        out.rep_count = before.instruction.iterations_between(out.prev_regs, out.curr_regs);
        if (out.rep_count == 0) {
            return;
        }
    }
    out.mem_read_addr = before.step.mem_read_addr;
    out.mem_read_val = before.step.mem_read_val;
    out.mem_access_size = before.step.mem_access_size;
    if (const MemoryOperand* destination = before.instruction.memory_write()) {
        if (const auto value = read_value(backend, *destination)) {
            out.mem_write_addr = destination->effective_address;
            out.mem_write_val = *value;
            out.mem_access_size = destination->size;
        }
    }
}

bool StepRecorder::step(IDebugBackend& backend, StepSnapshot& out, std::string& err) const {
    const auto before = look_ahead(backend);
    if (!backend.step_instruction(out, err)) {
        return false;
    }
    // Length 0: a signal or exception handler was entered and the instruction did not run.
    if (before && out.instruction_len != 0 && out.prev_regs.rip == before->step.prev_regs.rip) {
        const DecodedInstruction& instruction = before->instruction;
        const bool sets_rip = instruction.is_rep || instruction.is_syscall ||
                              instruction.write_regs.contains(RegisterId::RIP);
        if (!sets_rip && out.curr_regs.rip != instruction.fallthrough_addr) {
            out.is_native_run = true;
        } else {
            complete(backend, *before, out);
        }
    }
    return true;
}

StopReason StepRecorder::run_until_address(IDebugBackend& backend, const RunRequest& request,
                                           StepSnapshot& out, std::string& err) const {
    const bool is_main_thread =
        request.thread_id == 0 || request.thread_id == backend.main_thread_id();
    const auto before = is_main_thread ? look_ahead(backend) : std::nullopt;
    const StopReason reason = backend.run_until_address(request, out, err);
    // A pause or a crash can end the run inside the REP instruction.
    const std::uint64_t rip = out.curr_regs.rip;
    if (before && before->instruction.is_rep &&
        request.break_addr == before->instruction.fallthrough_addr && backend.is_running() &&
        (rip == request.break_addr || rip == before->step.prev_regs.rip)) {
        complete(backend, *before, out);
    } else {
        out.is_native_run = true;
    }
    return reason;
}

bool continues_rep(const StepSnapshot& entry, const StepSnapshot& next) noexcept {
    // RIP leaves a REP instruction only after the last iteration.
    return entry.rep_count != 0 && next.rep_count != 0 && !entry.is_native_run &&
           entry.thread_id == next.thread_id && entry.curr_regs.rip == entry.prev_regs.rip &&
           next.prev_regs.rip == entry.prev_regs.rip;
}

void merge_rep(StepSnapshot& entry, const StepSnapshot& next) noexcept {
    entry.curr_regs = next.curr_regs;
    entry.rep_count += next.rep_count;
}

}  // namespace tashdeb
