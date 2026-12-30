// Measures how many instructions per second this machine can single-step.
// Usage: bench_step <path to target_micro> [seconds per measurement, default 5]
#include "backend/debug_backend.hpp"
#include "backend/step_recorder.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace {

using Clock = std::chrono::steady_clock;

// Relaunching the target is not part of the measured time.
enum class Capture { Nothing, Registers, RegistersAndMemory };

bool measure(const char* label, const char* target, double seconds, Capture capture) {
    const auto backend = tashdeb::create_native_backend();
    const tashdeb::StepRecorder recorder;
    std::uint64_t steps = 0;
    std::uint64_t launches = 0;
    Clock::duration stepping{};
    std::string error;

    while (std::chrono::duration<double>(stepping).count() < seconds) {
        if (!backend->launch(target, {}, error)) {
            std::printf("FAIL: %s\n", error.c_str());
            return false;
        }
        ++launches;
        tashdeb::StepSnapshot snapshot;
        std::uint64_t run_steps = 0;
        const auto step = [&] {
            switch (capture) {
                case Capture::Nothing: return backend->step_only(error);
                case Capture::Registers: return backend->step_instruction(snapshot, error);
                default: return recorder.step(*backend, snapshot, error);
            }
        };
        const auto start = Clock::now();
        while (step()) {
            ++run_steps;
        }
        stepping += Clock::now() - start;
        steps += run_steps;
        const auto& stop = backend->last_stop();
        if (stop.reason != tashdeb::StopReason::TargetExited || stop.code != 0 || run_steps < 100) {
            std::printf("FAIL: after %llu steps: %s\n", static_cast<unsigned long long>(run_steps),
                        error.c_str());
            return false;
        }
    }
    const double elapsed = std::chrono::duration<double>(stepping).count();
    const double rate = static_cast<double>(steps) / elapsed;
    std::printf("%-22s %10.0f steps/sec  %6.1f us/step  (%llu steps, %llu runs)\n", label, rate,
                1e6 / rate, static_cast<unsigned long long>(steps),
                static_cast<unsigned long long>(launches));
    std::fflush(stdout);
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    const double seconds = argc > 2 ? std::atof(argv[2]) : 5.0;
    if (argc < 2 || seconds <= 0) {
        std::printf("usage: bench_step <path to target_micro> [seconds]\n");
        return 2;
    }
#ifndef NDEBUG
    std::printf("note: this is a Debug build; measure with Release\n");
#endif
    const bool ok = measure("stepping only", argv[1], seconds, Capture::Nothing) &&
                    measure("with registers", argv[1], seconds, Capture::Registers) &&
                    measure("with registers, memory", argv[1], seconds,
                            Capture::RegistersAndMemory);
    return ok ? 0 : 1;
}
