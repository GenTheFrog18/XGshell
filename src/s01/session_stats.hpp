#pragma once

#include "s01/local_ipc.hpp"

#include <iosfwd>

namespace xgshell::s01::local {

// Only numeric observations cross the private socket. Percentiles are computed
// by the observer, never in the GUI or protocol event loops.
struct Samples {
    std::uint64_t total = 0;
    std::array<std::uint64_t, 128> us{};
    void add(Clock::duration elapsed);
};

struct SessionStats {
    enum Field {
        Uptime, Stopping, Failure, Received, Sent, Full, Region, Raw, Encoded, Lz4Raw, Lz4Encoded,
        Pending, PendingBytes, PendingAge, Outstanding, Available, Reserved, Peak,
        Rejected, Canceled, Discarded, TransferTimeouts, Heartbeats, HeartbeatTimeouts,
        Refreshes, RefreshPending, Warnings, RemoteError, FirstCommit, FieldCount
    };
    enum Timer { Heartbeat, Admission, Assembly, Decode, Commit, Refresh, TimerCount };
    std::array<std::uint64_t, FieldCount> values{};
    std::array<Samples, TimerCount> times{};
    std::uint64_t& operator[](Field f) { return values[f]; }
    std::uint64_t operator[](Field f) const { return values[f]; }
};

inline constexpr auto stats_body_size = 16 + 8 * (SessionStats::FieldCount +
    SessionStats::TimerCount * (1 + Samples{}.us.size()));

Message stats_reply(const SessionId& id, const SessionStats& stats);
bool read_stats(const Message& message, const SessionId& id, SessionStats& stats);
void print_stats(std::ostream& out, const SessionId& id, const SessionStats& stats,
                 const SessionStats* previous, bool json);

}  // namespace xgshell::s01::local
