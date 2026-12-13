#include "s01/session_stats.hpp"

#include "protocol/bytes.hpp"

#include <algorithm>
#include <iomanip>
#include <numeric>
#include <ostream>

namespace xgshell::s01::local {
namespace {
using S = SessionStats;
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

void summary(std::ostream& out, Samples samples, bool json) {
    const auto n = std::min<std::uint64_t>(samples.total, samples.us.size());
    auto& data = samples.us;
    if (json) out << "{\"total\":" << samples.total << ",\"n\":" << n;
    else out << " total=" << samples.total << " n=" << n;
    const auto last = n ? data[(samples.total - 1) % data.size()] : 0;
    std::sort(data.begin(), data.begin() + n);
    const auto percentile = [&](unsigned p) {
        return n ? data[(p * n - 1) / 100] : 0;
    };
    const auto value = [&](const char* name, double us, unsigned minimum = 1) {
        if (json) out << ",\"" << name << "\":";
        else out << ' ' << name << '=';
        if (n >= minimum) out << us / 1000;
        else out << (json ? "null" : "n/a");
    };
    value("last", last);
    value("avg", n ? std::accumulate(data.begin(), data.begin() + n, 0.0) / n : 0);
    value("p50", percentile(50));
    value("p95", percentile(95));
    value("p99", percentile(99), 100);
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

void print_stats(std::ostream& out, const SessionId& id, const S& stats, const S* previous, bool json) {
    out << std::fixed << std::setprecision(3);
    const auto state = stats[S::Failure] ? "failed" : stats[S::Stopping] ? "stopping" : "running";
    if (json) out << "{\"session\":\"" << id_text(id) << "\",\"state\":\"" << state << '"';
    else out << "\nClient " << id_text(id) << "  " << state << "  " << stats[S::Uptime] / 1e6 << " s";
    const auto field = [&](const char* name, bool newline = false) {
        if (json) out << ",\"" << name << "\":";
        else out << (newline ? "\n  " : "  ") << name << '=';
    };
    for (unsigned i = 0; i < S::FieldCount; ++i) {
        if (!json && i <= S::Stopping) continue;
        field(fields[i], i == S::Failure || i == S::Full || i == S::Pending || i == S::Outstanding ||
                         i == S::Rejected || i == S::Heartbeats || i == S::Refreshes || i == S::Warnings);
        out << stats.values[i];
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
        else out << "\n  " << std::left << std::setw(18) << timers[i];
        summary(out, stats.times[i], json);
    }
    if (json) {
        for (auto name : {"network_rtt_ms", "input_commit_ms", "physical_display_ms", "server_capture_ms",
                          "server_encode_ms", "server_queue_age_ms", "superseded"}) {
            field(name);
            out << "null";
        }
        out << '}';
    } else {
        out << "\n  Unavailable: network-only RTT, input latency, physical display, server capture/encode/queue/supersession";
    }
    out << '\n' << std::flush;
}

}  // namespace xgshell::s01::local
