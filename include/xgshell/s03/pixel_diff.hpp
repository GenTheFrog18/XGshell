#pragma once

#include "xgshell/s02/window_model.hpp"

#include <cstdint>
#include <span>
#include <vector>

namespace xgshell::s03 {

// returns pixel-exact changed boxes inside area by comparing patch against shadow
[[nodiscard]] std::vector<s02::Rect> diff_pixels_exact(
    std::span<const std::uint8_t> shadow,
    std::span<const std::uint8_t> patch,
    unsigned frame_width,
    unsigned frame_height,
    unsigned channels,
    s02::Rect area);

// returns pixel-exact changed boxes directly on raw 32-bit BGRX/BGRA pixels
[[nodiscard]] std::vector<s02::Rect> diff_bgrx32_exact(
    std::span<const std::uint8_t> shadow,
    std::span<const std::uint8_t> patch,
    std::size_t patch_stride,
    unsigned frame_width,
    unsigned frame_height,
    s02::Rect area,
    bool ignore_alpha);

}  // namespace xgshell::s03
