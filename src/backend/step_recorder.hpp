#pragma once

#include "backend/debug_backend.hpp"
#include "core/cpu_state.hpp"
#include "core/decoder.hpp"

#include <optional>
#include <string>

namespace tashdeb {

// Steps a backend and adds what only a decoded instruction can tell: the memory it
// read and wrote, and its REP iterations. Use it on the backend's own thread.
class StepRecorder {
public:
    // Like IDebugBackend::step_instruction. One step of a REP instruction is one
    // iteration and has rep_count 1, or 0 if its counter already was 0. Some virtual
    // machines lose the stop after CPUID, so that the next instruction runs as well.
    // Such a step has is_native_run set.
    [[nodiscard]] bool step(IDebugBackend& backend, StepSnapshot& out, std::string& err) const;

    // Like IDebugBackend::run_until_address. If the target is on a REP instruction and
    // break_addr is right behind it, the snapshot describes the whole instruction,
    // with the memory of the first element. Otherwise is_native_run is set.
    [[nodiscard]] StopReason run_until_address(IDebugBackend& backend, const RunRequest& request,
                                               StepSnapshot& out, std::string& err) const;

    struct Upcoming {
        StepSnapshot step;  // the registers, bytes and source memory before the step
        DecodedInstruction instruction;  // without its text
    };
    // The instruction at RIP, which has not run yet. Empty if there is no valid one.
    [[nodiscard]] std::optional<Upcoming> look_ahead(IDebugBackend& backend) const;

private:
    static void complete(const IDebugBackend& backend, const Upcoming& before, StepSnapshot& out);

    InstructionDecoder decoder_;
};

// True if next is one more iteration of the REP instruction that entry ends in.
[[nodiscard]] bool continues_rep(const StepSnapshot& entry, const StepSnapshot& next) noexcept;

// Extends entry by next. The memory fields keep describing the first element.
void merge_rep(StepSnapshot& entry, const StepSnapshot& next) noexcept;

}  // namespace tashdeb
