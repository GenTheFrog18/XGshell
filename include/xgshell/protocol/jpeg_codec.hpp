#pragma once

#include "xgshell/protocol/block_codec.hpp"
#include "xgshell/protocol/wire.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace xgshell::protocol {

struct JpegRect {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t stride = 0;
};

[[nodiscard]] bool jpeg_available() noexcept;

// Encodes packed RGB24 full frame or region list using SIMD libjpeg-turbo.
[[nodiscard]] std::optional<CompressedBlocks> jpeg_compress_rgb24(
    std::string_view raw,
    std::uint32_t full_width,
    std::uint32_t full_height,
    const std::vector<JpegRect>& regions,
    int quality,
    std::size_t encoded_limit,
    const ReservationPool& pool);

// Encodes packed little-endian BGRX32 directly via libjpeg-turbo SIMD without an RGB24 copy.
[[nodiscard]] std::optional<CompressedBlocks> jpeg_compress_bgrx32(
    std::string_view raw,
    std::uint32_t full_width,
    std::uint32_t full_height,
    const std::vector<JpegRect>& regions,
    int quality,
    std::size_t encoded_limit,
    const ReservationPool& pool);

// Decodes MediaCodec::Jpeg payload strictly matching expected RGB24 dimensions.
[[nodiscard]] bool jpeg_decompress_rgb24(
    std::string_view encoded,
    std::string& decoded,
    std::uint32_t full_width,
    std::uint32_t full_height,
    const std::vector<JpegRect>& regions,
    std::size_t encoded_limit);

}  // namespace xgshell::protocol
