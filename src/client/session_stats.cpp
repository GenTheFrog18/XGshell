#include "client/session_stats.hpp"

#include "common/terminal_ui.hpp"
#include "protocol/bytes.hpp"

#include <algorithm>
#include <iomanip>
#include <numeric>
#include <ostream>

namespace xgshell::client {

using S = SessionStats;
using common::ansi;
using common::Tone;

const char *const stat_fields[] = {"uptime_us",
                                   "stopping",
                                   "failure_code",
                                   "rx_protocol_B",
                                   "tx_protocol_B",
                                   "full",
                                   "region",
                                   "raw_B",
                                   "encoded_B",
                                   "lz4_raw_B",
                                   "lz4_encoded_B",
                                   "pending",
                                   "pending_encoded_B",
                                   "pending_age_us",
                                   "credit_outstanding_B",
                                   "credit_available_B",
                                   "reserved_B",
                                   "peak_reserved_B",
                                   "rejected",
                                   "canceled",
                                   "discarded",
                                   "transfer_timeouts",
                                   "heartbeat_attempts",
                                   "heartbeat_timeouts",
                                   "refresh_requests",
                                   "refresh_pending",
                                   "remote_warnings",
                                   "remote_error_code",
                                   "worker_first_commit_us"};
const char *const stat_timers[] = {"heartbeat_rtt_ms", "admission_ms", "assembly_ms",
                                   "lz4_decode_ms",    "qt_commit_ms", "refresh_commit_ms"};
static_assert(std::size(stat_fields) == S::FieldCount && std::size(stat_timers) == S::TimerCount);
static_assert(stats_body_size <= 8192);

Timing summarize(Samples samples) {
    Timing t;
    t.n = std::min<std::uint64_t>(samples.total, samples.us.size());
    if (!t.n) return t;
    auto &a = samples.us;
    t.last = a[(samples.total - 1) % a.size()] / 1000.;
    std::sort(a.begin(), a.begin() + t.n);
    t.mean = std::accumulate(a.begin(), a.begin() + t.n, 0.) / t.n / 1000.;
    auto rank = [&](unsigned p) { return a[(p * t.n - 1) / 100] / 1000.; };
    t.p50 = rank(50);
    t.p95 = rank(95);
    if (t.n >= 100) t.p99 = rank(99);
    t.maximum = rank(100);
    return t;
}

Interval measure(const S &now, const S *previous) {
    Interval m;
    if (!previous) return m;
    const auto &old = *previous;
    for (auto f : {S::Uptime, S::Received, S::Sent, S::Full, S::Region, S::Raw, S::Encoded, S::Rejected,
                   S::Canceled, S::Discarded, S::TransferTimeouts, S::HeartbeatTimeouts})
        if (now[f] < old[f]) m.reset = true;
    for (unsigned i = 0; i < S::TimerCount; ++i) {
        auto n = now.times[i].total, p = old.times[i].total;
        if (n < p)
            m.reset = true;
        else if (n - p > now.times[i].us.size())
            m.lost_samples = true;
    }
    if (m.reset || now[S::Uptime] == old[S::Uptime]) return m;
    const double dt = (now[S::Uptime] - old[S::Uptime]) / 1e6;
    auto delta = [&](S::Field f) { return double(now[f] - old[f]); };
    m.seconds = dt;
    m.rx = delta(S::Received) / dt;
    m.tx = delta(S::Sent) / dt;
    m.updates = (delta(S::Full) + delta(S::Region)) / dt;
    m.raw = delta(S::Raw) / dt;
    m.encoded = delta(S::Encoded) / dt;
    if (delta(S::Encoded)) m.ratio = delta(S::Raw) / delta(S::Encoded);
    if (delta(S::Raw)) m.reduction = 100 * (1 - delta(S::Encoded) / delta(S::Raw));
    return m;
}

void Samples::add(Clock::duration elapsed) {
    if (elapsed < Clock::duration::zero()) return;
    us[total++ % us.size()] = std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count();
}

Message stats_reply(const SessionId &id, const SessionStats &stats) {
    Message result{Kind::Stats, id_body(id)};
    result.body.reserve(stats_body_size);
    for (auto v : stats.values)
        protocol::append(result.body, v);
    for (const auto &series : stats.times) {
        protocol::append(result.body, series.total);
        for (auto v : series.us)
            protocol::append(result.body, v);
    }
    return result;
}

bool read_stats(const Message &message, const SessionId &id, SessionStats &stats) {
    if (message.kind != Kind::Stats || message.body.size() != stats_body_size ||
        !matches_id(message.body, id))
        return false;
    protocol::Reader reader(std::string_view(message.body).substr(id.size()));
    for (auto &v : stats.values)
        v = reader.u64();
    for (auto &series : stats.times) {
        series.total = reader.u64();
        for (auto &v : series.us)
            v = reader.u64();
    }
    return reader.done() && stats[S::Stopping] <= 1 && stats[S::Pending] <= 1;
}

Message monitor_reply(const SessionId &id, const MonitorStats &stats) {
    auto packet = stats_reply(id, stats.base);
    packet.kind = Kind::MonitorV1;
    for (auto v : stats.values)
        protocol::append(packet.body, v);
    for (auto c : stats.codecs) {
        protocol::append(packet.body, c.objects);
        protocol::append(packet.body, c.raw);
        protocol::append(packet.body, c.encoded);
    }
    return packet;
}

bool read_monitor(const Message &message, const SessionId &id, MonitorStats &stats) {
    using M = MonitorStats;
    if (message.kind != Kind::MonitorV1 || message.body.size() != monitor_body_size ||
        !read_stats({Kind::Stats, message.body.substr(0, stats_body_size)}, id, stats.base))
        return false;
    protocol::Reader reader(std::string_view(message.body).substr(stats_body_size));
    for (auto &v : stats.values)
        v = reader.u64();
    for (auto &c : stats.codecs)
        c = {reader.u64(), reader.u64(), reader.u64()};
    return reader.done() && stats[M::Damage] <= 1 && stats[M::Quality] <= 2 && stats[M::Playback] <= 1 &&
           stats[M::Mic] <= 1 && stats[M::AudioCodec] <= 2 && stats[M::LastPlaybackCodec] <= 4;
}

void print_stats(std::ostream &out, const SessionId &id, const S &stats, const S *previous, bool json,
                 bool color) {
    out << std::fixed << std::setprecision(3);
    const auto state = stats[S::Failure] ? "failed" : stats[S::Stopping] ? "stopping" : "running";
    const auto m = measure(stats, previous);
    const Number ratio = stats[S::Encoded] ? Number(double(stats[S::Raw]) / stats[S::Encoded]) : Number{};
    auto number = [&](Number n, double scale = 1.) {
        if (n)
            out << *n * scale;
        else
            out << (json ? "null" : "N/A");
    };
    if (json) {
        out << "{\"session\":\"" << id_text(id) << "\",\"state\":\"" << state << '"';
        for (unsigned i = 0; i < S::FieldCount; ++i)
            out << ",\"" << stat_fields[i] << "\":" << stats.values[i];
        auto field = [&](const char *key, Number n) {
            out << ",\"" << key << "\":";
            number(n);
        };
        field("interval_s", m.seconds);
        field("rx_protocol_B_s", m.rx);
        field("tx_protocol_B_s", m.tx);
        field("updates_s", m.updates);
        field("raw_over_encoded", ratio);
        for (unsigned i = 0; i < S::TimerCount; ++i) {
            const auto t = summarize(stats.times[i]);
            out << ",\"" << stat_timers[i] << "\":{\"total\":" << stats.times[i].total << ",\"n\":" << t.n;
            field("last", t.last);
            field("avg", t.mean);
            field("p50", t.p50);
            field("p95", t.p95);
            field("p99", t.p99);
            field("max", t.maximum);
            out << '}';
        }
        for (auto key : {"network_rtt_ms", "input_commit_ms", "physical_display_ms", "server_capture_ms",
                         "server_encode_ms", "server_queue_age_ms", "superseded"})
            field(key, {});
        out << '}';
    } else {
        out << '\n'
            << ansi(Tone::Bold, color) << id_text(id) << "  " << state << ansi(Tone::Reset, color)
            << "  uptime " << stats[S::Uptime] / 1e6 << " s\n";
        auto row = [&](const char *label, Number n, const char *unit, double scale = 1.) {
            out << std::left << std::setw(25) << label << std::right << std::setw(13);
            number(n, scale);
            out << ' ' << unit << '\n';
        };
        out << "Interval\n";
        row("Receive", m.rx, "Mbps", 8e-6);
        row("Transmit", m.tx, "Mbps", 8e-6);
        row("Accepted graphics", m.updates, "objects/s");
        row("Raw / encoded", m.ratio, "x");
        row("Reduction", m.reduction, "%");
        out << "Session\n";
        row("Raw", stats[S::Raw], "MB", 1e-6);
        row("Encoded", stats[S::Encoded], "MB", 1e-6);
        row("Raw / encoded", ratio, "x");
        row("Pending age", stats[S::PendingAge], "ms", .001);
        row("Reserved", stats[S::Reserved], "MiB", 1. / 1048576);
        out << "Transfer timeouts " << stats[S::TransferTimeouts] << "  Heartbeat timeouts "
            << stats[S::HeartbeatTimeouts] << "  Failure code " << stats[S::Failure]
            << "\nStage (ms)             Total       N        Mean         P95\n";
        const char *labels[] = {"Heartbeat RTT", "Admission", "Assembly",
                                "Decode",        "Qt commit", "Refresh commit"};
        for (unsigned i = 0; i < S::TimerCount; ++i) {
            const auto t = summarize(stats.times[i]);
            out << std::left << std::setw(16) << labels[i] << std::right << std::setw(12)
                << stats.times[i].total << std::setw(8) << t.n << std::setw(12);
            number(t.mean);
            out << std::setw(12);
            number(t.p95);
            out << '\n';
        }
    }
    out << '\n' << std::flush;
}
} // namespace xgshell::client
