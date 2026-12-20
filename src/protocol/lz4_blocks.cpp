#include "xgshell/protocol/lz4_blocks.hpp"
#include "bytes.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <new>
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <tmmintrin.h>
#endif

#ifdef XGSHELL_HAVE_LZ4
#include <lz4.h>
#endif

#ifdef XGSHELL_HAVE_ZSTD
#include <zstd.h>
#endif

namespace xgshell::protocol {
namespace {

constexpr std::size_t block_size = 65536;
constexpr std::size_t max_blocks = 512;
constexpr std::size_t zstd_threshold = 4096;

std::size_t blocks_for(std::size_t size) noexcept {
    return (size + block_size - 1) / block_size;
}

std::optional<CompressedBlocks> finalize_output(std::string& output, Reservation& scratch_out,
                                                const ReservationPool& pool, MediaCodec codec) {
    if (auto tight_charge = pool.reserve(std::max(output.size(), std::string{}.capacity()))) {
        std::string tight;
        try {
            if (output.size() <= 64) {
                tight = std::string(output.data(), output.size());
            } else {
                tight.reserve(output.size());
                tight.resize_and_overwrite(output.size(), [&](char* dst, std::size_t n) noexcept {
                    std::memcpy(dst, output.data(), n);
                    return n;
                });
            }
        } catch (const std::bad_alloc&) {
            return CompressedBlocks{std::move(scratch_out), std::move(output), codec};
        }
        if (tight.capacity() <= tight_charge.bytes()) {
            return CompressedBlocks{std::move(tight_charge), std::move(tight), codec};
        }
    }
    return CompressedBlocks{std::move(scratch_out), std::move(output), codec};
}

void apply_pixel_delta(const char* src, char* dst, std::size_t len, unsigned ch) noexcept {
    if (len <= ch) {
        std::memcpy(dst, src, len);
        return;
    }
    const auto* in = reinterpret_cast<const unsigned char*>(src);
    auto* out = reinterpret_cast<unsigned char*>(dst);
    for (unsigned i = 0; i < ch; ++i) out[i] = in[i];
    std::size_t i = ch;
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    for (; i + 16 <= len; i += 16) {
        __m128i cur, prev;
        std::memcpy(&cur, in + i, 16);
        std::memcpy(&prev, in + i - ch, 16);
        const __m128i diff = _mm_sub_epi8(cur, prev);
        std::memcpy(out + i, &diff, 16);
    }
#endif
    for (; i < len; ++i) out[i] = static_cast<unsigned char>(in[i] - in[i - ch]);
}

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
__attribute__((target("ssse3")))
void undo_pixel_delta_rgb24_ssse3(unsigned char* p, std::size_t len) noexcept {
    alignas(16) unsigned char seed[16] = {
        p[0], p[1], p[2], p[0], p[1], p[2], p[0], p[1], p[2], p[0], p[1], p[2], 0, 0, 0, 0};
    __m128i carry;
    std::memcpy(&carry, seed, 16);
    const __m128i carry_mask = _mm_setr_epi8(9, 10, 11, 9, 10, 11, 9, 10, 11, 9, 10, 11, -1, -1, -1, -1);
    std::size_t i = 3;
    for (; i + 16 <= len; i += 12) {
        __m128i v;
        std::memcpy(&v, p + i, 16);
        v = _mm_add_epi8(v, _mm_slli_si128(v, 3));
        v = _mm_add_epi8(v, _mm_slli_si128(v, 6));
        v = _mm_add_epi8(v, carry);
        const auto lo = static_cast<std::uint64_t>(_mm_cvtsi128_si64(v));
        const auto hi = static_cast<std::uint32_t>(_mm_cvtsi128_si32(_mm_srli_si128(v, 8)));
        std::memcpy(p + i, &lo, 8);
        std::memcpy(p + i + 8, &hi, 4);
        carry = _mm_shuffle_epi8(v, carry_mask);
    }
    unsigned char r = p[i - 3], g = p[i - 2], b = p[i - 1];
    for (; i + 3 <= len; i += 3) {
        r = static_cast<unsigned char>(r + p[i]);
        g = static_cast<unsigned char>(g + p[i + 1]);
        b = static_cast<unsigned char>(b + p[i + 2]);
        p[i] = r;
        p[i + 1] = g;
        p[i + 2] = b;
    }
    for (; i < len; ++i) p[i] = static_cast<unsigned char>(p[i] + p[i - 3]);
}
#endif

void undo_pixel_delta(char* buf, std::size_t len, unsigned ch) noexcept {
    if (len <= ch) return;
    auto* p = reinterpret_cast<unsigned char*>(buf);
    if (ch == 3) {
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
        static const bool has_ssse3 = __builtin_cpu_supports("ssse3");
        if (has_ssse3) {
            undo_pixel_delta_rgb24_ssse3(p, len);
            return;
        }
#endif
        unsigned char r = p[0], g = p[1], b = p[2];
        std::size_t i = 3;
        for (; i + 3 <= len; i += 3) {
            r = static_cast<unsigned char>(r + p[i]);
            g = static_cast<unsigned char>(g + p[i + 1]);
            b = static_cast<unsigned char>(b + p[i + 2]);
            p[i] = r;
            p[i + 1] = g;
            p[i + 2] = b;
        }
        for (; i < len; ++i) p[i] = static_cast<unsigned char>(p[i] + p[i - 3]);
    } else {
        std::size_t i = 4;
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
        __m128i carry = _mm_setzero_si128();
        {
            std::uint32_t first = 0;
            std::memcpy(&first, p, 4);
            carry = _mm_set1_epi32(static_cast<int>(first));
        }
        for (; i + 16 <= len; i += 16) {
            __m128i v;
            std::memcpy(&v, p + i, 16);
            v = _mm_add_epi8(v, _mm_slli_si128(v, 4));
            v = _mm_add_epi8(v, _mm_slli_si128(v, 8));
            v = _mm_add_epi8(v, carry);
            std::memcpy(p + i, &v, 16);
            carry = _mm_shuffle_epi32(v, _MM_SHUFFLE(3, 3, 3, 3));
        }
#endif
        unsigned char r = p[i - 4], g = p[i - 3], b = p[i - 2], a = p[i - 1];
        for (; i + 4 <= len; i += 4) {
            r = static_cast<unsigned char>(r + p[i]);
            g = static_cast<unsigned char>(g + p[i + 1]);
            b = static_cast<unsigned char>(b + p[i + 2]);
            a = static_cast<unsigned char>(a + p[i + 3]);
            p[i] = r;
            p[i + 1] = g;
            p[i + 2] = b;
            p[i + 3] = a;
        }
        for (; i < len; ++i) p[i] = static_cast<unsigned char>(p[i] + p[i - 4]);
    }
}

bool prefer_pixel_delta(std::string_view raw, unsigned ch) noexcept {
    if (ch != 3 && ch != 4) return false;
    const std::size_t px_count = raw.size() / ch;
    if (px_count < 32) return false;
    const std::size_t stride = std::max<std::size_t>(1, (px_count - 3) / 256);
    const auto* in = reinterpret_cast<const unsigned char*>(raw.data());
    unsigned smooth = 0;
    for (std::size_t p = 2; p < px_count; p += stride) {
        const std::size_t o = p * ch;
        bool changed = false;
        bool linear = true;
        for (unsigned c = 0; c < ch; ++c) {
            const int d1 = static_cast<int>(in[o + c]) - static_cast<int>(in[o - ch + c]);
            const int d0 = static_cast<int>(in[o - ch + c]) - static_cast<int>(in[o - 2 * ch + c]);
            if (d1 != 0) changed = true;
            if (d1 - d0 < -3 || d1 - d0 > 3) linear = false;
        }
        if (changed && linear && ++smooth >= 16) return true;
    }
    return false;
}

}  // namespace

struct BlockCompressor::State {
#ifdef XGSHELL_HAVE_LZ4
    std::unique_ptr<std::uint64_t[]> lz4_state;
    std::size_t lz4_bytes = 0;
#endif
#ifdef XGSHELL_HAVE_ZSTD
    struct ZstdFree {
        void operator()(ZSTD_CCtx* ctx) const noexcept { ZSTD_freeCCtx(ctx); }
    };
    std::unique_ptr<ZSTD_CCtx, ZstdFree> zstd_ctx;
#endif
    std::array<char, block_size> delta_buf{};
};

struct BlockDecompressor::State {
#ifdef XGSHELL_HAVE_ZSTD
    struct ZstdFree {
        void operator()(ZSTD_DCtx* ctx) const noexcept { ZSTD_freeDCtx(ctx); }
    };
    std::unique_ptr<ZSTD_DCtx, ZstdFree> zstd_ctx;
#endif
};

bool lz4_available() noexcept {
#ifdef XGSHELL_HAVE_LZ4
    return true;
#else
    return false;
#endif
}

bool zstd_available() noexcept {
#ifdef XGSHELL_HAVE_ZSTD
    return true;
#else
    return false;
#endif
}

BlockCompressor::BlockCompressor() : state_(std::make_unique<State>()) {}
BlockCompressor::~BlockCompressor() = default;

BlockDecompressor::BlockDecompressor() : state_(std::make_unique<State>()) {}
BlockDecompressor::~BlockDecompressor() = default;

std::optional<CompressedBlocks> BlockCompressor::compress(std::string_view raw,
                                                          std::size_t encoded_limit,
                                                          const ReservationPool& pool,
                                                          MediaCodec codec,
                                                          unsigned channels) {
    if (raw.size() <= 10 || raw.size() > block_size * max_blocks) return {};
    const auto budget = std::min(encoded_limit, raw.size() - 1);
    if (budget <= 10) return {};

    const auto total_blocks = blocks_for(raw.size());
    auto write_be16 = [](char* dst, std::uint16_t v) noexcept {
        dst[0] = static_cast<char>(v >> 8);
        dst[1] = static_cast<char>(v & 0xFFU);
    };
    auto write_be32 = [](char* dst, std::uint32_t v) noexcept {
        dst[0] = static_cast<char>((v >> 24) & 0xFFU);
        dst[1] = static_cast<char>((v >> 16) & 0xFFU);
        dst[2] = static_cast<char>((v >> 8) & 0xFFU);
        dst[3] = static_cast<char>(v & 0xFFU);
    };

    auto alloc_output = [&](Reservation& charge, std::string& output) -> bool {
        charge = pool.reserve(std::max(budget, std::string{}.capacity()));
        if (!charge) return false;
        try {
            output.reserve(budget);
        } catch (const std::bad_alloc&) {
            return false;
        }
        if (output.capacity() > charge.bytes()) {
            charge = pool.reserve(output.capacity());
            if (!charge) return false;
        }
        return true;
    };

    if (codec == MediaCodec::Lz4) {
#ifdef XGSHELL_HAVE_LZ4
        if (!state_->lz4_state) {
            const auto state_size = static_cast<std::size_t>(LZ4_sizeofState());
            const auto words = (state_size + sizeof(std::uint64_t) - 1) / sizeof(std::uint64_t);
            state_->lz4_bytes = words * sizeof(std::uint64_t);
            state_->lz4_state.reset(new (std::nothrow) std::uint64_t[words]);
            if (!state_->lz4_state) return {};
        }
        const auto scratch_state = pool.reserve(state_->lz4_bytes);
        if (!scratch_state) return {};
        Reservation scratch_out;
        std::string output;
        if (!alloc_output(scratch_out, output)) return {};
        bool ok = true;
        output.resize_and_overwrite(budget, [&](char* out, std::size_t cap) noexcept {
            write_be16(out, static_cast<std::uint16_t>(total_blocks));
            std::size_t offset = 2;
            std::size_t block_idx = 0;
            std::size_t expanded_early = 0;
            while (!raw.empty()) {
                const auto size = std::min(block_size, raw.size());
                if (cap - offset <= 8) { ok = false; return std::size_t{0}; }
                const auto space = std::min(
                    cap - offset - 8,
                    static_cast<std::size_t>(LZ4_compressBound(static_cast<int>(size))));
                const auto stored = LZ4_compress_fast_extState(
                    state_->lz4_state.get(), raw.data(), out + offset + 8,
                    static_cast<int>(size), static_cast<int>(space), 1);
                if (stored <= 0) { ok = false; return std::size_t{0}; }
                if (total_blocks >= 4 && block_idx < 2 && static_cast<std::size_t>(stored) >= size) {
                    if (++expanded_early == 2) { ok = false; return std::size_t{0}; }
                }
                write_be32(out + offset, static_cast<std::uint32_t>(size));
                write_be32(out + offset + 4, static_cast<std::uint32_t>(stored));
                offset += 8 + static_cast<std::size_t>(stored);
                raw.remove_prefix(size);
                ++block_idx;
            }
            return offset;
        });
        if (!ok || output.empty()) return {};
        return finalize_output(output, scratch_out, pool, MediaCodec::Lz4);
#else
        return {};
#endif
    }

    if (codec == MediaCodec::Zstd || codec == MediaCodec::ZstdDelta) {
#ifdef XGSHELL_HAVE_ZSTD
        const bool use_delta = codec == MediaCodec::ZstdDelta;
        if (use_delta && channels != 3 && channels != 4) return {};
        if (!state_->zstd_ctx) {
            state_->zstd_ctx.reset(ZSTD_createCCtx());
            if (!state_->zstd_ctx) return {};
            (void)ZSTD_CCtx_setParameter(state_->zstd_ctx.get(), ZSTD_c_compressionLevel, 1);
            (void)ZSTD_CCtx_setParameter(state_->zstd_ctx.get(), ZSTD_c_checksumFlag, 0);
            (void)ZSTD_CCtx_setParameter(state_->zstd_ctx.get(), ZSTD_c_contentSizeFlag, 0);
        }
        Reservation scratch_out;
        std::string output;
        if (!alloc_output(scratch_out, output)) return {};
        bool ok = true;
        output.resize_and_overwrite(budget, [&](char* out, std::size_t cap) noexcept {
            std::size_t offset = 0;
            if (use_delta) {
                if (cap < 3) { ok = false; return std::size_t{0}; }
                out[offset++] = static_cast<char>(channels);
            }
            write_be16(out + offset, static_cast<std::uint16_t>(total_blocks));
            offset += 2;
            std::size_t block_idx = 0;
            std::size_t expanded_early = 0;
            while (!raw.empty()) {
                const auto size = std::min(block_size, raw.size());
                if (cap - offset <= 8) { ok = false; return std::size_t{0}; }
                const auto space = std::min(cap - offset - 8, ZSTD_compressBound(size));
                const char* src_ptr = raw.data();
                if (use_delta) {
                    apply_pixel_delta(raw.data(), state_->delta_buf.data(), size, channels);
                    src_ptr = state_->delta_buf.data();
                }
                const auto stored = ZSTD_compress2(
                    state_->zstd_ctx.get(), out + offset + 8, space, src_ptr, size);
                if (ZSTD_isError(stored) || stored == 0) { ok = false; return std::size_t{0}; }
                if (total_blocks >= 4 && block_idx < 2 && stored >= size) {
                    if (++expanded_early == 2) { ok = false; return std::size_t{0}; }
                }
                write_be32(out + offset, static_cast<std::uint32_t>(size));
                write_be32(out + offset + 4, static_cast<std::uint32_t>(stored));
                offset += 8 + stored;
                raw.remove_prefix(size);
                ++block_idx;
            }
            return offset;
        });
        if (!ok || output.empty()) return {};
        return finalize_output(output, scratch_out, pool, codec);
#else
        return {};
#endif
    }

    return {};
}

std::optional<CompressedBlocks> BlockCompressor::compress_auto(std::string_view raw,
                                                               std::size_t encoded_limit,
                                                               const ReservationPool& pool,
                                                               bool allow_lz4,
                                                               bool allow_zstd,
                                                               bool allow_zstd_delta,
                                                               unsigned channels,
                                                               bool fast_motion) {
    if (fast_motion && allow_lz4 && lz4_available()) {
        if (auto out = compress(raw, encoded_limit, pool, MediaCodec::Lz4)) return out;
        if (raw.size() >= block_size * 4) return {};
    }
    if (allow_zstd_delta && zstd_available() && raw.size() >= zstd_threshold &&
        prefer_pixel_delta(raw, channels)) {
        if (auto out = compress(raw, encoded_limit, pool, MediaCodec::ZstdDelta, channels)) return out;
        if (raw.size() >= block_size * 4) return {};
    }
    if (allow_zstd && zstd_available() && raw.size() >= zstd_threshold) {
        if (auto out = compress(raw, encoded_limit, pool, MediaCodec::Zstd)) return out;
        // Skip redundant LZ4 pass when multi-block Zstd already rejected incompressible data.
        if (raw.size() >= block_size * 4) return {};
    }
    if (allow_lz4 && lz4_available()) {
        if (auto out = compress(raw, encoded_limit, pool, MediaCodec::Lz4)) return out;
    }
    if (allow_zstd && zstd_available()) {
        if (auto out = compress(raw, encoded_limit, pool, MediaCodec::Zstd)) return out;
    }
    return {};
}

bool BlockDecompressor::decompress(std::string_view encoded, std::string& decoded,
                                   MediaCodec codec, std::size_t encoded_limit) {
    if (decoded.empty() || decoded.size() > block_size * max_blocks ||
        encoded.size() > encoded_limit) return false;
    Reader reader(encoded);
    unsigned delta_ch = 0;
    if (codec == MediaCodec::ZstdDelta) {
        delta_ch = reader.u8();
        if (delta_ch != 3 && delta_ch != 4) return false;
    }
    const auto count = reader.u16();
    if (count != blocks_for(decoded.size())) return false;

    std::size_t offset = 0;
    for (unsigned i = 0; i < count; ++i) {
        const auto raw = reader.u32();
        const auto stored = reader.u32();
        if (raw != std::min(block_size, decoded.size() - offset) || !stored) return false;
        if (codec == MediaCodec::Lz4) {
#ifdef XGSHELL_HAVE_LZ4
            if (stored > static_cast<unsigned>(LZ4_compressBound(static_cast<int>(raw)))) return false;
            const auto block = reader.take(stored);
            if (block.size() != stored) return false;
            if (LZ4_decompress_safe(block.data(), decoded.data() + offset,
                                    static_cast<int>(stored), static_cast<int>(raw)) !=
                static_cast<int>(raw)) return false;
#else
            return false;
#endif
        } else if (codec == MediaCodec::Zstd || codec == MediaCodec::ZstdDelta) {
#ifdef XGSHELL_HAVE_ZSTD
            if (stored > ZSTD_compressBound(raw)) return false;
            const auto block = reader.take(stored);
            if (block.size() != stored) return false;
            if (!state_->zstd_ctx) {
                state_->zstd_ctx.reset(ZSTD_createDCtx());
                if (!state_->zstd_ctx) return false;
            }
            const auto actual = ZSTD_decompressDCtx(
                state_->zstd_ctx.get(), decoded.data() + offset, raw,
                block.data(), stored);
            if (ZSTD_isError(actual) || actual != raw) return false;
            if (delta_ch) undo_pixel_delta(decoded.data() + offset, raw, delta_ch);
#else
            return false;
#endif
        } else {
            return false;
        }
        offset += raw;
    }
    return reader.done();
}

std::optional<CompressedBlocks> compress_blocks(std::string_view raw, std::size_t encoded_limit,
                                                const ReservationPool& pool) {
    BlockCompressor compressor;
    return compressor.compress(raw, encoded_limit, pool, MediaCodec::Lz4);
}

bool decompress_blocks(std::string_view encoded, std::string& decoded,
                       MediaCodec codec, std::size_t encoded_limit) {
    BlockDecompressor decompressor;
    return decompressor.decompress(encoded, decoded, codec, encoded_limit);
}

}  // namespace xgshell::protocol
