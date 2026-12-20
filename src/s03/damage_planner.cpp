#include "xgshell/s03/damage_planner.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>

namespace xgshell::s03 {
namespace {

struct Box {
    int x0, y0, x1, y1;
};

std::uint64_t box_area(const Box& b) noexcept {
    return static_cast<std::uint64_t>(b.x1 - b.x0) * static_cast<std::uint64_t>(b.y1 - b.y0);
}

bool boxes_overlap(const Box& a, const Box& b) noexcept {
    return a.x0 < b.x1 && b.x0 < a.x1 && a.y0 < b.y1 && b.y0 < a.y1;
}

Box box_union(const Box& a, const Box& b) noexcept {
    return {std::min(a.x0, b.x0), std::min(a.y0, b.y0),
            std::max(a.x1, b.x1), std::max(a.y1, b.y1)};
}

// Absorb any boxes that overlap a newly merged box so invariants hold after every merge.
void absorb_overlaps(std::vector<Box>& boxes, std::size_t idx) {
    bool merged = true;
    while (merged) {
        merged = false;
        for (std::size_t k = 0; k < boxes.size();) {
            if (k != idx && boxes_overlap(boxes[idx], boxes[k])) {
                boxes[idx] = box_union(boxes[idx], boxes[k]);
                boxes.erase(boxes.begin() + static_cast<std::ptrdiff_t>(k));
                if (k < idx) --idx;
                merged = true;
            } else {
                ++k;
            }
        }
    }
}

std::uint64_t merge_waste(const std::vector<Box>& boxes, std::size_t i, std::size_t j) noexcept {
    const Box u = box_union(boxes[i], boxes[j]);
    std::uint64_t covered = box_area(boxes[i]) + box_area(boxes[j]);
    for (std::size_t k = 0; k < boxes.size(); ++k) {
        if (k == i || k == j || !boxes_overlap(u, boxes[k])) continue;
        // Include area of any third box already inside the merged envelope.
        const int ox0 = std::max(u.x0, boxes[k].x0);
        const int oy0 = std::max(u.y0, boxes[k].y0);
        const int ox1 = std::min(u.x1, boxes[k].x1);
        const int oy1 = std::min(u.y1, boxes[k].y1);
        if (ox0 < ox1 && oy0 < oy1) {
            covered += static_cast<std::uint64_t>(ox1 - ox0) * static_cast<std::uint64_t>(oy1 - oy0);
        }
    }
    const auto u_area = box_area(u);
    return u_area > covered ? u_area - covered : 0;
}

}  // namespace

DamagePlan plan_damage(std::span<const s02::Rect> raw, unsigned width, unsigned height,
                       DamageMergePolicy policy) {
    if (!width || !height || raw.empty()) return {DamagePlan::Kind::Empty, {}};
    const int max_x = static_cast<int>(width);
    const int max_y = static_cast<int>(height);
    const std::size_t cap = std::clamp<unsigned>(policy.max_regions, 1, 64);

    std::vector<Box> boxes;
    boxes.reserve(std::min<std::size_t>(raw.size(), 256));
    for (const auto& r : raw) {
        if (!r.width || !r.height) continue;
        const int x0 = std::max(0, r.x);
        const int y0 = std::max(0, r.y);
        const int x1 = std::min<std::int64_t>(max_x, static_cast<std::int64_t>(r.x) + r.width);
        const int y1 = std::min<std::int64_t>(max_y, static_cast<std::int64_t>(r.y) + r.height);
        if (x0 < x1 && y0 < y1) boxes.push_back({x0, y0, x1, y1});
    }
    if (boxes.empty()) return {DamagePlan::Kind::Empty, {}};

    // Extreme fragmentation short-circuits directly to the enclosing box before O(N^2) passes.
    if (boxes.size() > 512) {
        Box extent = boxes.front();
        for (const auto& b : boxes) extent = box_union(extent, b);
        boxes = {extent};
    }

    // Pass 1: eliminate any overlapping input boxes first.
    for (std::size_t i = 0; i < boxes.size(); ++i) absorb_overlaps(boxes, i);

    // Pass 2: merge nearby pairs only when added wasted area stays within policy bounds.
    bool changed = true;
    while (changed && boxes.size() > 1) {
        changed = false;
        for (std::size_t i = 0; i < boxes.size() && !changed; ++i) {
            for (std::size_t j = i + 1; j < boxes.size(); ++j) {
                const auto waste = merge_waste(boxes, i, j);
                const auto combined = box_area(boxes[i]) + box_area(boxes[j]);
                if (waste <= policy.free_merge_pixels ||
                    waste * 100 <= combined * policy.max_waste_percent) {
                    boxes[i] = box_union(boxes[i], boxes[j]);
                    boxes.erase(boxes.begin() + static_cast<std::ptrdiff_t>(j));
                    absorb_overlaps(boxes, i);
                    changed = true;
                    break;
                }
            }
        }
    }

    // Pass 3: enforce wire region-count cap via greedy lowest-waste merges.
    while (boxes.size() > cap) {
        std::size_t best_i = 0, best_j = 1;
        std::uint64_t best_waste = std::numeric_limits<std::uint64_t>::max();
        for (std::size_t i = 0; i < boxes.size(); ++i) {
            for (std::size_t j = i + 1; j < boxes.size(); ++j) {
                const auto waste = merge_waste(boxes, i, j);
                if (waste < best_waste) {
                    best_waste = waste;
                    best_i = i;
                    best_j = j;
                }
            }
        }
        boxes[best_i] = box_union(boxes[best_i], boxes[best_j]);
        boxes.erase(boxes.begin() + static_cast<std::ptrdiff_t>(best_j));
        absorb_overlaps(boxes, best_i);
    }

    std::uint64_t total_area = 0;
    for (const auto& b : boxes) total_area += box_area(b);
    const auto window_area = static_cast<std::uint64_t>(width) * height;
    if (boxes.size() > 1 && total_area * 100 >= window_area * policy.full_coverage_percent) {
        return {DamagePlan::Kind::Full, {s02::Rect{0, 0, width, height}}};
    }

    std::sort(boxes.begin(), boxes.end(), [](const Box& a, const Box& b) {
        return a.y0 != b.y0 ? a.y0 < b.y0 : a.x0 < b.x0;
    });
    DamagePlan plan{DamagePlan::Kind::Regions, {}};
    plan.rects.reserve(boxes.size());
    for (const auto& b : boxes) {
        plan.rects.push_back({b.x0, b.y0, static_cast<unsigned>(b.x1 - b.x0),
                              static_cast<unsigned>(b.y1 - b.y0)});
    }
    return plan;
}

}  // namespace xgshell::s03
