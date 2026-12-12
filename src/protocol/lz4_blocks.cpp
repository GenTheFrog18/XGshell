#include "xgshell/protocol/lz4_blocks.hpp"
#include "bytes.hpp"

#include <algorithm>
#include <memory>
#include <new>

#ifdef XGSHELL_HAVE_LZ4
#include <lz4.h>
#endif

namespace xgshell::protocol {

#ifdef XGSHELL_HAVE_LZ4
namespace {
constexpr std::size_t block_size = 65536;
constexpr std::size_t max_blocks = 512;

std::size_t blocks_for(std::size_t size) {
    return (size + block_size - 1) / block_size;
}
}

bool lz4_available() { return true; }

std::optional<CompressedBlocks> compress_blocks(std::string_view raw, std::size_t encoded_limit,
                                               const ReservationPool& pool) {
    if (raw.size() <= 10 || raw.size() > block_size * max_blocks) return {};
    const auto budget = std::min(encoded_limit, raw.size() - 1);
    if (budget <= 10) return {};
    // LZ4 requires an 8-byte-aligned table. Charge it separately so
    // only the encoded buffer stays charged while waiting for settlement.
    const auto state_size = static_cast<std::size_t>(LZ4_sizeofState());
    const auto words = (state_size + sizeof(std::uint64_t) - 1) / sizeof(std::uint64_t);
    const auto scratch = pool.reserve(words * sizeof(std::uint64_t));
    if (!scratch) return {};
    std::unique_ptr<std::uint64_t[]> state(new (std::nothrow) std::uint64_t[words]);
    if (!state) return {};
    auto charge = pool.reserve(std::max(budget, std::string{}.capacity()));
    if (!charge) return {};
    std::string output;
    try {
        output.reserve(budget);
    } catch (const std::bad_alloc&) {
        return {};
    }
    if (output.capacity() > charge.bytes()) return {};
    append(output, static_cast<std::uint16_t>(blocks_for(raw.size())));
    while (!raw.empty()) {
        const auto size = std::min(block_size, raw.size());
        const auto offset = output.size();
        if (budget - offset <= 8) return {};
        const auto capacity = std::min(budget - offset - 8,
                                       static_cast<std::size_t>(LZ4_compressBound(static_cast<int>(size))));
        append(output, static_cast<std::uint32_t>(size));
        // Reserve the size field before giving LZ4 its bounded output span.
        output.resize(offset + 8 + capacity);
        const auto stored = LZ4_compress_fast_extState(state.get(), raw.data(), output.data() + offset + 8,
                                                       static_cast<int>(size), static_cast<int>(capacity), 1);
        if (stored <= 0) return {};
        for (unsigned byte = 0; byte < 4; ++byte) {
            output[offset + 4 + byte] = static_cast<char>(static_cast<unsigned>(stored) >> (24 - 8 * byte));
        }
        output.resize(offset + 8 + static_cast<std::size_t>(stored));
        raw.remove_prefix(size);
    }
    return CompressedBlocks{std::move(charge), std::move(output)};
}

bool decompress_blocks(std::string_view encoded, std::string& decoded) {
    if (decoded.empty() || decoded.size() > block_size * max_blocks ||
        encoded.size() > reference_profile.encoded) return false;
    Reader reader(encoded);
    const auto count = reader.u16();
    if (count != blocks_for(decoded.size())) return false;
    std::size_t offset = 0;
    for (unsigned i = 0; i < count; ++i) {
        const auto raw = reader.u32();
        const auto stored = reader.u32();
        if (raw != std::min(block_size, decoded.size() - offset) || !stored ||
            stored > static_cast<unsigned>(LZ4_compressBound(static_cast<int>(raw)))) return false;
        const auto block = reader.take(stored);
        if (block.size() != stored) return false;
        // The safe API decodes the whole input span, with a bounded output.
        if (LZ4_decompress_safe(block.data(), decoded.data() + offset,
                                static_cast<int>(stored), static_cast<int>(raw)) != static_cast<int>(raw)) return false;
        offset += raw;
    }
    return reader.done();
}
#else
bool lz4_available() { return false; }
std::optional<CompressedBlocks> compress_blocks(std::string_view, std::size_t, const ReservationPool&) { return {}; }
bool decompress_blocks(std::string_view, std::string&) { return false; }
#endif

} // namespace xgshell::protocol
