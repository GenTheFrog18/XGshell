#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <sys/types.h>
#include <vector>

namespace xgshell::bench {

struct ProcSample {
    std::uint64_t pss_kib = 0;
    std::uint64_t rss_kib = 0;
    std::uint64_t peak_rss_kib = 0;
    std::uint64_t cpu_ticks = 0;
    unsigned process_count = 0;
};

class ProcTreeProbe {
public:
    explicit ProcTreeProbe(std::vector<pid_t> roots);
    [[nodiscard]] ProcSample sample_now();
    [[nodiscard]] double mean_cpu_percent() const noexcept;
    [[nodiscard]] std::uint64_t peak_pss_kib() const noexcept { return peak_pss_kib_; }
    [[nodiscard]] std::uint64_t peak_rss_kib() const noexcept { return peak_rss_kib_; }
    [[nodiscard]] const std::vector<double>& pss_series_kib() const noexcept { return pss_series_; }

private:
    std::vector<pid_t> roots_;
    std::uint64_t first_ticks_ = 0;
    std::uint64_t last_ticks_ = 0;
    std::uint64_t first_wall_us_ = 0;
    std::uint64_t last_wall_us_ = 0;
    std::uint64_t peak_pss_kib_ = 0;
    std::uint64_t peak_rss_kib_ = 0;
    bool initialized_ = false;
    std::vector<double> pss_series_;
};

[[nodiscard]] std::string verify_no_leaks(const std::vector<pid_t>& owned_pids,
                                          const std::vector<std::string>& display_numbers,
                                          const std::vector<std::filesystem::path>& runtime_dirs);

[[nodiscard]] std::string host_environment_summary();

}  // namespace xgshell::bench
