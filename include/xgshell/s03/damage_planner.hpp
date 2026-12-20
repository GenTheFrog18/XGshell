#pragma once

#include "xgshell/s02/window_model.hpp"

#include <span>
#include <vector>

namespace xgshell::s03 {

struct DamagePlan {
    enum class Kind { Empty, Regions, Full } kind = Kind::Empty;
    std::vector<s02::Rect> rects;
};

struct DamageMergePolicy {
    unsigned max_regions = 64;
    std::uint64_t free_merge_pixels = 1024;
    unsigned max_waste_percent = 25;
    unsigned full_coverage_percent = 75;
};

// Pure planner turning raw damage rects into clipped, non-overlapping, bounded regions.
[[nodiscard]] DamagePlan plan_damage(std::span<const s02::Rect> raw, unsigned width, unsigned height,
                                     DamageMergePolicy policy = {});

}  // namespace xgshell::s03
