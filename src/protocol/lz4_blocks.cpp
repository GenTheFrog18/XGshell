#include "xgshell/protocol/lz4_blocks.hpp"
#include "bytes.hpp"

#include <algorithm>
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
            tight.assign(output.data(), output.size());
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
        auto scratch_out = pool.reserve(std::max(budget, std::string{}.capacity()));
        if (!scratch_out) return {};
        std::string output;
        try {
            output.reserve(budget);
        } catch (const std::bad_alloc&) {
            return {};
        }
        if (output.capacity() > scratch_out.bytes()) {
            scratch_out = pool.reserve(output.capacity());
            if (!scratch_out) return {};
        }
        append(output, static_cast<std::uint16_t>(blocks_for(raw.size())));
        while (!raw.empty()) {
            const auto size = std::min(block_size, raw.size());
            const auto offset = output.size();
            if (budget - offset <= 8) return {};
            const auto capacity = std::min(
                budget - offset - 8,
                static_cast<std::size_t>(LZ4_compressBound(static_cast<int>(size))));
            append(output, static_cast<std::uint32_t>(size));
            output.resize(offset + 8 + capacity);
            const auto stored = LZ4_compress_fast_extState(
                state_->lz4_state.get(), raw.data(), output.data() + offset + 8,
                static_cast<int>(size), static_cast<int>(capacity), 1);
            if (stored <= 0) return {};
            for (unsigned byte = 0; byte < 4; ++byte) {
                output[offset + 4 + byte] =
                    static_cast<char>(static_cast<unsigned>(stored) >> (24 - 8 * byte));
            }
            output.resize(offset + 8 + static_cast<std::size_t>(stored));
            raw.remove_prefix(size);
        }
        return finalize_output(output, scratch_out, pool, MediaCodec::Lz4);
#else
        (void)pool;
        return {};
#endif
    }

    if (codec == MediaCodec::Zstd) {
#ifdef XGSHELL_HAVE_ZSTD
        if (!state_->zstd_ctx) {
            state_->zstd_ctx.reset(ZSTD_createCCtx());
            if (!state_->zstd_ctx) return {};
        }
        auto scratch_out = pool.reserve(std::max(budget, std::string{}.capacity()));
        if (!scratch_out) return {};
        std::string output;
        try {
            output.reserve(budget);
        } catch (const std::bad_alloc&) {
            return {};
        }
        if (output.capacity() > scratch_out.bytes()) {
            scratch_out = pool.reserve(output.capacity());
            if (!scratch_out) return {};
        }
        append(output, static_cast<std::uint16_t>(blocks_for(raw.size())));
        while (!raw.empty()) {
            const auto size = std::min(block_size, raw.size());
            const auto offset = output.size();
            if (budget - offset <= 8) return {};
            const auto capacity = std::min(budget - offset - 8, ZSTD_compressBound(size));
            append(output, static_cast<std::uint32_t>(size));
            output.resize(offset + 8 + capacity);
            const auto stored = ZSTD_compressCCtx(
                state_->zstd_ctx.get(), output.data() + offset + 8, capacity,
                raw.data(), size, 1);
            if (ZSTD_isError(stored) || stored == 0) return {};
            for (unsigned byte = 0; byte < 4; ++byte) {
                output[offset + 4 + byte] =
                    static_cast<char>(static_cast<std::uint32_t>(stored) >> (24 - 8 * byte));
            }
            output.resize(offset + 8 + stored);
            raw.remove_prefix(size);
        }
        return finalize_output(output, scratch_out, pool, MediaCodec::Zstd);
#else
        (void)pool;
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
