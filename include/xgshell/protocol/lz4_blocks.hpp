#pragma once

#include "xgshell/protocol/transfer.hpp"

namespace xgshell::protocol {

struct CompressedBlocks {
    Reservation charge;
    std::string bytes;
};

bool lz4_available();
std::optional<CompressedBlocks> compress_blocks(std::string_view raw, std::size_t encoded_limit,
                                               const ReservationPool& pool);
// The caller reserves and allocates the exact destination before admission.
bool decompress_blocks(std::string_view encoded, std::string& decoded);

} // namespace xgshell::protocol
