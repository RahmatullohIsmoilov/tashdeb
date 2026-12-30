// Checks the decoder and the flow graph on single instructions, without a process.
// test_backend compares them with what the CPU really does.
#include "core/decoder.hpp"
#include "core/flow_graph.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <random>
#include <string_view>

using namespace tashdeb;

namespace {

int g_checks = 0;
int g_failures = 0;

bool check(bool ok, const char* expression, int line) {
    ++g_checks;
    if (!ok) {
        ++g_failures;
        std::printf("FAIL test_decoder.cpp:%d: %s\n", line, expression);
    }
    return ok;
}

#define CHECK(expression) check((expression), #expression, __LINE__)

using enum RegisterId;

constexpr std::uint64_t kRip = 0x401000;
constexpr std::uint64_t kStack = 0x7FFF'0000;
const InstructionDecoder g_decoder;

StepSnapshot step_of(std::initializer_list<int> bytes) {
    StepSnapshot step;
    std::ranges::transform(bytes, step.instruction_bytes.begin(),
                           [](int byte) { return static_cast<std::uint8_t>(byte); });
    step.instruction_len = static_cast<std::uint8_t>(bytes.size());
    step.prev_regs.rip = kRip;
    step.prev_regs.set(RAX, 0x1'0000'00F0);
    step.prev_regs.set(RCX, 3);
    step.prev_regs.set(RBX, 0x5000);
    step.prev_regs.set(RSP, kStack);
    step.prev_regs.set(RBP, kStack + 0x40);
    step.prev_regs.set(RSI, 0x6000);
    step.prev_regs.set(RDI, 0x7000);
    step.prev_regs.fs_base = 0x10'0000;
    step.prev_regs.gs_base = 0x20'0000;
    step.curr_regs = step.prev_regs;
    step.curr_regs.rip += bytes.size();
    return step;
}

DecodedInstruction decode(const StepSnapshot& step) {
    const auto result = g_decoder.decode(step);
    CHECK(result.has_value());
    return result.value_or(DecodedInstruction{});
}
DecodedInstruction decode(std::initializer_list<int> bytes) { return decode(step_of(bytes)); }

RegisterMask mask(std::initializer_list<RegisterId> ids) {
    RegisterMask result;
    for (const RegisterId id : ids) {
        result.add(id);
    }
    return result;
}

void test_bytes_and_text() {
    // lock add qword ptr fs:[rbx+rcx*8+0x12345678], 0x11
    const auto all = decode({0x64, 0xF0, 0x48, 0x83, 0x84, 0xCB, 0x78, 0x56, 0x34, 0x12, 0x11});
    CHECK((all.prefixes == ByteRange{0, 3}));  // FS, LOCK and REX.W
    CHECK((all.opcode == ByteRange{3, 1}));
    CHECK((all.modrm == ByteRange{4, 1}));
    CHECK((all.sib == ByteRange{5, 1}));
    CHECK((all.displacement == ByteRange{6, 4}));
    CHECK((all.immediate == ByteRange{10, 1}));
    CHECK(all.length == 11);

    const auto add = decode({0x48, 0x03, 0x44, 0x8B, 0x08});
    CHECK(std::string_view(add.text.data()) == "add rax, [rbx+rcx*4+0x8]");
    CHECK(std::string_view(decode({0x75, 0xFE}).text.data()) == "jnz 0x401000");

    const auto enter = decode({0xC8, 0x10, 0x00, 0x00});  // two immediates
    CHECK((enter.immediate == ByteRange{1, 3}));
    const auto pfadd = decode({0x0F, 0x0F, 0x03, 0x9E});  // the opcode ends the instruction
    CHECK((pfadd.opcode == ByteRange{0, 2}));
    CHECK((pfadd.immediate == ByteRange{3, 1}));

    CHECK(!g_decoder.decode(StepSnapshot{}));    // nothing ran
    CHECK(!g_decoder.decode(step_of({0x06})));   // not valid in 64-bit code
    CHECK(!g_decoder.decode(step_of({0x48})));   // cut off
    const auto quiet = g_decoder.decode(step_of({0x90}), DecodeText::Skip);
    CHECK(quiet && quiet->text[0] == '\0');
}

void test_registers() {
    const auto add = decode({0x48, 0x03, 0x44, 0x8B, 0x08});  // add rax, [rbx+rcx*4+8]
    CHECK(add.read_regs == mask({RAX, RBX, RCX}));
    CHECK(add.value_regs == mask({RAX}));
    CHECK(add.address_regs == mask({RBX, RCX}));
    CHECK(add.write_regs == mask({RAX, RFLAGS}));

    const auto mul = decode({0x49, 0xF7, 0xE0});  // mul r8: RAX and RDX are implicit
    CHECK(mul.read_regs == mask({RAX, R8}));
    CHECK(mul.write_regs == mask({RAX, RDX, RFLAGS}));

    const auto high = decode({0x88, 0xE3});  // mov bl, ah
    CHECK(high.read_regs == mask({RAX}));
    CHECK(high.write_regs.contains(RBX));

    const auto push = decode({0x50});
    CHECK(push.read_regs == mask({RAX, RSP}));
    CHECK(push.write_regs == mask({RSP}));
    CHECK(decode({0x9C}).read_regs.contains(RFLAGS));  // pushfq
    CHECK(decode({0x75, 0x02}).read_regs.contains(RFLAGS));
    CHECK(decode({0x75, 0x02}).write_regs == mask({RIP}));
    CHECK(decode({0x66, 0x0F, 0x6F, 0xC1}).read_regs.empty());  // movdqa xmm0, xmm1
}

std::uint64_t address_of(std::initializer_list<int> bytes) {
    const auto instruction = decode(bytes);
    CHECK(instruction.memory_count >= 1 && instruction.memory[0].address_known);
    return instruction.memory[0].effective_address;
}

void test_addresses() {
    // mov rax, [rbx+rcx*8+0x10]
    const auto load = decode({0x48, 0x8B, 0x44, 0xCB, 0x10});
    CHECK(load.has_mem_read() && !load.has_mem_write());
    CHECK(load.memory[0].base_reg == RBX && load.memory[0].index_reg == RCX);
    CHECK(load.memory[0].scale == 8 && load.memory[0].disp == 0x10);
    CHECK(load.memory[0].size == 8);
    CHECK(load.memory[0].effective_address == 0x5000 + 3 * 8 + 0x10);

    CHECK(address_of({0x48, 0x8B, 0x43, 0xF8}) == 0x5000 - 8);  // [rbx-8]
    // [rip+0x20] counts from the next instruction.
    CHECK(address_of({0x48, 0x8B, 0x05, 0x20, 0, 0, 0}) == kRip + 7 + 0x20);
    CHECK(decode({0x48, 0x8B, 0x05, 0x20, 0, 0, 0}).memory[0].base_reg == RIP);
    CHECK(address_of({0x64, 0x48, 0x8B, 0x04, 0x25, 0x28, 0, 0, 0}) == 0x10'0028);  // fs:[0x28]
    CHECK(address_of({0x64, 0x48, 0x8B, 0x04, 0x25, 0xF8, 0xFF, 0xFF, 0xFF}) ==
          0x10'0000 - 8);                                             // fs:[-8]
    CHECK(address_of({0x65, 0x48, 0x8B, 0x03}) == 0x20'5000);         // gs:[rbx]
    CHECK(address_of({0x67, 0x8B, 0x00}) == 0xF0);                    // [eax]
    CHECK(address_of({0xD7}) == 0x5000 + 0xF0);                       // xlat: [rbx+al]

    // The bit number in a register reaches beyond the operand, also downwards.
    auto bt = step_of({0x48, 0x0F, 0xA3, 0x0B});  // bt [rbx], rcx
    bt.prev_regs.set(RCX, 130);
    CHECK(decode(bt).memory[0].effective_address == 0x5000 + 16);
    bt.prev_regs.set(RCX, ~std::uint64_t{0});
    CHECK(decode(bt).memory[0].effective_address == 0x5000 - 8);

    // LEA, NOP and prefetches name memory without touching it.
    for (const StepSnapshot& step : {step_of({0x48, 0x8D, 0x43, 0x08}),
                                     step_of({0x0F, 0x1F, 0x43, 0x08}),
                                     step_of({0x0F, 0x18, 0x4B, 0x08})}) {
        const auto instruction = decode(step);
        CHECK(!instruction.has_mem_read() && !instruction.has_mem_write());
        CHECK(instruction.memory[0].effective_address == 0x5008);
    }
    // vpgatherdd xmm0, [rbx+xmm2], xmm1 reads four addresses.
    const auto gather = decode({0xC4, 0xE2, 0x71, 0x90, 0x04, 0x13});
    CHECK(gather.has_mem_read() && !gather.memory[0].address_known);
}

void test_stack() {
    const auto write_at = [](const DecodedInstruction& instruction) {
        const MemoryOperand* write = instruction.memory_write();
        return CHECK(write != nullptr) ? write->effective_address : 0;
    };
    const auto read_at = [](const DecodedInstruction& instruction) {
        const MemoryOperand* read = instruction.memory_read();
        return CHECK(read != nullptr) ? read->effective_address : 0;
    };
    CHECK(write_at(decode({0x50})) == kStack - 8);               // push rax
    CHECK(write_at(decode({0x66, 0x50})) == kStack - 2);         // push ax
    CHECK(write_at(decode({0x67, 0x50})) == kStack - 8);         // the prefix does not matter
    CHECK(write_at(decode({0xE8, 0, 0, 0, 0})) == kStack - 8);   // call
    CHECK(write_at(decode({0xC8, 0x10, 0, 0})) == kStack - 8);   // enter
    CHECK(read_at(decode({0x58})) == kStack);                    // pop rax
    CHECK(read_at(decode({0xC3})) == kStack);                    // ret
    CHECK(read_at(decode({0xC9})) == kStack + 0x40);             // leave reads [rbp]

    const auto push_memory = decode({0xFF, 0x33});  // push [rbx]
    CHECK(read_at(push_memory) == 0x5000);
    CHECK(write_at(push_memory) == kStack - 8);
    const auto pop_memory = decode({0x8F, 0x44, 0x24, 0x10});  // pop [rsp+0x10]
    CHECK(read_at(pop_memory) == kStack);
    CHECK(write_at(pop_memory) == kStack + 8 + 0x10);
}

void test_rep() {
    const auto movs = decode({0xF3, 0x48, 0xA5});  // rep movsq
    CHECK(movs.is_rep && movs.is_string && !movs.string_backward);
    CHECK(movs.element_size == 8 && movs.rep_remaining == 3);
    CHECK(movs.has_mem_read() && movs.memory_read()->effective_address == 0x6000);
    CHECK(movs.has_mem_write() && movs.memory_write()->effective_address == 0x7000);

    auto step = step_of({0xF3, 0xA6});  // repe cmpsb
    step.prev_regs.rflags = std::uint64_t{1} << rflags_bit::DF;
    const auto cmps = decode(step);
    CHECK(cmps.is_rep && cmps.string_backward);
    CHECK(cmps.write_regs == mask({RCX, RSI, RDI, RFLAGS}));
    CHECK(cmps.memory_count == 2 && cmps.memory[0].is_read && cmps.memory[1].is_read);
    step.curr_regs.set(RCX, 1);
    CHECK(cmps.iterations_between(step.prev_regs, step.curr_regs) == 2);

    step.prev_regs.set(RCX, 0);
    const auto nothing = decode(step);
    CHECK(nothing.is_rep && !nothing.has_mem_read() && !nothing.has_mem_write());

    auto narrow = step_of({0x67, 0xF3, 0xAA});  // rep stosb with ECX and EDI
    narrow.prev_regs.set(RCX, 0xFFFF'FFFF'0000'0002);
    narrow.prev_regs.set(RDI, 0x1'0000'7000);
    CHECK(decode(narrow).rep_remaining == 2);
    CHECK(decode(narrow).memory_write()->effective_address == 0x7000);

    const auto single = decode({0xA4});  // movsb
    CHECK(single.is_string && !single.is_rep);
    CHECK(!decode({0xF3, 0xC3}).is_rep);  // "rep ret" is only a padded ret
    CHECK(!decode({0xF3, 0x90}).is_rep);  // pause
}

void test_control_flow() {
    const auto backward = decode({0x75, 0xF0});
    CHECK(backward.is_branch && backward.is_conditional_branch);
    CHECK(backward.is_backward_loop_branch && backward.branch_taken);
    CHECK(backward.branch_target == kRip + 2 - 0x10);
    CHECK(backward.fallthrough_addr == kRip + 2);
    CHECK(!decode({0x75, 0x10}).is_backward_loop_branch);
    CHECK(!decode({0xEB, 0xF0}).is_backward_loop_branch);  // unconditional
    CHECK(decode({0xEB, 0xF0}).branch_taken);
    CHECK(decode({0x0F, 0x85, 0, 0xFF, 0xFF, 0xFF}).is_backward_loop_branch);

    // All 16 conditions for every combination of the flags they use.
    for (int code = 0; code < 16; ++code) {
        for (unsigned bits = 0; bits < 32; ++bits) {
            const bool cf = (bits & 1) != 0, zf = (bits & 2) != 0, sf = (bits & 4) != 0;
            const bool of = (bits & 8) != 0, pf = (bits & 16) != 0;
            const bool expected[16] = {of, !of, cf,       !cf,        zf,       !zf,
                                       cf || zf, !cf && !zf, sf, !sf, pf, !pf,
                                       sf != of, sf == of, zf || sf != of, !zf && sf == of};
            auto step = step_of({0x70 + code, 0x10});
            step.prev_regs.rflags =
                (std::uint64_t{cf} << rflags_bit::CF) | (std::uint64_t{zf} << rflags_bit::ZF) |
                (std::uint64_t{sf} << rflags_bit::SF) | (std::uint64_t{of} << rflags_bit::OF) |
                (std::uint64_t{pf} << rflags_bit::PF);
            CHECK(decode(step).branch_taken == expected[code]);
        }
    }

    auto loop = step_of({0xE2, 0xF0});
    CHECK(decode(loop).branch_taken && decode(loop).is_backward_loop_branch);
    loop.prev_regs.set(RCX, 1);
    CHECK(!decode(loop).branch_taken);
    auto jrcxz = step_of({0xE3, 0x10});
    CHECK(!decode(jrcxz).branch_taken);
    jrcxz.prev_regs.set(RCX, 0);
    CHECK(decode(jrcxz).branch_taken);

    const auto call = decode({0xE8, 0x10, 0, 0, 0});
    CHECK(call.is_call && !call.is_branch && call.branch_target == kRip + 5 + 0x10);
    CHECK(decode({0xFF, 0xE3}).branch_target == 0x5000);  // jmp rbx
    auto indirect = step_of({0xFF, 0x23});                // jmp [rbx]
    CHECK(decode(indirect).branch_target == 0);
    indirect.mem_read_addr = 0x5000;
    indirect.mem_read_val = 0x1234;
    CHECK(decode(indirect).branch_target == 0x1234);
    auto ret = step_of({0xC3});
    ret.mem_read_addr = kStack;
    ret.mem_read_val = 0x4321;
    CHECK(decode(ret).is_return && decode(ret).branch_target == 0x4321);

    CHECK(decode({0x0F, 0x05}).is_syscall);
    CHECK(decode({0xCD, 0x2E}).is_syscall);
    CHECK(!decode({0xCD, 0x03}).is_syscall);
}

const DataTransferEdge* find_edge(const StepFlowPlan& plan, TransferKind kind, RegisterId reg) {
    const auto edges = plan.edges();
    const auto found = std::ranges::find_if(edges, [&](const DataTransferEdge& edge) {
        return edge.kind == kind && edge.reg == reg;
    });
    return found == edges.end() ? nullptr : &*found;
}

void test_flow_plan() {
    using enum TransferKind;
    auto step = step_of({0x48, 0x01, 0x03});  // add [rbx], rax
    step.mem_read_addr = step.mem_write_addr = 0x5000;
    step.mem_read_val = 0x0F;
    step.mem_write_val = 0x1'0000'00FF;
    step.mem_access_size = 8;
    step.curr_regs.rflags = 0x4;
    const auto plan = build_flow_plan(step, decode(step));
    CHECK(plan.count == 6);
    const auto* fetch = find_edge(plan, FETCH, MEMORY);
    CHECK(fetch && fetch->value == 0x030148 && fetch->address == kRip && fetch->size == 3);
    const auto* base = find_edge(plan, READ_SRC, RBX);
    CHECK(base && base->to == FlowNode::Agu && base->value == 0x5000 && base->flipped_mask == 0);
    const auto* source = find_edge(plan, READ_SRC, RAX);
    CHECK(source && source->to == FlowNode::Alu && source->value == 0x1'0000'00F0);
    const auto* load = find_edge(plan, READ_SRC, MEMORY);
    CHECK(load && load->value_known && load->value == 0x0F && load->address == 0x5000);
    const auto* store = find_edge(plan, WRITE_DST, MEMORY);
    CHECK(store && store->value == 0x1'0000'00FF && store->flipped_mask == 0x1'0000'00F0);
    const auto* flags = find_edge(plan, FLAG_UPDATE, RFLAGS);
    CHECK(flags && flags->value == 4 && flags->flipped_mask == 4);

    auto lea = step_of({0x48, 0x8D, 0x43, 0x08});  // lea rax, [rbx+8]
    lea.curr_regs.set(RAX, 0x5008);
    const auto lea_plan = build_flow_plan(lea, decode(lea));
    const auto* result = find_edge(lea_plan, WRITE_DST, RAX);
    CHECK(result && result->from == FlowNode::Agu && result->value == 0x5008);
    CHECK(result && result->flipped_mask == (0x1'0000'00F0 ^ 0x5008));
    CHECK(!find_edge(lea_plan, READ_SRC, MEMORY) && !find_edge(lea_plan, FLAG_UPDATE, RFLAGS));

    // A value that was not captured is marked, not shown as 0.
    const auto uncaptured = step_of({0x48, 0x8B, 0x03});  // mov rax, [rbx]
    const auto uncaptured_plan = build_flow_plan(uncaptured, decode(uncaptured));
    const auto* unknown = find_edge(uncaptured_plan, READ_SRC, MEMORY);
    CHECK(unknown && !unknown->value_known);

    auto syscall = step_of({0x0F, 0x05});
    syscall.curr_regs.set(RAX, 42);
    const auto syscall_plan = build_flow_plan(syscall, decode(syscall));
    CHECK(find_edge(syscall_plan, WRITE_DST, RAX));  // the kernel's result

    step.is_native_run = true;
    CHECK(build_flow_plan(step, decode(step)).count == 0);
}

// Whatever the bytes are: the parts tile the instruction and nothing overflows.
void test_random_bytes() {
    std::mt19937_64 random(1);
    std::uint64_t decoded = 0;
    std::uint64_t bad = 0;
    for (int i = 0; i < 300'000; ++i) {
        StepSnapshot step;
        for (auto& byte : step.instruction_bytes) {
            byte = static_cast<std::uint8_t>(random());
        }
        for (auto& value : step.prev_regs.gpr) {
            value = random();
        }
        step.instruction_len = kMaxInstructionBytes;
        const auto result = g_decoder.decode(step);
        if (!result) {
            continue;
        }
        ++decoded;
        unsigned next = 0;
        bool ok = result->text[0] != '\0';
        for (const ByteRange part : {result->prefixes, result->opcode, result->modrm, result->sib,
                                     result->displacement, result->immediate}) {
            ok = ok && (part.size == 0 || part.offset == next);
            next += part.size;
        }
        const auto plan = build_flow_plan(step, *result);
        ok = ok && next == result->length && result->opcode.size != 0 && plan.count >= 1 &&
             plan.count < StepFlowPlan::kMaxEdges;
        if (!ok && ++bad <= 10) {
            std::printf("  bad parts: %s\n", result->text.data());
        }
    }
    CHECK(decoded > 100'000);
    CHECK(bad == 0);
}

}  // namespace

int main() {
    test_bytes_and_text();
    test_registers();
    test_addresses();
    test_stack();
    test_rep();
    test_control_flow();
    test_flow_plan();
    test_random_bytes();
    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
