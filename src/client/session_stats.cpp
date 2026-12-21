#include "client/session_stats.hpp"

#include "common/terminal_ui.hpp"
#include "protocol/bytes.hpp"

#include <algorithm>
#include <iomanip>
#include <numeric>
#include <ostream>

namespace xgshell::client {
namespace {
using S = SessionStats;
using common::Tone;
using common::ansi;

constexpr const char* fields[] = {
    "uptime_us", "stopping", "failure_code", "rx_protocol_B", "tx_protocol_B",
    "full", "region", "raw_B", "encoded_B", "lz4_raw_B", "lz4_encoded_B",
    "pending", "pending_encoded_B", "pending_age_us", "credit_outstanding_B", "credit_available_B",
    "reserved_B", "peak_reserved_B", "rejected", "canceled", "discarded", "transfer_timeouts",
    "heartbeat_attempts", "heartbeat_timeouts", "refresh_requests", "refresh_pending",
    "remote_warnings", "remote_error_code", "worker_first_commit_us"
};
constexpr const char* timers[] = {
    "heartbeat_rtt_ms", "admission_ms", "assembly_ms", "lz4_decode_ms", "qt_commit_ms", "refresh_commit_ms"
};
static_assert(std::size(fields) == S::FieldCount && std::size(timers) == S::TimerCount);
static_assert(stats_body_size <= 8192);

Tone timer_tone(unsigned index, double ms) noexcept {
    if (index == S::Heartbeat) return ms >= 150.0 ? Tone::Red : ms >= 40.0 ? Tone::Yellow : Tone::Green;
    if (index == S::Decode || index == S::Commit) return ms >= 15.0 ? Tone::Red : ms >= 2.0 ? Tone::Yellow : Tone::Green;
    return Tone::Cyan;
}

void summary(std::ostream& out, Samples samples, bool json, bool color, unsigned timer_index) {
    const auto n = std::min<std::uint64_t>(samples.total, samples.us.size());
    auto& data = samples.us;
    if (json) out << "{\"total\":" << samples.total << ",\"n\":" << n;
    else out << ansi(Tone::Dim, color) << " total=" << ansi(Tone::Reset, color) << samples.total
             << ansi(Tone::Dim, color) << " n=" << ansi(Tone::Reset, color) << n;
    const auto last = n ? data[(samples.total - 1) % data.size()] : 0;
    std::sort(data.begin(), data.begin() + n);
    const auto percentile = [&](unsigned p) {
        return n ? data[(p * n - 1) / 100] : 0;
    };
    const auto value = [&](const char* name, double us, unsigned minimum = 1, bool highlight = false) {
        if (json) out << ",\"" << name << "\":";
        else out << ansi(Tone::Dim, color) << ' ' << name << '=' << ansi(Tone::Reset, color);
        if (n >= minimum) {
            const double ms = us / 1000.0;
            if (!json && color && highlight) out << ansi(timer_tone(timer_index, ms), true) << ms << ansi(Tone::Reset, true);
            else out << ms;
        } else {
            out << (json ? "null" : "n/a");
        }
    };
    value("last", last);
    value("avg", n ? std::accumulate(data.begin(), data.begin() + n, 0.0) / n : 0);
    value("p50", percentile(50), 1, true);
    value("p95", percentile(95), 1, true);
    value("p99", percentile(99), 100, true);
    value("max", percentile(100));
    if (json) out << '}';
}
}  // namespace

void Samples::add(Clock::duration elapsed) {
    if (elapsed < Clock::duration::zero()) return;
    us[total++ % us.size()] = std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count();
}

Message stats_reply(const SessionId& id, const SessionStats& stats) {
    Message result{Kind::Stats, id_body(id)};
    result.body.reserve(stats_body_size);
    for (auto v : stats.values) protocol::append(result.body, v);
    for (const auto& series : stats.times) {
        protocol::append(result.body, series.total);
        for (auto v : series.us) protocol::append(result.body, v);
    }
    return result;
}

bool read_stats(const Message& message, const SessionId& id, SessionStats& stats) {
    if (message.kind != Kind::Stats || message.body.size() != stats_body_size || !matches_id(message.body, id))
        return false;
    protocol::Reader reader(std::string_view(message.body).substr(id.size()));
    for (auto& v : stats.values) v = reader.u64();
    for (auto& series : stats.times) {
        series.total = reader.u64();
        for (auto& v : series.us) v = reader.u64();
    }
    return reader.done() && stats[S::Stopping] <= 1 && stats[S::Pending] <= 1;
}

void print_stats(std::ostream& out, const SessionId& id, const S& stats, const S* previous, bool json, bool color) {
    const bool c = !json && color;
    out << std::fixed << std::setprecision(3);
    const auto state = stats[S::Failure] ? "failed" : stats[S::Stopping] ? "stopping" : "running";
    const Tone state_tone = stats[S::Failure] ? Tone::Red : stats[S::Stopping] ? Tone::Yellow : Tone::Green;
    if (json) out << "{\"session\":\"" << id_text(id) << "\",\"state\":\"" << state << '"';
    else out << '\n' << ansi(Tone::Bold, c) << "Client " << ansi(Tone::Reset, c) << id_text(id) << "  "
             << ansi(Tone::Bold, c) << ansi(state_tone, c) << state << ansi(Tone::Reset, c) << "  "
             << ansi(Tone::Cyan, c) << stats[S::Uptime] / 1e6 << " s" << ansi(Tone::Reset, c);
    const auto field = [&](const char* name, bool newline = false) {
        if (json) out << ",\"" << name << "\":";
        else out << (newline ? "\n  " : "  ") << ansi(Tone::Dim, c) << name << '=' << ansi(Tone::Reset, c);
    };
    for (unsigned i = 0; i < S::FieldCount; ++i) {
        if (!json && i <= S::Stopping) continue;
        field(fields[i], i == S::Failure || i == S::Full || i == S::Pending || i == S::Outstanding ||
                         i == S::Rejected || i == S::Heartbeats || i == S::Refreshes || i == S::Warnings);
        const bool bad = c && stats.values[i] > 0 &&
            (i == S::Failure || i == S::TransferTimeouts || i == S::HeartbeatTimeouts || i == S::RemoteError);
        if (bad) out << ansi(Tone::Red, true) << stats.values[i] << ansi(Tone::Reset, true);
        else out << stats.values[i];
    }
    const auto unavailable = json ? "null" : "n/a";
    const double seconds = previous && stats[S::Uptime] > (*previous)[S::Uptime]
        ? (stats[S::Uptime] - (*previous)[S::Uptime]) / 1e6 : 0;
    field("interval_s", true);
    if (seconds) out << seconds;
    else out << unavailable;
    const auto rate = [&](const char* name, S::Field first, S::Field second = S::FieldCount) {
        field(name);
        auto count = [&](const S& s) { return s[first] + (second == S::FieldCount ? 0 : s[second]); };
        if (seconds && count(stats) >= count(*previous)) out << (count(stats) - count(*previous)) / seconds;
        else out << unavailable;
    };
    rate("rx_protocol_B_s", S::Received);
    rate("tx_protocol_B_s", S::Sent);
    rate("updates_s", S::Full, S::Region);
    field("raw_over_encoded");
    if (stats[S::Encoded]) out << double(stats[S::Raw]) / stats[S::Encoded];
    else out << unavailable;
    for (unsigned i = 0; i < S::TimerCount; ++i) {
        if (json) field(timers[i]);
        else out << "\n  " << ansi(Tone::Bold, c) << std::left << std::setw(18) << timers[i] << ansi(Tone::Reset, c);
        summary(out, stats.times[i], json, c, i);
    }
    if (json) {
        for (auto name : {"network_rtt_ms", "input_commit_ms", "physical_display_ms", "server_capture_ms",
                          "server_encode_ms", "server_queue_age_ms", "superseded"}) {
            field(name);
            out << "null";
        }
        out << '}';
    } else {
        out << '\n' << ansi(Tone::Dim, c)
            << "  Unavailable: network-only RTT, input latency, physical display, server capture/encode/queue/supersession"
            << ansi(Tone::Reset, c);
    }
    out << '\n' << std::flush;
}

}  // namespace xgshell::client
