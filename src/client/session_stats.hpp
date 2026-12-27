#pragma once

#include "client/local_ipc.hpp"

#include <iosfwd>

namespace xgshell::client {

// Send raw numeric counters over IPC so the observer computes percentiles off the hot loops.
struct Samples {
    std::uint64_t total = 0;
    std::array<std::uint64_t, 128> us{};
    void add(Clock::duration elapsed);
};

struct SessionStats {
    enum Field {
        Uptime,
        Stopping,
        Failure,
        Received,
        Sent,
        Full,
        Region,
        Raw,
        Encoded,
        Lz4Raw,
        Lz4Encoded,
        Pending,
        PendingBytes,
        PendingAge,
        Outstanding,
        Available,
        Reserved,
        Peak,
        Rejected,
        Canceled,
        Discarded,
        TransferTimeouts,
        Heartbeats,
        HeartbeatTimeouts,
        Refreshes,
        RefreshPending,
        Warnings,
        RemoteError,
        FirstCommit,
        FieldCount
    };
    enum Timer { Heartbeat, Admission, Assembly, Decode, Commit, Refresh, TimerCount };
    std::array<std::uint64_t, FieldCount> values{};
    std::array<Samples, TimerCount> times{};
    std::uint64_t &operator[](Field f) { return values[f]; }
    std::uint64_t operator[](Field f) const { return values[f]; }
};

inline constexpr auto stats_body_size =
    16 + 8 * (SessionStats::FieldCount + SessionStats::TimerCount * (1 + Samples{}.us.size()));

struct MonitorStats {
    SessionStats base;
    enum Field {
        Damage,
        Changes,
        Quality,
        Axis,
        Credit,
        Width,
        Height,
        Pixels,
        Jobs,
        Playback,
        Mic,
        AudioCodec,
        Bitrate,
        LastPlaybackCodec,
        Count
    };
    std::array<std::uint64_t, Count> values{};
    std::uint64_t &operator[](Field f) { return values[f]; }
    std::uint64_t operator[](Field f) const { return values[f]; }
    struct Codec {
        std::uint64_t objects = 0, raw = 0, encoded = 0;
    };
    std::array<Codec, 5> codecs{};
};
inline constexpr auto monitor_body_size =
    stats_body_size + 8 * (MonitorStats::Count + 3 * MonitorStats{}.codecs.size());
static_assert(monitor_body_size <= 8192);
Message monitor_reply(const SessionId &id, const MonitorStats &stats);
bool read_monitor(const Message &message, const SessionId &id, MonitorStats &stats);

using Number = std::optional<double>;
struct Interval {
    Number seconds, rx, tx, updates, raw, encoded, ratio, reduction;
    bool reset = false, lost_samples = false;
};
struct Timing {
    std::uint64_t n = 0;
    Number last, mean, p50, p95, p99, maximum;
};
extern const char *const stat_fields[SessionStats::FieldCount];
extern const char *const stat_timers[SessionStats::TimerCount];
Timing summarize(Samples samples);
Interval measure(const SessionStats &now, const SessionStats *previous);
Message stats_reply(const SessionId &id, const SessionStats &stats);
bool read_stats(const Message &message, const SessionId &id, SessionStats &stats);
void print_stats(std::ostream &out, const SessionId &id, const SessionStats &stats,
                 const SessionStats *previous, bool json, bool color = false);

} // namespace xgshell::client
