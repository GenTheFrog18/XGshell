#include "xgshell/server/pixel_diff.hpp"
#include "common/work_pool.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <vector>
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#endif

namespace xgshell::server {
namespace {

constexpr unsigned tile_size = 8;
constexpr unsigned coarse_shift = 2; // 8 << 2 = 32 px coarse tiles on dense motion frames.
constexpr unsigned max_diff_chunks = 16;

struct SpanBlock {
    unsigned tx0 = 0;
    unsigned tx1 = 0;
    unsigned ty0 = 0;
    unsigned ty1 = 0;
};

unsigned first_diff_pixel(const std::uint8_t* a, const std::uint8_t* b,
                          unsigned start_px, unsigned limit_px, unsigned channels) noexcept {
    const std::size_t start_off = static_cast<std::size_t>(start_px) * channels;
    const std::size_t limit_off = static_cast<std::size_t>(limit_px) * channels;
    std::size_t off = start_off;
    while (off + 8 <= limit_off) {
        std::uint64_t va = 0, vb = 0;
        std::memcpy(&va, a + off, 8);
        std::memcpy(&vb, b + off, 8);
        if (va != vb) break;
        off += 8;
    }
    while (off < limit_off && a[off] == b[off]) ++off;
    return off < limit_off ? static_cast<unsigned>(off / channels) : limit_px;
}

unsigned last_diff_pixel_end(const std::uint8_t* a, const std::uint8_t* b,
                             unsigned min_end_px, unsigned end_px, unsigned channels) noexcept {
    const std::size_t min_off = static_cast<std::size_t>(min_end_px) * channels;
    std::size_t off = static_cast<std::size_t>(end_px) * channels;
    while (off >= min_off + 8) {
        std::uint64_t va = 0, vb = 0;
        std::memcpy(&va, a + off - 8, 8);
        std::memcpy(&vb, b + off - 8, 8);
        if (va != vb) break;
        off -= 8;
    }
    while (off > min_off && a[off - 1] == b[off - 1]) --off;
    return off > min_off ? static_cast<unsigned>((off - 1) / channels) + 1U : min_end_px;
}

inline void set_bit(std::uint64_t* row_bits, unsigned tx) noexcept {
    row_bits[tx >> 6U] |= (std::uint64_t{1} << (tx & 63U));
}

inline bool test_bit(const std::uint64_t* row_bits, unsigned tx) noexcept {
    return (row_bits[tx >> 6U] & (std::uint64_t{1} << (tx & 63U))) != 0;
}

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
__attribute__((target("avx2")))
bool bgrx32_equal_avx2(const std::uint8_t* a, const std::uint8_t* b,
                       unsigned pixels, bool ignore_alpha) noexcept {
    const __m256i mask = _mm256_set1_epi32(ignore_alpha ? 0x00FFFFFF : -1);
    unsigned x = 0;
    for (; x + 32 <= pixels; x += 32) {
        __m256i a0, b0, a1, b1, a2, b2, a3, b3;
        std::memcpy(&a0, a + x * 4U, 32);
        std::memcpy(&b0, b + x * 4U, 32);
        std::memcpy(&a1, a + (x + 8) * 4U, 32);
        std::memcpy(&b1, b + (x + 8) * 4U, 32);
        std::memcpy(&a2, a + (x + 16) * 4U, 32);
        std::memcpy(&b2, b + (x + 16) * 4U, 32);
        std::memcpy(&a3, a + (x + 24) * 4U, 32);
        std::memcpy(&b3, b + (x + 24) * 4U, 32);
        const __m256i d0 = _mm256_xor_si256(a0, b0);
        const __m256i d1 = _mm256_xor_si256(a1, b1);
        const __m256i d2 = _mm256_xor_si256(a2, b2);
        const __m256i d3 = _mm256_xor_si256(a3, b3);
        const __m256i any = _mm256_or_si256(_mm256_or_si256(d0, d1), _mm256_or_si256(d2, d3));
        if (!_mm256_testz_si256(any, mask)) return false;
    }
    for (; x + 8 <= pixels; x += 8) {
        __m256i va, vb;
        std::memcpy(&va, a + x * 4U, 32);
        std::memcpy(&vb, b + x * 4U, 32);
        if (!_mm256_testz_si256(_mm256_xor_si256(va, vb), mask)) return false;
    }
    const std::uint32_t smask = ignore_alpha ? 0x00FFFFFFU : 0xFFFFFFFFU;
    for (; x < pixels; ++x) {
        std::uint32_t va = 0, vb = 0;
        std::memcpy(&va, a + x * 4U, 4);
        std::memcpy(&vb, b + x * 4U, 4);
        if (((va ^ vb) & smask) != 0) return false;
    }
    return true;
}

// Pure read-only 2-stream AVX2 scan checks 64 pixels per branch with zero YMM spills.
__attribute__((target("avx2")))
unsigned find_first_diff_tile_avx2(const std::uint8_t* __restrict a,
                                   const std::uint8_t* __restrict b,
                                   unsigned width, bool ignore_alpha) noexcept {
    const __m256i mask = _mm256_set1_epi32(ignore_alpha ? 0x00FFFFFF : -1);
    unsigned x = 0, tx = 0;
    for (; x + 64 <= width; x += 64, tx += 8) {
        __m256i va, vb;
        std::memcpy(&va, a + x * 4U, 32);        std::memcpy(&vb, b + x * 4U, 32);
        const __m256i d0 = _mm256_xor_si256(va, vb);
        std::memcpy(&va, a + (x + 8) * 4U, 32);  std::memcpy(&vb, b + (x + 8) * 4U, 32);
        const __m256i d1 = _mm256_xor_si256(va, vb);
        std::memcpy(&va, a + (x + 16) * 4U, 32); std::memcpy(&vb, b + (x + 16) * 4U, 32);
        const __m256i d2 = _mm256_xor_si256(va, vb);
        std::memcpy(&va, a + (x + 24) * 4U, 32); std::memcpy(&vb, b + (x + 24) * 4U, 32);
        const __m256i d3 = _mm256_xor_si256(va, vb);
        const __m256i lo = _mm256_or_si256(_mm256_or_si256(d0, d1), _mm256_or_si256(d2, d3));
        std::memcpy(&va, a + (x + 32) * 4U, 32); std::memcpy(&vb, b + (x + 32) * 4U, 32);
        const __m256i d4 = _mm256_xor_si256(va, vb);
        std::memcpy(&va, a + (x + 40) * 4U, 32); std::memcpy(&vb, b + (x + 40) * 4U, 32);
        const __m256i d5 = _mm256_xor_si256(va, vb);
        std::memcpy(&va, a + (x + 48) * 4U, 32); std::memcpy(&vb, b + (x + 48) * 4U, 32);
        const __m256i d6 = _mm256_xor_si256(va, vb);
        std::memcpy(&va, a + (x + 56) * 4U, 32); std::memcpy(&vb, b + (x + 56) * 4U, 32);
        const __m256i d7 = _mm256_xor_si256(va, vb);
        const __m256i hi = _mm256_or_si256(_mm256_or_si256(d4, d5), _mm256_or_si256(d6, d7));
        if (!_mm256_testz_si256(_mm256_or_si256(lo, hi), mask)) {
            if (!_mm256_testz_si256(lo, mask)) {
                if (!_mm256_testz_si256(d0, mask)) return tx;
                if (!_mm256_testz_si256(d1, mask)) return tx + 1U;
                if (!_mm256_testz_si256(d2, mask)) return tx + 2U;
                return tx + 3U;
            }
            if (!_mm256_testz_si256(d4, mask)) return tx + 4U;
            if (!_mm256_testz_si256(d5, mask)) return tx + 5U;
            if (!_mm256_testz_si256(d6, mask)) return tx + 6U;
            return tx + 7U;
        }
    }
    for (; x + 8 <= width; x += 8, ++tx) {
        __m256i va, vb;
        std::memcpy(&va, a + x * 4U, 32);
        std::memcpy(&vb, b + x * 4U, 32);
        if (!_mm256_testz_si256(_mm256_xor_si256(va, vb), mask)) return tx;
    }
    if (x < width) {
        const std::uint32_t smask = ignore_alpha ? 0x00FFFFFFU : 0xFFFFFFFFU;
        for (; x < width; ++x) {
            std::uint32_t va = 0, vb = 0;
            std::memcpy(&va, a + x * 4U, 4);
            std::memcpy(&vb, b + x * 4U, 4);
            if (((va ^ vb) & smask) != 0) return tx;
        }
    }
    return (width + tile_size - 1U) / tile_size;
}

// Skips 4-tile groups already marked dirty by earlier rows in the same 8-row band.
__attribute__((target("avx2")))
void mark_dirty_tiles_avx2(const std::uint8_t* __restrict a,
                           const std::uint8_t* __restrict b,
                           unsigned start_tx, unsigned width, bool ignore_alpha,
                           std::uint64_t* __restrict row_bits) noexcept {
    const __m256i mask = _mm256_set1_epi32(ignore_alpha ? 0x00FFFFFF : -1);
    unsigned tx = start_tx;
    unsigned x = tx * tile_size;
    while (x + 8 <= width && (tx & 3U) != 0) {
        if (!test_bit(row_bits, tx)) {
            __m256i va, vb;
            std::memcpy(&va, a + x * 4U, 32);
            std::memcpy(&vb, b + x * 4U, 32);
            if (!_mm256_testz_si256(_mm256_xor_si256(va, vb), mask)) set_bit(row_bits, tx);
        }
        ++tx;
        x += tile_size;
    }
    for (; x + 32 <= width; x += 32, tx += 4) {
        const std::uint64_t m4 = std::uint64_t{0xFU} << (tx & 63U);
        if ((row_bits[tx >> 6U] & m4) == m4) continue;
        __m256i a0, b0, a1, b1, a2, b2, a3, b3;
        std::memcpy(&a0, a + x * 4U, 32);        std::memcpy(&b0, b + x * 4U, 32);
        std::memcpy(&a1, a + (x + 8) * 4U, 32);  std::memcpy(&b1, b + (x + 8) * 4U, 32);
        std::memcpy(&a2, a + (x + 16) * 4U, 32); std::memcpy(&b2, b + (x + 16) * 4U, 32);
        std::memcpy(&a3, a + (x + 24) * 4U, 32); std::memcpy(&b3, b + (x + 24) * 4U, 32);
        const __m256i d0 = _mm256_xor_si256(a0, b0);
        const __m256i d1 = _mm256_xor_si256(a1, b1);
        const __m256i d2 = _mm256_xor_si256(a2, b2);
        const __m256i d3 = _mm256_xor_si256(a3, b3);
        const __m256i any = _mm256_or_si256(_mm256_or_si256(d0, d1), _mm256_or_si256(d2, d3));
        if (_mm256_testz_si256(any, mask)) continue;
        std::uint64_t bits = 0;
        if (!_mm256_testz_si256(d0, mask)) bits |= 1U;
        if (!_mm256_testz_si256(d1, mask)) bits |= 2U;
        if (!_mm256_testz_si256(d2, mask)) bits |= 4U;
        if (!_mm256_testz_si256(d3, mask)) bits |= 8U;
        row_bits[tx >> 6U] |= (bits << (tx & 63U));
    }
    for (; x + 8 <= width; x += 8, ++tx) {
        if (test_bit(row_bits, tx)) continue;
        __m256i va, vb;
        std::memcpy(&va, a + x * 4U, 32);
        std::memcpy(&vb, b + x * 4U, 32);
        if (!_mm256_testz_si256(_mm256_xor_si256(va, vb), mask)) set_bit(row_bits, tx);
    }
    if (x < width && !test_bit(row_bits, tx)) {
        const std::uint32_t smask = ignore_alpha ? 0x00FFFFFFU : 0xFFFFFFFFU;
        for (; x < width; ++x) {
            std::uint32_t va = 0, vb = 0;
            std::memcpy(&va, a + x * 4U, 4);
            std::memcpy(&vb, b + x * 4U, 4);
            if (((va ^ vb) & smask) != 0) {
                set_bit(row_bits, tx);
                break;
            }
        }
    }
}

__attribute__((target("avx2")))
unsigned first_diff_bgrx32_avx2(const std::uint8_t* a, const std::uint8_t* b,
                                unsigned start_px, unsigned limit_px, bool ignore_alpha) noexcept {
    const __m256i mask = _mm256_set1_epi32(ignore_alpha ? 0x00FFFFFF : -1);
    const __m256i zero = _mm256_setzero_si256();
    unsigned x = start_px;
    for (; x + 8 <= limit_px; x += 8) {
        __m256i va, vb;
        std::memcpy(&va, a + x * 4U, 32);
        std::memcpy(&vb, b + x * 4U, 32);
        const __m256i diff = _mm256_and_si256(_mm256_xor_si256(va, vb), mask);
        const __m256i eq = _mm256_cmpeq_epi32(diff, zero);
        const unsigned eq_bits = static_cast<unsigned>(_mm256_movemask_ps(_mm256_castsi256_ps(eq)));
        const unsigned neq_bits = (~eq_bits) & 0xFFU;
        if (neq_bits != 0) return x + static_cast<unsigned>(std::countr_zero(neq_bits));
    }
    const std::uint32_t smask = ignore_alpha ? 0x00FFFFFFU : 0xFFFFFFFFU;
    for (; x < limit_px; ++x) {
        std::uint32_t va = 0, vb = 0;
        std::memcpy(&va, a + x * 4U, 4);
        std::memcpy(&vb, b + x * 4U, 4);
        if (((va ^ vb) & smask) != 0) return x;
    }
    return limit_px;
}

__attribute__((target("avx2")))
unsigned last_diff_bgrx32_end_avx2(const std::uint8_t* a, const std::uint8_t* b,
                                   unsigned min_end_px, unsigned end_px, bool ignore_alpha) noexcept {
    const __m256i mask = _mm256_set1_epi32(ignore_alpha ? 0x00FFFFFF : -1);
    const __m256i zero = _mm256_setzero_si256();
    unsigned x = end_px;
    while (x >= min_end_px + 8U) {
        __m256i va, vb;
        std::memcpy(&va, a + (x - 8U) * 4U, 32);
        std::memcpy(&vb, b + (x - 8U) * 4U, 32);
        const __m256i diff = _mm256_and_si256(_mm256_xor_si256(va, vb), mask);
        const __m256i eq = _mm256_cmpeq_epi32(diff, zero);
        const unsigned eq_bits = static_cast<unsigned>(_mm256_movemask_ps(_mm256_castsi256_ps(eq)));
        const unsigned neq_bits = (~eq_bits) & 0xFFU;
        if (neq_bits != 0) {
            return (x - 8U) + (31U - static_cast<unsigned>(std::countl_zero(neq_bits))) + 1U;
        }
        x -= 8U;
    }
    const std::uint32_t smask = ignore_alpha ? 0x00FFFFFFU : 0xFFFFFFFFU;
    while (x > min_end_px) {
        std::uint32_t va = 0, vb = 0;
        std::memcpy(&va, a + (x - 1U) * 4U, 4);
        std::memcpy(&vb, b + (x - 1U) * 4U, 4);
        if (((va ^ vb) & smask) != 0) return x;
        --x;
    }
    return min_end_px;
}
#endif

bool bgrx32_equal(const std::uint8_t* a, const std::uint8_t* b, unsigned pixels, bool ignore_alpha) noexcept {
    if (!ignore_alpha) return std::memcmp(a, b, static_cast<std::size_t>(pixels) * 4U) == 0;
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    static const bool has_avx2 = __builtin_cpu_supports("avx2");
    if (has_avx2) return bgrx32_equal_avx2(a, b, pixels, true);
#endif
    unsigned x = 0;
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    const __m128i mask = _mm_set1_epi32(0x00FFFFFF);
    for (; x + 16 <= pixels; x += 16) {
        __m128i a0, b0, a1, b1, a2, b2, a3, b3;
        std::memcpy(&a0, a + x * 4U, 16);        std::memcpy(&b0, b + x * 4U, 16);
        std::memcpy(&a1, a + (x + 4) * 4U, 16);  std::memcpy(&b1, b + (x + 4) * 4U, 16);
        std::memcpy(&a2, a + (x + 8) * 4U, 16);  std::memcpy(&b2, b + (x + 8) * 4U, 16);
        std::memcpy(&a3, a + (x + 12) * 4U, 16); std::memcpy(&b3, b + (x + 12) * 4U, 16);
        const __m128i d0 = _mm_and_si128(_mm_xor_si128(a0, b0), mask);
        const __m128i d1 = _mm_and_si128(_mm_xor_si128(a1, b1), mask);
        const __m128i d2 = _mm_and_si128(_mm_xor_si128(a2, b2), mask);
        const __m128i d3 = _mm_and_si128(_mm_xor_si128(a3, b3), mask);
        const __m128i any = _mm_or_si128(_mm_or_si128(d0, d1), _mm_or_si128(d2, d3));
        if (_mm_movemask_epi8(_mm_cmpeq_epi8(any, _mm_setzero_si128())) != 0xFFFF) return false;
    }
    for (; x + 4 <= pixels; x += 4) {
        __m128i va, vb;
        std::memcpy(&va, a + x * 4U, 16);
        std::memcpy(&vb, b + x * 4U, 16);
        const __m128i d = _mm_and_si128(_mm_xor_si128(va, vb), mask);
        if (_mm_movemask_epi8(_mm_cmpeq_epi8(d, _mm_setzero_si128())) != 0xFFFF) return false;
    }
#endif
    for (; x < pixels; ++x) {
        std::uint32_t va = 0, vb = 0;
        std::memcpy(&va, a + x * 4U, 4);
        std::memcpy(&vb, b + x * 4U, 4);
        if (((va ^ vb) & 0x00FFFFFFU) != 0) return false;
    }
    return true;
}

unsigned first_diff_bgrx32(const std::uint8_t* a, const std::uint8_t* b,
                           unsigned start_px, unsigned limit_px, bool ignore_alpha) noexcept {
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    static const bool has_avx2 = __builtin_cpu_supports("avx2");
    if (has_avx2) return first_diff_bgrx32_avx2(a, b, start_px, limit_px, ignore_alpha);
#endif
    const std::uint32_t mask = ignore_alpha ? 0x00FFFFFFU : 0xFFFFFFFFU;
    for (unsigned x = start_px; x < limit_px; ++x) {
        std::uint32_t va = 0, vb = 0;
        std::memcpy(&va, a + x * 4U, 4);
        std::memcpy(&vb, b + x * 4U, 4);
        if (((va ^ vb) & mask) != 0) return x;
    }
    return limit_px;
}

unsigned last_diff_bgrx32_end(const std::uint8_t* a, const std::uint8_t* b,
                              unsigned min_end_px, unsigned end_px, bool ignore_alpha) noexcept {
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    static const bool has_avx2 = __builtin_cpu_supports("avx2");
    if (has_avx2) return last_diff_bgrx32_end_avx2(a, b, min_end_px, end_px, ignore_alpha);
#endif
    const std::uint32_t mask = ignore_alpha ? 0x00FFFFFFU : 0xFFFFFFFFU;
    for (unsigned x = end_px; x > min_end_px; --x) {
        std::uint32_t va = 0, vb = 0;
        std::memcpy(&va, a + (x - 1U) * 4U, 4);
        std::memcpy(&vb, b + (x - 1U) * 4U, 4);
        if (((va ^ vb) & mask) != 0) return x;
    }
    return min_end_px;
}

std::vector<SpanBlock> merge_dirty_bits(const std::vector<std::uint64_t>& dirty,
                                        unsigned tx_count, unsigned ty_count, unsigned words_per_row) {
    std::vector<SpanBlock> finished;
    std::vector<SpanBlock> active;
    std::vector<SpanBlock> next_active;
    for (unsigned ty = 0; ty < ty_count; ++ty) {
        next_active.clear();
        const auto* row = dirty.data() + static_cast<std::size_t>(ty) * words_per_row;
        unsigned tx = 0;
        while (tx < tx_count) {
            const unsigned w_idx = tx >> 6U;
            const unsigned bit_off = tx & 63U;
            const std::uint64_t rem_word = row[w_idx] >> bit_off;
            if (rem_word == 0) {
                tx = (w_idx + 1U) << 6U;
                continue;
            }
            tx += static_cast<unsigned>(std::countr_zero(rem_word));
            if (tx >= tx_count) break;
            const unsigned tx0 = tx;
            while (tx < tx_count) {
                const unsigned wi = tx >> 6U;
                const unsigned bo = tx & 63U;
                const std::uint64_t shifted = row[wi] >> bo;
                const unsigned ones = static_cast<unsigned>(std::countr_one(shifted));
                tx = std::min(tx_count, tx + ones);
                if (bo + ones < 64U) break;
            }
            const unsigned tx1 = tx;
            bool extended = false;
            for (auto it = active.begin(); it != active.end(); ++it) {
                if (it->tx0 == tx0 && it->tx1 == tx1 && it->ty1 == ty) {
                    auto block = *it;
                    block.ty1 = ty + 1U;
                    next_active.push_back(block);
                    active.erase(it);
                    extended = true;
                    break;
                }
            }
            if (!extended) next_active.push_back({tx0, tx1, ty, ty + 1U});
        }
        finished.insert(finished.end(), active.begin(), active.end());
        active.swap(next_active);
    }
    finished.insert(finished.end(), active.begin(), active.end());
    return finished;
}

// Collapses dense motion tile bitmaps onto a 32x32 coarse grid in O(N) without full-screen blasts.
std::vector<Rect> emit_coarse_rects(const std::vector<std::uint64_t>& dirty,
                                    unsigned tx_count, unsigned ty_count, unsigned words_per_row,
                                    Rect area) {
    const unsigned coarse_tile = tile_size << coarse_shift;
    const unsigned cx_count = (area.width + coarse_tile - 1U) / coarse_tile;
    const unsigned cy_count = (area.height + coarse_tile - 1U) / coarse_tile;
    const unsigned c_words = (cx_count + 63U) / 64U;
    std::vector<std::uint64_t> coarse(static_cast<std::size_t>(cy_count) * c_words, 0);
    for (unsigned ty = 0; ty < ty_count; ++ty) {
        const auto* src_row = dirty.data() + static_cast<std::size_t>(ty) * words_per_row;
        auto* dst_row = coarse.data() + static_cast<std::size_t>(ty >> coarse_shift) * c_words;
        for (unsigned w = 0; w < words_per_row; ++w) {
            std::uint64_t v = src_row[w];
            while (v) {
                const unsigned bit = static_cast<unsigned>(std::countr_zero(v));
                const unsigned tx = (w << 6U) + bit;
                if (tx < tx_count) set_bit(dst_row, tx >> coarse_shift);
                v &= ~(std::uint64_t{0xFU} << (bit & ~3U));
            }
        }
    }
    const auto blocks = merge_dirty_bits(coarse, cx_count, cy_count, c_words);
    std::vector<Rect> out;
    out.reserve(blocks.size());
    for (const auto& b : blocks) {
        const unsigned x0 = b.tx0 * coarse_tile;
        const unsigned y0 = b.ty0 * coarse_tile;
        const unsigned x1 = std::min(area.width, b.tx1 * coarse_tile);
        const unsigned y1 = std::min(area.height, b.ty1 * coarse_tile);
        if (x0 < x1 && y0 < y1) {
            out.push_back({area.x + static_cast<int>(x0), area.y + static_cast<int>(y0), x1 - x0, y1 - y0});
        }
    }
    return out;
}

std::vector<Rect> diff_bgrx32_slice(const std::uint8_t* shadow_data,
                                    std::size_t shadow_stride,
                                    const std::uint8_t* patch_data,
                                    std::size_t patch_stride,
                                    Rect area,
                                    bool ignore_alpha) {
    const auto ay = static_cast<std::size_t>(area.y);
    const std::size_t shadow_x_off = static_cast<std::size_t>(area.x) * 4U;
    const unsigned tx_count = (area.width + tile_size - 1U) / tile_size;
    const unsigned ty_count = (area.height + tile_size - 1U) / tile_size;
    const unsigned words_per_row = (tx_count + 63U) / 64U;
    std::vector<std::uint64_t> dirty;
    bool any_dirty = false;
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    static const bool has_avx2 = __builtin_cpu_supports("avx2");
#endif
    for (unsigned ty = 0; ty < ty_count; ++ty) {
        const unsigned ly0 = ty * tile_size;
        const unsigned ly1 = std::min(area.height, ly0 + tile_size);
        const std::size_t row_word_off = static_cast<std::size_t>(ty) * words_per_row;
        bool band_dirty = false;
        unsigned ly = ly0;
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
        if (has_avx2) {
            for (; ly < ly1; ++ly) {
                const auto* s0 = shadow_data + (ay + ly) * shadow_stride + shadow_x_off;
                const auto* p0 = patch_data + static_cast<std::size_t>(ly) * patch_stride;
                if (!band_dirty) {
                    const unsigned first_tx = find_first_diff_tile_avx2(s0, p0, area.width, ignore_alpha);
                    if (first_tx >= tx_count) continue;
                    if (dirty.empty()) dirty.assign(static_cast<std::size_t>(ty_count) * words_per_row, 0);
                    band_dirty = true;
                    any_dirty = true;
                    mark_dirty_tiles_avx2(s0, p0, first_tx, area.width, ignore_alpha, dirty.data() + row_word_off);
                } else {
                    mark_dirty_tiles_avx2(s0, p0, 0, area.width, ignore_alpha, dirty.data() + row_word_off);
                }
            }
            continue;
        }
#endif
        for (; ly < ly1; ++ly) {
            const auto* srow = shadow_data + (ay + ly) * shadow_stride + shadow_x_off;
            const auto* prow = patch_data + static_cast<std::size_t>(ly) * patch_stride;
            if (bgrx32_equal(srow, prow, area.width, ignore_alpha)) continue;
            if (dirty.empty()) dirty.assign(static_cast<std::size_t>(ty_count) * words_per_row, 0);
            auto* row_bits = dirty.data() + row_word_off;
            const unsigned first_px = first_diff_bgrx32(srow, prow, 0, area.width, ignore_alpha);
            for (unsigned tx = first_px / tile_size; tx < tx_count; ++tx) {
                if (test_bit(row_bits, tx)) continue;
                const unsigned lx0 = tx * tile_size;
                const unsigned tw = std::min(tile_size, area.width - lx0);
                const std::size_t off = static_cast<std::size_t>(lx0) * 4U;
                if (!bgrx32_equal(srow + off, prow + off, tw, ignore_alpha)) {
                    set_bit(row_bits, tx);
                    any_dirty = true;
                }
            }
        }
    }
    if (!any_dirty) return {};

    std::size_t dirty_tiles = 0;
    for (const std::uint64_t w : dirty) dirty_tiles += static_cast<std::size_t>(std::popcount(w));
    const auto finished = merge_dirty_bits(dirty, tx_count, ty_count, words_per_row);
    // Switch to fast 32x32 coarse blocks on dense motion or video frames.
    if (dirty_tiles > 256U && finished.size() > 16U) {
        return emit_coarse_rects(dirty, tx_count, ty_count, words_per_row, area);
    }

    std::vector<Rect> result;
    result.reserve(finished.size());
    for (const auto& block : finished) {
        const unsigned bx0 = block.tx0 * tile_size;
        const unsigned bx1 = std::min(area.width, block.tx1 * tile_size);
        unsigned by0 = block.ty0 * tile_size;
        unsigned by1 = std::min(area.height, block.ty1 * tile_size);
        const std::size_t span_off = static_cast<std::size_t>(bx0) * 4U;
        const unsigned span_px = bx1 - bx0;

        while (by0 < by1) {
            const auto* srow = shadow_data + (ay + by0) * shadow_stride + shadow_x_off + span_off;
            const auto* prow = patch_data + static_cast<std::size_t>(by0) * patch_stride + span_off;
            if (!bgrx32_equal(srow, prow, span_px, ignore_alpha)) break;
            ++by0;
        }
        while (by1 > by0) {
            const auto* srow = shadow_data + (ay + by1 - 1U) * shadow_stride + shadow_x_off + span_off;
            const auto* prow = patch_data + static_cast<std::size_t>(by1 - 1U) * patch_stride + span_off;
            if (!bgrx32_equal(srow, prow, span_px, ignore_alpha)) break;
            --by1;
        }
        if (by0 >= by1) continue;

        unsigned min_x = bx1;
        unsigned max_x = bx0;
        for (unsigned ly = by0; ly < by1; ++ly) {
            const auto* srow = shadow_data + (ay + ly) * shadow_stride + shadow_x_off;
            const auto* prow = patch_data + static_cast<std::size_t>(ly) * patch_stride;
            if (min_x > bx0) min_x = first_diff_bgrx32(srow, prow, bx0, min_x, ignore_alpha);
            if (max_x < bx1) max_x = last_diff_bgrx32_end(srow, prow, max_x, bx1, ignore_alpha);
            if (min_x == bx0 && max_x == bx1) break;
        }
        if (min_x < max_x) {
            result.push_back({area.x + static_cast<int>(min_x),
                              area.y + static_cast<int>(by0),
                              max_x - min_x,
                              by1 - by0});
        }
    }
    return result;
}

}  // namespace

std::vector<Rect> diff_pixels_exact(std::span<const std::uint8_t> shadow,
                                    std::span<const std::uint8_t> patch,
                                    unsigned frame_width,
                                    unsigned frame_height,
                                    unsigned channels,
                                    Rect area) {
    if ((channels != 3 && channels != 4) || !frame_width || !frame_height ||
        area.x < 0 || area.y < 0 || !area.width || !area.height) {
        return {};
    }
    const auto ax = static_cast<std::uint64_t>(area.x);
    const auto ay = static_cast<std::uint64_t>(area.y);
    if (ax + area.width > frame_width || ay + area.height > frame_height) return {};
    const auto frame_bytes = static_cast<std::uint64_t>(frame_width) * frame_height * channels;
    const auto patch_bytes = static_cast<std::uint64_t>(area.width) * area.height * channels;
    if (shadow.size() != frame_bytes || patch.size() != patch_bytes) return {};

    const std::size_t shadow_stride = static_cast<std::size_t>(frame_width) * channels;
    const std::size_t patch_stride = static_cast<std::size_t>(area.width) * channels;
    const std::size_t shadow_x_off = static_cast<std::size_t>(area.x) * channels;
    const unsigned tx_count = (area.width + tile_size - 1U) / tile_size;
    const unsigned ty_count = (area.height + tile_size - 1U) / tile_size;
    const unsigned words_per_row = (tx_count + 63U) / 64U;
    std::vector<std::uint64_t> dirty;

    bool any_dirty = false;
    for (unsigned ty = 0; ty < ty_count; ++ty) {
        const unsigned ly0 = ty * tile_size;
        const unsigned ly1 = std::min(area.height, ly0 + tile_size);
        for (unsigned ly = ly0; ly < ly1; ++ly) {
            const auto* srow = shadow.data() + static_cast<std::size_t>(ay + ly) * shadow_stride + shadow_x_off;
            const auto* prow = patch.data() + static_cast<std::size_t>(ly) * patch_stride;
            if (std::memcmp(srow, prow, patch_stride) == 0) continue;
            if (dirty.empty()) dirty.assign(static_cast<std::size_t>(ty_count) * words_per_row, 0);
            auto* row_bits = dirty.data() + static_cast<std::size_t>(ty) * words_per_row;
            const unsigned first_px = first_diff_pixel(srow, prow, 0, area.width, channels);
            for (unsigned tx = first_px / tile_size; tx < tx_count; ++tx) {
                if (test_bit(row_bits, tx)) continue;
                const unsigned lx0 = tx * tile_size;
                const unsigned tw = std::min(tile_size, area.width - lx0);
                const std::size_t off = static_cast<std::size_t>(lx0) * channels;
                if (std::memcmp(srow + off, prow + off, static_cast<std::size_t>(tw) * channels) != 0) {
                    set_bit(row_bits, tx);
                    any_dirty = true;
                }
            }
        }
    }
    if (!any_dirty) return {};

    std::size_t dirty_tiles = 0;
    for (const std::uint64_t w : dirty) dirty_tiles += static_cast<std::size_t>(std::popcount(w));
    const auto finished = merge_dirty_bits(dirty, tx_count, ty_count, words_per_row);
    if (dirty_tiles > 256U && finished.size() > 16U) {
        return emit_coarse_rects(dirty, tx_count, ty_count, words_per_row, area);
    }

    std::vector<Rect> result;
    result.reserve(finished.size());
    for (const auto& block : finished) {
        const unsigned bx0 = block.tx0 * tile_size;
        const unsigned bx1 = std::min(area.width, block.tx1 * tile_size);
        unsigned by0 = block.ty0 * tile_size;
        unsigned by1 = std::min(area.height, block.ty1 * tile_size);
        const std::size_t span_off = static_cast<std::size_t>(bx0) * channels;
        const std::size_t span_bytes = static_cast<std::size_t>(bx1 - bx0) * channels;

        while (by0 < by1) {
            const auto* srow = shadow.data() + static_cast<std::size_t>(ay + by0) * shadow_stride + shadow_x_off + span_off;
            const auto* prow = patch.data() + static_cast<std::size_t>(by0) * patch_stride + span_off;
            if (std::memcmp(srow, prow, span_bytes) != 0) break;
            ++by0;
        }
        while (by1 > by0) {
            const auto* srow = shadow.data() + static_cast<std::size_t>(ay + by1 - 1U) * shadow_stride + shadow_x_off + span_off;
            const auto* prow = patch.data() + static_cast<std::size_t>(by1 - 1U) * patch_stride + span_off;
            if (std::memcmp(srow, prow, span_bytes) != 0) break;
            --by1;
        }
        if (by0 >= by1) continue;

        unsigned min_x = bx1;
        unsigned max_x = bx0;
        for (unsigned ly = by0; ly < by1; ++ly) {
            const auto* srow = shadow.data() + static_cast<std::size_t>(ay + ly) * shadow_stride + shadow_x_off;
            const auto* prow = patch.data() + static_cast<std::size_t>(ly) * patch_stride;
            if (min_x > bx0) min_x = first_diff_pixel(srow, prow, bx0, min_x, channels);
            if (max_x < bx1) max_x = last_diff_pixel_end(srow, prow, max_x, bx1, channels);
            if (min_x == bx0 && max_x == bx1) break;
        }
        if (min_x < max_x) {
            result.push_back({area.x + static_cast<int>(min_x),
                              area.y + static_cast<int>(by0),
                              max_x - min_x,
                              by1 - by0});
        }
    }
    return result;
}

std::vector<Rect> diff_bgrx32_exact(std::span<const std::uint8_t> shadow,
                                    std::span<const std::uint8_t> patch,
                                    std::size_t patch_stride,
                                    unsigned frame_width,
                                    unsigned frame_height,
                                    Rect area,
                                    bool ignore_alpha) {
    if (!frame_width || !frame_height || area.x < 0 || area.y < 0 || !area.width || !area.height) {
        return {};
    }
    const auto ax = static_cast<std::uint64_t>(area.x);
    const auto ay = static_cast<std::uint64_t>(area.y);
    if (ax + area.width > frame_width || ay + area.height > frame_height) return {};
    const auto frame_bytes = static_cast<std::uint64_t>(frame_width) * frame_height * 4U;
    const auto min_stride = static_cast<std::uint64_t>(area.width) * 4U;
    if (shadow.size() != frame_bytes || patch_stride < min_stride) return {};
    if (patch.size() < static_cast<std::uint64_t>(patch_stride) * area.height) return {};

    const std::size_t shadow_stride = static_cast<std::size_t>(frame_width) * 4U;
    auto& pool = common::WorkPool::shared();
    const bool parallel = pool.max_lanes() > 1U && area.height >= 256U &&
                          static_cast<std::uint64_t>(area.width) * area.height >= 262144ULL;
    if (!parallel) {
        return diff_bgrx32_slice(shadow.data(), shadow_stride, patch.data(), patch_stride,
                                 area, ignore_alpha);
    }

    const unsigned tile_rows = (area.height + tile_size - 1U) / tile_size;
    const unsigned chunks = std::clamp(pool.max_lanes() * 2U, 2U, std::min(tile_rows, max_diff_chunks));
    std::array<std::vector<Rect>, max_diff_chunks> results;
    pool.run(pool.max_lanes(), chunks, [&](unsigned, std::size_t chunk) {
        const unsigned r0 = static_cast<unsigned>(((tile_rows * chunk) / chunks) * tile_size);
        const unsigned r1 = std::min(area.height,
                                     static_cast<unsigned>(((tile_rows * (chunk + 1U)) / chunks) * tile_size));
        if (r0 >= r1) return;
        const Rect slice{area.x, area.y + static_cast<int>(r0), area.width, r1 - r0};
        results[chunk] = diff_bgrx32_slice(
            shadow.data(), shadow_stride,
            patch.data() + static_cast<std::size_t>(r0) * patch_stride,
            patch_stride, slice, ignore_alpha);
    });

    std::vector<Rect> result;
    for (unsigned c = 0; c < chunks; ++c) {
        for (const auto& rect : results[c]) {
            bool merged = false;
            for (auto& prev : result) {
                if (prev.x == rect.x && prev.width == rect.width &&
                    prev.y + static_cast<int>(prev.height) == rect.y) {
                    prev.height += rect.height;
                    merged = true;
                    break;
                }
            }
            if (!merged) result.push_back(rect);
        }
    }
    return result;
}

}  // namespace xgshell::server
