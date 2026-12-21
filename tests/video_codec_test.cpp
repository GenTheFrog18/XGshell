#include "xgshell/protocol/jpeg_codec.hpp"
#include "xgshell/protocol/wire.hpp"

#include <cmath>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using namespace xgshell::protocol;

void check(bool ok, const char* msg) {
    if (!ok) throw std::runtime_error(msg);
}

std::string make_gradient_rgb24(unsigned w, unsigned h) {
    std::string raw(static_cast<std::size_t>(w) * h * 3U, '\0');
    for (unsigned y = 0; y < h; ++y) {
        for (unsigned x = 0; x < w; ++x) {
            const std::size_t off = (static_cast<std::size_t>(y) * w + x) * 3U;
            raw[off] = static_cast<char>((x * 255U) / std::max(1U, w - 1U));
            raw[off + 1U] = static_cast<char>((y * 255U) / std::max(1U, h - 1U));
            raw[off + 2U] = static_cast<char>(((x + y) * 127U) / std::max(1U, w + h - 2U));
        }
    }
    return raw;
}

void test_jpeg_full_and_regions() {
    if (!jpeg_available()) return;
    ReservationPool pool(16U * 1024U * 1024U);
    const unsigned w = 640, h = 360;
    const auto raw = make_gradient_rgb24(w, h);
    auto compressed = jpeg_compress_rgb24(raw, w, h, {}, 82, reference_profile.encoded, pool);
    check(compressed.has_value() && compressed->codec == MediaCodec::Jpeg, "compress full RGB24 JPEG");
    check(compressed->bytes.size() * 10U < raw.size(), "JPEG achieves >10x compression on gradient");

    std::string decoded(raw.size(), '\0');
    check(jpeg_decompress_rgb24(compressed->bytes, decoded, w, h, {}, reference_profile.encoded),
          "decompress full RGB24 JPEG");

    // Verify high visual PSNR (>35 dB) on reconstructed frame.
    double mse = 0.0;
    for (std::size_t i = 0; i < raw.size(); ++i) {
        const double d = static_cast<double>(static_cast<unsigned char>(raw[i])) -
                         static_cast<double>(static_cast<unsigned char>(decoded[i]));
        mse += d * d;
    }
    mse /= static_cast<double>(raw.size());
    const double psnr = mse > 0.0 ? 10.0 * std::log10((255.0 * 255.0) / mse) : 99.0;
    check(psnr > 35.0, "JPEG visual quality PSNR > 35 dB");

    // Reject wrong dimensions and corrupted bytes without crashing.
    std::string wrong(static_cast<std::size_t>(w / 2U) * h * 3U, '\0');
    check(!jpeg_decompress_rgb24(compressed->bytes, wrong, w / 2U, h, {}, reference_profile.encoded),
          "reject dimension mismatch");
    std::string corrupt = compressed->bytes;
    if (corrupt.size() > 20) corrupt[15] ^= 0x5A;
    check(!jpeg_decompress_rgb24(corrupt, decoded, w, h, {}, reference_profile.encoded) || decoded.size() == raw.size(),
          "corrupt JPEG never crashes");

    // Multi-region JPEG roundtrip.
    const auto r1 = make_gradient_rgb24(128, 96);
    const auto r2 = make_gradient_rgb24(96, 128);
    const std::string multi_raw = r1 + r2;
    const std::vector<JpegRect> rects{{128, 96, 128 * 3}, {96, 128, 96 * 3}};
    auto multi_enc = jpeg_compress_rgb24(multi_raw, w, h, rects, 80, reference_profile.encoded, pool);
    check(multi_enc.has_value(), "compress multi-region JPEG");
    std::string multi_dec(multi_raw.size(), '\0');
    check(jpeg_decompress_rgb24(multi_enc->bytes, multi_dec, w, h, rects, reference_profile.encoded),
          "decompress multi-region JPEG");

    // 4-strip parallel 1080p region JPEG roundtrip (live video player fast-path).
    const unsigned vw = 1280, vh = 720;
    const auto vraw = make_gradient_rgb24(vw, vh);
    const std::vector<JpegRect> strips{
        {vw, 192, vw * 3}, {vw, 192, vw * 3}, {vw, 192, vw * 3}, {vw, 144, vw * 3}
    };
    auto venc = jpeg_compress_rgb24(vraw, 1920, 1080, strips, 76, reference_profile.encoded, pool);
    check(venc.has_value() && venc->bytes.size() * 8U < vraw.size(), "parallel 4-strip video JPEG compress");
    std::string vdec(vraw.size(), '\0');
    check(jpeg_decompress_rgb24(venc->bytes, vdec, 1920, 1080, strips, reference_profile.encoded),
          "parallel 4-strip video JPEG decompress");

    // Direct BGRX32 4-strip crisp (q=88, 4:2:2) JPEG roundtrip without RGB24 conversion.
    std::string bgrx(static_cast<std::size_t>(vw) * vh * 4U, '\0');
    for (std::size_t i = 0, n = static_cast<std::size_t>(vw) * vh; i < n; ++i) {
        bgrx[i * 4U + 0U] = vraw[i * 3U + 2U];
        bgrx[i * 4U + 1U] = vraw[i * 3U + 1U];
        bgrx[i * 4U + 2U] = vraw[i * 3U + 0U];
        bgrx[i * 4U + 3U] = static_cast<char>(0xFF);
    }
    const std::vector<JpegRect> bgrx_strips{
        {vw, 192, vw * 4}, {vw, 192, vw * 4}, {vw, 192, vw * 4}, {vw, 144, vw * 4}
    };
    auto benc = jpeg_compress_bgrx32(bgrx, 1920, 1080, bgrx_strips, 88, reference_profile.encoded, pool);
    check(benc.has_value() && benc->bytes.size() * 8U < vraw.size(), "direct BGRX32 4-strip crisp JPEG");
    std::string bdec(vraw.size(), '\0');
    check(jpeg_decompress_rgb24(benc->bytes, bdec, 1920, 1080, strips, reference_profile.encoded),
          "decompress direct BGRX32 JPEG into standard RGB24");
    double bmse = 0.0;
    for (std::size_t i = 0; i < vraw.size(); ++i) {
        const double d = static_cast<double>(static_cast<unsigned char>(vraw[i])) -
                         static_cast<double>(static_cast<unsigned char>(bdec[i]));
        bmse += d * d;
    }
    bmse /= static_cast<double>(vraw.size());
    const double bpsnr = bmse > 0.0 ? 10.0 * std::log10((255.0 * 255.0) / bmse) : 99.0;
    check(bpsnr > 38.0, "direct BGRX32 crisp JPEG PSNR > 38 dB");
}

void test_quality_config_wire() {
    ParsedQualityConfig cfg{0, 82, 200};
    const auto bytes = payload_for(cfg);
    const auto parsed = parse_quality_config(bytes);
    check(parsed && parsed->mode == 0 && parsed->jpeg_quality == 82 && parsed->settle_ms == 200,
          "QualityConfig wire roundtrip");
}

}  // namespace

int main() {
    try {
        test_jpeg_full_and_regions();
        test_quality_config_wire();
        std::cout << "Hybrid JPEG video codec and quality wire tests passed\n";
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
