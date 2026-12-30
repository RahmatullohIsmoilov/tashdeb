#include "core/cpu_state.hpp"

#include <cstdio>

using namespace tashdeb;

namespace {

int g_checks = 0;
int g_failures = 0;

void check(bool ok, const char* expression, int line) {
    ++g_checks;
    if (!ok) {
        ++g_failures;
        std::printf("FAIL test_cpu_state.cpp:%d: %s\n", line, expression);
    }
}

// Not assert(): these must also run in Release builds.
#define CHECK(expression) check((expression), #expression, __LINE__)

constexpr std::uint64_t kAllOnes = ~std::uint64_t{0};

StepSnapshot step_with(RegisterId reg, std::uint64_t before, std::uint64_t after) {
    StepSnapshot step;
    step.prev_regs.set(reg, before);
    step.curr_regs.set(reg, after);
    return step;
}

void test_register_set() {
    RegisterSet regs;
    for (std::size_t i = 0; i < kTrackedRegisterCount; ++i) {
        regs.set(static_cast<RegisterId>(i), 0x1000 + i);
    }
    for (std::size_t i = 0; i < kTrackedRegisterCount; ++i) {
        CHECK(regs.get(static_cast<RegisterId>(i)) == 0x1000 + i);
    }
    CHECK(regs.gpr[4] == regs.get(RegisterId::RSP));  // encoding order
    CHECK(regs.rip == 0x1010);
    CHECK(regs.rflags == 0x1011);

    const RegisterSet copy = regs;
    regs.set(RegisterId::NONE, 1);
    regs.set(RegisterId::MEMORY, 1);
    CHECK(regs == copy);
    CHECK(regs.get(RegisterId::NONE) == 0);
    CHECK(regs.get(RegisterId::MEMORY) == 0);
}

void test_flipped_bits() {
    for (std::size_t i = 0; i < kTrackedRegisterCount; ++i) {
        const auto reg = static_cast<RegisterId>(i);
        const auto step = step_with(reg, 0xF0F0, 0xFF00);
        CHECK(step.flipped_bits(reg) == 0x0FF0);
        CHECK(step.delta(reg).flip_count() == 8);
        for (std::size_t other = 0; other < kTrackedRegisterCount; ++other) {
            if (other != i) {
                CHECK(step.flipped_bits(static_cast<RegisterId>(other)) == 0);
            }
        }
    }
    CHECK(step_with(RegisterId::RAX, 0, kAllOnes).flipped_bits(RegisterId::RAX) == kAllOnes);
    CHECK(step_with(RegisterId::RAX, 7, 7).flipped_bits(RegisterId::RAX) == 0);
    CHECK(StepSnapshot{}.flipped_bits(RegisterId::NONE) == 0);
}

void test_flipped_memory_bits() {
    StepSnapshot step;
    step.mem_read_addr = step.mem_write_addr = 0x7000;
    step.mem_read_val = 0xFFFF'0000'0000'00F0;
    step.mem_write_val = 0x0000'0000'0000'000F;

    step.mem_access_size = 8;
    CHECK(step.flipped_bits(RegisterId::MEMORY) == 0xFFFF'0000'0000'00FF);
    step.mem_access_size = 1;  // bytes outside the access do not count
    CHECK(step.flipped_bits(RegisterId::MEMORY) == 0xFF);
    step.mem_access_size = 0;
    CHECK(step.flipped_bits(RegisterId::MEMORY) == 0);

    step.mem_access_size = 8;
    step.mem_write_addr = 0x8000;  // a copy between two places is not a flip
    CHECK(step.flipped_bits(RegisterId::MEMORY) == 0);
    step.mem_write_addr = 0;  // read only
    CHECK(step.flipped_bits(RegisterId::MEMORY) == 0);
}

void test_bit_triggers() {
    const auto rises = step_with(RegisterId::RBX, 0, std::uint64_t{1} << 63);
    const auto falls = step_with(RegisterId::RBX, std::uint64_t{1} << 63, 0);
    const auto stays = step_with(RegisterId::RBX, std::uint64_t{1} << 63, std::uint64_t{1} << 63);

    const BitTriggerRule flips{TriggerType::BitFlips, RegisterId::RBX, 63};
    CHECK(flips.evaluate(rises));
    CHECK(flips.evaluate(falls));
    CHECK(!flips.evaluate(stays));

    const BitTriggerRule one{TriggerType::BitEqualsOne, RegisterId::RBX, 63};
    CHECK(one.evaluate(rises));
    CHECK(!one.evaluate(falls));
    CHECK(one.evaluate(stays));

    const BitTriggerRule zero{TriggerType::BitEqualsZero, RegisterId::RBX, 63};
    CHECK(!zero.evaluate(rises));
    CHECK(zero.evaluate(falls));
    CHECK(!zero.evaluate(stays));

    // Another bit or another register must not fire the rule.
    CHECK(!(BitTriggerRule{TriggerType::BitFlips, RegisterId::RBX, 62}.evaluate(rises)));
    CHECK(!(BitTriggerRule{TriggerType::BitFlips, RegisterId::RAX, 63}.evaluate(rises)));
}

void test_flag_trigger() {
    const std::uint64_t zf = std::uint64_t{1} << rflags_bit::ZF;
    const auto step = step_with(RegisterId::RFLAGS, 0x202, 0x202 | zf);
    CHECK((BitTriggerRule{TriggerType::FlagChanged, RegisterId::NONE, rflags_bit::ZF}.evaluate(step)));
    CHECK((BitTriggerRule{TriggerType::FlagChanged, RegisterId::RAX, rflags_bit::ZF}.evaluate(step)));
    CHECK(!(BitTriggerRule{TriggerType::FlagChanged, RegisterId::NONE, rflags_bit::CF}.evaluate(step)));
}

void test_rip_trigger() {
    const auto step = step_with(RegisterId::RIP, 0x401000, 0x401005);
    CHECK((BitTriggerRule{TriggerType::RipEquals, RegisterId::NONE, 0, 0x401005}.evaluate(step)));
    CHECK(!(BitTriggerRule{TriggerType::RipEquals, RegisterId::NONE, 0, 0x401000}.evaluate(step)));
}

void test_rules_that_never_fire() {
    const auto step = step_with(RegisterId::RAX, 0, kAllOnes);
    CHECK(!BitTriggerRule{}.evaluate(step));
    for (const auto type : {TriggerType::BitFlips, TriggerType::BitEqualsOne,
                            TriggerType::BitEqualsZero, TriggerType::FlagChanged}) {
        CHECK(!(BitTriggerRule{type, RegisterId::RAX, 64}.evaluate(step)));
        CHECK(!(BitTriggerRule{type, RegisterId::NONE, 0}.evaluate(step)));
        CHECK(!(BitTriggerRule{type, RegisterId::MEMORY, 0}.evaluate(step)));
    }
}

}  // namespace

int main() {
    test_register_set();
    test_flipped_bits();
    test_flipped_memory_bits();
    test_bit_triggers();
    test_flag_trigger();
    test_rip_trigger();
    test_rules_that_never_fire();
    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
