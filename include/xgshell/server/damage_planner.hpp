#pragma once

#include "xgshell/server/window_model.hpp"

#include <span>
#include <vector>

namespace xgshell::server {

struct DamagePlan {
    enum class Kind { Empty, Regions, Full } kind = Kind::Empty;
    std::vector<Rect> rects;
};

struct DamageMergePolicy {
    unsigned max_regions = 64;
    std::uint64_t free_merge_pixels = 1024;
    unsigned max_waste_percent = 25;
    unsigned full_coverage_percent = 75;
};

// Clips and merges raw damage rects into disjoint regions.
[[nodiscard]] DamagePlan plan_damage(std::span<const Rect> raw, unsigned width, unsigned height,
                                     DamageMergePolicy policy = {});

}  // namespace xgshell::server
