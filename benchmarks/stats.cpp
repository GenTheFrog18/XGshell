#include "stats.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <sstream>

namespace xgshell::bench {
namespace {

double nearest_rank(const std::vector<double>& sorted, double percentile) noexcept {
    if (sorted.empty()) return 0.0;
    const double rank = (percentile / 100.0) * static_cast<double>(sorted.size());
    const auto idx = static_cast<std::size_t>(std::ceil(rank));
    if (idx == 0) return sorted.front();
    return sorted[std::min(idx - 1, sorted.size() - 1)];
}

std::string quantiles_to_json(const Quantiles& q) {
    std::ostringstream out;
    out << std::fixed << std::setprecision(4);
    out << "{\"n\":" << q.n << ",\"missed\":" << q.missed
        << ",\"min\":" << q.min << ",\"p50\":" << q.p50
        << ",\"p95\":" << q.p95 << ",\"p99\":" << q.p99
        << ",\"p99_9\":" << q.p99_9 << ",\"max\":" << q.max
        << ",\"mean\":" << q.mean << ",\"stddev\":" << q.stddev
        << ",\"iqr\":" << q.iqr << ",\"ci95_low\":" << q.ci95_low
        << ",\"ci95_high\":" << q.ci95_high
        << ",\"low_sample_p99\":" << (q.low_sample_p99 ? "true" : "false") << '}';
    return out.str();
}

class JsonReader {
public:
    explicit JsonReader(std::string_view input) : in_(input) {}

    void skip_ws() noexcept {
        while (pos_ < in_.size() && (in_[pos_] == ' ' || in_[pos_] == '\n' || in_[pos_] == '\r' || in_[pos_] == '\t')) {
            ++pos_;
        }
    }

    bool consume(char ch) noexcept {
        skip_ws();
        if (pos_ < in_.size() && in_[pos_] == ch) {
            ++pos_;
            return true;
        }
        return false;
    }

    bool parse_string(std::string& out) {
        if (!consume('"')) return false;
        out.clear();
        while (pos_ < in_.size()) {
            const char c = in_[pos_++];
            if (c == '"') return true;
            if (c == '\\') {
                if (pos_ >= in_.size()) return false;
                const char esc = in_[pos_++];
                if (esc == 'n') out.push_back('\n');
                else if (esc == 'r') out.push_back('\r');
                else if (esc == 't') out.push_back('\t');
                else if (esc == '"' || esc == '\\' || esc == '/') out.push_back(esc);
                else return false;
            } else {
                out.push_back(c);
            }
        }
        return false;
    }

    bool parse_bool(bool& out) noexcept {
        skip_ws();
        if (in_.substr(pos_, 4) == "true") {
            pos_ += 4;
            out = true;
            return true;
        }
        if (in_.substr(pos_, 5) == "false") {
            pos_ += 5;
            out = false;
            return true;
        }
        return false;
    }

    bool parse_number(double& out) noexcept {
        skip_ws();
        const auto start = pos_;
        if (pos_ < in_.size() && (in_[pos_] == '-' || in_[pos_] == '+')) ++pos_;
        while (pos_ < in_.size() &&
               ((in_[pos_] >= '0' && in_[pos_] <= '9') || in_[pos_] == '.' ||
                in_[pos_] == 'e' || in_[pos_] == 'E' || in_[pos_] == '+' || in_[pos_] == '-')) {
            ++pos_;
        }
        if (pos_ == start) return false;
        const auto token = in_.substr(start, pos_ - start);
        const auto res = std::from_chars(token.data(), token.data() + token.size(), out);
        return res.ec == std::errc{} && res.ptr == token.data() + token.size();
    }

    bool parse_u64(std::uint64_t& out) noexcept {
        skip_ws();
        const auto start = pos_;
        while (pos_ < in_.size() && in_[pos_] >= '0' && in_[pos_] <= '9') ++pos_;
        if (pos_ == start) return false;
        const auto token = in_.substr(start, pos_ - start);
        const auto res = std::from_chars(token.data(), token.data() + token.size(), out);
        return res.ec == std::errc{} && res.ptr == token.data() + token.size();
    }

    bool parse_quantiles(Quantiles& q) {
        if (!consume('{')) return false;
        if (consume('}')) return true;
        for (;;) {
            std::string key;
            if (!parse_string(key) || !consume(':')) return false;
            bool ok = true;
            if (key == "n") ok = parse_u64(q.n);
            else if (key == "missed") ok = parse_u64(q.missed);
            else if (key == "min") ok = parse_number(q.min);
            else if (key == "p50") ok = parse_number(q.p50);
            else if (key == "p95") ok = parse_number(q.p95);
            else if (key == "p99") ok = parse_number(q.p99);
            else if (key == "p99_9") ok = parse_number(q.p99_9);
            else if (key == "max") ok = parse_number(q.max);
            else if (key == "mean") ok = parse_number(q.mean);
            else if (key == "stddev") ok = parse_number(q.stddev);
            else if (key == "iqr") ok = parse_number(q.iqr);
            else if (key == "ci95_low") ok = parse_number(q.ci95_low);
            else if (key == "ci95_high") ok = parse_number(q.ci95_high);
            else if (key == "low_sample_p99") ok = parse_bool(q.low_sample_p99);
            else return false;
            if (!ok) return false;
            if (consume('}')) return true;
            if (!consume(',')) return false;
        }
    }

    bool parse_metrics(std::map<std::string, double>& metrics) {
        if (!consume('{')) return false;
        if (consume('}')) return true;
        for (;;) {
            std::string key;
            double value = 0.0;
            if (!parse_string(key) || !consume(':') || !parse_number(value)) return false;
            metrics.emplace(std::move(key), value);
            if (consume('}')) return true;
            if (!consume(',')) return false;
        }
    }

    bool parse_scenario(ScenarioResult& sc) {
        if (!consume('{')) return false;
        if (consume('}')) return true;
        for (;;) {
            std::string key;
            if (!parse_string(key) || !consume(':')) return false;
            bool ok = true;
            if (key == "name") ok = parse_string(sc.name);
            else if (key == "profile") ok = parse_string(sc.profile);
            else if (key == "passed") ok = parse_bool(sc.passed);
            else if (key == "raw_latency") ok = parse_quantiles(sc.raw_latency);
            else if (key == "co_latency") ok = parse_quantiles(sc.co_latency);
            else if (key == "metrics") ok = parse_metrics(sc.metrics);
            else if (key == "detail") ok = parse_string(sc.detail);
            else return false;
            if (!ok) return false;
            if (consume('}')) return true;
            if (!consume(',')) return false;
        }
    }

    bool parse_gate(GateResult& g) {
        if (!consume('{')) return false;
        if (consume('}')) return true;
        for (;;) {
            std::string key;
            if (!parse_string(key) || !consume(':')) return false;
            bool ok = true;
            if (key == "id") ok = parse_string(g.id);
            else if (key == "name") ok = parse_string(g.name);
            else if (key == "passed") ok = parse_bool(g.passed);
            else if (key == "observed") ok = parse_number(g.observed);
            else if (key == "limit") ok = parse_number(g.limit);
            else if (key == "unit") ok = parse_string(g.unit);
            else if (key == "detail") ok = parse_string(g.detail);
            else return false;
            if (!ok) return false;
            if (consume('}')) return true;
            if (!consume(',')) return false;
        }
    }

    bool eof() noexcept {
        skip_ws();
        return pos_ == in_.size();
    }

private:
    std::string_view in_;
    std::size_t pos_ = 0;
};

}  // namespace

void SampleSeries::reserve(std::size_t count) {
    raw_.reserve(count);
    co_.reserve(count);
}

void SampleSeries::record(double value, double expected_interval) {
    raw_.push_back(value);
    co_.push_back(value);
    if (expected_interval > 0.0 && value > expected_interval) {
        // Fill omitted open-loop intervals per Gil Tene Coordinated Omission correction.
        constexpr std::size_t max_fill = 10000;
        std::size_t filled = 0;
        for (double synthetic = value - expected_interval;
             synthetic > 0.0 && filled < max_fill;
             synthetic -= expected_interval, ++filled) {
            co_.push_back(synthetic);
        }
    }
}

void SampleSeries::clear() noexcept {
    raw_.clear();
    co_.clear();
    missed_ = 0;
}

Quantiles SampleSeries::raw_summary() const {
    return summarize_samples(raw_, missed_);
}

Quantiles SampleSeries::co_summary() const {
    return summarize_samples(co_, missed_);
}

Quantiles summarize_samples(std::span<const double> values, std::uint64_t missed) {
    Quantiles q;
    q.n = values.size();
    q.missed = missed;
    q.low_sample_p99 = q.n < 100;
    if (values.empty()) return q;
    std::vector<double> sorted(values.begin(), values.end());
    if (sorted.empty()) return q;
    std::sort(sorted.begin(), sorted.end());
    q.min = sorted.front();
    q.max = sorted.back();
    q.p50 = nearest_rank(sorted, 50.0);
    q.p95 = nearest_rank(sorted, 95.0);
    q.p99 = nearest_rank(sorted, 99.0);
    q.p99_9 = nearest_rank(sorted, 99.9);
    const double q25 = nearest_rank(sorted, 25.0);
    const double q75 = nearest_rank(sorted, 75.0);
    q.iqr = q75 - q25;

    double sum = 0.0;
    for (double v : sorted) sum += v;
    q.mean = sum / static_cast<double>(sorted.size());
    if (sorted.size() >= 2) {
        double sq = 0.0;
        for (double v : sorted) {
            const double d = v - q.mean;
            sq += d * d;
        }
        q.stddev = std::sqrt(sq / static_cast<double>(sorted.size() - 1));
        const double half_ci = 1.96 * (q.stddev / std::sqrt(static_cast<double>(sorted.size())));
        q.ci95_low = q.mean - half_ci;
        q.ci95_high = q.mean + half_ci;
    } else {
        q.ci95_low = q.mean;
        q.ci95_high = q.mean;
    }
    return q;
}

double linear_slope(std::span<const double> values) noexcept {
    if (values.size() < 2) return 0.0;
    const auto n = static_cast<double>(values.size());
    const double mean_x = (n - 1.0) / 2.0;
    double mean_y = 0.0;
    for (double y : values) mean_y += y;
    mean_y /= n;
    double num = 0.0;
    double den = 0.0;
    for (std::size_t i = 0; i < values.size(); ++i) {
        const double dx = static_cast<double>(i) - mean_x;
        num += dx * (values[i] - mean_y);
        den += dx * dx;
    }
    return den > 0.0 ? num / den : 0.0;
}

bool BenchReport::all_passed() const noexcept {
    for (const auto& sc : scenarios) {
        if (!sc.passed) return false;
    }
    for (const auto& g : gates) {
        if (!g.passed) return false;
    }
    return true;
}

std::string json_escape(std::string_view text) {
    std::string out;
    out.reserve(text.size() + 8);
    for (const unsigned char c : text) {
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (c >= 32 && c <= 126) out.push_back(static_cast<char>(c));
        else out.push_back('?');
    }
    return out;
}

std::string BenchReport::to_json() const {
    std::ostringstream out;
    out << std::fixed << std::setprecision(4);
    out << "{\n"
        << "  \"suite\": \"" << json_escape(suite) << "\",\n"
        << "  \"revision\": \"" << json_escape(revision) << "\",\n"
        << "  \"environment\": \"" << json_escape(environment) << "\",\n"
        << "  \"scenarios\": [\n";
    for (std::size_t i = 0; i < scenarios.size(); ++i) {
        const auto& sc = scenarios[i];
        out << "    {\"name\":\"" << json_escape(sc.name) << "\","
            << "\"profile\":\"" << json_escape(sc.profile) << "\","
            << "\"passed\":" << (sc.passed ? "true" : "false") << ","
            << "\"raw_latency\":" << quantiles_to_json(sc.raw_latency) << ","
            << "\"co_latency\":" << quantiles_to_json(sc.co_latency) << ","
            << "\"metrics\":{";
        bool first = true;
        for (const auto& [k, v] : sc.metrics) {
            if (!first) out << ',';
            first = false;
            out << '"' << json_escape(k) << "\":" << v;
        }
        out << "},\"detail\":\"" << json_escape(sc.detail) << "\"}";
        if (i + 1 < scenarios.size()) out << ',';
        out << '\n';
    }
    out << "  ],\n  \"gates\": [\n";
    for (std::size_t i = 0; i < gates.size(); ++i) {
        const auto& g = gates[i];
        out << "    {\"id\":\"" << json_escape(g.id) << "\","
            << "\"name\":\"" << json_escape(g.name) << "\","
            << "\"passed\":" << (g.passed ? "true" : "false") << ","
            << "\"observed\":" << g.observed << ","
            << "\"limit\":" << g.limit << ","
            << "\"unit\":\"" << json_escape(g.unit) << "\","
            << "\"detail\":\"" << json_escape(g.detail) << "\"}";
        if (i + 1 < gates.size()) out << ',';
        out << '\n';
    }
    out << "  ]\n}\n";
    return out.str();
}

std::string BenchReport::to_csv() const {
    std::ostringstream out;
    out << std::fixed << std::setprecision(4);
    out << "scenario,profile,passed,n,missed,raw_p50,raw_p95,raw_p99,raw_max,co_p50,co_p95,co_p99,co_max\n";
    for (const auto& sc : scenarios) {
        out << sc.name << ',' << sc.profile << ',' << (sc.passed ? "PASS" : "FAIL") << ','
            << sc.raw_latency.n << ',' << sc.raw_latency.missed << ','
            << sc.raw_latency.p50 << ',' << sc.raw_latency.p95 << ','
            << sc.raw_latency.p99 << ',' << sc.raw_latency.max << ','
            << sc.co_latency.p50 << ',' << sc.co_latency.p95 << ','
            << sc.co_latency.p99 << ',' << sc.co_latency.max << '\n';
    }
    return out.str();
}

std::string BenchReport::to_markdown() const {
    std::ostringstream out;
    out << std::fixed << std::setprecision(3);
    out << "# XGshell Benchmark Verdict: " << suite << " (" << (all_passed() ? "PASS" : "FAIL") << ")\n\n";
    out << "- Revision: `" << revision << "`\n";
    out << "- Environment: `" << environment << "`\n\n";
    if (!gates.empty()) {
        out << "## Mandatory Spec Gates\n\n"
            << "| Gate | Check | Observed | Limit | Status | Detail |\n"
            << "| --- | --- | ---: | ---: | --- | --- |\n";
        for (const auto& g : gates) {
            out << "| " << g.id << " | " << g.name << " | " << g.observed << ' ' << g.unit
                << " | " << g.limit << ' ' << g.unit << " | " << (g.passed ? "PASS" : "FAIL")
                << " | " << g.detail << " |\n";
        }
        out << '\n';
    }
    if (!scenarios.empty()) {
        out << "## Scenarios\n\n"
            << "| Scenario | Profile | Status | n | Missed | p50 | p95 | p99 | CO p99 | Detail |\n"
            << "| --- | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | --- |\n";
        for (const auto& sc : scenarios) {
            out << "| " << sc.name << " | " << sc.profile << " | " << (sc.passed ? "PASS" : "FAIL")
                << " | " << sc.raw_latency.n << " | " << sc.raw_latency.missed
                << " | " << sc.raw_latency.p50 << " | " << sc.raw_latency.p95
                << " | " << sc.raw_latency.p99 << " | " << sc.co_latency.p99
                << " | " << sc.detail << " |\n";
        }
    }
    return out.str();
}

std::optional<BenchReport> BenchReport::from_json(std::string_view json) {
    JsonReader r(json);
    BenchReport report;
    if (!r.consume('{')) return std::nullopt;
    if (!r.consume('}')) {
        for (;;) {
            std::string key;
            if (!r.parse_string(key) || !r.consume(':')) return std::nullopt;
            if (key == "suite") {
                if (!r.parse_string(report.suite)) return std::nullopt;
            } else if (key == "revision") {
                if (!r.parse_string(report.revision)) return std::nullopt;
            } else if (key == "environment") {
                if (!r.parse_string(report.environment)) return std::nullopt;
            } else if (key == "scenarios") {
                if (!r.consume('[')) return std::nullopt;
                if (!r.consume(']')) {
                    for (;;) {
                        ScenarioResult sc;
                        if (!r.parse_scenario(sc)) return std::nullopt;
                        report.scenarios.push_back(std::move(sc));
                        if (r.consume(']')) break;
                        if (!r.consume(',')) return std::nullopt;
                    }
                }
            } else if (key == "gates") {
                if (!r.consume('[')) return std::nullopt;
                if (!r.consume(']')) {
                    for (;;) {
                        GateResult g;
                        if (!r.parse_gate(g)) return std::nullopt;
                        report.gates.push_back(std::move(g));
                        if (r.consume(']')) break;
                        if (!r.consume(',')) return std::nullopt;
                    }
                }
            } else {
                return std::nullopt;
            }
            if (r.consume('}')) break;
            if (!r.consume(',')) return std::nullopt;
        }
    }
    return r.eof() ? std::optional<BenchReport>(std::move(report)) : std::nullopt;
}

bool write_text_file(const std::string& path, std::string_view content) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    return static_cast<bool>(out);
}

std::optional<std::string> read_text_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return std::nullopt;
    std::ostringstream ss;
    ss << in.rdbuf();
    if (in.bad()) return std::nullopt;
    return ss.str();
}

}  // namespace xgshell::bench
