#pragma once

#include "core/cpu_state.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

namespace tashdeb {

// The most recent steps, oldest first. The worker pushes and the UI reads; all
// memory is allocated once in the constructor.
class TraceTimeline {
public:
    static constexpr std::size_t kDefaultCapacity = 20'000;

    explicit TraceTimeline(std::size_t capacity = kDefaultCapacity)
        : ring_(std::max<std::size_t>(capacity, 1)) {}

    void push(const StepSnapshot& step) {
        const std::scoped_lock lock(mutex_);
        ring_[static_cast<std::size_t>(total_ % ring_.size())] = step;
        ++total_;
    }

    // Rewrites the newest entry, for a REP instruction that goes on.
    void replace_latest(const StepSnapshot& step) {
        const std::scoped_lock lock(mutex_);
        if (total_ > 0) {
            ring_[static_cast<std::size_t>((total_ - 1) % ring_.size())] = step;
        }
    }

    void clear() {
        const std::scoped_lock lock(mutex_);
        total_ = 0;
    }

    [[nodiscard]] std::size_t capacity() const noexcept { return ring_.size(); }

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
        return ring_[static_cast<std::size_t>((total_ - 1) % ring_.size())];
    }

    // The entry with this number, counted from 0 since the last clear(). Empty if it
    // does not exist yet or was already overwritten.
    [[nodiscard]] std::optional<StepSnapshot> at(std::uint64_t number) const {
        const std::scoped_lock lock(mutex_);
        if (number >= total_ || total_ - number > ring_.size()) {
            return std::nullopt;
        }
        return ring_[static_cast<std::size_t>(number % ring_.size())];
    }

    // Copies the newest steps into out, oldest first, and returns how many.
    std::size_t copy_latest(std::span<StepSnapshot> out) const {
        const std::scoped_lock lock(mutex_);
        const std::size_t count = std::min(out.size(), size_locked());
        for (std::size_t i = 0; i < count; ++i) {
            out[i] = ring_[static_cast<std::size_t>((total_ - count + i) % ring_.size())];
        }
        return count;
    }

private:
    [[nodiscard]] std::size_t size_locked() const noexcept {
        return static_cast<std::size_t>(std::min<std::uint64_t>(total_, ring_.size()));
    }

    mutable std::mutex mutex_;
    std::vector<StepSnapshot> ring_;
    std::uint64_t total_ = 0;
};

}  // namespace tashdeb
