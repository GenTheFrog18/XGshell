#pragma once

#include "xgshell/protocol/wire.hpp"

#include <limits>
#include <type_traits>

namespace xgshell::protocol {

// Field readers advance only within their input and remember a short read.
class Reader {
public:
    explicit Reader(std::string_view bytes) : remaining_(bytes) {}
    std::string_view take(std::size_t size) {
        if (size > remaining_.size()) {
            good_ = false;
            return {};
        }
        const auto field = remaining_.substr(0, size);
        remaining_.remove_prefix(size);
        return field;
    }
    template<class UInt>
    UInt integer() {
        static_assert(std::is_unsigned_v<UInt>);
        UInt value = 0;
        for (const unsigned char byte : take(sizeof(UInt))) {
            value = static_cast<UInt>((value << 8) | byte);
        }
        return value;
    }
    auto u8() { return integer<std::uint8_t>(); }
    auto u16() { return integer<std::uint16_t>(); }
    auto u32() { return integer<std::uint32_t>(); }
    auto u64() { return integer<std::uint64_t>(); }
    std::int64_t i32() {
        const auto value = u32();
        // Widen before converting the wire's two's-complement negative range.
        return value <= std::numeric_limits<std::int32_t>::max()
            ? value : static_cast<std::int64_t>(value) - 0x100000000LL;
    }
    std::string_view counted() { return take(u16()); }
    bool done() const { return good_ && remaining_.empty(); }

private:
    std::string_view remaining_;
    bool good_ = true;
};

template<class UInt>
void append(std::string& out, UInt value) {
    static_assert(std::is_unsigned_v<UInt>);
    for (std::size_t byte = sizeof(UInt); byte != 0; --byte) {
        out.push_back(static_cast<char>((value >> ((byte - 1) * 8)) & 0xff));
    }
}

}  // namespace xgshell::protocol
