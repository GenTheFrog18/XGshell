#pragma once

#include "xgshell/s01/session_controller.hpp"

namespace xgshell::s01 {

enum class MediaDeadline { Live, Cancel, Timeout, Settlement };

// One timer set for the active raw object, independent of stage/SSH timers.
// Duplicate credit and partial writes do not extend meaningful progress.
class TransferDeadline {
public:
    explicit TransferDeadline(Deadline now) : opened_(now), advanced_(now) {}
    MediaDeadline observe(const protocol::TransferProgress& progress, Deadline now) {
        using namespace std::chrono_literals;
        if (!progress.admitted) return now >= opened_ + 10s ? MediaDeadline::Timeout : MediaDeadline::Live;
        if (changed(progress, previous_)) advanced_ = now;
        previous_ = progress;
        if (progress.canceled || progress.barrier) {
            if (!drain_) drain_ = now + 30s;
            return now >= *drain_ ? MediaDeadline::Settlement : MediaDeadline::Live;
        }
        if (now >= opened_ + 180s || now >= advanced_ + 30s) return MediaDeadline::Cancel;
        return MediaDeadline::Live;
    }
private:
    static bool changed(const protocol::TransferProgress& next, const protocol::TransferProgress& old) {
        return next.admitted != old.admitted || next.complete > old.complete || next.credited > old.credited;
    }
    const Deadline opened_;
    Deadline advanced_;
    std::optional<Deadline> drain_;
    protocol::TransferProgress previous_{};
};

}  // namespace xgshell::s01
