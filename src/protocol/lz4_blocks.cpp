#include "xgshell/protocol/lz4_blocks.hpp"
#include "bytes.hpp"

#include <algorithm>
#include <cstring>
#include <memory>
#include <new>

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
                                                          MediaCodec codec) {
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

    if (codec == MediaCodec::Zstd) {
#ifdef XGSHELL_HAVE_ZSTD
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
            write_be16(out, static_cast<std::uint16_t>(total_blocks));
            std::size_t offset = 2;
            std::size_t block_idx = 0;
            std::size_t expanded_early = 0;
            while (!raw.empty()) {
                const auto size = std::min(block_size, raw.size());
                if (cap - offset <= 8) { ok = false; return std::size_t{0}; }
                const auto space = std::min(cap - offset - 8, ZSTD_compressBound(size));
                const auto stored = ZSTD_compress2(
                    state_->zstd_ctx.get(), out + offset + 8, space, raw.data(), size);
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
        return finalize_output(output, scratch_out, pool, MediaCodec::Zstd);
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
                                                               bool allow_zstd) {
    // Use Zstd level 1 for medium/large objects when negotiated; use LZ4 for small hot updates.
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
        } else if (codec == MediaCodec::Zstd) {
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
