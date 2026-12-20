#include "proc_probe.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <csignal>
#include <fstream>
#include <set>
#include <sstream>
#include <sys/utsname.h>
#include <unistd.h>

namespace xgshell::bench {
namespace {

namespace fs = std::filesystem;

struct StatRow {
    pid_t pid = 0;
    pid_t ppid = 0;
    std::uint64_t ticks = 0;
    char state = '?';
};

bool read_stat(pid_t pid, StatRow& row) {
    std::ifstream in("/proc/" + std::to_string(pid) + "/stat");
    std::string line;
    if (!std::getline(in, line)) return false;
    const auto end = line.rfind(") ");
    if (end == std::string::npos || end + 2 >= line.size()) return false;
    std::string_view rest(line.data() + end + 2, line.size() - (end + 2));
    auto next = [&]() -> std::string_view {
        while (!rest.empty() && rest.front() == ' ') rest.remove_prefix(1);
        const auto sp = rest.find(' ');
        const auto tok = sp == std::string_view::npos ? rest : rest.substr(0, sp);
        rest = sp == std::string_view::npos ? std::string_view{} : rest.substr(sp + 1);
        return tok;
    };
    const auto parse_u64 = [](std::string_view tok, std::uint64_t& out) {
        if (tok.empty()) return false;
        const auto res = std::from_chars(tok.data(), tok.data() + tok.size(), out);
        return res.ec == std::errc{} && res.ptr == tok.data() + tok.size();
    };
    const auto st = next();
    std::uint64_t ppid = 0;
    if (st.size() != 1 || !parse_u64(next(), ppid)) return false;
    row.pid = pid;
    row.state = st.front();
    row.ppid = static_cast<pid_t>(ppid);
    for (int f = 5; f <= 13; ++f) (void)next();
    std::uint64_t utime = 0;
    std::uint64_t stime = 0;
    if (!parse_u64(next(), utime) || !parse_u64(next(), stime)) return false;
    row.ticks = utime + stime;
    return true;
}

std::uint64_t parse_kib_field(const std::string& path, std::string_view key) {
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        if (line.rfind(key, 0) != 0) continue;
        std::string_view rest(line.data() + key.size(), line.size() - key.size());
        while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t')) rest.remove_prefix(1);
        std::uint64_t val = 0;
        const auto res = std::from_chars(rest.data(), rest.data() + rest.size(), val);
        if (res.ec == std::errc{}) return val;
    }
    return 0;
}

std::vector<StatRow> collect_tree(const std::vector<pid_t>& roots) {
    std::vector<StatRow> all;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator("/proc", ec)) {
        const auto name = entry.path().filename().string();
        if (name.empty() || name.front() < '0' || name.front() > '9') continue;
        pid_t pid = 0;
        const auto res = std::from_chars(name.data(), name.data() + name.size(), pid);
        if (res.ec != std::errc{} || res.ptr != name.data() + name.size()) continue;
        StatRow row;
        if (read_stat(pid, row) && row.state != 'Z' && row.state != 'X') all.push_back(row);
    }
    std::set<pid_t> active(roots.begin(), roots.end());
    bool grew = true;
    while (grew) {
        grew = false;
        for (const auto& row : all) {
            if (active.count(row.ppid) && active.insert(row.pid).second) grew = true;
        }
    }
    std::vector<StatRow> out;
    for (const auto& row : all) {
        if (active.count(row.pid)) out.push_back(row);
    }
    return out;
}

}  // namespace

ProcTreeProbe::ProcTreeProbe(std::vector<pid_t> roots) : roots_(std::move(roots)) {}

ProcSample ProcTreeProbe::sample_now() {
    const auto now_us = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    const auto rows = collect_tree(roots_);
    ProcSample s;
    s.process_count = static_cast<unsigned>(rows.size());
    for (const auto& row : rows) {
        const std::string base = "/proc/" + std::to_string(row.pid);
        const auto pss = parse_kib_field(base + "/smaps_rollup", "Pss:");
        const auto rss = parse_kib_field(base + "/status", "VmRSS:");
        const auto hwm = parse_kib_field(base + "/status", "VmHWM:");
        s.pss_kib += pss > 0 ? pss : rss;
        s.rss_kib += rss;
        s.peak_rss_kib += hwm > 0 ? hwm : rss;
        s.cpu_ticks += row.ticks;
    }
    if (!initialized_) {
        first_ticks_ = s.cpu_ticks;
        first_wall_us_ = now_us;
        initialized_ = true;
    }
    last_ticks_ = std::max(last_ticks_, s.cpu_ticks);
    last_wall_us_ = now_us;
    peak_pss_kib_ = std::max(peak_pss_kib_, s.pss_kib);
    peak_rss_kib_ = std::max(peak_rss_kib_, s.rss_kib);
    pss_series_.push_back(static_cast<double>(s.pss_kib));
    return s;
}

double ProcTreeProbe::mean_cpu_percent() const noexcept {
    if (!initialized_ || last_wall_us_ <= first_wall_us_) return 0.0;
    const long hz = ::sysconf(_SC_CLK_TCK);
    if (hz <= 0) return 0.0;
    const double cpu_sec = static_cast<double>(last_ticks_ - first_ticks_) / static_cast<double>(hz);
    const double wall_sec = static_cast<double>(last_wall_us_ - first_wall_us_) / 1e6;
    return wall_sec > 0.0 ? (cpu_sec / wall_sec) * 100.0 : 0.0;
}

std::string verify_no_leaks(const std::vector<pid_t>& owned_pids,
                            const std::vector<std::string>& display_numbers,
                            const std::vector<fs::path>& runtime_dirs) {
    std::ostringstream issues;
    for (pid_t pid : owned_pids) {
        if (pid > 0 && ::kill(pid, 0) == 0) {
            StatRow row;
            if (read_stat(pid, row) && row.state != 'Z' && row.state != 'X') {
                issues << "surviving PID " << pid << "; ";
            }
        }
    }
    std::error_code ec;
    for (const auto& num : display_numbers) {
        if (fs::exists("/tmp/.X" + num + "-lock", ec)) issues << "leftover /tmp/.X" << num << "-lock; ";
        if (fs::exists("/tmp/.X11-unix/X" + num, ec)) issues << "leftover /tmp/.X11-unix/X" << num << "; ";
    }
    for (const auto& dir : runtime_dirs) {
        if (fs::exists(dir, ec)) issues << "leftover dir " << dir.string() << "; ";
    }
    return issues.str();
}

std::string host_environment_summary() {
    utsname uts{};
    std::ostringstream out;
    if (::uname(&uts) == 0) {
        out << uts.sysname << ' ' << uts.release << ' ' << uts.machine;
    } else {
        out << "linux";
    }
    const long cpus = ::sysconf(_SC_NPROCESSORS_ONLN);
    if (cpus > 0) out << ", " << cpus << " vCPU";
    return out.str();
}

}  // namespace xgshell::bench
