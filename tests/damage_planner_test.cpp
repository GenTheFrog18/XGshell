#include "xgshell/server/damage_planner.hpp"
#include "xgshell/server/pixel_diff.hpp"

#include <cstdint>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <vector>

namespace {

using namespace xgshell::server;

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

void fill_box(std::vector<std::uint8_t>& buf, unsigned stride_px, unsigned ch,
              Rect r, std::uint8_t val) {
    for (unsigned y = 0; y < r.height; ++y) {
        const auto row = (static_cast<std::size_t>(r.y) + y) * stride_px + static_cast<std::size_t>(r.x);
        std::memset(buf.data() + row * ch, val, static_cast<std::size_t>(r.width) * ch);
    }
}

void test_pixel_diff_exact() {
    // Case 1: xterm backspace clears an entire line but only one 8x16 glyph changed.
    {
        const unsigned w = 800, h = 600, ch = 3;
        std::vector<std::uint8_t> shadow(static_cast<std::size_t>(w) * h * ch, 0x10);
        const Rect strip{80, 100, 720, 16};
        std::vector<std::uint8_t> patch(static_cast<std::size_t>(strip.width) * strip.height * ch, 0x10);
        fill_box(patch, strip.width, ch, {0, 0, 8, 16}, 0xe0);
        const auto diffs = diff_pixels_exact(shadow, patch, w, h, ch, strip);
        check(diffs.size() == 1 && diffs.front() == Rect{80, 100, 8, 16},
              "xterm line clear must emit only the exact changed glyph");
    }

    // Case 2: browser full-window blit with only a small spinner and search box changed.
    {
        const unsigned w = 1920, h = 1080, ch = 3;
        std::vector<std::uint8_t> shadow(static_cast<std::size_t>(w) * h * ch, 0x22);
        std::vector<std::uint8_t> patch = shadow;
        fill_box(patch, w, ch, {120, 44, 24, 24}, 0x99);
        fill_box(patch, w, ch, {600, 18, 120, 28}, 0xcc);
        const auto diffs = diff_pixels_exact(shadow, patch, w, h, ch, {0, 0, w, h});
        check(diffs.size() == 2, "full-window blit emits only two tight changed boxes");
        verify_non_overlapping(diffs, w, h);
        std::uint64_t area = 0;
        for (const auto& r : diffs) area += static_cast<std::uint64_t>(r.width) * r.height;
        check(area == 24U * 24U + 120U * 28U, "browser blit pixel diff must have zero inflation");
    }

    // Case 3: identical full-window repaint produces zero rects.
    {
        const unsigned w = 321, h = 213, ch = 4;
        std::vector<std::uint8_t> shadow(static_cast<std::size_t>(w) * h * ch, 0x44);
        const auto diffs = diff_pixels_exact(shadow, shadow, w, h, ch, {0, 0, w, h});
        check(diffs.empty(), "identical repaint must produce zero changed rects");
    }

    // Case 4: single-pixel changes at opposite corners on odd dimensions and RGBA32.
    {
        const unsigned w = 131, h = 93, ch = 4;
        std::vector<std::uint8_t> shadow(static_cast<std::size_t>(w) * h * ch, 0x00);
        std::vector<std::uint8_t> patch = shadow;
        patch[0] = 0x55;
        patch[patch.size() - 1] = 0xff;
        const auto diffs = diff_pixels_exact(shadow, patch, w, h, ch, {0, 0, w, h});
        check(diffs.size() == 2 && diffs[0] == Rect{0, 0, 1, 1} && diffs[1] == Rect{130, 92, 1, 1},
              "corner single-pixel changes must trim to 1x1 boxes");
    }

    // Case 5: raw BGRX32 ignores garbage top byte when ignore_alpha is true.
    {
        const unsigned w = 128, h = 64;
        std::vector<std::uint8_t> shadow(static_cast<std::size_t>(w) * h * 4U, 0x10);
        std::vector<std::uint8_t> patch = shadow;
        for (std::size_t i = 3; i < patch.size(); i += 4) patch[i] = 0xfe;
        check(diff_bgrx32_exact(shadow, patch, w * 4U, w, h, {0, 0, w, h}, true).empty(),
              "BGRX32 must ignore undefined padding byte");
        check(!diff_bgrx32_exact(shadow, patch, w * 4U, w, h, {0, 0, w, h}, false).empty(),
              "BGRA32 must detect alpha channel changes");
        patch[(20U * w + 37U) * 4U + 1] = 0x99;
        const auto exact = diff_bgrx32_exact(shadow, patch, w * 4U, w, h, {0, 0, w, h}, true);
        check(exact.size() == 1 && exact.front() == Rect{37, 20, 1, 1},
              "BGRX32 trims single changed pixel even with padding noise");
    }
    // Case 6: zero-waste tight policy keeps L-shaped hover and video+toolbar pixel-exact.
    {
        const unsigned w = 1920, h = 1080;
        std::vector<std::uint8_t> shadow(static_cast<std::size_t>(w) * h * 4U, 0x18);
        std::vector<std::uint8_t> patch = shadow;
        // Video region crossing parallel stripe boundaries plus a disjoint popup hover highlight.
        fill_box(patch, w, 4, {200, 180, 1280, 720}, 0x77);
        fill_box(patch, w, 4, {1600, 40, 240, 24}, 0xcc);
        fill_box(patch, w, 4, {1600, 64, 32, 160}, 0xdd);
        const auto exact = diff_bgrx32_exact(shadow, patch, w * 4U, w, h, {0, 0, w, h}, true);
        DamageMergePolicy strict;
        strict.max_regions = 64;
        strict.free_merge_pixels = 0;
        strict.max_waste_percent = 0;
        strict.full_coverage_percent = 100;
        const auto plan = plan_damage(exact, w, h, strict);
        check(plan.kind == DamagePlan::Kind::Regions, "strict policy keeps disjoint regions");
        verify_non_overlapping(plan.rects, w, h);
        std::uint64_t area = 0;
        for (const auto& r : plan.rects) area += static_cast<std::uint64_t>(r.width) * r.height;
        const std::uint64_t expected_area = 1280ULL * 720ULL + 240ULL * 24ULL + 32ULL * 160ULL;
        check(area == expected_area, "zero non-moving pixels may be added across stripes or L-shapes");
    }
    // Case 7: >512 fragmented rects inside a 720p video area must not collapse to the full 1080p window.
    {
        std::vector<Rect> burst;
        for (int y = 180; y < 860; y += 24) {
            for (int x = 200; x < 1400; x += 48) {
                burst.push_back({x, y, 16, 12});
            }
        }
        check(burst.size() > 600, "burst exceeds old 512 whole-screen collapse threshold");
        const auto plan = plan_damage(burst, 1920, 1080);
        check(plan.kind == DamagePlan::Kind::Regions && !plan.rects.empty() && plan.rects.size() <= 16,
              "large fragmented burst condenses via spatial grid into compact regions");
        verify_non_overlapping(plan.rects, 1920, 1080);
        std::uint64_t area = 0;
        for (const auto& r : plan.rects) area += static_cast<std::uint64_t>(r.width) * r.height;
        check(area < 1920ULL * 1080ULL * 60 / 100, "spatial grid must not blast the full 1080p window");
    }
}

}  // namespace

int main() {
    try {
        test_distant_pair_preserved();
        test_nearby_and_overlapping_merged();
        test_clipping_and_empty();
        test_fragmentation_cap_and_full_fallback();
        test_transitive_absorption_keeps_tail_disjoint();
        test_pixel_diff_exact();
        std::cout << "Damage planner and pixel diff verified exact bounds, merging, clipping, and caps\n";
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
