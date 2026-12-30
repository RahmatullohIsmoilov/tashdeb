#include "backend/target_view.hpp"

#include <algorithm>
#include <span>

namespace tashdeb {
namespace {

constexpr std::uint64_t kPage = 4096;

// read_memory() is all or nothing, so a page that is not mapped must not spoil its
// neighbour. on_piece(offset, size) is called for each part that was read.
template <typename OnPiece>
void read_by_page(const IDebugBackend& backend, std::uint64_t address,
                  std::span<std::uint8_t> out, OnPiece on_piece) {
    for (std::size_t offset = 0; offset < out.size();) {
        const std::uint64_t at = address + offset;
        const std::size_t size = std::min(out.size() - offset,
                                          static_cast<std::size_t>(kPage - at % kPage));
        if (backend.read_memory(at, out.subspan(offset, size))) {
            on_piece(offset, size);
        }
        offset += size;
    }
}

void read_window(const IDebugBackend& backend, MemoryWindow& window) {
    window.readable = 0;
    window.bytes = {};
    if (window.pinned_size == 0) {
        return;
    }
    read_by_page(backend, window.base, window.bytes, [&](std::size_t offset, std::size_t size) {
        const std::uint64_t ones = size >= 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << size) - 1;
        window.readable |= ones << offset;
    });
}

void read_code_around(const IDebugBackend& backend, std::uint64_t rip, TargetView& view) {
    std::uint64_t first = rip - std::min<std::uint64_t>(rip, TargetView::kCodeBefore);
    std::uint64_t last = first + TargetView::kCodeSize;
    const auto [user_first, user_last] = backend.user_code_range();
    if (rip >= user_first && rip < user_last) {
        // What surrounds the program's code is data and would decode to nonsense.
        // The entry point is a certain start of an instruction, which is worth more
        // than the few lines in front of it: a tiny program has its file header there.
        first = std::max(first, view.entry <= rip ? std::max(user_first, view.entry) : user_first);
        last = std::min(last, user_last);
    }
    view.code_base = first;
    view.code_size = 0;
    const auto out = std::span(view.code).first(static_cast<std::size_t>(last - first));
    const auto rip_offset = static_cast<std::size_t>(rip - first);
    std::size_t begin = 0;
    std::size_t end = 0;
    read_by_page(backend, first, out, [&](std::size_t offset, std::size_t size) {
        if (offset != end) {
            begin = offset;  // the page before is missing
        }
        end = offset + size;
    });
    if (rip_offset >= begin && rip_offset < end) {
        std::copy(view.code.begin() + static_cast<std::ptrdiff_t>(begin),
                  view.code.begin() + static_cast<std::ptrdiff_t>(end), view.code.begin());
        view.code_base = first + begin;
        view.code_size = end - begin;
    }
}

}  // namespace

void MemoryWindow::pin(std::uint64_t address, std::uint32_t size) noexcept {
    const std::size_t wanted = std::clamp<std::size_t>(size, 1, 16);
    const std::size_t index = index_of(address);
    if (pinned_size == 0 || index + wanted > kSize) {
        const std::uint64_t row = address & ~std::uint64_t{15};
        base = row - std::min<std::uint64_t>(row, 16);
    }
    pinned = address;
    pinned_size = std::max(size, 1U);
}

void capture_view(IDebugBackend& backend, const StepRecorder& recorder, TargetView& view) {
    const auto registers = backend.registers();
    if (!registers) {
        return;
    }
    const auto upcoming = recorder.look_ahead(backend);
    if (upcoming) {
        view.next = upcoming->step;
        view.next.instruction_len = upcoming->instruction.length;
        const auto operands = upcoming->instruction.memory_operands();
        // The destination if there is one: it is what changes.
        const MemoryOperand* operand = upcoming->instruction.memory_write();
        if (operand == nullptr && !operands.empty()) {
            operand = &operands.front();
        }
        if (operand != nullptr && operand->address_known) {
            view.operand.pin(operand->effective_address, operand->size);
        }
    } else {
        view.next = {};
        view.next.prev_regs = *registers;
    }
    view.stack.pin(registers->get(RegisterId::RSP), 8);
    read_window(backend, view.stack);
    read_window(backend, view.operand);
    read_code_around(backend, registers->rip, view);
}

}  // namespace tashdeb
