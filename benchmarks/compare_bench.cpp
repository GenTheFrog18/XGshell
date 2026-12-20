#include "stats.hpp"

#include <cmath>
#include <iomanip>
#include <iostream>
#include <map>
#include <sstream>
#include <string>

namespace {

using namespace xgshell::bench;

std::string pct_delta(double base, double head) {
    if (std::abs(base) < 1e-9) return "n/a";
    const double pct = ((head - base) / base) * 100.0;
    std::ostringstream out;
    out << std::fixed << std::setprecision(1) << (pct >= 0.0 ? "+" : "") << pct << '%';
    return out.str();
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::cerr << "Usage: xgshell-bench-compare <base.json> <head.json> [out.md]\n";
        return 2;
    }
    const auto base_raw = read_text_file(argv[1]);
    const auto head_raw = read_text_file(argv[2]);
    if (!base_raw || !head_raw) {
        std::cerr << "Failed to read input JSON files\n";
        return 1;
    }
    const auto base = BenchReport::from_json(*base_raw);
    const auto head = BenchReport::from_json(*head_raw);
    if (!base || !head) {
        std::cerr << "Failed to parse input JSON files\n";
        return 1;
    }

    std::map<std::string, const ScenarioResult*> base_map;
    for (const auto& sc : base->scenarios) base_map[sc.name + "@" + sc.profile] = &sc;

    std::ostringstream out;
    out << std::fixed << std::setprecision(2);
    out << "# XGshell A/B Comparison: `" << base->revision << "` vs `" << head->revision << "`\n\n";
    out << "- Baseline: `" << base->revision << "` (" << (base->all_passed() ? "PASS" : "FAIL") << ")\n";
    out << "- Candidate: `" << head->revision << "` (" << (head->all_passed() ? "PASS" : "FAIL") << ")\n\n";
    out << "| Scenario | Profile | Base p50 | Head p50 | Delta | Base CO p99 | Head CO p99 | Delta | Base Wire B | Head Wire B | Delta |\n";
    out << "| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |\n";

    for (const auto& hsc : head->scenarios) {
        const auto key = hsc.name + "@" + hsc.profile;
        const auto it = base_map.find(key);
        if (it == base_map.end()) continue;
        const auto& bsc = *it->second;
        const double bw_b = bsc.metrics.count("wire_s2c_bytes") ? bsc.metrics.at("wire_s2c_bytes") : 0.0;
        const double bw_h = hsc.metrics.count("wire_s2c_bytes") ? hsc.metrics.at("wire_s2c_bytes") : 0.0;
        out << "| " << hsc.name << " | " << hsc.profile
            << " | " << bsc.raw_latency.p50 << " | " << hsc.raw_latency.p50
            << " | " << pct_delta(bsc.raw_latency.p50, hsc.raw_latency.p50)
            << " | " << bsc.co_latency.p99 << " | " << hsc.co_latency.p99
            << " | " << pct_delta(bsc.co_latency.p99, hsc.co_latency.p99)
            << " | " << bw_b << " | " << bw_h
            << " | " << pct_delta(bw_b, bw_h) << " |\n";
    }

    const auto md = out.str();
    std::cout << md << '\n';
    if (argc >= 4) (void)write_text_file(argv[3], md);
    return head->all_passed() ? 0 : 1;
}
