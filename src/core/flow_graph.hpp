#pragma once

#include "core/cpu_state.hpp"
#include "core/decoder.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace tashdeb {

enum class TransferKind : std::uint8_t {
    FETCH,        // instruction bytes from memory to the decoder
    READ_SRC,     // a source register or memory value into the ALU or AGU
    WRITE_DST,    // a result into a register or memory
    FLAG_UPDATE,  // the new RFLAGS
};

enum class FlowNode : std::uint8_t {
    Memory,
    Register,
    Decoder,
    Agu,  // address generation unit: computes the addresses of memory operands
    Alu,  // stands for every execution unit
};

// One value travelling between two nodes.
struct DataTransferEdge {
    TransferKind kind = TransferKind::FETCH;
    FlowNode from = FlowNode::Memory;
    FlowNode to = FlowNode::Memory;
    RegisterId reg = RegisterId::NONE;  // MEMORY if a memory value moves
    bool value_known = true;     // false: the access happened, but its value was not captured
    std::uint32_t size = 8;      // bytes moved; value holds at most the first 8
    std::uint64_t address = 0;   // of the memory value
    std::uint64_t value = 0;
    std::uint64_t flipped_mask = 0;  // bits that this write changed; always 0 for reads
};

// Everything one step moved, in the order Fetch, sources, results, flags.
struct StepFlowPlan {
    // Two fetches, 17 address and 18 value registers, three memory reads and writes,
    // 17 results and the flags always fit.
    static constexpr std::size_t kMaxEdges = 64;

    std::array<DataTransferEdge, kMaxEdges> storage{};
    std::size_t count = 0;

    [[nodiscard]] std::span<const DataTransferEdge> edges() const noexcept {
        return std::span(storage).first(count);
    }
};

// Allocates nothing. The plan is empty for a native run, which covers many
// instructions. A collapsed REP run is drawn as one instruction.
[[nodiscard]] StepFlowPlan build_flow_plan(const StepSnapshot& step,
                                           const DecodedInstruction& instruction) noexcept;

}  // namespace tashdeb
