#include "client/monitor.hpp"
#include <iomanip>
#include <locale>
#include <sstream>

namespace xgshell::client {
namespace {
using M = MonitorStats;
using S = SessionStats;
// Only generated identifiers and ISO times enter text fields. No application labels or argv.
std::string csv_text(std::string value) {
    if (!value.empty() && value.find_first_of("=+-@\t\r\n") == 0) value.insert(0, 1, '\'');
    std::string out = "\"";
    for (char c : value) {
        if (c == '"') out += '"';
        out += c;
    }
    return out + '"';
}
constexpr const char *extra_names[] = {"damage_enabled",           "damage_transitions", "requested_quality",
                                       "profile_axis_px",          "profile_credit_B",   "last_width_px",
                                       "last_height_px",           "committed_rect_px",  "pending_jobs",
                                       "playback_negotiated",      "mic_negotiated",     "playback_mode",
                                       "configured_bitrate_bit_s", "last_playback_codec"};
static_assert(std::size(extra_names) == M::Count);
constexpr const char *codec_names[] = {"raw", "lz4", "zstd", "zstd_delta", "jpeg"};
constexpr const char *stages[] = {"heartbeat_rtt", "admission", "assembly",
                                  "decode",        "qt_commit", "refresh_commit"};
} // namespace

std::string export_csv(const Measurement &measurement) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::setprecision(17);
    out << "schema_version,utc,elapsed_s,session,measurement,truncated,stale,gap,reset,ring_loss,extended,"
           "interval_s,rx_protocol_Mbps,tx_protocol_Mbps,updates_s,raw_MB_s,encoded_MB_s,interval_ratio,"
           "interval_reduction_pct,session_ratio,session_reduction_pct";
    for (unsigned i = 0; i < S::FieldCount; ++i) {
        if (i == S::Lz4Raw) out << ",compressed_raw_B";
        else if (i == S::Lz4Encoded) out << ",compressed_encoded_B";
        else out << ',' << stat_fields[i];
    }
    for (auto name : extra_names)
        out << ',' << name;
    out << ",capture_strategy,reported_px,read_px,compared_px,exact_changed_px";
    for (auto codec : codec_names)
        for (auto suffix : {"_objects", "_raw_B", "_encoded_B"})
            out << ',' << codec << suffix;
    for (auto stage : stages)
        for (auto suffix : {"_total", "_n", "_last_ms", "_mean_ms", "_p95_ms"})
            out << ',' << stage << suffix;
    out << "\r\n";
    for (auto &r : measurement.rows) {
        auto &e = r.stats;
        auto &s = e.base;
        auto &m = r.interval;
        out << "1," << csv_text(r.utc) << ',' << r.elapsed << ',' << csv_text(measurement.session) << ','
            << csv_text(measurement.id) << ',' << measurement.truncated << ',' << !r.valid << ',' << r.gap
            << ',' << m.reset << ',' << m.lost_samples << ',' << r.extended;
        auto value = [&](Number n, double scale = 1.) {
            out << ',';
            if (n) out << *n * scale;
        };
        auto count = [&](bool valid, std::uint64_t n) {
            out << ',';
            if (valid) out << n;
        };
        value(m.seconds);
        value(m.rx, 8e-6);
        value(m.tx, 8e-6);
        value(m.updates);
        value(m.raw, 1e-6);
        value(m.encoded, 1e-6);
        value(m.ratio);
        value(m.reduction);
        value(s[S::Encoded] ? Number(double(s[S::Raw]) / s[S::Encoded]) : Number{});
        value(s[S::Raw] ? Number(100 * (1 - double(s[S::Encoded]) / s[S::Raw])) : Number{});
        for (auto n : s.values)
            count(r.valid, n);
        for (unsigned i = 0; i < M::Count; ++i) {
            bool optional = i == M::AudioCodec || i == M::Bitrate || i == M::LastPlaybackCodec ||
                            i == M::Width || i == M::Height;
            count(r.extended && (!optional || e.values[i]), e.values[i]);
        }
        out << ",,,,,";
        for (auto c : e.codecs) {
            count(r.extended, c.objects);
            count(r.extended, c.raw);
            count(r.extended, c.encoded);
        }
        for (auto &series : s.times) {
            auto t = summarize(series);
            count(r.valid, series.total);
            count(r.valid, t.n);
            value(t.last);
            value(t.mean);
            value(t.p95);
        }
        out << "\r\n";
    }
    return out.str();
}
} // namespace xgshell::client
