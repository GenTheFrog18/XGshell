#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace xgshell::bench {

template <typename T>
inline void do_not_optimize(const T& value) noexcept {
    asm volatile("" : : "r,m"(value) : "memory");
}

struct Quantiles {
    std::uint64_t n = 0;
    std::uint64_t missed = 0;
    double min = 0.0;
    double p50 = 0.0;
    double p95 = 0.0;
    double p99 = 0.0;
    double p99_9 = 0.0;
    double max = 0.0;
    double mean = 0.0;
    double stddev = 0.0;
    double iqr = 0.0;
    double ci95_low = 0.0;
    double ci95_high = 0.0;
    bool low_sample_p99 = true;
};

class SampleSeries {
public:
    void reserve(std::size_t count);
    void record(double value, double expected_interval = 0.0);
    void record_missed() noexcept { ++missed_; }
    void clear() noexcept;

    [[nodiscard]] std::size_t raw_size() const noexcept { return raw_.size(); }
    [[nodiscard]] std::uint64_t missed() const noexcept { return missed_; }
    [[nodiscard]] Quantiles raw_summary() const;
    [[nodiscard]] Quantiles co_summary() const;

private:
    std::vector<double> raw_;
    std::vector<double> co_;
    std::uint64_t missed_ = 0;
};

[[nodiscard]] Quantiles summarize_samples(std::span<const double> values, std::uint64_t missed = 0);
[[nodiscard]] double linear_slope(std::span<const double> values) noexcept;

struct GateResult {
    std::string id;
    std::string name;
    bool passed = false;
    double observed = 0.0;
    double limit = 0.0;
    std::string unit;
    std::string detail;
};

struct ScenarioResult {
    std::string name;
    std::string profile;
    bool passed = true;
    Quantiles raw_latency;
    Quantiles co_latency;
    std::map<std::string, double> metrics;
    std::string detail;
};

struct BenchReport {
    std::string suite;
    std::string revision;
    std::string environment;
    std::vector<ScenarioResult> scenarios;
    std::vector<GateResult> gates;

    [[nodiscard]] bool all_passed() const noexcept;
    [[nodiscard]] std::string to_json() const;
    [[nodiscard]] std::string to_csv() const;
    [[nodiscard]] std::string to_markdown() const;
    [[nodiscard]] static std::optional<BenchReport> from_json(std::string_view json);
};

[[nodiscard]] std::string json_escape(std::string_view text);
[[nodiscard]] bool write_text_file(const std::string& path, std::string_view content);
[[nodiscard]] std::optional<std::string> read_text_file(const std::string& path);

}  // namespace xgshell::bench
