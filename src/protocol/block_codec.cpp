#include "xgshell/protocol/block_codec.hpp"
#include "bytes.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <thread>
#include <vector>
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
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
constexpr std::size_t parallel_min_blocks = 8;
constexpr unsigned max_codec_lanes = 4;

void write_be16(char* dst, std::uint16_t v) noexcept {
    dst[0] = static_cast<char>(v >> 8);
    dst[1] = static_cast<char>(v & 0xFFU);
}

void write_be32(char* dst, std::uint32_t v) noexcept {
    dst[0] = static_cast<char>((v >> 24) & 0xFFU);
    dst[1] = static_cast<char>((v >> 16) & 0xFFU);
    dst[2] = static_cast<char>((v >> 8) & 0xFFU);
    dst[3] = static_cast<char>(v & 0xFFU);
}

// Dynamic work-stealing pool that never stalls waiting on preempted workers.
class ParallelPool {
public:
    ParallelPool() noexcept {
        const unsigned hw = std::thread::hardware_concurrency();
        max_lanes_ = std::clamp(hw ? hw : 1U, 1U, max_codec_lanes);
    }

    ~ParallelPool() {
        if (threads_.empty()) return;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
            active_job_.reset();
            ++gen_;
        }
        cv_.notify_all();
        for (auto& t : threads_) {
            if (t.joinable()) t.join();
        }
    }

    unsigned max_lanes() const noexcept { return max_lanes_; }

    struct WorkItem {
        std::atomic<std::size_t> next{0};
        std::atomic<std::size_t> pending{0};
        std::size_t total = 0;
        void (*exec)(void*, unsigned, std::size_t) = nullptr;
        void* ctx = nullptr;
    };

    template <typename Fn>
    void run_items(unsigned lanes, std::size_t count, Fn&& fn) {
        if (lanes <= 1U || count <= 1U) {
            for (std::size_t i = 0; i < count; ++i) fn(0U, i);
            return;
        }
        const unsigned need_workers = std::min(lanes, max_lanes_) - 1U;
        ensure_workers(need_workers);
        auto job = std::make_shared<WorkItem>();
        job->total = count;
        job->pending.store(count, std::memory_order_relaxed);
        job->exec = [](void* ctx, unsigned lane, std::size_t idx) {
            (*static_cast<Fn*>(ctx))(lane, idx);
        };
        job->ctx = &fn;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            active_job_ = job;
            active_workers_ = need_workers;
            ++gen_;
        }
        cv_.notify_all();
        drain_job(*job, 0U);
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
    void drain_job(WorkItem& job, unsigned lane) {
        for (;;) {
            const std::size_t idx = job.next.fetch_add(1U, std::memory_order_acq_rel);
            if (idx >= job.total) return;
            job.exec(job.ctx, lane, idx);
            if (job.pending.fetch_sub(1U, std::memory_order_acq_rel) == 1U) {
                std::lock_guard<std::mutex> lock(done_mutex_);
                done_cv_.notify_one();
            }
        }
    }

    void ensure_workers(unsigned count) {
        while (threads_.size() < count) {
            const unsigned worker_id = static_cast<unsigned>(threads_.size()) + 1U;
            threads_.emplace_back([this, worker_id] { worker_loop(worker_id); });
        }
    }

    void worker_loop(unsigned lane) {
        std::size_t seen = 0;
        for (;;) {
            std::shared_ptr<WorkItem> job;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait(lock, [&] { return gen_ != seen; });
                seen = gen_;
                if (stop_) return;
                if (lane <= active_workers_) job = active_job_;
            }
            if (job) drain_job(*job, lane);
        }
    }

    std::mutex mutex_;
    std::mutex done_mutex_;
    std::condition_variable cv_;
    std::condition_variable done_cv_;
    std::vector<std::thread> threads_;
    std::shared_ptr<WorkItem> active_job_;
    unsigned active_workers_ = 0;
    unsigned max_lanes_ = 1;
    std::size_t gen_ = 0;
    bool stop_ = false;
};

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

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
__attribute__((target("avx2")))
void apply_pixel_delta_avx2(const unsigned char* in, unsigned char* out,
                            std::size_t len, unsigned ch) noexcept {
    std::size_t i = ch;
    for (; i + 32 <= len; i += 32) {
        __m256i cur, prev;
        std::memcpy(&cur, in + i, 32);
        std::memcpy(&prev, in + i - ch, 32);
        const __m256i diff = _mm256_sub_epi8(cur, prev);
        std::memcpy(out + i, &diff, 32);
    }
    for (; i < len; ++i) out[i] = static_cast<unsigned char>(in[i] - in[i - ch]);
}
#endif

void apply_pixel_delta(const char* src, char* dst, std::size_t len, unsigned ch) noexcept {
    if (len <= ch) {
        std::memcpy(dst, src, len);
        return;
    }
    const auto* in = reinterpret_cast<const unsigned char*>(src);
    auto* out = reinterpret_cast<unsigned char*>(dst);
    for (unsigned i = 0; i < ch; ++i) out[i] = in[i];
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    static const bool has_avx2 = __builtin_cpu_supports("avx2");
    if (has_avx2) {
        apply_pixel_delta_avx2(in, out, len, ch);
        return;
    }
#endif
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
__attribute__((target("avx2")))
void undo_pixel_delta_rgb24_avx2(unsigned char* p, std::size_t len) noexcept {
    alignas(16) unsigned char seed[16] = {
        p[0], p[1], p[2], p[0], p[1], p[2], p[0], p[1], p[2], p[0], p[1], p[2], 0, 0, 0, 0};
    __m128i carry;
    std::memcpy(&carry, seed, 16);
    const __m128i carry_mask = _mm_setr_epi8(9, 10, 11, 9, 10, 11, 9, 10, 11, 9, 10, 11, -1, -1, -1, -1);
    std::size_t i = 3;
    for (; i + 28 <= len; i += 24) {
        __m128i lo_in, hi_in;
        std::memcpy(&lo_in, p + i, 16);
        std::memcpy(&hi_in, p + i + 12, 16);
        __m256i v = _mm256_inserti128_si256(_mm256_castsi128_si256(lo_in), hi_in, 1);
        v = _mm256_add_epi8(v, _mm256_slli_si256(v, 3));
        v = _mm256_add_epi8(v, _mm256_slli_si256(v, 6));
        const __m128i lo = _mm_add_epi8(_mm256_castsi256_si128(v), carry);
        const __m128i mid_carry = _mm_shuffle_epi8(lo, carry_mask);
        const __m128i hi = _mm_add_epi8(_mm256_extracti128_si256(v, 1), mid_carry);
        carry = _mm_shuffle_epi8(hi, carry_mask);
        const auto hi0 = static_cast<std::uint64_t>(_mm_cvtsi128_si64(hi));
        const auto hi1 = static_cast<std::uint32_t>(_mm_cvtsi128_si32(_mm_srli_si128(hi, 8)));
        std::memcpy(p + i, &lo, 16);
        std::memcpy(p + i + 12, &hi0, 8);
        std::memcpy(p + i + 20, &hi1, 4);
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

__attribute__((target("avx2")))
void undo_pixel_delta_rgba32_avx2(unsigned char* p, std::size_t len) noexcept {
    std::uint32_t first = 0;
    std::memcpy(&first, p, 4);
    __m128i carry = _mm_set1_epi32(static_cast<int>(first));
    std::size_t i = 4;
    for (; i + 32 <= len; i += 32) {
        __m256i v;
        std::memcpy(&v, p + i, 32);
        v = _mm256_add_epi8(v, _mm256_slli_si256(v, 4));
        v = _mm256_add_epi8(v, _mm256_slli_si256(v, 8));
        const __m128i lo = _mm_add_epi8(_mm256_castsi256_si128(v), carry);
        const __m128i mid_carry = _mm_shuffle_epi32(lo, _MM_SHUFFLE(3, 3, 3, 3));
        const __m128i hi = _mm_add_epi8(_mm256_extracti128_si256(v, 1), mid_carry);
        carry = _mm_shuffle_epi32(hi, _MM_SHUFFLE(3, 3, 3, 3));
        std::memcpy(p + i, &lo, 16);
        std::memcpy(p + i + 16, &hi, 16);
    }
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
        static const bool has_avx2 = __builtin_cpu_supports("avx2");
        if (has_avx2) {
            undo_pixel_delta_rgb24_avx2(p, len);
            return;
        }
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
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
        static const bool has_avx2 = __builtin_cpu_supports("avx2");
        if (has_avx2) {
            undo_pixel_delta_rgba32_avx2(p, len);
            return;
        }
#endif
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
    struct Lane {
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
        std::unique_ptr<char[]> block_scratch;
        std::size_t block_scratch_cap = 0;
        std::vector<char> stripe_out;

        bool ensure_scratch(std::size_t bytes) noexcept {
            if (block_scratch && block_scratch_cap >= bytes) return true;
            block_scratch.reset(new (std::nothrow) char[bytes]);
            if (!block_scratch) {
                block_scratch_cap = 0;
                return false;
            }
            block_scratch_cap = bytes;
            return true;
        }

        bool ensure_lz4() noexcept {
#ifdef XGSHELL_HAVE_LZ4
            if (lz4_state) return true;
            const auto state_size = static_cast<std::size_t>(LZ4_sizeofState());
            const auto words = (state_size + sizeof(std::uint64_t) - 1) / sizeof(std::uint64_t);
            lz4_bytes = words * sizeof(std::uint64_t);
            lz4_state.reset(new (std::nothrow) std::uint64_t[words]);
            return static_cast<bool>(lz4_state);
#else
            return false;
#endif
        }

        bool ensure_zstd() noexcept {
#ifdef XGSHELL_HAVE_ZSTD
            if (zstd_ctx) return true;
            zstd_ctx.reset(ZSTD_createCCtx());
            if (!zstd_ctx) return false;
            (void)ZSTD_CCtx_setParameter(zstd_ctx.get(), ZSTD_c_compressionLevel, 1);
            (void)ZSTD_CCtx_setParameter(zstd_ctx.get(), ZSTD_c_checksumFlag, 0);
            (void)ZSTD_CCtx_setParameter(zstd_ctx.get(), ZSTD_c_contentSizeFlag, 0);
            return true;
#else
            return false;
#endif
        }
    };

    std::array<Lane, max_codec_lanes> lanes;
    ParallelPool workers;
};

struct BlockDecompressor::State {
    struct Lane {
#ifdef XGSHELL_HAVE_ZSTD
        struct ZstdFree {
            void operator()(ZSTD_DCtx* ctx) const noexcept { ZSTD_freeDCtx(ctx); }
        };
        std::unique_ptr<ZSTD_DCtx, ZstdFree> zstd_ctx;
#endif
        bool ensure_zstd() noexcept {
#ifdef XGSHELL_HAVE_ZSTD
            if (zstd_ctx) return true;
            zstd_ctx.reset(ZSTD_createDCtx());
            return static_cast<bool>(zstd_ctx);
#else
            return false;
#endif
        }
    };

    std::array<Lane, max_codec_lanes> lanes;
    ParallelPool workers;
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

    const bool is_lz4 = codec == MediaCodec::Lz4;
    const bool is_zstd = codec == MediaCodec::Zstd || codec == MediaCodec::ZstdDelta;
    const bool use_delta = codec == MediaCodec::ZstdDelta;
    if (!is_lz4 && !is_zstd) return {};
    if (use_delta && channels != 3 && channels != 4) return {};
#ifndef XGSHELL_HAVE_LZ4
    if (is_lz4) return {};
#endif
#ifndef XGSHELL_HAVE_ZSTD
    if (is_zstd) return {};
#endif

    const auto total_blocks = blocks_for(raw.size());
    const unsigned max_lanes = state_->workers.max_lanes();
    const bool run_parallel = total_blocks >= parallel_min_blocks && max_lanes > 1U;

    auto compress_one = [&](State::Lane& lane, const char* src, std::size_t size,
                            char* dst, std::size_t space) noexcept -> std::size_t {
        if (is_lz4) {
#ifdef XGSHELL_HAVE_LZ4
            const auto bound = static_cast<std::size_t>(LZ4_compressBound(static_cast<int>(size)));
            const auto stored = LZ4_compress_fast_extState(
                lane.lz4_state.get(), src, dst,
                static_cast<int>(size), static_cast<int>(std::min(space, bound)), 1);
            return stored > 0 ? static_cast<std::size_t>(stored) : 0;
#else
            (void)lane; (void)src; (void)size; (void)dst; (void)space;
            return 0;
#endif
        }
#ifdef XGSHELL_HAVE_ZSTD
        const char* in_ptr = src;
        if (use_delta) {
            apply_pixel_delta(src, lane.delta_buf.data(), size, channels);
            in_ptr = lane.delta_buf.data();
        }
        const auto bound = ZSTD_compressBound(size);
        const auto stored = ZSTD_compress2(lane.zstd_ctx.get(), dst, std::min(space, bound), in_ptr, size);
        return (!ZSTD_isError(stored) && stored > 0) ? stored : 0;
#else
        (void)lane; (void)src; (void)size; (void)dst; (void)space;
        return 0;
#endif
    };

    const auto max_block_bound = [&]() noexcept -> std::size_t {
        if (is_lz4) {
#ifdef XGSHELL_HAVE_LZ4
            return static_cast<std::size_t>(LZ4_compressBound(static_cast<int>(block_size)));
#endif
        }
#ifdef XGSHELL_HAVE_ZSTD
        return ZSTD_compressBound(block_size);
#endif
        return block_size;
    }();

    if (run_parallel) {
        const unsigned lane_count = std::min<unsigned>(max_lanes, static_cast<unsigned>(total_blocks / 2));
        for (unsigned w = 0; w < lane_count; ++w) {
            if ((is_lz4 ? !state_->lanes[w].ensure_lz4() : !state_->lanes[w].ensure_zstd()) ||
                !state_->lanes[w].ensure_scratch(8U + max_block_bound)) return {};
        }
        Reservation scratch_state;
#ifdef XGSHELL_HAVE_LZ4
        if (is_lz4) {
            scratch_state = pool.reserve(state_->lanes[0].lz4_bytes);
            if (!scratch_state) return {};
        }
#endif
        Reservation budget_check = pool.reserve(std::max(budget, std::string{}.capacity()));
        if (!budget_check) return {};

        const std::size_t header_bytes = use_delta ? 3U : 2U;
        if (budget <= header_bytes) return {};
        const std::size_t payload_budget = budget - header_bytes;

        struct EncSpan {
            unsigned lane = 0;
            std::size_t offset = 0;
            std::size_t len = 0;
        };
        std::array<EncSpan, max_blocks> enc_spans{};
        for (unsigned w = 0; w < lane_count; ++w) state_->lanes[w].stripe_out.clear();

        // Probe first two blocks synchronously so incompressible noise exits before waking workers.
        auto& lane0 = state_->lanes[0];
        unsigned expanded_early = 0;
        for (std::size_t b = 0; b < 2; ++b) {
            const std::size_t src_off = b * block_size;
            const std::size_t size = std::min(block_size, raw.size() - src_off);
            char* scratch = lane0.block_scratch.get();
            const std::size_t stored = compress_one(
                lane0, raw.data() + src_off, size, scratch + 8U, max_block_bound);
            if (!stored) return {};
            if (stored >= size && ++expanded_early == 2) return {};
            write_be32(scratch, static_cast<std::uint32_t>(size));
            write_be32(scratch + 4U, static_cast<std::uint32_t>(stored));
            const std::size_t pos = lane0.stripe_out.size();
            lane0.stripe_out.insert(lane0.stripe_out.end(), scratch, scratch + 8U + stored);
            enc_spans[b] = {0U, pos, 8U + stored};
        }

        const std::size_t rem_blocks = total_blocks - 2U;
        std::atomic<bool> failed{false};
        state_->workers.run_items(lane_count, rem_blocks, [&](unsigned w, std::size_t idx) {
            if (failed.load(std::memory_order_relaxed)) return;
            auto& lane = state_->lanes[w];
            const std::size_t b = 2U + idx;
            const std::size_t src_off = b * block_size;
            const std::size_t size = std::min(block_size, raw.size() - src_off);
            if (lane.stripe_out.size() > payload_budget) {
                failed.store(true, std::memory_order_relaxed);
                return;
            }
            char* scratch = lane.block_scratch.get();
            const std::size_t stored = compress_one(
                lane, raw.data() + src_off, size, scratch + 8U, max_block_bound);
            if (!stored) {
                failed.store(true, std::memory_order_relaxed);
                return;
            }
            write_be32(scratch, static_cast<std::uint32_t>(size));
            write_be32(scratch + 4U, static_cast<std::uint32_t>(stored));
            const std::size_t pos = lane.stripe_out.size();
            lane.stripe_out.insert(lane.stripe_out.end(), scratch, scratch + 8U + stored);
            enc_spans[b] = {w, pos, 8U + stored};
        });

        if (failed.load(std::memory_order_acquire)) return {};
        std::size_t total_out = header_bytes;
        for (std::size_t b = 0; b < total_blocks; ++b) {
            if (enc_spans[b].len == 0 || enc_spans[b].len > budget - total_out) return {};
            total_out += enc_spans[b].len;
        }
        if (total_out > budget) return {};

        budget_check = {};
        scratch_state = {};
        auto charge = pool.reserve(std::max(total_out, std::string{}.capacity()));
        if (!charge) return {};
        std::string output;
        try {
            if (total_out <= 64) {
                output.resize(total_out);
            } else {
                output.reserve(total_out);
                output.resize_and_overwrite(total_out, [](char*, std::size_t n) noexcept { return n; });
            }
        } catch (const std::bad_alloc&) {
            return {};
        }
        if (output.capacity() > charge.bytes()) {
            charge = pool.reserve(output.capacity());
            if (!charge) return {};
        }
        std::size_t dst_off = 0;
        if (use_delta) output[dst_off++] = static_cast<char>(channels);
        write_be16(output.data() + dst_off, static_cast<std::uint16_t>(total_blocks));
        dst_off += 2U;
        for (std::size_t b = 0; b < total_blocks; ++b) {
            const auto& sp = enc_spans[b];
            const auto& s = state_->lanes[sp.lane].stripe_out;
            std::memcpy(output.data() + dst_off, s.data() + sp.offset, sp.len);
            dst_off += sp.len;
        }
        return CompressedBlocks{std::move(charge), std::move(output), codec};
    }

    auto& lane = state_->lanes[0];
    if (is_lz4 ? !lane.ensure_lz4() : !lane.ensure_zstd()) return {};
    Reservation scratch_state;
#ifdef XGSHELL_HAVE_LZ4
    if (is_lz4) {
        scratch_state = pool.reserve(lane.lz4_bytes);
        if (!scratch_state) return {};
    }
#endif
    Reservation scratch_out = pool.reserve(std::max(budget, std::string{}.capacity()));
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
        std::string_view rem = raw;
        while (!rem.empty()) {
            const auto size = std::min(block_size, rem.size());
            if (cap - offset <= 8) { ok = false; return std::size_t{0}; }
            const auto stored = compress_one(lane, rem.data(), size, out + offset + 8, cap - offset - 8);
            if (!stored) { ok = false; return std::size_t{0}; }
            if (total_blocks >= 4 && block_idx < 2 && stored >= size) {
                if (++expanded_early == 2) { ok = false; return std::size_t{0}; }
            }
            write_be32(out + offset, static_cast<std::uint32_t>(size));
            write_be32(out + offset + 4, static_cast<std::uint32_t>(stored));
            offset += 8 + stored;
            rem.remove_prefix(size);
            ++block_idx;
        }
        return offset;
    });
    if (!ok || output.empty()) return {};
    return finalize_output(output, scratch_out, pool, codec);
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
    if (count != blocks_for(decoded.size()) || count > max_blocks) return false;

    const bool is_lz4 = codec == MediaCodec::Lz4;
    const bool is_zstd = codec == MediaCodec::Zstd || codec == MediaCodec::ZstdDelta;
    if (!is_lz4 && !is_zstd) return false;
#ifndef XGSHELL_HAVE_LZ4
    if (is_lz4) return false;
#endif
#ifndef XGSHELL_HAVE_ZSTD
    if (is_zstd) return false;
#endif

    const unsigned max_lanes = state_->workers.max_lanes();
    const unsigned lane_count = (count >= parallel_min_blocks && max_lanes > 1U)
        ? std::min<unsigned>(max_lanes, static_cast<unsigned>(count / 2U)) : 1U;
    if (is_zstd) {
        for (unsigned w = 0; w < lane_count; ++w) {
            if (!state_->lanes[w].ensure_zstd()) return false;
        }
    }

    // Fast inline decode for small payloads without initializing the 512-entry parallel table.
    if (lane_count == 1U) {
        std::size_t offset = 0;
        for (unsigned i = 0; i < count; ++i) {
            const auto raw = reader.u32();
            const auto stored = reader.u32();
            if (raw != std::min(block_size, decoded.size() - offset) || !stored) return false;
            if (is_lz4) {
#ifdef XGSHELL_HAVE_LZ4
                if (stored > static_cast<unsigned>(LZ4_compressBound(static_cast<int>(raw)))) return false;
                const auto block = reader.take(stored);
                if (block.size() != stored) return false;
                if (LZ4_decompress_safe(block.data(), decoded.data() + offset,
                                        static_cast<int>(stored), static_cast<int>(raw)) !=
                    static_cast<int>(raw)) return false;
#endif
            } else {
#ifdef XGSHELL_HAVE_ZSTD
                if (stored > ZSTD_compressBound(raw)) return false;
                const auto block = reader.take(stored);
                if (block.size() != stored) return false;
                const auto actual = ZSTD_decompressDCtx(
                    state_->lanes[0].zstd_ctx.get(), decoded.data() + offset, raw, block.data(), stored);
                if (ZSTD_isError(actual) || actual != raw) return false;
                if (delta_ch) undo_pixel_delta(decoded.data() + offset, raw, delta_ch);
#endif
            }
            offset += raw;
        }
        return reader.done();
    }

    // Validate every block header up front before any worker touches decoded memory.
    struct BlockSpan {
        const char* src = nullptr;
        std::uint32_t stored = 0;
        std::size_t dst_off = 0;
        std::uint32_t raw = 0;
    };
    std::array<BlockSpan, max_blocks> spans;
    std::size_t offset = 0;
    for (unsigned i = 0; i < count; ++i) {
        const auto raw = reader.u32();
        const auto stored = reader.u32();
        if (raw != std::min(block_size, decoded.size() - offset) || !stored) return false;
        if (is_lz4) {
#ifdef XGSHELL_HAVE_LZ4
            if (stored > static_cast<unsigned>(LZ4_compressBound(static_cast<int>(raw)))) return false;
#endif
        } else {
#ifdef XGSHELL_HAVE_ZSTD
            if (stored > ZSTD_compressBound(raw)) return false;
#endif
        }
        const auto block = reader.take(stored);
        if (block.size() != stored) return false;
        spans[i] = {block.data(), stored, offset, raw};
        offset += raw;
    }
    if (!reader.done()) return false;

    auto decode_one = [&](State::Lane& lane, const BlockSpan& span) noexcept -> bool {
        if (is_lz4) {
#ifdef XGSHELL_HAVE_LZ4
            return LZ4_decompress_safe(span.src, decoded.data() + span.dst_off,
                                       static_cast<int>(span.stored), static_cast<int>(span.raw)) ==
                   static_cast<int>(span.raw);
#else
            (void)lane; (void)span;
            return false;
#endif
        }
#ifdef XGSHELL_HAVE_ZSTD
        const auto actual = ZSTD_decompressDCtx(
            lane.zstd_ctx.get(), decoded.data() + span.dst_off, span.raw, span.src, span.stored);
        if (ZSTD_isError(actual) || actual != span.raw) return false;
        if (delta_ch) undo_pixel_delta(decoded.data() + span.dst_off, span.raw, delta_ch);
        return true;
#else
        (void)lane; (void)span;
        return false;
#endif
    };

    std::atomic<bool> failed{false};
    state_->workers.run_items(lane_count, count, [&](unsigned w, std::size_t idx) {
        if (failed.load(std::memory_order_relaxed)) return;
        if (!decode_one(state_->lanes[w], spans[idx])) {
            failed.store(true, std::memory_order_relaxed);
        }
    });
    return !failed.load(std::memory_order_acquire);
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
