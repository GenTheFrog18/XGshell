#include "xgshell/s03/damage_planner.hpp"

#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <vector>

namespace {

using namespace xgshell::s02;
using namespace xgshell::s03;

void check(bool ok, const char* msg) {
    if (!ok) throw std::runtime_error(msg);
}

bool overlaps(const Rect& a, const Rect& b) {
    return a.x < b.x + static_cast<int>(b.width) && b.x < a.x + static_cast<int>(a.width) &&
           a.y < b.y + static_cast<int>(b.height) && b.y < a.y + static_cast<int>(a.height);
}

void verify_non_overlapping(const std::vector<Rect>& rects, unsigned w, unsigned h) {
    for (std::size_t i = 0; i < rects.size(); ++i) {
        const auto& r = rects[i];
        check(r.x >= 0 && r.y >= 0 && r.width > 0 && r.height > 0 &&
              r.x + static_cast<int>(r.width) <= static_cast<int>(w) &&
              r.y + static_cast<int>(r.height) <= static_cast<int>(h), "rect clipped inside window");
        for (std::size_t j = i + 1; j < rects.size(); ++j) {
            check(!overlaps(r, rects[j]), "planned rectangles must not overlap");
        }
    }
}

void test_distant_pair_preserved() {
    const std::vector<Rect> input{{0, 0, 100, 100}, {1820, 980, 100, 100}};
    const auto plan = plan_damage(input, 1920, 1080);
    check(plan.kind == DamagePlan::Kind::Regions, "distant pair stays regions");
    check(plan.rects.size() == 2, "distant 100x100 pair must not collapse into 1920x1080 box");
    verify_non_overlapping(plan.rects, 1920, 1080);
}

void test_nearby_and_overlapping_merged() {
    const std::vector<Rect> input{{10, 10, 100, 20}, {10, 32, 100, 20}, {50, 15, 30, 30}};
    const auto plan = plan_damage(input, 800, 600);
    check(plan.kind == DamagePlan::Kind::Regions && plan.rects.size() == 1, "nearby lines merge cleanly");
    check(plan.rects.front() == Rect{10, 10, 100, 42}, "merged bounds match exact union");
}

void test_clipping_and_empty() {
    const std::vector<Rect> outside{{-50, -50, 40, 40}, {800, 600, 10, 10}};
    check(plan_damage(outside, 800, 600).kind == DamagePlan::Kind::Empty, "out-of-bounds rects are empty");
    const std::vector<Rect> partial{{-10, -5, 30, 20}};
    const auto plan = plan_damage(partial, 100, 100);
    check(plan.rects.size() == 1 && plan.rects.front() == Rect{0, 0, 20, 15}, "partial edge rect clipped");
}

void test_fragmentation_cap_and_full_fallback() {
    std::vector<Rect> grid;
    for (int gy = 0; gy < 10; ++gy) {
        for (int gx = 0; gx < 10; ++gx) {
            grid.push_back({gx * 100, gy * 100, 20, 20});
        }
    }
    DamageMergePolicy policy;
    policy.max_regions = 16;
    const auto plan = plan_damage(grid, 1000, 1000, policy);
    check(plan.kind == DamagePlan::Kind::Regions && plan.rects.size() <= 16, "enforces max_regions cap");
    verify_non_overlapping(plan.rects, 1000, 1000);

    const std::vector<Rect> heavy{{0, 0, 390, 990}, {610, 0, 390, 990}};
    const auto full = plan_damage(heavy, 1000, 1000);
    check(full.kind == DamagePlan::Kind::Full && full.rects.size() == 1 &&
          full.rects.front() == Rect{0, 0, 1000, 1000}, "high coverage collapses to full");
}

void test_transitive_absorption_keeps_tail_disjoint() {
    // Union of rects 2 and 3 absorbs rects 0 and 1, shifting the crossing tail pair left.
    const std::vector<Rect> input{
        {10, 10, 20, 20}, {40, 10, 20, 20}, {0, 0, 10, 40}, {5, 35, 65, 10},
        {500, 500, 200, 20}, {590, 410, 20, 200},
    };
    const auto plan = plan_damage(input, 1000, 1000);
    check(plan.kind == DamagePlan::Kind::Regions && plan.rects.size() == 2,
          "tail crossing pair must be merged after earlier absorption");
    verify_non_overlapping(plan.rects, 1000, 1000);
}

}  // namespace

int main() {
    try {
        test_distant_pair_preserved();
        test_nearby_and_overlapping_merged();
        test_clipping_and_empty();
        test_fragmentation_cap_and_full_fallback();
        test_transitive_absorption_keeps_tail_disjoint();
        std::cout << "Damage planner verified disjoint preservation, merging, clipping, and caps\n";
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
