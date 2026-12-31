#pragma once

#include "core/cpu_state.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

namespace tashdeb {

// How often every register bit changed since the last clear(). A run at full speed
// counts as one step, because only its two ends are known.
struct FlipCounts {
    std::array<std::array<std::uint64_t, 64>, kTrackedRegisterCount> flips{};  // [reg][bit]
    std::uint64_t steps = 0;
    std::uint64_t clears = 0;  // tells a reader that the counts started again

    void add(const StepSnapshot& step) noexcept {
        ++steps;
        for (std::size_t reg = 0; reg < kTrackedRegisterCount; ++reg) {
            std::uint64_t flipped = step.flipped_bits(static_cast<RegisterId>(reg));
            for (; flipped != 0; flipped &= flipped - 1) {
                ++flips[reg][static_cast<std::size_t>(std::countr_zero(flipped))];
            }
        }
    }
};

// The most recent steps, oldest first. The worker pushes and the UI reads. The
// constructor reserves all memory, but the operating system only hands out the pages
// that steps were written to, so a short recording uses little of the 8 MB.
class TraceTimeline {
public:
    static constexpr std::size_t kDefaultCapacity = 20'000;

    explicit TraceTimeline(std::size_t capacity = kDefaultCapacity)
        : capacity_(std::max<std::size_t>(capacity, 1)) {
        ring_.reserve(capacity_);
    }

    void push(const StepSnapshot& step) {
        const std::scoped_lock lock(mutex_);
        const auto slot = static_cast<std::size_t>(total_ % capacity_);
        if (slot < ring_.size()) {
            ring_[slot] = step;
        } else {
            ring_.push_back(step);  // never allocates, the first round fills the slots in order
        }
        ++total_;
        counts_.add(step);
    }

    // Rewrites the newest entry, for a REP instruction that goes on. iteration is the
    // step that was merged into it.
    void replace_latest(const StepSnapshot& entry, const StepSnapshot& iteration) {
        const std::scoped_lock lock(mutex_);
        if (total_ > 0) {
            ring_[static_cast<std::size_t>((total_ - 1) % capacity_)] = entry;
            counts_.add(iteration);
        }
    }

    void clear() {
        const std::scoped_lock lock(mutex_);
        total_ = 0;
        counts_ = {.clears = counts_.clears + 1};
    }

    // Allocates nothing. The copy is about 9 KB, so once per frame costs next to nothing.
    void copy_flip_counts(FlipCounts& out) const {
        const std::scoped_lock lock(mutex_);
        out = counts_;
    }

    [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }

    [[nodiscard]] std::size_t size() const {
        const std::scoped_lock lock(mutex_);
        return size_locked();
    }

    // Entries pushed since the last clear(), including those already overwritten.
    [[nodiscard]] std::uint64_t total_pushed() const {
        const std::scoped_lock lock(mutex_);
        return total_;
    }

    [[nodiscard]] std::optional<StepSnapshot> latest() const {
        const std::scoped_lock lock(mutex_);
        if (total_ == 0) {
            return std::nullopt;
        }
        return ring_[static_cast<std::size_t>((total_ - 1) % capacity_)];
    }

    // The entry with this number, counted from 0 since the last clear(). Empty if it
    // does not exist yet or was already overwritten.
    [[nodiscard]] std::optional<StepSnapshot> at(std::uint64_t number) const {
        const std::scoped_lock lock(mutex_);
        if (number >= total_ || total_ - number > capacity_) {
            return std::nullopt;
        }
        return ring_[static_cast<std::size_t>(number % capacity_)];
    }

    // Copies the newest steps into out, oldest first, and returns how many.
    std::size_t copy_latest(std::span<StepSnapshot> out) const {
        const std::scoped_lock lock(mutex_);
        const std::size_t count = std::min(out.size(), size_locked());
        for (std::size_t i = 0; i < count; ++i) {
            out[i] = ring_[static_cast<std::size_t>((total_ - count + i) % capacity_)];
        }
        return count;
    }

private:
    [[nodiscard]] std::size_t size_locked() const noexcept {
        return static_cast<std::size_t>(std::min<std::uint64_t>(total_, capacity_));
    }

    mutable std::mutex mutex_;
    std::size_t capacity_;
    std::vector<StepSnapshot> ring_;  // the slots used so far
    std::uint64_t total_ = 0;
    FlipCounts counts_;
};

}  // namespace tashdeb
