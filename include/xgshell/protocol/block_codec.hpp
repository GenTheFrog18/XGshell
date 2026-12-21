#pragma once

#include "xgshell/protocol/transfer.hpp"

#include <memory>

namespace xgshell::protocol {

struct CompressedBlocks {
    Reservation charge;
    std::string bytes;
    MediaCodec codec = MediaCodec::Lz4;
};

[[nodiscard]] bool lz4_available() noexcept;
[[nodiscard]] bool zstd_available() noexcept;

class BlockCompressor {
public:
    BlockCompressor();
    ~BlockCompressor();
    BlockCompressor(const BlockCompressor&) = delete;
    BlockCompressor& operator=(const BlockCompressor&) = delete;

    [[nodiscard]] std::optional<CompressedBlocks> compress(std::string_view raw,
                                                           std::size_t encoded_limit,
                                                           const ReservationPool& pool,
                                                           MediaCodec codec,
                                                           unsigned channels = 3);
    [[nodiscard]] std::optional<CompressedBlocks> compress_auto(std::string_view raw,
                                                                std::size_t encoded_limit,
                                                                const ReservationPool& pool,
                                                                bool allow_lz4,
                                                                bool allow_zstd,
                                                                bool allow_zstd_delta = false,
                                                                unsigned channels = 0,
                                                                bool fast_motion = false);

private:
    struct State;
    std::unique_ptr<State> state_;
};

class BlockDecompressor {
public:
    BlockDecompressor();
    ~BlockDecompressor();
    BlockDecompressor(const BlockDecompressor&) = delete;
    BlockDecompressor& operator=(const BlockDecompressor&) = delete;

    [[nodiscard]] bool decompress(std::string_view encoded, std::string& decoded,
                                  MediaCodec codec,
                                  std::size_t encoded_limit = reference_profile.encoded);

private:
    struct State;
    std::unique_ptr<State> state_;
};

std::optional<CompressedBlocks> compress_blocks(std::string_view raw, std::size_t encoded_limit,
                                                const ReservationPool& pool);
bool decompress_blocks(std::string_view encoded, std::string& decoded,
                       MediaCodec codec = MediaCodec::Lz4,
                       std::size_t encoded_limit = reference_profile.encoded);

}  // namespace xgshell::protocol
