#pragma once

#include <algorithm>
#include <chrono>
#include <optional>

namespace xgshell::s01 {

struct RecoveryPolicy {
    std::chrono::milliseconds episode_limit{90000};
    std::chrono::milliseconds initial_backoff{250};
    std::chrono::milliseconds max_backoff{4000};
    unsigned max_attempts = 5;
};

// Pure finite per-surface recovery tracker spanning wait, capture, transfer, and settlement.
class RecoveryEpisode {
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;

    explicit RecoveryEpisode(RecoveryPolicy policy = {}) : policy_(policy) {}

    [[nodiscard]] bool active() const noexcept { return started_.has_value(); }
    [[nodiscard]] unsigned failures() const noexcept { return failures_; }

    void trigger(TimePoint now) {
        if (!started_) {
            started_ = now;
            next_allowed_ = now;
        }
    }

    [[nodiscard]] bool record_failure(TimePoint now) {
        trigger(now);
        ++failures_;
        if (failures_ > policy_.max_attempts || exhausted(now)) return false;
        auto delay = policy_.initial_backoff;
        for (unsigned i = 1; i < failures_; ++i) {
            delay = std::min(policy_.max_backoff, delay * 2);
        }
        next_allowed_ = now + delay;
        return true;
    }

    [[nodiscard]] bool exhausted(TimePoint now) const noexcept {
        return started_ && (now >= *started_ + policy_.episode_limit ||
                            failures_ > policy_.max_attempts);
    }

    [[nodiscard]] bool ready(TimePoint now) const noexcept {
        return !started_ || (!exhausted(now) && now >= next_allowed_);
    }

    void reset() noexcept {
        started_.reset();
        next_allowed_ = {};
        failures_ = 0;
    }

private:
    RecoveryPolicy policy_;
    std::optional<TimePoint> started_;
    TimePoint next_allowed_{};
    unsigned failures_ = 0;
};

}  // namespace xgshell::s01
