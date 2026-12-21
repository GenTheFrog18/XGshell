#include "xgshell/s03/pixel_diff.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#endif

namespace xgshell::s03 {
namespace {

constexpr unsigned tile_size = 8;
constexpr unsigned max_diff_chunks = 16;

struct SpanBlock {
    unsigned tx0 = 0;
    unsigned tx1 = 0;
    unsigned ty0 = 0;
    unsigned ty1 = 0;
};

struct PoolJob {
    std::atomic<unsigned> next{0};
    std::atomic<unsigned> pending{0};
    unsigned total = 0;
    void (*exec)(void*, unsigned) = nullptr;
    void* ctx = nullptr;
};

// Dynamic work-stealing pool that never stalls waiting on preempted or slow-to-wake workers.
class DiffPool {
public:
    static DiffPool& instance() {
        static DiffPool pool;
        return pool;
    }

    unsigned max_lanes() const noexcept { return lanes_; }

    template <typename Fn>
    void run(unsigned chunks, Fn&& fn) {
        if (lanes_ <= 1U || chunks <= 1U) {
            for (unsigned c = 0; c < chunks; ++c) fn(c);
            return;
        }
        std::unique_lock<std::mutex> call_lock(call_mutex_, std::try_to_lock);
        if (!call_lock.owns_lock()) {
            for (unsigned c = 0; c < chunks; ++c) fn(c);
            return;
        }
        const unsigned need = lanes_ - 1U;
        while (workers_.size() < need) {
            workers_.emplace_back([this] { worker_loop(); });
        }
        auto job = std::make_shared<PoolJob>();
        job->total = chunks;
        job->pending.store(chunks, std::memory_order_relaxed);
        job->exec = [](void* ctx, unsigned c) { (*static_cast<Fn*>(ctx))(c); };
        job->ctx = &fn;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            active_job_ = job;
            ++gen_;
        }
        cv_.notify_all();
        run_chunks(*job);
        if (job->pending.load(std::memory_order_acquire) != 0) {
            std::unique_lock<std::mutex> lock(done_mutex_);
            done_cv_.wait(lock, [&] { return job->pending.load(std::memory_order_acquire) == 0; });
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            active_job_.reset();
        }
    }

private:
    DiffPool() {
        const unsigned hw = std::thread::hardware_concurrency();
        lanes_ = std::clamp(hw ? hw : 1U, 1U, 4U);
    }

    ~DiffPool() {
        if (workers_.empty()) return;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
            active_job_.reset();
            ++gen_;
        }
        cv_.notify_all();
        for (auto& t : workers_) {
            if (t.joinable()) t.join();
        }
    }

    void run_chunks(PoolJob& job) {
        for (;;) {
            const unsigned chunk = job.next.fetch_add(1U, std::memory_order_acq_rel);
            if (chunk >= job.total) return;
            job.exec(job.ctx, chunk);
            if (job.pending.fetch_sub(1U, std::memory_order_acq_rel) == 1U) {
                std::lock_guard<std::mutex> lock(done_mutex_);
                done_cv_.notify_one();
            }
        }
    }

    void worker_loop() {
        std::size_t seen = 0;
        for (;;) {
            std::shared_ptr<PoolJob> job;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait(lock, [&] { return gen_ != seen; });
                seen = gen_;
                if (stop_) return;
                job = active_job_;
            }
            if (job) run_chunks(*job);
        }
    }

    unsigned lanes_ = 1;
    std::mutex call_mutex_;
    std::mutex mutex_;
    std::mutex done_mutex_;
    std::condition_variable cv_;
    std::condition_variable done_cv_;
    std::vector<std::thread> workers_;
    std::shared_ptr<PoolJob> active_job_;
    std::size_t gen_ = 0;
    bool stop_ = false;
};

// skips 8 equal bytes at a time before locating the first differing pixel
unsigned first_diff_pixel(const std::uint8_t* a, const std::uint8_t* b,
                          unsigned start_px, unsigned limit_px, unsigned channels) noexcept {
    const std::size_t start_off = static_cast<std::size_t>(start_px) * channels;
    const std::size_t limit_off = static_cast<std::size_t>(limit_px) * channels;
    std::size_t off = start_off;
    while (off + 8 <= limit_off) {
        std::uint64_t va = 0;
        std::uint64_t vb = 0;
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
        std::uint64_t va = 0;
        std::uint64_t vb = 0;
        std::memcpy(&va, a + off - 8, 8);
        std::memcpy(&vb, b + off - 8, 8);
        if (va != vb) break;
        off -= 8;
    }
    while (off > min_off && a[off - 1] == b[off - 1]) --off;
    return off > min_off ? static_cast<unsigned>((off - 1) / channels) + 1U : min_end_px;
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

// Pure read-only AVX2 scan finds the first differing 8-pixel tile with zero aliasing stalls.
__attribute__((target("avx2")))
unsigned find_first_diff_tile_avx2(const std::uint8_t* __restrict a,
                                   const std::uint8_t* __restrict b,
                                   unsigned width, bool ignore_alpha) noexcept {
    const __m256i mask = _mm256_set1_epi32(ignore_alpha ? 0x00FFFFFF : -1);
    unsigned x = 0;
    unsigned tx = 0;
    for (; x + 32 <= width; x += 32, tx += 4) {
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
        if (!_mm256_testz_si256(any, mask)) {
            if (!_mm256_testz_si256(d0, mask)) return tx;
            if (!_mm256_testz_si256(d1, mask)) return tx + 1U;
            if (!_mm256_testz_si256(d2, mask)) return tx + 2U;
            return tx + 3U;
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

__attribute__((target("avx2")))
void mark_dirty_tiles_avx2(const std::uint8_t* __restrict a,
                           const std::uint8_t* __restrict b,
                           unsigned first_tx, unsigned width, bool ignore_alpha,
                           std::uint8_t* __restrict rf) noexcept {
    const __m256i mask = _mm256_set1_epi32(ignore_alpha ? 0x00FFFFFF : -1);
    rf[first_tx] = 1;
    unsigned tx = first_tx + 1U;
    unsigned x = tx * tile_size;
    for (; x + 32 <= width; x += 32, tx += 4) {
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
        if (_mm256_testz_si256(any, mask)) continue;
        if (!_mm256_testz_si256(d0, mask)) rf[tx] = 1;
        if (!_mm256_testz_si256(d1, mask)) rf[tx + 1] = 1;
        if (!_mm256_testz_si256(d2, mask)) rf[tx + 2] = 1;
        if (!_mm256_testz_si256(d3, mask)) rf[tx + 3] = 1;
    }
    for (; x + 8 <= width; x += 8, ++tx) {
        if (rf[tx]) continue;
        __m256i va, vb;
        std::memcpy(&va, a + x * 4U, 32);
        std::memcpy(&vb, b + x * 4U, 32);
        if (!_mm256_testz_si256(_mm256_xor_si256(va, vb), mask)) rf[tx] = 1;
    }
    if (x < width && !rf[tx]) {
        const std::uint32_t smask = ignore_alpha ? 0x00FFFFFFU : 0xFFFFFFFFU;
        for (; x < width; ++x) {
            std::uint32_t va = 0, vb = 0;
            std::memcpy(&va, a + x * 4U, 4);
            std::memcpy(&vb, b + x * 4U, 4);
            if (((va ^ vb) & smask) != 0) {
                rf[tx] = 1;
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
        if (neq_bits != 0) return x + static_cast<unsigned>(__builtin_ctz(neq_bits));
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
            return (x - 8U) + (31U - static_cast<unsigned>(__builtin_clz(neq_bits))) + 1U;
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
        std::memcpy(&a0, a + x * 4U, 16);
        std::memcpy(&b0, b + x * 4U, 16);
        std::memcpy(&a1, a + (x + 4) * 4U, 16);
        std::memcpy(&b1, b + (x + 4) * 4U, 16);
        std::memcpy(&a2, a + (x + 8) * 4U, 16);
        std::memcpy(&b2, b + (x + 8) * 4U, 16);
        std::memcpy(&a3, a + (x + 12) * 4U, 16);
        std::memcpy(&b3, b + (x + 12) * 4U, 16);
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
    unsigned x = start_px;
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    const __m128i vmask = _mm_set1_epi32(static_cast<int>(mask));
    for (; x + 4 <= limit_px; x += 4) {
        __m128i va, vb;
        std::memcpy(&va, a + x * 4U, 16);
        std::memcpy(&vb, b + x * 4U, 16);
        const __m128i d = _mm_and_si128(_mm_xor_si128(va, vb), vmask);
        if (_mm_movemask_epi8(_mm_cmpeq_epi8(d, _mm_setzero_si128())) != 0xFFFF) break;
    }
#endif
    for (; x < limit_px; ++x) {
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
    unsigned x = end_px;
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    const __m128i vmask = _mm_set1_epi32(static_cast<int>(mask));
    while (x >= min_end_px + 4U) {
        __m128i va, vb;
        std::memcpy(&va, a + (x - 4U) * 4U, 16);
        std::memcpy(&vb, b + (x - 4U) * 4U, 16);
        const __m128i d = _mm_and_si128(_mm_xor_si128(va, vb), vmask);
        if (_mm_movemask_epi8(_mm_cmpeq_epi8(d, _mm_setzero_si128())) != 0xFFFF) break;
        x -= 4U;
    }
#endif
    while (x > min_end_px) {
        std::uint32_t va = 0, vb = 0;
        std::memcpy(&va, a + (x - 1U) * 4U, 4);
        std::memcpy(&vb, b + (x - 1U) * 4U, 4);
        if (((va ^ vb) & mask) != 0) return x;
        --x;
    }
    return min_end_px;
}

std::vector<SpanBlock> merge_dirty_tiles(const std::vector<std::uint8_t>& dirty,
                                         unsigned tx_count, unsigned ty_count) {
    std::vector<SpanBlock> finished;
    std::vector<SpanBlock> active;
    std::vector<SpanBlock> next_active;
    for (unsigned ty = 0; ty < ty_count; ++ty) {
        next_active.clear();
        const auto* row_flags = dirty.data() + static_cast<std::size_t>(ty) * tx_count;
        unsigned tx = 0;
        while (tx < tx_count) {
            if (!row_flags[tx]) {
                ++tx;
                continue;
            }
            const unsigned tx0 = tx;
            while (tx < tx_count && row_flags[tx]) ++tx;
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

std::vector<s02::Rect> diff_bgrx32_slice(const std::uint8_t* shadow_data,
                                         std::size_t shadow_stride,
                                         const std::uint8_t* patch_data,
                                         std::size_t patch_stride,
                                         s02::Rect area,
                                         bool ignore_alpha) {
    const auto ay = static_cast<std::size_t>(area.y);
    const std::size_t shadow_x_off = static_cast<std::size_t>(area.x) * 4U;
    const unsigned tx_count = (area.width + tile_size - 1U) / tile_size;
    const unsigned ty_count = (area.height + tile_size - 1U) / tile_size;
    std::vector<std::uint8_t> dirty;
    bool any_dirty = false;
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    static const bool has_avx2 = __builtin_cpu_supports("avx2");
#endif
    for (unsigned ty = 0; ty < ty_count; ++ty) {
        const unsigned ly0 = ty * tile_size;
        const unsigned ly1 = std::min(area.height, ly0 + tile_size);
        const std::size_t row_offset = static_cast<std::size_t>(ty) * tx_count;
        for (unsigned ly = ly0; ly < ly1; ++ly) {
            const auto* srow = shadow_data + (ay + ly) * shadow_stride + shadow_x_off;
            const auto* prow = patch_data + static_cast<std::size_t>(ly) * patch_stride;
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
            if (has_avx2) {
                const unsigned first_tx = find_first_diff_tile_avx2(srow, prow, area.width, ignore_alpha);
                if (first_tx < tx_count) {
                    if (dirty.empty()) dirty.assign(static_cast<std::size_t>(tx_count) * ty_count, 0);
                    mark_dirty_tiles_avx2(srow, prow, first_tx, area.width, ignore_alpha,
                                          dirty.data() + row_offset);
                    any_dirty = true;
                }
                continue;
            }
#endif
            if (bgrx32_equal(srow, prow, area.width, ignore_alpha)) continue;
            if (dirty.empty()) dirty.assign(static_cast<std::size_t>(tx_count) * ty_count, 0);
            auto* row_flags = dirty.data() + row_offset;
            const unsigned first_px = first_diff_bgrx32(srow, prow, 0, area.width, ignore_alpha);
            for (unsigned tx = first_px / tile_size; tx < tx_count; ++tx) {
                if (row_flags[tx]) continue;
                const unsigned lx0 = tx * tile_size;
                const unsigned tw = std::min(tile_size, area.width - lx0);
                const std::size_t off = static_cast<std::size_t>(lx0) * 4U;
                if (!bgrx32_equal(srow + off, prow + off, tw, ignore_alpha)) {
                    row_flags[tx] = 1;
                    any_dirty = true;
                }
            }
        }
    }
    if (!any_dirty) return {};

    const auto finished = merge_dirty_tiles(dirty, tx_count, ty_count);
    std::vector<s02::Rect> result;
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

std::vector<s02::Rect> diff_pixels_exact(std::span<const std::uint8_t> shadow,
                                         std::span<const std::uint8_t> patch,
                                         unsigned frame_width,
                                         unsigned frame_height,
                                         unsigned channels,
                                         s02::Rect area) {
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
    std::vector<std::uint8_t> dirty;

    bool any_dirty = false;
    for (unsigned ty = 0; ty < ty_count; ++ty) {
        const unsigned ly0 = ty * tile_size;
        const unsigned ly1 = std::min(area.height, ly0 + tile_size);
        for (unsigned ly = ly0; ly < ly1; ++ly) {
            const auto* srow = shadow.data() + static_cast<std::size_t>(ay + ly) * shadow_stride + shadow_x_off;
            const auto* prow = patch.data() + static_cast<std::size_t>(ly) * patch_stride;
            if (std::memcmp(srow, prow, patch_stride) == 0) continue;
            if (dirty.empty()) dirty.assign(static_cast<std::size_t>(tx_count) * ty_count, 0);
            auto* row_flags = dirty.data() + static_cast<std::size_t>(ty) * tx_count;
            const unsigned first_px = first_diff_pixel(srow, prow, 0, area.width, channels);
            for (unsigned tx = first_px / tile_size; tx < tx_count; ++tx) {
                if (row_flags[tx]) continue;
                const unsigned lx0 = tx * tile_size;
                const unsigned tw = std::min(tile_size, area.width - lx0);
                const std::size_t off = static_cast<std::size_t>(lx0) * channels;
                if (std::memcmp(srow + off, prow + off, static_cast<std::size_t>(tw) * channels) != 0) {
                    row_flags[tx] = 1;
                    any_dirty = true;
                }
            }
        }
    }
    if (!any_dirty) return {};

    const auto finished = merge_dirty_tiles(dirty, tx_count, ty_count);

    std::vector<s02::Rect> result;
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
            if (min_x > bx0) {
                min_x = first_diff_pixel(srow, prow, bx0, min_x, channels);
            }
            if (max_x < bx1) {
                max_x = last_diff_pixel_end(srow, prow, max_x, bx1, channels);
            }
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

std::vector<s02::Rect> diff_bgrx32_exact(std::span<const std::uint8_t> shadow,
                                         std::span<const std::uint8_t> patch,
                                         std::size_t patch_stride,
                                         unsigned frame_width,
                                         unsigned frame_height,
                                         s02::Rect area,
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
    auto& pool = DiffPool::instance();
    const bool parallel = pool.max_lanes() > 1U && area.height >= 256U &&
                          static_cast<std::uint64_t>(area.width) * area.height >= 262144ULL;
    if (!parallel) {
        return diff_bgrx32_slice(shadow.data(), shadow_stride, patch.data(), patch_stride,
                                 area, ignore_alpha);
    }

    const unsigned tile_rows = (area.height + tile_size - 1U) / tile_size;
    const unsigned chunks = std::clamp(pool.max_lanes() * 2U, 2U, std::min(tile_rows, max_diff_chunks));
    std::array<std::vector<s02::Rect>, max_diff_chunks> results;
    pool.run(chunks, [&](unsigned chunk) {
        const unsigned r0 = ((tile_rows * chunk) / chunks) * tile_size;
        const unsigned r1 = std::min(area.height, ((tile_rows * (chunk + 1U)) / chunks) * tile_size);
        if (r0 >= r1) return;
        const s02::Rect slice{area.x, area.y + static_cast<int>(r0), area.width, r1 - r0};
        results[chunk] = diff_bgrx32_slice(
            shadow.data(), shadow_stride,
            patch.data() + static_cast<std::size_t>(r0) * patch_stride,
            patch_stride, slice, ignore_alpha);
    });

    std::vector<s02::Rect> result;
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

}  // namespace xgshell::s03
