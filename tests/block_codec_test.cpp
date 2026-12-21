#include "xgshell/protocol/block_codec.hpp"

#include <iostream>
#include <random>
#include <stdexcept>

namespace {
using namespace xgshell::protocol;

void check(bool result, const char* description) {
    if (!result) throw std::runtime_error(description);
}

void round_trip(std::size_t size) {
    const ReservationPool pool(reference_profile.decoded + 1024 * 1024);
    std::string raw(size, 'a');
    for (std::size_t i = 0; i < raw.size(); i += 65536) {
        raw[i] = static_cast<char>((i / 65536) % 256);
    }
    const auto compressed = compress_blocks(raw, raw.size(), pool);
    check(compressed && compressed->bytes.size() < raw.size(), "compression reduces the object");
    check(pool.owns(compressed->charge) && compressed->charge.bytes() >= compressed->bytes.capacity(),
          "sender capacity is reserved");
    check(pool.used() == compressed->charge.bytes(), "encode scratch released on return");
    std::string output(size, '\0');
    check(decompress_blocks(compressed->bytes, output) && output == raw, "exact round trip");
    const auto& wire = compressed->bytes;
    check(!decompress_blocks(wire.substr(0, wire.size() - 1), output), "reject truncated block");
    check(!decompress_blocks(wire + 'x', output), "reject trailing object data");
    auto changed = wire;
    changed[0] ^= 1;
    check(!decompress_blocks(changed, output), "reject incorrect count");
    changed = wire;
    changed[5] ^= 1;
    check(!decompress_blocks(changed, output), "reject incorrect raw size");
    changed = wire;
    changed[6] = static_cast<char>(0xff);
    check(!decompress_blocks(changed, output), "reject excessive stored length");
    // A second final literal sequence cannot be hidden inside the stored length.
    if (size < 65536) {
        changed = wire + '\0';
        const auto stored = static_cast<unsigned>(wire.size() - 10 + 1);
        for (unsigned i = 0; i < 4; ++i) changed[6+i] = static_cast<char>(stored >> (24 - 8*i));
        check(!decompress_blocks(changed, output), "reject trailing bytes inside the block");
        output.pop_back();
        check(!decompress_blocks(wire, output), "reject advertised size mismatch");
    }
}
}

int main() {
    using namespace xgshell::protocol;
    try {
        const ReservationPool pool(300000);
        if (!lz4_available()) {
            std::string output(256, 'x');
            check(!compress_blocks(output, output.size(), pool), "raw-only sender");
            check(!decompress_blocks(output, output), "raw-only receiver");
            return 0;
        }
        for (auto size : {4096U, 65536U, 65537U, reference_profile.decoded}) round_trip(size);
        std::string noise(131072, '\0');
        std::mt19937 generator(5);
        for (auto& byte : noise) byte = static_cast<char>(generator() & 255U);
        check(!compress_blocks(noise, noise.size(), pool), "incompressible object falls back to raw");
        check(!compress_blocks(std::string(1024, 'z'), 10, pool), "encoded cap forces fallback");
        check(!compress_blocks(std::string(1024, 'z'), 1024, ReservationPool(24)), "budget forces fallback");
        check(pool.used() == 0, "failed attempts free all reservations");

        // Verify reused compressor/decompressor and optional Zstd block codec.
        BlockCompressor compressor;
        BlockDecompressor decompressor;
        const ReservationPool big_pool(4 * 1024 * 1024);
        std::string sample(131072, 'x');
        for (std::size_t i = 0; i < sample.size(); i += 97) sample[i] = static_cast<char>(i & 0xff);
        const auto auto_lz4 = compressor.compress_auto(sample, sample.size(), big_pool, true, false);
        check(auto_lz4 && auto_lz4->codec == MediaCodec::Lz4, "auto-selects LZ4 when Zstd disabled");
        check(auto_lz4->charge.bytes() < sample.size() / 4, "shrunk LZ4 charge releases unused budget");
        std::string out(sample.size(), '\0');
        check(decompressor.decompress(auto_lz4->bytes, out, MediaCodec::Lz4) && out == sample, "reused LZ4 decode");

        if (zstd_available()) {
            const auto zstd_out = compressor.compress(sample, sample.size(), big_pool, MediaCodec::Zstd);
            check(zstd_out && zstd_out->codec == MediaCodec::Zstd && zstd_out->bytes.size() < sample.size(),
                  "Zstd compresses compressible payload");
            check(zstd_out->charge.bytes() < sample.size() / 4, "shrunk Zstd charge releases unused budget");
            std::fill(out.begin(), out.end(), '\0');
            check(decompressor.decompress(zstd_out->bytes, out, MediaCodec::Zstd) && out == sample,
                  "Zstd exact round trip");
            check(!decompressor.decompress(zstd_out->bytes.substr(0, zstd_out->bytes.size() - 1), out, MediaCodec::Zstd),
                  "Zstd rejects truncated block");
            check(!decompressor.decompress(zstd_out->bytes, out, MediaCodec::Zstd, zstd_out->bytes.size() - 1),
                  "Zstd enforces negotiated encoded_limit");
            const auto auto_zstd = compressor.compress_auto(sample, sample.size(), big_pool, true, true);
            check(auto_zstd && auto_zstd->codec == MediaCodec::Zstd, "auto prefers Zstd for large payloads");
            const auto auto_motion = compressor.compress_auto(sample, sample.size(), big_pool, true, true, true, 3, true);
            check(auto_motion && auto_motion->codec == MediaCodec::Lz4,
                  "fast motion mode switches large payloads to LZ4");
            // Solid 48x48 RGB compresses just above SSO, so verify tight capacity fits the pool charge.
            const std::string tiny_solid(48U * 48U * 3U, '\x42');
            const auto tiny_zstd = compressor.compress(tiny_solid, tiny_solid.size(), big_pool, MediaCodec::Zstd);
            check(tiny_zstd && tiny_zstd->bytes.capacity() <= tiny_zstd->charge.bytes() &&
                  tiny_zstd->charge.bytes() <= 64,
                  "small Zstd payload shrinks charge cleanly past SSO boundary");
            std::string tiny_out;
            tiny_out.reserve(tiny_solid.size());
            tiny_out.resize_and_overwrite(tiny_solid.size(), [](char*, std::size_t n) noexcept { return n; });
            check(decompressor.decompress(tiny_zstd->bytes, tiny_out, MediaCodec::Zstd) && tiny_out == tiny_solid,
                  "small Zstd exact round trip");

            // Smooth RGB24 gradient must compress much smaller with ZstdDelta and round-trip bit-exact.
            std::string grad(640U * 480U * 3U, '\0');
            for (unsigned y = 0; y < 480; ++y) {
                for (unsigned x = 0; x < 640; ++x) {
                    const auto idx = (static_cast<std::size_t>(y) * 640 + x) * 3;
                    grad[idx] = static_cast<char>((x * 255) / 640);
                    grad[idx + 1] = static_cast<char>((y * 255) / 480);
                    grad[idx + 2] = static_cast<char>((x + y) & 0xff);
                }
            }
            const auto plain_grad = compressor.compress(grad, grad.size(), big_pool, MediaCodec::Zstd);
            const auto delta_grad = compressor.compress(grad, grad.size(), big_pool, MediaCodec::ZstdDelta, 3);
            check(plain_grad && delta_grad && delta_grad->bytes.size() < plain_grad->bytes.size(),
                  "ZstdDelta shrinks smooth gradients below plain Zstd");
            std::string grad_out(grad.size(), '\0');
            check(decompressor.decompress(delta_grad->bytes, grad_out, MediaCodec::ZstdDelta) && grad_out == grad,
                  "ZstdDelta RGB24 exact round trip");
            const auto auto_grad = compressor.compress_auto(grad, grad.size(), big_pool, true, true, true, 3);
            check(auto_grad && auto_grad->codec == MediaCodec::ZstdDelta,
                  "compress_auto selects ZstdDelta on smooth gradients");
            std::string bad_ch = delta_grad->bytes;
            bad_ch[0] = 5;
            check(!decompressor.decompress(bad_ch, grad_out, MediaCodec::ZstdDelta),
                  "ZstdDelta rejects invalid channel count");
            std::string rgba_grad(320U * 240U * 4U, '\0');
            for (unsigned y = 0; y < 240; ++y) {
                for (unsigned x = 0; x < 320; ++x) {
                    const auto idx = (static_cast<std::size_t>(y) * 320 + x) * 4;
                    rgba_grad[idx] = static_cast<char>(x & 0xff);
                    rgba_grad[idx + 1] = static_cast<char>(y & 0xff);
                    rgba_grad[idx + 2] = static_cast<char>((x + y) & 0xff);
                    rgba_grad[idx + 3] = static_cast<char>(0xff);
                }
            }
            const auto delta_rgba = compressor.compress(rgba_grad, rgba_grad.size(), big_pool, MediaCodec::ZstdDelta, 4);
            std::string rgba_out(rgba_grad.size(), '\0');
            check(delta_rgba && decompressor.decompress(delta_rgba->bytes, rgba_out, MediaCodec::ZstdDelta) &&
                  rgba_out == rgba_grad, "ZstdDelta RGBA32 exact round trip");

            // Check odd and multi-block RGB24 and RGBA32 lengths across SIMD tail boundaries.
            for (const std::size_t n : {std::size_t{15}, std::size_t{16}, std::size_t{27},
                                        std::size_t{37}, std::size_t{100}, std::size_t{65536},
                                        std::size_t{65539}, std::size_t{131075}}) {
                std::string raw(n, '\0');
                for (std::size_t i = 0; i < n; ++i) {
                    raw[i] = static_cast<char>((i / 3) * 5 + (i % 3) * 17);
                }
                for (const unsigned ch : {3U, 4U}) {
                    if (const auto enc = compressor.compress(raw, raw.size(), big_pool, MediaCodec::ZstdDelta, ch)) {
                        std::string dec(n, '\0');
                        check(decompressor.decompress(enc->bytes, dec, MediaCodec::ZstdDelta) && dec == raw,
                              "ZstdDelta odd-length exact round trip");
                    }
                }
            }
        }
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
