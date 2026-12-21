#pragma once

#include "xgshell/protocol/wire.hpp"

#include <bit>
#include <cstring>
#include <limits>
#include <type_traits>

namespace xgshell::protocol {

class Reader {
public:
    explicit Reader(std::string_view bytes) noexcept : remaining_(bytes) {}
    std::string_view take(std::size_t size) noexcept {
        if (size > remaining_.size()) {
            good_ = false;
            return {};
        }
        const auto field = remaining_.substr(0, size);
        remaining_.remove_prefix(size);
        return field;
    }
    template<class UInt>
    UInt integer() noexcept {
        static_assert(std::is_unsigned_v<UInt>);
        const auto raw = take(sizeof(UInt));
        if (raw.size() != sizeof(UInt)) return 0;
        UInt value = 0;
        std::memcpy(&value, raw.data(), sizeof(UInt));
        if constexpr (sizeof(UInt) > 1 && std::endian::native == std::endian::little) {
            value = std::byteswap(value);
        }
        return value;
    }
    auto u8() noexcept { return integer<std::uint8_t>(); }
    auto u16() noexcept { return integer<std::uint16_t>(); }
    auto u32() noexcept { return integer<std::uint32_t>(); }
    auto u64() noexcept { return integer<std::uint64_t>(); }
    std::int64_t i32() noexcept {
        return static_cast<std::int64_t>(static_cast<std::int32_t>(u32()));
    }
    std::string_view counted() noexcept { return take(u16()); }
    [[nodiscard]] bool ok() const noexcept { return good_; }
    [[nodiscard]] std::size_t remaining() const noexcept { return remaining_.size(); }
    [[nodiscard]] bool done() const noexcept { return good_ && remaining_.empty(); }

private:
    std::string_view remaining_;
    bool good_ = true;
};

template<class UInt>
void append(std::string& out, UInt value) {
    static_assert(std::is_unsigned_v<UInt>);
    if constexpr (sizeof(UInt) > 1 && std::endian::native == std::endian::little) {
        value = std::byteswap(value);
    }
    char buf[sizeof(UInt)];
    std::memcpy(buf, &value, sizeof(UInt));
    out.append(buf, sizeof(UInt));
}

}  // namespace xgshell::protocol
